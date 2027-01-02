#pragma once
// Translates a GCN vertex or pixel program, read from guest memory, into
// one portable shader function. The same text compiles as C++ against
// GCNShaderRuntime.hpp (tests, compared with GCNInterpreter.hpp) and as
// Metal against gcnMetalPrelude(). Control flow becomes a block dispatcher
// (a switch in a loop), so any branch structure translates; a pixel program
// that only branches forward runs its blocks in order instead. A fetch shader
// reached with s_swappc_b64 through user SGPRs is translated in place; its
// s_setpc_b64 returns to the calling block.
//
// Execution model (see GCNShaderRuntime.hpp): one lane per invocation with
// local scalar registers; lane masks keep this lane's bit in bit 0; branches
// on VCC/EXEC, WQM and SCC of 64-bit mask operations are decided per 2x2
// quad. Not translated, reported as errors: LDS (other than ds_swizzle in
// quad mode), memory stores outside compute programs, lane counts of masks,
// s_getpc. A compute program runs one lane per thread: user SGPRs, then the
// enabled thread group ids, in L.user; thread ids in v0-v2.
#include "GCNDecoder.hpp"
#include "GCNInterpreter.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace maxps4::gpu {
enum class GCNStage { vertex, pixel, compute };
struct GCNTranslateOptions {
    GCNStage stage = GCNStage::pixel;
    std::uint32_t userData[16] = {}; // resolves s_swappc_b64 targets
    unsigned userCount = 0;
    std::size_t maxInstructions = 16384;
    std::string name = "gcn_program";
    bool dispatcher = false;     // keep the switch in a loop where blocks could run in order
    // Each draw gets a complete table of scalar values (PM4ResourceScanner::scalarTable):
    // loads whose address is proved the same on every path read it without a check.
    bool directLoads = false;
    // A vertex program's scalar loads too (its constants, read for every
    // vertex with a search through the draw's ranges): their values come from
    // the draw's table (gcnMetalVertexPart's U, GCN_DRAW_VS_SITES).
    bool vertexSites = false;
};
struct GCNTranslation {
    std::string error;           // empty on success
    std::string source;          // GCN_FN void <name>(GCNLane&, GCNMemory, GCNQuad&)
    std::uint32_t params = 0;    // vertex: parameters exported (bit N)
    std::uint32_t attributes = 0, flat = 0; // pixel: attributes read, of which flat
    std::uint8_t colors = 0;     // pixel: MRTs exported
    bool position = false, quad = false, mayKill = false;
    bool stores = false;         // compute: writes guest memory
    unsigned ldsApproximated = 0; // pixel LDS accesses read as 0 / dropped (no LDS outside compute)
    // compute: reads or writes LDS, or waits at s_barrier. The function then
    // takes the group's LDS after Q (GCN_TG gcn_lds_word* T, uint ldsBytes),
    // and every branch is decided for the whole thread group (gcn_group_any),
    // so that each thread reaches each barrier.
    bool lds = false;
    // pixel: the scalar loads, each with `2 + count` words at `offset` of the
    // draw's table of scalar values (address, then words: gcn_site_hit).
    std::vector<GCNScalarSite> sites;
    std::uint32_t siteWords = 0;
    // pixel: the native texture choices (gcn_native_pick), each the T# and S#
    // words as SGPR origins (1-20: L.user[n - 1]; 0x1000 + 16 * site + word: a
    // site's word). The draw may make them on the CPU: gcnPickWords words each
    // after the sites in the same table (gcn_pick_ready), read by every pixel
    // instead of matched against the eight slots.
    std::vector<std::array<std::uint32_t, 12>> picks;
    // The user SGPRs (bit N: s[N]) the translation read: s_swappc_b64 targets.
    // The rest of userData does not change it (a cache's key leaves them out).
    std::uint32_t userRead = 0;
    explicit operator bool() const { return error.empty(); }
};

// A pick made by the draw (GCNTranslation::picks): flags (1 made, 2 ok,
// 4 sunorm, 8 exact, 16 plain), k, cx, cy, then w, h, iw, ih as floats.
constexpr unsigned gcnPickWords = 8;

class GCNTranslator {
public:
    GCNTranslator(const GCNMemory& memory, const GCNTranslateOptions& options) : memory_(memory), options_(options) {}
    GCNTranslation translate(std::uint64_t entry) {
        if (explore(entry)) {
            // A Sony prologue may precede the initial EXEC save with scalar
            // moves (typically the OrbShdr offset in vcc_hi) or NOPs.
            for (auto pc=entry;;) {
                const auto found=code_.find(pc);
                if (found==code_.end()) break;
                const auto& i=found->second.i;
                const unsigned d=(i.word0>>16)&127;
                if (i.encoding==GCNEncoding::sop1 && i.opcode==4 && (i.word0&255)==126 && d<103) {
                    savedEntryExec_=d; break;
                }
                if (!((i.encoding==GCNEncoding::sop1 && i.opcode==3 && d<126) ||
                      (i.encoding==GCNEncoding::sopp && i.opcode==0))) break;
                pc+=4*i.size;
            }
            if (options_.stage == GCNStage::compute)
                for (const auto& [at, in] : code_)
                    if (in.i.encoding == GCNEncoding::ds || (in.i.encoding == GCNEncoding::sopp && in.i.opcode == 10)) out_.lds = true;
            emit(entry);
            out_.mayKill=execMayKill_ || (restoresEntryExec_ &&
                (scalarWrites_[savedEntryExec_]!=1 || scalarWrites_[savedEntryExec_+1]!=1));
        }
        if (!out_.error.empty()) out_.source.clear();
        return out_;
    }

private:
    struct Inst { GCNInstruction i; std::string name; };
    const GCNMemory& memory_;
    GCNTranslateOptions options_;
    GCNTranslation out_;
    std::map<std::uint64_t, Inst> code_;
    std::set<std::uint64_t> leaders_;
    std::map<std::uint64_t, std::uint64_t> calls_; // s_swappc address -> target
    std::set<unsigned> sregs_, vregs_;
    std::string body_;
    std::map<unsigned,unsigned> scalarWrites_;
    unsigned savedEntryExec_=128;
    bool safeExecWrite_=false, restoresEntryExec_=false, execMayKill_=false;
    // What each SGPR holds, in a program running in order: 0 unknown, n + 1 its value
    // on entry to register n, 0x1000 + 16 * site + k word k of that scalar load.
    using Known = std::array<std::uint32_t, 128>;
    Known known_{};
    std::map<std::uint64_t, Known> incoming_;
    std::map<std::array<std::uint32_t, 6>, std::uint32_t> loads_; // Same load, same site.
    bool inOrder_ = false;
    // Native texture choices made once at the program's start (gcn_native_pick), one per
    // T# and S# whose words are the draw's (user SGPRs or direct scalar loads): the
    // choice among eight slots, the S# check and the size queries had been made at every
    // sample, half of a 1920x1088 blur's time (Sleeping Dogs, PS with 19 samples).
    std::map<std::array<std::uint32_t, 12>, unsigned> picks_;
    std::string pickHead_;
    // The expression of a known SGPR value usable at the program's start, or empty.
    std::string knownValue(std::uint32_t k) const {
        if (k >= 0x1000) {
            const std::uint32_t site = (k - 0x1000) / 16, word = (k - 0x1000) % 16;
            if (site >= out_.sites.size()) return {};
            return "gcn_site_word(M, " + std::to_string(out_.sites[site].offset) + "u, " + std::to_string(word) + "u)";
        }
        if (k >= 1 && k <= 20) return "L.user[" + std::to_string(k - 1) + "]";
        return {};
    }
    // The pick for the T# at s[rsrc] and S# at s[samp], or empty when they are not the draw's.
    std::string pick(unsigned rsrc, unsigned samp) {
        if (options_.stage != GCNStage::pixel || !options_.directLoads || !inOrder_ || rsrc + 8 > 104 || samp + 4 > 104) return {};
        std::array<std::uint32_t, 12> key{};
        std::string words[12];
        for (unsigned n = 0; n < 12; ++n) {
            key[n] = known_[n < 8 ? rsrc + n : samp + n - 8];
            words[n] = knownValue(key[n]);
            if (words[n].empty()) return {};
        }
        const auto [found, added] = picks_.emplace(key, unsigned(picks_.size()));
        const std::string name = "gcn_pick" + std::to_string(found->second);
        if (added) {
            // Its table offset is known once every site is (emit: GCN_PICK_AT).
            pickHead_ += "    GCNPick " + name + " = gcn_pick_ready(M, GCN_PICK_AT" + std::to_string(found->second) +
                         ") ? gcn_pick_at(M, GCN_PICK_AT" + std::to_string(found->second) + ") : gcn_native_pick(M, GCNRes8{{";
            for (unsigned n = 0; n < 8; ++n) pickHead_ += words[n] + (n < 7 ? ", " : "}}, GCNRes4{{");
            for (unsigned n = 8; n < 12; ++n) pickHead_ += words[n] + (n < 11 ? ", " : "}});\n");
            out_.picks.push_back(key);
        }
        return name;
    }
    void flowTo(std::uint64_t target) {
        const auto found = incoming_.find(target);
        if (found == incoming_.end()) { incoming_[target] = known_; return; }
        for (unsigned k = 0; k < 128; ++k) if (found->second[k] != known_[k]) found->second[k] = 0;
    }

    bool fail(const std::string& message) { if (out_.error.empty()) out_.error = message; return false; }
    static std::string hex(std::uint64_t v, const char* suffix = "u") {
        char b[32]; std::snprintf(b, sizeof b, "0x%llxu", (unsigned long long)v);
        std::string s = b; s.pop_back(); return s + suffix;
    }
    static std::uint64_t branchTarget(std::uint64_t pc, const GCNInstruction& i) {
        return pc + 4 + 4 * std::int64_t(std::int16_t(i.word0 & 0xffff));
    }

    // ---- control flow discovery ----
    bool decodeAt(std::uint64_t pc, Inst& in) {
        std::uint32_t words[3] = {};
        const auto available = readGCNWords(memory_, pc, words);
        if (!available) return fail("unreadable code");
        if (decodeGCNInstruction(words, available, std::size_t(pc / 4), in.i) != GCNError::none) return fail("undecodable code");
        in.name = gcnMnemonic(in.i);
        return true;
    }
    bool explore(std::uint64_t entry) {
        std::vector<std::uint64_t> work{entry};
        leaders_.insert(entry);
        while (!work.empty()) {
            std::uint64_t pc = work.back();
            work.pop_back();
            while (!code_.count(pc)) {
                if (code_.size() >= options_.maxInstructions) return fail("program too large");
                Inst in;
                if (!decodeAt(pc, in)) return false;
                code_[pc] = in;
                const GCNInstruction& i = in.i;
                const std::uint64_t next = pc + 4ull * i.size;
                if (i.encoding == GCNEncoding::sopp) {
                    if (i.opcode == 1) break;
                    if (i.opcode == 2) { const auto t = branchTarget(pc, i); leaders_.insert(t); work.push_back(t); break; }
                    if (i.opcode >= 4 && i.opcode <= 9) {
                        const auto t = branchTarget(pc, i); leaders_.insert(t); work.push_back(t); leaders_.insert(next);
                    }
                }
                if (i.encoding == GCNEncoding::sop1 && i.opcode == 33) { // s_swappc_b64
                    const unsigned src = i.word0 & 0xff;
                    if (src + 1 >= std::min(options_.userCount, 16u)) return fail("s_swappc_b64 target not in user SGPRs");
                    out_.userRead |= 3u << src;
                    const std::uint64_t t = std::uint64_t(options_.userData[src]) | std::uint64_t(options_.userData[src + 1]) << 32;
                    calls_[pc] = t; leaders_.insert(t); work.push_back(t); leaders_.insert(next); work.push_back(next);
                    break;
                }
                if (i.encoding == GCNEncoding::sop1 && i.opcode == 32) break; // s_setpc_b64
                pc = next;
            }
        }
        return true;
    }
    // The blocks a block can lead to: branch targets, the next block, a
    // called fetch shader, or (s_setpc_b64) the block after its one call.
    std::vector<std::uint64_t> successors(std::uint64_t leader) const {
        std::vector<std::uint64_t> out;
        for (std::uint64_t pc = leader;;) {
            const auto found = code_.find(pc);
            if (found == code_.end()) return out;
            const GCNInstruction& i = found->second.i;
            const std::uint64_t next = pc + 4ull * i.size;
            if (i.encoding == GCNEncoding::sopp) {
                if (i.opcode == 1) return out;
                if (i.opcode == 2) { out.push_back(branchTarget(pc, i)); return out; }
                if (i.opcode >= 4 && i.opcode <= 9) { out.push_back(branchTarget(pc, i)); out.push_back(next); return out; }
            }
            if (i.encoding == GCNEncoding::sop1 && i.opcode == 33) {
                const auto call = calls_.find(pc);
                if (call != calls_.end()) out.push_back(call->second);
                return out;
            }
            if (i.encoding == GCNEncoding::sop1 && i.opcode == 32) {
                for (const auto& [at, target] : calls_) {
                    const auto c = code_.find(at);
                    if (c != code_.end()) out.push_back(at + 4ull * c->second.i.size);
                }
                return out;
            }
            if (leaders_.count(next)) { out.push_back(next); return out; }
            pc = next;
        }
    }
    // An order of the blocks in which each one can only lead to a later one,
    // so that they run in that order without a loop (false if none is found):
    // address order, a called fetch shader's blocks (one call at most) moved
    // to just after the calling block.
    bool forwardOrder(std::uint64_t entry, std::vector<std::uint64_t>& order) const {
        if (calls_.size() > 1) return false;
        std::set<std::uint64_t> callee;
        std::uint64_t caller = 0;
        if (!calls_.empty()) {
            const auto [at, target] = *calls_.begin();
            caller = *std::prev(leaders_.upper_bound(at));
            std::vector<std::uint64_t> work{target};
            while (!work.empty()) {
                const std::uint64_t block = work.back(); work.pop_back();
                if (!callee.insert(block).second) continue;
                const auto found = code_.find(block);
                // A callee block ending in s_setpc_b64 returns: not followed further.
                bool returns = false;
                for (std::uint64_t pc = block; found != code_.end();) {
                    const auto in = code_.find(pc);
                    if (in == code_.end()) break;
                    const GCNInstruction& i = in->second.i;
                    if (i.encoding == GCNEncoding::sop1 && i.opcode == 32) { returns = true; break; }
                    const std::uint64_t next = pc + 4ull * i.size;
                    if (leaders_.count(next) || (i.encoding == GCNEncoding::sopp && (i.opcode == 1 || i.opcode == 2 || (i.opcode >= 4 && i.opcode <= 9))) ||
                        (i.encoding == GCNEncoding::sop1 && i.opcode == 33)) break;
                    pc = next;
                }
                if (!returns) for (const auto next : successors(block)) work.push_back(next);
            }
            if (callee.count(caller) || callee.count(entry)) return false;
        }
        order.clear();
        for (const auto leader : leaders_) {
            if (callee.count(leader)) continue;
            order.push_back(leader);
            if (leader == caller && !callee.empty()) order.insert(order.end(), callee.begin(), callee.end());
        }
        if (order.size() != leaders_.size() || order.front() != entry) return false;
        std::map<std::uint64_t, std::size_t> position;
        for (std::size_t k = 0; k < order.size(); ++k) position[order[k]] = k;
        for (std::size_t k = 0; k < order.size(); ++k)
            for (const auto next : successors(order[k])) {
                const auto found = position.find(next);
                if (found == position.end() || found->second <= k) return false;
            }
        return true;
    }
    std::size_t index(std::uint64_t address) const { return std::size_t(std::distance(leaders_.begin(), leaders_.find(address))); }

    // ---- operands ----
    std::string s(unsigned n) { sregs_.insert(n); return "s" + std::to_string(n); }
    std::string v(unsigned n) { vregs_.insert(n & 0xff); return "v" + std::to_string(n & 0xff); }
    // A scalar or constant source, as a uint expression.
    std::string scalar(unsigned code, const GCNInstruction& i) {
        if (code <= 103 || (code >= 106 && code <= 127 && code != 125)) return s(code);
        if (code == 128) return "0u";
        if (code <= 192) return std::to_string(code - 128) + "u";
        if (code <= 208) return hex(std::uint32_t(192 - int(code)));
        static const std::uint32_t floats[] = {0x3f000000, 0xbf000000, 0x3f800000, 0xbf800000,
                                               0x40000000, 0xc0000000, 0x40800000, 0xc0800000};
        if (code >= 240 && code <= 247) return hex(floats[code - 240]);
        if (code == 253) return "(scc ? 1u : 0u)";
        if (code == 255) return hex(i.literal);
        fail("unsupported scalar operand " + std::to_string(code));
        return "0u";
    }
    std::string scalar64(unsigned code, const GCNInstruction& i) {
        if (code <= 103 || (code >= 106 && code <= 126 && code != 125)) return "gcn_u64(" + s(code) + ", " + s(code + 1) + ")";
        if (code >= 193 && code <= 208) return hex(std::uint64_t(std::int64_t(192 - int(code))), "ul");
        return "ulong(" + scalar(code, i) + ")";
    }
    std::string source(unsigned code, const GCNInstruction& i) { return code >= 256 ? v(code - 256) : scalar(code, i); }
    void setScalar(unsigned d, const std::string& value) {
        if (d > 127) { fail("unsupported scalar destination"); return; }
        ++scalarWrites_[d]; known_[d] = 0;
        if (d>=126 && !safeExecWrite_) execMayKill_=true;
        body_ += s(d) + " = " + value + "; ";
    }
    void setScalar64(unsigned d, const std::string& value) {
        if (d > 126) { fail("unsupported scalar destination"); return; }
        ++scalarWrites_[d]; ++scalarWrites_[d+1]; known_[d] = known_[d + 1] = 0;
        if (d>=125 && !safeExecWrite_) execMayKill_=true;
        body_ += "{ ulong w = " + value + "; " + s(d) + " = uint(w); " + s(d + 1) + " = uint(w >> 32); } ";
    }
    static const char* ex() { return "((s126 & 1u) != 0u)"; }
    // A wave-level decision: per quad in pixel programs, per lane otherwise
    // (Metal has no quad operations in vertex functions).
    // A branch condition: for the whole thread group where barriers must
    // stay converged (out_.lds), true if any thread's is.
    std::string decide(const std::string& cond) { return out_.lds ? "gcn_group_any(T, " + cond + ")" : "(" + cond + ")"; }
    std::string any(const std::string& cond) {
        if (options_.stage != GCNStage::pixel) return "(" + cond + ")";
        out_.quad = true;
        return "gcn_quad_any(Q, L, " + cond + ")";
    }

    // ---- emission ----
    void emit(std::uint64_t entry) {
        // The loop hides from Metal that a block runs at most once: every register
        // stays live around it. `break` leaves a block in both forms.
        std::vector<std::uint64_t> order;
        const bool inOrder = inOrder_ = !options_.dispatcher && forwardOrder(entry, order);
        if (!inOrder) order.assign(leaders_.begin(), leaders_.end());
        for (unsigned n = 0; n < 128; ++n) known_[n] = n + 1;
        for (const auto leader : order) {
            const std::string number = std::to_string(index(leader));
            body_ += inOrder ? "    if (pc == " + number + "u) do {\n" : "    case " + number + "u: {\n";
            std::uint64_t pc = leader;
            if (inOrder && leader != entry) known_ = incoming_[leader];
            for (;;) {
                const auto found = code_.find(pc);
                if (found == code_.end()) { fail("block falls into unexplored code"); return; }
                body_ += "        ";
                bool ended = false;
                if (!instruction(found->second, pc, ended)) {
                    if (out_.error.empty()) fail("unsupported " + found->second.name);
                    char at[32]; std::snprintf(at, sizeof at, " at 0x%llx", (unsigned long long)pc);
                    out_.error += at;
                    return;
                }
                body_ += "\n";
                if (ended) break;
                const std::uint64_t next = pc + 4ull * found->second.i.size;
                if (leaders_.count(next)) { flowTo(next); body_ += "        pc = " + std::to_string(index(next)) + "u; break;\n"; break; }
                pc = next;
            }
            body_ += inOrder ? "    } while (false);\n" : "    }\n";
        }
        std::string head = "GCN_FN void " + options_.name + "(GCN_THREAD GCNLane& L, GCNMemory M, GCN_THREAD GCNQuad& Q" +
                           std::string(out_.lds ? ", GCN_TG gcn_lds_word* T, uint ldsBytes" : "") + ") {\n"
                           "    uint gcn_hint = 0u; (void)gcn_hint;\n";
        for (const auto n : sregs_) {
            std::string init = "0u";
            if (n < 20) init = "L.user[" + std::to_string(n) + "]";
            if (n == 126) init = "(L.exec ? 1u : 0u)";
            head += "    uint s" + std::to_string(n) + " = " + init + ";\n";
        }
        for (const auto n : vregs_)
            head += "    uint v" + std::to_string(n) + " = " + (n < 24 ? "L.vinit[" + std::to_string(n) + "]" : std::string("0u")) + ";\n";
        // Blocks are numbered by address: a fetch shader below the program
        // comes first, so execution starts at the entry's own block.
        for (std::size_t n = out_.picks.size(); n-- > 0;) { // gcn_pick10 before gcn_pick1
            const std::string mark = "GCN_PICK_AT" + std::to_string(n), at = std::to_string(out_.siteWords + gcnPickWords * n) + "u";
            for (auto k = pickHead_.find(mark); k != std::string::npos; k = pickHead_.find(mark, k + at.size())) pickHead_.replace(k, mark.size(), at);
        }
        head += pickHead_;
        head += "    bool scc = false; uint pc = " + std::to_string(index(entry)) + "u; bool running = true;\n"
                "    (void)scc; (void)M; (void)Q; (void)running;\n";
        body_ = groupExec(body_);
        if (inOrder) out_.source = head + body_ + "}\n";
        else out_.source = head + "    while (running) {\n    switch (pc) {\n" + body_ + "    default: running = false; break;\n    }\n    }\n}\n";
    }

