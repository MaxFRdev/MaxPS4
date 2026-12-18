#include "../Native/PM4SoftwareRenderer.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace maxps4::gpu;
using gcn_detail::u32;
namespace {
struct Arena {
    static constexpr std::uint64_t start = 0x10000;
    std::vector<std::uint8_t> bytes = std::vector<std::uint8_t>(0x10000, 0);
    GCNMemory memory{
        [this](std::uint64_t a, void* d, std::size_t n) {
            if (a < start || a - start > bytes.size() || n > bytes.size() - (a - start)) return false;
            std::memcpy(d, bytes.data() + (a - start), n); return true; },
        [this](std::uint64_t a, const void* d, std::size_t n) {
            if (a < start || a - start > bytes.size() || n > bytes.size() - (a - start)) return false;
            std::memcpy(bytes.data() + (a - start), d, n); return true; }};
    void code(std::uint64_t a, std::initializer_list<std::uint32_t> words) {
        for (auto w : words) { std::memcpy(bytes.data() + (a - start), &w, 4); a += 4; }
    }
    std::uint8_t* at(std::uint64_t a) { return bytes.data() + (a - start); }
};
struct Stream {
    std::vector<std::uint32_t> words;
    void set(std::uint8_t opcode, std::uint32_t offset, std::initializer_list<std::uint32_t> values) {
        words.push_back(0xc0000000U | (std::uint32_t(values.size()) << 16) | (std::uint32_t(opcode) << 8));
        words.push_back(offset);
        words.insert(words.end(), values);
    }
    void context(std::uint32_t offset, std::initializer_list<std::uint32_t> v) { set(0x69, offset, v); }
    void shader(std::uint32_t offset, std::initializer_list<std::uint32_t> v) { set(0x76, offset, v); }
    void drawAuto(std::uint32_t count) { words.insert(words.end(), {0xc0012d00U, count, 2}); }
};
}
int main() {
    Arena arena;
    constexpr std::uint64_t vs = 0x10000, ps = 0x10100, target = 0x11000;
    arena.code(vs, {0xbeeb03ff, 7, 0x36020081, 0x34020281, 0x360000c2, 0x4a0202c1, 0x4a0000c1, 0x7e020b01,
                    0x7e000b00, 0x7e040280, 0x7e0602f2, 0xf80008cf, 0x03020001, 0xf800020f, 0x03030303, 0xbf810000});
    arena.code(ps, {
        0xc80c0000, 0xc80d0001, // v_interp_p1/p2_f32 v3, attr0.x (= 1.0)
        0x100804ff, 0x3d800000, // v_mul_f32 v4, 0.0625, v2 (pos_x / 16)
        0x7e0a0280,             // v_mov_b32 v5, 0
        0xf800180f, 0x03050504, // exp mrt0, v4, v5, v5, v3 done vm
        0xbf810000});
    Stream s;
    s.shader(0x48, {std::uint32_t(vs >> 8), 0, 0, 0});   // VS program, no user SGPRs
    s.shader(0x08, {std::uint32_t(ps >> 8), 0, 0, 0});   // PS program
    s.context(0x318, {std::uint32_t(target >> 8), 1, 1, 0, (0xaU << 2) | (1U << 11), 0}); // 16x8 BGRA8
    s.context(0x8e, {0xf});
    s.context(0x10f, {u32(8), u32(8), u32(-4), u32(4), u32(0.5f), u32(0.5f)});
    s.context(0x206, {0x43f});
    s.context(0x0c, {0, 16 | (8U << 16)});
    s.context(0x191, {0});                              // PS attribute 0 = VS parameter 0
    s.context(0x1b3, {0x102, 0x102});                   // PERSP_CENTER, POS_X: v0, v1 = i, j; v2 = x
    s.set(0x79, 0x242, {0x11});                         // rect list
    s.drawAuto(3);
    PM4SoftwareRenderer renderer(arena.memory);
    renderer.execute(s.words.data(), s.words.size());
    if (!renderer.stats.error.empty()) std::printf("%s\n", renderer.stats.error.c_str());
    assert(renderer.stats.draws == 1 && renderer.stats.rendered == 1 && renderer.stats.failed == 0);
    for (unsigned y = 0; y < 8; ++y) for (unsigned x = 0; x < 16; ++x) {
        const std::uint8_t* p = arena.at(target + (y * 16 + x) * 4);
        const auto red = std::uint8_t(std::lround((float(x) + 0.5f) / 16 * 255));
        assert(p[0] == 0 && p[1] == 0 && p[2] == red && p[3] == 255); // B, G, R, A
    }
    // A narrower screen scissor leaves the other columns alone; every pixel is
    // written once, so the shared rectangle diagonal is not drawn twice.
    std::memset(arena.at(target), 0x11, 16 * 8 * 4);
    Stream narrow;
    narrow.context(0x0d, {4 | (8U << 16)});
    narrow.drawAuto(3);
    renderer.execute(narrow.words.data(), narrow.words.size());
    assert(renderer.stats.rendered == 2);
    for (unsigned y = 0; y < 8; ++y) for (unsigned x = 0; x < 16; ++x)
        assert((arena.at(target + (y * 16 + x) * 4)[3] == 255) == (x < 4));
    // The same pixels must be produced through INDEX_BASE + DRAW_INDEX_OFFSET_2.
    const std::uint16_t indices[] = {0xffff, 0, 1, 2};
    std::memcpy(arena.at(0x10800), indices, sizeof(indices));
    std::memset(arena.at(target), 0, 16 * 8 * 4);
    Stream offset;
    offset.context(0x0d, {16 | (8U << 16)});
    offset.words.insert(offset.words.end(), {0xc0012600, 0x10800, 0, 0xc0033500, 3, 1, 3, 0});
    renderer.execute(offset.words.data(), offset.words.size());
    assert(renderer.stats.rendered == 3 && renderer.stats.failed == 0);
    for (unsigned y = 0; y < 8; ++y) for (unsigned x = 0; x < 16; ++x) {
        const auto* p = arena.at(target + (y * 16 + x) * 4);
        const auto red = std::uint8_t(std::lround((float(x) + 0.5f) / 16 * 255));
        assert(p[0] == 0 && p[1] == 0 && p[2] == red && p[3] == 255);
    }
    // Target mask 0 skips the draw; an unsupported primitive is reported.
    Stream masked;
    masked.context(0x8e, {0});
    masked.drawAuto(3);
    masked.context(0x8e, {0xf});
    masked.set(0x79, 0x242, {0x1}); // points
    masked.drawAuto(3);
    renderer.execute(masked.words.data(), masked.words.size());
    assert(renderer.stats.draws == 5 && renderer.stats.skipped == 1 && renderer.stats.failed == 1);
    assert(renderer.stats.error == "primitive type 1");
    // A 16_16_16_16 FLOAT target: the program's values, not clamped bytes.
    const float columns[16] = {0.5f, 1.5f, 2.5f, 3.5f, 4.5f, 5.5f, 6.5f, 7.5f, 8.5f, 9.5f, 10.5f, 11.5f, 12.5f, 13.5f, 14.5f, 15.5f};
    auto half = [&](std::uint64_t a) { std::uint16_t h; std::memcpy(&h, arena.at(a), 2); return gcn_detail::f16(h); };
    Stream hdr;
    hdr.context(0x31c, {(0xcU << 2) | (7U << 8)});
    hdr.set(0x79, 0x242, {0x11});
    hdr.drawAuto(3);
    renderer.execute(hdr.words.data(), hdr.words.size());
    assert(renderer.stats.rendered == 4 && renderer.stats.failed == 1);
    for (unsigned y = 0; y < 8; ++y) for (unsigned x = 0; x < 16; ++x) {
        const std::uint64_t at = target + (y * 16 + x) * 8;
        assert(half(at) == columns[x] / 16 && half(at + 2) == 0 && half(at + 6) == 1);
    }
    // Depth: the rectangle is at 0.5. Z LESS against 0.25 (rejected) and 0.75 (drawn, then written).
    constexpr std::uint64_t depth = 0x12000;
    for (unsigned k = 0; k < 16 * 8; ++k) { const float z = k % 16 < 8 ? 0.25f : 0.75f; std::memcpy(arena.at(depth + k * 4), &z, 4); }
    std::memset(arena.at(target), 0, 16 * 8 * 4);
    Stream z;
    z.context(0x31c, {(0xaU << 2) | (1U << 11)});
    z.context(0x10, {3}); z.context(0x12, {std::uint32_t(depth >> 8), 0, std::uint32_t(depth >> 8), 0, 1});
    z.context(0x200, {2 | 4 | (1U << 4)});
    z.drawAuto(3);
    renderer.execute(z.words.data(), z.words.size());
    assert(renderer.stats.rendered == 5 && renderer.stats.failed == 1);
    for (unsigned k = 0; k < 16 * 8; ++k) {
        float now; std::memcpy(&now, arena.at(depth + k * 4), 4);
        const bool drawn = k % 16 >= 8;
        assert(now == (drawn ? 0.5f : 0.25f) && (arena.at(target + k * 4)[3] == 255) == drawn);
    }
    // Formats: a pixel written then read back, within the format's precision.
    struct Case { unsigned format, number, swap, bytes; float precision; };
    for (const Case& c : {Case{1, 0, 0, 1, 0.003f}, {2, 7, 0, 2, 0.001f}, {2, 0, 0, 2, 0.0001f}, {3, 0, 0, 2, 0.003f}, {4, 7, 0, 4, 0},
                          {5, 7, 0, 4, 0.001f}, {5, 1, 0, 4, 0.0001f}, {6, 7, 0, 4, 0.02f}, {9, 0, 0, 4, 0.17f}, {9, 0, 1, 4, 0.17f},
                          {10, 0, 0, 4, 0.003f}, {10, 0, 1, 4, 0.003f}, {10, 1, 0, 4, 0.005f}, {10, 6, 1, 4, 0.005f}, {11, 7, 0, 8, 0},
                          {12, 7, 0, 8, 0.001f}, {12, 0, 0, 8, 0.0001f}, {14, 7, 0, 16, 0}}) {
        const auto format = PM4SurfaceFormat::make(c.format, c.number, c.swap);
        assert(format.bytes == c.bytes);
        const float in[4] = {0.8f, 0.3f, 0.55f, 0.7f};
        const std::uint32_t none[4] = {};
        std::uint8_t pixel[16] = {};
        float out[4];
        std::uint32_t raw[4];
        format.store(pixel, in, none, 15);
        format.load(pixel, out, raw);
        for (unsigned k = 0; k < format.channels; ++k) assert(std::fabs(out[k] - in[k]) <= c.precision);
        const float other[4] = {};
        format.store(pixel, other, none, 14); // red is masked
        format.load(pixel, out, raw);
        assert(std::fabs(out[0] - in[0]) <= c.precision && (format.channels < 2 || out[1] == 0));
    }
    {
        const std::uint32_t bits[4] = {0x80000001U, 7, 0, 0}; // raw bits in an integer target
        const float none[4] = {};
        std::uint8_t pixel[16] = {};
        float c[4];
        std::uint32_t raw[4];
        const auto format = PM4SurfaceFormat::make(11, 4, 0);
        format.store(pixel, none, bits, 15); format.load(pixel, c, raw);
        assert(raw[0] == bits[0] && raw[1] == 7);
    }
    { // Every 16-bit float comes back as it was; large ones become infinite.
        const auto format = PM4SurfaceFormat::make(2, 7, 0);
        for (unsigned h = 0; h < 0x10000; ++h) {
            const std::uint8_t in[2] = {std::uint8_t(h), std::uint8_t(h >> 8)};
            std::uint8_t out[2] = {};
            float c[4];
            std::uint32_t raw[4];
            format.load(in, c, raw);
            format.store(out, c, raw, 1);
            assert(std::isnan(c[0]) || (in[0] == out[0] && in[1] == out[1]));
        }
        const float large[4] = {1e9f};
        std::uint8_t out[2];
        format.store(out, large, nullptr, 1);
        assert(out[0] == 0 && out[1] == 0x7c);
    }
    assert(!PM4SurfaceFormat::make(6, 0, 0).bytes && !PM4SurfaceFormat::make(8, 0, 0).bytes && !PM4SurfaceFormat::make(12, 7, 1).bytes);
    // Two targets at once: the program only exports MRT0, so MRT1 keeps its bytes.
    std::memset(arena.at(0x13000), 0x22, 16 * 8 * 4);
    Stream two;
    two.context(0x200, {0});
    two.context(0x8e, {0xff});
    two.context(0x318 + 15, {0x13000 >> 8, 1, 1, 0, 0xaU << 2, 0});
    two.drawAuto(3);
    two.context(0x31c, {8U << 2}); // an unknown format, counted by its name
    two.drawAuto(3);
    renderer.execute(two.words.data(), two.words.size());
    assert(renderer.stats.rendered == 6 && renderer.stats.failed == 2 && arena.at(0x13000)[0] == 0x22);
    assert(renderer.stats.failureReport().find("colour target format 8 number 0 swap 0 ×1") != std::string::npos);
    { // A target large enough for several threads: each pixel once, in its place.
        Arena large;
        constexpr std::uint64_t big = 0x20000;
        large.bytes.resize((big - Arena::start) + 1024 * 512 * 4);
        std::memcpy(large.at(vs), arena.at(vs), 0x200);
        Stream wide;
        wide.words = s.words;
        wide.words.resize(wide.words.size() - 3); // without its draw
        wide.context(0x318, {std::uint32_t(big >> 8), 127, 8191, 0, (0xaU << 2) | (1U << 11), 0});
        wide.context(0x10f, {u32(512), u32(512), u32(-256), u32(256), u32(0.5f), u32(0.5f)});
        wide.context(0x0c, {0, 1024 | (512U << 16)});
        wide.drawAuto(3);
        PM4SoftwareRenderer threaded(large.memory);
        threaded.execute(wide.words.data(), wide.words.size());
        assert(threaded.stats.rendered == 1 && threaded.stats.failed == 0);
        for (unsigned y = 0; y < 512; ++y) for (unsigned x = 0; x < 1024; ++x) {
            const auto* p = large.at(big + (std::uint64_t(y) * 1024 + x) * 4);
            assert(p[2] == std::uint8_t(std::lround(std::min((float(x) + 0.5f) / 16, 1.0f) * 255)) && p[3] == 255);
        }
        large.code(ps, {0xffffffffU}); // not a program: one failure, not one a thread
        threaded.execute(wide.words.data(), wide.words.size());
        assert(threaded.stats.rendered == 1 && threaded.stats.failed == 1);
    }
    { // A line list: the rectangle's diagonal (vertices 1 and 2), one pixel
      // wide: a thin band of pixels, never culled.
        Arena l;
        std::memcpy(l.at(vs), arena.at(vs), 0x200);
        const std::uint16_t ends[] = {1, 2};
        std::memcpy(l.at(0x10800), ends, sizeof ends);
        Stream lines;
        lines.words = s.words;
        lines.words.resize(lines.words.size() - 3); // without its draw
        lines.context(0x205, {3});                  // cull front and back: lines stay
        lines.set(0x79, 0x242, {0x2});              // line list
        lines.words.insert(lines.words.end(), {0xc0012600, 0x10800, 0, 0xc0033500, 2, 0, 2, 0});
        PM4SoftwareRenderer renderer(l.memory);
        renderer.execute(lines.words.data(), lines.words.size());
        if (!renderer.stats.error.empty()) std::printf("%s\n", renderer.stats.error.c_str());
        assert(renderer.stats.rendered == 1 && renderer.stats.failed == 0);
        unsigned drawn = 0, columns = 0;
        for (unsigned x = 0; x < 16; ++x) {
            unsigned inColumn = 0;
            for (unsigned y = 0; y < 8; ++y) inColumn += l.at(target + (y * 16 + x) * 4)[3] == 255;
            drawn += inColumn; columns += inColumn > 0;
        }
        assert(columns >= 14 && drawn >= 14 && drawn <= 32);
    }
    { // A compute dispatch of two groups of 64x2 threads (two waves each): each
      // thread writes its index to LDS, waits at s_barrier, then stores the
      // index another wave wrote, (t + 64) % 128: only waves that take turns
      // at the barrier see it.
        Arena c;
        constexpr std::uint64_t cs = 0x10000, out = 0x12000;
        c.code(cs, {
            0x34040286,             // v_lshlrev_b32 v2, 6, v1
            0x4a040500,             // v_add_i32 v2, vcc, v0, v2      (t)
            0x34060482,             // v_lshlrev_b32 v3, 2, v2
            0xd8340000, 0x00000203, // ds_write_b32 v3, v2
            0xbf8c007f,             // s_waitcnt lgkmcnt(0)
            0xbf8a0000,             // s_barrier
            0x4a0804c0,             // v_add_i32 v4, vcc, 64, v2
            0x360808ff, 127,        // v_and_b32 v4, 127, v4
            0x34080882,             // v_lshlrev_b32 v4, 2, v4
            0xd8d80000, 0x05000004, // ds_read_b32 v5, v4
            0xbf8c007f,             // s_waitcnt lgkmcnt(0)
            0x8f058904,             // s_lshl_b32 s5, s4, 9          (group x * 512)
            0x4a060605,             // v_add_i32 v3, vcc, s5, v3
            0xe0701000, 0x80000503, // buffer_store_dword v5, v3, s[0:3], 0 offen
            0xbf810000});           // s_endpgm
        Stream d;
        d.shader(0x20c, {std::uint32_t(cs >> 8), 0});
        d.shader(0x207, {64, 2, 1});
        d.shader(0x213, {(4u << 1) | 0x80 | (1u << 15)}); // 4 user SGPRs (the V#), group id x in s4, 512 bytes of LDS
        d.shader(0x240, {std::uint32_t(out), 0, 1024, 0x24fac});
        d.words.insert(d.words.end(), {0xc0031500U, 2, 1, 1, 1}); // DISPATCH_DIRECT 2x1x1
        PM4SoftwareRenderer renderer(c.memory);
        renderer.execute(d.words.data(), d.words.size());
        if (!renderer.stats.error.empty()) std::printf("%s\n", renderer.stats.error.c_str());
        assert(renderer.stats.dispatches == 1 && renderer.stats.dispatchesRun == 1 && renderer.stats.failed == 0);
        for (unsigned t = 0; t < 256; ++t) {
            std::uint32_t value;
            std::memcpy(&value, c.at(out + 4 * t), 4);
            assert(value == (t % 128 + 64) % 128);
        }
    }
    { // image_store from a compute program to a 4x2 RGBA8 image whose T# has
      // MTYPE_L2 set (word 1 bit 6, as Sleeping Dogs' have): the base
      // address is 38 bits, the store lands at the image.
        Arena c;
        constexpr std::uint64_t cs = 0x10000, image = 0x13000;
        c.code(cs, {
            0x7e0402f2, 0x7e0602f2, 0x7e0802f2, 0x7e0a02f2, // v_mov_b32 v2-v5, 1.0
            0xf0201f00, 0x00000200,                         // image_store v[2:5], v[0:1], s[0:7] dmask:0xf unorm
            0xbf810000});                                   // s_endpgm
        Stream d;
        d.shader(0x20c, {std::uint32_t(cs >> 8), 0});
        d.shader(0x207, {4, 2, 1});
        d.shader(0x213, {8u << 1}); // 8 user SGPRs: the T#
        d.shader(0x240, {std::uint32_t(image >> 8), 0x40u | (10u << 20), 3u | (1u << 14), 0xfacu | (8u << 20) | (9u << 28),
                         3u << 13, 0, 0, 0});
        d.words.insert(d.words.end(), {0xc0031500U, 1, 1, 1, 1});
        PM4SoftwareRenderer renderer(c.memory);
        renderer.execute(d.words.data(), d.words.size());
        if (!renderer.stats.error.empty()) std::printf("%s\n", renderer.stats.error.c_str());
        assert(renderer.stats.dispatchesRun == 1 && renderer.stats.failed == 0);
        for (unsigned k = 0; k < 32; ++k) assert(*c.at(image + k) == 0xff);
    }
    std::puts("PASS PM4 software renderer: rect list, VS/PS programs, viewport, PS inputs, BGRA and float targets, depth, formats, scissor, skips, compute groups with LDS and barriers, image stores through a T# with MTYPE bits, line lists");
}
