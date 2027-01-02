#pragma once
// CPU reference interpreter for GCN (Sea Islands / PS4 Liverpool) programs.
// One wave of up to 64 lanes runs with real EXEC/VCC masks, so branches,
// cross-lane swizzles and helper lanes behave as on hardware. Code, scalar
// and buffer data are read from guest memory through callbacks while the
// program runs (a fetch shader called with s_swappc_b64 just works).
// Textures must be linear (tile mode 8) or 1D micro-tiled (GCNTiling.hpp);
// other tilings are refused with an error rather than read as garbage. It is a correctness reference for the
// renderer, not a fast path.
#include "GCNDecoder.hpp"
#include "GCNTiling.hpp"
#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace maxps4::gpu {
struct GCNMemory {
    std::function<bool(std::uint64_t, void*, std::size_t)> read;
    std::function<bool(std::uint64_t, const void*, std::size_t)> write;
};
// Fetch the same three-word decode window with one permission-checked read.
// Preserve word-sized fallback at mapping edges or for readers that refuse a
// bulk read; no instruction cache or immutable-code assumption is introduced.
// A pixel program's scalar load: its instruction, and where its address and
// words go in the draw's table of scalar values (see GCNTranslation::sites).
// `from`: where the base registers of a load read without an address check come
// from (GCNTranslator::Known); all zero for the others.
// word0: the load's first instruction word, as translated (0: read it at pc).
struct GCNScalarSite { std::uint64_t pc; std::uint32_t count, offset; std::uint32_t from[4] = {0, 0, 0, 0}; std::uint32_t word0 = 0; };
inline std::size_t readGCNWords(const GCNMemory& memory, std::uint64_t pc, std::uint32_t words[3]) {
    if (memory.read(pc, words, 3 * sizeof(std::uint32_t))) return 3;
    std::fill(words, words + 3, 0);
    std::size_t available = 0;
    while (available < 3 && memory.read(pc + 4 * available, &words[available], 4)) ++available;
    return available;
}
// One attribute channel of the current primitive, as the parameter cache
// holds it: value at vertex 0 and differences to vertices 1 and 2.
struct GCNAttributePlane { float p0 = 0, p10 = 0, p20 = 0; };
struct GCNExport {
    unsigned target = 0;        // 0-7 MRT, 8 MRTZ, 9 null, 12-15 position, 32-63 parameter
    bool compressed = false, done = false;
    std::uint8_t enable = 0;    // EN channel mask
    std::uint64_t mask = 0;     // EXEC when exported
    std::array<std::array<std::uint32_t, 64>, 4> value{};
};
// Decoded instructions by guest address. Consecutive waves often execute
// the same instructions, so keep their lookup off the hash table when possible.
class GCNCodeCache {
public:
    GCNCodeCache() = default;
    GCNCodeCache(const GCNCodeCache&) = delete;
    GCNCodeCache& operator=(const GCNCodeCache&) = delete;

    const GCNInstruction* find(std::uint64_t pc) {
        auto& recent = recent_[slot(pc)];
        if (recent.pc == pc && recent.instruction) return recent.instruction;
        const auto found = instructions_.find(pc);
        if (found == instructions_.end()) return nullptr;
        recent = {pc, &found->second};
        return recent.instruction;
    }
    const GCNInstruction* insert(std::uint64_t pc, const GCNInstruction& instruction) {
        const auto found = instructions_.emplace(pc, instruction).first;
        recent_[slot(pc)] = {pc, &found->second};
        return &found->second;
    }
    void clear() {
        recent_.fill({});
        instructions_.clear();
    }
    std::size_t size() const { return instructions_.size(); }
    bool empty() const { return instructions_.empty(); }

private:
    struct Recent {
        std::uint64_t pc = 0;
        const GCNInstruction* instruction = nullptr; // Stable across hash table rehashes.
    };
    // A draw's programs together (CoD: about 540 instructions with the fetch
    // shader) fit without evicting one another; 128 sent most fetches to the map.
    static constexpr std::size_t slots = 2048;
    static std::size_t slot(std::uint64_t pc) {
        // Fold high bits so programs with aligned entry points use different slots.
        return ((pc >> 2) ^ (pc >> 8) ^ (pc >> 15)) & (slots - 1);
    }
    std::unordered_map<std::uint64_t, GCNInstruction> instructions_;
    std::array<Recent, slots> recent_{};
};
// Texture level-0 copies by base address, valid while guest memory does not
// change (one draw); image stores through the same wave drop their entry.
using GCNImageCache = std::unordered_map<std::uint64_t, std::vector<std::uint8_t>>;

// What a resource scan's lane may leave out of a program (GCNWave::skips):
// its vector instructions and interpolations whose results reach no buffer
// address, scalar register, lane mask or branch (`skip`), and its image
// samples whose results do not (`resourceOnly`: their T#, S# and extent are
// still named, no texel is read). A pixel program's lane spent most of its
// time in its arithmetic (CoD's: 5 to 10 us a draw), which no address uses.
// `call`: where the program's s_swappc goes (a vertex program's fetch
// shader), followed as part of it; an s_setpc ends a path (the fetch
// shader's return). Empty when the program cannot be followed (another
// call, a fork, M0-relative VGPRs, an undecodable word). Only instructions
// it followed may run with it: a lane reaching any other stops
// (GCNWave::skipsMissed) for its caller to run it again whole, whatever a
// jump's target was.
struct GCNScanSkips {
    static constexpr std::uint16_t run = 0x4000, resourceOnly = 0x8000;
    // By (pc - base) / 4: 0 where no instruction was followed, run,
    // resourceOnly, or the dwords of the run of left-out instructions
    // starting there, which the lane goes past without decoding them.
    std::uint64_t base = 0;
    std::vector<std::uint16_t> at;
    // The instructions it keeps, decoded (by `slot`, indexed as `at`): a lane
    // reads them here, not through the code cache (9 % of a scan's time).
    std::vector<GCNInstruction> code;
    std::vector<std::uint16_t> slot;
    std::size_t left = 0, namedOnly = 0; // instructions left out, images named only
    // The jumps it followed: s_swappc to `call`, s_setpc back after an s_swappc.
    std::uint64_t call = 0;
    std::vector<std::uint64_t> back;
    bool returns(std::uint64_t pc) const { return std::find(back.begin(), back.end(), pc) != back.end(); }
    std::uint16_t operator()(std::uint64_t pc) const {
        const std::uint64_t k = (pc - base) >> 2;
        return pc >= base && k < at.size() ? at[k] : 0;
    }
};
// `namedLoads`: a scalar load whose registers nothing kept reads is named only
// (its V# or address span noted, nothing read): a vertex program's matrices
// and constants feed only its position, which the lane leaves out. Not for a
// pixel program, whose loads fill the draw's table of scalar values.
inline GCNScanSkips gcnScanSkips(const GCNMemory& memory, std::uint64_t entry, std::uint64_t call = 0, std::size_t limit = 8192,
                                 bool namedLoads = false) {
    struct Item { std::uint64_t pc; GCNInstruction i; bool keep = true, whole = true; };
    std::vector<Item> items;
    std::unordered_map<std::uint64_t, bool> seen;
    std::vector<std::uint64_t> work{entry};
    while (!work.empty()) {
        const std::uint64_t pc = work.back();
        work.pop_back();
        if (!seen.emplace(pc, true).second) continue;
        if (items.size() >= limit) return {};
        std::uint32_t words[3] = {};
        const std::size_t available = readGCNWords(memory, pc, words);
        GCNInstruction i{};
        if (!available || decodeGCNInstruction(words, available, std::size_t(pc / 4), i) != GCNError::none) return {};
        items.push_back({pc, i, true, true});
        const std::uint64_t next = pc + 4ull * i.size;
        if (i.encoding == GCNEncoding::sopp) {
            const std::uint64_t target = pc + 4 + 4 * std::int64_t(std::int16_t(i.word0 & 0xffff));
            if (i.opcode == 1) continue;                                   // s_endpgm
            if (i.opcode == 2) { work.push_back(target); continue; }       // s_branch
            if (i.opcode >= 4 && i.opcode <= 9) work.push_back(target);    // s_cbranch_*
        } else if (i.encoding == GCNEncoding::sop1 && i.opcode == 32) {
            continue; // s_setpc_b64: a return (where it goes is checked as the lane runs)
        } else if (i.encoding == GCNEncoding::sop1 && i.opcode == 33) {
            if (!call) return {};
            work.push_back(call); // s_swappc_b64: the fetch shader, then back here
        } else if ((i.encoding == GCNEncoding::sop2 && i.opcode == 43) || (i.encoding == GCNEncoding::sop1 && (i.opcode == 34 || i.opcode == 50))) {
            return {}; // s_cbranch_g_fork, s_rfe_b64, s_cbranch_join
        }
        work.push_back(next);
    }
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.pc < b.pc; });
    // What each instruction reads and writes: VGPRs (0-255) and scalar
    // registers (0-127: SGPRs, VCC 106-107, M0 124, EXEC 126-127).
    // `always`: kept whatever (scalar and memory instructions, v_cmpx);
    // a vector instruction or interpolation is kept when something kept
    // reads what it writes; an image sample is run whole only then.
    enum class Kind : std::uint8_t { always, vector, image, load };
    struct Effect {
        Kind kind = Kind::always;
        std::uint8_t vRead[3] = {0, 0, 0}, vReadCount[3] = {0, 0, 0}; // VGPR ranges read when kept
        std::uint8_t sRead[4] = {0, 0, 0, 0}, sReadCount[4] = {0, 0, 0, 0};
        std::uint8_t vWrite = 0, vWriteCount = 0, sWrite = 0, sWriteCount = 0;
    };
    std::vector<Effect> effects(items.size());
    auto sample = [](const GCNInstruction& i) { // not a store, an atomic or image_get_resinfo
        const unsigned op = gcn_detail::imageGather(i.opcode) ? i.opcode - 32 : i.opcode;
        return i.opcode != 8 && i.opcode != 14 && !gcn_detail::imageAtomic(op);
    };
    auto scalarRead = [](Effect& e, unsigned code, unsigned count) {
        if (code >= 128) return; // a constant or literal
        for (unsigned k = 0; k < 4; ++k) if (!e.sReadCount[k]) { e.sRead[k] = std::uint8_t(code); e.sReadCount[k] = std::uint8_t(count); return; }
        e.sRead[3] = 0; e.sReadCount[3] = 128; // more than four: all of them, to be safe
    };
    for (std::size_t n = 0; n < items.size(); ++n) {
        const GCNInstruction& i = items[n].i;
        Effect& e = effects[n];
        const std::uint32_t w = i.word0, w1 = i.word1;
        switch (i.encoding) {
        case GCNEncoding::sop2: case GCNEncoding::sopc: scalarRead(e, w & 0xff, 2); scalarRead(e, (w >> 8) & 0xff, 2); break;
        case GCNEncoding::sopk: scalarRead(e, (w >> 16) & 0x7f, 2); break;
        case GCNEncoding::sop1:
            if (i.opcode >= 46 && i.opcode <= 47) scalarRead(e, 0, 128); // s_movrels: any of them
            else scalarRead(e, w & 0xff, 2);
            break;
        case GCNEncoding::sopp: if (i.opcode == 6 || i.opcode == 7) scalarRead(e, 106, 2); break;
        case GCNEncoding::smrd:
            scalarRead(e, ((w >> 9) & 0x3f) * 2, 4);
            if (!((w >> 8) & 1)) scalarRead(e, w & 0xff, 1);
            if (namedLoads && (i.opcode & 7) <= 4 && i.opcode <= 12) {
                static const std::uint8_t counts[] = {1, 2, 4, 8, 16};
                e.kind = Kind::load; e.sWrite = std::uint8_t((w >> 15) & 0x7f); e.sWriteCount = counts[i.opcode & 7];
            }
            break;
        case GCNEncoding::mubuf: case GCNEncoding::mtbuf: {
            scalarRead(e, ((w1 >> 16) & 0x1f) * 4, 4); scalarRead(e, w1 >> 24, 1);
            // The address: index and/or offset, or a 64-bit address.
            const unsigned offen = (w >> 12) & 1, idxen = (w >> 13) & 1, addr64 = (w >> 15) & 1;
            e.vRead[0] = std::uint8_t(w1 & 0xff); e.vReadCount[0] = std::uint8_t(addr64 ? 2 : offen + idxen);
            break;
        }
        case GCNEncoding::ds:
            e.vRead[0] = std::uint8_t(w1 & 0xff); e.vReadCount[0] = 2;
            e.vRead[1] = std::uint8_t((w1 >> 8) & 0xff); e.vReadCount[1] = 2;
            e.vRead[2] = std::uint8_t((w1 >> 16) & 0xff); e.vReadCount[2] = 2;
            break;
        case GCNEncoding::mimg:
            scalarRead(e, ((w1 >> 16) & 0x1f) * 4, 8); scalarRead(e, ((w1 >> 21) & 0x1f) * 4, 4);
            e.vRead[0] = std::uint8_t(w1 & 0xff); e.vReadCount[0] = 16;
            if (sample(i)) { e.kind = Kind::image; e.vWrite = std::uint8_t((w1 >> 8) & 0xff); e.vWriteCount = 4; }
            break;
        case GCNEncoding::vintrp:
            e.kind = Kind::vector;
            e.vWrite = std::uint8_t((w >> 18) & 0xff); e.vWriteCount = 1;
            if (i.opcode != 2) { e.vRead[0] = std::uint8_t(w & 0xff); e.vReadCount[0] = 1; }
            break;
        case GCNEncoding::vop1: case GCNEncoding::vop2: case GCNEncoding::vopc: case GCNEncoding::vop3: {
            unsigned op = 0, dst = 0, src[3] = {0, 0, 0}, sdst = 106;
            switch (i.encoding) {
            case GCNEncoding::vop2: op = 256 + i.opcode; dst = (w >> 17) & 0xff; src[0] = w & 0x1ff; src[1] = 256 + ((w >> 9) & 0xff); break;
            case GCNEncoding::vop1: op = 384 + i.opcode; dst = (w >> 17) & 0xff; src[0] = w & 0x1ff; break;
            case GCNEncoding::vopc: op = i.opcode; src[0] = w & 0x1ff; src[1] = 256 + ((w >> 9) & 0xff); break;
            default:
                op = i.opcode; dst = w & 0xff;
                src[0] = w1 & 0x1ff; src[1] = (w1 >> 9) & 0x1ff; src[2] = (w1 >> 18) & 0x1ff;
                if ((op >= 293 && op <= 298) || op == 365 || op == 366 || op == 374 || op == 375) sdst = (w >> 8) & 0x7f;
                if (op < 256) sdst = dst;
                break;
            }
            if (op >= 384 + 66 && op <= 384 + 68) return {}; // v_movrel*: M0-relative VGPRs
            // 64-bit operands (and results) by name: f64, b64/i64/u64, the quad SADs.
            const std::string name = gcnMnemonic(i);
            const std::uint8_t width = name.find("64") != std::string::npos || name.find("qsad") != std::string::npos ? 2 : 1;
            unsigned vreads = 0;
            for (const unsigned source : src) {
                if (source >= 256 && source < 512) { e.vRead[vreads] = std::uint8_t(source - 256); e.vReadCount[vreads++] = width; }
                else if (source && source < 128) scalarRead(e, source, 2);
            }
            // Implicit VCC: v_cndmask, the carries in, v_div_fmas.
            if ((op == 256 || (op >= 296 && op <= 298)) && i.encoding == GCNEncoding::vop2) scalarRead(e, 106, 2);
            if (op == 367 || op == 368) scalarRead(e, 106, 2);
            const bool compare = op < 256, exec = compare && ((op >> 4) & 1);
            if (exec) break; // v_cmpx: EXEC decides what runs after it
            e.kind = Kind::vector;
            if (compare) { e.sWrite = std::uint8_t(sdst); e.sWriteCount = 2; break; }
            if (op == 384 + 2 || op == 257) { e.sWrite = std::uint8_t(dst & 0x7f); e.sWriteCount = 1; break; } // v_readfirstlane, v_readlane
            e.vWrite = std::uint8_t(dst); e.vWriteCount = width;
            if ((op >= 293 && op <= 298) || op == 365 || op == 366 || op == 374 || op == 375) { e.sWrite = std::uint8_t(sdst); e.sWriteCount = 2; }
            break;
        }
        default: break; // exports: what they read is not needed
        }
    }
    // Where each instruction may go next: the next one, a branch's target,
    // an s_swappc's call (and, to be safe, the instruction after it), an
    // s_setpc back after any s_swappc. The lane checks the last two jumps.
    std::vector<std::uint64_t> back;
    for (const auto& item : items)
        if (item.i.encoding == GCNEncoding::sop1 && item.i.opcode == 33) back.push_back(item.pc + 4ull * item.i.size);
    auto index = [&](std::uint64_t pc) -> std::size_t {
        const auto found = std::lower_bound(items.begin(), items.end(), pc, [](const Item& a, std::uint64_t value) { return a.pc < value; });
        return found != items.end() && found->pc == pc ? std::size_t(found - items.begin()) : items.size();
    };
    std::vector<std::vector<std::size_t>> next(items.size());
    for (std::size_t n = 0; n < items.size(); ++n) {
        const GCNInstruction& i = items[n].i;
        const std::uint64_t pc = items[n].pc, after = pc + 4ull * i.size;
        std::vector<std::uint64_t> to;
        if (i.encoding == GCNEncoding::sopp && i.opcode == 1) {}
        else if (i.encoding == GCNEncoding::sopp && i.opcode == 2) to.push_back(pc + 4 + 4 * std::int64_t(std::int16_t(i.word0 & 0xffff)));
        else if (i.encoding == GCNEncoding::sopp && i.opcode >= 4 && i.opcode <= 9) { to.push_back(pc + 4 + 4 * std::int64_t(std::int16_t(i.word0 & 0xffff))); to.push_back(after); }
        else if (i.encoding == GCNEncoding::sop1 && i.opcode == 32) to = back;
        else if (i.encoding == GCNEncoding::sop1 && i.opcode == 33) { to.push_back(call); to.push_back(after); }
        else to.push_back(after);
        for (const auto target : to) if (const std::size_t k = index(target); k < items.size()) next[n].push_back(k);
    }
    // Backward from each relevant read (an address, a resource's registers,
    // a scalar instruction's operand, a branch's VCC): the registers whose
    // value some kept instruction may still read, on some path, before each
    // instruction. No write kills that (EXEC may keep a vector write from
    // happening), which only keeps more.
    using VSet = std::bitset<256>;
    using SSet = std::bitset<128>;
    auto vRange = [](unsigned first, unsigned count) { VSet r; for (unsigned k = 0; k < count && first + k < 256; ++k) r.set(first + k); return r; };
    auto sRange = [](unsigned first, unsigned count) { SSet r; for (unsigned k = 0; k < count && first + k < 128; ++k) r.set(first + k); return r; };
    std::vector<VSet> vWrites(items.size()), vReads(items.size());
    std::vector<SSet> sWrites(items.size()), sReads(items.size());
    for (std::size_t n = 0; n < items.size(); ++n) {
        const Effect& e = effects[n];
        vWrites[n] = vRange(e.vWrite, e.vWriteCount); sWrites[n] = sRange(e.sWrite, e.sWriteCount);
        for (unsigned r = 0; r < 3; ++r) vReads[n] |= vRange(e.vRead[r], e.vReadCount[r]);
        for (unsigned r = 0; r < 4; ++r) sReads[n] |= sRange(e.sRead[r], e.sReadCount[r]);
    }
    const SSet always = sRange(124, 1) | sRange(126, 2); // M0, EXEC
    std::vector<VSet> vLive(items.size());
    std::vector<SSet> sLive(items.size());
    std::vector<bool> kept(items.size()), whole(items.size());
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t n = items.size(); n-- > 0;) {
            VSet v; SSet sc;
            for (const std::size_t k : next[n]) { v |= vLive[k]; sc |= sLive[k]; }
            const Effect& e = effects[n];
            whole[n] = e.kind == Kind::image ? (vWrites[n] & v).any() : e.kind == Kind::load ? (sWrites[n] & (sc | always)).any() : true;
            kept[n] = e.kind != Kind::vector || (vWrites[n] & v).any() || (sWrites[n] & (sc | always)).any();
            if (kept[n]) {
                sc |= sReads[n];
                if (whole[n]) v |= vReads[n]; // a sample named only does not read its coordinates
            }
            if (v != vLive[n] || sc != sLive[n]) { vLive[n] = v; sLive[n] = sc; changed = true; }
        }
    }
    for (std::size_t n = 0; n < items.size(); ++n) { items[n].keep = kept[n]; items[n].whole = whole[n]; }
    GCNScanSkips skips;
    skips.call = call;
    skips.back = back;
    const std::uint64_t base = items.front().pc, span = (items.back().pc + 4ull * items.back().i.size - base) / 4;
    if (span > (1u << 20)) return {};
    skips.base = base;
    skips.at.assign(span, 0);
    skips.slot.assign(span, 0);
    // From the last instruction back: a left-out one starts a run that goes
    // on through the next instruction when that one, right after it, is left out too.
    std::uint64_t nextPc = ~0ull;
    std::uint32_t nextRun = 0;
    for (auto item = items.rbegin(); item != items.rend(); ++item) {
        const GCNInstruction& i = item->i;
        const bool out = !item->keep, named = item->keep && !item->whole;
        const std::size_t k = std::size_t((item->pc - base) / 4);
        std::uint32_t run = 0;
        if (out) {
            run = i.size + (nextPc == item->pc + 4ull * i.size ? nextRun : 0);
            run = std::min<std::uint32_t>(run, GCNScanSkips::run - 1);
            skips.at[k] = std::uint16_t(run);
            ++skips.left;
        } else if (named) {
            skips.at[k] = GCNScanSkips::resourceOnly;
            ++skips.namedOnly;
        } else skips.at[k] = GCNScanSkips::run;
        if (!out) {
            if (skips.code.size() >= 0xffff) return {};
            skips.slot[k] = std::uint16_t(skips.code.size());
            skips.code.push_back(i);
        }
        nextPc = item->pc; nextRun = run;
    }
    return skips;
}

