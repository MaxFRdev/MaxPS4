// Replays a MaxPS4 capture (Native/PM4Capture.hpp) away from the iPhone:
// the collector re-runs every submission over the captured guest memory, and
// each draw's and dispatch's programs are scanned and translated as the
// Metal renderer would (native textures, native-only sampling, pruned MSL).
// What it measures is CPU-side (collector, scanner, translation, MSL size);
// GPU timings stay on the device. Captures hold the game's own data: keep
// them out of the repository.
//
//   c++ -std=c++17 -O2 -I MaxPS4-iOS MaxPS4-iOS/Tools/pm4-replay.cpp -o pm4-replay
//   pm4-replay capture.mxcap [--msl DIR] [--top N]
#include "Native/GCNTranslator.hpp"
#include "Native/PM4Capture.hpp"
#include "Native/PM4DrawCollector.hpp"
#include "Native/PM4ResourceScan.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

using namespace maxps4::gpu;
using Clock = std::chrono::steady_clock;

namespace {
double since(Clock::time_point t) { return std::chrono::duration<double, std::micro>(Clock::now() - t).count(); }

// Guest memory as the capture recorded it, in 4 KiB pages; writes land in it.
struct CapturedMemory {
    static constexpr std::uint64_t page = PM4CaptureWriter::page;
    std::unordered_map<std::uint64_t, std::vector<std::uint8_t>> pages;
    std::unordered_map<std::uint64_t, std::vector<bool>> partial; // pages recorded in 256-byte pieces: which are known
    std::uint64_t misses = 0;
    bool known(std::uint64_t at) const {
        const auto p = partial.find(at & ~(page - 1));
        return p == partial.end() || p->second[(at & (page - 1)) / 256];
    }
    void put(std::uint64_t address, const std::uint8_t* bytes, std::size_t size) {
        auto& data = pages[address & ~(page - 1)];
        if (data.empty()) data.assign(page, 0);
        std::memcpy(data.data() + (address & (page - 1)), bytes, size);
        if (size < page) {
            auto& pieces = partial[address & ~(page - 1)];
            if (pieces.empty()) pieces.assign(page / 256, false);
            for (std::size_t k = 0; k < size; k += 256) pieces[((address & (page - 1)) + k) / 256] = true;
        }
    }
    bool read(std::uint64_t address, void* out, std::size_t size) {
        auto* to = static_cast<std::uint8_t*>(out);
        for (std::size_t done = 0; done < size;) {
            const std::uint64_t at = address + done, chunk = std::min<std::uint64_t>(size - done, page - (at & (page - 1)));
            const auto found = pages.find(at & ~(page - 1));
            if (found == pages.end() || !known(at)) { ++misses; return false; }
            std::memcpy(to + done, found->second.data() + (at & (page - 1)), chunk);
            done += chunk;
        }
        return true;
    }
    bool write(std::uint64_t address, const void* in, std::size_t size) {
        const auto* from = static_cast<const std::uint8_t*>(in);
        for (std::size_t done = 0; done < size;) {
            const std::uint64_t at = address + done, chunk = std::min<std::uint64_t>(size - done, page - (at & (page - 1)));
            auto& data = pages[at & ~(page - 1)];
            if (data.empty()) data.assign(page, 0);
            std::memcpy(data.data() + (at & (page - 1)), from + done, chunk);
            done += chunk;
        }
        return true;
    }
};

struct Program { std::size_t msl = 0, pruned = 0; unsigned draws = 0, samples = 0; std::uint64_t vs = 0, ps = 0; std::string error, source; };
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s capture.mxcap [--msl DIR] [--top N]\n", argv[0]); return 2; }
    std::string mslDir;
    unsigned top = 12;
    for (int k = 2; k + 1 < argc; k += 2) {
        if (std::string(argv[k]) == "--msl") mslDir = argv[k + 1];
        else if (std::string(argv[k]) == "--top") top = unsigned(std::stoul(argv[k + 1]));
    }
    const auto loadStarted = Clock::now();
    const PM4Capture capture = PM4Capture::load(argv[1]);
    if (!capture.error.empty() && capture.records.empty()) { std::fprintf(stderr, "%s\n", capture.error.c_str()); return 1; }
    CapturedMemory captured;
    std::uint64_t memoryBytes = 0, zeroPages = 0, submissions = 0, words = 0, flips = 0;
    const std::vector<std::uint8_t> zeros(CapturedMemory::page, 0);
    std::vector<std::uint32_t> state;
    std::string notes;
    for (const auto& r : capture.records) {
        if (r.kind == 1) { state.resize(r.payload.size() / 4); std::memcpy(state.data(), r.payload.data(), 4 * state.size()); }
        else if (r.kind == 2) { ++submissions; words += r.payload.size() / 4; }
        else if (r.kind == 3) { captured.put(r.b, r.payload.data(), r.payload.size()); memoryBytes += r.payload.size(); }
        else if (r.kind == 4) ++flips;
        else if (r.kind == 5) notes += std::string(r.payload.begin(), r.payload.end()) + "; ";
        else if (r.kind == 6) { captured.put(r.b, zeros.data(), zeros.size()); ++zeroPages; }
    }
    std::printf("capture: %zu records, %llu submissions (%llu words), %llu flips, %.1f MiB of memory + %llu zero pages, loaded in %.0f ms%s%s%s\n",
                capture.records.size(), (unsigned long long)submissions, (unsigned long long)words, (unsigned long long)flips,
                double(memoryBytes) / (1 << 20), (unsigned long long)zeroPages, since(loadStarted) / 1000,
                capture.error.empty() ? "" : " · ", capture.error.c_str(), notes.empty() ? "" : (" · notes: " + notes).c_str());

