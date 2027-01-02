#pragma once
// The guest memory a draw's programs read on the GPU, found on the CPU: one
// lane of the vertex program (first index) and one of the pixel program (a
// pixel at the scissor centre) run in the GCN interpreter, which reports the
// whole extent of every scalar load, V# and T# they address. The GPU then
// receives copies of these ranges only (PM4MetalRenderer), never the whole
// guest address space. A resource used only on a path that representative
// lane does not take is missed and reads as zero on the GPU, never outside.
// A tiled image, which the CPU cannot read, gives zeros here: the lane carries
// on, as constants read after it would otherwise read as zero on the GPU.
// A V# beyond the copy limit (engines give dynamic buffers an unbounded
// record count) is copied only where the draw reads it: for the vertex
// program, the elements of the draw's index range around the one the lane
// read; elsewhere, a window around the lane's address.
#include "PM4DrawCollector.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace maxps4::gpu {
struct PM4Range { std::uint64_t base = 0, size = 0; };

// Each copied range starts at the same offset modulo 256 as its guest
// address so native texture views keep their required alignment.
inline std::uint64_t appendPM4UploadRange(const PM4Range& range, std::uint64_t& end) {
    const std::uint64_t offset = end + ((range.base - end) & 255);
    end = offset + range.size;
    return offset;
}

// At most `limit` ranges covering all of `ranges`: the two neighbours with the
// smallest gap between them are joined (gap included) until few enough are
// left. A draw's state holds 16 ranges; CoD's scene draws read more.
inline std::vector<PM4Range> coalesceRanges(std::vector<PM4Range> ranges, std::size_t limit) {
    std::sort(ranges.begin(), ranges.end(), [](const PM4Range& a, const PM4Range& b) { return a.base < b.base; });
    while (limit && ranges.size() > limit) {
        std::size_t best = 0;
        std::uint64_t bestGap = UINT64_MAX;
        for (std::size_t k = 0; k + 1 < ranges.size(); ++k) {
            const std::uint64_t end = ranges[k].base + ranges[k].size;
            const std::uint64_t gap = ranges[k + 1].base > end ? ranges[k + 1].base - end : 0;
            if (gap < bestGap) { bestGap = gap; best = k; }
        }
        const std::uint64_t end = std::max(ranges[best].base + ranges[best].size, ranges[best + 1].base + ranges[best + 1].size);
        ranges[best].size = end - ranges[best].base;
        ranges.erase(ranges.begin() + std::ptrdiff_t(best) + 1);
    }
    return ranges;
}

struct PM4ScalarLoad { std::uint64_t pc, address; std::uint32_t count; std::array<std::uint32_t, 16> words; };