namespace gcn_detail {
#define GCN_BC1_SOURCE(...) __VA_ARGS__
#include "GCNBC1Shared.inc"
#undef GCN_BC1_SOURCE
inline float f32(std::uint32_t v) { float f; std::memcpy(&f, &v, 4); return f; }
inline std::uint32_t u32(float f) { std::uint32_t v; std::memcpy(&v, &f, 4); return v; }
inline std::uint16_t f16Rtz(float f) {
    const std::uint32_t x = u32(f), sign = (x >> 16) & 0x8000, biased = (x >> 23) & 0xff;
    std::uint32_t mant = x & 0x7fffff;
    // A NaN gives the quiet NaN 0x7e00: its sign comes from host float
    // arithmetic, which C++ compilers and GPUs propagate each their own way.
    if (biased == 0xff) return std::uint16_t(mant ? 0x7e00 : sign | 0x7c00);
    const int exp = int(biased) - 112;
    if (exp >= 31) return std::uint16_t(sign | 0x7bff); // toward zero: largest finite
    if (exp <= 0) {
        if (exp < -10) return std::uint16_t(sign);
        mant |= 0x800000;
        return std::uint16_t(sign | (mant >> (14 - exp)));
    }
    return std::uint16_t(sign | (std::uint32_t(exp) << 10) | (mant >> 13));
}
inline float f16(std::uint32_t h) {
    const std::uint32_t sign = (h & 0x8000) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff;
    if (!e) { const float v = std::ldexp(float(m), -24); return sign ? -v : v; }
    if (e == 31) return f32(sign | 0x7f800000 | (m << 13));
    return f32(sign | ((e + 112) << 23) | (m << 13));
}
inline std::uint32_t cvtU32(float f) {
    if (std::isnan(f) || f <= 0) return 0;
    if (f >= 4294967295.0f) return 0xffffffffU;
    return std::uint32_t(f);
}
inline std::int32_t cvtI32(float f) {
    if (std::isnan(f)) return 0;
    if (f <= -2147483648.0f) return std::numeric_limits<std::int32_t>::min();
    if (f >= 2147483647.0f) return std::numeric_limits<std::int32_t>::max();
    return std::int32_t(f);
}
// v_min/v_max: IEEE minNum/maxNum (a NaN loses), with -0 below +0 as the
// ISA defines it; std::fmin leaves the sign of two equal zeros open (the
// same build gave either, depending on the call site's optimization).
inline float fmin(float a, float b) { return a == b ? f32(u32(a) | u32(b)) : std::fmin(a, b); }
inline float fmax(float a, float b) { return a == b ? f32(u32(a) & u32(b)) : std::fmax(a, b); }
inline float med3(float a, float b, float c) { return fmax(fmin(a, b), fmin(fmax(a, b), c)); }
// An sRGB channel to linear, in the shader runtime's terms (gcn_srgb_linear:
// exp2 and log2, where std::pow rounds a last bit its own way).
inline float srgbLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::exp2(2.4f * std::log2((c + 0.055f) / 1.055f)); }
template <class T> T med3i(T a, T b, T c) { return std::max(std::min(a, b), std::min(std::max(a, b), c)); }
inline unsigned popcount64(std::uint64_t v) { unsigned n = 0; for (; v; v &= v - 1) ++n; return n; }
template <class F> bool compareF(unsigned cond, F a, F b) {
    switch (cond) {
    case 0: return false;            case 1: return a < b;
    case 2: return a == b;           case 3: return a <= b;
    case 4: return a > b;            case 5: return a < b || a > b;
    case 6: return a >= b;           case 7: return !std::isnan(a) && !std::isnan(b);
    case 8: return std::isnan(a) || std::isnan(b);
    case 9: return !(a >= b);        case 10: return !(a < b || a > b);
    case 11: return !(a > b);        case 12: return !(a <= b);
    case 13: return !(a == b);       case 14: return !(a < b);
    default: return true;
    }
}
template <class T> bool compareI(unsigned cond, T a, T b) {
    switch (cond) {
    case 0: return false; case 1: return a < b; case 2: return a == b; case 3: return a <= b;
    case 4: return a > b; case 5: return a != b; case 6: return a >= b; default: return true;
    }
}
// v_cmp_class_f32: bit 0 sNaN, 1 qNaN, 2 -inf, 3 -normal, 4 -denormal, 5 -0,
// 6 +0, 7 +denormal, 8 +normal, 9 +inf.
inline bool floatClass(float f, std::uint32_t mask) {
    const std::uint32_t x = u32(f);
    const bool neg = x >> 31;
    unsigned c;
    if (std::isnan(f)) c = (x & 0x400000) ? 1 : 0;
    else if (std::isinf(f)) c = neg ? 2 : 9;
    else if (f == 0) c = neg ? 5 : 6;
    else if (std::fpclassify(f) == FP_SUBNORMAL) c = neg ? 4 : 7;
    else c = neg ? 3 : 8;
    return (mask >> c) & 1;
}
// v_cmp_class_f64, on the bits.
inline bool doubleClass(std::uint64_t x, std::uint32_t mask) {
    const bool neg = x >> 63;
    const unsigned e = unsigned(x >> 52) & 0x7ff;
    const std::uint64_t m = x & 0xfffffffffffffull;
    unsigned c;
    if (e == 0x7ff && m) c = (m & 0x8000000000000ull) ? 1 : 0;
    else if (e == 0x7ff) c = neg ? 2 : 9;
    else if (!e && !m) c = neg ? 5 : 6;
    else if (!e) c = neg ? 4 : 7;
    else c = neg ? 3 : 8;
    return (mask >> c) & 1;
}
inline double f64(std::uint64_t x) { double d; std::memcpy(&d, &x, 8); return d; }
inline std::uint64_t u64(double d) { std::uint64_t x; std::memcpy(&x, &d, 8); return x; }
} // namespace gcn_detail

class GCNWave {
public:
    static constexpr unsigned maxLanes = 64;
    static constexpr unsigned vcc = 106, m0 = 124, execLo = 126;
    GCNWave(const GCNMemory& memory, unsigned lanes, GCNCodeCache* cache = nullptr)
        : memory_(memory), lanes_(lanes > maxLanes ? maxLanes : lanes), cache_(cache), v_(256 * lanes_, 0) {
        setExec(lanes_ == 64 ? ~0ull : ((1ull << lanes_) - 1));
    }
    std::array<std::uint32_t, 128> s{}; // SGPRs, VCC at 106, M0 at 124, EXEC at 126
    bool scc = false;
    std::vector<GCNExport> exports;
    std::string error;
    // Resource scans: an instruction, format or image kind the interpreter
    // lacks is skipped (its results left as they were) instead of ending the
    // run, so the resources read after it are still found. Memory failures
    // still end it. A run that skipped some returns true with `error` naming
    // the first.
    bool lenient = false;
    unsigned skipped = 0;
    // Pixel shaders: the parameter plane of attribute `attr`, channel `chan`.
    std::function<GCNAttributePlane(unsigned attr, unsigned chan)> attribute;
    GCNImageCache* images = nullptr;
    // Surfaces the software renderer wrote linearly: read so, whatever tiling
    // their descriptors name.
    const std::unordered_set<std::uint64_t>* linearImages = nullptr;
    // Called with the whole extent of every memory resource an instruction
    // addresses (scalar loads, V#, T#), whatever EXEC: a draw's GPU copy of
    // guest memory is built from these (PM4ResourceScan.hpp).
    std::function<void(std::uint64_t base, std::uint64_t bytes)> resource;
    std::function<void(const std::array<std::uint32_t, 8>&)> imageResource;
    // Each scalar load: its instruction, address and the words it read.
    std::function<void(std::uint64_t pc, std::uint64_t address, const std::uint32_t* words, unsigned count)> scalarLoad;
    // During imageResource: the S# of a sampling instruction, zeros otherwise.
    std::array<std::uint32_t, 4> imageSampler{};
    // Resource scans only: a tiled image reads as zeros instead of ending the run.
    bool tiledReadsZero = false;
    // Resource scans only: instructions left out of the run (gcnScanSkips),
    // for the program run next. Their results stay as they were. A run that
    // reached an instruction they do not cover stopped, `skipsMissed` set.
    const GCNScanSkips* skips = nullptr;
    bool skipsMissed = false;
    // Resource scans only: scalar loads (sorted addresses) whose words the
    // GPU program reads from the draw's table (directLoads sites): named to
    // scalarLoad, not to resource, as nothing on the GPU reads their memory.
    const std::vector<std::uint64_t>* tableLoads = nullptr;
    // Called as `resource` for the resources a store instruction writes.
    std::function<void(std::uint64_t base, std::uint64_t bytes)> stored;
    // Called with every V# access: its extent, stride and the address the
    // first active lane reads or writes (base when no lane is active).
    std::function<void(std::uint64_t base, std::uint64_t bytes, std::uint32_t stride, std::uint64_t address)> buffer;