    GCNMemory memory{[&](std::uint64_t a, void* d, std::size_t n) { return captured.read(a, d, n); },
                     [&](std::uint64_t a, const void* d, std::size_t n) { return captured.write(a, d, n); }};
    PM4DrawStats stats;
    PM4DrawCollector collector(memory, stats);
    collector.depthOnlyDraws = true;
    collector.otherTargetFormats = true;
    if (!state.empty() && !collector.restoreState(state)) std::printf("warning: collector state of another size, ignored\n");
    PM4ResourceScanner scanner(memory, true);

    // Draw and dispatch passes, as the game's bridge feeds the renderer.
    std::map<std::string, Program> programs; // by pipeline key (VS, PS, user data)
    std::map<std::string, unsigned> failures;
    std::uint64_t draws = 0, depthOnly = 0, dispatches = 0, rangeBytes = 0, dispatchBytes = 0, images = 0;
    double executeUs = 0, scanUs = 0, translateUs = 0, dispatchScanUs = 0;
    unsigned largeDispatchRanges = 0;
    std::set<std::uint64_t> kernels;
    auto key = [](const PM4Draw& d) {
        std::string k(reinterpret_cast<const char*>(&d.vs), 8);
        k.append(reinterpret_cast<const char*>(&d.ps), 8);
        k.append(reinterpret_cast<const char*>(d.vsUser), 8);
        return k;
    };
    for (const auto& r : capture.records) {
        if (r.kind != 2) continue;
        const auto* stream = reinterpret_cast<const std::uint32_t*>(r.payload.data());
        const auto started = Clock::now();
        double inner = 0;
        collector.execute(stream, r.payload.size() / 4, [&](const PM4Draw& d) {
            const auto t = Clock::now();
            ++draws;
            const bool noPixels = !d.colour && !d.ps;
            depthOnly += noPixels;
            const auto s0 = Clock::now();
            const auto& ranges = scanner.scan(d);
            scanUs += since(s0);
            for (const auto& range : ranges) rangeBytes += range.size;
            images += scanner.images().size();
            Program& p = programs[key(d)];
            ++p.draws;
            if (p.draws == 1) {
                p.vs = d.vs; p.ps = d.ps;
                const auto t0 = Clock::now();
                GCNTranslateOptions vo; vo.stage = GCNStage::vertex; vo.name = "vs_program"; vo.userCount = d.vsUserCount;
                for (unsigned k = 0; k < 16; ++k) vo.userData[k] = d.vsUser[k];
                GCNTranslateOptions po; po.name = "ps_program"; po.userCount = d.psUserCount; po.directLoads = true;
                for (unsigned k = 0; k < 16; ++k) po.userData[k] = d.psUser[k];
                const auto vs = translateGCN(memory, d.vs, vo);
                GCNTranslation ps;
                if (d.ps && !noPixels) ps = translateGCN(memory, d.ps, po);
                else ps.source = "GCN_FN void ps_program(GCN_THREAD GCNLane& L, GCNMemory M, GCN_THREAD GCNQuad& Q) { (void)L; (void)M; (void)Q; }\n";
                translateUs += since(t0);
                if (!vs || !ps) {
                    p.error = !vs ? "VS: " + vs.error : "PS: " + ps.error;
                    std::string reason = p.error;
                    if (const auto at = reason.find(" at 0x"); at != std::string::npos) reason.erase(at);
                    ++failures[reason];
                } else {
                    for (const char* call : {"gcn_sample(M", "gcn_sample_compare(M", "gcn_gather4(M"})
                        for (std::size_t at = 0; (at = ps.source.find(call, at)) != std::string::npos; ++at) ++p.samples;
                    std::string source = gcnMetalPrelude(true, gcnHighestUsed(vs.params), gcnHighestUsed(ps.attributes), gcnHighestUsed(ps.colors)) +
                                         vs.source + ps.source + gcnMetalEntryPoints(vs, ps, "vs_program", "ps_program", d.psInputAddr, d.inputCntl, true);
                    if (p.samples) source = gcnNativeOnlyMetal(std::move(source));
                    p.msl = source.size();
                    p.source = gcnPruneMetal(source);
                    p.pruned = p.source.size();
                }
            }
            inner += since(t);
        }, [&](const PM4Dispatch& c) {
            const auto t = Clock::now();
            ++dispatches;
            kernels.insert(c.program);
            const auto s0 = Clock::now();
            const auto& ranges = scanner.scan(c);
            dispatchScanUs += since(s0);
            for (const auto& range : ranges) { dispatchBytes += range.size; largeDispatchRanges += range.size >= (1u << 20); }
            inner += since(t);
        });
        executeUs += since(started) - inner;
    }

