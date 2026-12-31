#include "../Native/PM4ResourceScan.hpp"
#include "../Native/PM4Prescan.hpp"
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
    const PM4ResourceScanner::MemoryView arenaView = [&](std::uint64_t address, std::size_t size) -> const void* {
        if (address < Arena::start || address - Arena::start > arena.bytes.size() ||
            size > arena.bytes.size() - (address - Arena::start)) return nullptr;
        return arena.bytes.data() + (address - Arena::start);
    };
    if (argc > 1 && std::strcmp(argv[1], "--benchmark-reuse") == 0) {
        constexpr unsigned count = 250000;
        PM4ResourceScanner scanner(arena.memory, true);
        scanner.vertexExportsWanted = false;
        scanner.scan(d);
        const PM4ResourceScanner::MemoryView noView;
        for (unsigned round = 0; round < 13; ++round) {
            double us[2]{};
            for (unsigned turn = 0; turn < 2; ++turn) {
                const unsigned direct = (round + turn) % 2;
                const auto& view = direct ? arenaView : noView;
                unsigned hits = 0;
                const auto start = std::chrono::steady_clock::now();
                for (unsigned n = 0; n < count; ++n) hits += scanner.sameDraw(d, true, view);
                us[direct] = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / count;
                assert(hits == count);
            }
            if (round) std::printf("RESOURCE REUSE: %.3f %.3f us/draw (copy, view)\n", us[0], us[1]);
        }
        return 0;
    }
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
        unsigned reads = 0;
        const GCNMemory memory{[&](std::uint64_t address, void* out, std::size_t size) {
            ++reads;
            return arena.memory.read(address, out, size);
        }, arena.memory.write};
        PM4ResourceScanner again(memory);
        assert(!again.sameDraw(d));
        const auto first = again.scan(d);
        assert(again.sameDraw(d) && again.lastRanges().size() == first.size());
        reads = 0;
        assert(again.sameDraw(d, true, arenaView) && reads == 0);
        const PM4ResourceScanner::MemoryView partialView = [&](std::uint64_t address, std::size_t size) -> const void* {
            return address == vertexTable ? nullptr : arenaView(address, size);
        };
        assert(again.sameDraw(d, true, partialView) && reads == 1);
        // Guest bytes it read changed in place (the game writes between two
        // draws): the V# the vertex program loads, the pixel program itself.
        for (const std::uint64_t at : {std::uint64_t(vertexTable), std::uint64_t(quadPS)}) {
            std::uint32_t word;
            std::memcpy(&word, arena.bytes.data() + (at - Arena::start), 4);
            arena.put(at, word ^ 0x10);
            assert(!again.sameDraw(d) && !again.sameDraw(d, true, arenaView));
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
    {
        // Two scalar loads of the same word can see different values while
        // another guest thread writes. Such a scan cannot be reused.
        Arena changing;
        constexpr std::uint64_t vs = 0x10000, ps = 0x10400, data = 0x12000;
        changing.code(vs, {0xbf810000});
        changing.code(ps, {0xc0010100, 0xc0018100, 0xbf810000}); // s_load_dword s2/s3, s[0:1], 0
        changing.put(data, 7);
        bool changingRead = false;
        unsigned reads = 0;
        const GCNMemory memory{[&](std::uint64_t address, void* out, std::size_t size) {
            if (!changing.memory.read(address, out, size)) return false;
            if (changingRead && address == data && size == 4 && ++reads == 2) {
                const std::uint32_t changed = 11;
                std::memcpy(out, &changed, sizeof changed);
            }
            return true;
        }, {}};
        PM4Draw draw;
        draw.vs = vs; draw.ps = ps; draw.psUserCount = 2; draw.psUser[0] = data;
        PM4ResourceScanner scanner(memory);
        scanner.scan(draw); // Warm the decoded code cache so the data reads are consecutive.
        changingRead = true;
        scanner.scan(draw);
        const auto& loads = scanner.scalarLoads();
        assert(loads.size() == 2 && loads[0].words[0] == 7 && loads[1].words[0] == 11);
        assert(!scanner.sameDraw(draw));
        scanner.scan(draw);
        assert(scanner.sameDraw(draw));
    }
    {
        Arena boundary;
        constexpr std::uint64_t vs = 0x10000, ps = 0x10400, data = 0x12000;
        boundary.code(vs, {0xbf810000});
        boundary.code(ps, {0xc0010100, 0xbf810000}); // s_load_dword s2, s[0:1], 0; s_endpgm
        boundary.put(data, 7);
        std::size_t vertexBytes = 32, pixelBytes = 32;
        const auto readable = [&](std::uint64_t address, std::size_t size) {
            const auto mapped = [&](std::uint64_t base, std::size_t bytes) {
                return address < base || address >= base + 32 ||
                       (address - base <= bytes && size <= bytes - (address - base));
            };
            return mapped(vs, vertexBytes) && mapped(ps, pixelBytes);
        };
        const GCNMemory memory{[&](std::uint64_t address, void* out, std::size_t size) {
            return readable(address, size) && boundary.memory.read(address, out, size);
        }, {}};
        const PM4ResourceScanner::MemoryView view = [&](std::uint64_t address, std::size_t size) -> const void* {
            if (!readable(address, size) || address < Arena::start || address - Arena::start > boundary.bytes.size() ||
                size > boundary.bytes.size() - (address - Arena::start)) return nullptr;
            return boundary.bytes.data() + (address - Arena::start);
        };
        PM4Draw draw;
        draw.vs = vs; draw.ps = ps; draw.psUserCount = 2; draw.psUser[0] = data;
        for (const bool useSkips : {false, true}) {
            PM4ResourceScanner scanner(memory);
            scanner.useSkips = useSkips;
            scanner.scan(draw);
            assert(scanner.scalarLoads().size() == 1 && scanner.sameDraw(draw));
            pixelBytes = 0;
            assert(!scanner.sameDraw(draw, true, view));
            scanner.scan(draw);
            assert(scanner.scalarLoads().empty() && !scanner.pixelError().empty());
            pixelBytes = 8;
            scanner.scan(draw);
            assert(scanner.scalarLoads().size() == 1 && scanner.sameDraw(draw, true, view));
            pixelBytes = 32;
            assert(!scanner.sameDraw(draw));
            scanner.scan(draw);
            assert(scanner.scalarLoads().size() == 1 && scanner.pixelError().empty());
            vertexBytes = 0;
            assert(!scanner.sameDraw(draw, true, view));
            scanner.scan(draw);
            assert(!scanner.vertexError().empty() && scanner.pixelError().empty());
            vertexBytes = 32;
        }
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
    // The scalar registers a program writes from vector instructions (VCC
    // and SGPR pairs of compares and carries, v_readfirstlane's): left out
    // with them when nothing kept reads them, so a run's last values there
    // may differ. What scalar instructions make of them is compared.
    auto vectorWritten = [](const GCNMemory& memory, std::uint64_t entry) {
        std::array<bool, 128> written{};
        for (std::uint64_t pc = entry; pc < entry + 16384;) {
            std::uint32_t words[3]; const auto n = readGCNWords(memory, pc, words);
            GCNInstruction i{};
            if (!n || decodeGCNInstruction(words, n, std::size_t(pc / 4), i) != GCNError::none) break;
            const std::uint32_t w = i.word0;
            if (i.encoding == GCNEncoding::vopc) written[106] = written[107] = true;
            else if (i.encoding == GCNEncoding::vop2 && (i.opcode == 1 || (i.opcode >= 37 && i.opcode <= 42))) {
                if (i.opcode == 1) written[(w >> 17) & 0x7f] = true; else written[106] = written[107] = true;
            } else if (i.encoding == GCNEncoding::vop1 && i.opcode == 2) written[(w >> 17) & 0x7f] = true;
            else if (i.encoding == GCNEncoding::vop3) {
                const unsigned op = i.opcode, sdst = op < 256 ? (w & 0xff) : (w >> 8) & 0x7f;
                if (op < 256 || (op >= 293 && op <= 298) || op == 365 || op == 366 || op == 374 || op == 375)
                    if (sdst < 127) written[sdst] = written[sdst + 1] = true;
                if (op == 257 || op == 386) written[w & 0x7f] = true;
            }
            if (i.encoding == GCNEncoding::sopp && i.opcode == 1 && pc > entry + 4 * 400) break;
            pc += 4ull * i.size;
        }
        written[126] = written[127] = false; // EXEC: v_cmpx is always kept
        return written;
    };
    { // gcnScanSkips: a one-lane run without the instructions it leaves out
      // names the same resources, buffer accesses (addresses included), T#s,
      // S#s and scalar loads, and ends with the same scalar registers, VCC,
      // EXEC and SCC, over random compute and pixel programs (their loads,
      // images, compares, kills and branches); stores dropped, as a scan's.
        std::size_t left = 0, imagesNamedOnly = 0, unfollowed = 0;
        for (unsigned p = 0; p < 128; ++p)
            for (const bool pixel : {false, true}) {
                const unsigned program = pixel ? randomPixelBase + p : p;
                Arena a;
                loadRandomCS(a, program, randomCount, false, pixel);
                const GCNMemory scan{a.memory.read, [](std::uint64_t, const void*, std::size_t) { return true; }};
                const GCNScanSkips skips = gcnScanSkips(scan, randomCS);
                const auto vector = vectorWritten(scan, randomCS);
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
                    for (unsigned k = 0; k < 128; ++k) log += vector[k] ? std::string(" -") : ' ' + std::to_string(wave.s[k]);
                    return log;
                };
                if (skips.at.empty()) { ++unfollowed; continue; }
                const std::string all = run(nullptr), part = run(&skips);
                if (all != part) {
                    std::printf("FAIL scan skips, %s program %u:\n  all  %s\n  part %s\n", pixel ? "pixel" : "compute", p, all.c_str(), part.c_str());
                    return 1;
                }
                left += skips.left; imagesNamedOnly += skips.namedOnly;
            }
        std::printf("scan skips: %zu instructions left out, %zu images named only, over 256 random programs (%zu not followed)\n",
                    left, imagesNamedOnly, unfollowed);
        assert(unfollowed < 64);
        assert(left > 1000);
        // Programs whose arithmetic splits in two: v20-v49 reaching only the
        // exports, v1-v8 the buffer addresses, v_readfirstlane (a scalar
        // load's offset) and compares (VCC: v_cndmask, forward branches), and
        // v50-v59, computed from one another, going into both: what reaches
        // an address, through chains of them, is kept, the rest left out.
        std::size_t splitLeft = 0;
        for (unsigned p = 0; p < 400; ++p) {
            RandomBits random{0x7f4a7c159e3779b9ull + p * 0x632be59bd9b4e019ull};
            std::vector<std::uint32_t> code;
            auto vop2 = [&](unsigned op, unsigned dst, unsigned src0, unsigned vsrc1) { code.push_back(op << 25 | dst << 17 | vsrc1 << 9 | src0); };
            auto a = [&] { return 20 + random.below(40); };          // any of v20-v59, read
            auto out = [&] { return 20 + random.below(30); };        // v20-v49, written
            auto in = [&] { return 50 + random.below(10); };         // v50-v59, into the address registers
            auto b = [&] { return 1 + random.below(8); };
            static const unsigned floatOps[] = {3, 4, 8}, bitOps[] = {22, 27, 28, 29};
            for (unsigned k = 1; k <= 8; ++k) code.push_back(0x7e000000u | k << 17 | 1u << 9 | (8 + random.below(8)));        // v_mov_b32 v[k], s[8-15]
            for (unsigned k = 20; k <= 59; ++k) code.push_back(0x7e000000u | k << 17 | 1u << 9 | (8 + random.below(8)));
            for (unsigned n = 0; n < 60; ++n) {
                const unsigned kind = random.below(100);
                if (kind < 40) vop2(floatOps[random.below(3)], out(), 256 + a(), a());
                else if (kind < 50) vop2(floatOps[random.below(3)], in(), 256 + in(), in());
                else if (kind < 62) vop2(bitOps[random.below(4)], b(), 256 + b(), b());
                else if (kind < 70) vop2(29, b(), 256 + in(), b());                                 // v_xor_b32 into an address register
                else if (kind < 75) vop2(28, out(), 256 + b(), a());
                else if (kind < 83) {                                                              // buffer_load_dword, offen, at v[b] & 0xffc
                    const unsigned t = b();
                    vop2(27, t, 16, b());                                                          // v_and_b32 v[t], s16, v[b]
                    code.push_back(0xe0000000u | 12u << 18 | 1u << 12);
                    code.push_back(128u << 24 | (random.chance(50) ? out() : b()) << 8 | t);
                } else if (kind < 89) {                                                            // v_readfirstlane, s_and_b32, s_buffer_load_dword
                    code.push_back(0x7e000000u | 20u << 17 | 2u << 9 | (256 + b()));
                    code.push_back(0x80000000u | 14u << 23 | 20u << 16 | 16u << 8 | 20u);
                    code.push_back(0xc0000000u | 8u << 22 | (24u + random.below(4)) << 15 | 0u << 9 | 20u);
                } else if (kind < 95) {                                                            // v_cmp_lt_u32, v_cndmask_b32
                    code.push_back(0x7c000000u | 0xc1u << 17 | b() << 9 | (256 + b()));
                    if (random.chance(50)) vop2(0, out(), 256 + a(), a()); else vop2(0, b(), 256 + in(), in());
                } else {                                                                           // v_cmp_lt_u32, s_cbranch_vccz over 1-3
                    code.push_back(0x7c000000u | 0xc1u << 17 | b() << 9 | (256 + b()));
                    const unsigned over = 1 + random.below(3);
                    code.push_back(0xbf800000u | 6u << 16 | over);
                    for (unsigned k = 0; k < over; ++k)
                        if (random.chance(50)) vop2(floatOps[random.below(3)], out(), 256 + a(), a()); else vop2(bitOps[random.below(4)], b(), 256 + b(), b());
                }
            }
            code.insert(code.end(), {0xf800000fu, 23u << 24 | 22u << 16 | 21u << 8 | 20u, 0xf800081fu, 27u << 24 | 26u << 16 | 25u << 8 | 24u, 0xbf810000u});
            Arena a2;
            for (unsigned k = 0; k < 4096; k += 4) a2.put(randomSource + k, random.next());
            a2.code(randomCS, std::initializer_list<std::uint32_t>{});
            for (std::size_t k = 0; k < code.size(); ++k) a2.put(randomCS + 4 * k, code[k]);
            const GCNMemory scan{a2.memory.read, [](std::uint64_t, const void*, std::size_t) { return true; }};
            const GCNScanSkips skips = gcnScanSkips(scan, randomCS);
            const auto vector = vectorWritten(scan, randomCS);
            assert(!skips.at.empty());
            auto run = [&](const GCNScanSkips* with) {
                GCNWave wave(scan, 1);
                wave.lenient = true;
                std::string log;
                char line[96];
                wave.resource = [&](std::uint64_t base, std::uint64_t bytes) {
                    std::snprintf(line, sizeof line, " r%llx+%llx", (unsigned long long)base, (unsigned long long)bytes); log += line; };
                wave.buffer = [&](std::uint64_t base, std::uint64_t bytes, std::uint32_t stride, std::uint64_t address) {
                    std::snprintf(line, sizeof line, " b%llx+%llx/%u@%llx", (unsigned long long)base, (unsigned long long)bytes, stride,
                                  (unsigned long long)address); log += line; };
                wave.scalarLoad = [&](std::uint64_t pc, std::uint64_t address, const std::uint32_t* words, unsigned count) {
                    std::snprintf(line, sizeof line, " s%llx@%llx", (unsigned long long)pc, (unsigned long long)address); log += line;
                    for (unsigned k = 0; k < count; ++k) log += ' ' + std::to_string(words[k]);
                };
                const std::uint32_t source[4] = {std::uint32_t(randomSource), 0, 4096, 0x50fac};
                for (unsigned k = 0; k < 4; ++k) wave.s[k] = source[k];
                for (unsigned k = 8; k < 16; ++k) wave.s[k] = randomSgprs[k];
                wave.s[16] = 0xffc;
                wave.skips = with;
                log += wave.run(randomCS) ? " ran " : " stopped ";
                log += wave.error + " scc " + std::to_string(wave.scc);
                for (unsigned k = 0; k < 128; ++k) log += vector[k] ? std::string(" -") : ' ' + std::to_string(wave.s[k]);
                return log;
            };
            const std::string all = run(nullptr), part = run(&skips);
            if (all != part) { std::printf("FAIL scan skips, split program %u:\n  all  %s\n  part %s\n", p, all.c_str(), part.c_str()); return 1; }
            splitLeft += skips.left;
        }
        std::printf("scan skips: %zu instructions left out of 400 split programs\n", splitLeft); std::fflush(stdout);
        assert(splitLeft > 400 * 15);
        // A vertex program calling its fetch shader (s_swappc, back through
        // s_setpc): followed as one, its position arithmetic left out when no
        // export is wanted; a call elsewhere than the shader followed stops
        // the lane (GCNWave::skipsMissed), which the scanner runs again whole.
        {
            const GCNScanSkips fetched = gcnScanSkips(arena.memory, fetchVS, fetchShader);
            assert(!fetched.at.empty() && fetched.left == 2 && fetched(fetchShader) == GCNScanSkips::run);
            assert(gcnScanSkips(arena.memory, fetchVS).at.empty()); // a call it was not told about
            const GCNScanSkips elsewhere = gcnScanSkips(arena.memory, fetchVS, fetchShaderBelow);
            GCNWave lane(arena.memory, 1);
            lane.lenient = true;
            for (unsigned k = 0; k < d.vsUserCount; ++k) lane.s[k] = d.vsUser[k];
            lane.skips = &elsewhere;
            assert(!lane.run(fetchVS) && lane.skipsMissed);
            for (const bool wanted : {true, false}) {
                PM4ResourceScanner vertex(arena.memory);
                vertex.vertexExportsWanted = wanted;
                const auto found = vertex.scan(d);
                assert(found.size() == 2 && found[0].base == 0x10c00 && found[0].size == 0x230 && vertex.skipsMissed == 0);
                assert(vertex.vertexRan() && vertex.vertexExports().size() == 2);
                if (wanted) assert(gcn_detail::f32(vertex.vertexExports()[1][1]) == fetchVertices[0][0] * 9 + fetchVertices[0][1]);
            }
        }
        // The scanner's pixel lane with them finds what it finds without.
        for (const bool use : {false, true}) {
            PM4ResourceScanner withSkips(arena.memory, true);
            withSkips.useSkips = use;
            const auto found = withSkips.scan(d);
            assert(found.size() == 2 && found[0].base == 0x10c00 && found[1].base == 0x12000 && found[1].size == 0x1010);
            assert(withSkips.images().size() == 1 && withSkips.scalarLoads().size() == 1);
        }
    }
    { // The pixel program's scalar loads its translation reads from the draw's
      // table (direct sites): still read and recorded for the table, their
      // memory left out of the ranges; the texture's stays.
        PM4ResourceScanner plain(arena.memory, true);
        plain.scan(d);
        assert(plain.scalarLoads().size() == 1);
        const std::vector<std::uint64_t> table{plain.scalarLoads()[0].pc};
        PM4ResourceScanner tabled(arena.memory, true);
        tabled.tableLoads = &table;
        const auto found = tabled.scan(d);
        assert(found.size() == 2 && found[0].base == 0x10c00 && found[1].base == 0x12000 && found[1].size == 16);
        assert(tabled.scalarLoads().size() == 1 && tabled.scalarLoads()[0].words == plain.scalarLoads()[0].words);
        assert(tabled.images().size() == 1);
        tabled.tableLoads = nullptr;
        assert(!tabled.sameDraw(d) && tabled.scan(d).size() == 2 && tabled.lastRanges()[1].size == 0x1010);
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
    {
        // A vertex program's constants that feed only its position: the load is
        // named (its V#'s span kept), not read, when the exports are not wanted.
        constexpr std::uint64_t constantVS = 0x14200;
        arena.code(constantVS, {
            0xc2880d00, // s_buffer_load_dwordx4 s[16:19], s[12:15], 0x0
            0x7e020210, // v_mov_b32 v1, s16
            0xbf810000});
        assert(gcnScanSkips(arena.memory, constantVS, 0, 8192, true)(constantVS) == GCNScanSkips::resourceOnly);
        assert(gcnScanSkips(arena.memory, constantVS)(constantVS) == GCNScanSkips::run);
        PM4Draw vertexOnly = d;
        vertexOnly.vs = constantVS;
        vertexOnly.vsUserCount = 16;
        for (unsigned k = 12; k < 16; ++k) vertexOnly.vsUser[k] = tiledDraw.psUser[k];
        PM4ResourceScanner named(arena.memory);
        named.vertexExportsWanted = false;
        bool kept = false;
        for (const auto& range : named.scan(vertexOnly, false)) kept |= range.base <= 0x13000 && 0x13000 < range.base + range.size;
        assert(kept);
    }
    PM4ResourceScanner reused(arena.memory);
    auto check = [&] {
        const auto& current = reused.scan(d);
        assert(current.size() == ranges.size());
        for (std::size_t k = 0; k < ranges.size(); ++k)
            assert(current[k].base == ranges[k].base && current[k].size == ranges[k].size);
    };
    check();
    {
        // An earlier draw's scan stands for a draw with the same inputs while
        // its code and every byte it read are the same.
        PM4ResourceScanner recalling(arena.memory, true);
        const auto first = recalling.scan(d);
        const auto firstImages = recalling.images();
        PM4Draw other = d; other.psUser[0] ^= 0x100;
        recalling.scan(other);
        assert(!recalling.recall(d)); // seen once: not kept
        recalling.scan(d); // seen again: kept
        recalling.scan(other);
        assert(recalling.recall(d));
        assert(recalling.recalled == 1 && recalling.lastRanges().size() == first.size());
        for (std::size_t k = 0; k < first.size(); ++k)
            assert(recalling.lastRanges()[k].base == first[k].base && recalling.lastRanges()[k].size == first[k].size);
        assert(recalling.images() == firstImages);
        assert(recalling.sameDraw(d)); // now the last draw
        PM4Draw unseen = d; unseen.vsUser[3] ^= 1;
        assert(!recalling.recall(unseen));
        arena.put(vertexTable, 0x18000); // a byte it read
        assert(!recalling.recall(d) && recalling.recallsStale == 1);
        arena.put(vertexTable, 0x10e00);
        assert(recalling.recall(d));
        arena.code(quadPS, {0xbf810000}); // its code
        assert(!recalling.recall(d));
        recalling.scan(other); // the edited code's head known: d's scan still ran the old code
        assert(!recalling.recall(d));
        loadQuadPS(arena);
        recalling.scan(other); // the old code back: d's scan stands again
        assert(recalling.recall(d) && recalling.lastRanges().size() == first.size());
        arena.code(quadPS, {0xbf810000});
        recalling.scan(d); // d under the edited code
        loadQuadPS(arena);
        recalling.scan(other);
        assert(!recalling.recall(d)); // that scan ran other code
    }
    {
        // Draws scanned on worker threads, then taken in order as remembered scans.
        std::vector<PM4Draw> run(40, d);
        for (std::size_t k = 0; k < run.size(); ++k) run[k].psUser[0] ^= std::uint32_t(k << 8);
        PM4ResourceScanner main(arena.memory, true);
        std::vector<std::vector<PM4Range>> expected;
        for (const auto& draw : run) expected.push_back(main.scan(draw));
        PM4ResourceScanner fresh(arena.memory, true);
        fresh.useRecall = true;
        PM4Prescan prescan([&](std::uint64_t a, void* out, std::size_t n) { return arena.memory.read(a, out, n); }, 3, true);
        for (unsigned round = 0; round < 20; ++round) {
            prescan.start(run.data(), std::vector<PM4Prescan::Job>(run.size()), true);
            unsigned taken = 0;
            for (std::size_t k = 0; k < run.size(); ++k) {
                PM4ResourceScanner::Prepared prepared;
                if (prescan.take(k, prepared)) { fresh.adopt(std::move(prepared)); ++taken; }
                const bool recalled = fresh.recall(run[k]);
                if (recalled) assert(fresh.sameDraw(run[k])); // the next identical draw takes it as the last one
                const auto& ranges = recalled ? fresh.lastRanges() : fresh.scan(run[k]);
                assert(ranges.size() == expected[k].size());
                for (std::size_t r = 0; r < ranges.size(); ++r) assert(ranges[r].base == expected[k][r].base && ranges[r].size == expected[k][r].size);
            }
            prescan.finish();
            assert(taken <= run.size());
        }
        // A byte a prepared scan read changed before its draw is encoded: made again.
        prescan.start(run.data(), std::vector<PM4Prescan::Job>(run.size()), true);
        PM4ResourceScanner::Prepared first;
        while (!prescan.take(0, first) && prescan.scanned.load() == 0) {}
        prescan.finish();
        PM4ResourceScanner checking(arena.memory, true);
        if (first.ok) {
            checking.adopt(std::move(first));
            arena.put(vertexTable, 0x18000);
            assert(!checking.recall(run[0]));
            arena.put(vertexTable, 0x10e00);
        }
    }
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
    // A vertex program's table: rebuilt from the user SGPRs given, never from
    // the pixel lane's loads (the last scan's ps reads nothing here).
    {
        std::uint32_t vsUser[16] = {};
        vsUser[12] = 0x13800;
        assert(reused.vertexScalarTable(skipped, 3, table, vsUser, 14));
        assert(table[0] == 0x13800 && table[1] == 0 && table[2] == 0xabcd1234);
        reused.scan(d); // Its pixel lane reads quadPS + 8: not part of a vertex table.
        assert(!reused.vertexScalarTable(sites, 7, table, vsUser, 0) || (table[3] == 0 && table[4] == 0));
        vsUser[12] = 0;
        assert(!reused.vertexScalarTable(skipped, 3, table, vsUser, 14) && table[2] == 0);
    }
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
