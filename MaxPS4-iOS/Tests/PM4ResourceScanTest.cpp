#include "../Native/PM4ResourceScan.hpp"
#include "GCNTestPrograms.h"
#include <cassert>
#include <cstdio>
#include <chrono>
using namespace maxps4::gpu;
using namespace gcn_test;
int main(int argc, char** argv) {
    {
        // 20 ranges of 16 bytes, 4 KiB apart except one pair 64 bytes apart
        // and one overlapping pair: joined across the smallest gaps to 16.
        std::vector<PM4Range> many;
        for (unsigned k = 0; k < 18; ++k) many.push_back({0x100000 + k * 0x1000ull, 16});
        many.push_back({0x100000 + 5 * 0x1000ull + 80, 16});  // 64 bytes after range 5
        many.push_back({0x100000 + 9 * 0x1000ull + 8, 16});   // overlaps range 9
        const auto fit = coalesceRanges(many, 16);
        assert(fit.size() == 16);
        for (std::size_t k = 0; k + 1 < fit.size(); ++k) assert(fit[k].base + fit[k].size <= fit[k + 1].base);
        for (const auto& r : many) {
            bool covered = false;
            for (const auto& f : fit) covered = covered || (r.base >= f.base && r.base + r.size <= f.base + f.size);
            assert(covered);
        }
        std::uint64_t total = 0;
        for (const auto& f : fit) total += f.size;
        assert(total < 4 * 0x1000 + 18 * 16 + 96); // only the smallest gaps were absorbed
        assert(coalesceRanges(many, 0).size() == many.size() && coalesceRanges({}, 16).empty());
        std::puts("PASS memory ranges joined across their smallest gaps to fit a draw's 16");
    }
    {
        std::uint64_t end = 0;
        // These ranges need exactly one 4 KiB upload. Reserving 255 bytes
        // per range would have put it in the next 8 KiB pool bucket.
        assert(appendPM4UploadRange({0x7400000020, 1000}, end) == 32 && end == 1032);
        assert(appendPM4UploadRange({0x7400002000, 2816}, end) == 1280 && end == 4096);
        // Keep the address congruence when a later range starts between blocks.
        assert(appendPM4UploadRange({0x7400004024, 4}, end) == 4132 && end == 4136);
    }
    Arena arena;
    loadFetchVS(arena); loadQuadPS(arena);
    PM4Draw d;
    d.vs = fetchVS; d.vsUserCount = 4;
    d.vsUser[0] = std::uint32_t(fetchShader); d.vsUser[2] = std::uint32_t(vertexTable);
    d.ps = quadPS; d.psUserCount = 16;
    for (unsigned k = 0; k < 16; ++k) d.psUser[k] = quadSgprs[k];
    d.psInputAddr = 2; d.indices = {0, 1, 2};
    d.scissor[2] = 16; d.scissor[3] = 8;
    const auto ranges = scanDrawResources(arena.memory, d);
    for (const auto& r : ranges) std::printf("range 0x%llx + 0x%llx\n", (unsigned long long)r.base, (unsigned long long)r.size);
    // VS: the V# table read by s_load (0x10c00, 16 bytes) and the 3 vertices it
    // describes (0x10e00, 48 bytes), merged. PS: the 4x2 RGB565 texture
    // (0x12000, 16 bytes) and the constant buffer (0x13000, 16 bytes), merged.
    assert(ranges.size() == 2);
    assert(ranges[0].base == 0x10c00 && ranges[0].size == 0x230);
    assert(ranges[1].base == 0x12000 && ranges[1].size == 0x1010);
    { // A typed buffer load (tbuffer_load_format_xyzw, MTBUF: CoD's vertex
      // programs read their instance data so) names its V#'s whole extent.
        Arena typed;
        typed.code(0x1c800, {0xebf32000, 0x80000000, // tbuffer_load_format_xyzw v[0:3], v0, s[0:3], 0 idxen dfmt:14 nfmt:7
                             0xbf810000});
        PM4Draw t;
        t.vs = 0x1c800; t.vsUserCount = 4;
        t.vsUser[0] = 0x1c900; t.vsUser[1] = 16u << 16; t.vsUser[2] = 4; t.vsUser[3] = 0x77fac; // 4 records of 16 bytes
        t.indices = {0};
        const auto found = scanDrawResources(typed.memory, t);
        assert(found.size() == 1 && found[0].base == 0x1c900 && found[0].size == 64);
    }
    { // sameDraw: the last scan's inputs (programs, user SGPRs, first index,
      // pixel inputs, scissor) and the guest bytes it read, for a renderer
      // that reuses its results.
        PM4ResourceScanner again(arena.memory);
        assert(!again.sameDraw(d));
        const auto first = again.scan(d);
        assert(again.sameDraw(d) && again.lastRanges().size() == first.size());
        // Guest bytes it read changed in place (the game writes between two
        // draws): the V# the vertex program loads, the pixel program itself.
        for (const std::uint64_t at : {std::uint64_t(vertexTable), std::uint64_t(quadPS)}) {
            std::uint32_t word;
            std::memcpy(&word, arena.bytes.data() + (at - Arena::start), 4);
            arena.put(at, word ^ 0x10);
            assert(!again.sameDraw(d));
            arena.put(at, word);
            assert(again.sameDraw(d));
        }
        PM4Draw other = d; other.vsUser[2] += 16;
        assert(!again.sameDraw(other));
        other = d; other.indices = {1, 2, 0};
        assert(!again.sameDraw(other)); // another first vertex
        other = d; other.scissor[2] = 8;
        assert(!again.sameDraw(other));
        PM4Dispatch none; none.program = computeCS; none.userCount = 0;
        again.scan(none);
        assert(!again.sameDraw(d)); // a dispatch's results replaced the draw's
    }
    { // Without its pixel program (a depth-only pipeline, no discard): the
      // vertex program's ranges alone, no T# or scalar load of the pixel one,
      // and a scan shared by depth passes of the mesh with other materials.
        PM4ResourceScanner depth(arena.memory, true);
        const auto vertexOnly = depth.scan(d, false);
        assert(vertexOnly.size() == 1 && vertexOnly[0].base == 0x10c00 && vertexOnly[0].size == 0x230);
        assert(depth.images().empty() && depth.scalarLoads().empty());
        PM4Draw other = d; other.ps = 0x10404; other.psUser[0] ^= 1; other.scissor[2] = 4;
        assert(depth.sameDraw(other, false) && !depth.sameDraw(d, true));
        const auto all = depth.scan(d, true);
        assert(all.size() == 2 && !depth.images().empty() && !depth.sameDraw(d, false));
    }
    { // gcnScanSkips: a one-lane run without the instructions it leaves out
      // names the same resources, buffer accesses (addresses included), T#s,
      // S#s and scalar loads, and ends with the same scalar registers, VCC,
      // EXEC and SCC, over random compute and pixel programs (their loads,
      // images, compares, kills and branches); stores dropped, as a scan's.
        std::size_t left = 0, imagesNamedOnly = 0;
        for (unsigned p = 0; p < 128; ++p)
            for (const bool pixel : {false, true}) {
                const unsigned program = pixel ? randomPixelBase + p : p;
                Arena a;
                loadRandomCS(a, program, randomCount, false, pixel);
                const GCNMemory scan{a.memory.read, [](std::uint64_t, const void*, std::size_t) { return true; }};
                const GCNScanSkips skips = gcnScanSkips(scan, randomCS);
                auto run = [&](const GCNScanSkips* with) {
                    GCNWave wave(scan, 1);
                    wave.lenient = true; wave.tiledReadsZero = true;
                    wave.ldsBytes = randomLdsBytes; wave.lds.assign(16384, 0x5eed1234u);
                    std::string log;
                    char line[160];
                    wave.resource = [&](std::uint64_t base, std::uint64_t bytes) {
                        std::snprintf(line, sizeof line, " r%llx+%llx", (unsigned long long)base, (unsigned long long)bytes); log += line; };
                    wave.buffer = [&](std::uint64_t base, std::uint64_t bytes, std::uint32_t stride, std::uint64_t address) {
                        std::snprintf(line, sizeof line, " b%llx+%llx/%u@%llx", (unsigned long long)base, (unsigned long long)bytes, stride,
                                      (unsigned long long)address); log += line; };
                    wave.imageResource = [&](const std::array<std::uint32_t, 8>& t) {
                        log += " i";
                        for (const auto word : t) log += ' ' + std::to_string(word);
                        for (const auto word : wave.imageSampler) log += ' ' + std::to_string(word);
                    };
                    wave.scalarLoad = [&](std::uint64_t pc, std::uint64_t address, const std::uint32_t* words, unsigned count) {
                        std::snprintf(line, sizeof line, " s%llx@%llx", (unsigned long long)pc, (unsigned long long)address); log += line;
                        for (unsigned k = 0; k < count; ++k) log += ' ' + std::to_string(words[k]);
                    };
                    for (unsigned k = 0; k < 16; ++k) wave.s[k] = randomSgprs[k];
                    if (pixel) {
                        wave.v(22, 0) = bits(randomI(0)); wave.v(23, 0) = bits(randomJ(0));
                        wave.attribute = [](unsigned attr, unsigned chan) { return randomPlane(attr, chan); };
                    }
                    wave.skips = with;
                    const bool ran = wave.run(randomCS);
                    log += ran ? " ran " : " stopped ";
                    log += wave.error + " scc " + std::to_string(wave.scc);
                    for (unsigned k = 0; k < 128; ++k) log += ' ' + std::to_string(wave.s[k]);
                    return log;
                };
                const std::string all = run(nullptr), part = run(&skips);
                if (all != part) {
                    std::printf("FAIL scan skips, %s program %u:\n  all  %s\n  part %s\n", pixel ? "pixel" : "compute", p, all.c_str(), part.c_str());
                    return 1;
                }
                left += skips.left; imagesNamedOnly += skips.namedOnly;
            }
        std::printf("scan skips: %zu instructions left out, %zu images named only, over 256 random programs\n", left, imagesNamedOnly);
        assert(left > 1000);
        // The scanner's pixel lane with them finds what it finds without.
        for (const bool use : {false, true}) {
            PM4ResourceScanner withSkips(arena.memory, true);
            withSkips.useSkips = use;
            const auto found = withSkips.scan(d);
            assert(found.size() == 2 && found[0].base == 0x10c00 && found[1].base == 0x12000 && found[1].size == 0x1010);
            assert(withSkips.images().size() == 1 && withSkips.scalarLoads().size() == 1);
        }
    }
    // A program that faults keeps what it found before; nothing is invented.
    PM4Draw lost = d; lost.vs = 0x40000; lost.ps = 0x40000;
    assert(scanDrawResources(arena.memory, lost).empty());
    // With image capture, the pixel program's T# (s[0:7]) is kept as read, once.
    PM4ResourceScanner capturing(arena.memory, true);
    capturing.scan(d);
    assert(capturing.images().size() == 1);
    for (unsigned k = 0; k < 8; ++k) assert(capturing.images()[0][k] == quadSgprs[k]);
    assert(capturing.scan(lost).empty() && capturing.images().empty());
    // A tiled T# the CPU cannot read does not hide what the program reads after it.
    constexpr std::uint64_t afterImagePS = 0x14000;
    arena.code(afterImagePS, {
        0xf0800f00, 0x00400402, // image_sample v[4:7], v2, s[0:7], s[8:11] dmask:0xf
        0xc2080d00,             // s_buffer_load_dword s16, s[12:15], 0x0
        0xbf810000});
    PM4Draw tiledDraw = d;
    tiledDraw.ps = afterImagePS;
    tiledDraw.psUser[3] = 0x90d0032e;
    bool constants = false;
    for (const auto& range : capturing.scan(tiledDraw)) constants |= range.base <= 0x13000 && 0x13000 < range.base + range.size;
    assert(constants && capturing.images().size() == 1 && capturing.pixelError().empty());
    // A depth comparison on a readable image must run through to the
    // scalar load afterwards, without reporting an unsupported instruction.
    constexpr std::uint64_t comparePS = 0x14100;
    arena.code(comparePS, {
        0xf0a00100, 0x00400400, // image_sample_c v4, ref in v0, xy in v1:v2
        0xc2080d00,             // s_buffer_load_dword s16, s[12:15], 0x0
        0xbf810000});
    PM4Draw compareDraw = d;
    compareDraw.ps = comparePS;
    compareDraw.psUser[8] |= 0x7000u; // comparison always passes
    capturing.scan(compareDraw);
    assert(capturing.pixelError().empty() && capturing.images().size() == 1 && capturing.scalarLoads().size() == 1);
    PM4ResourceScanner reused(arena.memory);
    auto check = [&] {
        const auto& current = reused.scan(d);
        assert(current.size() == ranges.size());
        for (std::size_t k = 0; k < ranges.size(); ++k)
            assert(current[k].base == ranges[k].base && current[k].size == ranges[k].size);
    };
    check();
    assert(reused.scan(lost).empty());
    check(); // Errors, registers and exports from the failed scan must be cleared.
    arena.code(quadPS, {0xbf810000});
    assert(reused.scan(d).size() == 1); // Re-read edited code, not a prior decode.
    loadQuadPS(arena);
    check();
    PM4Draw noUser = d; noUser.vsUserCount = 0;
    const auto& onlyPS = reused.scan(noUser);
    assert(onlyPS.size() == 1 && onlyPS[0].base == 0x12000);
    check();
    arena.put(vertexTable, 0x18000);
    const auto& changed = reused.scan(d);
    bool observed = false;
    for (const auto& range : changed) observed |= range.base == 0x18000 && range.size == 48;
    assert(observed); // Re-read resource descriptors and vertex data too.
    // The same draw again: decoded code is reused, descriptors read again.
    const auto& again = reused.scan(d);
    assert(again.size() == changed.size());
    arena.put(vertexTable, 0x10e00);
    check();
    // An unbounded V# still uses the full set of indices, including indices
    // before and after the representative vertex run by the scan.
    const std::uint64_t vertexBase = 0x10e00;
    arena.put(vertexTable + 8, 0xffffffffu);
    PM4Draw sparse = d;
    sparse.indices = {1, 16, 0};
    const auto& sparseRanges = reused.scan(sparse);
    assert(sparseRanges.size() == 2);
    assert(sparseRanges[0].base == vertexTable &&
           sparseRanges[0].size == vertexBase + 17 * 16 - vertexTable);
    arena.put(vertexTable + 8, 3);
    check();
    // The pixel program's constant load reaches its table; a site not run stays 0.
    reused.scan(d);
    assert(reused.scalarLoads().size() == 1);
    const auto load = reused.scalarLoads()[0];
    assert(load.pc == quadPS + 8 && load.count == 1);
    const std::vector<GCNScalarSite> sites = {{quadPS + 4, 2, 3}, {quadPS + 8, 1, 0}};
    std::vector<std::uint32_t> table;
    assert(reused.scalarTable(sites, 7, table));
    assert(table[0] == std::uint32_t(load.address) && table[1] == std::uint32_t(load.address >> 32) && table[2] == load.words[0]);
    assert(table[3] == 0 && table[4] == 0);
    const std::vector<GCNScalarSite> elsewhere = {{quadPS + 4, 2, 0}};
    assert(!reused.scalarTable(elsewhere, 4, table));
    // A load the scan branches over is read from the user SGPRs all the same.
    constexpr std::uint64_t skipping = 0x11000;
    arena.code(skipping, {0xbf820001, 0xc0080d00, 0xbf810000}); // s_branch +1, s_load_dword s16, s[12:13], 0, s_endpgm
    arena.put(0x13800, 0xabcd1234);
    PM4Draw branching = d;
    branching.ps = skipping; branching.psUserCount = 14; branching.psUser[12] = 0x13800; branching.psUser[13] = 0;
    reused.scan(branching);
    assert(reused.scalarLoads().empty());
    const std::vector<GCNScalarSite> skipped = {{skipping + 4, 1, 0}};
    assert(reused.scalarTable(skipped, 3, table));
    assert(table[0] == 0x13800 && table[1] == 0 && table[2] == 0xabcd1234);
    {
        unsigned reads = 0;
        bool splitRead = false;
        const GCNMemory counted{
            [&](std::uint64_t address, void* destination, std::size_t size) {
                ++reads;
                if (splitRead && address == 0x13800 && size > 4) return false;
                return arena.memory.read(address, destination, size);
            },
            arena.memory.write
        };
        PM4ResourceScanner countedScanner(counted);
        countedScanner.scan(d);
        reads = 0;
        const std::vector<GCNScalarSite> reached = {{quadPS + 8, 1, 0}};
        assert(countedScanner.scalarTable(reached, 3, table) && reads == 0);
        assert(table[0] == std::uint32_t(load.address) && table[2] == load.words[0]);

        arena.code(skipping, {0xbf820001, 0xc0880d00, 0xbf810000}); // skip s_load_dwordx4
        arena.code(0x13800, {1, 2, 3, 4});
        countedScanner.scan(branching);
        const std::vector<GCNScalarSite> skippedWide = {{skipping + 4, 4, 0}};
        const std::vector<std::uint32_t> expected = {0x13800, 0, 1, 2, 3, 4};
        reads = 0;
        assert(countedScanner.scalarTable(skippedWide, 6, table) && table == expected && reads == 2);
        splitRead = true;
        reads = 0;
        assert(countedScanner.scalarTable(skippedWide, 6, table) && table == expected && reads == 6);
    }
    arena.code(skipping, {0, 0, 0});
    arena.code(0x13800, {0, 0, 0, 0});
    {
        loadImageAtomicCS(arena);
        PM4Dispatch c;
        c.program = imageAtomicCS;
        std::copy_n(imageAtomicSgprs, 8, c.user);
        c.userCount = 8;
        const auto& atomicRanges = capturing.scan(c);
        assert(capturing.dispatchError().empty() && capturing.images().size() == 1);
        assert(atomicRanges.size() == 1 && atomicRanges[0].base == imageAtomicData && atomicRanges[0].size == 64);
        assert(capturing.stored().size() == 1 && capturing.stored()[0].base == imageAtomicData && capturing.stored()[0].size == 64);
        GCNWave wave(arena.memory, 1);
        std::copy_n(imageAtomicSgprs, 8, wave.s.begin());
        wave.stored = [](std::uint64_t, std::uint64_t) {};
        assert(wave.run(imageAtomicCS) && wave.v(2, 0) == 105);
        std::uint32_t unchanged = 0;
        assert(arena.memory.read(imageAtomicData + 20, &unchanged, 4) && unchanged == 105);
    }
    if (argc > 1 && std::strcmp(argv[1], "--benchmark") == 0) {
        constexpr unsigned rounds = 6, count = 2000;
        volatile std::uint64_t checksum = 0;
        double times[2]{};
        for (unsigned warm = 0; warm < 100; ++warm) reused.scan(d);
        for (unsigned round = 0; round < rounds; ++round) for (unsigned turn = 0; turn < 2; ++turn) {
            const unsigned mode = (round + turn) % 2;
            const auto started = std::chrono::steady_clock::now();
            for (unsigned n = 0; n < count; ++n) {
                if (mode) { const auto& r = reused.scan(d); checksum += r[0].size + r.size(); }
                else { PM4ResourceScanner fresh(arena.memory); const auto& r = fresh.scan(d); checksum += r[0].size + r.size(); }
            }
            times[mode] += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count() / (rounds * count);
        }
        PM4Draw mesh = d;
        mesh.indices.resize(4500);
        for (std::size_t n = 0; n < mesh.indices.size(); ++n) mesh.indices[n] = n % 3;
        const auto started = std::chrono::steady_clock::now();
        for (unsigned n = 0; n < rounds * count; ++n) {
            const auto& r = reused.scan(mesh);
            checksum += r[0].size + r.size();
        }
        const double meshTime = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - started).count() / (rounds * count);
        std::printf("RESOURCE SCAN benchmark: 4500 indices, bounded vertex buffer %.3f us/draw\n", meshTime);
        assert(checksum != 0);
        std::printf("RESOURCE SCAN benchmark: fresh %.3f us/draw, reused %.3f us/draw (CPU fixture, not game FPS)\n", times[0], times[1]);
    }
    std::puts("PASS PM4 resource scan: scalar table, vertex buffer, texture and constant buffer extents, merged");
}