    // Consecutive instructions guarded by EXEC, none of them writing it, under
    // one test: a pixel program was hundreds of one-statement branches on the
    // same condition (`if (((s126 & 1u) != 0u)) v4 = ...;` per line), each a
    // block for Metal's compiler to merge back. Lines are instructions.
    static std::string groupExec(const std::string& body) {
        const std::string guard = "        if (" + std::string(ex()) + ") ";
        std::string out, group;
        unsigned grouped = 0;
        auto flush = [&]() {
            if (grouped == 1) out += guard + group.substr(12);
            else if (grouped > 1) out += guard + "{\n" + group + "        }\n";
            group.clear(); grouped = 0;
        };
        for (std::size_t at = 0; at < body.size();) {
            std::size_t end = body.find('\n', at);
            end = end == std::string::npos ? body.size() : end + 1;
            const std::string line = body.substr(at, end - at);
            at = end;
            if (line.compare(0, guard.size(), guard) == 0) {
                const std::string rest = line.substr(guard.size());
                // A statement that writes EXEC, reads it again or has an else branch (an
                // export's kill) stays as it was.
                if (rest.find("s126") == std::string::npos && rest.find("s127") == std::string::npos && rest.find("else") == std::string::npos) {
                    group += "            " + rest;
                    ++grouped;
                    continue;
                }
            }
            // A comment line (s_waitcnt) keeps the group open.
            if (grouped && line.find("        /*") == 0 && line.find("*/") == line.size() - 3) { group += "    " + line; continue; }
            flush();
            out += line;
        }
        flush();
        return out;
    }

    bool instruction(const Inst& in, std::uint64_t pc, bool& ended) {
        const GCNInstruction& i = in.i;
        switch (i.encoding) {
        case GCNEncoding::sop2: return sop2(in);
        case GCNEncoding::sopk: return sopk(in);
        case GCNEncoding::sop1: return sop1(in, pc, ended);
        case GCNEncoding::sopc: return sopc(in);
        case GCNEncoding::sopp: return sopp(in, pc, ended);
        case GCNEncoding::smrd: return smrd(in);
        case GCNEncoding::vop1: case GCNEncoding::vop2: case GCNEncoding::vopc: case GCNEncoding::vop3: return vector(in);
        case GCNEncoding::vintrp: return vintrp(in);
        case GCNEncoding::ds: return ds(in);
        case GCNEncoding::mubuf: return mubuf(in);
        case GCNEncoding::mtbuf: return mubuf(in);
        case GCNEncoding::mimg: return mimg(in);
        case GCNEncoding::exp: return exportOp(in);
        default: return false;
        }
    }

    bool sop2(const Inst& in) {
        const GCNInstruction& i = in.i;
        const unsigned d = (i.word0 >> 16) & 0x7f, a = i.word0 & 0xff, b = (i.word0 >> 8) & 0xff;
        const std::string x = scalar(a, i), y = scalar(b, i);
        body_ += "{ uint x = " + x + "; uint y = " + y + "; (void)x; (void)y; ";
        auto r32 = [&](const std::string& e) { body_ += "uint r = " + e + "; "; setScalar(d, "r"); body_ += "scc = r != 0u; "; };
        auto r64 = [&](const std::string& op) {
            body_ += "ulong X = " + scalar64(a, i) + "; ulong Y = " + scalar64(b, i) + "; ulong r = " + op + "; ";
            setScalar64(d, "r");
            body_ += "scc = " + any("r != 0ul") + "; ";
        };
        switch (i.opcode) {
        case 0: body_ += "ulong t = ulong(x) + ulong(y); "; setScalar(d, "uint(t)"); body_ += "scc = (t >> 32) != 0ul; "; break;
        case 1: setScalar(d, "x - y"); body_ += "scc = y > x; "; break;
        case 2: body_ += "uint r = x + y; "; setScalar(d, "r"); body_ += "scc = ((~(x ^ y) & (x ^ r)) >> 31) != 0u; "; break;
        case 3: body_ += "uint r = x - y; "; setScalar(d, "r"); body_ += "scc = (((x ^ y) & (x ^ r)) >> 31) != 0u; "; break;
        case 4: body_ += "ulong t = ulong(x) + ulong(y) + (scc ? 1ul : 0ul); "; setScalar(d, "uint(t)"); body_ += "scc = (t >> 32) != 0ul; "; break;
        case 5: body_ += "ulong sub = ulong(y) + (scc ? 1ul : 0ul); "; setScalar(d, "uint(ulong(x) - sub)"); body_ += "scc = sub > ulong(x); "; break;
        case 6: body_ += "scc = int(x) < int(y); "; setScalar(d, "scc ? x : y"); break;
        case 7: body_ += "scc = x < y; "; setScalar(d, "scc ? x : y"); break;
        case 8: body_ += "scc = int(x) > int(y); "; setScalar(d, "scc ? x : y"); break;
        case 9: body_ += "scc = x > y; "; setScalar(d, "scc ? x : y"); break;
        case 10: setScalar(d, "scc ? x : y"); break;
        case 11: setScalar64(d, "scc ? " + scalar64(a, i) + " : " + scalar64(b, i)); break;
        case 14: r32("x & y"); break;  case 15: r64("X & Y"); break;
        case 16: r32("x | y"); break;  case 17: r64("X | Y"); break;
        case 18: r32("x ^ y"); break;  case 19: r64("X ^ Y"); break;
        case 20: r32("x & ~y"); break; case 21: r64("X & ~Y"); break;
        case 22: r32("x | ~y"); break; case 23: r64("X | ~Y"); break;
        case 24: r32("~(x & y)"); break; case 25: r64("~(X & Y)"); break;
        case 26: r32("~(x | y)"); break; case 27: r64("~(X | Y)"); break;
        case 28: r32("~(x ^ y)"); break; case 29: r64("~(X ^ Y)"); break;
        case 30: r32("x << (y & 31u)"); break;
        case 32: r32("x >> (y & 31u)"); break;
        case 34: r32("uint(int(x) >> (y & 31u))"); break;
        case 36: setScalar(d, "((1u << (x & 31u)) - 1u) << (y & 31u)"); break;
        case 38: setScalar(d, "x * y"); break;
        case 39: r32("((y >> 16) & 0x7fu) == 0u ? 0u : ((y >> 16) & 0x7fu) >= 32u ? (x >> (y & 31u)) : ((x >> (y & 31u)) & ((1u << ((y >> 16) & 0x7fu)) - 1u))"); break;
        // 64-bit shifts and bit fields (the shift or field from the second operand's low word).
        case 31: case 33: case 35: case 41: case 42: {
            body_ += "ulong X = " + scalar64(a, i) + "; uint n = y & 63u; uint width = (y >> 16) & 0x7fu; (void)n; (void)width; ulong r = ";
            if (i.opcode == 31) body_ += "X << n; ";
            else if (i.opcode == 33) body_ += "X >> n; ";
            else if (i.opcode == 35) body_ += "ulong(long(X) >> n); ";
            else if (i.opcode == 41) body_ += "width == 0u ? 0ul : width >= 64u ? (X >> n) : ((X >> n) & ((1ul << width) - 1ul)); ";
            else body_ += "width == 0u ? 0ul : width >= 64u ? ulong(long(X) >> n) : ulong(long((X >> n) << (64u - width)) >> (64u - width)); ";
            setScalar64(d, "r");
            body_ += "scc = r != 0ul; ";
            break;
        }
        case 37: setScalar64(d, "(x & 63u) == 0u ? 0ul : (((1ul << (x & 63u)) - 1ul) << (y & 63u))"); break;
        case 40: r32("((y >> 16) & 0x7fu) == 0u ? 0u : ((y >> 16) & 0x7fu) >= 32u ? uint(int(x) >> (y & 31u)) : "
                     "uint(int((x >> (y & 31u)) << (32u - ((y >> 16) & 0x7fu))) >> (32u - ((y >> 16) & 0x7fu)))"); break;
        // s_absdiff_i32: the wrapping difference's magnitude (no signed overflow in C++).
        case 44: body_ += "uint t = x - y; uint r = int(t) < 0 ? 0u - t : t; "; setScalar(d, "r"); body_ += "scc = r != 0u; "; break;
        default: return false;
        }
        body_ += "}";
        return out_.error.empty();
    }
    bool sopk(const Inst& in) {
        const GCNInstruction& i = in.i;
        const unsigned d = (i.word0 >> 16) & 0x7f;
        const std::uint32_t imm = i.word0 & 0xffff, simm = std::uint32_t(std::int32_t(std::int16_t(imm)));
        static const char* const ops[] = {"==", "!=", ">", ">=", "<", "<="};
        switch (i.opcode) {
        case 0: setScalar(d, hex(simm)); break;
        case 2: body_ += "if (scc) "; setScalar(d, hex(simm)); break;
        case 3: case 4: case 5: case 6: case 7: case 8:
            body_ += "scc = int(" + s(d) + ") " + ops[i.opcode - 3] + " int(" + hex(simm) + "); "; break;
        case 9: case 10: case 11: case 12: case 13: case 14:
            body_ += "scc = " + s(d) + " " + ops[i.opcode - 9] + " " + hex(imm) + "; "; break;
        // s_addk_i32: SCC is the signed overflow, as s_add_i32's.
        case 15: body_ += "{ uint x = " + s(d) + "; uint y = " + hex(simm) + "; uint r = x + y; ";
                 setScalar(d, "r"); body_ += "scc = ((~(x ^ y) & (x ^ r)) >> 31) != 0u; }"; break;
        case 16: setScalar(d, s(d) + " * " + hex(simm)); break;
        case 18: setScalar(d, "0u"); break;
        case 19: case 21: break; // s_setreg: modes are not modelled
        default: return false;
        }
        return out_.error.empty();
    }
    bool sop1(const Inst& in, std::uint64_t pc, bool& ended) {
        const GCNInstruction& i = in.i;
        const unsigned d = (i.word0 >> 16) & 0x7f, a = i.word0 & 0xff;
        auto saveexec = [&](const std::string& op) {
            execMayKill_=true;
            body_ += "{ ulong X = " + scalar64(a, i) + "; ulong E = gcn_u64(s126, s127); ulong r = " + op + "; ";
            setScalar64(d, "E");
            body_ += s(126) + " = uint(r); " + s(127) + " = uint(r >> 32); scc = " + any("r != 0ul") + "; }";
        };
        switch (i.opcode) {
        case 3: setScalar(d, scalar(a, i)); break;
        case 4:
            safeExecWrite_=d==126 && a==savedEntryExec_;
            restoresEntryExec_|=safeExecWrite_;
            setScalar64(d, scalar64(a, i)); safeExecWrite_=false; break;
        case 5: body_ += "if (scc) "; setScalar(d, scalar(a, i)); break;
        case 6: body_ += "if (scc) "; setScalar64(d, scalar64(a, i)); break;
        case 7: body_ += "{ uint r = ~" + scalar(a, i) + "; "; setScalar(d, "r"); body_ += "scc = r != 0u; }"; break;
        case 8: body_ += "{ ulong r = ~" + scalar64(a, i) + "; "; setScalar64(d, "r"); body_ += "scc = " + any("r != 0ul") + "; }"; break;
        case 10: // s_wqm_b64: this lane is on if any lane of its quad is
            body_ += "{ bool on = " + any(scalar64(a, i) + " != 0ul") + "; ";
            safeExecWrite_=d==126 && a==126;
            setScalar64(d, "on ? 1ul : 0ul"); safeExecWrite_=false;
            body_ += "scc = on; }"; break;
        case 11: setScalar(d, "gcn_bfrev(" + scalar(a, i) + ")"); break;
        case 15: body_ += "{ uint r = gcn_popcount(" + scalar(a, i) + "); "; setScalar(d, "r"); body_ += "scc = r != 0u; }"; break;
        case 19: setScalar(d, "gcn_ffbl(" + scalar(a, i) + ")"); break;
        case 21: setScalar(d, "gcn_ffbh(" + scalar(a, i) + ")"); break;
        case 25: setScalar(d, "uint(int(" + scalar(a, i) + " << 24) >> 24)"); break;
        case 26: setScalar(d, "uint(int(" + scalar(a, i) + " << 16) >> 16)"); break;
        case 27: setScalar(d, s(d) + " & ~(1u << (" + scalar(a, i) + " & 31u))"); break;
        case 29: setScalar(d, s(d) + " | (1u << (" + scalar(a, i) + " & 31u))"); break;
        case 32: // s_setpc_b64: returns to the block index s_swappc_b64 stored
            body_ += "pc = " + s(a) + "; break;"; ended = true; break;
        case 33: {
            const auto call = calls_.find(pc);
            if (call == calls_.end()) return false;
            setScalar(d, std::to_string(index(pc + 4ull * i.size)) + "u");
            setScalar(d + 1, "0u");
            body_ += "pc = " + std::to_string(index(call->second)) + "u; break;";
            ended = true; break;
        }
        case 36: saveexec("X & E"); break;
        case 37: saveexec("X | E"); break;
        case 38: saveexec("X ^ E"); break;
        case 39: saveexec("X & ~E"); break;
        case 40: saveexec("X | ~E"); break;
        case 52: body_ += "{ int t = int(" + scalar(a, i) + "); uint r = uint(t < 0 ? -t : t); "; setScalar(d, "r"); body_ += "scc = r != 0u; }"; break;
        // s_movrels (D = S[src + M0]) and s_movreld (S[D + M0] = src); 47 and
        // 49 move a pair. Registers are variables, so M0 selects among the 32
        // after the base (as v_movrels); outside, a read gives 0, a write is lost.
        case 46: case 47: case 48: case 49: {
            const bool pair = i.opcode & 1, reads = i.opcode <= 47;
            const unsigned base = reads ? a : d, width = pair ? 2 : 1;
            if (base > 103) return false;
            // A read goes through r (the source may be the destination itself).
            const std::string value = reads ? (pair ? "0ul" : "0u") : pair ? scalar64(a, i) : scalar(a, i);
            body_ += std::string("{ ") + (pair ? "ulong r = " : "uint r = ") + value + "; switch (" + s(124) + ") { ";
            for (unsigned k = 0; k < 32 && base + k + width - 1 <= 103; ++k) {
                body_ += "case " + std::to_string(k) + "u: ";
                if (reads) body_ += "r = " + (pair ? scalar64(a + k, i) : s(a + k)) + "; ";
                else if (pair) setScalar64(d + k, "r"); else setScalar(d + k, "r");
                body_ += "break; ";
            }
            body_ += "default: break; } ";
            if (reads) { if (pair) setScalar64(d, "r"); else setScalar(d, "r"); }
            body_ += "}";
            break;
        }
        case 41: saveexec("~(X & E)"); break;
        case 42: saveexec("~(X | E)"); break;
        case 43: saveexec("~(X ^ E)"); break;
        case 12: body_ += "{ ulong X = " + scalar64(a, i) + "; "; setScalar64(d, "(ulong(gcn_bfrev(uint(X))) << 32) | ulong(gcn_bfrev(uint(X >> 32)))"); body_ += "}"; break;
        case 13: body_ += "{ uint r = 32u - gcn_popcount(" + scalar(a, i) + "); "; setScalar(d, "r"); body_ += "scc = r != 0u; }"; break;
        case 17: setScalar(d, "gcn_ffbl(~" + scalar(a, i) + ")"); break;
        case 23: setScalar(d, "gcn_ffbh_i32(" + scalar(a, i) + ")"); break;
        case 28: setScalar64(d, scalar64(d, i) + " & ~(1ul << (" + scalar(a, i) + " & 63u))"); break;
        case 30: setScalar64(d, scalar64(d, i) + " | (1ul << (" + scalar(a, i) + " & 63u))"); break;
        case 31: setScalar64(d, hex(pc + 4ull * i.size, "ul")); break; // s_getpc_b64: the next instruction's address
        case 14: case 16: case 18: case 20: case 22: case 24: {
            // On a lane mask (exec, vcc) these count or find lanes of the whole
            // wave, which one lane does not see: refused rather than wrong.
            if (a == 106 || a == 126) return false;
            body_ += "{ ulong X = " + scalar64(a, i) + "; uint lo = uint(X), hi = uint(X >> 32); uint r = ";
            if (i.opcode == 14) body_ += "64u - gcn_popcount(lo) - gcn_popcount(hi); ";
            else if (i.opcode == 16) body_ += "gcn_popcount(lo) + gcn_popcount(hi); ";
            else if (i.opcode == 18) body_ += "~lo != 0u ? gcn_ffbl(~lo) : ~hi != 0u ? 32u + gcn_ffbl(~hi) : 0xffffffffu; ";
            else if (i.opcode == 20) body_ += "lo != 0u ? gcn_ffbl(lo) : hi != 0u ? 32u + gcn_ffbl(hi) : 0xffffffffu; ";
            else if (i.opcode == 22) body_ += "hi != 0u ? gcn_ffbh(hi) : lo != 0u ? 32u + gcn_ffbh(lo) : 0xffffffffu; ";
            else body_ += "(hi == 0u && lo == 0u) || (hi == 0xffffffffu && lo == 0xffffffffu) ? 0xffffffffu : "
                          "int(hi) < 0 ? (~hi != 0u ? gcn_ffbh(~hi) : 32u + gcn_ffbh(~lo)) : (hi != 0u ? gcn_ffbh(hi) : 32u + gcn_ffbh(lo)); ";
            setScalar(d, "r");
            if (i.opcode == 14 || i.opcode == 16) body_ += "scc = r != 0u; ";
            body_ += "}";
            break;
        }
        default: return false;
        }
        return out_.error.empty();
    }
    bool sopc(const Inst& in) {
        const GCNInstruction& i = in.i;
        const std::string x = scalar(i.word0 & 0xff, i), y = scalar((i.word0 >> 8) & 0xff, i);
        static const char* const ops[] = {"==", "!=", ">", ">=", "<", "<="};
        if (i.opcode < 6) body_ += "scc = int(" + x + ") " + ops[i.opcode] + " int(" + y + ");";
        else if (i.opcode < 12) body_ += "scc = " + x + " " + ops[i.opcode - 6] + " " + y + ";";
        else if (i.opcode == 12) body_ += "scc = ((" + x + " >> (" + y + " & 31u)) & 1u) == 0u;";
        else if (i.opcode == 13) body_ += "scc = ((" + x + " >> (" + y + " & 31u)) & 1u) != 0u;";
        else if (i.opcode == 14 || i.opcode == 15)
            body_ += "scc = ((" + scalar64(i.word0 & 0xff, i) + " >> (" + y + " & 63u)) & 1ul) " + (i.opcode == 14 ? "==" : "!=") + " 0ul;";
        else return false;
        return out_.error.empty();
    }
    bool sopp(const Inst& in, std::uint64_t pc, bool& ended) {
        const GCNInstruction& i = in.i;
        const std::uint64_t next = pc + 4ull * i.size;
        auto branch = [&](const std::string& cond) {
            body_ += "pc = (" + cond + ") ? " + std::to_string(index(branchTarget(pc, i))) + "u : " +
                     std::to_string(index(next)) + "u; break;";
            ended = true;
            flowTo(branchTarget(pc, i)); flowTo(next);
        };
        switch (i.opcode) {
        case 10:
            if (out_.lds) { body_ += "gcn_barrier();"; return true; }
            body_ += "/* " + in.name + " */"; return true;
        case 0: case 12: case 13: case 14: case 15: case 16: case 17: case 19: case 20: case 21: case 22:
            body_ += "/* " + in.name + " */"; return true;
        case 1: body_ += "running = false; break;"; ended = true; return true;
        case 2: flowTo(branchTarget(pc, i)); body_ += "pc = " + std::to_string(index(branchTarget(pc, i))) + "u; break;"; ended = true; return true;
        case 4: branch("!" + decide("scc")); return true;
        case 5: branch(decide("scc")); return true;
        case 6: branch("!" + decide(any(s(106) + " != 0u || " + s(107) + " != 0u"))); return true;
        case 7: branch(decide(any(s(106) + " != 0u || " + s(107) + " != 0u"))); return true;
        case 8: branch("!" + decide(any(s(126) + " != 0u || " + s(127) + " != 0u"))); return true;
        case 9: branch(decide(any(s(126) + " != 0u || " + s(127) + " != 0u"))); return true;
        default: return false;
        }
    }
    bool smrd(const Inst& in) {
        const GCNInstruction& i = in.i;
        const unsigned d = (i.word0 >> 15) & 0x7f, base = ((i.word0 >> 9) & 0x3f) * 2;
        if (i.opcode == 30) { setScalar64(d, "0ul"); return out_.error.empty(); }
        if (i.opcode == 29 || i.opcode == 31) { body_ += "/* cache invalidation */"; return true; }
        if ((i.opcode & 7) > 4 || i.opcode > 12) return false;
        static const unsigned counts[] = {1, 2, 4, 8, 16};
        const unsigned count = counts[i.opcode & 7];
        std::string offset;
        if (i.word0 & 0x100) offset = hex(4ull * (i.word0 & 0xff), "ul");
        else if (i.hasLiteral) offset = hex(4ull * i.literal, "ul");
        else offset = "ulong(" + scalar(i.word0 & 0xff, i) + ")";
        // Several dwords are read in a loop after one gcn_locate of the whole
        // span: unrolled, a 16-dword load in copy mode (a range search per
        // dword) made Metal's vertex stage rasterize nothing (Mortal Kombat:
        // Legacy Kollection's matrix VS), while the same function was correct
        // without rasterization.
        const std::string n = std::to_string(count);
        // A pixel program's scalar load runs on every pixel, with a search through
        // the draw's ranges: the value the CPU scan read at this same address comes
        // from the table instead, a load that costs a fraction of it.
        std::string hitOne, hitMany;
        const bool vertex = options_.stage == GCNStage::vertex;
        if (options_.stage == GCNStage::pixel || (vertex && options_.vertexSites)) {
            const std::string at = std::to_string(out_.siteWords) + "u";
            const std::uint32_t site = std::uint32_t(out_.sites.size());
            out_.sites.push_back({4ull * i.word, count, out_.siteWords});
            out_.sites.back().word0 = i.word0; // the table needs no read of the program per draw
            out_.siteWords += 2 + count;
            // The base registers proved: no address to compute, check or search.
            const unsigned regs = i.opcode >= 8 ? 4 : 2;
            bool direct = options_.directLoads && inOrder_ && (i.word0 & 0x100) && base + regs <= 104;
            // A vertex table is rebuilt from the user SGPRs alone, not read by
            // a scan: each of its loads checks its address (a miss reads memory).
            direct = direct && !vertex;
            for (unsigned k = 0; direct && k < regs; ++k) direct = known_[base + k] != 0;
            if (direct) {
                std::array<std::uint32_t, 6> key{i.opcode, i.word0 & 0xff, 0, 0, 0, 0};
                for (unsigned k = 0; k < regs; ++k) key[2 + k] = out_.sites.back().from[k] = known_[base + k];
                const std::uint32_t first = loads_.emplace(key, site).first->second;
                for (unsigned k = 0; k < count; ++k) setScalar(d + k, "gcn_site_word(M, " + at + ", " + std::to_string(k) + "u)");
                for (unsigned k = 0; k < count; ++k) known_[d + k] = 0x1000 + 16 * first + k;
                return out_.error.empty();
            }
            hitOne = "gcn_site_hit(M, " + at + ", a) ? gcn_site_word(M, " + at + ", 0u) : ";
            hitMany = "if (gcn_site_hit(M, " + at + ", a)) { for (uint k = 0u; k < " + n + "u; ++k) w[k] = gcn_site_word(M, " + at + ", k); } else ";
        }
        // A miss reads guest memory through gcn_scalar_words, one copy for all loads.
        const std::string none = "0xfffffffffffffffful";
        if (i.opcode >= 8)
            body_ += "{ ulong o = " + offset + "; ulong a = gcn_u64(" + s(base) + ", " + s(base + 1) + " & 0xfffu) + o; "
                     "uint stride = (" + s(base + 1) + " >> 16) & 0x3fffu; "
                     "ulong lim = stride != 0u ? ulong(" + s(base + 2) + ") * stride : ulong(" + s(base + 2) + "); ";
        else
            body_ += "{ ulong o = 0ul; ulong lim = " + none + "; ulong a = (gcn_u64(" + s(base) + ", " + s(base + 1) + ") & 0xfffffffffffful) + " + offset + "; ";
        if (count == 1) setScalar(d, hitOne + "gcn_scalar_word(M, a, o, lim, gcn_hint)");
        else {
            body_ += "uint w[" + n + "]; " + hitMany + "gcn_scalar_words(M, a, o, lim, " + n + "u, gcn_hint, w); ";
            for (unsigned k = 0; k < count; ++k) setScalar(d + k, "w[" + std::to_string(k) + "]");
        }
        body_ += "}";
        return out_.error.empty();
    }