    // The group's LDS: ldsBytes usable (outside: reads 0, writes nothing),
    // allocated by the first access. One wave runs here: s_barrier waits for
    // nothing, unless stopAtBarrier: then run() returns at it (true, with
    // atBarrier set and barrierPc the next instruction), so that a group's
    // other waves reach it too before this one goes on from barrierPc.
    std::vector<std::uint32_t> lds;
    unsigned ldsBytes = 65536;
    bool stopAtBarrier = false, atBarrier = false;
    std::uint64_t barrierPc = 0;
    // image_store, when set: stores one texel (x, y) of the T# (base, pitch in
    // texels, data and number formats), its four components as the program
    // gave them (`dmask`'s, the others 0), whatever the tile mode (the
    // software renderer keeps what it stores linear). 0: stored, 1: a format
    // it lacks, 2: memory it could not write.
    std::function<int(std::uint64_t base, unsigned pitch, unsigned dfmt, unsigned nfmt, unsigned x, unsigned y,
                      const std::uint32_t value[4])> storeTexel;

    std::uint32_t& v(unsigned reg, unsigned lane) { return v_[std::size_t(reg & 0xff) * lanes_ + lane]; }
    std::uint64_t exec() const { return std::uint64_t(s[126]) | std::uint64_t(s[127]) << 32; }
    void setExec(std::uint64_t mask) { s[126] = std::uint32_t(mask); s[127] = std::uint32_t(mask >> 32); }
    std::uint64_t vccMask() const { return std::uint64_t(s[106]) | std::uint64_t(s[107]) << 32; }
    unsigned lanes() const { return lanes_; }

    // Reuse allocated lane/export storage, but never reuse runtime values or
    // callbacks. The owner decides the lifetime of the external code cache.
    void reset() {
        s.fill(0); scc = false; exports.clear(); error.clear(); skipped = 0;
        std::fill(v_.begin(), v_.end(), 0);
        if (ldsTouched_) { std::fill(lds.begin(), lds.end(), 0); ldsTouched_ = false; } // scans reset per draw
        ldsBytes = 65536;
        attribute = {}; resource = {}; imageResource = {}; stored = {}; buffer = {}; images = nullptr; linearImages = nullptr; tiledReadsZero = false; scalarLoad = {};
        skips = nullptr; skipsMissed = false; resultsUnneeded_ = false; tableLoads = nullptr;
        stopAtBarrier = false; atBarrier = false; barrierPc = 0; storeTexel = {};
        setExec(lanes_ == 64 ? ~0ull : ((1ull << lanes_) - 1));
    }

    // Runs from `pc` until s_endpgm. False with `error` set on anything not
    // implemented or invalid (unmapped code or data, unsupported formats).
    bool run(std::uint64_t pc, std::size_t maxInstructions = 1u << 20) {
        atBarrier = false;
        std::string first;
        auto finish = [&] {
            if (skipped) error = "ignoré x" + std::to_string(skipped) + " : " + first;
            return true;
        };
        for (std::size_t steps = 0; steps < maxInstructions; ++steps) {
            const GCNInstruction* fetched = nullptr;
            GCNInstruction decoded;
            if (skips) {
                const std::uint64_t k = (pc - skips->base) >> 2;
                const std::uint16_t at = pc >= skips->base && k < skips->at.size() ? skips->at[k] : 0;
                if (!at) { // not followed by gcnScanSkips: the caller runs it again without
                    skipsMissed = true;
                    char text[64]; std::snprintf(text, sizeof text, "scan skips: 0x%llx not followed", (unsigned long long)pc);
                    error = text;
                    return false;
                }
                if (at < GCNScanSkips::run) { pc += 4ull * at; continue; }
                resultsUnneeded_ = at == GCNScanSkips::resourceOnly;
                fetched = &skips->code[skips->slot[k]];
            } else if (!(fetched = fetch(pc, decoded))) return false;
            const GCNInstruction& i = *fetched;
            std::uint64_t next = pc + 4ull * i.size;
            bool ended = false;
            if (!execute(i, pc, next, ended)) {
                if (skipsMissed) return false; // the caller runs it again without them
                // A later skip in a lenient run: counted, its message not built
                // (memory failures still end the run below).
                if (lenient && !ended && !first.empty() &&
                    (error.empty() || (error.rfind("unread", 0) != 0 && error.rfind("unwrit", 0) != 0 &&
                                       error.rfind("undecodable", 0) != 0 && error.rfind("image resource register range", 0) != 0))) {
                    error.clear();
                    ++skipped;
                    pc = pc + 4ull * i.size;
                    continue;
                }
                if (error.empty()) error = "unsupported " + gcnMnemonic(i);
                char at[32]; std::snprintf(at, sizeof at, " at 0x%llx", (unsigned long long)pc);
                error += at;
                // Everything but a memory failure (whose addresses would be
                // garbage from then on) is something the interpreter lacks.
                const bool missing = error.rfind("unread", 0) != 0 && error.rfind("unwrit", 0) != 0 &&
                                     error.rfind("undecodable", 0) != 0 && error.rfind("image resource register range", 0) != 0;
                if (!lenient || ended || !missing) return false;
                if (first.empty()) first = error;
                error.clear();
                ++skipped;
                pc = pc + 4ull * i.size;
                continue;
            }
            if (ended) return finish();
            pc = next;
        }
        error = "instruction limit reached";
        return false;
    }

private:
    const GCNMemory& memory_;
    unsigned lanes_;
    GCNCodeCache* cache_;
    std::vector<std::uint32_t> v_;
    bool ldsTouched_ = false;
    bool resultsUnneeded_ = false; // the image instruction running is in skips->resourceOnly
    // A jump gcnScanSkips did not follow: the run stops, its caller runs it again without them.
    bool missedSkips(std::uint64_t target) {
        skipsMissed = true;
        char text[64]; std::snprintf(text, sizeof text, "scan skips: jump to 0x%llx not followed", (unsigned long long)target);
        error = text;
        return false;
    }

    bool fail(const std::string& message) { error = message; return false; }
    bool active(unsigned lane) const { return lane < lanes_ && ((exec() >> lane) & 1); }
    // The instruction at pc: the cache's own copy (stable until it is cleared,
    // never during a run), or `i` decoded here. Null on failure.
    const GCNInstruction* fetch(std::uint64_t pc, GCNInstruction& i) {
        if (cache_) {
            if (const auto* found = cache_->find(pc)) return found;
        }
        std::uint32_t words[3] = {};
        const auto available = readGCNWords(memory_, pc, words);
        if (!available) { fail("unreadable code"); return nullptr; }
        if (decodeGCNInstruction(words, available, std::size_t(pc / 4), i) != GCNError::none) {
            char text[48]; std::snprintf(text, sizeof text, "undecodable 0x%08x at 0x%llx", words[0], (unsigned long long)pc);
            fail(text);
            return nullptr;
        }
        if (cache_) return cache_->insert(pc, i);
        return &i;
    }

    // ---- operands ----
    std::uint32_t scalar(unsigned code, const GCNInstruction& i) const {
        if (code <= 127) return s[code];
        if (code == 128) return 0;
        if (code <= 192) return code - 128;
        if (code <= 208) return std::uint32_t(192 - int(code));
        switch (code) {
        case 240: return 0x3f000000; case 241: return 0xbf000000; case 242: return 0x3f800000;
        case 243: return 0xbf800000; case 244: return 0x40000000; case 245: return 0xc0000000;
        case 246: return 0x40800000; case 247: return 0xc0800000;
        case 251: return vccMask() == 0; case 252: return exec() == 0; case 253: return scc;
        case 255: return i.literal;
        default: return 0;
        }
    }
    std::uint64_t scalar64(unsigned code, const GCNInstruction& i) const {
        if (code <= 126) return std::uint64_t(s[code]) | std::uint64_t(s[code + 1]) << 32;
        if (code >= 193 && code <= 208) return std::uint64_t(std::int64_t(192 - int(code)));
        return scalar(code, i);
    }
    void setScalar(unsigned code, std::uint32_t value) { if (code <= 127) s[code] = value; }
    void setScalar64(unsigned code, std::uint64_t value) {
        if (code <= 126) { s[code] = std::uint32_t(value); s[code + 1] = std::uint32_t(value >> 32); }
    }
    std::uint32_t source(unsigned code, unsigned lane, const GCNInstruction& i) {
        return code >= 256 ? v(code - 256, lane) : scalar(code, i);
    }

    bool execute(const GCNInstruction& i, std::uint64_t pc, std::uint64_t& next, bool& ended) {
        switch (i.encoding) {
        case GCNEncoding::sop2: return sop2(i);
        case GCNEncoding::sopk: return sopk(i);
        case GCNEncoding::sop1: return sop1(i, pc, next);
        case GCNEncoding::sopc: return sopc(i);
        case GCNEncoding::sopp: return sopp(i, pc, next, ended);
        case GCNEncoding::smrd: return smrd(i);
        case GCNEncoding::vop2: case GCNEncoding::vop1: case GCNEncoding::vopc: case GCNEncoding::vop3: return vector(i);
        case GCNEncoding::vintrp: return vintrp(i);
        case GCNEncoding::ds: return ds(i);
        case GCNEncoding::mubuf: case GCNEncoding::mtbuf: return mubuf(i);
        case GCNEncoding::mimg: return mimg(i);
        case GCNEncoding::exp: return exportOp(i);
        default: return false;
        }
    }