    std::size_t msl = 0, pruned = 0, failed = 0;
    std::vector<const Program*> order;
    for (const auto& [k, p] : programs) { msl += p.msl; pruned += p.pruned; failed += !p.error.empty(); order.push_back(&p); }
    std::sort(order.begin(), order.end(), [](const Program* a, const Program* b) { return a->pruned > b->pruned; });
    std::printf("draws: %llu (%llu depth only, no pixel program), %zu program pairs, %zu untranslated · scan %.2f us/draw, %.1f MiB of ranges/draw, %.1f images/draw\n",
                (unsigned long long)draws, (unsigned long long)depthOnly, programs.size(), failed, draws ? scanUs / draws : 0.0,
                draws ? double(rangeBytes) / draws / (1 << 20) : 0.0, draws ? double(images) / draws : 0.0);
    std::printf("dispatches: %llu (%zu kernels) · scan %.2f us each · %.1f MiB of ranges each, %u ranges of 1 MiB or more\n",
                (unsigned long long)dispatches, kernels.size(), dispatches ? dispatchScanUs / dispatches : 0.0,
                dispatches ? double(dispatchBytes) / dispatches / (1 << 20) : 0.0, largeDispatchRanges);
    std::printf("collector: %.0f us for %llu submissions (%.2f us/draw) · translation %.0f ms · MSL %.0f KB, %.0f KB pruned (%.1f KB per pair)\n",
                executeUs, (unsigned long long)submissions, draws ? executeUs / draws : 0.0, translateUs / 1000, double(msl) / 1024, double(pruned) / 1024,
                programs.empty() ? 0.0 : double(pruned) / 1024 / programs.size());
    std::printf("memory reads outside the capture: %llu\n", (unsigned long long)captured.misses);
    for (const auto& [reason, count] : failures) std::printf("untranslated: %u × %s\n", count, reason.c_str());
    std::printf("largest pruned MSL:\n");
    for (unsigned k = 0; k < top && k < order.size(); ++k) {
        const Program& p = *order[k];
        std::printf("  VS 0x%llx PS 0x%llx: %zu bytes (%zu before pruning), %u samples, %u draws%s%s\n", (unsigned long long)p.vs,
                    (unsigned long long)p.ps, p.pruned, p.msl, p.samples, p.draws, p.error.empty() ? "" : " · ", p.error.c_str());
        if (!mslDir.empty() && !p.source.empty()) {
            char name[96];
            std::snprintf(name, sizeof name, "/%02u-ps-%llx.metal", k, (unsigned long long)p.ps);
            std::ofstream(mslDir + name) << p.source;
        }
    }
    return 0;
}