    // Vector ALU, normalized to VOP3 opcode numbers as in the interpreter.
    bool vector(const Inst& in) {
        const GCNInstruction& i = in.i;
        unsigned op, dst, src[3] = {0, 0, 0};
        unsigned abs = 0, neg = 0, omod = 0, sdst = 106;
        bool clamp = false, vop3 = false;
        const std::uint32_t w = i.word0;
        switch (i.encoding) {
        case GCNEncoding::vop2: op = 256 + i.opcode; dst = (w >> 17) & 0xff; src[0] = w & 0x1ff; src[1] = 256 + ((w >> 9) & 0xff); break;
        case GCNEncoding::vop1: op = 384 + i.opcode; dst = (w >> 17) & 0xff; src[0] = w & 0x1ff; break;
        case GCNEncoding::vopc: op = i.opcode; dst = 0; src[0] = w & 0x1ff; src[1] = 256 + ((w >> 9) & 0xff); break;
        default:
            vop3 = true; op = i.opcode; dst = w & 0xff;
            src[0] = i.word1 & 0x1ff; src[1] = (i.word1 >> 9) & 0x1ff; src[2] = (i.word1 >> 18) & 0x1ff;
            omod = (i.word1 >> 27) & 3; neg = i.word1 >> 29;
            if ((op >= 293 && op <= 298) || op == 365 || op == 366 || op == 374 || op == 375) sdst = (w >> 8) & 0x7f;
            else { abs = (w >> 8) & 7; clamp = (w >> 11) & 1; }
            if (op < 256) sdst = dst;
            break;
        }
        const std::string& name = in.name;
        if (name.empty()) return false;
        const bool floatIn = gcn_detail::endsWith(name, "_f32");
        const bool floatOut = (floatIn && name.compare(0, 5, "v_cmp") != 0 && name != "v_cvt_u32_f32" &&
                               name != "v_cvt_i32_f32" && name != "v_cvt_pkrtz_f16_f32" && name != "v_cvt_flr_i32_f32" &&
                               name != "v_cvt_rpi_i32_f32" && name != "v_frexp_exp_i32_f32" && name != "v_cvt_f16_f32" &&
                               name.compare(0, 8, "v_cvt_pk") != 0) ||
                              name.compare(0, 10, "v_cvt_f32_") == 0;
        auto operand = [&](unsigned n) {
            std::string x = source(src[n], i);
            if (floatIn && ((abs >> n) & 1)) x = "(" + x + " & 0x7fffffffu)";
            if (floatIn && ((neg >> n) & 1)) x = "(" + x + " ^ 0x80000000u)";
            return x;
        };
        const unsigned sources = op < 256 ? 2 : op >= 384 ? 1 : (op >= 320 && op < 384 && vop3) ? 3 : 2;
        std::string load = "uint a = " + operand(0) + "; uint b = " + (sources >= 2 ? operand(1) : std::string("0u")) +
                           "; uint c = " + (sources >= 3 ? operand(2) : std::string("0u")) +
                           "; float fa = gf(a); float fb = gf(b); float fc = gf(c); (void)a; (void)b; (void)c; (void)fa; (void)fb; (void)fc; ";
        // Once the instruction is written, `load` keeps only the operands its
        // expression reads (MSL text: 150 bytes of declarations per instruction
        // were half of a pixel program's source, all parsed by Metal).
        struct Compact {
            std::string& body; std::size_t from; const std::string& load; const std::string operands[3];
            ~Compact() {
                const std::size_t at = body.find(load, from);
                if (at == std::string::npos) return;
                const std::size_t rest = at + load.size();
                auto used = [&](const char* id) {
                    const std::size_t n = std::strlen(id);
                    for (std::size_t k = body.find(id, rest); k != std::string::npos; k = body.find(id, k + 1)) {
                        const bool before = k > 0 && (std::isalnum(static_cast<unsigned char>(body[k - 1])) || body[k - 1] == '_');
                        const bool after = k + n < body.size() && (std::isalnum(static_cast<unsigned char>(body[k + n])) || body[k + n] == '_');
                        if (!before && !after) return true;
                    }
                    return false;
                };
                std::string kept;
                static const char* const names[3][2] = {{"a", "fa"}, {"b", "fb"}, {"c", "fc"}};
                for (unsigned k = 0; k < 3; ++k) {
                    const bool asFloat = used(names[k][1]);
                    if (!asFloat && !used(names[k][0])) continue;
                    kept += std::string("uint ") + names[k][0] + " = " + operands[k] + "; ";
                    if (asFloat) kept += std::string("float ") + names[k][1] + " = gf(" + names[k][0] + "); ";
                }
                body.replace(at, load.size(), kept);
            }
        } compact{body_, body_.size(), load, {operand(0), sources >= 2 ? operand(1) : std::string("0u"), sources >= 3 ? operand(2) : std::string("0u")}};
        const std::string E = ex();
        sregs_.insert(126);
        // A 64-bit float source (gcn_d_make): a VGPR pair, an SGPR pair or a
        // constant (the float constants as doubles, a literal as the high word),
        // with VOP3's abs and neg on the sign bit.
        auto f64 = [&](unsigned n) {
            const unsigned code = src[n];
            std::string x;
            if (code >= 256) x = "gcn_u64(" + v(code - 256) + ", " + v(code - 255) + ")";
            else if (code >= 240 && code <= 247) {
                static const char* const doubles[8] = {"0x3fe0000000000000ul", "0xbfe0000000000000ul", "0x3ff0000000000000ul", "0xbff0000000000000ul",
                                                       "0x4000000000000000ul", "0xc000000000000000ul", "0x4010000000000000ul", "0xc010000000000000ul"};
                x = doubles[code - 240];
            } else if (code == 255) x = "(ulong(" + scalar(code, i) + ") << 32)";
            else x = scalar64(code, i);
            if ((abs >> n) & 1) x = "(" + x + " & 0x7ffffffffffffffful)";
            if ((neg >> n) & 1) x = "(" + x + " ^ 0x8000000000000000ul)";
            return x;
        };
        if (op < 256) { // compares
            const unsigned family = op >> 4, cond = op & 15;
            static const char* const iops[] = {"false", "<", "==", "<=", ">", "!=", ">=", "true"};
            std::string r;
            if (family == 0 || family == 1 || family == 4 || family == 5) r = "gcn_cmpf(" + std::to_string(cond) + "u, fa, fb)";
            else if ((family == 8 || family == 9) && cond == 8) r = "gcn_class(fa, b)";
            else if ((family == 8 || family == 9 || family == 12 || family == 13) && cond < 8) {
                const bool sign = family < 12;
                if (cond == 0) r = "false"; else if (cond == 7) r = "true";
                else r = sign ? "int(a) " + std::string(iops[cond]) + " int(b)" : "a " + std::string(iops[cond]) + " b";
            } else if ((family == 10 || family == 11 || family == 14 || family == 15) && cond < 8) {
                // 64-bit integers: VGPR pairs, SGPR pairs or constants.
                auto wide = [&](unsigned n) {
                    return src[n] >= 256 ? "gcn_u64(" + v(src[n] - 256) + ", " + v(src[n] - 255) + ")" : scalar64(src[n], i);
                };
                if (cond == 0) r = "false"; else if (cond == 7) r = "true";
                else if (family < 14) r = "long(" + wide(0) + ") " + iops[cond] + " long(" + wide(1) + ")";
                else r = "(" + wide(0) + ") " + iops[cond] + " (" + wide(1) + ")";
            } else if (family == 2 || family == 3 || family == 6 || family == 7) {
                r = "gcn_cmpd(" + std::to_string(cond) + "u, " + f64(0) + ", " + f64(1) + ")";
            } else if ((family == 10 || family == 11) && cond == 8) {
                r = "gcn_classd(" + f64(0) + ", " + source(src[1], i) + ")";
            } else return false;
            body_ += "{ bool cr = false; if (" + E + ") { " + load + "cr = " + r + "; } ";
            setScalar64(sdst, "cr ? 1ul : 0ul");
            if (family & 1) { execMayKill_=true; body_ += "s126 = cr ? 1u : 0u; " + s(127) + " = 0u; "; }
            body_ += "}";
            return out_.error.empty();
        }
        // 64-bit floats: a pair result (d64) or a dword (d32).
        {
            std::string d64, d32;
            auto f = [&](unsigned n) { return "gcn_d2f(" + f64(n) + ")"; };
            switch (op) {
            case 384 + 3: d32 = "gcn_d2i(" + f64(0) + ")"; break;
            case 384 + 4: d64 = "gcn_i2d(int(" + source(src[0], i) + "))"; break;
            case 384 + 15: {
                std::string x = f(0);
                if (omod) x = "(" + x + (omod == 1 ? " * 2.0f)" : omod == 2 ? " * 4.0f)" : " * 0.5f)");
                if (clamp) x = "gcn_fmin(gcn_fmax(" + x + ", 0.0f), 1.0f)";
                d32 = "gu(" + x + ")";
                break;
            }
            case 384 + 16: d64 = "gcn_f2d(gf(" + operand(0) + "))"; break;
            case 384 + 21: d32 = "gcn_d2u(" + f64(0) + ")"; break;
            case 384 + 22: d64 = "gcn_u2d(" + source(src[0], i) + ")"; break;
            case 384 + 23: d64 = "gcn_d_round(" + f64(0) + ", 0u)"; break;
            case 384 + 24: d64 = "gcn_d_round(" + f64(0) + ", 2u)"; break;
            case 384 + 25: d64 = "gcn_d_round(" + f64(0) + ", 3u)"; break;
            case 384 + 26: d64 = "gcn_d_round(" + f64(0) + ", 1u)"; break;
            case 384 + 47: case 384 + 48: d64 = "gcn_f2d(1.0f / " + f(0) + ")"; break;
            case 384 + 49: case 384 + 50: d64 = "gcn_f2d(1.0f / gcn_sqrt(" + f(0) + "))"; break;
            case 384 + 52: d64 = "gcn_f2d(gcn_sqrt(" + f(0) + "))"; break;
            case 384 + 60: d32 = "gcn_d_frexp_exp(" + f64(0) + ")"; break;
            case 384 + 61: d64 = "gcn_d_frexp_mant(" + f64(0) + ")"; break;
            case 384 + 62: d64 = "gcn_d_fract(" + f64(0) + ")"; break;
            case 332: case 368: d64 = "gcn_f2d(gcn_fma(" + f(0) + ", " + f(1) + ", " + f(2) + "))"; break; // fma, div_fmas
            case 352: d64 = "gcn_f2d(" + f(2) + " / " + f(1) + ")"; break; // div_fixup: numerator / denominator
            case 356: d64 = "gcn_f2d(" + f(0) + " + " + f(1) + ")"; break;
            case 357: d64 = "gcn_f2d(" + f(0) + " * " + f(1) + ")"; break;
            case 358: d64 = "gcn_d_min(" + f64(0) + ", " + f64(1) + ")"; break;
            case 359: d64 = "gcn_d_max(" + f64(0) + ", " + f64(1) + ")"; break;
            case 360: d64 = "gcn_d_ldexp(" + f64(0) + ", int(" + source(src[1], i) + "))"; break;
            case 366: d64 = f64(0); break; // div_scale: no scaling, VCC 0
            default: break;
            }
            if (!d64.empty()) {
                if (op != 366 && op != 384 + 16 && op != 384 + 4 && op != 384 + 22) {
                    if (omod) d64 = "gcn_d_ldexp(" + d64 + ", " + (omod == 1 ? "1" : omod == 2 ? "2" : "-1") + ")";
                    if (clamp) d64 = "gcn_d_max(gcn_d_min(" + d64 + ", 0x3ff0000000000000ul), 0ul)";
                }
                body_ += "if (" + E + ") { ulong r = " + d64 + "; " + v(dst) + " = uint(r); " + v(dst + 1) + " = uint(r >> 32); }";
                if (op == 366) setScalar64(sdst, "0ul");
                return out_.error.empty();
            }
            if (!d32.empty()) {
                body_ += "if (" + E + ") { " + v(dst) + " = " + d32 + "; }";
                return out_.error.empty();
            }
        }
        if (op == 384 + 2) { setScalar(dst, source(src[0], i)); return out_.error.empty(); } // per-lane approximation
        // v_readlane_b32 (an SGPR from one lane's VGPR): this lane's, like
        // v_readfirstlane. v_writelane_b32 (one lane's VGPR from an SGPR): in a
        // pixel program the quad lane named by the selector's low bits, else
        // every lane (the selected one is not known per lane outside quads).
        if (op == 257) { setScalar(dst, source(src[0], i)); return out_.error.empty(); }
        if (op == 258) {
            const std::string value = source(src[0], i), lane = source(src[1], i);
            if (options_.stage == GCNStage::pixel) body_ += "if (((" + lane + ") & 3u) == L.quadLane) " + v(dst) + " = " + value + ";";
            else body_ += v(dst) + " = " + value + ";";
            return out_.error.empty();
        }
        if (op == 384 + 0 || op == 384 + 65) { body_ += "/* nop */"; return true; }
        // v_movreld_b32 (v[dst + M0] = src0), v_movrels_b32 (dst = v[src0 + M0]),
        // v_movrelsd_b32 (v[dst + M0] = v[src0 + M0]): registers are variables,
        // so M0 selects among the 32 after the base (a small array, as games
        // index them); outside that range a read gives 0 and a write is lost.
        if (op == 384 + 66 || op == 384 + 67 || op == 384 + 68) {
            constexpr unsigned span = 32;
            const bool readRelative = op != 384 + 66, writeRelative = op != 384 + 67;
            if (readRelative && src[0] < 256) return fail("v_movrels from a scalar operand");
            const unsigned from = src[0] - 256;
            std::string code = "{ if (" + E + ") { uint m = " + s(124) + "; uint r = 0u; ";
            if (readRelative) {
                code += "switch (m) { ";
                for (unsigned k = 0; k < span && from + k < 256; ++k) code += "case " + std::to_string(k) + "u: r = " + v(from + k) + "; break; ";
                code += "default: break; } ";
            } else code += "r = " + source(src[0], i) + "; ";
            if (writeRelative) {
                code += "switch (m) { ";
                for (unsigned k = 0; k < span && dst + k < 256; ++k) code += "case " + std::to_string(k) + "u: " + v(dst + k) + " = r; break; ";
                code += "default: break; } ";
            } else code += v(dst) + " = r; ";
            body_ += code + "} }";
            return out_.error.empty();
        }
        std::string expr, carry;
        const std::string cin = (op >= 296 && op <= 298) ? (vop3 ? "(" + scalar64(src[2], i) + " & 1ul)" : "ulong(" + s(106) + " & 1u)") : "0ul";
        const std::string D = v(dst);
        switch (op) {
        case 256: expr = "(" + (vop3 ? "(" + scalar64(src[2], i) + " & 1ul) != 0ul" : "(" + s(106) + " & 1u) != 0u") + ") ? b : a"; break;
        case 259: expr = "gu(fa + fb)"; break;
        case 260: expr = "gu(fa - fb)"; break;
        case 261: expr = "gu(fb - fa)"; break;
        case 262: expr = "(fa == 0.0f || fb == 0.0f) ? " + D + " : gu(fa * fb + gf(" + D + "))"; break; // v_mac_legacy_f32
        case 269: expr = "gu(fa < fb ? fa : fb)"; break;  // v_min_legacy_f32: the second operand when unordered
        case 270: expr = "gu(fa >= fb ? fa : fb)"; break; // v_max_legacy_f32
        case 263: expr = "(fa == 0.0f || fb == 0.0f) ? 0u : gu(fa * fb)"; break;
        case 264: expr = "gu(fa * fb)"; break;
        case 265: expr = "uint(int(a << 8) >> 8) * uint(int(b << 8) >> 8)"; break;
        case 266: expr = "uint(ulong(long(int(a << 8) >> 8) * long(int(b << 8) >> 8)) >> 32)"; break;
        case 267: expr = "(a & 0xffffffu) * (b & 0xffffffu)"; break;
        case 268: expr = "uint((ulong(a & 0xffffffu) * ulong(b & 0xffffffu)) >> 32)"; break;
        case 271: expr = "gu(gcn_fmin(fa, fb))"; break;
        case 272: expr = "gu(gcn_fmax(fa, fb))"; break;
        case 273: expr = "uint(int(a) < int(b) ? int(a) : int(b))"; break;
        case 274: expr = "uint(int(a) > int(b) ? int(a) : int(b))"; break;
        case 275: expr = "a < b ? a : b"; break;
        case 276: expr = "a > b ? a : b"; break;
        case 277: expr = "a >> (b & 31u)"; break;
        case 278: expr = "b >> (a & 31u)"; break;
        case 279: expr = "uint(int(a) >> (b & 31u))"; break;
        case 280: expr = "uint(int(b) >> (a & 31u))"; break;
        case 281: expr = "a << (b & 31u)"; break;
        case 282: expr = "b << (a & 31u)"; break;
        case 283: expr = "a & b"; break;
        case 284: expr = "a | b"; break;
        case 285: expr = "a ^ b"; break;
        case 286: expr = "((1u << (a & 31u)) - 1u) << (b & 31u)"; break;
        case 287: expr = "gu(fa * fb + gf(" + D + "))"; break;
        case 288: expr = "gu(fa * gf(" + hex(i.literal) + ") + fb)"; break;
        case 289: expr = "gu(fa * fb + gf(" + hex(i.literal) + "))"; break;
        case 290: expr = "gcn_popcount(a) + b"; break;
        // v_mbcnt_lo/hi: lanes of the mask below this one, plus b. One lane
        // per invocation: in a pixel quad the lane is its quad position (the
        // usual mbcnt_lo(-1, 0) then mbcnt_hi(-1, ...) lane id gives 0-3),
        // elsewhere 0; no lane is in the high half.
        case 291: expr = "gcn_popcount(a & ((1u << L.quadLane) - 1u)) + b"; break;
        case 292: expr = "b"; break;
        case 293: carry = "ulong t = ulong(a) + ulong(b); r = uint(t); co = uint(t >> 32);"; break;
        case 294: carry = "r = a - b; co = b > a ? 1u : 0u;"; break;
        case 295: carry = "r = b - a; co = a > b ? 1u : 0u;"; break;
        case 296: carry = "ulong t = ulong(a) + ulong(b) + " + cin + "; r = uint(t); co = uint(t >> 32);"; break;
        case 297: carry = "ulong sub = ulong(b) + " + cin + "; r = uint(ulong(a) - sub); co = sub > ulong(a) ? 1u : 0u;"; break;
        case 298: carry = "ulong sub = ulong(a) + " + cin + "; r = uint(ulong(b) - sub); co = sub > ulong(b) ? 1u : 0u;"; break;
        case 299: expr = "gu(gcn_ldexp(fa, int(b)))"; break;
        case 303: expr = "gcn_f16rtz(fa) | (gcn_f16rtz(fb) << 16)"; break;
        case 300: expr = "(" + D + " & ~(0xffu << (8u * (b & 3u)))) | (gcn_minu(gcn_cvt_u32(gcn_rint(fa)), 255u) << (8u * (b & 3u)))"; break;
        case 301: expr = "gcn_pknorm(fa, fb, true)"; break;
        case 302: expr = "gcn_pknorm(fa, fb, false)"; break;
        case 304: expr = "gcn_minu(a, 65535u) | (gcn_minu(b, 65535u) << 16)"; break;
        case 305: expr = "(uint(gcn_maxi(gcn_mini(int(a), 32767), -32768)) & 0xffffu) | (uint(gcn_maxi(gcn_mini(int(b), 32767), -32768)) << 16)"; break;
        case 320: expr = "(fa == 0.0f || fb == 0.0f) ? gu(fc) : gu(fa * fb + fc)"; break;
        case 321: expr = "gu(fa * fb + fc)"; break;
        case 322: expr = "uint(int(a << 8) >> 8) * uint(int(b << 8) >> 8) + c"; break;
        case 323: expr = "(a & 0xffffffu) * (b & 0xffffffu) + c"; break;
        case 324: case 325: case 326: case 327: expr = "gcn_cube(" + std::to_string(op) + "u, fa, fb, fc)"; break;
        case 328: expr = "(c & 31u) != 0u ? (a >> (b & 31u)) & ((1u << (c & 31u)) - 1u) : 0u"; break;
        case 329: expr = "(c & 31u) != 0u ? uint(int(((a >> (b & 31u)) & ((1u << (c & 31u)) - 1u)) << (32u - (c & 31u))) >> (32u - (c & 31u))) : 0u"; break;
        case 330: expr = "(a & b) | (~a & c)"; break;
        case 331: expr = "gu(gcn_fma(fa, fb, fc))"; break;
        case 334: expr = "uint(((ulong(a) << 32) | ulong(b)) >> (c & 31u))"; break;
        case 335: expr = "uint(((ulong(a) << 32) | ulong(b)) >> (8u * (c & 3u)))"; break;
        case 337: expr = "gu(gcn_fmin(gcn_fmin(fa, fb), fc))"; break;
        case 338: expr = "uint(gcn_mini(gcn_mini(int(a), int(b)), int(c)))"; break;
        case 339: expr = "gcn_minu(gcn_minu(a, b), c)"; break;
        case 340: expr = "gu(gcn_fmax(gcn_fmax(fa, fb), fc))"; break;
        case 341: expr = "uint(gcn_maxi(gcn_maxi(int(a), int(b)), int(c)))"; break;
        case 342: expr = "gcn_maxu(gcn_maxu(a, b), c)"; break;
        case 343: expr = "gu(gcn_med3(fa, fb, fc))"; break;
        case 344: expr = "uint(gcn_maxi(gcn_mini(int(a), int(b)), gcn_mini(gcn_maxi(int(a), int(b)), int(c))))"; break;
        case 345: expr = "gcn_maxu(gcn_minu(a, b), gcn_minu(gcn_maxu(a, b), c))"; break;
        case 349: expr = "(a > b ? a - b : b - a) + c"; break;
        case 333: expr = "gcn_lerp_u8(a, b, c)"; break;
        case 346: expr = "gcn_sad_u8(a, b) + c"; break;
        case 347: expr = "(gcn_sad_u8(a, b) << 16) + c"; break;
        case 348: expr = "gcn_sad_u16(a, b) + c"; break;
        case 350: expr = "(c & ~(0xffu << (8u * (b & 3u)))) | (gcn_minu(gcn_cvt_u32(gcn_rint(fa)), 255u) << (8u * (b & 3u)))"; break;
        // Division: v_div_scale never scales (vcc 0), so v_div_fmas is a plain
        // fma and v_div_fixup the IEEE quotient of its numerator and denominator.
        case 351: expr = "gu(fc / fb)"; break;
        case 365: carry = "r = a; co = 0u;"; break;
        case 367: expr = "gu(gcn_fma(fa, fb, fc))"; break;
        case 353: case 354: case 355: {
            if (!vop3) return false;
            const std::string x64 = src[0] >= 256 ? "gcn_u64(" + v(src[0] - 256) + ", " + v(src[0] - 255) + ")" : scalar64(src[0], i);
            const std::string shifted = op == 353 ? "x << n" : op == 354 ? "x >> n" : "ulong(long(x) >> n)";
            body_ += "if (" + E + ") { ulong x = " + x64 + "; uint n = " + operand(1) + " & 63u; ulong t = " + shifted + "; " + D + " = uint(t); " +
                     v(dst + 1) + " = uint(t >> 32); }";
            return out_.error.empty();
        }
        case 361: case 363: expr = "a * b"; break;
        case 362: expr = "uint((ulong(a) * ulong(b)) >> 32)"; break;
        case 364: expr = "uint(gcn_mul_i64(a, b) >> 32)"; break;
        case 374: case 375: {
            if (!vop3) return false;
            const std::string c64 = src[2] >= 256 ? "gcn_u64(" + v(src[2] - 256) + ", " + v(src[2] - 255) + ")" : scalar64(src[2], i);
            const std::string prod = op == 374 ? "ulong(a) * ulong(b)" : "gcn_mul_i64(a, b)";
            body_ += "{ if (" + E + ") { " + load + "ulong t = " + prod + " + " + c64 + "; " + D + " = uint(t); " +
                     v(dst + 1) + " = uint(t >> 32); } ";
            setScalar64(sdst, "0ul");
            body_ += "}";
            return out_.error.empty();
        }
        case 385: expr = "a"; break;
        case 389: expr = "gu(float(int(a)))"; break;
        case 390: expr = "gu(float(a))"; break;
        case 391: expr = "gcn_cvt_u32(fa)"; break;
        case 392: expr = "uint(gcn_cvt_i32(fa))"; break;
        case 394: expr = "gcn_f16rtz(fa)"; break;
        case 395: expr = "gu(gcn_f16(a & 0xffffu))"; break;
        case 396: expr = "uint(gcn_cvt_i32(gcn_floor(fa + 0.5f)))"; break;
        case 397: expr = "uint(gcn_cvt_i32(gcn_floor(fa)))"; break;
        case 398: expr = "gu(float(int(a << 28) >> 28) / 16.0f)"; break;
        case 401: case 402: case 403: case 404: expr = "gu(float((a >> " + std::to_string(8 * (op - 401)) + "u) & 0xffu))"; break;
        case 416: expr = "gu(fa - gcn_floor(fa))"; break;
        case 417: expr = "gu(gcn_trunc(fa))"; break;
        case 418: expr = "gu(gcn_ceil(fa))"; break;
        case 419: expr = "gu(gcn_rint(fa))"; break;
        case 420: expr = "gu(gcn_floor(fa))"; break;
        case 421: expr = "gu(gcn_exp2(fa))"; break;
        case 422: case 423: expr = "gu(gcn_log2(fa))"; break;
        case 424: case 425: case 426: case 427: expr = "gu(1.0f / fa)"; break;
        case 428: case 429: case 430: expr = "gu(1.0f / gcn_sqrt(fa))"; break;
        case 435: expr = "gu(gcn_sqrt(fa))"; break;
        case 437: expr = "gu(gcn_sin(fa * 6.28318530718f))"; break;
        case 438: expr = "gu(gcn_cos(fa * 6.28318530718f))"; break;
        case 439: expr = "~a"; break;
        case 440: expr = "gcn_bfrev(a)"; break;
        case 441: expr = "gcn_ffbh(a)"; break;
        case 442: expr = "gcn_ffbl(a)"; break;
        case 443: expr = "gcn_ffbh_i32(a)"; break;
        case 447: expr = "gcn_frexp_exp(fa)"; break;
        case 448: expr = "gu(gcn_frexp_mant(fa))"; break;
        case 393: expr = "a"; break; // v_mov_fed_b32
        default: return false;
        }
        if (!carry.empty()) {
            body_ += "{ uint co = 0u; if (" + E + ") { " + load + "uint r = 0u; " + carry + " " + D + " = r; } ";
            setScalar64(sdst, "ulong(co)");
            body_ += "}";
            return out_.error.empty();
        }
        std::string result = expr;
        if (floatOut && (clamp || omod)) result = "gcn_finish(" + expr + ", " + std::to_string(omod) + "u, " + (clamp ? "true" : "false") + ")";
        body_ += "if (" + E + ") { " + load + D + " = " + result + "; }";
        return out_.error.empty();
    }