    // ---- scalar ALU ----
    bool sop2(const GCNInstruction& i) {
        const unsigned d = (i.word0 >> 16) & 0x7f, a = i.word0 & 0xff, b = (i.word0 >> 8) & 0xff;
        const std::uint32_t x = scalar(a, i), y = scalar(b, i);
        const std::uint64_t X = scalar64(a, i), Y = scalar64(b, i);
        auto r32 = [&](std::uint32_t r) { setScalar(d, r); scc = r != 0; return true; };
        auto r64 = [&](std::uint64_t r) { setScalar64(d, r); scc = r != 0; return true; };
        switch (i.opcode) {
        case 0: { const std::uint64_t r = std::uint64_t(x) + y; setScalar(d, std::uint32_t(r)); scc = r >> 32; return true; }
        case 1: setScalar(d, x - y); scc = y > x; return true;
        case 2: { const std::int64_t r = std::int64_t(std::int32_t(x)) + std::int32_t(y); setScalar(d, std::uint32_t(r)); scc = r != std::int32_t(r); return true; }
        case 3: { const std::int64_t r = std::int64_t(std::int32_t(x)) - std::int32_t(y); setScalar(d, std::uint32_t(r)); scc = r != std::int32_t(r); return true; }
        case 4: { const std::uint64_t r = std::uint64_t(x) + y + scc; setScalar(d, std::uint32_t(r)); scc = r >> 32; return true; }
        case 5: { const std::uint64_t sub = std::uint64_t(y) + scc; setScalar(d, std::uint32_t(x - sub)); scc = sub > x; return true; }
        case 6: scc = std::int32_t(x) < std::int32_t(y); setScalar(d, scc ? x : y); return true;
        case 7: scc = x < y; setScalar(d, scc ? x : y); return true;
        case 8: scc = std::int32_t(x) > std::int32_t(y); setScalar(d, scc ? x : y); return true;
        case 9: scc = x > y; setScalar(d, scc ? x : y); return true;
        case 10: setScalar(d, scc ? x : y); return true;
        case 11: setScalar64(d, scc ? X : Y); return true;
        case 14: return r32(x & y);   case 15: return r64(X & Y);
        case 16: return r32(x | y);   case 17: return r64(X | Y);
        case 18: return r32(x ^ y);   case 19: return r64(X ^ Y);
        case 20: return r32(x & ~y);  case 21: return r64(X & ~Y);
        case 22: return r32(x | ~y);  case 23: return r64(X | ~Y);
        case 24: return r32(~(x & y)); case 25: return r64(~(X & Y));
        case 26: return r32(~(x | y)); case 27: return r64(~(X | Y));
        case 28: return r32(~(x ^ y)); case 29: return r64(~(X ^ Y));
        case 30: return r32(x << (y & 31)); case 31: return r64(X << (y & 63));
        case 32: return r32(x >> (y & 31)); case 33: return r64(X >> (y & 63));
        case 34: return r32(std::uint32_t(std::int32_t(x) >> (y & 31)));
        case 35: return r64(std::uint64_t(std::int64_t(X) >> (y & 63)));
        case 36: setScalar(d, ((1u << (x & 31)) - 1) << (y & 31)); return true;
        case 38: setScalar(d, x * y); return true;
        case 39: { const unsigned off = y & 31, width = (y >> 16) & 0x7f;
                   const std::uint32_t r = width ? (x >> off) & (width >= 32 ? ~0u : ((1u << width) - 1)) : 0;
                   return r32(r); }
        case 40: { const unsigned off = y & 31, width = (y >> 16) & 0x7f;
                   if (!width) return r32(0);
                   if (width >= 32) return r32(std::uint32_t(std::int32_t(x) >> off));
                   const std::uint32_t field = (x >> off) & ((1u << width) - 1);
                   return r32(std::uint32_t(std::int32_t(field << (32 - width)) >> (32 - width))); }
        // s_bfm_b64, s_bfe_u64/i64 (offset and width from the second operand's
        // low word), s_absdiff_i32 (wrapping difference, then its magnitude).
        case 37: setScalar64(d, (x & 63) ? ((1ull << (x & 63)) - 1) << (y & 63) : 0); return true;
        case 41: case 42: {
            const unsigned off = y & 63, width = (y >> 16) & 0x7f;
            if (!width) return r64(0);
            if (width >= 64) return r64(i.opcode == 41 ? X >> off : std::uint64_t(std::int64_t(X) >> off));
            const std::uint64_t field = (X >> off) & ((1ull << width) - 1);
            return r64(i.opcode == 41 ? field : std::uint64_t(std::int64_t(field << (64 - width)) >> (64 - width))); }
        case 44: { const std::uint32_t t = x - y; return r32(std::int32_t(t) < 0 ? 0u - t : t); }
        default: return false;
        }
    }
    bool sopk(const GCNInstruction& i) {
        const unsigned d = (i.word0 >> 16) & 0x7f;
        const std::uint32_t imm = i.word0 & 0xffff, simm = std::uint32_t(std::int32_t(std::int16_t(imm)));
        const std::uint32_t x = s[d];
        switch (i.opcode) {
        case 0: setScalar(d, simm); return true;
        case 2: if (scc) setScalar(d, simm); return true;
        case 3: case 4: case 5: case 6: case 7: case 8: {
            static const unsigned conds[] = {2, 5, 4, 6, 1, 3};
            scc = gcn_detail::compareI(conds[i.opcode - 3], std::int32_t(x), std::int32_t(simm)); return true; }
        case 9: case 10: case 11: case 12: case 13: case 14: {
            static const unsigned conds[] = {2, 5, 4, 6, 1, 3};
            scc = gcn_detail::compareI(conds[i.opcode - 9], x, imm); return true; }
        case 15: { const std::int64_t r = std::int64_t(std::int32_t(x)) + std::int32_t(simm); setScalar(d, std::uint32_t(r)); scc = r != std::int32_t(r); return true; }
        case 16: setScalar(d, x * simm); return true;
        case 18: setScalar(d, 0); return true; // s_getreg_b32: no hardware state is modelled
        case 19: case 21: return true;          // s_setreg: ignored (rounding/denormal modes)
        default: return false;
        }
    }
    bool sop1(const GCNInstruction& i, std::uint64_t pc, std::uint64_t& next) {
        const unsigned d = (i.word0 >> 16) & 0x7f, a = i.word0 & 0xff;
        const std::uint32_t x = scalar(a, i);
        const std::uint64_t X = scalar64(a, i);
        auto saveexec = [&](std::uint64_t value) {
            setScalar64(d, exec()); setExec(value); scc = value != 0; return true;
        };
        switch (i.opcode) {
        case 3: setScalar(d, x); return true;
        case 4: setScalar64(d, X); return true;
        case 5: if (scc) setScalar(d, x); return true;
        case 6: if (scc) setScalar64(d, X); return true;
        case 7: setScalar(d, ~x); scc = ~x != 0; return true;
        case 8: setScalar64(d, ~X); scc = ~X != 0; return true;
        case 10: { // s_wqm_b64: a quad is on if any of its lanes is
            std::uint64_t r = 0;
            for (unsigned q = 0; q < 64; q += 4) if ((X >> q) & 15) r |= 15ull << q;
            setScalar64(d, r); scc = r != 0; return true; }
        case 9: { // s_wqm_b32
            std::uint32_t r = 0;
            for (unsigned q = 0; q < 32; q += 4) if ((x >> q) & 15) r |= 15u << q;
            setScalar(d, r); scc = r != 0; return true; }
        case 44: case 45: { // s_quadmask_b32 / b64: a bit per quad of 4 bits with one on
            std::uint64_t r = 0;
            for (unsigned q = 0; q < (i.opcode == 44 ? 8u : 16u); ++q) if ((X >> (4 * q)) & 15) r |= 1ull << q;
            if (i.opcode == 44) setScalar(d, std::uint32_t(r)); else setScalar64(d, r);
            scc = r != 0; return true; }
        // s_movrels (D = S[src + M0]) and s_movreld (S[D + M0] = src), M0
        // counting SGPRs; 47 and 49 move a pair.
        case 46: case 47: case 48: case 49: {
            const unsigned pair = i.opcode & 1;
            const std::uint64_t at = std::uint64_t(i.opcode <= 47 ? a : d) + s[124];
            if ((i.opcode <= 47 && a > 103) || at + pair > 103) return fail("s_movrel outside the SGPRs");
            if (i.opcode == 46) setScalar(d, s[at]);
            else if (i.opcode == 47) setScalar64(d, std::uint64_t(s[at]) | std::uint64_t(s[at + 1]) << 32);
            else if (i.opcode == 48) setScalar(unsigned(at), x);
            else setScalar64(unsigned(at), X);
            return true; }
        case 11: { std::uint32_t r = 0; for (unsigned b = 0; b < 32; ++b) r |= ((x >> b) & 1) << (31 - b); setScalar(d, r); return true; }
        case 15: { const unsigned n = gcn_detail::popcount64(x); setScalar(d, n); scc = n != 0; return true; }
        case 16: { const unsigned n = gcn_detail::popcount64(X); setScalar(d, n); scc = n != 0; return true; }
        case 19: { unsigned n = 0; while (n < 32 && !((x >> n) & 1)) ++n; setScalar(d, n == 32 ? ~0u : n); return true; }
        case 20: { unsigned n = 0; while (n < 64 && !((X >> n) & 1)) ++n; setScalar(d, n == 64 ? ~0u : n); return true; }
        case 21: { if (!x) { setScalar(d, ~0u); return true; } unsigned n = 0; while (!((x << n) & 0x80000000u)) ++n; setScalar(d, n); return true; }
        // s_flbit_i32_b64: leading zeros of the pair (-1 for none set).
        case 22: { if (!X) { setScalar(d, ~0u); return true; } unsigned n = 0; while (!((X << n) >> 63)) ++n; setScalar(d, n); return true; }
        // s_brev_b64, s_bcnt0_i32_b32/b64, s_ff0_i32_b32/b64.
        case 12: { std::uint64_t r = 0; for (unsigned b = 0; b < 64; ++b) r |= ((X >> b) & 1) << (63 - b); setScalar64(d, r); return true; }
        case 13: { const unsigned n = 32 - gcn_detail::popcount64(x); setScalar(d, n); scc = n != 0; return true; }
        case 14: { const unsigned n = 64 - gcn_detail::popcount64(X); setScalar(d, n); scc = n != 0; return true; }
        case 17: { unsigned n = 0; while (n < 32 && ((x >> n) & 1)) ++n; setScalar(d, n == 32 ? ~0u : n); return true; }
        case 18: { unsigned n = 0; while (n < 64 && ((X >> n) & 1)) ++n; setScalar(d, n == 64 ? ~0u : n); return true; }
        // s_flbit_i32 / s_flbit_i32_i64: leading bits equal to the sign bit
        // (-1 when every bit is), s_bitset0/1_b64.
        case 23: { if (x == 0 || x == ~0u) { setScalar(d, ~0u); return true; }
                   const std::uint32_t v = std::int32_t(x) < 0 ? ~x : x; unsigned n = 0; while (!((v << n) & 0x80000000u)) ++n; setScalar(d, n); return true; }
        case 24: { if (X == 0 || X == ~0ull) { setScalar(d, ~0u); return true; }
                   const std::uint64_t v = std::int64_t(X) < 0 ? ~X : X; unsigned n = 0; while (!((v << n) >> 63)) ++n; setScalar(d, n); return true; }
        case 28: setScalar64(d, (std::uint64_t(s[d]) | std::uint64_t(s[d + 1]) << 32) & ~(1ull << (x & 63))); return true;
        case 30: setScalar64(d, (std::uint64_t(s[d]) | std::uint64_t(s[d + 1]) << 32) | (1ull << (x & 63))); return true;
        case 25: setScalar(d, std::uint32_t(std::int32_t(std::int8_t(x)))); return true;
        case 26: setScalar(d, std::uint32_t(std::int32_t(std::int16_t(x)))); return true;
        case 27: setScalar(d, s[d] & ~(1u << (x & 31))); return true;
        case 29: setScalar(d, s[d] | (1u << (x & 31))); return true;
        case 31: setScalar64(d, pc + 4); return true;
        case 32: if (skips && !skips->returns(X)) return missedSkips(X); next = X; return true;
        case 33: if (skips && X != skips->call) return missedSkips(X); setScalar64(d, next); next = X; return true;
        case 36: return saveexec(X & exec());
        case 37: return saveexec(X | exec());
        case 38: return saveexec(X ^ exec());
        case 39: return saveexec(X & ~exec());
        case 40: return saveexec(X | ~exec());
        case 41: return saveexec(~(X & exec()));
        case 42: return saveexec(~(X | exec()));
        case 43: return saveexec(~(X ^ exec()));
        case 52: { const std::int32_t r = std::int32_t(x) < 0 ? -std::int32_t(x) : std::int32_t(x); setScalar(d, std::uint32_t(r)); scc = r != 0; return true; }
        default: return false;
        }
    }
    bool sopc(const GCNInstruction& i) {
        const std::uint32_t x = scalar(i.word0 & 0xff, i), y = scalar((i.word0 >> 8) & 0xff, i);
        static const unsigned conds[] = {2, 5, 4, 6, 1, 3};
        if (i.opcode < 6) scc = gcn_detail::compareI(conds[i.opcode], std::int32_t(x), std::int32_t(y));
        else if (i.opcode < 12) scc = gcn_detail::compareI(conds[i.opcode - 6], x, y);
        else if (i.opcode == 12) scc = !((x >> (y & 31)) & 1);
        else if (i.opcode == 13) scc = (x >> (y & 31)) & 1;
        else if (i.opcode == 14) scc = !((scalar64(i.word0 & 0xff, i) >> (y & 63)) & 1);
        else if (i.opcode == 15) scc = (scalar64(i.word0 & 0xff, i) >> (y & 63)) & 1;
        else return false;
        return true;
    }
    bool sopp(const GCNInstruction& i, std::uint64_t pc, std::uint64_t& next, bool& ended) {
        const std::uint64_t target = pc + 4 + 4 * std::int64_t(std::int16_t(i.word0 & 0xffff));
        switch (i.opcode) {
        case 10: // s_barrier
            if (stopAtBarrier) { atBarrier = true; barrierPc = next; ended = true; }
            return true;
        case 0: case 12: case 13: case 14: case 15: case 16: case 17: case 19: case 20: case 21: case 22:
            return true; // nop, waitcnt, halt, sleep, priority, messages, cache/perf hints
        case 1: ended = true; return true;
        case 2: next = target; return true;
        case 4: if (!scc) next = target; return true;
        case 5: if (scc) next = target; return true;
        case 6: if (vccMask() == 0) next = target; return true;
        case 7: if (vccMask() != 0) next = target; return true;
        case 8: if (exec() == 0) next = target; return true;
        case 9: if (exec() != 0) next = target; return true;
        default: return false;
        }
    }
    bool smrd(const GCNInstruction& i) {
        const unsigned d = (i.word0 >> 15) & 0x7f, base = ((i.word0 >> 9) & 0x3f) * 2;
        static const unsigned counts[] = {1, 2, 4, 8, 16};
        if (i.opcode == 30) { setScalar64(d, 0); return true; }       // s_memtime
        if (i.opcode == 29 || i.opcode == 31) return true;            // cache invalidation
        if ((i.opcode & 7) > 4 || (i.opcode > 12)) return false;
        const unsigned count = counts[i.opcode & 7];
        std::uint64_t offset;
        if (i.word0 & 0x100) offset = 4ull * (i.word0 & 0xff);
        else if (i.hasLiteral) offset = 4ull * i.literal;
        else offset = scalar(i.word0 & 0xff, i);
        std::uint64_t address;
        std::uint64_t limit = std::numeric_limits<std::uint64_t>::max();
        if (i.opcode >= 8) { // s_buffer_load: V# base; NUM_RECORDS counts STRIDE-byte records (bytes if 0)
            address = (std::uint64_t(s[base]) | std::uint64_t(s[base + 1] & 0xfff) << 32) + offset;
            const std::uint32_t stride = (s[base + 1] >> 16) & 0x3fff;
            limit = stride ? std::uint64_t(s[base + 2]) * stride : s[base + 2];
        } else {
            address = ((std::uint64_t(s[base]) | std::uint64_t(s[base + 1]) << 32) & 0xffffffffffffull) + offset;
        }
        if (resource && !(tableLoads && std::binary_search(tableLoads->begin(), tableLoads->end(), 4ull * i.word))) {
            if (i.opcode >= 8) resource(address - offset, limit);
            else resource(address, 4ull * count);
        }
        if (resultsUnneeded_) return true; // named only (gcnScanSkips' namedLoads): nothing reads its registers
        std::uint32_t words[16];
        // One read for the whole load when it is within its limit (a read goes
        // through the game's memory lock: one per word cost resource scans dearly).
        if (offset + 4ull * count <= limit && memory_.read(address, words, 4ull * count)) {
            for (unsigned n = 0; n < count; ++n) setScalar(d + n, words[n]);
            if (scalarLoad) scalarLoad(4ull * i.word, address, words, count);
            return true;
        }
        for (unsigned n = 0; n < count; ++n) {
            std::uint32_t value = 0;
            if (offset + 4 * n + 4 <= limit && !memory_.read(address + 4 * n, &value, 4)) return fail("unreadable scalar load");
            setScalar(d + n, value);
            words[n] = value;
        }
        if (scalarLoad) scalarLoad(4ull * i.word, address, words, count);
        return true;
    }

