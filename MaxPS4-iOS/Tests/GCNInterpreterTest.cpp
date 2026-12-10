#include "../Native/GCNInterpreter.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace maxps4::gpu;
using gcn_detail::f32; using gcn_detail::u32;
namespace {
// A flat guest window at [0x10000, 0x20000).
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
    void put(std::uint64_t a, std::uint32_t value) { std::memcpy(bytes.data() + (a - start), &value, 4); }
    void put16(std::uint64_t a, std::uint16_t value) { std::memcpy(bytes.data() + (a - start), &value, 2); }
    void code(std::uint64_t a, std::initializer_list<std::uint32_t> words) { for (auto w : words) { put(a, w); a += 4; } }
};
bool near(float a, float b) { return std::fabs(a - b) < 1e-5f; }
}
int main() {
    for (const bool bulk : {true, false}) {
        Arena arena;
        for (unsigned k = 0; k < 128; ++k) arena.put(Arena::start + k * 4, 0xbf800000); // s_nop
        arena.put(Arena::start + 128 * 4, 0xbf810000); // s_endpgm
        unsigned calls = 0;
        GCNMemory observed{[&](std::uint64_t address, void* destination, std::size_t bytes) {
            ++calls;
            return (bulk || bytes == 4) && arena.memory.read(address, destination, bytes);
        }, {}};
        GCNWave wave(observed, 1);
        assert(wave.run(Arena::start));
        assert(calls == 129 * (bulk ? 1u : 4u));
    }
    {
        const std::uint32_t end = 0xbf810000;
        GCNMemory edge{[&](std::uint64_t address, void* destination, std::size_t bytes) {
            if (address != 0x10000 || bytes != 4) return false;
            std::memcpy(destination, &end, 4); return true;
        }, {}};
        GCNWave wave(edge, 1);
        assert(wave.run(0x10000));
    }
    std::puts("PASS GCN fetch: 129 instruction windows use 129 reads, bulk refusal and mapping-edge fallback preserved");
    // 1. shadPS4's embedded full-screen VS, one lane per vertex id.
    {
        Arena arena;
        arena.code(0x10000, {0xbeeb03ff, 7, 0x36020081, 0x34020281, 0x360000c2, 0x4a0202c1, 0x4a0000c1, 0x7e020b01,
                             0x7e000b00, 0x7e040280, 0x7e0602f2, 0xf80008cf, 0x03020001, 0xf800020f, 0x03030303, 0xbf810000});
        GCNWave wave(arena.memory, 3);
        for (unsigned lane = 0; lane < 3; ++lane) wave.v(0, lane) = lane;
        assert(wave.run(0x10000));
        assert(wave.exports.size() == 2 && wave.exports[0].target == 12 && wave.exports[0].done && wave.exports[1].target == 32);
        const float x[] = {-1, 1, -1}, y[] = {-1, -1, 1};
        for (unsigned lane = 0; lane < 3; ++lane) {
            assert(f32(wave.exports[0].value[0][lane]) == x[lane] && f32(wave.exports[0].value[1][lane]) == y[lane]);
            assert(f32(wave.exports[0].value[2][lane]) == 0 && f32(wave.exports[0].value[3][lane]) == 1);
            assert(f32(wave.exports[1].value[0][lane]) == 1);
        }
        // The last v_add_i32 (-1 + (vid & ~1)) carries out only where vid & ~1 is nonzero.
        assert(wave.vccMask() == 0x4);
    }
    // 2. A pixel quad: interpolation, constant buffer, bilinear RGB565 sample,
    //    quad derivative, VCC branch, WQM helper lane and compressed export.
    {
        Arena arena;
        arena.code(0x10000, {
            0xbe94047e,             // s_mov_b64 s[20:21], exec
            0xbefe0a7e,             // s_wqm_b64 exec, exec
            0xc2080d00,             // s_buffer_load_dword s16, s[12:15], 0x0
            0xc8080000, 0xc8090001, // v_interp_p1/p2_f32 v2, attr0.x
            0xc80c0100, 0xc80d0101, // v_interp_p1/p2_f32 v3, attr0.y
            0xbf8c007f,             // s_waitcnt lgkmcnt(0)
            0xf0800f00, 0x00400402, // image_sample v[4:7], v2, s[0:7], s[8:11] dmask:0xf
            0xbf8c1f70,             // s_waitcnt vmcnt(0)
            0x10080810,             // v_mul_f32 v4, s16, v4
            0xd8d48055, 0x08000002, // ds_swizzle_b32 v8, v2 (quad lane 1)
            0xd8d48000, 0x09000002, // ds_swizzle_b32 v9, v2 (quad lane 0)
            0x08101308,             // v_sub_f32 v8, v8, v9: ddx(u)
            0x7c0204f0,             // v_cmp_lt_f32 vcc, 0.5, v2
            0xbf860001,             // s_cbranch_vccz +1
            0x7e0e0280,             // v_mov_b32 v7, 0 (skipped)
            0xbefe0414,             // s_mov_b64 exec, s[20:21]
            0x5e000b04, 0x5e020f06, // v_cvt_pkrtz_f16_f32 v0, v4, v5 / v1, v6, v7
            0xf8000011, 0x08080808, // exp mrt1, v8
            0xf8001c0f, 0x00000100, // exp mrt0, v0, v1, v0, v0 compr done vm
            0xbf810000});
        // 4x2 RGB565 texture (red, green, blue, white per row), linear at 0x12000.
        const std::uint16_t texels[] = {0xf800, 0x07e0, 0x001f, 0xffff};
        for (unsigned row = 0; row < 2; ++row) for (unsigned x = 0; x < 4; ++x) arena.put16(0x12000 + 2 * (row * 4 + x), texels[x]);
        arena.put(0x13000, u32(2.0f));
        GCNWave wave(arena.memory, 4);
        GCNImageCache images; // texels come from one copy of the surface
        wave.images = &images;
        const std::uint32_t tsharp[8] = {0x120, 0x01000000, 0x4003, 0x9080032e, 0x6000, 0, 0, 0};
        const std::uint32_t ssharp[4] = {0x12, 0, 0x500000, 0};
        // As Sonic Mania's constant buffers: STRIDE 16, one record (16 bytes).
        const std::uint32_t vsharp[4] = {0x13000, 16u << 16, 1, 0};
        for (unsigned n = 0; n < 8; ++n) wave.s[n] = tsharp[n];
        for (unsigned n = 0; n < 4; ++n) { wave.s[8 + n] = ssharp[n]; wave.s[12 + n] = vsharp[n]; }
        wave.setExec(0x7); // lane 3 is a helper lane
        const float i[] = {0, 0.25f, 0, 0.25f};
        for (unsigned lane = 0; lane < 4; ++lane) { wave.v(0, lane) = u32(i[lane]); wave.v(1, lane) = 0; }
        wave.attribute = [](unsigned attr, unsigned chan) {
            assert(attr == 0);
            return chan == 0 ? GCNAttributePlane{0.25f, 0.5f, 0} : GCNAttributePlane{0.5f, 0, 0};
        };
        if (!wave.run(0x10000)) { std::printf("%s\n", wave.error.c_str()); assert(false); }
        assert(wave.exports.size() == 2 && wave.exports[1].compressed && wave.exports[1].done);
        assert(images.size() == 1 && images.begin()->first == 0x12000 && images.begin()->second.size() == 4 * 2 * 2);
        assert(wave.exports[1].mask == 0x7 && wave.exports[0].mask == 0x7 && wave.exec() == 0x7);
        for (unsigned lane = 0; lane < 4; ++lane) assert(near(f32(wave.exports[0].value[0][lane]), 0.125f));
        // u = 0.25: halfway between red and green, red doubled to 1.0; u = 0.375: green.
        assert(wave.exports[1].value[0][0] == 0x38003c00 && wave.exports[1].value[1][0] == 0x3c000000);
        assert(wave.exports[1].value[0][1] == 0x3c000000 && wave.exports[1].value[1][1] == 0x3c000000);
        assert(gcn_detail::f16(0x3800) == 0.5f && gcn_detail::f16Rtz(0.5f) == 0x3800 && gcn_detail::f16Rtz(1e6f) == 0x7bff);
        // The same texels Thin_1dThin (tile mode 13) at 0x14000, in their 8x8
        // tile's Morton order: the same exports.
        for (unsigned row = 0; row < 2; ++row) for (unsigned x = 0; x < 4; ++x)
            arena.put16(0x14000 + std::uint32_t(gcnElementOffset(13, x, row, 4, 2)), texels[x]);
        GCNWave micro(arena.memory, 4);
        GCNImageCache microImages;
        micro.images = &microImages;
        for (unsigned n = 0; n < 8; ++n) micro.s[n] = tsharp[n];
        for (unsigned n = 0; n < 4; ++n) { micro.s[8 + n] = ssharp[n]; micro.s[12 + n] = vsharp[n]; }
        micro.s[0] = 0x140; micro.s[3] = 0x90d0032e;
        micro.setExec(0x7);
        for (unsigned lane = 0; lane < 4; ++lane) { micro.v(0, lane) = u32(i[lane]); micro.v(1, lane) = 0; }
        micro.attribute = wave.attribute;
        if (!micro.run(0x10000)) { std::printf("%s\n", micro.error.c_str()); assert(false); }
        assert(microImages.size() == 1 && microImages.begin()->second.size() == 64 * 2); // one padded tile
        for (unsigned lane = 0; lane < 3; ++lane) for (unsigned c = 0; c < 2; ++c)
            assert(micro.exports[1].value[c][lane] == wave.exports[1].value[c][lane]);
        // The software renderer reads a 2D (macro) tiled texture through its layout, and what it drew
        // itself (or a depth tiling) linearly.
        GCNMemory macro = arena.memory;
        std::unordered_set<std::uint64_t> drawn;
        macro.read = [&](std::uint64_t a, void* out, std::size_t n) {
            if (a < 0x15000) return arena.memory.read(a, out, n);
            std::vector<std::uint8_t> surface(std::size_t(gcnSurfaceBytes(14, 4, 2, 2)) + n, 0);
            for (unsigned row = 0; row < 2; ++row) for (unsigned x = 0; x < 4; ++x)
                std::memcpy(surface.data() + (drawn.empty() ? gcnElementOffset(14, x, row, 4, 2) : (row * 4 + x) * 2), &texels[x], 2);
            if (a - 0x15000 + n > surface.size()) return false;
            std::memcpy(out, surface.data() + (a - 0x15000), n);
            return true;
        };
        for (const unsigned pass : {0u, 1u, 2u}) {
            if (pass) drawn.insert(pass == 1 ? 0x15000 : 1);
            GCNWave reader(macro, 4);
            reader.linearImages = &drawn;
            for (unsigned n = 0; n < 8; ++n) reader.s[n] = tsharp[n];
            for (unsigned n = 0; n < 4; ++n) { reader.s[8 + n] = ssharp[n]; reader.s[12 + n] = vsharp[n]; }
            reader.s[0] = 0x150; reader.s[3] = pass == 2 ? 0x9000032e : 0x90e0032e;
            if (pass == 2) drawn.erase(0x15000);
            reader.setExec(0x7);
            for (unsigned lane = 0; lane < 4; ++lane) { reader.v(0, lane) = u32(i[lane]); reader.v(1, lane) = 0; }
            reader.attribute = wave.attribute;
            if (!reader.run(0x10000)) { std::printf("%s\n", reader.error.c_str()); assert(false); }
            for (unsigned lane = 0; lane < 3; ++lane) for (unsigned c = 0; c < 2; ++c)
                assert(reader.exports[1].value[c][lane] == wave.exports[1].value[c][lane]);
        }
        // A 2D (macro) tiled texture is refused otherwise, not read as linear.
        arena.put(0x12000 - 0x2000, 0); // unrelated write keeps the arena in use
        GCNWave tiled(arena.memory, 4);
        for (unsigned n = 0; n < 8; ++n) tiled.s[n] = tsharp[n];
        for (unsigned n = 0; n < 4; ++n) { tiled.s[8 + n] = ssharp[n]; tiled.s[12 + n] = vsharp[n]; }
        tiled.s[3] = 0x90e0032e;
        tiled.attribute = wave.attribute;
        assert(!tiled.run(0x10000) && tiled.error.find("tiled image (tile mode 14)") == 0);
    }
    // 2b. image_sample_d: the four 2D derivatives come before the coordinates
    //     (v2..v5 derivatives, v6..v7 coordinates); they are not coordinates.
    {
        Arena arena;
        arena.code(0x10000, {
            0xf0880f00, 0x00400802, // image_sample_d v[8:11], v[2:7], s[0:7], s[8:11] dmask:0xf
            0xf800180f, 0x0b0a0908, // exp mrt0, v8, v9, v10, v11 done vm
            0xbf810000});
        const std::uint16_t texels[] = {0xf800, 0x07e0, 0x001f, 0xffff}; // red, green, blue, white
        for (unsigned row = 0; row < 2; ++row) for (unsigned x = 0; x < 4; ++x) arena.put16(0x12000 + 2 * (row * 4 + x), texels[x]);
        const std::uint32_t tsharp[8] = {0x120, 0x01000000, 0x4003, 0x9080032e, 0x6000, 0, 0, 0};
        const std::uint32_t ssharp[4] = {0x12, 0, 0x500000, 0};
        GCNWave wave(arena.memory, 1);
        for (unsigned n = 0; n < 8; ++n) wave.s[n] = tsharp[n];
        for (unsigned n = 0; n < 4; ++n) wave.s[8 + n] = ssharp[n];
        const float address[] = {0.875f, 0.25f, 0, 0, 0.375f, 0.25f}; // white's centre as derivatives, green's as coordinates
        for (unsigned n = 0; n < 6; ++n) wave.v(2 + n, 0) = u32(address[n]);
        if (!wave.run(0x10000)) { std::printf("%s\n", wave.error.c_str()); assert(false); }
        assert(wave.exports.size() == 1 && wave.exports[0].target == 0);
        assert(near(f32(wave.exports[0].value[0][0]), 0) && near(f32(wave.exports[0].value[1][0]), 1) &&
               near(f32(wave.exports[0].value[2][0]), 0));
    }
    // 3. A VS calling a fetch shader (s_swappc/s_setpc), a scalar loop and VOP3.
    {
        Arena arena;
        arena.code(0x10400, {
            0xbe802100,             // s_swappc_b64 s[0:1], s[0:1]
            0xbe840380,             // s_mov_b32 s4, 0
            0x80048304,             // s_add_u32 s4, s4, 3
            0xbf0a8904,             // s_cmp_lt_u32 s4, 9
            0xbf85fffd,             // s_cbranch_scc1 -3
            0x7e100c04,             // v_cvt_f32_u32 v8, s4
            0xd2820009, 0x04161104, // v_mad_f32 v9, v4, v8, v5
            0xf80008cf, 0x07060504, // exp pos0, v4, v5, v6, v7 done
            0xf800020f, 0x09090909, // exp param0, v9, v9, v9, v9
            0xbf810000});
        arena.code(0x10600, {
            0xc0840300,             // s_load_dwordx4 s[8:11], s[2:3], 0x0
            0xbf8c007f,             // s_waitcnt lgkmcnt(0)
            0xe00c2000, 0x80020400, // buffer_load_format_xyzw v[4:7], v0, s[8:11], 0 idxen
            0xbf8c1f70,             // s_waitcnt vmcnt(0)
            0xbe802000});           // s_setpc_b64 s[0:1]
        arena.code(0x10800, {0x10900, 16u << 16, 3, 0x77fac}); // V#: stride 16, 3 records, float xyzw
        const float vertices[3][4] = {{1, 2, 0, 1}, {3, 4, 0, 1}, {5, 6, 0, 1}};
        for (unsigned n = 0; n < 3; ++n) for (unsigned c = 0; c < 4; ++c) arena.put(0x10900 + 16 * n + 4 * c, u32(vertices[n][c]));
        GCNCodeCache cache;
        GCNWave wave(arena.memory, 4, &cache);
        wave.s[0] = 0x10600; wave.s[2] = 0x10800;
        for (unsigned lane = 0; lane < 4; ++lane) wave.v(0, lane) = lane; // lane 3 is out of range
        if (!wave.run(0x10400)) { std::printf("%s\n", wave.error.c_str()); assert(false); }
        assert(wave.s[4] == 9 && !cache.empty());
        for (unsigned lane = 0; lane < 3; ++lane) {
            for (unsigned c = 0; c < 4; ++c) assert(f32(wave.exports[0].value[c][lane]) == vertices[lane][c]);
            assert(f32(wave.exports[1].value[0][lane]) == vertices[lane][0] * 9 + vertices[lane][1]);
        }
        for (unsigned c = 0; c < 4; ++c) assert(wave.exports[0].value[c][3] == 0);
        // Packed formats: 2_10_10_10 snorm (normals) and 10_11_11 float, x in the low bits.
        arena.code(0x10a00, {
            0xc0840300,             // s_load_dwordx4 s[8:11], s[2:3], 0x0
            0xbf8c007f,             // s_waitcnt lgkmcnt(0)
            0xe00c2000, 0x80020400, // buffer_load_format_xyzw v[4:7], v0, s[8:11], 0 idxen
            0xbf8c1f70,             // s_waitcnt vmcnt(0)
            0xf80008cf, 0x07060504, // exp pos0, v4, v5, v6, v7 done
            0xbf810000});
        arena.code(0x10b00, {0x10b40, 4u << 16, 1, 0x49fac});        // dfmt 9, nfmt 1 (snorm)
        arena.code(0x10b20, {0x10b44, 4u << 16, 1, 0x37fac});        // dfmt 6, nfmt 7 (float)
        arena.put(0x10b40, 0x1ffu | 0x200u << 10 | 1u << 30);         // +511, -512, 0, 1
        arena.put(0x10b44, 0x3c0u | 0x380u << 11 | 0x200u << 22);     // 1.0, 0.5, 2.0
        GCNWave normal(arena.memory, 1, &cache);
        normal.s[2] = 0x10b00;
        if (!normal.run(0x10a00)) { std::printf("%s\n", normal.error.c_str()); assert(false); }
        assert(f32(normal.exports[0].value[0][0]) == 1 && f32(normal.exports[0].value[1][0]) == -1 &&
               f32(normal.exports[0].value[2][0]) == 0 && f32(normal.exports[0].value[3][0]) == 1);
        GCNWave small(arena.memory, 1, &cache);
        small.s[2] = 0x10b20;
        if (!small.run(0x10a00)) { std::printf("%s\n", small.error.c_str()); assert(false); }
        assert(f32(small.exports[0].value[0][0]) == 1 && f32(small.exports[0].value[1][0]) == 0.5f &&
               f32(small.exports[0].value[2][0]) == 2 && small.exports[0].value[3][0] == 0);
        // A format the interpreter lacks (10_10_10_2) ends a run, unless lenient
        // (resource scans): skipped, the run goes on to the export.
        arena.code(0x10b80, {0x10b40, 4u << 16, 1, 0x47fac});        // dfmt 8
        GCNWave strict(arena.memory, 1, &cache);
        strict.s[2] = 0x10b80;
        assert(!strict.run(0x10a00) && strict.error.find("buffer data format 8") == 0);
        GCNWave lenient(arena.memory, 1, &cache);
        lenient.lenient = true; lenient.s[2] = 0x10b80;
        assert(lenient.run(0x10a00) && lenient.skipped == 1 && lenient.exports.size() == 1);
        assert(lenient.error.find("ignoré x1 : buffer data format 8") == 0);
        // Unmapped code fails with a message instead of running garbage.
        GCNWave lost(arena.memory, 1);
        assert(!lost.run(0x30000) && lost.error == "unreadable code");
    }
    { // The legacy, packing and 64-bit shift operations (Sleeping Dogs' title screen uses v_mac_legacy_f32).
        Arena arena;
        struct Case { unsigned op; std::uint32_t a, b, c, old, result, high; };
        const std::uint32_t inf = u32(INFINITY), nan = 0x7fc00000;
        const Case cases[] = {
            {262, u32(2.0f), u32(3.0f), 0, u32(1.0f), u32(7.0f), 0}, {262, 0, inf, 0, u32(5.0f), u32(5.0f), 0}, // 0 * anything is 0
            {269, u32(1.0f), u32(2.0f), 0, 0, u32(1.0f), 0}, {269, nan, u32(2.0f), 0, 0, u32(2.0f), 0},
            {270, u32(1.0f), u32(2.0f), 0, 0, u32(2.0f), 0}, {270, nan, u32(2.0f), 0, 0, u32(2.0f), 0},
            {300, u32(300.0f), 1, 0, 0x11223344, 0x1122ff44, 0}, {350, u32(7.6f), 2, 0x11223344, 0, 0x11083344, 0},
            {301, u32(-1.0f), u32(0.5f), 0, 0, 0x8001u | 0x4000u << 16, 0}, {302, u32(2.0f), u32(-1.0f), 0, 0, 0xffff, 0},
            {304, 70000, 5, 0, 0, 0x5ffff, 0}, {305, 0xfffe0000, 40000, 0, 0, 0x7fff8000, 0},
            {333, 0x01ff0203, 0x03ff0204, 0x01, 0, 0x02ff0204, 0},
            {353, 0x80000001, 4, 0, 0, 0x10, 0x28}, {354, 0x80000001, 1, 0, 0, 0x40000000, 1}, {355, 1, 33, 0, 0, 1, 0}};
        for (const Case& c : cases) {
            // v4 = op(v0, v2, v3); v1 is the high half of v0 where it is 64-bit.
            arena.code(0x10000, {0x34u << 26 | c.op << 17 | 4, 256u | 258u << 9 | 259u << 18, 0xbf810000});
            GCNWave wave(arena.memory, 2);
            wave.setExec(1);
            for (unsigned lane = 0; lane < 2; ++lane) {
                wave.v(0, lane) = c.a; wave.v(1, lane) = 2; wave.v(2, lane) = c.b; wave.v(3, lane) = c.c; wave.v(4, lane) = c.old; wave.v(5, lane) = 0;
            }
            if (!wave.run(0x10000)) { std::printf("%s\n", wave.error.c_str()); assert(false); }
            if (wave.v(4, 0) != c.result || wave.v(5, 0) != c.high) std::printf("op %u: %08x %08x\n", c.op, wave.v(4, 0), wave.v(5, 0));
            assert(wave.v(4, 0) == c.result && wave.v(5, 0) == c.high && wave.v(4, 1) == c.old);
        }
    }
    std::puts("PASS GCN interpreter: embedded VS, quad PS (interp, sample, swizzle, WQM, branch, compressed export), fetch-shader VS, packed vertex formats");
}