    bool vintrp(const Inst& in) {
        if (options_.stage != GCNStage::pixel) return fail("interpolation outside a pixel program");
        const GCNInstruction& i = in.i;
        const unsigned dst = (i.word0 >> 18) & 0xff, src = i.word0 & 0xff;
        const unsigned attr = (i.word0 >> 10) & 0x3f, chan = (i.word0 >> 8) & 3;
        out_.attributes |= 1u << (attr & 31);
        const std::string at = std::to_string(attr) + "u, " + std::to_string(chan) + "u, ";
        std::string r;
        if (i.opcode == 0) r = "gu(gcn_interp1(L, " + at + "gf(" + v(src) + ")))";
        else if (i.opcode == 1) r = "gu(gcn_interp2(L, " + at + "gf(" + v(src) + "), gf(" + v(dst) + ")))";
        else { r = "gu(gcn_interp_mov(L, " + at + std::to_string(src & 3) + "u))"; out_.flat |= 1u << (attr & 31); }
        body_ += "if (" + std::string(ex()) + ") " + v(dst) + " = " + r + ";";
        sregs_.insert(126);
        return true;
    }
    // LDS in a compute program: the group's words at T, ldsBytes of them
    // usable (outside: reads 0, writes and atomics nothing). Addresses are
    // v[addr] + offset, in bytes; two-address forms use offset0 and offset1 in
    // elements (st64: 64 elements).
    bool ldsAccess(const Inst& in) {
        const GCNInstruction& i = in.i;
        if ((i.word0 >> 17) & 1) return fail("GDS access: " + in.name);
        const unsigned op = i.opcode, addr = i.word1 & 0xff, d0 = (i.word1 >> 8) & 0xff, d1 = (i.word1 >> 16) & 0xff, dst = i.word1 >> 24;
        const unsigned off0 = i.word0 & 0xff, off1 = (i.word0 >> 8) & 0xff, off = i.word0 & 0xffff;
        auto at = [&](unsigned bytes) { return "a + " + std::to_string(bytes) + "u"; };
        std::string b;
        auto store = [&](unsigned bytes, unsigned reg) { b += "gcn_lds_store(T, ldsBytes, " + at(bytes) + ", " + v(reg) + "); "; };
        auto load = [&](unsigned bytes, unsigned reg) { b += v(reg) + " = gcn_lds_load(T, ldsBytes, " + at(bytes) + "); "; };
        if (op == 13) store(off, d0);
        else if (op == 30 || op == 31) b += "gcn_lds_store_bits(T, ldsBytes, " + at(off) + ", " + v(d0) + ", " + (op == 30 ? "8u" : "16u") + "); ";
        else if (op == 14 || op == 15) { const unsigned k = op == 15 ? 256 : 4; store(off0 * k, d0); store(off1 * k, d1); }
        else if (op == 77) { store(off, d0); store(off + 4, d0 + 1); }
        else if (op == 78 || op == 79) {
            const unsigned k = op == 79 ? 512 : 8;
            store(off0 * k, d0); store(off0 * k + 4, d0 + 1); store(off1 * k, d1); store(off1 * k + 4, d1 + 1);
        } else if (op == 54) load(off, dst);
        else if (op >= 57 && op <= 60)
            b += v(dst) + " = gcn_lds_load_bits(T, ldsBytes, " + at(off) + ", " + (op <= 58 ? "8u" : "16u") + ", " + (op == 57 || op == 59 ? "true" : "false") + "); ";
        else if (op == 55 || op == 56) { const unsigned k = op == 56 ? 256 : 4; load(off0 * k, dst); load(off1 * k, dst + 1); }
        else if (op == 118) { load(off, dst); load(off + 4, dst + 1); }
        else if (op == 119 || op == 120) {
            const unsigned k = op == 120 ? 512 : 8;
            load(off0 * k, dst); load(off0 * k + 4, dst + 1); load(off1 * k, dst + 2); load(off1 * k + 4, dst + 3);
        } else if (op <= 11 || op == 16 || (op >= 32 && op <= 43) || op == 45 || op == 48) {
            // Atomics: 0 add, 1 sub, 2 rsub, 3 inc, 4 dec, 5/6 signed min/max,
            // 7/8 unsigned min/max, 9 and, 10 or, 11 xor, 13 exchange, 16
            // compare-store (data0 compared, data1 stored); +32 returns the old value.
            const unsigned kind = op == 45 ? 13 : op & 31;
            const std::string call = "gcn_lds_atomic(T, ldsBytes, " + at(off) + ", " + std::to_string(kind) + "u, " + v(d0) + ", " +
                                     (kind == 16 ? v(d1) : std::string("0u")) + ")";
            b += (op >= 32 ? v(dst) + " = " : std::string()) + call + "; ";
        } else return fail("unsupported LDS access: " + in.name);
        // The address is read before any destination is written.
        body_ += "if (" + std::string(ex()) + ") { uint a = " + v(addr) + "; " + b + "}";
        sregs_.insert(126);
        return out_.error.empty();
    }
    bool ds(const Inst& in) {
        const GCNInstruction& i = in.i;
        const unsigned offset = i.word0 & 0xffff;
        if (i.opcode != 53) {
            // Other LDS accesses in a pixel program (CoD left 3857 draws out over
            // one): no LDS here, so reads and returning atomics give 0 and
            // writes are dropped, rather than losing the draw. Compute still fails.
            if (options_.stage == GCNStage::compute) return ldsAccess(in);
            if (options_.stage != GCNStage::pixel) return fail("LDS access other than a swizzle: " + in.name);
            const unsigned op = i.opcode, dst = i.word1 >> 24;
            unsigned returned = 0;
            if (op == 54 || (op >= 57 && op <= 60)) returned = 1;            // ds_read_b32, u8/i8/u16/i16
            else if (op == 55 || op == 56 || op == 118) returned = 2;        // read2_b32 (st64), read_b64
            else if (op == 119 || op == 120) returned = 4;                   // read2_b64 (st64)
            else if (op >= 32 && op <= 52) returned = 1;                     // 32-bit atomics returning
            else if (op >= 96 && op <= 116) returned = 2;                    // 64-bit atomics returning
            body_ += "/* " + in.name + ": no LDS */";
            if (returned) {
                body_ += " if (" + std::string(ex()) + ") {";
                for (unsigned k = 0; k < returned && dst + k < 256; ++k) body_ += " " + v(dst + k) + " = 0u;";
                body_ += " }";
                sregs_.insert(126);
            }
            ++out_.ldsApproximated;
            return true;
        }
        if (options_.stage != GCNStage::pixel) return fail("quad swizzle outside a pixel program");
        const unsigned dst = i.word1 >> 24, src = i.word1 & 0xff;
        // Quad mode (bit 15): two bits per lane pick the source lane. Bitmask
        // mode: lane = ((lane & and) | or) ^ xor over groups of 32. Only the
        // quad is visible here, so the low two bits of that lane are taken;
        // exact whenever bits 2-4 are kept (and = 1xxx, or = xor = 0 there),
        // the usual case (swaps and broadcasts within a quad).
        std::string pick;
        if (offset & 0x8000) pick = "(" + hex(offset & 0xff) + " >> (2u * L.quadLane)) & 3u";
        else pick = "(((L.quadLane & " + hex(offset & 0x1f) + ") | " + hex((offset >> 5) & 0x1f) + ") ^ " + hex((offset >> 10) & 0x1f) + ") & 3u";
        // Every lane takes part (inactive ones contribute 0), so quads stay converged.
        body_ += "{ uint lane = " + pick + "; uint got = gcn_quad_shuffle(Q, L, " +
                 std::string(ex()) + " ? " + v(src) + " : 0u, lane); if (" + ex() + ") " + v(dst) + " = got; }";
        sregs_.insert(126);
        out_.quad = true;
        return true;
    }
    bool mubuf(const Inst& in) {
        const GCNInstruction& i = in.i;
        const std::uint32_t w = i.word0, w1 = i.word1;
        const unsigned vaddr = w1 & 0xff, vdata = (w1 >> 8) & 0xff, rsrc = ((w1 >> 16) & 0x1f) * 4;
        const bool offen = (w >> 12) & 1, idxen = (w >> 13) & 1;
        if ((w >> 15) & 1) return fail("addr64 buffer access");
        const unsigned op = i.opcode;
        unsigned count = 1;
        const bool store = (op >= 4 && op <= 7) || op == 24 || op == 26 || (op >= 28 && op <= 31);
        // buffer_atomic_* (48-64, 32-bit; no rsub): GCNAtomic kinds 0-15.
        static const int atomicKind[17] = {0, 1, 2, 3, -1, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
        const int atomic = op >= 48 && op <= 64 ? atomicKind[op - 48] : -1;
        if (atomic >= 0) count = 1;
        else if (op <= 3) count = op + 1;
        else if (op >= 4 && op <= 7) count = op - 3;
        else if ((op >= 8 && op <= 12) || op == 24 || op == 26 || op == 28) count = 1;
        else if (op == 13 || op == 29) count = 2; else if (op == 14 || op == 30) count = 4; else if (op == 15 || op == 31) count = 3;
        else return fail("unsupported buffer access");
        // Outside a compute kernel guest memory is read-only: a store or atomic
        // is dropped (an atomic returning its value gives 0), the rest of the
        // program runs. Refusing it lost the whole draw.
        if ((store || atomic >= 0) && options_.stage != GCNStage::compute) {
            const bool returns = atomic >= 0 && ((w >> 14) & 1);
            body_ += "/* " + in.name + " dropped outside a compute program */";
            if (returns) body_ += " if (" + std::string(ex()) + ") " + v(vdata) + " = 0u;";
            sregs_.insert(126);
            return out_.error.empty();
        }
        // tbuffer_*_format (MTBUF, opcodes 0-7 like MUBUF's format ones): the
        // instruction's DFMT (bits 19-22) and NFMT (23-25) replace the V#'s
        // NUM_FORMAT (word 3 bits 12-14) and DATA_FORMAT (15-18).
        std::string word3 = s(rsrc + 3);
        if (i.encoding == GCNEncoding::mtbuf)
            word3 = "((" + word3 + " & ~0x7f000u) | " + std::to_string(((w >> 23) & 7) << 12 | ((w >> 19) & 15) << 15) + "u)";
        const std::string res = "GCNRes4 r = {{" + s(rsrc) + ", " + s(rsrc + 1) + ", " + s(rsrc + 2) + ", " + word3 + "}}; ";
        const std::string index = idxen ? v(vaddr) : "0u", voffset = offen ? v(vaddr + (idxen ? 1 : 0)) : "0u";
        const std::string args = index + ", " + voffset + ", " + scalar(w1 >> 24, i) + ", " + std::to_string(w & 0xfff) + "u, " +
                                 (idxen ? "true" : "false") + ", " + (offen ? "true" : "false");
        body_ += "if (" + std::string(ex()) + ") { " + res;
        if (atomic >= 0) {
            out_.stores = true;
            const bool returns = (w >> 14) & 1, swap = atomic == 1 || atomic == 13;
            body_ += std::string(returns ? v(vdata) + " = " : "") + "gcn_buffer_atomic(M, r, " + args + ", " + std::to_string(atomic) + "u, " + v(vdata) +
                     ", " + (swap ? v(vdata + 1) : std::string("0u")) + "); }";
            sregs_.insert(126);
            return out_.error.empty();
        }
        if (store) {
            out_.stores = true;
            if (op <= 7) {
                body_ += "gcn_buffer_store_format(M, r, " + args + ", uint4(";
                for (unsigned c = 0; c < 4; ++c) body_ += (c < count ? v(vdata + c) : std::string("0u")) + (c < 3 ? ", " : "), ");
                body_ += std::to_string(count) + "u); }";
            } else if (op == 24 || op == 26) {
                body_ += "gcn_buffer_store_bytes(M, r, " + args + ", " + v(vdata) + ", " + (op == 24 ? "1u" : "2u") + "); }";
            } else {
                for (unsigned c = 0; c < count; ++c)
                    body_ += "gcn_buffer_store_dword(M, r, " + args + ", " + std::to_string(c) + "u, " + v(vdata + c) + "); ";
                body_ += "}";
            }
            sregs_.insert(126);
            return out_.error.empty();
        }
        if (op <= 3) {
            body_ += "uint4 f = gcn_buffer_format(M, r, " + args + "); ";
            for (unsigned c = 0; c < count; ++c) body_ += v(vdata + c) + " = f[" + std::to_string(c) + "]; ";
        } else if (op >= 8 && op <= 11) { // ubyte, sbyte, ushort, sshort
            body_ += v(vdata) + " = gcn_buffer_bytes(M, r, " + args + ", " + (op <= 9 ? "1u" : "2u") + ", " + (op & 1 ? "true" : "false") + "); ";
        } else {
            for (unsigned c = 0; c < count; ++c)
                body_ += v(vdata + c) + " = gcn_buffer_dword(M, r, " + args + ", " + std::to_string(c) + "u); ";
        }
        body_ += "}";
        sregs_.insert(126);
        return out_.error.empty();
    }
    bool mimg(const Inst& in) {
        const GCNInstruction& i = in.i;
        const std::uint32_t w = i.word0, w1 = i.word1;
        const unsigned vaddr = w1 & 0xff, vdata = (w1 >> 8) & 0xff;
        const unsigned rsrc = ((w1 >> 16) & 0x1f) * 4, samp = ((w1 >> 21) & 0x1f) * 4, dmask = (w >> 8) & 15;
        const unsigned raw = i.opcode;
        // image_gather4* (64-95) address like the matching image_sample*
        // (32-63); image_sample_cd* (104-111) like image_sample_d*.
        const bool gather = gcn_detail::imageGather(raw);
        unsigned op = gather ? raw - 32 : raw;
        if (raw >= 104 && raw < 112) op = 34 + ((raw & 2) ? 8 : 0) + (raw >= 108 ? 16 : 0);
        unsigned first = 0;
        // Address order: offset (_O), bias (_B), depth reference (_C),
        // derivatives (_D, 2D: four), coordinates.
        const bool compare = (op >= 40 && op < 48) || (op >= 56 && op < 64);
        const unsigned base = op & ~16u;
        if (base == 37 || base == 38 || base == 45 || base == 46) first = 1;
        const bool offset = op >= 48 && op < 64;
        if (offset) first += 1;
        const unsigned reference = first;
        if (compare) first += 1;
        if (base == 34 || base == 35 || base == 42 || base == 43) first += 4;
        std::string res = "GCNRes8 t = {{";
        for (unsigned n = 0; n < 8; ++n) res += s(rsrc + n) + (n < 7 ? ", " : "}}; ");
        // DA: an array or cube, its slice (or face) after the coordinates.
        const bool array = (w >> 14) & 1;
        if (array && op >= 32 && op < 64 && vaddr + first + 2 < 256) res += "t = gcn_slice(t, gf(" + v(vaddr + first + 2) + ")); ";
        else if (array && op <= 2 && vaddr + 2 < 256) res += "t = gcn_slice(t, float(" + v(vaddr + 2) + ")); ";
        if (options_.stage == GCNStage::compute && (gather || (op >= 32 && op < 64))) res += "t = gcn_compute_linear(t); ";
        std::string call;
        if (gather) {
            unsigned component = 0;
            while (component < 3 && !((dmask >> component) & 1)) ++component;
            res += "GCNRes4 sm = {{" + s(samp) + ", " + s(samp + 1) + ", " + s(samp + 2) + ", " + s(samp + 3) + "}}; ";
            call = "gcn_gather4(M, t, sm, " + std::string(((w >> 12) & 1) ? "true" : "false") + ", gf(" +
                   v(vaddr + first) + "), gf(" + v(vaddr + first + 1) + "), " +
                   (offset ? v(vaddr) : std::string("0u")) + ", " + std::to_string(component) + "u, " +
                   (compare ? "true, gf(" + v(vaddr + reference) + ")" : "false, 0.0f") + ")";
        } else if (op >= 32 && op < 64) {
            res += "GCNRes4 sm = {{" + s(samp) + ", " + s(samp + 1) + ", " + s(samp + 2) + ", " + s(samp + 3) + "}}; ";
            const std::string unorm = (w & 0x1000u) ? "true" : "false";
            std::string u = "gf(" + v(vaddr + first) + ")", y = "gf(" + v(vaddr + first + 1) + ")";
            // Only 3D textures use the third coordinate. DA already accounts
            // for the array slice or cube face, which _O does not displace.
            std::string z;
            if (!compare && !array && vaddr + first + 2 < 256) z = "gf(" + v(vaddr + first + 2) + ")";
            if (offset) {
                res += "uint offset = " + v(vaddr) + "; bool un = " + unorm + " || ((sm.d[0] >> 15) & 1u) != 0u; ";
                u = "gcn_offset_coordinate(" + u + ", (t.d[2] & 0x3fffu) + 1u, un, offset)";
                y = "gcn_offset_coordinate(" + y + ", ((t.d[2] >> 14) & 0x3fffu) + 1u, un, offset >> 8)";
                if (!z.empty()) z = "gcn_offset_coordinate(" + z + ", (t.d[4] & 0x1fffu) + 1u, un, offset >> 16)";
            }
            if (compare)
                call = "gcn_sample_compare(M, t, sm, " + unorm + ", " + u + ", " + y + ", gf(" + v(vaddr + reference) + "))";
            else if (const std::string picked = array ? std::string() : pick(rsrc, samp); !picked.empty())
                call = "gcn_sample_pick(M, t, sm, " + picked + ", " + unorm + ", " + u + ", " + y + (z.empty() ? "" : ", " + z) + ")";
            else
                call = "gcn_sample(M, t, sm, " + unorm + ", " + u + ", " + y + (z.empty() ? "" : ", " + z) + ")";
        } else if (op == 0 || op == 1) {
            // image_load_mip currently uses the base level, like image_load.
            body_ += "if (" + std::string(ex()) + ") { " + res + "uint4 c = gcn_image_load_words(M, t, " +
                     v(vaddr) + ", " + v(vaddr + 1) + (options_.stage == GCNStage::compute ? ", true); " : ", false); ");
            for (unsigned n = 0, out = 0; n < 4; ++n)
                if ((dmask >> n) & 1) body_ += v(vdata + out++) + " = c[" + std::to_string(n) + "]; ";
            body_ += "}";
            sregs_.insert(126);
            return out_.error.empty();
        } else if (op == 2) {
            call = std::string(options_.stage == GCNStage::compute ? "gcn_image_load_linear" : "gcn_image_load") + "(M, t, " +
                   v(vaddr) + ", " + v(vaddr + 1) + ")";
        } else if (op == 96) {
            // image_get_lod: level 0 (MaxPS4 textures have no mip chain).
            body_ += "if (" + std::string(ex()) + ") { ";
            for (unsigned n = 0, out = 0; n < 4; ++n)
                if ((dmask >> n) & 1) body_ += v(vdata + out++) + " = 0u; ";
            body_ += "}";
            return out_.error.empty();
        } else if (op == 8 || op == 9) {
            // image_store(_mip): the enabled components, in order, from vdata.
            if (options_.stage != GCNStage::compute) { body_ += "/* " + in.name + " dropped outside a compute program */"; return out_.error.empty(); }
            out_.stores = true;
            body_ += "if (" + std::string(ex()) + ") { " + res + "gcn_image_store(M, t, " + v(vaddr) + ", " + v(vaddr + 1) + ", uint4(";
            for (unsigned n = 0, in = 0; n < 4; ++n)
                body_ += ((dmask >> n) & 1 ? v(vdata + in++) : std::string("0u")) + (n < 3 ? ", " : "), ");
            body_ += std::to_string(dmask) + "u); }";
            sregs_.insert(126);
            return out_.error.empty();
        } else if (op == 14) {
            // image_get_resinfo: integer sizes, not texels.
            body_ += "if (" + std::string(ex()) + ") { " + res + "uint4 c = gcn_image_resinfo(t, " + v(vaddr) + "); ";
            for (unsigned n = 0, out = 0; n < 4; ++n)
                if ((dmask >> n) & 1) body_ += v(vdata + out++) + " = c[" + std::to_string(n) + "]; ";
            body_ += "}";
            sregs_.insert(126);
            return out_.error.empty();
        } else if (gcn_detail::imageAtomic(op)) {
            // image_atomic_* on a 2D image of 32-bit texels (its x, y in vaddr),
            // the GCNAtomic kinds of buffer_atomic_*: in compute kernels only,
            // dropped elsewhere (a returning one gives 0) like stores.
            static const unsigned kinds[17] = {0, 1, 2, 3, 0, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
            const unsigned kind = kinds[op - 15];
            const bool returns = (w >> 13) & 1, swap = kind == 1 || kind == 13;
            if (options_.stage != GCNStage::compute) {
                body_ += "/* " + in.name + " dropped outside a compute program */";
                if (returns) body_ += " if (" + std::string(ex()) + ") " + v(vdata) + " = 0u;";
                sregs_.insert(126);
                return out_.error.empty();
            }
            out_.stores = true;
            body_ += "if (" + std::string(ex()) + ") { " + res + (returns ? v(vdata) + " = " : std::string()) + "gcn_image_atomic(M, t, " + v(vaddr) + ", " +
                     v(vaddr + 1) + ", " + std::to_string(kind) + "u, " + v(vdata) + ", " + (swap ? v(vdata + 1) : std::string("0u")) + "); }";
            sregs_.insert(126);
            return out_.error.empty();
        } else return fail("unsupported image access " + in.name + " (opcode " + std::to_string(raw) + ")");
        body_ += "if (" + std::string(ex()) + ") { " + res + "float4 c = " + call + "; ";
        if (gather) {
            for (unsigned n = 0; n < 4; ++n) body_ += v(vdata + n) + " = gu(c[" + std::to_string(n) + "]); ";
        } else {
            for (unsigned n = 0, out = 0; n < 4; ++n)
                if ((dmask >> n) & 1) body_ += v(vdata + out++) + " = gu(c[" + std::to_string(n) + "]); ";
        }
        body_ += "}";
        sregs_.insert(126);
        return out_.error.empty();
    }
    bool exportOp(const Inst& in) {
        const GCNInstruction& i = in.i;
        const unsigned target = (i.word0 >> 4) & 0x3f, enable = i.word0 & 15;
        const bool compressed = (i.word0 >> 10) & 1, done = (i.word0 >> 11) & 1;
        std::string r[4];
        for (unsigned c = 0; c < 4; ++c) r[c] = v((i.word1 >> (8 * c)) & 0xff);
        std::string value;
        if (compressed) value = "float4(gcn_f16(" + r[0] + " & 0xffffu), gcn_f16(" + r[0] + " >> 16), gcn_f16(" + r[1] +
                                " & 0xffffu), gcn_f16(" + r[1] + " >> 16))";
        else {
            value = "float4(";
            for (unsigned c = 0; c < 4; ++c)
                value += ((enable >> c) & 1 ? "gf(" + r[c] + ")" : std::string(c == 3 ? "1.0f" : "0.0f")) + (c < 3 ? ", " : ")");
        }
        const std::string E = ex();
        sregs_.insert(126);
        if (target < 8) {
            out_.colors |= 1u << target;
            body_ += "if (" + E + ") { L.color[" + std::to_string(target) + "] = " + value + "; L.colorWritten |= " +
                     std::to_string(1u << target) + "u; }";
            if (done) body_ += " else L.killed = true;";
        } else if (target == 8 || target == 9) {
            // MRTZ (8): a depth/stencil export, approximated by the
            // rasterized depth; like NULL (9) it still ends the pixel.
            if (done) body_ += "if (!" + E + ") L.killed = true;";
        } else if (target == 12) { out_.position = true; body_ += "L.pos = " + value + ";"; }
        else if (target >= 32 && target < 64) {
            out_.params |= 1u << (target - 32);
            body_ += "L.param[" + std::to_string(target - 32) + "] = " + value + ";";
        } else if (target >= 13 && target <= 15) {
            body_ += "/* auxiliary position export ignored */";
        } else return fail("export target " + std::to_string(target));
        return true;
    }
};

inline GCNTranslation translateGCN(const GCNMemory& memory, std::uint64_t entry, const GCNTranslateOptions& options) {
    return GCNTranslator(memory, options).translate(entry);
}

// The Metal kernel gcn_compute around a translated compute program (after
// gcnMetalPrelude()). Buffers: 0 guest memory, writable: one window at
// `base` or rangeCount copied ranges, as for draws; 1 GCNDispatchState. COMPUTE_PGM_RSRC2 (rsrc2) enables the thread group ids,
// which follow the user SGPRs, and the thread id components beyond x.
// With `lds` (GCNTranslation::lds): threadgroup memory 0 holds 16 bytes for
// gcn_group_any, then the program's LDS, of `ldsBytes` (the state's last
// 32-bit word before the ranges) bytes.
// `dirty`: buffer(2) holds one bit per 4 KiB page of the memory buffer, set
// by the kernel's stores (GCNMemory::dirty): only those pages go back to
// guest memory, not every buffer the kernel may store to (CoD's kernels
// copied 16 MiB back each, 252 GB in a session). It also takes the slot
// buffers (buffer(5) up, GCN_SLOT_PARAMS): large ranges read and stored in
// place, in guest memory itself.
// Between gcnMetalPrelude() and a compute program's source, with
// gcnMetalComputeEntry(..., deviceVote true): its group votes go to device
// memory (buffer(3), a word per thread group), the LDS alone in threadgroup memory.
inline std::string gcnDeviceVote() { return "#define gcn_group_any(T, b) gcn_group_any_device(M.vote, b)\n"; }
// `deviceVote` (with lds): threadgroup memory 0 holds only the program's LDS,
// and buffer(3) one vote word per thread group (gcnDeviceVote).
// `native` (a prelude with native textures): the dispatch's GCNNativeTexture at buffer(4).
inline std::string gcnMetalComputeEntry(const std::string& name, bool lds = false, bool dirty = false, bool deviceVote = false, bool native = false) {
    return "struct GCNDispatchState { ulong base; ulong size; uint user[16]; uint userCount; uint rsrc2; uint rangeCount; uint ldsBytes; ulong ranges[48]; };\n"
           "kernel void gcn_compute(uint3 group [[threadgroup_position_in_grid]], uint3 local [[thread_position_in_threadgroup]],\n"
           "    device uchar* mem [[buffer(0)]], constant GCNDispatchState& D [[buffer(1)]]" +
           // Writable slots (GCN_SLOT_PARAMS are a draw's, read only).
           std::string(dirty ? ", device atomic_uint* gcn_dirty [[buffer(2)]], device uchar* x0 [[buffer(5)]], device uchar* x1 [[buffer(6)]],\n"
                               "    device uchar* x2 [[buffer(7)]], device uchar* x3 [[buffer(8)]], device uchar* x4 [[buffer(9)]], device uchar* x5 [[buffer(10)]]" : "") +
           std::string(lds ? ", threadgroup atomic_uint* gcn_group [[threadgroup(0)]]" : "") +
           std::string(lds && deviceVote ? ", device atomic_uint* gcn_votes [[buffer(3)]], uint3 gcn_groups [[threadgroups_per_grid]]" : "") +
           std::string(native ? ", constant GCNNativeTexture& N [[buffer(4)]]" : "") + ") {\n"
           "    GCNLane L; gcn_lane_init(L);\n"
           "    uint n = min(D.userCount, 16u);\n"
           "    for (uint k = 0u; k < n; ++k) L.user[k] = D.user[k];\n"
           "    if ((D.rsrc2 & 0x80u) != 0u && n < 20u) L.user[n++] = group.x;\n"
           "    if ((D.rsrc2 & 0x100u) != 0u && n < 20u) L.user[n++] = group.y;\n"
           "    if ((D.rsrc2 & 0x200u) != 0u && n < 20u) L.user[n++] = group.z;\n"
           "    L.vinit[0] = local.x; L.vinit[1] = local.y; L.vinit[2] = local.z;\n" +
           std::string(native ? "    GCNMemory M = { mem, D.base, D.size, D.ranges, D.rangeCount, &N }; GCNQuad Q = { 0u };\n"
                              : "    GCNMemory M = { mem, D.base, D.size, D.ranges, D.rangeCount }; GCNQuad Q = { 0u };\n") +
           std::string(dirty ? "    M.dirty = gcn_dirty; M.s = GCNSlots GCN_SLOT_ARGS;\n" : "") +
           std::string(lds && deviceVote ? "    M.vote = gcn_votes + (group.z * gcn_groups.y + group.y) * gcn_groups.x + group.x;\n" : "") +
           "    " + name + (!lds ? "(L, M, Q);\n}\n" : deviceVote ? "(L, M, Q, gcn_group, D.ldsBytes);\n}\n" : "(L, M, Q, gcn_group + 4, D.ldsBytes);\n}\n");
}

// One past the highest bit set in `bits` (at least 1): an array size.
inline unsigned gcnHighestUsed(std::uint32_t bits) { unsigned n = 1; while (n < 32 && (bits >> n)) ++n; return n; }
// The Metal build of GCNShaderRuntime.hpp: put it before translated programs.
// `params`, `attrs` and `colors` size the lane's parameter, attribute and
// colour arrays: one past the highest the library's programs use. A lane
// sized for 32 of each (1.3 KiB per invocation) made Metal's vertex stage
// rasterize nothing for some programs in copy mode.
inline std::string gcnMetalPrelude(bool nativeTextures = false, unsigned params = 32, unsigned attrs = 32, unsigned colors = 8) {
    std::string text = "#define GCN_PARAMS " + std::to_string(params ? params : 1) + "u\n#define GCN_ATTRS " +
                       std::to_string(attrs ? attrs : 1) + "u\n#define GCN_COLORS " + std::to_string(colors ? colors : 1) + "u\n";
    text += R"MSL(#include <metal_stdlib>
using namespace metal;
#define GCN_NATIVE_TEXTURES 0
#define GCN_THREAD thread
#define GCN_FN inline
// Rarely taken runtime paths kept out of line (one copy, called), for the compile cost.
#define GCN_OUTLINE __attribute__((noinline))
struct GCNRes8 { uint d[8]; };
struct GCNRes4 { uint d[4]; };
#if GCN_NATIVE_TEXTURES
// Up to eight of a draw's T#s viewed as Metal textures (a video's Y, U and V
// planes, a deferred light's G-buffer); `enabled` marks texture k valid (bit
// k for 0-3, k + 4 for 4-7) and its Metal sampler (bit 4 + k, k + 8), built
// on the CPU from S# `sdesc` (the one the draw samples it with).
struct GCNNativeTexture {
    texture2d<float> image [[id(0)]];
    uint enabled [[id(1)]];
    uint4 low [[id(2)]];
    uint4 high [[id(3)]];
    texture2d<float> image1 [[id(4)]];
    uint4 low1 [[id(5)]];
    uint4 high1 [[id(6)]];
    texture2d<float> image2 [[id(7)]];
    uint4 low2 [[id(8)]];
    uint4 high2 [[id(9)]];
    sampler samp [[id(10)]];
    sampler samp1 [[id(11)]];
    sampler samp2 [[id(12)]];
    uint4 sdesc [[id(13)]];
    uint4 sdesc1 [[id(14)]];
    uint4 sdesc2 [[id(15)]];
    texture2d<float> image3 [[id(16)]];
    uint4 low3 [[id(17)]];
    uint4 high3 [[id(18)]];
    sampler samp3 [[id(19)]];
    uint4 sdesc3 [[id(20)]];
    texture2d<float> image4 [[id(21)]];
    uint4 low4 [[id(22)]];
    uint4 high4 [[id(23)]];
    sampler samp4 [[id(24)]];
    uint4 sdesc4 [[id(25)]];
    texture2d<float> image5 [[id(26)]];
    uint4 low5 [[id(27)]];
    uint4 high5 [[id(28)]];
    sampler samp5 [[id(29)]];
    uint4 sdesc5 [[id(30)]];
    texture2d<float> image6 [[id(31)]];
    uint4 low6 [[id(32)]];
    uint4 high6 [[id(33)]];
    sampler samp6 [[id(34)]];
    uint4 sdesc6 [[id(35)]];
    texture2d<float> image7 [[id(36)]];
    uint4 low7 [[id(37)]];
    uint4 high7 [[id(38)]];
    sampler samp7 [[id(39)]];
    uint4 sdesc7 [[id(40)]];
    // With `enabled` bit 24: the game's size of slot k's image (xy for even k,
    // zw for odd) when it is a target rendered smaller, 0 for its own size.
    uint4 guest01 [[id(41)]];
    uint4 guest23 [[id(42)]];
    uint4 guest45 [[id(43)]];
    uint4 guest67 [[id(44)]];
};
#endif
// Large ranges live in buffers of their own (buffer(5) up), shared by the
// draws of a submission: a range offset's bits 48 and up select one (0: p).
#define GCN_SLOTS 6u
struct GCNSlots { device const uchar* x[GCN_SLOTS]; };
#define GCN_SLOT_PARAMS , device const uchar* x0 [[buffer(5)]], device const uchar* x1 [[buffer(6)]], device const uchar* x2 [[buffer(7)]], \
    device const uchar* x3 [[buffer(8)]], device const uchar* x4 [[buffer(9)]], device const uchar* x5 [[buffer(10)]]
#define GCN_SLOT_ARGS { { x0, x1, x2, x3, x4, x5 } }
struct GCNMemory { device const uchar* p; ulong base; ulong size; constant ulong* ranges; uint count;
#if GCN_NATIVE_TEXTURES
    constant GCNNativeTexture* native;
#endif
    GCNSlots s;
    constant uint* u; // The draw's table of scalar values, or null.
    device atomic_uint* dirty; // A kernel's stored pages, one bit per 4 KiB (gcnMetalComputeEntry), or null.
    device atomic_uint* vote;  // This thread group's gcn_group_any_device word, or null (gcnMetalComputeEntry).
};
GCN_FN device const uchar* gcn_at(GCNMemory M, ulong o) {
    uint k = uint(o >> 48); o &= 0xfffffffffffful;
    // Constant indices only: a variable one puts the slot table in thread memory,
    // which made every load of every pixel slow.
    return (k == 0u ? M.p : k == 1u ? M.s.x[0] : k == 2u ? M.s.x[1] : k == 3u ? M.s.x[2] :
            k == 4u ? M.s.x[3] : k == 5u ? M.s.x[4] : M.s.x[5]) + o;
}
struct GCNQuad { uint unused; };
// A compute program's LDS (GCNTranslation::lds): the group's words, every
// access atomic so that atomics and plain accesses mix; the 16 bytes before
// T hold gcn_group_any's vote.
#define GCN_TG threadgroup
typedef atomic_uint gcn_lds_word;
GCN_FN void gcn_barrier() { threadgroup_barrier(mem_flags::mem_threadgroup); }
GCN_FN bool gcn_group_any(threadgroup atomic_uint* T, bool b) {
    threadgroup atomic_uint* vote = T - 4;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    atomic_store_explicit(vote, 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (b) atomic_fetch_or_explicit(vote, 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    return atomic_load_explicit(vote, memory_order_relaxed) != 0u;
}
// The same vote in device memory, one word per thread group, for a program
// whose LDS takes all of Metal's threadgroup memory (32 KiB: Sleeping Dogs'
// city kernel was refused for the 16 bytes above). gcnDeviceVote() sends the
// program's gcn_group_any calls here.
GCN_FN bool gcn_group_any_device(device atomic_uint* vote, bool b) {
    threadgroup_barrier(mem_flags::mem_device | mem_flags::mem_threadgroup);
    atomic_store_explicit(vote, 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_device | mem_flags::mem_threadgroup);
    if (b) atomic_fetch_or_explicit(vote, 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_device | mem_flags::mem_threadgroup);
    return atomic_load_explicit(vote, memory_order_relaxed) != 0u;
}
GCN_FN bool gcn_lds_inside(uint bytes, uint a) { return a < bytes && bytes - a >= 4u; }
GCN_FN uint gcn_lds_load(threadgroup atomic_uint* T, uint bytes, uint a) {
    a &= ~3u;
    return gcn_lds_inside(bytes, a) ? atomic_load_explicit(T + (a >> 2), memory_order_relaxed) : 0u;
}
GCN_FN void gcn_lds_store(threadgroup atomic_uint* T, uint bytes, uint a, uint value) {
    a &= ~3u;
    if (gcn_lds_inside(bytes, a)) atomic_store_explicit(T + (a >> 2), value, memory_order_relaxed);
}
GCN_FN uint gcn_lds_load_bits(threadgroup atomic_uint* T, uint bytes, uint a, uint bits, bool sign) {
    uint r = (gcn_lds_load(T, bytes, a) >> ((a & 3u) * 8u)) & ((1u << bits) - 1u);
    if (sign && ((r >> (bits - 1u)) & 1u) != 0u) r |= ~((1u << bits) - 1u);
    return r;
}
GCN_FN void gcn_lds_store_bits(threadgroup atomic_uint* T, uint bytes, uint a, uint value, uint bits) {
    uint w = a & ~3u;
    if (!gcn_lds_inside(bytes, w)) return;
    uint shift = (a & 3u) * 8u, mask = ((1u << bits) - 1u) << shift;
    atomic_fetch_and_explicit(T + (w >> 2), ~mask, memory_order_relaxed);
    atomic_fetch_or_explicit(T + (w >> 2), (value << shift) & mask, memory_order_relaxed);
}
// The old value; `kind` as GCNTranslator::ldsAccess.
GCN_FN uint gcn_lds_atomic(threadgroup atomic_uint* T, uint bytes, uint a, uint kind, uint data, uint data2) {
    a &= ~3u;
    if (!gcn_lds_inside(bytes, a)) return 0u;
    threadgroup atomic_uint* p = T + (a >> 2);
    threadgroup atomic_int* q = (threadgroup atomic_int*)p;
    switch (kind) {
    case 0u: return atomic_fetch_add_explicit(p, data, memory_order_relaxed);
    case 1u: return atomic_fetch_sub_explicit(p, data, memory_order_relaxed);
    case 5u: return uint(atomic_fetch_min_explicit(q, int(data), memory_order_relaxed));
    case 6u: return uint(atomic_fetch_max_explicit(q, int(data), memory_order_relaxed));
    case 7u: return atomic_fetch_min_explicit(p, data, memory_order_relaxed);
    case 8u: return atomic_fetch_max_explicit(p, data, memory_order_relaxed);
    case 9u: return atomic_fetch_and_explicit(p, data, memory_order_relaxed);
    case 10u: return atomic_fetch_or_explicit(p, data, memory_order_relaxed);
    case 11u: return atomic_fetch_xor_explicit(p, data, memory_order_relaxed);
    case 13u: return atomic_exchange_explicit(p, data, memory_order_relaxed);
    default: break;
    }
    uint old = atomic_load_explicit(p, memory_order_relaxed);
    for (;;) {
        uint next = kind == 2u ? data - old : kind == 3u ? (old >= data ? 0u : old + 1u) :
                    kind == 4u ? ((old == 0u || old > data) ? data : old - 1u) : kind == 16u ? (old == data ? data2 : old) : old;
        if (atomic_compare_exchange_weak_explicit(p, &old, next, memory_order_relaxed, memory_order_relaxed)) return old;
    }
}
struct GCNLane {
    uint user[20]; uint vinit[24]; bool exec; uint quadLane;
    float4 attr[GCN_ATTRS];
    float4 pos; float4 param[GCN_PARAMS]; float4 color[GCN_COLORS]; uint colorWritten; bool killed;
};
GCN_FN void gcn_clear(thread GCNLane& L) {
    for (uint k = 0u; k < 20u; ++k) L.user[k] = 0u;
    for (uint k = 0u; k < 24u; ++k) L.vinit[k] = 0u;
    for (uint k = 0u; k < GCN_ATTRS; ++k) L.attr[k] = float4(0.0f);
    for (uint k = 0u; k < GCN_PARAMS; ++k) L.param[k] = float4(0.0f);
    for (uint k = 0u; k < GCN_COLORS; ++k) L.color[k] = float4(0.0f);
    L.pos = float4(0.0f); L.exec = true; L.quadLane = 0u; L.colorWritten = 0u; L.killed = false;
}
// gcn_clear without attr/param/color: zeroing those arrays for every pixel
// was most of a full-screen draw's GPU time (GCNShaderCostMetalTest). Entry
// points set the attributes a program reads and clear what it exports.
GCN_FN void gcn_lane_init(thread GCNLane& L) {
    for (uint k = 0u; k < 20u; ++k) L.user[k] = 0u;
    for (uint k = 0u; k < 24u; ++k) L.vinit[k] = 0u;
    L.pos = float4(0.0f); L.exec = true; L.quadLane = 0u; L.colorWritten = 0u; L.killed = false;
}
// Per-draw state at buffer(1): guest memory at buffer(0) is either one window
// starting at guest address `base` (rangeCount 0) or rangeCount copied ranges
// as (guest start, length, offset in the buffer) triples; user SGPRs of each
// stage; GCN_DRAW_* flags.
// posScale: the game's pixels per pixel of a target rendered smaller (GCN_DRAW_SCALED).
struct GCNDrawState { ulong base; ulong size; uint vsUser[16]; uint psUser[17]; uint flags; uint rangeCount; float posScale; ulong ranges[48]; uint stepRate[2]; };
#define GCN_DRAW_RECT_LIST 1u
#define GCN_DRAW_FLIP_Y 2u
#define GCN_DRAW_SITES 4u
#define GCN_DRAW_INDEXED 8u
#define GCN_DRAW_VS_SITES 16u
#define GCN_DRAW_SCALED 32u
GCN_FN float gf(uint x) { return as_type<float>(x); }
GCN_FN uint gu(float f) { return as_type<uint>(f); }
GCN_FN ulong gcn_u64(uint lo, uint hi) { return ulong(lo) | (ulong(hi) << 32); }
GCN_FN ulong gcn_mul_i64(uint a, uint b) { return ulong(long(int(a)) * long(int(b))); }
GCN_FN float gcn_floor(float x) { return floor(x); }
GCN_FN float gcn_ceil(float x) { return ceil(x); }
GCN_FN float gcn_trunc(float x) { return trunc(x); }
GCN_FN float gcn_rint(float x) { return rint(x); }
GCN_FN float gcn_exp2(float x) { return precise::exp2(x); }
GCN_FN float gcn_log2(float x) { return precise::log2(x); }
GCN_FN float gcn_sqrt(float x) { return precise::sqrt(x); }
GCN_FN float gcn_sin(float x) { return precise::sin(x); }
GCN_FN float gcn_cos(float x) { return precise::cos(x); }
GCN_FN float gcn_fmin(float a, float b) { return fmin(a, b); }
GCN_FN float gcn_fmax(float a, float b) { return fmax(a, b); }
GCN_FN float gcn_fma(float a, float b, float c) { return fma(a, b, c); }
GCN_FN float gcn_ldexp(float a, int e) { return ldexp(a, e); }
GCN_FN bool gcn_isnan(float a) { return isnan(a); }
GCN_FN float gcn_med3(float a, float b, float c) { return gcn_fmax(gcn_fmin(a, b), gcn_fmin(gcn_fmax(a, b), c)); }
GCN_FN uint gcn_popcount(uint v) { return popcount(v); }
GCN_FN uint gcn_bfrev(uint a) { return reverse_bits(a); }
GCN_FN uint gcn_ffbh(uint a) { return a == 0u ? 0xffffffffu : clz(a); }
GCN_FN uint gcn_ffbl(uint a) { return a == 0u ? 0xffffffffu : ctz(a); }
GCN_FN uint gcn_ffbh_i32(uint a) { uint m = int(a) < 0 ? ~a : a; return m == 0u ? 0xffffffffu : clz(m); }
// Ranges are sorted and disjoint (PM4ResourceScan): the last one starting at
// or before `a` is the only one that can hold it.
GCN_FN uint gcn_range(GCNMemory M, ulong a) {
    uint k = 0u;
    while (k + 1u < M.count && a >= M.ranges[3u * (k + 1u)]) ++k;
    return k;
}
GCN_FN bool gcn_locate(GCNMemory M, ulong a, ulong n, thread ulong& offset) {
    if (M.count == 0u) {
        if (a < M.base || a - M.base > M.size || M.size - (a - M.base) < n) return false;
        offset = a - M.base; return true;
    }
    uint k = gcn_range(M, a);
    ulong start = M.ranges[3u * k]; ulong length = M.ranges[3u * k + 1u];
    if (a >= start && a - start <= length && length - (a - start) >= n) { offset = M.ranges[3u * k + 2u] + (a - start); return true; }
    return false;
}
// gcn_locate for a program's scalar loads, which read the same few buffers in
// turn: `hint` is the range the last one found, tried before searching.
GCN_FN bool gcn_locate_hint(GCNMemory M, ulong a, ulong n, thread ulong& offset, thread uint& hint) {
    if (M.count == 0u) return gcn_locate(M, a, n, offset);
    ulong start = M.ranges[3u * hint]; ulong length = M.ranges[3u * hint + 1u];
    if (a < start || a - start > length || length - (a - start) < n) {
        hint = gcn_range(M, a);
        start = M.ranges[3u * hint]; length = M.ranges[3u * hint + 1u];
        if (a < start || a - start > length || length - (a - start) < n) return false;
    }
    offset = M.ranges[3u * hint + 2u] + (a - start);
    return true;
}
GCN_FN uint gcn_ld32(GCNMemory M, ulong a) { ulong o = 0ul; if (!gcn_locate(M, a, 4ul, o)) return 0u; return *(device const uint*)gcn_at(M, o); }
GCN_FN uint gcn_ld32_hint(GCNMemory M, ulong a, thread uint& hint) { ulong o = 0ul; if (!gcn_locate_hint(M, a, 4ul, o, hint)) return 0u; return *(device const uint*)gcn_at(M, o); }
// The scan read this load at this address: its words are in the table.
GCN_FN bool gcn_site_hit(GCNMemory M, uint at, ulong a) { return M.u && (ulong(M.u[at]) | ulong(M.u[at + 1u]) << 32) == a; }
GCN_FN uint gcn_site_word(GCNMemory M, uint at, uint k) { return M.u[at + 2u + k]; }
GCN_FN uint gcn_ld16(GCNMemory M, ulong a) { ulong o = 0ul; if (!gcn_locate(M, a, 2ul, o)) return 0u; return uint(*(device const ushort*)gcn_at(M, o)); }
GCN_FN uint gcn_ld8(GCNMemory M, ulong a) { ulong o = 0ul; if (!gcn_locate(M, a, 1ul, o)) return 0u; return uint(*gcn_at(M, o)); }
// Only used with an image span already validated by gcn_locate.
GCN_FN uint gcn_packed32(GCNMemory M, ulong o) { return *(device const uint*)gcn_at(M, o); }
GCN_FN uint gcn_packed16(GCNMemory M, ulong o) { return uint(*(device const ushort*)gcn_at(M, o)); }
GCN_FN uint gcn_packed8(GCNMemory M, ulong o) { return uint(*gcn_at(M, o)); }
// Stores, from compute kernels only, whose memory buffer (never a slot) is writable.
// The pages of `n` bytes stored at memory-buffer offset `o` (gcnMetalComputeEntry's
// `dirty`): read first, most stores land on a page already marked.
GCN_FN void gcn_mark_page(device atomic_uint* dirty, uint page) {
    device atomic_uint* word = dirty + (page >> 5);
    const uint bit = 1u << (page & 31u);
    if ((atomic_load_explicit(word, memory_order_relaxed) & bit) == 0u) atomic_fetch_or_explicit(word, bit, memory_order_relaxed);
}
GCN_FN void gcn_mark(GCNMemory M, ulong o, ulong n) {
    if (!M.dirty || (o >> 48) != 0ul) return; // a slot: stored in place
    gcn_mark_page(M.dirty, uint(o >> 12));
    if (((o + n - 1ul) >> 12) != (o >> 12)) gcn_mark_page(M.dirty, uint((o + n - 1ul) >> 12));
}
GCN_FN void gcn_st32(GCNMemory M, ulong a, uint v) { ulong o = 0ul; if (gcn_locate(M, a, 4ul, o)) { *(device uint*)gcn_at(M, o) = v; gcn_mark(M, o, 4ul); } }
// A 32-bit atomic on guest memory (compute kernels: their memory buffer is
// writable), the value before it returned; 0 and nothing done outside the
// draw's ranges or unaligned. `kind`: GCNAtomic (see gcn_buffer_atomic).
GCN_FN float gcn_atomic_float(uint kind, float old, float src) { return kind == 14u ? min(old, src) : max(old, src); }
GCN_FN uint gcn_atomic32(GCNMemory M, ulong a, uint kind, uint src, uint cmp) {
    ulong o = 0ul;
    if ((a & 3ul) != 0ul || !gcn_locate(M, a, 4ul, o)) return 0u;
    gcn_mark(M, o, 4ul);
    device atomic_uint* p = (device atomic_uint*)gcn_at(M, o);
    device atomic_int* q = (device atomic_int*)gcn_at(M, o);
    switch (kind) {
    case 0u: return atomic_exchange_explicit(p, src, memory_order_relaxed);
    case 2u: return atomic_fetch_add_explicit(p, src, memory_order_relaxed);
    case 3u: return atomic_fetch_sub_explicit(p, src, memory_order_relaxed);
    case 4u: return uint(atomic_fetch_min_explicit(q, int(src), memory_order_relaxed));
    case 5u: return atomic_fetch_min_explicit(p, src, memory_order_relaxed);
    case 6u: return uint(atomic_fetch_max_explicit(q, int(src), memory_order_relaxed));
    case 7u: return atomic_fetch_max_explicit(p, src, memory_order_relaxed);
    case 8u: return atomic_fetch_and_explicit(p, src, memory_order_relaxed);
    case 9u: return atomic_fetch_or_explicit(p, src, memory_order_relaxed);
    case 10u: return atomic_fetch_xor_explicit(p, src, memory_order_relaxed);
    default: break;
    }
    // Compare-and-swap (1, 13 by float value) and read-modify-write loops.
    uint old = atomic_load_explicit(p, memory_order_relaxed);
    for (uint tries = 0u; tries < 1024u; ++tries) {
        uint next = old;
        if (kind == 1u) { if (old != cmp) return old; next = src; }
        else if (kind == 13u) { if (as_type<float>(old) != as_type<float>(cmp)) return old; next = src; }
        else if (kind == 11u) next = old >= src ? 0u : old + 1u;
        else if (kind == 12u) next = (old == 0u || old > src) ? src : old - 1u;
        else if (kind == 14u || kind == 15u) next = as_type<uint>(gcn_atomic_float(kind, as_type<float>(old), as_type<float>(src)));
        else return old;
        if (atomic_compare_exchange_weak_explicit(p, &old, next, memory_order_relaxed, memory_order_relaxed)) return old;
    }
    return old;
}
GCN_FN void gcn_st16(GCNMemory M, ulong a, uint v) { ulong o = 0ul; if (gcn_locate(M, a, 2ul, o)) { *(device ushort*)gcn_at(M, o) = ushort(v); gcn_mark(M, o, 2ul); } }
GCN_FN void gcn_st8(GCNMemory M, ulong a, uint v) { ulong o = 0ul; if (gcn_locate(M, a, 1ul, o)) { *(device uchar*)gcn_at(M, o) = uchar(v); gcn_mark(M, o, 1ul); } }
#if GCN_NATIVE_TEXTURES
// Which of the draw's Metal textures (0 to 7) views T# `t`, or -1. The CPU
// binds only T#s it can serve (nativeTexture): any format it bound matches.
// A list of formats here (8_8_8_8, 5_6_5, 8, BC7) had left out the colour
// targets in other formats (a 16-bit float scene, read back as guest memory
// that never holds it), BC1-5 and the micro-tiled images the CPU decoded.
GCN_FN int gcn_native_match(GCNMemory M, GCNRes8 t) {
    if (!M.native || M.native->enabled == 0u) return -1;
    const uint4 low = uint4(t.d[0],t.d[1],t.d[2],t.d[3]), high = uint4(t.d[4],t.d[5],t.d[6],t.d[7]);
    const uint enabled = M.native->enabled;
    if ((enabled & 1u) && all(M.native->low == low) && all(M.native->high == high)) return 0;
    if ((enabled & 2u) && all(M.native->low1 == low) && all(M.native->high1 == high)) return 1;
    if ((enabled & 4u) && all(M.native->low2 == low) && all(M.native->high2 == high)) return 2;
    if ((enabled & 8u) && all(M.native->low3 == low) && all(M.native->high3 == high)) return 3;
    if ((enabled & 0x100u) && all(M.native->low4 == low) && all(M.native->high4 == high)) return 4;
    if ((enabled & 0x200u) && all(M.native->low5 == low) && all(M.native->high5 == high)) return 5;
    if ((enabled & 0x400u) && all(M.native->low6 == low) && all(M.native->high6 == high)) return 6;
    if ((enabled & 0x800u) && all(M.native->low7 == low) && all(M.native->high7 == high)) return 7;
    return -1;
}
// 5_6_5 viewed as B5G6R5Unorm: GCN's first component is the low 5 bits, Metal's blue.
GCN_FN float4 gcn_native_order(GCNRes8 t, float4 value) {
    return ((t.d[1] >> 20) & 63u) == 16u ? float4(value.b, value.g, value.r, 1.0f) : value;
}
// The game's size of slot k's image: its own, or the target's before renderScale.
GCN_FN uint2 gcn_native_guest(GCNMemory M, int k, texture2d<float> image) {
    if ((M.native->enabled & 0x1000000u) != 0u) {
        const uint4 g = k < 2 ? M.native->guest01 : k < 4 ? M.native->guest23 : k < 6 ? M.native->guest45 : M.native->guest67;
        const uint2 v = (k & 1) != 0 ? g.zw : g.xy;
        if (v.x != 0u) return v;
    }
    return uint2(image.get_width(), image.get_height());
}
// A texel in the game's coordinates (`g`: its size), of a smaller image the nearest.
GCN_FN bool gcn_native_read(texture2d<float> image, GCNRes8 t, int x, int y, uint2 g, thread float4& value) {
    if (x < 0 || y < 0 || uint(x) >= g.x || uint(y) >= g.y) return false;
    const uint2 size = uint2(image.get_width(), image.get_height());
    const uint2 at = all(size == g) ? uint2(x, y) : uint2(uint(x) * size.x / g.x, uint(y) * size.y / g.y);
    value = gcn_native_order(t, image.read(at));
    return true;
}
// The whole sample filtered by Metal's sampler (one sample instruction: the
// CPU built it from this S#), 8-bit filtering, within a level of GCN's own. A
// colour target can be wider than the T# reading it (1344 for 1332: tile
// alignment): clamped addressing then stops at the T#'s last texel, wrapping
// would need the T#'s own edge. False: gcn_sample filters itself.
// `g`: the image's size in the game's pixels (gcn_native_guest), which a
// normalized coordinate of a smaller target needs no change for.
GCN_FN bool gcn_native_uv(uint2 g, bool usable, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v, thread float2& uv) {
    const uint w = (t.d[2] & 0x3fffu) + 1u, h = ((t.d[2] >> 14) & 0x3fffu) + 1u;
    const uint iw = g.x, ih = g.y;
    if (!usable || iw < w || ih < h) return false;
    const bool un = unorm || ((s.d[0] >> 15) & 1u) != 0u;
    if (iw == w && ih == h) {
        uv = un ? float2(u / float(w), v / float(h)) : float2(u, v);
        return true;
    }
    // Larger than the T#: each axis clamped (stops at the T#'s last texel) or
    // wrapped (folded into the T#'s size; a filter at the seam reads the
    // target's padding row instead of the first one). Mirrored: not here.
    const uint cx = s.d[0] & 7u, cy = (s.d[0] >> 3) & 7u;
    if ((cx != 0u && cx != 2u) || (cy != 0u && cy != 2u)) return false;
    const float2 size = float2(float(w), float(h));
    float2 texel = un ? float2(u, v) : float2(u, v) * size;
    if (cx == 2u) texel.x = clamp(texel.x, 0.5f, size.x - 0.5f); else texel.x -= floor(texel.x / size.x) * size.x;
    if (cy == 2u) texel.y = clamp(texel.y, 0.5f, size.y - 0.5f); else texel.y -= floor(texel.y / size.y) * size.y;
    uv = texel / float2(float(iw), float(ih));
    return true;
}
// One sample instruction at the coordinates gcn_native_uv gives (each sample
// site inlines this: a sample per way of reaching the texture was one more).
GCN_FN bool gcn_native_filter(texture2d<float> image, uint2 g, sampler q, bool usable, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v,
                              thread float4& value) {
    float2 uv;
    if (!gcn_native_uv(g, usable, t, s, unorm, u, v, uv)) return false;
    value = gcn_native_order(t, image.sample(q, uv, level(0.0f)));
    return true;
}
#endif
GCN_FN bool gcn_native_texel(GCNMemory M, GCNRes8 t, int x, int y, thread float4& value) {
#if GCN_NATIVE_TEXTURES
    const int k = gcn_native_match(M, t);
    if (k < 0) return false;
    switch (k) {
    case 0: return gcn_native_read(M.native->image, t, x, y, gcn_native_guest(M, 0, M.native->image), value);
    case 1: return gcn_native_read(M.native->image1, t, x, y, gcn_native_guest(M, 1, M.native->image1), value);
    case 2: return gcn_native_read(M.native->image2, t, x, y, gcn_native_guest(M, 2, M.native->image2), value);
    case 3: return gcn_native_read(M.native->image3, t, x, y, gcn_native_guest(M, 3, M.native->image3), value);
    case 4: return gcn_native_read(M.native->image4, t, x, y, gcn_native_guest(M, 4, M.native->image4), value);
    case 5: return gcn_native_read(M.native->image5, t, x, y, gcn_native_guest(M, 5, M.native->image5), value);
    case 6: return gcn_native_read(M.native->image6, t, x, y, gcn_native_guest(M, 6, M.native->image6), value);
    default: return gcn_native_read(M.native->image7, t, x, y, gcn_native_guest(M, 7, M.native->image7), value);
    }
#else
    return false;
#endif
}
GCN_FN bool gcn_native_sample(GCNMemory M, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v, thread float4& value) {
#if GCN_NATIVE_TEXTURES
    const int k = gcn_native_match(M, t);
    if (k < 0) return false;
    const uint4 sd = uint4(s.d[0], s.d[1], s.d[2], s.d[3]);
    const uint4 want = k == 0 ? M.native->sdesc : k == 1 ? M.native->sdesc1 : k == 2 ? M.native->sdesc2 : k == 3 ? M.native->sdesc3 :
                       k == 4 ? M.native->sdesc4 : k == 5 ? M.native->sdesc5 : k == 6 ? M.native->sdesc6 : M.native->sdesc7;
    const bool usable = ((M.native->enabled >> uint(k < 4 ? 4 + k : 8 + k)) & 1u) != 0u && all(sd == want);
    // The texture and sampler chosen first, one filter: a filter per case had
    // made each sample eight (MK1's PS 1800: compile 433 -> 380 ms, first draw
    // 4.6 -> 3.7 s, frame 17.5 -> 16.9 ms on the CI's GPU, same pixels).
    texture2d<float> image = k == 0 ? M.native->image : k == 1 ? M.native->image1 : k == 2 ? M.native->image2 : k == 3 ? M.native->image3 :
                             k == 4 ? M.native->image4 : k == 5 ? M.native->image5 : k == 6 ? M.native->image6 : M.native->image7;
    sampler q = k == 0 ? M.native->samp : k == 1 ? M.native->samp1 : k == 2 ? M.native->samp2 : k == 3 ? M.native->samp3 :
                k == 4 ? M.native->samp4 : k == 5 ? M.native->samp5 : k == 6 ? M.native->samp6 : M.native->samp7;
    return gcn_native_filter(image, gcn_native_guest(M, k, image), q, usable, t, s, unorm, u, v, value);
#else
    return false;
#endif
}
// gcn_native_sample with a depth coordinate. A 3D image (T# TYPE 10, CoD's
// 32x32x32 colour grading table) is bound as its slices side by side in one
// 2D texture (nativeTexture): the two slices around the depth coordinate
// filtered by Metal's sampler, x kept inside its slice, then blended
// (nearest: one slice). Any other type as gcn_native_sample, from the same
// texture choice: two calls made each three-coordinate sample choose among
// the eight slots twice (every non-array sample has three coordinates).
GCN_FN bool gcn_native_sample3(GCNMemory M, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v, float w, thread float4& value) {
#if GCN_NATIVE_TEXTURES
    const int k = gcn_native_match(M, t);
    if (k < 0) return false;
    const uint4 sd = uint4(s.d[0], s.d[1], s.d[2], s.d[3]);
    const uint4 want = k == 0 ? M.native->sdesc : k == 1 ? M.native->sdesc1 : k == 2 ? M.native->sdesc2 : k == 3 ? M.native->sdesc3 :
                       k == 4 ? M.native->sdesc4 : k == 5 ? M.native->sdesc5 : k == 6 ? M.native->sdesc6 : M.native->sdesc7;
    const bool usable = ((M.native->enabled >> uint(k < 4 ? 4 + k : 8 + k)) & 1u) != 0u && all(sd == want);
    texture2d<float> image = k == 0 ? M.native->image : k == 1 ? M.native->image1 : k == 2 ? M.native->image2 : k == 3 ? M.native->image3 :
                             k == 4 ? M.native->image4 : k == 5 ? M.native->image5 : k == 6 ? M.native->image6 : M.native->image7;
    sampler q = k == 0 ? M.native->samp : k == 1 ? M.native->samp1 : k == 2 ? M.native->samp2 : k == 3 ? M.native->samp3 :
                k == 4 ? M.native->samp4 : k == 5 ? M.native->samp5 : k == 6 ? M.native->samp6 : M.native->samp7;
    // One sample instruction for a 2D image, a second for a 3D one's next
    // slice: inlined at each sample site, the 2D and 3D paths had four.
    const bool volume = (t.d[3] >> 28) == 10u;
    float2 uv = float2(0.0f), next = float2(0.0f);
    float blend = 0.0f;
    if (!volume) {
        if (!gcn_native_uv(gcn_native_guest(M, k, image), usable, t, s, unorm, u, v, uv)) return false;
    } else {
        const uint width = (t.d[2] & 0x3fffu) + 1u, height = ((t.d[2] >> 14) & 0x3fffu) + 1u, depth = (t.d[4] & 0x1fffu) + 1u;
        if (!usable || image.get_width() != width * depth || image.get_height() != height) return false;
        const bool un = unorm || ((s.d[0] >> 15) & 1u) != 0u;
        const bool linear = ((s.d[2] >> 20) & 3u) == 1u || ((s.d[2] >> 22) & 3u) == 1u;
        const float fw = float(width), fd = float(depth);
        const float x = clamp(un ? u : u * fw, 0.5f, fw - 0.5f), y = un ? v / float(height) : v;
        float z = (un ? w : w * fd) - (linear ? 0.5f : 0.0f);
        const float k0 = floor(z);
        blend = linear ? z - k0 : 0.0f;
        const float s0 = clamp(k0, 0.0f, fd - 1.0f), s1 = clamp(k0 + 1.0f, 0.0f, fd - 1.0f);
        uv = float2((s0 * fw + x) / (fw * fd), y);
        next = float2((s1 * fw + x) / (fw * fd), y);
    }
    float4 a = image.sample(q, uv, level(0.0f));
    if (volume) {
        const float4 b = image.sample(q, next, level(0.0f));
        a = a + (b - a) * blend;
    }
    value = gcn_native_order(t, a);
    return true;
#else
    return false;
#endif
}
// Attributes arrive interpolated by Metal: p1 is a no-op, p2 the value.
GCN_FN float gcn_interp1(thread GCNLane& L, uint attr, uint chan, float i) { return 0.0f; }
GCN_FN float gcn_interp2(thread GCNLane& L, uint attr, uint chan, float j, float previous) { return L.attr[min(attr, GCN_ATTRS - 1u)][chan & 3u]; }
GCN_FN float gcn_interp_mov(thread GCNLane& L, uint attr, uint chan, uint select) { return L.attr[min(attr, GCN_ATTRS - 1u)][chan & 3u]; }
GCN_FN bool gcn_quad_any(thread GCNQuad& Q, thread GCNLane& L, bool b) { return quad_any(b); }
GCN_FN uint gcn_quad_shuffle(thread GCNQuad& Q, thread GCNLane& L, uint value, uint lane) { return quad_shuffle(value, ushort(lane)); }
)MSL";
    static const char* const shared =
#define GCN_SHARED_SOURCE(...) #__VA_ARGS__
#include "GCNShaderRuntimeShared.inc"
#undef GCN_SHARED_SOURCE
        ;
    if (nativeTextures) {
        const std::string flag = "#define GCN_NATIVE_TEXTURES 0";
        text.replace(text.find(flag), flag.size(), "#define GCN_NATIVE_TEXTURES 1");
    }
    // gcn_native_pick and gcn_sample_pick (GCNTranslator::pick), after gcn_sample.
    static const char* const picks = R"MSL(
// `ok`: Metal samples this T# (gcn_native_uv's cases, decided here); `iw`, `ih`
// the image, `w`, `h` the T#; `cx`, `cy` its clamp (2) or wrap (0) when larger.
// plain: the T#'s swizzle is x, y, z, w and its order RGBA (the draw's picks: no swizzle to apply).
struct GCNPick { int k; bool ok; bool sunorm; bool exact; uint cx; uint cy; float w; float h; float iw; float ih; bool plain; };
GCN_FN GCNPick gcn_native_pick(GCNMemory M, GCNRes8 t, GCNRes4 s) {
    GCNPick p = { -1, false, false, true, 0u, 0u, 1.0f, 1.0f, 1.0f, 1.0f, false };
#if GCN_NATIVE_TEXTURES
    const int k = gcn_native_match(M, t);
    // A 3D image (two samples, slices side by side) as gcn_sample.
    if (k < 0 || (t.d[3] >> 28) == 10u) return p;
    const uint4 sd = uint4(s.d[0], s.d[1], s.d[2], s.d[3]);
    const uint4 want = k == 0 ? M.native->sdesc : k == 1 ? M.native->sdesc1 : k == 2 ? M.native->sdesc2 : k == 3 ? M.native->sdesc3 :
                       k == 4 ? M.native->sdesc4 : k == 5 ? M.native->sdesc5 : k == 6 ? M.native->sdesc6 : M.native->sdesc7;
    const bool usable = ((M.native->enabled >> uint(k < 4 ? 4 + k : 8 + k)) & 1u) != 0u && all(sd == want);
    texture2d<float> image = k == 0 ? M.native->image : k == 1 ? M.native->image1 : k == 2 ? M.native->image2 : k == 3 ? M.native->image3 :
                             k == 4 ? M.native->image4 : k == 5 ? M.native->image5 : k == 6 ? M.native->image6 : M.native->image7;
    const uint w = (t.d[2] & 0x3fffu) + 1u, h = ((t.d[2] >> 14) & 0x3fffu) + 1u;
    const uint2 g = gcn_native_guest(M, k, image);
    const uint iw = g.x, ih = g.y;
    p.k = k; p.sunorm = ((s.d[0] >> 15) & 1u) != 0u; p.exact = iw == w && ih == h;
    p.cx = s.d[0] & 7u; p.cy = (s.d[0] >> 3) & 7u;
    p.w = float(w); p.h = float(h); p.iw = float(iw); p.ih = float(ih);
    p.ok = usable && iw >= w && ih >= h && (p.exact || ((p.cx == 0u || p.cx == 2u) && (p.cy == 0u || p.cy == 2u)));
#endif
    return p;
}
// The draw's own pick (GCNTranslation::picks), the same for every pixel.
GCN_FN bool gcn_pick_ready(GCNMemory M, uint at) { return M.u && (M.u[at] & 1u) != 0u; }
GCN_FN GCNPick gcn_pick_at(GCNMemory M, uint at) {
    const uint f = M.u[at];
    GCNPick p = { int(M.u[at + 1u]), (f & 2u) != 0u, (f & 4u) != 0u, (f & 8u) != 0u, M.u[at + 2u], M.u[at + 3u],
                  as_type<float>(M.u[at + 4u]), as_type<float>(M.u[at + 5u]), as_type<float>(M.u[at + 6u]), as_type<float>(M.u[at + 7u]), (f & 16u) != 0u };
    return p;
}
#if GCN_NATIVE_TEXTURES
// gcn_native_sample with the choice made: the same coordinates (gcn_native_uv).
GCN_FN float4 gcn_sample_picked(GCNMemory M, GCNRes8 t, GCNPick p, bool unorm, float u, float v) {
    const bool un = unorm || p.sunorm;
    float2 uv;
    if (p.exact) uv = un ? float2(u / p.w, v / p.h) : float2(u, v);
    else {
        const float2 size = float2(p.w, p.h);
        float2 texel = un ? float2(u, v) : float2(u, v) * size;
        if (p.cx == 2u) texel.x = clamp(texel.x, 0.5f, size.x - 0.5f); else texel.x -= floor(texel.x / size.x) * size.x;
        if (p.cy == 2u) texel.y = clamp(texel.y, 0.5f, size.y - 0.5f); else texel.y -= floor(texel.y / size.y) * size.y;
        uv = texel / float2(p.iw, p.ih);
    }
    const int k = p.k;
    texture2d<float> image = k == 0 ? M.native->image : k == 1 ? M.native->image1 : k == 2 ? M.native->image2 : k == 3 ? M.native->image3 :
                             k == 4 ? M.native->image4 : k == 5 ? M.native->image5 : k == 6 ? M.native->image6 : M.native->image7;
    sampler q = k == 0 ? M.native->samp : k == 1 ? M.native->samp1 : k == 2 ? M.native->samp2 : k == 3 ? M.native->samp3 :
                k == 4 ? M.native->samp4 : k == 5 ? M.native->samp5 : k == 6 ? M.native->samp6 : M.native->samp7;
    const float4 sampled = image.sample(q, uv, level(0.0f));
    return p.plain ? sampled : gcn_texture_swizzle(t, gcn_native_order(t, sampled));
}
#endif
// What Metal cannot sample, out of line: one copy of gcn_sample for all the
// program's picked sites. Inlined at each, it kept the eight-way choice in
// every sample (no gain measured with it).
GCN_OUTLINE float4 gcn_sample_unpicked(GCNMemory M, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v) { return gcn_sample(M, t, s, unorm, u, v); }
GCN_OUTLINE float4 gcn_sample_unpicked3(GCNMemory M, GCNRes8 t, GCNRes4 s, bool unorm, float u, float v, float w) { return gcn_sample(M, t, s, unorm, u, v, w); }
GCN_FN float4 gcn_sample_pick(GCNMemory M, GCNRes8 t, GCNRes4 s, GCNPick p, bool unorm, float u, float v) {
#if GCN_NATIVE_TEXTURES
    if (p.ok) return gcn_sample_picked(M, t, p, unorm, u, v);
#endif
    return gcn_sample_unpicked(M, t, s, unorm, u, v);
}
GCN_FN float4 gcn_sample_pick(GCNMemory M, GCNRes8 t, GCNRes4 s, GCNPick p, bool unorm, float u, float v, float w) {
#if GCN_NATIVE_TEXTURES
    if (p.ok) return gcn_sample_picked(M, t, p, unorm, u, v);
#endif
    return gcn_sample_unpicked3(M, t, s, unorm, u, v, w);
}
)MSL";
    return text + shared + "\n" + picks;
}

// Metal entry points gcn_vertex and gcn_fragment around a translated vertex
// and pixel program (their sources must follow gcnMetalPrelude()). Buffers:
// 0 the guest memory window, 1 GCNDrawState, 2 (vertex) the vertex indices.
// Vertex invocation n runs the VS on indices[n]; with GCN_DRAW_RECT_LIST, six
// invocations per three indices draw each rectangle, its fourth corner being
// v1 + v2 - v0 (the VS runs on the three given corners); GCN_DRAW_FLIP_Y
// negates clip-space y. psInputAddr is SPI_PS_INPUT_ADDR and inputCntl
// SPI_PS_INPUT_CNTL_0..31, read when the pipeline is built. The fragment
// returns colour target 0.
// Parameters the pixel program reads flat (bit N: VS parameter N), from the
// attributes it reads and SPI_PS_INPUT_CNTL.
inline std::uint32_t gcnFlatParams(const GCNTranslation& ps, const std::uint32_t inputCntl[32]) {
    std::uint32_t flatParams = 0;
    for (unsigned a = 0; a < 32; ++a)
        if (((ps.attributes >> a) & 1) && ((ps.flat >> a) & 1) && !(inputCntl[a] & 0x20)) flatParams |= 1u << (inputCntl[a] & 0x1f);
    return flatParams;
}
// The stages' interface: the position and the vertex program's parameters.
// Both stages declare it the same way, whether in one library or two.
inline std::string gcnMetalVaryings(std::uint32_t params, std::uint32_t flatParams) {
    std::string s = "struct GCNVaryings {\n    float4 position [[position]];\n";
    for (unsigned p = 0; p < 32; ++p)
        if ((params >> p) & 1)
            s += "    float4 p" + std::to_string(p) + " [[user(locn" + std::to_string(p) + ")" + ((flatParams >> p) & 1 ? ", flat" : "") + "]];\n";
    s += "};\n";
    return s;
}
// The native texture table (GCNNativeTexture, buffer 3) passed down to the programs.
inline std::string gcnMetalNativeEntry(std::string s) {
    auto replace = [&](const std::string& from, const std::string& to) {
        for (std::size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size()) s.replace(at, from.size(), to);
    };
    replace("constant GCNDrawState& D) {", "constant GCNDrawState& D, constant GCNNativeTexture& N) {");
    replace("device const uint* indices [[buffer(2)]] GCN_SLOT_PARAMS) {", "device const uint* indices [[buffer(2)]], constant GCNNativeTexture& N [[buffer(3)]] GCN_SLOT_PARAMS) {");
    replace("constant GCNDrawState& D [[buffer(1)]] GCN_SLOT_PARAMS) {", "constant GCNDrawState& D [[buffer(1)]], constant GCNNativeTexture& N [[buffer(3)]] GCN_SLOT_PARAMS) {");
    replace("iid, mem, S, D)", "iid, mem, S, D, N)");
    replace("D.rangeCount }", "D.rangeCount, &N }");
    return s;
}
// The vertex stage after gcnMetalVaryings: gcn_run_vertex and gcn_vertex.
inline std::string gcnMetalVertexPart(const GCNTranslation& vs, const std::string& vsName, std::uint32_t flatParams, float pointSize) {
    std::string s;
    // Points (pointSize > 0, in pixels): the vertex stage returns their size too,
    // in a struct of its own (the fragment stage's input cannot hold it).
    if (pointSize > 0.0f) {
        s += "struct GCNPointVaryings {\n    float4 position [[position]];\n    float point_size [[point_size]];\n";
        for (unsigned p = 0; p < 32; ++p)
            if ((vs.params >> p) & 1)
                s += "    float4 p" + std::to_string(p) + " [[user(locn" + std::to_string(p) + ")" + ((flatParams >> p) & 1 ? ", flat" : "") + "]];\n";
        s += "};\n";
    }
    const bool sites = !vs.sites.empty();
    // U before iid: gcnMetalNativeEntry's patterns still find the ends.
    s += "GCN_FN GCNVaryings gcn_run_vertex(uint index, " + std::string(sites ? "constant uint* U, " : "") +
         "uint iid, device const uchar* mem, thread const GCNSlots& S, constant GCNDrawState& D) {\n"
         "    GCNLane L; gcn_lane_init(L);\n";
    for (unsigned p = 0; p < 32; ++p)
        if ((vs.params >> p) & 1) s += "    L.param[" + std::to_string(p) + "] = float4(0.0f);\n";
    s += "    for (uint k = 0u; k < 16u; ++k) L.user[k] = D.vsUser[k];\n"
         // v1/v2: the instance divided by VGT_INSTANCE_STEP_RATE_0/1 (0 in a
         // state left unset reads as 1); v3: the instance.
         "    L.vinit[0] = index; L.vinit[1] = iid / max(1u, D.stepRate[0]); L.vinit[2] = iid / max(1u, D.stepRate[1]); L.vinit[3] = iid;\n"
         "    GCNMemory M = { mem, D.base, D.size, D.ranges, D.rangeCount }; GCNQuad Q = { 0u }; M.s = S;\n" +
         std::string(sites ? "    if ((D.flags & GCN_DRAW_VS_SITES) != 0u) M.u = U;\n" : "") +
         "    " + vsName + "(L, M, Q);\n"
         "    GCNVaryings o; o.position = L.pos;\n";
    for (unsigned p = 0; p < 32; ++p)
        if ((vs.params >> p) & 1) s += "    o.p" + std::to_string(p) + " = L.param[" + std::to_string(p) + "];\n";
    s += "    return o;\n}\n"
         "vertex " + std::string(pointSize > 0.0f ? "GCNPointVaryings" : "GCNVaryings") + " gcn_vertex(uint vid [[vertex_id]], uint iid [[instance_id]],\n"
         "    " + std::string(sites ? "constant uint* U [[buffer(4)]], " : "") + "device const uchar* mem [[buffer(0)]], constant GCNDrawState& D [[buffer(1)]],\n"
         "    device const uint* indices [[buffer(2)]] GCN_SLOT_PARAMS) {\n"
         "    GCNSlots S = GCN_SLOT_ARGS;\n"
         // One call site for the program, in a loop: with a call per corner
         // (four inlined copies) Metal miscompiled large vertex programs and
         // rasterized nothing (Mortal Kombat: Legacy Kollection's matrix VS).
         "    uint at[3] = { vid, 0u, 0u }; uint n = 1u;\n"
         "    if ((D.flags & GCN_DRAW_RECT_LIST) != 0u) {\n"
         "        uint first = 3u * (vid / 6u); uint k = vid % 6u;\n"
         "        uint corner = k == 0u ? 0u : k == 1u ? 1u : k == 2u ? 2u : k == 3u ? 2u : k == 4u ? 1u : 3u;\n"
         "        if (corner < 3u) at[0] = first + corner;\n"
         "        else { n = 3u; at[0] = first; at[1] = first + 1u; at[2] = first + 2u; }\n"
         "    }\n"
         "    GCNVaryings got[3];\n"
         // GCN_DRAW_INDEXED: an indexed Metal draw, whose vertex_id is the
         // index itself (the GPU then runs the program once per vertex
         // reused, not once per index).
         "    const bool indexed = (D.flags & GCN_DRAW_INDEXED) != 0u;\n"
         "    for (uint j = 0u; j < n; ++j) got[j] = gcn_run_vertex(indexed ? at[j] : indices[at[j]], " + std::string(sites ? "U, " : "") + "iid, mem, S, D);\n"
         "    GCNVaryings o = got[0];\n"
         "    if (n == 3u) {\n"
         "        o.position = got[1].position + got[2].position - got[0].position;\n";
    for (unsigned p = 0; p < 32; ++p)
        if ((vs.params >> p) & 1) s += "        o.p" + std::to_string(p) + " = got[1].p" + std::to_string(p) + " + got[2].p" + std::to_string(p) + " - got[0].p" + std::to_string(p) + ";\n";
    s += "    }\n"
         "    if ((D.flags & GCN_DRAW_FLIP_Y) != 0u) o.position.y = -o.position.y;\n";
    if (pointSize > 0.0f) {
        char size[32];
        std::snprintf(size, sizeof size, "%.4ff", double(pointSize));
        s += "    GCNPointVaryings q; q.position = o.position; q.point_size = " + std::string(size) + ";\n";
        for (unsigned p = 0; p < 32; ++p)
            if ((vs.params >> p) & 1) s += "    q.p" + std::to_string(p) + " = o.p" + std::to_string(p) + ";\n";
        s += "    return q;\n}\n";
    } else s += "    return o;\n}\n";
    return s;
}
// The fragment stage after gcnMetalVaryings: its outputs and gcn_fragment.
inline std::string gcnMetalFragmentPart(std::uint32_t vsParams, const GCNTranslation& ps, const std::string& psName, std::uint32_t psInputAddr,
                                        const std::uint32_t inputCntl[32], unsigned colorTargets, unsigned uintTargets, unsigned intTargets) {
    // `colorTargets`: bit k, colour attachment k receives MRT k (0 when the
    // program does not export it). Target 0 alone keeps the float4 return.
    // `uintTargets`/`intTargets`: attachments in an integer format, which
    // receive the exported bits as they are (GCN exports raw 32-bit values to
    // integer targets); they need the struct return for their type.
    colorTargets = (colorTargets | 1u) & 0xffu;
    uintTargets &= colorTargets; intTargets &= colorTargets & ~uintTargets;
    const bool mrt = colorTargets != 1u || uintTargets || intTargets;
    std::string s;
    s += "struct GCNFragment { float4 color [[color(0)]]; uint coverage [[sample_mask]]; };\n";
    if (mrt) {
        s += "struct GCNFragmentMRT {";
        for (unsigned c = 0; c < 8; ++c)
            if ((colorTargets >> c) & 1)
                s += std::string((uintTargets >> c) & 1 ? " uint4" : (intTargets >> c) & 1 ? " int4" : " float4") + " c" + std::to_string(c) +
                     " [[color(" + std::to_string(c) + ")]];";
        s += ps.mayKill ? " uint coverage [[sample_mask]]; };\n" : " };\n";
    }
    s += std::string("fragment ")+(mrt ? "GCNFragmentMRT" : ps.mayKill ? "GCNFragment" : "float4")+
         " gcn_fragment(GCNVaryings in [[stage_in]], uint sampleCoverage [[sample_mask]],\n"
         "    " + std::string(ps.sites.empty() && ps.picks.empty() ? "" : "constant uint* U [[buffer(4)]], ") +
         "device const uchar* mem [[buffer(0)]], constant GCNDrawState& D [[buffer(1)]] GCN_SLOT_PARAMS) {\n"
         // Incoming raster coverage is independent of later fragment kills.
         "    const bool covered = sampleCoverage != 0u;\n"
         "    GCNLane L; gcn_lane_init(L);\n";
    for (unsigned c = 0; c < 8; ++c)
        if (c == 0 || ((ps.colors >> c) & 1)) s += "    L.color[" + std::to_string(c) + "] = float4(0.0f);\n";
    s += "    for (uint k = 0u; k < 17u; ++k) L.user[k] = D.psUser[k];\n"
         "    L.exec = covered;\n"
         "    L.quadLane = (uint(in.position.x) & 1u) | ((uint(in.position.y) & 1u) << 1);\n";
    for (unsigned a = 0; a < 32; ++a) {
        if (!((ps.attributes >> a) & 1)) continue;
        const std::uint32_t cntl = inputCntl[a];
        std::string value;
        if (cntl & 0x20) {
            const unsigned dv = (cntl >> 8) & 3;
            value = std::string("float4(") + (dv >> 1 ? "1.0f, 1.0f, 1.0f, " : "0.0f, 0.0f, 0.0f, ") + (dv & 1 ? "1.0f)" : "0.0f)");
        } else if ((vsParams >> (cntl & 0x1f)) & 1) value = "in.p" + std::to_string(cntl & 0x1f);
        else value = "float4(0.0f)";
        s += "    L.attr[" + std::to_string(a) + "] = " + value + ";\n";
    }
    // Input VGPRs in SPI_PS_INPUT_ADDR order; barycentrics are unused (Metal interpolates).
    static const unsigned sizes[16] = {2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    unsigned reg = 0;
    for (unsigned bit = 0; bit < 16 && reg < 24; ++bit) {
        if (!((psInputAddr >> bit) & 1)) continue;
        const std::string at = "    L.vinit[" + std::to_string(reg) + "] = ";
        // In the game's pixels on a target rendered smaller (renderScale).
        if (bit == 8) s += at + "gu((D.flags & GCN_DRAW_SCALED) != 0u ? in.position.x * D.posScale : in.position.x);\n";
        else if (bit == 9) s += at + "gu((D.flags & GCN_DRAW_SCALED) != 0u ? in.position.y * D.posScale : in.position.y);\n";
        else if (bit == 10) s += at + "gu(in.position.z);\n";
        else if (bit == 11) s += at + "gu(in.position.w);\n";
        else if (bit == 14) s += at + "1u;\n";
        reg += sizes[bit];
    }
    s += "    GCNMemory M = { mem, D.base, D.size, D.ranges, D.rangeCount }; GCNQuad Q = { 0u }; M.s = GCNSlots GCN_SLOT_ARGS;\n";
    if (!ps.sites.empty() || !ps.picks.empty()) s += "    if ((D.flags & GCN_DRAW_SITES) != 0u) M.u = U;\n";
    s += "    " + psName + "(L, M, Q);\n";
    // An ordinary shader's saved-EXEC/WQM/restore sequence cannot kill a
    // covered pixel. Do not ask Metal to suppress helpers again at export.
    if (mrt) {
        s += "    GCNFragmentMRT out;\n";
        for (unsigned c = 0; c < 8; ++c) {
            if (!((colorTargets >> c) & 1)) continue;
            const bool exported = c == 0 || ((ps.colors >> c) & 1);
            const std::string value = exported ? "L.color[" + std::to_string(c) + "]" : std::string("float4(0.0f)");
            s += "    out.c" + std::to_string(c) + " = " + ((uintTargets >> c) & 1 ? "as_type<uint4>(" + value + ")" :
                                                           (intTargets >> c) & 1 ? "as_type<int4>(" + value + ")" : value) + ";\n";
        }
        if (ps.mayKill) s += "    out.coverage = L.killed ? 0u : 0xffffffffu;\n";
        s += "    return out;\n}\n";
    } else
    s += ps.mayKill ? "    return { L.color[0], L.killed ? 0u : 0xffffffffu };\n}\n"
                    : "    return L.color[0];\n}\n";
    return s;
}
inline std::string gcnMetalEntryPoints(const GCNTranslation& vs, const GCNTranslation& ps, const std::string& vsName,
                                       const std::string& psName, std::uint32_t psInputAddr, const std::uint32_t inputCntl[32], bool nativeTextures = false,
                                       unsigned colorTargets = 1, unsigned uintTargets = 0, unsigned intTargets = 0, float pointSize = 0.0f) {
    const std::uint32_t flatParams = gcnFlatParams(ps, inputCntl);
    std::string s = gcnMetalVaryings(vs.params, flatParams) + gcnMetalVertexPart(vs, vsName, flatParams, pointSize) +
                    gcnMetalFragmentPart(vs.params, ps, psName, psInputAddr, inputCntl, colorTargets, uintTargets, intTargets);
    return nativeTextures ? gcnMetalNativeEntry(std::move(s)) : s;
}
// Each stage in a library of its own (the game's renderer): a vertex program
// drawn with many pixel programs (one per material) is compiled once, not once
// per pair. `flatParams` (gcnFlatParams) is the pixel program's, 0 without one:
// the interface is declared the same in both libraries.
inline std::string gcnMetalVertexEntry(const GCNTranslation& vs, const std::string& vsName, std::uint32_t flatParams = 0,
                                       bool nativeTextures = false, float pointSize = 0.0f) {
    std::string s = gcnMetalVaryings(vs.params, flatParams) + gcnMetalVertexPart(vs, vsName, flatParams, pointSize);
    return nativeTextures ? gcnMetalNativeEntry(std::move(s)) : s;
}
inline std::string gcnMetalFragmentEntry(std::uint32_t vsParams, const GCNTranslation& ps, const std::string& psName, std::uint32_t psInputAddr,
                                         const std::uint32_t inputCntl[32], bool nativeTextures = false, unsigned colorTargets = 1,
                                         unsigned uintTargets = 0, unsigned intTargets = 0) {
    std::string s = gcnMetalVaryings(vsParams, gcnFlatParams(ps, inputCntl)) +
                    gcnMetalFragmentPart(vsParams, ps, psName, psInputAddr, inputCntl, colorTargets, uintTargets, intTargets);
    return nativeTextures ? gcnMetalNativeEntry(std::move(s)) : s;
}
// Runtime functions kept out of line (__attribute__((noinline))): one copy
// called from every site instead of one inlined copy per site. Inlined, the
// scalar loads' guest-memory search, the software sampler and the native
// sampler's eight-way texture choice made the first draw of MK1's and CoD's
// big pixel programs cost seconds on the CI's GPU (compile at first use).
struct GCNOutline { bool loads = false, software = false, native = false; };
inline std::string gcnOutlineMetal(std::string source, GCNOutline outline) {
    auto mark = [&](bool on, const std::string& head) {
        const auto at = source.find("GCN_FN " + head);
        if (on && at != std::string::npos) source.replace(at, 7, "__attribute__((noinline)) ");
    };
    mark(outline.loads, "void gcn_scalar_words(");
    mark(outline.software, "float4 gcn_sample_software(");
    mark(outline.native, "bool gcn_native_sample(");
    return source;
}
// Native-only sampling: each gcn_sample returns 0 where Metal's sampler
// cannot read the texture, instead of filtering in software. The software
// calls go too, not only behind an always-taken return: gcnPruneMetal keeps
// whatever is named, and the software sampler (every format, tiling, BC
// blocks: 24 KB) stayed in each pipeline. CoD's oldest pending pipeline was
// 82 KB of MSL, half of it runtime, still compiling after 137 s.
inline std::string gcnNativeOnlyMetal(std::string source) {
    const std::string zero = "float4(0.0f, 0.0f, 0.0f, 0.0f)";
    for (const std::string check : {"if (gcn_native_sample(M, t, s, unorm, u, v, filtered)) return gcn_texture_swizzle(t, filtered);",
                                    "if (gcn_native_sample3(M, t, s, unorm, u, v, w, filtered)) return gcn_texture_swizzle(t, filtered);"})
        for (auto at = source.find(check); at != std::string::npos; at = source.find(check, at + check.size()))
            source.insert(at + check.size(), "\n    if (true) return " + zero + ";");
    for (const std::string call : {"gcn_sample_software(M, t, s, unorm, u, v)", "gcn_sample_software(M, gcn_slice_at(t, at), s, unorm, u, v)"})
        for (auto at = source.find(call); at != std::string::npos; at = source.find(call, at + zero.size())) source.replace(at, call.size(), zero);
    return source;
}
// Metal compiles every function of a library's source: the prelude (47 KB:
// the software sampler, tiling, every format) went into each pipeline, a
// depth-only vertex program of 2 KB included. Keeps the functions (GCN_FN or
// inline) the entry points reach, directly or through others, and drops the
// rest and the comments. Source it cannot parse comes back unchanged.
inline std::string gcnPruneMetal(const std::string& in) {
    // Pruning ran on the game's submission thread for each new pipeline,
    // twice (both stages), over the whole prelude: 1.7 ms of 2.6 for CoD's
    // programs on a desktop, about two thirds of its translation time. The
    // text between slashes is copied in runs, words are tested with a table
    // and looked up as views, and names are numbered (same output as before).
    std::string s;
    s.reserve(in.size());
    const std::size_t total = in.size();
    for (std::size_t i = 0; i < total;) {
        const void* slash = std::memchr(in.data() + i, '/', total - i);
        const std::size_t to = slash ? std::size_t(static_cast<const char*>(slash) - in.data()) : total;
        s.append(in, i, to - i);
        i = to;
        if (i == total) break;
        if (i + 1 < total && in[i + 1] == '/') {
            std::size_t e = in.find('\n', i);
            if (e == std::string::npos) e = total;
            // A comment ending in a backslash continues: kept as it is.
            if (in[e - 1] == '\\') s.append(in, i, e - i);
            i = e;
        } else if (i + 1 < total && in[i + 1] == '*') {
            const std::size_t e = in.find("*/", i + 2);
            if (e == std::string::npos) return in;
            s += ' ';
            i = e + 2;
        } else s += in[i++];
    }
    static const std::array<bool, 256> wordChars = [] {
        std::array<bool, 256> t{};
        for (int c = 0; c < 256; ++c) t[c] = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        return t;
    }();
    auto word = [](char c) { return wordChars[static_cast<unsigned char>(c)]; };
    // The characters a definition's extent depends on.
    static const std::array<bool, 256> bodyChars = [] {
        std::array<bool, 256> t{};
        for (const char c : {'#', ';', '{', '}'}) t[static_cast<unsigned char>(c)] = true;
        return t;
    }();
    const std::size_t n = s.size();
    const char* const p = s.data();
    // Skips a preprocessor line (with its continuations) starting at i.
    auto directiveEnd = [&](std::size_t i) {
        for (;;) {
            std::size_t e = s.find('\n', i);
            if (e == std::string::npos) return n;
            if (e == 0 || p[e - 1] != '\\') return e;
            i = e + 1;
        }
    };
    auto lineStart = [&](std::size_t i) {
        while (i > 0 && (p[i - 1] == ' ' || p[i - 1] == '\t')) --i;
        return i == 0 || p[i - 1] == '\n';
    };
    auto at = [&](std::size_t i, std::string_view text) { return n - i >= text.size() && std::memcmp(p + i, text.data(), text.size()) == 0; };
    constexpr std::string_view outline = "__attribute__((noinline)) ";
    struct Def { std::size_t name, begin, body, end; };
    std::vector<Def> defs;
    std::unordered_map<std::string_view, std::size_t> ids;
    std::vector<std::vector<std::size_t>> byName;
    std::uint64_t lengths = 0;      // bit L: a name of L characters (63: longer)
    std::array<bool, 256> firsts{}; // a name's first character
    int depth = 0;
    for (std::size_t i = 0; i < n;) {
        const char c = p[i];
        if (c == '#' && lineStart(i)) { i = directiveEnd(i); continue; }
        if (c == '{') ++depth;
        else if (c == '}') { if (--depth < 0) return in; }
        else if (depth == 0 && (c == 'G' || c == 'i' || c == '_') && (i == 0 || !word(p[i - 1])) &&
                 (at(i, "GCN_FN ") || at(i, "inline ") || at(i, outline) || at(i, "GCN_OUTLINE "))) {
            // An out-of-line definition: its name follows the attribute's parentheses.
            const std::size_t from = at(i, outline) ? i + outline.size() : i;
            const std::size_t open = s.find('(', from);
            if (open == std::string::npos) return in;
            std::size_t last = open;
            while (last > from && !word(p[last - 1])) --last;
            std::size_t first = last;
            while (first > from && word(p[first - 1])) --first;
            if (first == last) return in;
            std::size_t j = open;
            int inner = 0;
            for (; j < n; ++j) {
                while (j < n && !bodyChars[static_cast<unsigned char>(p[j])]) ++j;
                if (j == n) break;
                if (p[j] == '#' && lineStart(j)) { j = directiveEnd(j); if (j == n) break; continue; }
                if (p[j] == ';' && inner == 0) break;
                if (p[j] == '{') ++inner;
                else if (p[j] == '}' && --inner == 0) break;
            }
            if (j >= n) return in;
            const std::string_view name(p + first, last - first);
            const auto [known, added] = ids.emplace(name, byName.size());
            if (added) {
                byName.emplace_back();
                lengths |= std::uint64_t(1) << std::min<std::size_t>(name.size(), 63);
                firsts[static_cast<unsigned char>(name[0])] = true;
            }
            byName[known->second].push_back(defs.size());
            defs.push_back({known->second, i, last, j + 1});
            i = j + 1;
            continue;
        }
        ++i;
    }
    if (depth != 0 || defs.empty()) return in;
    std::vector<std::size_t> work;
    std::vector<char> kept(byName.size(), 0);
    auto scan = [&](std::size_t from, std::size_t to) {
        for (std::size_t i = from; i < to;) {
            if (!word(p[i])) { ++i; continue; }
            std::size_t e = i;
            while (e < to && word(p[e])) ++e;
            if (!(p[i] >= '0' && p[i] <= '9') && firsts[static_cast<unsigned char>(p[i])] &&
                (lengths >> std::min<std::size_t>(e - i, 63) & 1)) {
                const auto found = ids.find(std::string_view(p + i, e - i));
                if (found != ids.end() && !kept[found->second]) { kept[found->second] = 1; work.push_back(found->second); }
            }
            i = e;
        }
    };
    std::size_t from = 0;
    for (const auto& d : defs) { scan(from, d.begin); from = d.end; }
    scan(from, n);
    while (!work.empty()) {
        const std::size_t name = work.back();
        work.pop_back();
        for (std::size_t k : byName[name]) scan(defs[k].body, defs[k].end);
    }
    std::string out;
    out.reserve(n);
    from = 0;
    for (const auto& d : defs) {
        if (kept[d.name]) continue;
        out.append(s, from, d.begin - from);
        from = d.end;
    }
    out.append(s, from, n - from);
    return out;
}
} // namespace maxps4::gpu