    // ---- vector ALU ----
    // VOPC, VOP2 and VOP1 are normalized to their VOP3 opcode numbers.
    // What a vector opcode's name says (VOP3 numbering: VOPC 0-255, VOP2
    // 256-319, VOP3 320-383, VOP1 384 and up), worked out once: building the
    // name for every instruction run was a sixth of CoD's resource scans.
    struct VectorTraits { bool valid = false, floatIn = false, floatOut = false; };
    static const VectorTraits& vectorTraits(unsigned op) {
        static const std::array<VectorTraits, 640> table = [] {
            std::array<VectorTraits, 640> t{};
            for (unsigned n = 0; n < t.size(); ++n) {
                GCNInstruction i{};
                if (n < 256) { i.encoding = GCNEncoding::vopc; i.opcode = std::uint16_t(n); }
                else if (n < 320) { i.encoding = GCNEncoding::vop2; i.opcode = std::uint16_t(n - 256); }
                else if (n < 384) { i.encoding = GCNEncoding::vop3; i.opcode = std::uint16_t(n); }
                else { i.encoding = GCNEncoding::vop1; i.opcode = std::uint16_t(n - 384); }
                const std::string name = gcnMnemonic(i);
                if (name.empty()) continue;
                const bool floatIn = gcn_detail::endsWith(name, "_f32");
                t[n].valid = true;
                t[n].floatIn = floatIn;
                t[n].floatOut = (floatIn && name.compare(0, 5, "v_cmp") != 0 && name != "v_cvt_u32_f32" &&
                                 name != "v_cvt_i32_f32" && name != "v_cvt_pkrtz_f16_f32" && name != "v_cvt_flr_i32_f32" &&
                                 name != "v_cvt_rpi_i32_f32" && name != "v_frexp_exp_i32_f32" && name != "v_cvt_f16_f32") ||
                                name.compare(0, 10, "v_cvt_f32_") == 0;
            }
            return t;
        }();
        static const VectorTraits none{};
        return op < table.size() ? table[op] : none;
    }
    bool vector(const GCNInstruction& i) {
        unsigned op, dst, src[3] = {0, 0, 0};
        unsigned abs = 0, neg = 0, omod = 0, sdst = vcc;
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
        const VectorTraits& traits = vectorTraits(op);
        if (!traits.valid) return false;
        const bool floatIn = traits.floatIn, floatOut = traits.floatOut;
        auto operand = [&](unsigned n, unsigned lane) {
            std::uint32_t x = source(src[n], lane, i);
            if (floatIn) { if ((abs >> n) & 1) x &= 0x7fffffffu; if ((neg >> n) & 1) x ^= 0x80000000u; }
            return x;
        };
        auto finish = [&](std::uint32_t x) {
            if (!floatOut || (!clamp && !omod)) return x;
            float f = gcn_detail::f32(x);
            if (omod == 1) f *= 2; else if (omod == 2) f *= 4; else if (omod == 3) f *= 0.5f;
            if (clamp) f = gcn_detail::fmin(gcn_detail::fmax(f, 0.0f), 1.0f);
            return gcn_detail::u32(f);
        };
        using gcn_detail::f32; using gcn_detail::u32;
        // Compares (VOPC 0-255) write a lane mask; v_cmpx also writes EXEC.
        if (op < 256) {
            const unsigned family = op >> 4, cond = op & 15;
            std::uint64_t result = 0;
            for (unsigned lane = 0; lane < lanes_; ++lane) {
                if (!active(lane)) continue;
                const std::uint32_t a = operand(0, lane), b = operand(1, lane);
                bool r;
                if (family == 0 || family == 1 || family == 4 || family == 5) r = gcn_detail::compareF(cond, f32(a), f32(b));
                else if ((family == 8 || family == 9) && cond == 8) r = gcn_detail::floatClass(f32(a), b);
                else if ((family == 8 || family == 9) && cond < 8) r = gcn_detail::compareI(cond, std::int32_t(a), std::int32_t(b));
                else if ((family == 12 || family == 13) && cond < 8) r = gcn_detail::compareI(cond, a, b);
                else if ((family == 10 || family == 11) && cond < 8)
                    r = gcn_detail::compareI(cond, std::int64_t(scalarOr64(src[0], lane, i)), std::int64_t(scalarOr64(src[1], lane, i)));
                else if ((family == 14 || family == 15) && cond < 8)
                    r = gcn_detail::compareI(cond, scalarOr64(src[0], lane, i), scalarOr64(src[1], lane, i));
                else if (family == 2 || family == 3 || family == 6 || family == 7)
                    r = gcn_detail::compareF(cond, gcn_detail::f64(f64Source(src[0], lane, i, 0, abs, neg)),
                                             gcn_detail::f64(f64Source(src[1], lane, i, 1, abs, neg)));
                else if ((family == 10 || family == 11) && cond == 8)
                    r = gcn_detail::doubleClass(f64Source(src[0], lane, i, 0, abs, neg), b);
                else return false;
                if (r) result |= 1ull << lane;
            }
            setScalar64(sdst, result);
            if (family & 1) setExec(result);
            return true;
        }
        if (const int kind = f64Kind(op)) {
            // 64-bit floats in host doubles: a pair result (kind 1) or a dword (2).
            using gcn_detail::f64; using gcn_detail::u64;
            for (unsigned lane = 0; lane < lanes_; ++lane) {
                if (!active(lane)) continue;
                auto d = [&](unsigned n) { return f64(f64Source(src[n], lane, i, n, abs, neg)); };
                auto fsrc = [&]() { std::uint32_t x = source(src[0], lane, i); if (abs & 1) x &= 0x7fffffffu; if (neg & 1) x ^= 0x80000000u; return x; };
                double r = 0;
                std::uint32_t word = 0;
                switch (op) {
                case 384 + 3: { const double x = d(0); word = std::isnan(x) ? 0 : x >= 2147483647.0 ? 0x7fffffffu : x <= -2147483648.0 ? 0x80000000u : std::uint32_t(std::int32_t(x)); break; }
                case 384 + 4: r = double(std::int32_t(source(src[0], lane, i))); break;
                case 384 + 15: {
                    float x = float(d(0));
                    if (omod == 1) x *= 2; else if (omod == 2) x *= 4; else if (omod == 3) x *= 0.5f;
                    if (clamp) x = std::fmin(std::fmax(x, 0.0f), 1.0f);
                    word = u32(x); break; }
                case 384 + 16: r = double(f32(fsrc())); break;
                case 384 + 21: { const double x = d(0); word = std::isnan(x) || x <= 0 ? 0 : x >= 4294967295.0 ? 0xffffffffu : std::uint32_t(x); break; }
                case 384 + 22: r = double(source(src[0], lane, i)); break;
                case 384 + 23: r = std::trunc(d(0)); break;
                case 384 + 24: r = std::ceil(d(0)); break;
                case 384 + 25: r = std::nearbyint(d(0)); break;
                case 384 + 26: r = std::floor(d(0)); break;
                case 384 + 47: case 384 + 48: r = 1.0 / d(0); break;
                case 384 + 49: case 384 + 50: r = 1.0 / std::sqrt(d(0)); break;
                case 384 + 52: r = std::sqrt(d(0)); break;
                case 384 + 60: { int e = 0; const double x = d(0); std::frexp(x, &e); word = x == 0 || !std::isfinite(x) ? 0 : std::uint32_t(e); break; }
                case 384 + 61: { int e = 0; const double x = d(0); r = std::isfinite(x) ? std::frexp(x, &e) : x; break; }
                case 384 + 62: { const double x = d(0); r = std::isinf(x) ? std::nan("") : std::fmin(x - std::floor(x), 0x1.fffffffffffffp-1); break; }
                case 332: case 368: r = std::fma(d(0), d(1), d(2)); break;
                case 352: r = d(2) / d(1); break; // div_fixup: numerator / denominator, as the translator
                case 356: r = d(0) + d(1); break;
                case 357: r = d(0) * d(1); break;
                case 358: r = std::fmin(d(0), d(1)); break;
                case 359: r = std::fmax(d(0), d(1)); break;
                case 360: r = std::ldexp(d(0), std::int32_t(source(src[1], lane, i))); break;
                case 366: r = d(0); break; // div_scale: no scaling, VCC 0
                default: return false;
                }
                if (kind == 2) { v(dst, lane) = word; continue; }
                if (op != 366 && op != 384 + 16 && op != 384 + 4 && op != 384 + 22) {
                    if (omod == 1) r *= 2; else if (omod == 2) r *= 4; else if (omod == 3) r *= 0.5;
                    if (clamp) r = std::fmin(std::fmax(r, 0.0), 1.0);
                }
                const std::uint64_t bits = u64(r);
                v(dst, lane) = std::uint32_t(bits); v(dst + 1, lane) = std::uint32_t(bits >> 32);
            }
            if (op == 366) setScalar64(sdst, 0);
            return true;
        }
        if (op == 384 + 2) { // v_readfirstlane_b32
            for (unsigned lane = 0; lane < lanes_; ++lane) if (active(lane)) { setScalar(dst, source(src[0], lane, i)); return true; }
            setScalar(dst, source(src[0], 0, i)); return true;
        }
        if (op == 384 + 0 || op == 384 + 65) return true; // v_nop, v_clrexcp
        std::uint64_t carry = 0;
        const std::uint64_t carryIn = (op >= 296 && op <= 298) ? (vop3 ? scalar64(src[2], i) : vccMask()) : 0;
        const std::uint64_t select = op == 256 ? (vop3 ? scalar64(src[2], i) : vccMask()) : 0;
        // Written for every active lane before the second loop reads it (high:
        // by the two wide opcodes only); zeroing 512 bytes per instruction was
        // a quarter of this function in CoD's resource scans.
        std::array<std::uint32_t, 64> results, high;
        const bool wide = op == 374 || op == 375 || (op >= 353 && op <= 355);
        for (unsigned lane = 0; lane < lanes_; ++lane) {
            if (!active(lane)) continue;
            const std::uint32_t a = operand(0, lane), b = (op >= 384 && op < 512) ? 0 : operand(1, lane);
            const std::uint32_t c = vop3 && op >= 320 && op < 384 ? operand(2, lane) : 0;
            const float fa = f32(a), fb = f32(b), fc = f32(c);
            const std::uint32_t cin = (carryIn >> lane) & 1;
            std::uint32_t r = 0;
            switch (op) {
            case 256: r = (select >> lane) & 1 ? b : a; break;
            case 259: r = u32(fa + fb); break;
            case 260: r = u32(fa - fb); break;
            case 261: r = u32(fb - fa); break;
            case 262: r = (fa == 0 || fb == 0) ? v(dst, lane) : u32(fa * fb + f32(v(dst, lane))); break; // v_mac_legacy_f32
            case 269: r = u32(fa < fb ? fa : fb); break;  // v_min_legacy_f32: the second operand when unordered
            case 270: r = u32(fa >= fb ? fa : fb); break; // v_max_legacy_f32
            case 263: r = (fa == 0 || fb == 0) ? 0 : u32(fa * fb); break;
            case 264: r = u32(fa * fb); break;
            case 265: r = std::uint32_t(std::int64_t(std::int32_t(a << 8) / 256) * (std::int32_t(b << 8) / 256)); break;
            case 267: r = (a & 0xffffff) * (b & 0xffffff); break;
            case 266: r = std::uint32_t(std::uint64_t(std::int64_t(std::int32_t(a << 8) / 256) * (std::int32_t(b << 8) / 256)) >> 32); break;
            case 268: r = std::uint32_t((std::uint64_t(a & 0xffffff) * (b & 0xffffff)) >> 32); break;
            case 271: r = u32(gcn_detail::fmin(fa, fb)); break;
            case 272: r = u32(gcn_detail::fmax(fa, fb)); break;
            case 273: r = std::uint32_t(std::min(std::int32_t(a), std::int32_t(b))); break;
            case 274: r = std::uint32_t(std::max(std::int32_t(a), std::int32_t(b))); break;
            case 275: r = std::min(a, b); break;
            case 276: r = std::max(a, b); break;
            case 277: r = a >> (b & 31); break;
            case 278: r = b >> (a & 31); break;
            case 279: r = std::uint32_t(std::int32_t(a) >> (b & 31)); break;
            case 280: r = std::uint32_t(std::int32_t(b) >> (a & 31)); break;
            case 281: r = a << (b & 31); break;
            case 282: r = b << (a & 31); break;
            case 283: r = a & b; break;
            case 284: r = a | b; break;
            case 285: r = a ^ b; break;
            case 286: r = ((1u << (a & 31)) - 1) << (b & 31); break;
            case 287: r = u32(fa * fb + f32(v(dst, lane))); break;
            case 288: r = u32(fa * f32(i.literal) + fb); break;
            case 289: r = u32(fa * fb + f32(i.literal)); break;
            case 290: r = gcn_detail::popcount64(a) + b; break;
            case 291: r = gcn_detail::popcount64(lane < 32 ? a & ((1u << lane) - 1) : a) + b; break;
            case 292: r = (lane < 32 ? 0 : gcn_detail::popcount64(a & ((1u << (lane - 32)) - 1))) + b; break;
            case 293: { const std::uint64_t x = std::uint64_t(a) + b; r = std::uint32_t(x); if (x >> 32) carry |= 1ull << lane; break; }
            case 294: r = a - b; if (b > a) carry |= 1ull << lane; break;
            case 295: r = b - a; if (a > b) carry |= 1ull << lane; break;
            case 296: { const std::uint64_t x = std::uint64_t(a) + b + cin; r = std::uint32_t(x); if (x >> 32) carry |= 1ull << lane; break; }
            case 297: { const std::uint64_t sub = std::uint64_t(b) + cin; r = std::uint32_t(a - sub); if (sub > a) carry |= 1ull << lane; break; }
            case 298: { const std::uint64_t sub = std::uint64_t(a) + cin; r = std::uint32_t(b - sub); if (sub > b) carry |= 1ull << lane; break; }
            case 299: r = u32(std::ldexp(fa, std::int32_t(b))); break;
            // v_cvt_pkaccum_u8_f32 (into the old value) and v_cvt_pk_u8_f32 (into c).
            case 300: case 350: {
                const unsigned shift = 8 * (b & 3);
                r = ((op == 300 ? v(dst, lane) : c) & ~(0xffu << shift)) | std::min(gcn_detail::cvtU32(std::nearbyint(fa)), 255u) << shift;
                break; }
            case 301: case 302: r = pknorm(fa, op == 301) | pknorm(fb, op == 301) << 16; break;
            case 304: r = std::min(a, 65535u) | std::min(b, 65535u) << 16; break;
            case 305: { const auto narrow = [](std::uint32_t x) { return std::uint32_t(std::clamp(std::int32_t(x), -32768, 32767)) & 0xffffu; };
                r = narrow(a) | narrow(b) << 16; break; }
            case 333: // v_lerp_u8
                for (unsigned k = 0; k < 32; k += 8) r |= ((((a >> k) & 0xff) + ((b >> k) & 0xff) + ((c >> k) & 1)) >> 1) << k;
                break;
            // v_lshl_b64, v_lshr_b64, v_ashr_i64: src0 is 64-bit.
            case 353: case 354: case 355: {
                const std::uint64_t x = scalarOr64(src[0], lane, i);
                const unsigned n = b & 63;
                const std::uint64_t y = op == 353 ? x << n : op == 354 ? x >> n : std::uint64_t(std::int64_t(x) >> n);
                r = std::uint32_t(y); high[lane] = std::uint32_t(y >> 32); break; }
            case 303: r = gcn_detail::f16Rtz(fa) | std::uint32_t(gcn_detail::f16Rtz(fb)) << 16; break;
            case 320: r = (fa == 0 || fb == 0) ? u32(fc) : u32(fa * fb + fc); break;
            case 321: r = u32(fa * fb + fc); break;
            case 322: r = std::uint32_t(std::int64_t(std::int32_t(a << 8) / 256) * (std::int32_t(b << 8) / 256) + std::int32_t(c)); break;
            case 323: r = (a & 0xffffff) * (b & 0xffffff) + c; break;
            case 324: case 325: case 326: case 327: r = cube(op, fa, fb, fc); break;
            case 328: r = (c & 31) ? (a >> (b & 31)) & ((1u << (c & 31)) - 1) : 0; break;
            case 329: { const unsigned width = c & 31; if (!width) { r = 0; break; }
                        const std::uint32_t field = (a >> (b & 31)) & ((1u << width) - 1);
                        r = std::uint32_t(std::int32_t(field << (32 - width)) >> (32 - width)); break; }
            case 330: r = (a & b) | (~a & c); break;
            case 331: r = u32(std::fma(fa, fb, fc)); break;
            case 334: r = std::uint32_t(((std::uint64_t(a) << 32) | b) >> (c & 31)); break;
            case 335: r = std::uint32_t(((std::uint64_t(a) << 32) | b) >> (8 * (c & 3))); break;
            case 337: r = u32(gcn_detail::fmin(gcn_detail::fmin(fa, fb), fc)); break;
            case 338: r = std::uint32_t(std::min({std::int32_t(a), std::int32_t(b), std::int32_t(c)})); break;
            case 339: r = std::min({a, b, c}); break;
            case 340: r = u32(gcn_detail::fmax(gcn_detail::fmax(fa, fb), fc)); break;
            case 341: r = std::uint32_t(std::max({std::int32_t(a), std::int32_t(b), std::int32_t(c)})); break;
            case 342: r = std::max({a, b, c}); break;
            case 343: r = u32(gcn_detail::med3(fa, fb, fc)); break;
            case 344: r = std::uint32_t(gcn_detail::med3i(std::int32_t(a), std::int32_t(b), std::int32_t(c))); break;
            case 345: r = gcn_detail::med3i(a, b, c); break;
            case 349: r = (a > b ? a - b : b - a) + c; break;
            // v_sad_u8, v_sad_hi_u8, v_sad_u16: sums of absolute differences.
            case 346: case 347: case 348: {
                const unsigned step = op == 348 ? 16 : 8;
                const std::uint32_t mask = op == 348 ? 0xffffu : 0xffu;
                std::uint32_t sum = 0;
                for (unsigned k = 0; k < 32; k += step) { const std::uint32_t x = (a >> k) & mask, y = (b >> k) & mask; sum += x > y ? x - y : y - x; }
                r = (op == 347 ? sum << 16 : sum) + c; break; }
            // v_div_fixup_f32 (quotient, denominator, numerator): the IEEE
            // quotient, as the translator gives it (special cases included).
            case 351: r = u32(fc / fb); break;
            case 361: case 363: r = a * b; break;
            case 362: r = std::uint32_t((std::uint64_t(a) * b) >> 32); break;
            case 364: r = std::uint32_t(std::uint64_t(std::int64_t(std::int32_t(a)) * std::int32_t(b)) >> 32); break;
            case 365: r = a; break;                 // v_div_scale_f32: no rescaling, VCC clear
            case 367: r = u32(std::fma(fa, fb, fc)); break;
            case 374: { const std::uint64_t x = std::uint64_t(a) * b + scalarOr64(src[2], lane, i);
                        r = std::uint32_t(x); high[lane] = std::uint32_t(x >> 32); break; }
            case 375: { const std::uint64_t x = std::uint64_t(std::int64_t(std::int32_t(a)) * std::int32_t(b)) + scalarOr64(src[2], lane, i);
                        r = std::uint32_t(x); high[lane] = std::uint32_t(x >> 32); break; }
            case 385: r = a; break;
            case 389: r = u32(float(std::int32_t(a))); break;
            case 390: r = u32(float(a)); break;
            case 391: r = gcn_detail::cvtU32(fa); break;
            case 392: r = std::uint32_t(gcn_detail::cvtI32(fa)); break;
            case 394: r = gcn_detail::f16Rtz(fa); break;
            case 395: r = u32(gcn_detail::f16(a & 0xffff)); break;
            case 396: r = std::uint32_t(gcn_detail::cvtI32(std::floor(fa + 0.5f))); break;
            case 397: r = std::uint32_t(gcn_detail::cvtI32(std::floor(fa))); break;
            case 398: r = u32(float(std::int32_t(a << 28) >> 28) / 16.0f); break;
            case 401: case 402: case 403: case 404: r = u32(float((a >> (8 * (op - 401))) & 0xff)); break;
            case 416: r = u32(fa - std::floor(fa)); break;
            case 417: r = u32(std::trunc(fa)); break;
            case 418: r = u32(std::ceil(fa)); break;
            case 419: r = u32(std::nearbyint(fa)); break;
            case 420: r = u32(std::floor(fa)); break;
            case 421: r = u32(std::exp2(fa)); break;
            case 422: case 423: r = u32(std::log2(fa)); break;
            case 424: case 425: case 426: case 427: r = u32(1.0f / fa); break;
            case 428: case 429: case 430: r = u32(1.0f / std::sqrt(fa)); break;
            case 435: r = u32(std::sqrt(fa)); break;
            case 437: r = u32(std::sin(fa * 6.28318530718f)); break;
            case 438: r = u32(std::cos(fa * 6.28318530718f)); break;
            case 439: r = ~a; break;
            case 440: { r = 0; for (unsigned bit = 0; bit < 32; ++bit) r |= ((a >> bit) & 1) << (31 - bit); break; }
            case 441: { if (!a) { r = ~0u; break; } r = 0; while (!((a << r) & 0x80000000u)) ++r; break; }
            case 442: { if (!a) { r = ~0u; break; } r = 0; while (!((a >> r) & 1)) ++r; break; }
            case 447: { int e = 0; std::frexp(fa, &e); r = std::uint32_t(fa == 0 || !std::isfinite(fa) ? 0 : e); break; }
            case 448: { int e = 0; r = std::isfinite(fa) ? u32(std::frexp(fa, &e)) : a; break; }
            default: return false;
            }
            results[lane] = finish(r);
        }
        for (unsigned lane = 0; lane < lanes_; ++lane) {
            if (!active(lane)) continue;
            v(dst, lane) = results[lane];
            if (wide) v(dst + 1, lane) = high[lane];
        }
        if ((op >= 293 && op <= 298)) setScalar64(sdst, carry);
        if (op == 365 || op == 374 || op == 375) setScalar64(sdst, 0);
        return true;
    }
    // 1: a 64-bit float instruction with a pair result, 2: one with a dword
    // result (conversions to 32 bits, frexp's exponent), 0: neither.
    static int f64Kind(unsigned op) {
        switch (op) {
        case 384 + 3: case 384 + 15: case 384 + 21: case 384 + 60: return 2;
        case 384 + 4: case 384 + 16: case 384 + 22: case 384 + 23: case 384 + 24: case 384 + 25: case 384 + 26:
        case 384 + 47: case 384 + 48: case 384 + 49: case 384 + 50: case 384 + 52: case 384 + 61: case 384 + 62:
        case 332: case 352: case 356: case 357: case 358: case 359: case 360: case 366: case 368: return 1;
        default: return 0;
        }
    }
    // A 64-bit float source: a VGPR or SGPR pair, or a constant (the float
    // constants as doubles, a literal as the high word), with abs and neg.
    std::uint64_t f64Source(unsigned code, unsigned lane, const GCNInstruction& i, unsigned n, unsigned abs, unsigned neg) {
        static const std::uint64_t doubles[8] = {0x3fe0000000000000ull, 0xbfe0000000000000ull, 0x3ff0000000000000ull, 0xbff0000000000000ull,
                                                 0x4000000000000000ull, 0xc000000000000000ull, 0x4010000000000000ull, 0xc010000000000000ull};
        std::uint64_t x;
        if (code >= 256) x = std::uint64_t(v(code - 256, lane)) | std::uint64_t(v(code - 255, lane)) << 32;
        else if (code >= 240 && code <= 247) x = doubles[code - 240];
        else if (code == 255) x = std::uint64_t(i.literal) << 32;
        else x = scalar64(code, i);
        if ((abs >> n) & 1) x &= 0x7fffffffffffffffull;
        if ((neg >> n) & 1) x ^= 0x8000000000000000ull;
        return x;
    }
    std::uint64_t scalarOr64(unsigned code, unsigned lane, const GCNInstruction& i) {
        if (code >= 256) return std::uint64_t(v(code - 256, lane)) | std::uint64_t(v(code - 255, lane)) << 32;
        return scalar64(code, i);
    }
    static std::uint32_t cube(unsigned op, float x, float y, float z) {
        const float ax = std::fabs(x), ay = std::fabs(y), az = std::fabs(z);
        float id, sc, tc, ma;
        if (az >= ax && az >= ay) { id = z < 0 ? 5 : 4; sc = z < 0 ? -x : x; tc = -y; ma = 2 * z; }
        else if (ay >= ax) { id = y < 0 ? 3 : 2; sc = x; tc = y < 0 ? -z : z; ma = 2 * y; }
        else { id = x < 0 ? 1 : 0; sc = x < 0 ? z : -z; tc = -y; ma = 2 * x; }
        const float r = op == 324 ? id : op == 325 ? sc : op == 326 ? tc : ma;
        return gcn_detail::u32(r);
    }