class PM4ResourceScanner {
public:
    explicit PM4ResourceScanner(const GCNMemory& memory, bool captureImages = false)
        : memory_(memory),
          logged_{[this](std::uint64_t address, void* out, std::size_t size) {
                      const bool read = memory_.read(address, out, size);
                      if (logging_) noteRead(address, out, size, read);
                      return read;
                  }, memory.write},
          wave_(logged_, 1, &cache_), captureImages_(captureImages) {
        wave_.lenient = true; // an unsupported instruction must not hide the resources after it
    }
    PM4ResourceScanner(const PM4ResourceScanner&) = delete;
    PM4ResourceScanner& operator=(const PM4ResourceScanner&) = delete;
    // Valid until the next scan. Only storage is reused: code, descriptors and
    // guest values are read again on every draw. Not a concurrent scanner.
    // Decoded instructions are kept from draw to draw (CoD's missions: 44 us a
    // draw, mostly re-reading and decoding the same programs through the guest
    // memory reader); they are dropped when a program's first words change
    // or their readable span changes.
    // `pixel` false: the draw's pipeline runs no pixel program (depth only,
    // no discard), whose lane, resources and scalar loads are left out.
    const std::vector<PM4Range>& scan(const PM4Draw& d, bool pixel = true) {
        trimCodeCache();
        checkCode(d.vs);
        if (pixel) checkCode(d.ps);
        if (d.vsUserCount >= 2) checkCode(std::uint64_t(d.vsUser[0]) | std::uint64_t(d.vsUser[1]) << 32);
        reads_.clear(); readBytes_.clear(); readsReusable_ = true;
        logging_ = true;
        const auto& found = scanDraw(d, pixel);
        logging_ = false;
        last_ = inputs(d, pixel);
        // A window around the draw's indices depends on all of them.
        lastDraw_ = !indexBoundsUsed_ && readsReusable_;
        if (lastDraw_ && useRecall) remember();
        return found;
    }
    // The last scan was of a draw with the same inputs (programs, user SGPRs,
    // first index, pixel inputs and scissor), and the guest bytes it read
    // (descriptors, tables, constants, the lanes' loads) and its programs'
    // first words are still the same: its results stand for this one. Reads
    // them again, without interpreting anything. A view can provide the same
    // checked guest span directly, with the reader as a fallback.
    using MemoryView = std::function<const void*(std::uint64_t, std::size_t)>;
    bool sameDraw(const PM4Draw& d, bool pixel = true, const MemoryView& view = {}) {
        if (!lastDraw_ || !(last_ == inputs(d, pixel))) return false;
        if (!sameCode(d.vs, view) || (pixel && !sameCode(d.ps, view))) return false;
        if (d.vsUserCount >= 2 && !sameCode(std::uint64_t(d.vsUser[0]) | std::uint64_t(d.vsUser[1]) << 32, view)) return false;
        return stillRead(reads_, readBytes_, view);
    }
    // Scans of earlier draws, by inputs: a game draws the same meshes with
    // the same programs and registers from frame to frame, and sameDraw only
    // knows the last draw. A scan depends on its inputs, its programs' code
    // and the guest bytes it read, nothing else: an earlier scan whose code
    // and every byte read are unchanged gives what scanning again would.
    // Restores its results as the last draw's (lastRanges, images, ...).
    bool useRecall = true;
    unsigned recalled = 0, recallsStale = 0, recallClears = 0; // clears: full (recallMax, recallBytesMax)
    bool recall(const PM4Draw& d, bool pixel = true, const MemoryView& view = {}) {
        if (!useRecall || recall_.empty()) return false;
        const Inputs key = inputs(d, pixel);
        const auto found = recall_.find(key);
        if (found == recall_.end()) return false;
        const Recalled& e = found->second;
        if (!sameHeads(e, view) || !stillRead(e.reads, e.bytes, view)) {
            ++recallsStale;
            return false;
        }
        merged_ = e.merged; found_ = e.found; images_ = e.images; samplers_ = e.samplers; scalarLoads_ = e.loads;
        vsExports_ = e.exports; vsRan_ = e.vsRan; vsError_ = e.vsError; psError_ = e.psError;
        psUserCount_ = pixel && d.ps ? d.psUserCount : 0;
        if (psUserCount_) std::copy(d.psUser, d.psUser + 16, psUser_.begin());
        // Now the last draw, for sameDraw, whose sameCode needs these
        // programs' heads (a scan made on another thread recorded none here).
        for (const auto address : e.at) if (address && !heads_.count(address)) checkCode(address);
        reads_ = e.reads; readBytes_ = e.bytes; last_ = key; lastDraw_ = true; indexBoundsUsed_ = false;
        ++recalled;
        return true;
    }
    const std::vector<PM4Range>& lastRanges() const { return merged_; }
    // The lanes leave out what reaches no resource (gcnScanSkips); false for
    // tests. The vertex lane only when its exports are not wanted (a report's).
    bool useSkips = true, vertexExportsWanted = true;
    // The pixel program's scalar loads its translation reads from the draw's
    // table (sorted addresses, GCNScalarSite::from set): their memory is not
    // part of the ranges. Null: all are.
    const std::vector<std::uint64_t>* tableLoads = nullptr;
    unsigned skipsMissed = 0; // lanes run again whole: they reached what gcnScanSkips did not follow
private:
    // What a draw's scan depends on, besides guest memory: without its pixel
    // lane, nothing of the pixel program (depth passes of one mesh with
    // different materials share a scan).
    struct Inputs {
        std::uint64_t vs = 0, ps = 0;
        std::array<std::uint32_t, 16> vsUser{}, psUser{};
        unsigned vsUserCount = 0, psUserCount = 0;
        std::uint32_t first = 0, psInputAddr = 0;
        std::array<unsigned, 4> scissor{};
        bool exports = false; // vertexExportsWanted
        const void* table = nullptr; // tableLoads
        bool operator==(const Inputs& o) const {
            return vs == o.vs && ps == o.ps && vsUserCount == o.vsUserCount && psUserCount == o.psUserCount && first == o.first &&
                   psInputAddr == o.psInputAddr && scissor == o.scissor && vsUser == o.vsUser && psUser == o.psUser && exports == o.exports &&
                   table == o.table;
        }
    };
    Inputs inputs(const PM4Draw& d, bool pixel) const {
        Inputs i;
        i.vs = d.vs; i.vsUserCount = d.vsUserCount; i.exports = vertexExportsWanted;
        std::copy(d.vsUser, d.vsUser + 16, i.vsUser.begin());
        i.first = d.indices.empty() ? 0 : d.indices.front();
        if (pixel) {
            i.ps = d.ps; i.psUserCount = d.psUserCount; i.psInputAddr = d.psInputAddr;
            std::copy(d.psUser, d.psUser + 16, i.psUser.begin());
            std::copy(d.scissor, d.scissor + 4, i.scissor.begin());
            i.table = tableLoads;
        }
        return i;
    }
    Inputs last_;
    bool lastDraw_ = false, indexBoundsUsed_ = false;
    // Reads through logged_, in order. Adjacent spans are merged and repeated
    // reads of identical bytes are left out. A change during the scan or a
    // full journal prevents reuse.
    struct Read { std::uint64_t address; std::uint32_t size, at; bool read; };
    std::vector<Read> reads_;
    std::vector<std::uint8_t> readBytes_, again_;
    bool logging_ = false, readsReusable_ = true;
    static constexpr std::size_t readsMax = 512, readBytesMax = 32u << 10;
    void noteRead(std::uint64_t address, const void* out, std::size_t size, bool read) {
        if (!readsReusable_ || !size) return;
        const auto* bytes = static_cast<const std::uint8_t*>(out);
        if (size > readBytesMax - readBytes_.size()) { readsReusable_ = false; return; }
        if (!reads_.empty()) {
            auto& last = reads_.back();
            if (read == last.read && address == last.address && size <= last.size) {
                if (read && std::memcmp(bytes, readBytes_.data() + last.at, size) != 0) readsReusable_ = false;
                return;
            }
            if (read && last.read && address == last.address + last.size && last.at + last.size == readBytes_.size()) {
                last.size += std::uint32_t(size);
                readBytes_.insert(readBytes_.end(), bytes, bytes + size);
                return;
            }
        }
        if (reads_.size() == readsMax) { readsReusable_ = false; return; }
        reads_.push_back({address, std::uint32_t(size), std::uint32_t(readBytes_.size()), read});
        if (read) readBytes_.insert(readBytes_.end(), bytes, bytes + size);
    }
    bool stillRead(const std::vector<Read>& reads, const std::vector<std::uint8_t>& bytes, const MemoryView& view) {
        for (const auto& r : reads) {
            if (r.read && view) {
                if (const void* host = view(r.address, r.size)) {
                    if (std::memcmp(host, bytes.data() + r.at, r.size) != 0) return false;
                    continue;
                }
            }
            if (again_.size() < r.size) again_.resize(r.size);
            const bool read = memory_.read(r.address, again_.data(), r.size);
            if (read != r.read || (read && std::memcmp(again_.data(), bytes.data() + r.at, r.size) != 0)) return false;
        }
        return true;
    }
    struct CodeHead {
        std::array<std::uint32_t, 8> words{};
        std::size_t count = 0;
        bool operator==(const CodeHead& other) const {
            return count == other.count && std::memcmp(words.data(), other.words.data(), count * sizeof(words[0])) == 0;
        }
    };
    struct InputsHash {
        std::size_t operator()(const Inputs& i) const {
            std::uint64_t h = 1469598103934665603ull;
            auto mix = [&](std::uint64_t x) { h = (h ^ x) * 1099511628211ull; };
            mix(i.vs); mix(i.ps); mix(i.first); mix(i.psInputAddr);
            mix(i.vsUserCount | std::uint64_t(i.psUserCount) << 8 | std::uint64_t(i.exports) << 16);
            mix(reinterpret_cast<std::uintptr_t>(i.table));
            for (const auto x : i.vsUser) mix(x);
            for (const auto x : i.psUser) mix(x);
            for (const auto x : i.scissor) mix(x);
            return std::size_t(h ^ (h >> 32));
        }
    };
    struct Recalled {
        std::vector<Read> reads;
        std::vector<std::uint8_t> bytes;
        std::vector<PM4Range> merged, found;
        std::vector<std::array<std::uint32_t, 8>> images;
        std::vector<std::array<std::uint32_t, 4>> samplers;
        std::vector<PM4ScalarLoad> loads;
        std::vector<std::array<std::uint32_t, 5>> exports;
        bool vsRan = false;
        std::string vsError, psError;
        std::uint64_t at[3] = {}; // its programs: vertex, pixel, fetch
        CodeHead heads[3]; // their first words when it ran
    };
    // An entry is valid only for the code it ran: its programs' first words
    // then, compared with the current ones.
    bool sameHeads(const Recalled& e, const MemoryView& view) const {
        for (unsigned k = 0; k < 3; ++k) {
            const std::uint64_t address = e.at[k];
            if (!address) continue;
            const CodeHead& head = e.heads[k];
            if (head.count == head.words.size() && view) {
                if (const void* host = view(address, sizeof head.words)) {
                    if (std::memcmp(host, head.words.data(), sizeof head.words) != 0) return false;
                    continue;
                }
            }
            if (!head.count || !(head == readHead(address))) return false;
        }
        return true;
    }
    void fill(Recalled& e) const {
        e.reads = reads_; e.bytes = readBytes_; e.merged = merged_; e.found = found_; e.images = images_; e.samplers = samplers_;
        e.loads = scalarLoads_; e.exports = vsExports_; e.vsRan = vsRan_; e.vsError = vsError_; e.psError = psError_;
        e.at[0] = last_.vs; e.at[1] = last_.ps;
        e.at[2] = last_.vsUserCount >= 2 ? std::uint64_t(last_.vsUser[0]) | std::uint64_t(last_.vsUser[1]) << 32 : 0;
        for (unsigned k = 0; k < 3; ++k) {
            const auto known = e.at[k] ? heads_.find(e.at[k]) : heads_.end();
            e.heads[k] = known != heads_.end() ? known->second : CodeHead{};
        }
    }
    static std::size_t weight(const Recalled& e) {
        return e.bytes.size() + e.reads.size() * sizeof(Read) + e.loads.size() * sizeof(PM4ScalarLoad);
    }
    void store(const Inputs& key, Recalled&& entry) {
        if (recall_.size() >= recallMax || recallBytes_ >= recallBytesMax) { recall_.clear(); recallBytes_ = 0; ++recallClears; }
        Recalled& e = recall_[key];
        recallBytes_ -= std::min(recallBytes_, weight(e));
        e = std::move(entry);
        recallBytes_ += weight(e);
    }
public:
    // A draw scanned on another thread (PM4ResourceScanner::prepare), for
    // adopt: its results stand as a remembered scan, checked by recall.
    struct Prepared { Inputs key; Recalled entry; bool ok = false; };
    // Scans `d` as the renderer would (tableLoads and vertexExportsWanted
    // set by the caller) and keeps the result in `out` (ok false: not reusable).
    void prepare(const PM4Draw& d, bool pixel, Prepared& out) {
        scan(d, pixel);
        out.ok = lastDraw_;
        if (out.ok) { out.key = last_; fill(out.entry); }
    }
    void adopt(Prepared&& p) { if (p.ok) store(p.key, std::move(p.entry)); p.ok = false; }
private:
    // A few frames of draws (Sleeping Dogs: ~3,400 a frame), at most 32 MiB
    // of read bytes: all dropped when either is reached.
    static constexpr std::size_t recallMax = 16384, recallBytesMax = 32u << 20;
    std::unordered_map<Inputs, Recalled, InputsHash> recall_;
    std::size_t recallBytes_ = 0;
    // Only a draw seen before is kept: in Sleeping Dogs most keys never come
    // back (their registers point into per-frame rings), and keeping every
    // scan only copied it and cleared the store (948 times in 5 min).
    std::unordered_set<std::uint64_t> seen_;
    void remember() {
        if (seen_.size() >= 4 * recallMax) seen_.clear();
        if (seen_.insert(InputsHash{}(last_)).second) return;
        Recalled e;
        fill(e);
        store(last_, std::move(e));
    }
    CodeHead readHead(std::uint64_t address) const {
        CodeHead head;
        if (memory_.read(address, head.words.data(), sizeof head.words)) {
            head.count = head.words.size();
            return head;
        }
        // A short program can end at a guest mapping boundary, where the
        // full read fails but the instruction reader can still run it.
        while (head.count < head.words.size()) {
            const auto offset = head.count * sizeof(head.words[0]);
            if (offset > std::numeric_limits<std::uint64_t>::max() - address ||
                !memory_.read(address + offset, &head.words[head.count], sizeof(head.words[0]))) break;
            ++head.count;
        }
        return head;
    }
    bool sameCode(std::uint64_t address, const MemoryView& view) const {
        if (!address) return true;
        const auto known = heads_.find(address);
        if (known == heads_.end()) return false;
        const auto& head = known->second;
        if (head.count == head.words.size() && view) {
            if (const void* host = view(address, sizeof head.words))
                return std::memcmp(host, head.words.data(), sizeof head.words) == 0;
        }
        return head == readHead(address);
    }
    std::unordered_map<std::uint64_t, CodeHead> heads_;
    // Pixel programs' instructions the lane leaves out (gcnScanSkips), by
    // address, dropped with the decoded instructions (checkCode).
    std::map<std::tuple<std::uint64_t, std::uint64_t, bool>, GCNScanSkips> skips_; // by program, fetch shader and namedLoads
    const GCNScanSkips* skipsFor(std::uint64_t address, std::uint64_t call, bool namedLoads = false) {
        if (!useSkips) return nullptr;
        const auto key = std::make_tuple(address, call, namedLoads);
        auto found = skips_.find(key);
        if (found == skips_.end()) found = skips_.emplace(key, gcnScanSkips(memory_, address, call, 8192, namedLoads)).first;
        return found->second.at.empty() ? nullptr : &found->second;
    }
    void trimCodeCache() {
        constexpr std::size_t limit = 1u << 20;
        if (cache_.size() <= limit && heads_.size() <= limit) return;
        cache_.clear(); heads_.clear(); skips_.clear(); forget();
    }
    void forget() { recall_.clear(); recallBytes_ = 0; }
    void checkCode(std::uint64_t address) {
        if (!address) return;
        const auto head = readHead(address);
        const auto known = heads_.find(address);
        if (known != heads_.end()) {
            if (known->second == head) return;
            // Drop old instructions and skip maps, retaining the fingerprints
            // of other stages that this scan may already have checked.
            cache_.clear(); skips_.clear(); // remembered scans keep their own heads (sameHeads)
            if (head.count) known->second = head;
            else heads_.erase(known);
            return;
        }
        if (head.count) heads_[address] = head;
    }
    const std::vector<PM4Range>& scanDraw(const PM4Draw& d, bool pixel) {
    constexpr std::uint64_t largest = 256ull << 20;
    found_.clear(); merged_.clear(); images_.clear(); samplers_.clear(); scalarLoads_.clear();
    auto note = [&](std::uint64_t base, std::uint64_t bytes) {
        if (bytes && bytes <= largest && base + bytes > base) found_.push_back({base, bytes});
    };
    auto& wave = wave_;
    const std::uint32_t first = d.indices.empty() ? 0 : d.indices.front();
    std::uint32_t lowest = first, highest = first;
    bool indexBoundsKnown = false;
    indexBoundsUsed_ = false;
    auto oversized = [&](bool vertex, std::uint64_t base, std::uint64_t bytes, std::uint32_t stride, std::uint64_t address) {
        if (bytes <= largest || base + bytes <= base) return;
        const std::uint64_t end = base + bytes;
        std::uint64_t from, to;
        if (vertex && stride) {
            // Bounded descriptors already name their complete range. Walk
            // the index list only if a V# needs a window around the vertices.
            if (!indexBoundsKnown) {
                for (const auto i : d.indices) {
                    lowest = std::min(lowest, i);
                    highest = std::max(highest, i);
                }
                indexBoundsKnown = indexBoundsUsed_ = true;
            }
            const std::uint64_t before = std::uint64_t(first - lowest) * stride;
            const std::uint64_t after = (std::uint64_t(highest) - first + 1) * stride;
            from = address - base >= before ? address - before : base;
            to = end - address >= after ? address + after : end;
        } else {
            from = address - base >= window ? address - window : base;
            to = end - address >= window ? address + window : end;
        }
        if (to > from) note(from, std::min<std::uint64_t>(to - from, largest));
    };
    // What a lane found, dropped when it runs again whole (GCNWave::skipsMissed).
    struct Mark { std::size_t found, images, loads; };
    auto mark = [&] { return Mark{found_.size(), images_.size(), scalarLoads_.size()}; };
    auto back = [&](const Mark& m) { found_.resize(m.found); images_.resize(m.images); samplers_.resize(m.images); scalarLoads_.resize(m.loads); };
    {
        // Its exports (positions, parameters) are wanted only for a report:
        // without them, the arithmetic that only reaches them is left out.
        const std::uint64_t fetch = d.vsUserCount >= 2 ? std::uint64_t(d.vsUser[0]) | std::uint64_t(d.vsUser[1]) << 32 : 0;
        auto vertexLane = [&](const GCNScanSkips* skips) {
            wave.reset();
            wave.resource = note;
            wave.tiledReadsZero = true;
            wave.buffer = [&oversized](std::uint64_t base, std::uint64_t bytes, std::uint32_t stride, std::uint64_t address) {
                oversized(true, base, bytes, stride, address);
            };
            if (captureImages_) wave.imageResource = [this](const auto& descriptor) { image(descriptor); };
            for (unsigned k = 0; k < d.vsUserCount; ++k) wave.s[k] = d.vsUser[k];
            wave.v(0, 0) = first;
            wave.skips = skips;
            vsRan_ = wave.run(d.vs); // a failure keeps what was found before it
        };
        const Mark before = mark();
        vertexLane(vertexExportsWanted || !d.vs ? nullptr : skipsFor(d.vs, fetch, true));
        if (wave.skipsMissed) { back(before); ++skipsMissed; vertexLane(nullptr); }
        vsError_ = wave.error;
        vsExports_.clear();
        for (const auto& e : wave.exports) {
            std::array<std::uint32_t, 5> x{e.target, e.value[0][0], e.value[1][0], e.value[2][0], e.value[3][0]};
            vsExports_.push_back(x);
        }
    }
    psUserCount_ = 0;
    psError_.clear();
    if (pixel && d.ps) { // a depth-only draw may have no pixel program
        std::copy(d.psUser, d.psUser + 16, psUser_.begin());
        psUserCount_ = d.psUserCount;
        auto pixelLane = [&](const GCNScanSkips* skips) {
            wave.reset();
            wave.resource = note;
            wave.tiledReadsZero = true;
            wave.buffer = [&oversized](std::uint64_t base, std::uint64_t bytes, std::uint32_t stride, std::uint64_t address) {
                oversized(false, base, bytes, stride, address);
            };
            if (captureImages_) wave.imageResource = [this](const auto& descriptor) { image(descriptor); };
            for (unsigned k = 0; k < d.psUserCount; ++k) wave.s[k] = d.psUser[k];
            const float x = float(d.scissor[0] + d.scissor[2]) / 2, y = float(d.scissor[1] + d.scissor[3]) / 2;
            static const unsigned sizes[16] = {2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1};
            unsigned reg = 0;
            for (unsigned bit = 0; bit < 16; ++bit) {
                if (!((d.psInputAddr >> bit) & 1)) continue;
                float value[3] = {1.0f / 3, 1.0f / 3, 1.0f / 3};
                if (bit == 8) value[0] = x + 0.5f;
                else if (bit == 9) value[0] = y + 0.5f;
                for (unsigned k = 0; k < sizes[bit]; ++k) wave.v(reg + k, 0) = gcn_detail::u32(value[k]);
                reg += sizes[bit];
            }
            wave.attribute = [](unsigned, unsigned) { return GCNAttributePlane{}; };
            wave.scalarLoad = [this](std::uint64_t pc, std::uint64_t address, const std::uint32_t* words, unsigned count) {
                PM4ScalarLoad load{pc, address, count, {}};
                std::copy(words, words + count, load.words.begin());
                scalarLoads_.push_back(load);
            };
            wave.skips = skips;
            wave.tableLoads = tableLoads;
            wave.run(d.ps);
        };
        const Mark before = mark();
        pixelLane(skipsFor(d.ps, 0));
        if (wave.skipsMissed) { back(before); ++skipsMissed; pixelLane(nullptr); }
        psError_ = wave.error;
    }
    // Sorted, with overlapping or nearly adjacent (4 KiB) ranges merged.
    wave.resource = {}; // Do not retain the callback to this scan's stack.
    wave.imageResource = {}; wave.buffer = {}; wave.scalarLoad = {};
    std::sort(found_.begin(), found_.end(), [](const PM4Range& a, const PM4Range& b) { return a.base < b.base; });
    for (const auto& r : found_) {
        if (!merged_.empty() && r.base <= merged_.back().base + merged_.back().size + 4096) {
            merged_.back().size = std::max(merged_.back().size, r.base + r.size - merged_.back().base);
        } else merged_.push_back(r);
    }
    return merged_;
    }
public:
    // A dispatch: one lane (group 0, thread 0) of its program, whose stores
    // are not written; their resources are also given by stored(). Images
    // the program addresses are captured whatever captureImages.
    const std::vector<PM4Range>& scan(const PM4Dispatch& c) {
        lastDraw_ = false; // its results replace the last draw's
        trimCodeCache();
        checkCode(c.program);
        found_.clear(); merged_.clear(); images_.clear(); samplers_.clear(); scalarLoads_.clear(); stored_.clear(); dispatchError_.clear();
        constexpr std::uint64_t largest = 256ull << 20;
        auto& wave = wave_;
        wave.reset();
        wave.resource = [&](std::uint64_t base, std::uint64_t bytes) {
            if (bytes && bytes <= largest && base + bytes > base) found_.push_back({base, bytes});
        };
        wave.stored = [&](std::uint64_t base, std::uint64_t bytes) {
            if (bytes && bytes <= largest && base + bytes > base) stored_.push_back({base, bytes});
        };
        wave.imageResource = [this](const auto& descriptor) { image(descriptor); };
        wave.buffer = [&](std::uint64_t base, std::uint64_t bytes, std::uint32_t, std::uint64_t address) {
            if (bytes <= largest || base + bytes <= base) return;
            const std::uint64_t from = address - base >= window ? address - window : base;
            const std::uint64_t to = base + bytes - address >= window ? address + window : base + bytes;
            if (to > from) found_.push_back({from, std::min<std::uint64_t>(to - from, largest)});
        };
        for (unsigned k = 0; k < c.userCount; ++k) wave.s[k] = c.user[k];
        // Resource discovery executes one representative lane. Some game
        // compute shaders contain work loops that are unsuitable for this
        // scan; stop promptly and let the caller refuse that dispatch.
        if (!wave.run(c.program, 4096) && wave.error == "instruction limit reached")
            dispatchError_ = wave.error;
        wave.resource = {}; wave.stored = {}; wave.imageResource = {}; wave.buffer = {};
        std::sort(found_.begin(), found_.end(), [](const PM4Range& a, const PM4Range& b) { return a.base < b.base; });
        for (const auto& r : found_) {
            if (!merged_.empty() && r.base <= merged_.back().base + merged_.back().size + 4096) {
                merged_.back().size = std::max(merged_.back().size, r.base + r.size - merged_.back().base);
            } else merged_.push_back(r);
        }
        return merged_;
    }
    const std::string& dispatchError() const { return dispatchError_; }
    const std::vector<PM4Range>& stored() const { return stored_; }
    // A draw's ranges as found, before merging: an image's starts at its T#'s base.
    const std::vector<PM4Range>& found() const { return found_; }
    const std::vector<std::array<std::uint32_t, 8>>& images() const { return images_; }
    // The pixel program's scalar loads, in the order the scan ran them.
    const std::vector<PM4ScalarLoad>& scalarLoads() const { return scalarLoads_; }
    // The table a draw's pixel program reads them from, for `sites` sorted by
    // pc: its uniform loads then skip the memory search on every pixel. The scan
    // runs one pixel's path: loads on the others are read here, in program order
    // from the user SGPRs, as most are constants of the same tables. A wrong guess
    // is harmless, the program checks the address and searches. False: no site.
    bool scalarTable(const std::vector<GCNScalarSite>& sites, std::size_t words, std::vector<std::uint32_t>& table) const {
        return scalarTable(sites, words, table, psUser_.data(), psUserCount_, true);
    }
    // A vertex program's table: its lane does not read its loads, so they
    // are rebuilt in program order from the draw's user SGPRs.
    bool vertexScalarTable(const std::vector<GCNScalarSite>& sites, std::size_t words, std::vector<std::uint32_t>& table,
                           const std::uint32_t* user, unsigned userCount) const {
        return scalarTable(sites, words, table, user, userCount, false);
    }
    bool scalarTable(const std::vector<GCNScalarSite>& sites, std::size_t words, std::vector<std::uint32_t>& table,
                     const std::uint32_t* user, unsigned userCount, bool scanned) const {
        table.assign(words, 0);
        bool any = false;
        if (scanned) for (const auto& load : scalarLoads_) {
            const auto site = std::lower_bound(sites.begin(), sites.end(), load.pc, [](const GCNScalarSite& s, std::uint64_t pc) { return s.pc < pc; });
            if (site == sites.end() || site->pc != load.pc || site->count != load.count) continue;
            table[site->offset] = std::uint32_t(load.address);
            table[site->offset + 1] = std::uint32_t(load.address >> 32);
            std::copy(load.words.begin(), load.words.begin() + load.count, table.begin() + site->offset + 2);
            any = true;
        }
        // A straight-line shader's loads already supplied the whole table.
        // Reconstructing the scalar registers only helps on paths not scanned.
        if (scanned && scalarLoads_.size() >= sites.size() && std::all_of(sites.begin(), sites.end(), [&](const GCNScalarSite& site) {
            return table[site.offset] || table[site.offset + 1];
        })) return any;

        std::array<std::uint32_t, 128> s{};
        std::copy(user, user + std::min<unsigned>(userCount, 16), s.begin());
        for (const auto& site : sites) {
            std::uint32_t word = site.word0;
            if ((!word && !memory_.read(site.pc, &word, 4)) || (word >> 27) != 0x18) continue; // Not a scalar load.
            static const unsigned counts[] = {1, 2, 4, 8, 16};
            const unsigned opcode = (word >> 22) & 31, d = (word >> 15) & 0x7f, base = ((word >> 9) & 0x3f) * 2;
            if ((opcode & 7) > 4 || opcode > 12 || counts[opcode & 7] != site.count || d + site.count > 128 || base + 3 >= 128) continue;
            const bool reached = table[site.offset] || table[site.offset + 1];
            if (!reached) {
                if (!(word & 0x100) && (word & 0xff) >= 104) continue; // A literal or special offset.
                // Its registers as the translator proved them, whatever path leads here.
                for (unsigned k = 0; k < 4; ++k) {
                    const std::uint32_t from = site.from[k];
                    if (!from) continue;
                    if (from < 0x1000) s[base + k] = from - 1 < std::min<unsigned>(userCount, 16) ? user[from - 1] : 0;
                    else s[base + k] = table[sites[(from - 0x1000) / 16].offset + 2 + from % 16];
                }
                const std::uint64_t offset = word & 0x100 ? 4ull * (word & 0xff) : s[word & 0xff];
                std::uint64_t address, limit = std::numeric_limits<std::uint64_t>::max();
                if (opcode >= 8) {
                    address = (std::uint64_t(s[base]) | std::uint64_t(s[base + 1] & 0xfff) << 32) + offset;
                    const std::uint32_t stride = (s[base + 1] >> 16) & 0x3fff;
                    limit = stride ? std::uint64_t(s[base + 2]) * stride : s[base + 2];
                } else address = ((std::uint64_t(s[base]) | std::uint64_t(s[base + 1]) << 32) & 0xffffffffffffull) + offset;
                auto* values = table.data() + site.offset + 2;
                const auto bytes = 4ull * site.count;
                bool readable = address != 0;
                // The guest reader may refuse a multiword span even when
                // its individual words are mapped. Retain the word fallback.
                if (readable && (site.count == 1 || offset + bytes > limit || !memory_.read(address, values, bytes))) {
                    for (unsigned n = 0; readable && n < site.count; ++n) {
                        std::uint32_t value = 0;
                        readable = offset + 4 * n + 4 > limit || memory_.read(address + 4 * n, &value, 4);
                        values[n] = value;
                    }
                }
                if (!readable) { std::fill_n(table.begin() + site.offset, 2 + site.count, 0u); continue; }
                table[site.offset] = std::uint32_t(address);
                table[site.offset + 1] = std::uint32_t(address >> 32);
                any = true;
            }
            std::copy_n(table.begin() + site.offset + 2, site.count, s.begin() + d);
        }
        return any;
    }
    // The S# first sampling each of images() (zeros: read without a sampler).
    const std::vector<std::array<std::uint32_t, 4>>& samplers() const { return samplers_; }
    // The last scanned draw's vertex lane: (target, x, y, z, w) per export.
    const std::vector<std::array<std::uint32_t, 5>>& vertexExports() const { return vsExports_; }
    bool vertexRan() const { return vsRan_; }
    const std::string& vertexError() const { return vsError_; }
    // Why the last scanned draw's pixel lane stopped early (empty: it ended).
    const std::string& pixelError() const { return psError_; }
private:
    // Half the span copied around an oversized V#'s access outside the vertex program.
    static constexpr std::uint64_t window = 1ull << 20;
    GCNCodeCache cache_;
    const GCNMemory& memory_;
    GCNMemory logged_; // memory_ for the lanes, noting a draw scan's reads (see sameDraw)
    GCNWave wave_;
    std::vector<PM4Range> found_, merged_, stored_;
    std::string dispatchError_;
    std::vector<std::array<std::uint32_t, 5>> vsExports_;
    bool vsRan_ = false;
    std::string vsError_, psError_;
    std::vector<std::array<std::uint32_t, 8>> images_;
    std::vector<PM4ScalarLoad> scalarLoads_;
    std::array<std::uint32_t, 16> psUser_{};
    unsigned psUserCount_ = 0;
    bool captureImages_;
    std::vector<std::array<std::uint32_t, 4>> samplers_;
    void image(const std::array<std::uint32_t, 8>& descriptor) {
        if (images_.size() < 8 && std::find(images_.begin(), images_.end(), descriptor) == images_.end()) {
            images_.push_back(descriptor);
            samplers_.push_back(wave_.imageSampler);
        }
    }
};

inline std::vector<PM4Range> scanDrawResources(const GCNMemory& memory, const PM4Draw& d) {
    PM4ResourceScanner scanner(memory);
    return scanner.scan(d);
}
} // namespace maxps4::gpu