    // One half of v_cvt_pknorm_i16_f32 / v_cvt_pknorm_u16_f32.
    static std::uint32_t pknorm(float x, bool sign) {
        const float inside = gcn_detail::fmin(gcn_detail::fmax(x, sign ? -1.0f : 0.0f), 1.0f);
        return std::uint32_t(std::int32_t(std::nearbyint(inside * (sign ? 32767.0f : 65535.0f)))) & 0xffffu;
    }

    // ---- interpolation, cross-lane, memory, export ----
    bool vintrp(const GCNInstruction& i) {
        if (!attribute) return fail("interpolation without attributes");
        const unsigned dst = (i.word0 >> 18) & 0xff, src = i.word0 & 0xff;
        const unsigned attr = (i.word0 >> 10) & 0x3f, chan = (i.word0 >> 8) & 3;
        const GCNAttributePlane plane = attribute(attr, chan);
        for (unsigned lane = 0; lane < lanes_; ++lane) {
            if (!active(lane)) continue;
            const float weight = gcn_detail::f32(v(src, lane));
            float r;
            if (i.opcode == 0) r = plane.p0 + weight * plane.p10;
            else if (i.opcode == 1) r = gcn_detail::f32(v(dst, lane)) + weight * plane.p20;
            else r = (src & 3) == 0 ? plane.p10 : (src & 3) == 1 ? plane.p20 : plane.p0;
            v(dst, lane) = gcn_detail::u32(r);
        }
        return true;
    }
    // LDS accesses, lane by lane in lane order (atomics return the value
    // before this lane's operation), as GCNTranslator::ldsAccess.
    bool ldsInside(std::uint32_t a) const { return a < ldsBytes && ldsBytes - a >= 4 && a < 65536; }
    std::uint32_t ldsLoad(std::uint32_t a) { a &= ~3u; return ldsInside(a) ? lds[a >> 2] : 0; }
    void ldsStore(std::uint32_t a, std::uint32_t value) { a &= ~3u; if (ldsInside(a)) lds[a >> 2] = value; }
    bool ldsAccess(const GCNInstruction& i) {
        if ((i.word0 >> 17) & 1) return fail("GDS access");
        if (lds.empty()) lds.assign(16384, 0);
        ldsTouched_ = true;
        const unsigned op = i.opcode, addr = i.word1 & 0xff, d0 = (i.word1 >> 8) & 0xff, d1 = (i.word1 >> 16) & 0xff, dst = i.word1 >> 24;
        const unsigned off0 = i.word0 & 0xff, off1 = (i.word0 >> 8) & 0xff, off = i.word0 & 0xffff;
        const bool atomic = op <= 11 || op == 16 || (op >= 32 && op <= 43) || op == 45 || op == 48;
        const bool known = op == 13 || op == 14 || op == 15 || op == 30 || op == 31 || op == 77 || op == 78 || op == 79 ||
                           op == 54 || op == 55 || op == 56 || (op >= 57 && op <= 60) || op == 118 || op == 119 || op == 120 || atomic;
        if (!known) return false;
        for (unsigned lane = 0; lane < lanes_; ++lane) {
            if (!active(lane)) continue;
            const std::uint32_t a = v(addr, lane);
            auto store = [&](unsigned bytes, unsigned reg) { ldsStore(a + bytes, v(reg, lane)); };
            std::uint32_t got[4] = {};
            unsigned count = 0;
            if (op == 13) store(off, d0);
            else if (op == 30 || op == 31) {
                const std::uint32_t at = a + off, w = at & ~3u, bits = op == 30 ? 8 : 16, shift = (at & 3) * 8;
                const std::uint32_t mask = std::uint32_t((1ull << bits) - 1) << shift;
                if (ldsInside(w)) lds[w >> 2] = (lds[w >> 2] & ~mask) | ((v(d0, lane) << shift) & mask);
            } else if (op == 14 || op == 15) { const unsigned k = op == 15 ? 256 : 4; store(off0 * k, d0); store(off1 * k, d1); }
            else if (op == 77) { store(off, d0); store(off + 4, d0 + 1); }
            else if (op == 78 || op == 79) {
                const unsigned k = op == 79 ? 512 : 8;
                store(off0 * k, d0); store(off0 * k + 4, d0 + 1); store(off1 * k, d1); store(off1 * k + 4, d1 + 1);
            } else if (op == 54) { got[0] = ldsLoad(a + off); count = 1; }
            else if (op >= 57 && op <= 60) {
                const std::uint32_t at = a + off, bits = op <= 58 ? 8 : 16;
                std::uint32_t r = (ldsLoad(at) >> ((at & 3) * 8)) & ((1u << bits) - 1);
                if ((op == 57 || op == 59) && ((r >> (bits - 1)) & 1)) r |= ~((1u << bits) - 1);
                got[0] = r; count = 1;
            } else if (op == 55 || op == 56) { const unsigned k = op == 56 ? 256 : 4; got[0] = ldsLoad(a + off0 * k); got[1] = ldsLoad(a + off1 * k); count = 2; }
            else if (op == 118) { got[0] = ldsLoad(a + off); got[1] = ldsLoad(a + off + 4); count = 2; }
            else if (op == 119 || op == 120) {
                const unsigned k = op == 120 ? 512 : 8;
                got[0] = ldsLoad(a + off0 * k); got[1] = ldsLoad(a + off0 * k + 4);
                got[2] = ldsLoad(a + off1 * k); got[3] = ldsLoad(a + off1 * k + 4); count = 4;
            } else {
                const unsigned kind = op == 45 ? 13 : op & 31;
                const std::uint32_t at = (a + off) & ~3u, data = v(d0, lane), data2 = v(d1, lane);
                if (!ldsInside(at)) { if (op >= 32) { got[0] = 0; count = 1; } }
                else {
                    std::uint32_t& p = lds[at >> 2];
                    const std::uint32_t old = p;
                    switch (kind) {
                    case 0: p = old + data; break;           case 1: p = old - data; break;
                    case 2: p = data - old; break;           case 3: p = old >= data ? 0 : old + 1; break;
                    case 4: p = (old == 0 || old > data) ? data : old - 1; break;
                    case 5: p = std::int32_t(old) < std::int32_t(data) ? old : data; break;
                    case 6: p = std::int32_t(old) > std::int32_t(data) ? old : data; break;
                    case 7: p = old < data ? old : data; break; case 8: p = old > data ? old : data; break;
                    case 9: p = old & data; break;           case 10: p = old | data; break;
                    case 11: p = old ^ data; break;          case 13: p = data; break;
                    case 16: p = old == data ? data2 : old; break;
                    default: break;
                    }
                    if (op >= 32) { got[0] = old; count = 1; }
                }
            }
            for (unsigned k = 0; k < count; ++k) v(dst + k, lane) = got[k];
        }
        return true;
    }
    bool ds(const GCNInstruction& i) {
        if (i.opcode != 53) return ldsAccess(i);
        const unsigned dst = i.word1 >> 24, src = i.word1 & 0xff;
        const unsigned offset = i.word0 & 0xffff;
        std::array<std::uint32_t, 64> r{};
        for (unsigned lane = 0; lane < lanes_; ++lane) {
            unsigned from;
            if (offset & 0x8000) from = (lane & ~3u) | ((offset >> (2 * (lane & 3))) & 3);
            else from = (lane & 0x20) | ((((lane & 31) & (offset & 31)) | ((offset >> 5) & 31)) ^ ((offset >> 10) & 31));
            r[lane] = from < lanes_ && active(from) ? v(src, from) : 0;
        }
        for (unsigned lane = 0; lane < lanes_; ++lane) if (active(lane)) v(dst, lane) = r[lane];
        return true;
    }
    // Buffer formats (V# DATA_FORMAT/NUM_FORMAT): 8/16/32-bit channel layouts.
    static bool bufferLayout(unsigned dfmt, unsigned& channels, unsigned& bits) {
        switch (dfmt) {
        case 1: channels = 1; bits = 8; return true;   case 2: channels = 1; bits = 16; return true;
        case 3: channels = 2; bits = 8; return true;   case 4: channels = 1; bits = 32; return true;
        case 5: channels = 2; bits = 16; return true;  case 10: channels = 4; bits = 8; return true;
        case 11: channels = 2; bits = 32; return true; case 12: channels = 4; bits = 16; return true;
        case 13: channels = 3; bits = 32; return true; case 14: channels = 4; bits = 32; return true;
        default: return false;
        }
    }
    // Packed data formats, x in the low bits (as gcn_packed_width): 6 10_11_11,
    // 7 11_11_10, 9 2_10_10_10 (normals); 0 past the format's components.
    static unsigned packedWidth(unsigned dfmt, unsigned c) {
        if (dfmt == 9) return c < 3 ? 10 : c == 3 ? 2 : 0;
        if (dfmt == 6) return c < 2 ? 11 : c == 2 ? 10 : 0;
        if (dfmt == 7) return c == 0 ? 10 : c < 3 ? 11 : 0;
        return 0;
    }
    static std::uint32_t packedComponent(std::uint32_t word, unsigned dfmt, unsigned c, unsigned nfmt) {
        unsigned shift = 0;
        for (unsigned k = 0; k < c; ++k) shift += packedWidth(dfmt, k);
        const unsigned width = packedWidth(dfmt, c);
        const std::uint32_t raw = (word >> shift) & ((1u << width) - 1);
        if (nfmt == 7) {
            if (width <= 5) return gcn_detail::u32(float(raw));
            const unsigned mbits = width - 5, e = raw >> mbits, m = raw & ((1u << mbits) - 1);
            if (e == 31) return m ? 0x7fc00000u : 0x7f800000u;
            if (e == 0) return gcn_detail::u32(std::ldexp(float(m), -14 - int(mbits)));
            return gcn_detail::u32(std::ldexp(float(m + (1u << mbits)), int(e) - 15 - int(mbits)));
        }
        return convertIn(raw, width, nfmt);
    }
    static std::uint32_t convertIn(std::uint32_t raw, unsigned bits, unsigned nfmt) {
        const std::uint32_t max = bits == 32 ? ~0u : ((1u << bits) - 1);
        const std::int32_t sraw = bits == 32 ? std::int32_t(raw) : std::int32_t(raw << (32 - bits)) >> (32 - bits);
        switch (nfmt) {
        case 0: return gcn_detail::u32(bits == 32 ? float(raw) / 4294967295.0f : float(raw) / float(max));
        case 1: case 6: return gcn_detail::u32(std::fmax(float(sraw) / float(max >> 1), -1.0f));
        case 2: return gcn_detail::u32(float(raw));
        case 3: return gcn_detail::u32(float(sraw));
        case 4: return raw;
        case 5: return std::uint32_t(sraw);
        case 7: return bits == 16 ? gcn_detail::u32(gcn_detail::f16(raw)) : raw;
        default: return raw;
        }
    }
    bool mubuf(const GCNInstruction& i) {
        const std::uint32_t w = i.word0, w1 = i.word1;
        const unsigned vaddr = w1 & 0xff, vdata = (w1 >> 8) & 0xff, rsrc = ((w1 >> 16) & 0x1f) * 4;
        const bool offen = (w >> 12) & 1, idxen = (w >> 13) & 1;
        if ((w >> 15) & 1) return fail("addr64 buffer access");
        const std::uint32_t* d = &s[rsrc];
        const std::uint64_t base = std::uint64_t(d[0]) | std::uint64_t(d[1] & 0xfff) << 32; // 44 bits, then the memory type
        const std::uint32_t stride = (d[1] >> 16) & 0x3fff, records = d[2];
        const std::uint32_t soffset = scalar(w1 >> 24, i), instOffset = w & 0xfff;
        const unsigned dst_sel[4] = {d[3] & 7, (d[3] >> 3) & 7, (d[3] >> 6) & 7, (d[3] >> 9) & 7};
        // tbuffer_*_format (MTBUF, opcodes 0-7 as MUBUF's format ones): the
        // instruction's DFMT (bits 19-22) and NFMT (23-25) replace the V#'s.
        const bool typed = i.encoding == GCNEncoding::mtbuf;
        const unsigned nfmt = typed ? (w >> 23) & 7 : (d[3] >> 12) & 7, dfmt = typed ? (w >> 19) & 15 : (d[3] >> 15) & 15;
        const unsigned op = i.opcode;
        const bool format = op <= 7, store = (op >= 4 && op <= 7) || (op >= 24 && op <= 31);
        unsigned count;
        // Bytes and shorts (8-11 loads, zero- or sign-extended; 24 and 26 stores).
        const unsigned narrow = op == 8 || op == 9 || op == 24 ? 1 : op == 10 || op == 11 || op == 26 ? 2 : 0;
        if (format) count = (op & 3) + 1;
        else if (op == 12 || op == 28 || narrow) count = 1; else if (op == 13 || op == 29) count = 2;
        else if (op == 14 || op == 30) count = 4; else if (op == 15 || op == 31) count = 3;
        else return false;
        unsigned channels = 1, bits = 32;
        const bool packed = format && packedWidth(dfmt, 0);
        if (packed && store) return fail("packed buffer store format " + std::to_string(dfmt));
        if (format && !packed && !bufferLayout(dfmt, channels, bits)) return fail("buffer data format " + std::to_string(dfmt));
        if (resource) resource(base, stride ? std::uint64_t(records) * stride : records);
        if (store && stored) stored(base, stride ? std::uint64_t(records) * stride : records);
        if (buffer) {
            std::uint64_t address = base;
            for (unsigned lane = 0; lane < lanes_; ++lane) {
                if (!active(lane)) continue;
                address = base + soffset + instOffset + std::uint64_t(idxen ? v(vaddr, lane) : 0) * stride +
                          (offen ? v(vaddr + (idxen ? 1 : 0), lane) : 0);
                break;
            }
            buffer(base, stride ? std::uint64_t(records) * stride : records, stride, address);
        }
        for (unsigned lane = 0; lane < lanes_; ++lane) {
            if (!active(lane)) continue;
            const std::uint32_t index = idxen ? v(vaddr, lane) : 0;
            const std::uint32_t voffset = offen ? v(vaddr + (idxen ? 1 : 0), lane) : 0;
            const std::uint64_t address = base + soffset + instOffset + std::uint64_t(index) * stride + voffset;
            const bool inside = stride ? index < records : std::uint64_t(instOffset) + voffset < records;
            const unsigned bytes = narrow ? narrow : packed ? 4 : format ? channels * bits / 8 : count * 4;
            if (store) {
                if (!inside) continue;
                std::uint8_t data[16] = {};
                if (format) {
                    if (bits != 32 && !(bits == 8 && nfmt == 0)) return fail("buffer store format");
                    for (unsigned c = 0; c < channels && c < count; ++c) {
                        const std::uint32_t x = v(vdata + c, lane);
                        if (bits == 32) std::memcpy(data + 4 * c, &x, 4);
                        else data[c] = std::uint8_t(std::lround(std::fmin(std::fmax(gcn_detail::f32(x), 0.0f), 1.0f) * 255.0f));
                    }
                } else for (unsigned c = 0; c < count; ++c) { const std::uint32_t x = v(vdata + c, lane); std::memcpy(data + 4 * c, &x, 4); }
                if (!memory_.write(address, data, format ? std::min(bytes, count * bits / 8) : bytes)) return fail("unwritable buffer store");
                continue;
            }
            std::uint8_t data[16] = {};
            if (inside && !memory_.read(address, data, bytes)) return fail("unreadable buffer load");
            if (narrow) {
                std::uint32_t value = data[0] | (narrow == 2 ? std::uint32_t(data[1]) << 8 : 0u);
                const std::uint32_t top = narrow == 1 ? 0x80u : 0x8000u;
                if ((op & 1) && (value & top)) value |= ~(top * 2 - 1); // sbyte, sshort
                v(vdata, lane) = value;
                continue;
            }
            if (!format) { for (unsigned c = 0; c < count; ++c) std::memcpy(&v(vdata + c, lane), data + 4 * c, 4); continue; }
            std::uint32_t component[4] = {0, 0, 0, 0};
            if (packed) {
                std::uint32_t word = 0;
                std::memcpy(&word, data, 4);
                for (unsigned c = 0; c < 4; ++c) component[c] = inside && packedWidth(dfmt, c) ? packedComponent(word, dfmt, c, nfmt) : 0;
            } else for (unsigned c = 0; c < channels; ++c) {
                std::uint32_t raw = 0;
                std::memcpy(&raw, data + c * bits / 8, bits / 8);
                component[c] = inside ? convertIn(raw, bits, nfmt) : 0;
            }
            const std::uint32_t one = (nfmt == 4 || nfmt == 5) ? 1 : 0x3f800000;
            for (unsigned c = 0; c < count; ++c) {
                const unsigned sel = dst_sel[c];
                v(vdata + c, lane) = sel >= 4 ? component[sel - 4] : sel == 1 ? one : 0;
            }
        }
        return true;
    }
    // Image resources (T#) for the linear 2D case.
    struct Image {
        std::uint64_t base; unsigned width, height, pitch, dfmt, nfmt, tiling, type, sel[4];
        unsigned depth = 1, slice = 0; // 3D images (TYPE 10): depth, and the slice texel() reads
    };
    static bool imageBytes(unsigned dfmt, unsigned& bytes) {
        switch (dfmt) {
        case 1: bytes = 1; return true; case 2: case 3: case 16: case 17: case 18: case 19: bytes = 2; return true;
        case 4: case 5: case 6: case 7: case 9: case 10: bytes = 4; return true; case 11: case 12: bytes = 8; return true;
        case 13: bytes = 12; return true;
        case 14: bytes = 16; return true; case 35: case 38: bytes = 8; return true; case 36: case 37: case 39: bytes = 16; return true; default: return false;
        }
    }
    static std::uint64_t imageSize(const Image& t, unsigned bytes) {
        if (t.type == 10 && t.depth > 1 && !(t.dfmt >= 35 && t.dfmt <= 39)) return gcnVolumeBytes(t.tiling, t.pitch, t.height, t.depth, bytes);
        return (t.dfmt >= 35 && t.dfmt <= 39) ? gcnSurfaceBytes(t.tiling, (t.pitch + 3) / 4, (t.height + 3) / 4, bytes) :
                              gcnSurfaceBytes(t.tiling, t.pitch, t.height, bytes);
    }
    bool readTexel(const Image& t, unsigned x, unsigned y, void* data, unsigned bytes) {
        const std::uint64_t offset = (t.dfmt >= 35 && t.dfmt <= 39) ?
            gcnElementOffset(t.tiling, x / 4, y / 4, (t.pitch + 3) / 4, bytes) :
            t.type == 10 && t.depth > 1 ? gcnVolumeOffset(t.tiling, x, y, t.slice, t.pitch, t.height, bytes) :
            gcnElementOffset(t.tiling, x, y, t.pitch, bytes);
        const std::vector<std::uint8_t>* surface = nullptr;
        if (images) {
            // Whole level 0 read once per cache lifetime (one draw).
            const std::size_t size = std::size_t(imageSize(t, bytes));
            auto found = images->find(t.base);
            if (found == images->end() || found->second.size() != size) {
                std::vector<std::uint8_t> copy(size);
                if (memory_.read(t.base, copy.data(), size)) found = images->insert_or_assign(t.base, std::move(copy)).first;
                else found = images->end();
            }
            if (found != images->end()) surface = &found->second;
        }
        if (surface && offset + bytes <= surface->size()) std::memcpy(data, surface->data() + offset, bytes);
        else if (!memory_.read(t.base + offset, data, bytes)) return fail("unreadable texel");
        return true;
    }
    bool texel(const Image& t, int x, int y, float out[4]) {
        unsigned bytes = 0;
        imageBytes(t.dfmt, bytes);
        std::uint8_t data[16] = {};
        if (!readTexel(t, unsigned(x), unsigned(y), data, bytes)) return false;
        std::uint32_t raw = 0;
        std::memcpy(&raw, data, std::min(bytes, 4u));
        auto unorm = [](std::uint32_t value, unsigned bits) { return float(value) / float((1u << bits) - 1); };
        float c[4] = {0, 0, 0, 1};
        switch (t.dfmt) {
        case 35: case 36: case 37: {
            const bool alpha = t.dfmt != 35;
            std::uint32_t alphaHigh = 0;
            std::memcpy(&alphaHigh, data + 4, 4);
            if (alpha) std::memcpy(&raw, data + 8, 4);
            std::uint32_t selectors = 0;
            std::memcpy(&selectors, data + (alpha ? 12 : 4), 4);
            const unsigned pixel = (unsigned(y) & 3) * 4 + (unsigned(x) & 3);
            for (unsigned n = 0; n < 4; ++n) c[n] = gcn_detail::gcn_bc1_component(raw, selectors, pixel, n, alpha);
            if (alpha) {
                std::uint32_t alphaLow = 0;
                std::memcpy(&alphaLow, data, 4);
                c[3] = gcn_detail::gcn_bc23_alpha(alphaLow, alphaHigh, pixel, t.dfmt == 37);
            }
            break;
        }
        case 38: case 39: {
            const unsigned pixel = (unsigned(y) & 3) * 4 + (unsigned(x) & 3);
            for (unsigned n = 0; n < (t.dfmt == 38 ? 1u : 2u); ++n) {
                std::uint32_t low = 0, high = 0;
                std::memcpy(&low, data + n * 8, 4);
                std::memcpy(&high, data + n * 8 + 4, 4);
                c[n] = t.nfmt == 1 ? gcn_detail::gcn_bc45_snorm(low, high, pixel) :
                    gcn_detail::gcn_bc23_alpha(low, high, pixel, true);
            }
            break;
        }
        case 1: c[0] = unorm(raw & 0xff, 8); break;
        case 2: c[0] = t.nfmt == 7 ? gcn_detail::f16(raw & 0xffff) : unorm(raw & 0xffff, 16); break;
        case 3: c[0] = unorm(raw & 0xff, 8); c[1] = unorm((raw >> 8) & 0xff, 8); break;
        case 4: c[0] = t.nfmt == 7 ? gcn_detail::f32(raw) : float(raw); break;
        case 10:
            for (unsigned n = 0; n < 4; ++n) c[n] = unorm((raw >> (8 * n)) & 0xff, 8);
            // sRGB (NFMT 9): colour channels to linear, as the texture unit does.
            if (t.nfmt == 9)
                for (unsigned n = 0; n < 3; ++n) c[n] = gcn_detail::srgbLinear(c[n]);
            break;
        case 16: c[0] = unorm(raw & 31, 5); c[1] = unorm((raw >> 5) & 63, 6); c[2] = unorm((raw >> 11) & 31, 5); break;
        case 17: c[0] = unorm(raw & 1, 1); c[1] = unorm((raw >> 1) & 31, 5); c[2] = unorm((raw >> 6) & 31, 5); c[3] = unorm((raw >> 11) & 31, 5); break;
        case 18: c[0] = unorm(raw & 31, 5); c[1] = unorm((raw >> 5) & 31, 5); c[2] = unorm((raw >> 10) & 31, 5); c[3] = unorm((raw >> 15) & 1, 1); break;
        case 19: for (unsigned n = 0; n < 4; ++n) c[n] = unorm((raw >> (4 * n)) & 15, 4); break;
        case 14: for (unsigned n = 0; n < 4; ++n) std::memcpy(&c[n], data + 4 * n, 4); break;
        case 13: for (unsigned n = 0; n < 3; ++n) std::memcpy(&c[n], data + 4 * n, 4); break;
        case 11: for (unsigned n = 0; n < 2; ++n) std::memcpy(&c[n], data + 4 * n, 4); break;
        // 16_16 and 16_16_16_16 (a 16-bit float scene): float when NFMT says so, else unorm.
        case 5: case 12:
            for (unsigned n = 0; n < (t.dfmt == 5 ? 2u : 4u); ++n) {
                std::uint16_t half = 0;
                std::memcpy(&half, data + 2 * n, 2);
                c[n] = t.nfmt == 7 ? gcn_detail::f16(half) : unorm(half, 16);
            }
            break;
        case 6: case 7: case 9:
            for (unsigned n = 0; n < (t.dfmt == 9 ? 4u : 3u); ++n) c[n] = gcn_detail::f32(packedComponent(raw, t.dfmt, n, t.nfmt == 7 ? 7 : 0));
            break;
        default: return fail("image data format " + std::to_string(t.dfmt));
        }
        if (t.nfmt == 9 && t.dfmt >= 35 && t.dfmt <= 37) // sRGB BC1-3: colour to linear
            for (unsigned n = 0; n < 3; ++n) c[n] = gcn_detail::srgbLinear(c[n]);
        // Other number formats (snorm, integers) read as their unorm or float
        // bits: approximate, where failing stopped the whole resource scan.
        for (unsigned n = 0; n < 4; ++n) {
            const unsigned sel = t.sel[n];
            out[n] = sel >= 4 ? c[sel - 4] : sel == 1 ? 1.0f : 0.0f;
        }
        return true;
    }
    static int address(int x, int size, unsigned mode, bool& border) {
        border = false;
        switch (mode) {
        case 0: { const int m = x % size; return m < 0 ? m + size : m; }
        case 1: { const int period = 2 * size; int m = x % period; if (m < 0) m += period; return m < size ? m : period - 1 - m; }
        case 2: return x < 0 ? 0 : x >= size ? size - 1 : x;
        case 3: { const int m = x < 0 ? -x - 1 : x; return m >= size ? size - 1 : m; }
        default: if (x < 0 || x >= size) border = true; return x < 0 ? 0 : x >= size ? size - 1 : x;
        }
    }
    bool sample(const Image& t, const std::uint32_t* ssharp, bool unnormalized, float u, float vcoord, float out[4],
                unsigned component = 4, std::uint32_t offset = 0, bool compare = false, float reference = 0.0f) {
        const unsigned clampX = ssharp[0] & 7, clampY = (ssharp[0] >> 3) & 7;
        const bool forceUnnorm = unnormalized || ((ssharp[0] >> 15) & 1);
        const bool linear = ((ssharp[2] >> 20) & 3) == 1 || ((ssharp[2] >> 22) & 3) == 1;
        const unsigned borderType = ssharp[3] >> 30;
        const float borderColor[4][4] = {{0, 0, 0, 0}, {0, 0, 0, 1}, {1, 1, 1, 1}, {0, 0, 0, 0}};
        const float x = forceUnnorm ? u : u * float(t.width), y = forceUnnorm ? vcoord : vcoord * float(t.height);
        auto fetchAt = [&](int ix, int iy, float c[4]) {
            bool bx, by;
            const int ax = address(ix, int(t.width), clampX, bx), ay = address(iy, int(t.height), clampY, by);
            if (bx || by) std::memcpy(c, borderColor[borderType], sizeof(float) * 4);
            else if (!texel(t, ax, ay, c)) return false;
            if (compare) {
                const float value = c[component < 4 ? component : 0];
                const unsigned func = (ssharp[0] >> 12) & 7;
                const bool pass = func == 7 || (func == 1 && reference < value) || (func == 2 && reference == value) ||
                    (func == 3 && reference <= value) || (func == 4 && reference > value) ||
                    (func == 5 && reference != value) || (func == 6 && reference >= value);
                std::fill_n(c, 4, pass ? 1.0f : 0.0f);
            }
            return true;
        };
        const int dx = int((offset & 63u) ^ 32u) - 32;
        const int dy = int(((offset >> 8) & 63u) ^ 32u) - 32;
        if (component < 4) {
            const int x0 = int(std::floor(x - 0.5f)) + dx;
            const int y0 = int(std::floor(y - 0.5f)) + dy;
            for (unsigned n = 0; n < 4; ++n) {
                float c[4];
                if (!fetchAt(x0 + int(n == 1 || n == 2), y0 + int(n < 2), c)) return false;
                out[n] = c[component];
            }
            return true;
        }
        if (!linear) return fetchAt(int(std::floor(x)) + dx, int(std::floor(y)) + dy, out);
        const float fx = x - 0.5f, fy = y - 0.5f;
        const int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
        const float ax = fx - float(x0), ay = fy - float(y0);
        const int left = x0 + dx, top = y0 + dy;
        float c00[4], c10[4], c01[4], c11[4];
        if (!fetchAt(left, top, c00) || !fetchAt(left + 1, top, c10) || !fetchAt(left, top + 1, c01) || !fetchAt(left + 1, top + 1, c11)) return false;
        // Weighted taps summed in the runtime's order (gcn_sample_at), so that
        // translated and interpreted samples round alike.
        const float* taps[4] = {c00, c10, c01, c11};
        for (unsigned n = 0; n < 4; ++n) out[n] = 0;
        for (unsigned t = 0; t < 4; ++t) {
            const float weight = ((t & 1) ? ax : 1.0f - ax) * ((t & 2) ? ay : 1.0f - ay);
            for (unsigned n = 0; n < 4; ++n) out[n] += weight * taps[t][n];
        }
        return true;
    }
    bool mimg(const GCNInstruction& i) {
        const std::uint32_t w = i.word0, w1 = i.word1;
        const unsigned vaddr = w1 & 0xff, vdata = (w1 >> 8) & 0xff;
        const unsigned rsrc = ((w1 >> 16) & 0x1f) * 4, samp = ((w1 >> 21) & 0x1f) * 4, dmask = (w >> 8) & 15;
        const bool gather = gcn_detail::imageGather(i.opcode);
        const unsigned op = gather ? i.opcode - 32 : i.opcode;
        const bool sampleOp = op >= 32 && op < 64;
        if (sampleOp && samp > s.size() - 4) return fail("image sampler register range");
        if (rsrc > s.size() - 8) return fail("image resource register range");
        const std::uint32_t* d = &s[rsrc];
        if (i.opcode == 14) {
            // image_get_resinfo: width, height, depth (3D) or slices, and mip
            // levels at the lane's mip level, as integers; any image type.
            const unsigned base = (d[3] >> 12) & 15, last = (d[3] >> 16) & 15;
            for (unsigned lane = 0; lane < lanes_; ++lane) {
                if (!active(lane)) continue;
                const unsigned shift = std::min<std::uint32_t>(v(vaddr, lane), 31);
                const std::uint32_t depth = (d[4] & 0x1fff) + 1;
                const std::uint32_t r[4] = {std::max<std::uint32_t>(((d[2] & 0x3fff) + 1) >> shift, 1),
                                            std::max<std::uint32_t>((((d[2] >> 14) & 0x3fff) + 1) >> shift, 1),
                                            (d[3] >> 28) == 10 ? std::max<std::uint32_t>(depth >> shift, 1) : depth,
                                            last >= base ? last - base + 1 : 1};
                for (unsigned n = 0, out = 0; n < 4; ++n) if ((dmask >> n) & 1) v(vdata + out++, lane) = r[n];
            }
            return true;
        }
        // BASE_ADDRESS: 38 bits; word 1 bits 6-7 are MTYPE_L2, not address.
        Image t{(std::uint64_t(d[0]) | std::uint64_t(d[1] & 0x3f) << 32) << 8,
                (d[2] & 0x3fff) + 1, ((d[2] >> 14) & 0x3fff) + 1, ((d[4] >> 13) & 0x3fff) + 1,
                (d[1] >> 20) & 0x3f, (d[1] >> 26) & 15, (d[3] >> 20) & 0x1f, d[3] >> 28,
                {d[3] & 7, (d[3] >> 3) & 7, (d[3] >> 6) & 7, (d[3] >> 9) & 7}};
        if (t.type == 10) t.depth = (d[4] & 0x1fff) + 1;
        // A renderer's stores (storeTexel) are linear, whatever the tile mode.
        if (storeTexel && i.opcode == 8) t.tiling = 8;
        // Depth tilings (0 to 7) too: only a renderer fills those, and this one
        // writes linearly.
        if (linearImages && (linearImages->count(t.base) || (t.tiling < 8 && t.tiling != 5))) t.tiling = 8;
        // Its textures come from the game, 2D tiled ones included. Resource scans
        // keep refusing those (the Metal renderer detiles them itself).
        unsigned element = 0;
        const bool macro = linearImages && i.opcode != 8 && gcnMacroTiled(t.tiling) && imageBytes(t.dfmt, element) && gcnMacroElement(element);
        auto recordImage = [&] {
            if (!imageResource) return;
            imageSampler = {};
            if (sampleOp) std::copy_n(&s[samp], 4, imageSampler.begin());
            std::array<std::uint32_t, 8> descriptor{};
            std::copy_n(d, 8, descriptor.begin()); imageResource(descriptor);
        };
        // The compute scan discovers atomics without mutating guest memory.
        // Track the whole level since other lanes can address different texels.
        if (gcn_detail::imageAtomic(op) && stored && t.type == 9 && t.tiling == 8 && t.dfmt == 4 && t.pitch >= t.width) {
            const std::uint64_t size = imageSize(t, 4);
            if (resource) resource(t.base, size);
            stored(t.base, size);
            recordImage();
            if ((w >> 13) & 1u) {
                for (unsigned lane = 0; lane < lanes_; ++lane) {
                    if (!active(lane)) continue;
                    const std::uint32_t x = v(vaddr, lane), y = v(vaddr + 1, lane);
                    std::uint32_t previous = 0;
                    if (x < t.width && y < t.height &&
                        !memory_.read(t.base + (std::uint64_t(y) * t.pitch + x) * 4, &previous, 4))
                        return fail("unreadable image atomic");
                    v(vdata, lane) = previous;
                }
            }
            return true;
        }
        // 1D, 2D, 3D, cube and arrays read their first slice here; the range
        // noted covers every layer (cube faces, array layers, 3D depth slices),
        // which the translated programs reach through gcn_slice.
        if (t.type < 8 || t.type > 13) return fail("image type " + std::to_string(t.type));
        const std::uint32_t lastLayer = (d[5] >> 13) & 0x1fff, depth3d = (d[4] & 0x1fff) + 1;
        const std::uint64_t layers = t.type >= 11 ? std::uint64_t(lastLayer) + 1 : t.type == 10 ? depth3d : 1;
        // Preserve the destination address even when its tiled layout cannot
        // be interpreted by this CPU-side resource scan. The renderer uses
        // this to refuse unsupported writes instead of silently dropping them.
        if (i.opcode == 8 && stored) stored(t.base, 1);
        // 1D micro tiling is read like linear images, through gcnElementOffset;
        // stores stay linear only.
        // 3D images in Thick_1dThick (19) too, through gcnVolumeOffset.
        const bool thick = linearImages && t.type == 10 && t.tiling == 19 && i.opcode != 8;
        if ((!gcnTilingReadable(t.tiling) && !macro && !thick) || (i.opcode == 8 && t.tiling != 8)) {
            // Still named to imageResource: a tiled T# is often a colour target
            // the Metal renderer holds as a texture.
            recordImage();
            // A scan goes on: resources read after this image must still be found.
            if (tiledReadsZero) {
                if (i.opcode == 8) return true;
                const unsigned written = gather ? 15 : dmask;
                for (unsigned lane = 0; lane < lanes_; ++lane) {
                    if (!active(lane)) continue;
                    for (unsigned n = 0, out = 0; n < 4; ++n) if ((written >> n) & 1) v(vdata + out++, lane) = 0;
                }
                return true;
            }
            return fail("tiled image (tile mode " + std::to_string(t.tiling) + ")");
        }
        unsigned bytes;
        if (!imageBytes(t.dfmt, bytes)) return fail("image data format " + std::to_string(t.dfmt));
        if (t.dfmt >= 35 && t.dfmt <= 39 &&
            ((t.nfmt != 0 && !(t.dfmt >= 38 && t.nfmt == 1) && !(t.dfmt <= 37 && t.nfmt == 9)) || t.pitch < t.width))
            return fail("BC" + std::to_string(t.dfmt - 34) +
                (t.dfmt >= 38 ? " requires UNORM/SNORM and pitch >= width" : " requires UNORM and pitch >= width"));
        const std::uint64_t layerBytes = (imageSize(t, bytes) + 255) & ~std::uint64_t(255);
        if (resource) resource(t.base, layers > 1 ? layerBytes * layers : imageSize(t, bytes));
        if (i.opcode == 8 && stored) stored(t.base, imageSize(t, bytes));
        recordImage();
        if (resultsUnneeded_ && i.opcode != 8) return true; // named only (GCNWave::skips)
        // Address layout: [offset][bias][compare][derivatives] coordinates [lod/clamp].
        const unsigned base = op & ~16u;
        unsigned first = 0;
        if (base == 37 || base == 38 || base == 45 || base == 46) first = 1;
        const bool offset = op >= 48 && op < 64;
        if (offset) ++first;
        const bool compare = (op >= 40 && op < 48) || (op >= 56 && op < 64);
        const unsigned reference = first;
        if (compare) ++first;
        if (base == 34 || base == 35 || base == 42 || base == 43) first += 4;
        unsigned component = 4;
        if (gather) {
            component = 0;
            while (component < 3 && !((dmask >> component) & 1)) ++component;
        }
        const unsigned written = gather ? 15 : dmask;
        const bool load = op == 0 || op == 1, store = op == 8;
        if (!sampleOp && !load && !store) return false;
        unsigned channels = 0, bits = 0;
        const bool integerLoad = load && (t.nfmt == 4 || t.nfmt == 5) && bufferLayout(t.dfmt, channels, bits);
        for (unsigned lane = 0; lane < lanes_; ++lane) {
            if (!active(lane)) continue;
            float c[4] = {0, 0, 0, 0};
            if (sampleOp && t.type == 10 && t.depth > 1) {
                // A 3D image: the slices around the depth coordinate, blended
                // when filtered, as gcn_sample does.
                const std::uint32_t* sharp = &s[samp];
                const bool un = ((w >> 12) & 1) || ((sharp[0] >> 15) & 1);
                const bool filtered = ((sharp[2] >> 20) & 3) == 1 || ((sharp[2] >> 22) & 3) == 1;
                const float wz = gcn_detail::f32(v(vaddr + first + 2, lane));
                const float z = (un ? wz : wz * float(t.depth)) - (filtered ? 0.5f : 0.0f);
                const float k = std::floor(z), blend = filtered ? z - k : 0.0f;
                const unsigned taps = blend > 0.0f ? 2 : 1;
                for (unsigned n = 0; n < taps; ++n) {
                    const int slice = int(k) + int(n);
                    Image at = t;
                    at.slice = slice <= 0 ? 0u : unsigned(slice) >= t.depth ? t.depth - 1 : unsigned(slice);
                    float tap[4] = {0, 0, 0, 0};
                    if (!sample(at, sharp, (w >> 12) & 1, gcn_detail::f32(v(vaddr + first, lane)),
                                gcn_detail::f32(v(vaddr + first + 1, lane)), tap, component, offset ? v(vaddr, lane) : 0,
                                compare, compare ? gcn_detail::f32(v(vaddr + reference, lane)) : 0.0f)) return false;
                    const float weight = taps == 1 ? 1.0f : n == 0 ? 1.0f - blend : blend;
                    for (unsigned q = 0; q < 4; ++q) c[q] += weight * tap[q];
                }
            } else if (sampleOp) {
                if (!sample(t, &s[samp], (w >> 12) & 1, gcn_detail::f32(v(vaddr + first, lane)),
                            gcn_detail::f32(v(vaddr + first + 1, lane)), c, component, offset ? v(vaddr, lane) : 0,
                            compare, compare ? gcn_detail::f32(v(vaddr + reference, lane)) : 0.0f)) return false;
            } else {
                const std::uint32_t x = v(vaddr, lane), y = v(vaddr + 1, lane);
                if (op == 1 && v(vaddr + 2, lane)) return fail("image mip level above 0");
                if (x >= t.width || y >= t.height) { if (!store) for (unsigned n = 0, out = 0; n < 4; ++n) if ((dmask >> n) & 1) v(vdata + out++, lane) = 0; continue; }
                if (store && storeTexel) {
                    std::uint32_t value[4] = {0, 0, 0, 0};
                    for (unsigned n = 0, in = 0; n < 4; ++n) if ((dmask >> n) & 1) value[n] = v(vdata + in++, lane);
                    if (images) images->erase(t.base);
                    if (const int refused = storeTexel(t.base, t.pitch, t.dfmt, t.nfmt, x, y, value)) {
                        char text[200];
                        std::snprintf(text, sizeof text, "%s %u number %u, base 0x%llx, %ux%u pitch %u, type %u, tiling %u",
                                      refused == 1 ? "image store format" : "unwritable image store, format", t.dfmt, t.nfmt,
                                      (unsigned long long)t.base, t.width, t.height, t.pitch, t.type, (d[3] >> 20) & 0x1f);
                        return fail(text);
                    }
                    continue;
                }
                if (store) {
                    if (t.dfmt != 10 || t.nfmt != 0) return fail("image store format");
                    std::uint32_t packed = 0;
                    for (unsigned n = 0, in = 0; n < 4; ++n) {
                        if (!((dmask >> n) & 1)) continue;
                        const float f = std::fmin(std::fmax(gcn_detail::f32(v(vdata + in++, lane)), 0.0f), 1.0f);
                        packed |= std::uint32_t(std::lround(f * 255.0f)) << (8 * n);
                    }
                    if (images) images->erase(t.base);
                    if (!memory_.write(t.base + (std::uint64_t(y) * t.pitch + x) * 4, &packed, 4)) return fail("unwritable image store");
                    continue;
                }
                if (integerLoad) {
                    std::uint8_t data[16]{};
                    const unsigned componentBytes = bits / 8;
                    if (!readTexel(t, x, y, data, channels * componentBytes)) return false;
                    std::uint32_t components[4] = {0, 0, 0, 1};
                    for (unsigned n = 0; n < channels; ++n) {
                        std::uint32_t raw = 0;
                        std::memcpy(&raw, data + n * componentBytes, componentBytes);
                        components[n] = convertIn(raw, bits, t.nfmt);
                    }
                    for (unsigned n = 0, out = 0; n < 4; ++n) {
                        if (!((dmask >> n) & 1u)) continue;
                        const unsigned sel = t.sel[n];
                        v(vdata + out++, lane) = sel >= 4 ? components[sel - 4] : unsigned(sel == 1);
                    }
                    continue;
                }
                if (!texel(t, int(x), int(y), c)) return false;
            }
            for (unsigned n = 0, out = 0; n < 4; ++n)
                if ((written >> n) & 1) v(vdata + out++, lane) = gcn_detail::u32(c[n]);
        }
        return true;
    }
    bool exportOp(const GCNInstruction& i) {
        GCNExport e;
        e.target = (i.word0 >> 4) & 0x3f;
        e.enable = i.word0 & 15;
        e.compressed = (i.word0 >> 10) & 1;
        e.done = (i.word0 >> 11) & 1;
        e.mask = exec();
        for (unsigned c = 0; c < 4; ++c) {
            const unsigned reg = (i.word1 >> (8 * c)) & 0xff;
            for (unsigned lane = 0; lane < lanes_; ++lane) e.value[c][lane] = v(reg, lane);
        }
        exports.push_back(e);
        return true;
    }
};
} // namespace maxps4::gpu
