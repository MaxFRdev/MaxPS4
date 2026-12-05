#pragma once
// Hand-assembled GCN programs and their guest memory, shared by the
// translator test (stage 1), its C++ harness (stage 2) and the Metal test.
#include "../Native/GCNInterpreter.hpp"
#include <cstring>
#include <functional>
#include <initializer_list>
#include <vector>

namespace gcn_test {
using namespace maxps4::gpu;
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
    Arena() = default;
    Arena(const Arena&) = delete;
    void put(std::uint64_t a, std::uint32_t value) { std::memcpy(bytes.data() + (a - start), &value, 4); }
    void put16(std::uint64_t a, std::uint16_t value) { std::memcpy(bytes.data() + (a - start), &value, 2); }
    void code(std::uint64_t a, std::initializer_list<std::uint32_t> words) { for (auto w : words) { put(a, w); a += 4; } }
};
inline std::uint32_t bits(float f) { std::uint32_t v; std::memcpy(&v, &f, 4); return v; }

// shadPS4's embedded full-screen VS (one lane per vertex id).
constexpr std::uint64_t embeddedVS = 0x10000;
inline void loadEmbeddedVS(Arena& arena) {
    arena.code(embeddedVS, {0xbeeb03ff, 7, 0x36020081, 0x34020281, 0x360000c2, 0x4a0202c1, 0x4a0000c1, 0x7e020b01,
                            0x7e000b00, 0x7e040280, 0x7e0602f2, 0xf80008cf, 0x03020001, 0xf800020f, 0x03030303, 0xbf810000});
}

// A pixel quad program: interpolation, strided constant buffer, bilinear
// RGB565 sample, quad derivative, VCC branch, WQM and compressed export.
constexpr std::uint64_t quadPS = 0x10400;
inline const std::uint32_t quadSgprs[16] = {
    0x120, 0x01000000, 0x4003, 0x9080032e, 0x6000, 0, 0, 0, // T#: 4x2 RGB565, linear
    0x12, 0, 0x500000, 0,                                   // S#: clamp, bilinear
    0x13000, 16u << 16, 1, 0};                              // V#: stride 16, 1 record
inline const float quadI[4] = {0, 0.25f, 0, 0.25f};
inline const GCNAttributePlane quadPlanes[2] = {{0.25f, 0.5f, 0}, {0.5f, 0, 0}}; // attr0.x, attr0.y
inline void loadQuadPS(Arena& arena) {
    arena.code(quadPS, {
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
    const std::uint16_t texels[] = {0xf800, 0x07e0, 0x001f, 0xffff};
    for (unsigned row = 0; row < 2; ++row) for (unsigned x = 0; x < 4; ++x) arena.put16(0x12000 + 2 * (row * 4 + x), texels[x]);
    arena.put(0x13000, bits(2.0f));
}

// A VS calling a fetch shader (s_swappc/s_setpc), a scalar loop and VOP3.
// fetchShaderBelow is the same fetch shader at an address under the VS.
constexpr std::uint64_t fetchVS = 0x10800, fetchShader = 0x10a00, fetchShaderBelow = 0x107c0, vertexTable = 0x10c00;
inline const float fetchVertices[3][4] = {{1, 2, 0, 1}, {3, 4, 0, 1}, {5, 6, 0, 1}};
inline void loadFetchVS(Arena& arena) {
    arena.code(fetchVS, {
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
    for (const auto address : {fetchShader, fetchShaderBelow})
        arena.code(address, {
            0xc0840300,             // s_load_dwordx4 s[8:11], s[2:3], 0x0
            0xbf8c007f,             // s_waitcnt lgkmcnt(0)
            0xe00c2000, 0x80020400, // buffer_load_format_xyzw v[4:7], v0, s[8:11], 0 idxen
            0xbf8c1f70,             // s_waitcnt vmcnt(0)
            0xbe802000});           // s_setpc_b64 s[0:1]
    arena.code(vertexTable, {0x10e00, 16u << 16, 3, 0x77fac}); // V#: stride 16, 3 records, float xyzw
    for (unsigned n = 0; n < 3; ++n) for (unsigned c = 0; c < 4; ++c) arena.put(0x10e00 + 16 * n + 4 * c, bits(fetchVertices[n][c]));
}

// The same VS without its loop (the branch back a s_nop): only forward
// transfers, the fetch shader's blocks run in order after the call.
inline void loadStraightFetchVS(Arena& arena) {
    loadFetchVS(arena);
    arena.put(fetchVS + 16, 0xbf800000); // s_nop instead of s_cbranch_scc1 -3
}

// A compute program, 32 threads per group (thread group id x in s16): thread
// n of group g reads record 32g + n (float xyzw), halves x and stores the
// record as 8_8_8_8 UNORM, then as pixel (n, g) of a linear 8x8 image.
constexpr std::uint64_t computeCS = 0x11000, computeSource = 0x14000, computeBuffer = 0x15000, computeImage = 0x16000;
inline const std::uint32_t computeSgprs[16] = {
    0x14000, 0x7000 | 16u << 16, 40, 0x77fac,               // V# source: memory type 7, stride 16, 40 records, float xyzw
    0x15000, 0x7000 | 4u << 16, 100, 0x50fac,                // V# destination: memory type 7, stride 4, 8_8_8_8 UNORM
    0x160, 10u << 20, 7 | 7u << 14, 0x90800fac, 7u << 13, 0, 0, 0}; // T#: 8x8, pitch 8, 8_8_8_8 UNORM, linear 2D
inline void loadComputeCS(Arena& arena) {
    arena.code(computeCS, {
        0x8f118510,             // s_lshl_b32 s17, s16, 5
        0x4a080011,             // v_add_i32 v4, vcc, s17, v0
        0x7e0c0300,             // v_mov_b32 v6, v0
        0x7e0e0210,             // v_mov_b32 v7, s16
        0xe00c2000, 0x80000004, // buffer_load_format_xyzw v[0:3], v4, s[0:3], 0 idxen
        0xbf8c1f70,             // s_waitcnt vmcnt(0)
        0x100000f0,             // v_mul_f32 v0, 0.5, v0
        0xe01c2000, 0x80010004, // buffer_store_format_xyzw v[0:3], v4, s[4:7], 0 idxen
        0xf0200f00, 0x00020006, // image_store v[0:3], v[6:7], s[8:15] dmask:0xf
        0xbf810000});           // s_endpgm
    for (unsigned n = 0; n < 40; ++n)
        for (unsigned c = 0; c < 4; ++c) arena.put(computeSource + 16 * n + 4 * c, bits(float((n * 7 + c * 3) % 13) / 8.0f - 0.25f));
}
// A compute program exchanging values through LDS, 32 threads per group
// (thread group id x in s16): thread n writes n to LDS word n, waits at
// s_barrier and stores LDS word n ^ 1 as record 32g + n of computeSgprs'
// destination (stride 4).
constexpr std::uint64_t ldsCS = 0x11400;
inline void loadLdsCS(Arena& arena) {
    arena.code(ldsCS, {
        0x8f118510,             // s_lshl_b32 s17, s16, 5
        0x4a080011,             // v_add_i32 v4, vcc, s17, v0
        0x34020082,             // v_lshlrev_b32 v1, 2, v0
        0xd8340000, 0x00000001, // ds_write_b32 v1, v0
        0xbf8c007f,             // s_waitcnt lgkmcnt(0)
        0xbf8a0000,             // s_barrier
        0xbf880000,             // s_cbranch_execz 0 (a branch decided for the whole group)
        0x3a040284,             // v_xor_b32 v2, 4, v1
        0xd8d80000, 0x03000002, // ds_read_b32 v3, v2
        0xbf8c007f,             // s_waitcnt lgkmcnt(0)
        0xe0702000, 0x80010304, // buffer_store_dword v3, v4, s[4:7], 0 idxen
        0xbf810000});           // s_endpgm
}
// A VS exporting image_get_resinfo of the T# in s[0:7] at mip level v0 (the
// vertex index) as its position bits: a 1024x512 2D image with 4 levels.
constexpr std::uint64_t resinfoVS = 0x11e00;
inline const std::uint32_t resinfoSgprs[8] = {0x20000, 10u << 20, 1023 | (511u << 14), (9u << 28) | (3u << 16) | 0xfac, 1023u << 13, 0, 0, 0};
inline void loadResinfoVS(Arena& arena) {
    arena.code(resinfoVS, {
        0xf0380f00, 0x00000400, // image_get_resinfo v[4:7], v0, s[0:7] dmask:0xf
        0xbf8c1f70,             // s_waitcnt vmcnt(0)
        0xf80008cf, 0x07060504, // exp pos0, v4, v5, v6, v7 done
        0xbf810000});
}

// Scalar 64-bit and bit instructions, division and byte VALU, each result
// stored as a dword of computeSgprs' destination (stride 4) from offset 0.
constexpr std::uint64_t bitsCS = 0x12400, bitsGetpcNext = bitsCS + 52;
// Then byte and short buffer loads (the word 0x8081ff7f stored at offset
// 200), 64-bit integer compares of 0xffffffff00000005 with 0 (signed: less,
// unsigned: not), s_movrels / s_movreld with M0 = 2, and an s_movrels
// whose source is its destination.
inline const std::uint32_t bitsExpected[22] = {0x10, 0x38, 0x38000000, 0, 0xffffffffu, 4, 4, 30, std::uint32_t(bitsGetpcNext),
                                               0x40600000, 3, 224,
                                               33, 22,
                                               0xff, 0xffffffffu, 0x7f, 0x8081, 0xffff8081u, 1, 0,
                                               50};
inline void loadBitsCS(Arena& arena) {
    std::vector<std::uint32_t> code = {
        0xbe9403ff, 0x80000001, // s_mov_b32 s20, 0x80000001
        0xbe950383,             // s_mov_b32 s21, 3
        0x8f968414,             // s_lshl_b64 s[22:23], s[20:21], 4
        0x90988414,             // s_lshr_b64 s[24:25], s[20:21], 4
        0xbe9a03ff, 0x00000f00, // s_mov_b32 s26, 0xf00
        0x941aff1a, 0x00040008, // s_bfe_i32 s26, s26, 0x40008 (4 bits from bit 8, sign-extended)
        0xbe9b1014,             // s_bcnt1_i32_b64 s27, s[20:21]
        0xbe9c1416,             // s_ff1_i32_b64 s28, s[22:23]
        0xbe9d1614,             // s_flbit_i32_b64 s29, s[20:21]
        0xbe9e1f00,             // s_getpc_b64 s[30:31]
        0x7e0402ff, 0x40e00000, // v_mov_b32 v2, 7.0
        0x7e0602f4,             // v_mov_b32 v3, 2.0
        0xd2be0004, 0x040a0702, // v_div_fixup_f32 v4, v2, v3, v2: 7 / 2
        0x7e0a7f02,             // v_frexp_exp_i32_f32 v5, v2: 7 = 0.875 * 2^3
        0xd2b40006, 0x02020702, // v_sad_u8 v6, v2, v3, 0: |0xe0 - 0| = 224
        0xbefc0382,             // s_mov_b32 m0, 2
        0xbea8038b, 0xbea90396, 0xbeaa03a1, // s_mov_b32 s40, 11; s41, 22; s42, 33
        0xbeab2e28,             // s_movrels_b32 s43, s40: s43 = s42 = 33
        0xbeac3029,             // s_movreld_b32 s44, s41: s46 = s41 = 22
        0x7e0e02ff, 0x8081ff7f, // v_mov_b32 v7, 0x8081ff7f
        0xe07000c8, 0x80010700, // buffer_store_dword v7, s[4:7] offset:200
        0xe02000c9, 0x80010800, // buffer_load_ubyte v8, offset:201: 0xff
        0xe02400c9, 0x80010900, // buffer_load_sbyte v9, offset:201: -1
        0xe02400c8, 0x80010a00, // buffer_load_sbyte v10, offset:200: 0x7f
        0xe02800ca, 0x80010b00, // buffer_load_ushort v11, offset:202: 0x8081
        0xe02c00ca, 0x80010c00, // buffer_load_sshort v12, offset:202: 0xffff8081
        0x7e1a0285, 0x7e1c02c1, // v_mov_b32 v13, 5; v14, -1: v[13:14] = 0xffffffff00000005
        0x7e1e0280, 0x7e200280, // v[15:16] = 0
        0x7e240281,             // v_mov_b32 v18, 1
        0x7d421f0d,             // v_cmp_lt_i64 vcc, v[13:14], v[15:16]
        0x00222480,             // v_cndmask_b32 v17, 0, v18, vcc
        0x7dc21f0d,             // v_cmp_lt_u64 vcc, v[13:14], v[15:16]
        0x00262480,             // v_cndmask_b32 v19, 0, v18, vcc
    };
    const unsigned scalars[11] = {22, 23, 24, 25, 26, 27, 28, 29, 30, 43, 46};
    unsigned offset = 0;
    for (unsigned n : scalars) {
        if (n == 43) for (unsigned v = 4; v <= 6; ++v) { code.push_back(0xe0700000u | offset); code.push_back(0x80010000u | v << 8); offset += 4; }
        code.push_back(0x7e020200u | n); code.push_back(0xe0700000u | offset); code.push_back(0x80010100u); offset += 4;
    }
    for (unsigned n : {8u, 9u, 10u, 11u, 12u, 17u, 19u}) { code.push_back(0xe0700000u | offset); code.push_back(0x80010000u | n << 8); offset += 4; }
    // s_mov_b32 s50, 50; s_movrels_b32 s50, s48 with M0 = 2: s50 reads itself (50).
    for (const std::uint32_t w : {0xbeb203b2u, 0xbeb22e30u, 0x7e020232u, 0xe0700000u | offset, 0x80010100u}) code.push_back(w);
    offset += 4;
    code.push_back(0xbf810000); // s_endpgm
    std::uint64_t at = bitsCS;
    for (const auto w : code) { arena.put(at, w); at += 4; }
}
// 64-bit floats: conversions, arithmetic, rounding, compares, class,
// ldexp/frexp, min/max with a negated source, division's fixup. The values
// are exact in float too (the translator computes arithmetic in float);
// each result word is stored as a dword of computeSgprs' destination.
constexpr std::uint64_t f64CS = 0x1c000;
inline const std::uint32_t f64Expected[26] = {0x0u, 0x3ff80000u, 0xc01c0000u, 0xc0160000u, 0x40260000u, 0xc00a0000u, 0xc0180000u, 0xc0140000u, 0xc0140000u, 0xc0180000u, 0x3fe00000u, 0xc0b00000u, 0xfffffffbu, 0xbu, 0x1u, 0x1u, 0x40280000u, 0x3fe60000u, 0x4u, 0xc0160000u, 0x3fd00000u, 0x40100000u, 0xffe00000u, 0x41efffffu, 0x40060000u, 0xbff80000u};
inline void loadF64CS(Arena& arena) {
    std::vector<std::uint32_t> code = {
        0x7e0002ff, 0x3fc00000, // v_mov_b32 v0, 1.5
        0x7e0202c7, // v_mov_b32 v1, -7
        0x7e5c0281, // v_mov_b32 v46, 1
        0x7e5e0288, // v_mov_b32 v47, 8 (class mask: -normal)
        0x7e042100, // v_cvt_f64_f32 v[2:3], v0: 1.5
        0x7e080901, // v_cvt_f64_i32 v[4:5], v1: -7
        0xd2c80006, 0x00020902, // v_add_f64 v[6:7], v[2:3], v[4:5]: -5.5
        0xd2ca0008, 0x0001eb06, // v_mul_f64 v[8:9], v[6:7], -2.0: 11
        0xd298000a, 0x041a0502, // v_fma_f64 v[10:11], v[2:3], v[2:3], v[6:7]: -3.25
        0x7e183506, // v_floor_f64 v[12:13], v[6:7]: -6
        0x7e1c3106, // v_ceil_f64 v[14:15], v[6:7]: -5
        0x7e202f06, // v_trunc_f64 v[16:17], v[6:7]: -5
        0x7e243306, // v_rndne_f64 v[18:19], v[6:7]: -6
        0x7e287d06, // v_fract_f64 v[20:21], v[6:7]: 0.5
        0x7e2c1f06, // v_cvt_f32_f64 v22, v[6:7]: -5.5f
        0x7e2e0706, // v_cvt_i32_f64 v23, v[6:7]: -5
        0x7e302b08, // v_cvt_u32_f64 v24, v[8:9]: 11
        0x7c420506, // v_cmp_lt_f64 vcc, v[6:7], v[2:3]: true
        0x00325c80, // v_cndmask_b32 v25, 0, v46, vcc
        0x7d505f06, // v_cmp_class_f64 vcc, v[6:7], v47 (-normal)
        0x00345c80, // v_cndmask_b32 v26, 0, v46, vcc
        0xd2d0001b, 0x00010702, // v_ldexp_f64 v[27:28], v[2:3], 3: 12
        0x7e3a7b08, // v_frexp_mant_f64 v[29:30], v[8:9]: 0.6875
        0x7e3e7908, // v_frexp_exp_i32_f64 v31, v[8:9]: 4
        0xd2cc0020, 0x00020d02, // v_min_f64 v[32:33], v[2:3], v[6:7]: -5.5
        0x7e445ef6, // v_rcp_f64 v[34:35], 4.0: 0.25
        0x7e4c0890, // v_cvt_f64_i32 v[38:39], 16
        0x7e486926, // v_sqrt_f64 v[36:37], v[38:39]: 4
        0x7e5402c1, // v_mov_b32 v42, -1
        0x7e502d2a, // v_cvt_f64_u32 v[40:41], v42: 4294967295
        0xd2c0002c, 0x0419eb02, // v_div_fixup_f64 v[44:45], v[2:3], -2.0, v[6:7]: 2.75
        0xd2ce0030, 0x20020d02, // v_max_f64 v[48:49], -v[2:3], v[6:7]: -1.5
    };
    const unsigned stored[26] = {2, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 22, 23, 24, 25, 26, 28, 30, 31, 33, 35, 37, 40, 41, 45, 49};
    unsigned offset = 0;
    for (unsigned n : stored) { code.push_back(0xe0700000u | offset); code.push_back(0x80010000u | n << 8); offset += 4; }
    code.push_back(0xbf810000); // s_endpgm
    std::uint64_t at = f64CS;
    for (const auto w : code) { arena.put(at, w); at += 4; }
}
constexpr std::uint64_t gatherPS = 0x1e000, gatherTexture = 0x1e100;
inline constexpr std::uint32_t gatherSgprs[12] = {
    std::uint32_t(gatherTexture >> 8), 10u << 20, 2 | (1u << 14), 0x90800fac, 2u << 13, 0, 0, 0,
    0x3012, 0, 0x500000, 0 // clamp X/Y, linear filter, reference <= texel
};
inline void loadGatherPS(Arena& arena) {
    arena.code(gatherPS, {
        0xf0a00100, 0x00401806, // image_sample_c: reference, x, y in v6..v8
        0xf1000200, 0x00400800, // image_gather4: green at (v0, v1)
        0xf17c0200, 0x00400c02, // image_gather4_c_lz_o: offset, reference, x, y (v2..v5)
        0xf0dc0200, 0x00401610, // image_sample_lz_o: offset, normalized x/y in v16..v18
        0xf0dc1200, 0x00401713, // image_sample_lz_o unorm: offset, texel x/y in v19..v21
        0xf800000f, 0x0b0a0908, // exp mrt0, v8..v11
        0xf800001f, 0x0f0e0d0c, // exp mrt1, v12..v15
        0xf800002f, 0x17161716, // exp mrt2, v22, v23, v22, v23
        0xf800083f, 0x18181818, // exp mrt3, v24 replicated, done
        0xbf810000
    });
    for (unsigned n = 0; n < 6; ++n)
        arena.put(gatherTexture + 4 * n, 0xff000000 | ((25 + 40 * n) << 8) | (n % 3 ? 255u : 0u));
}

constexpr std::uint64_t imageAtomicCS = 0x1d000, imageAtomicData = 0x1d100;
inline constexpr std::uint32_t imageAtomicSgprs[8] = {
    std::uint32_t(imageAtomicData >> 8), (4u << 20) | (4u << 26), 3u | (3u << 14), 0x90800fac, 3u << 13, 0, 0, 0
};
inline void loadImageAtomicCS(Arena& arena) {
    arena.code(imageAtomicCS, {
        0x7e000281, // v_mov_b32 v0, 1
        0x7e020281, // v_mov_b32 v1, 1
        0x7e040283, // v_mov_b32 v2, 3
        0xf0442100, 0x00000200, // image_atomic_add v2, v0, s[0:7], dmask:1 glc
        0xbf810000
    });
    for (unsigned n = 0; n < 16; ++n) arena.put(imageAtomicData + 4 * n, 100u + n);
}

constexpr std::uint64_t imageLoadCS = 0x1d200, imageLoadData = 0x1d300, imageLoadOutput = 0x1d400;
inline constexpr std::uint32_t imageLoadSgprs[12] = {
    std::uint32_t(imageLoadData >> 8), (4u << 20) | (4u << 26), 2, 0x90800204, 2u << 13, 0, 0, 0,
    std::uint32_t(imageLoadOutput), 8u << 16, 4, 0x77fac
};
struct IntegerImageFormat { unsigned format, channels, componentBytes; };
inline constexpr IntegerImageFormat integerImageFormats[] = {
    {4, 1, 4}, {1, 1, 1}, {2, 1, 2}, {3, 2, 1}, {5, 2, 2},
    {10, 4, 1}, {11, 2, 4}, {12, 4, 2}, {13, 3, 4}, {14, 4, 4}
};
inline std::array<std::uint32_t, 8> loadIntegerImageCS(Arena& arena, IntegerImageFormat layout, unsigned number,
                                                       unsigned tiling, std::uint32_t (&user)[12]) {
    std::copy_n(imageLoadSgprs, 12, user);
    user[1] = (layout.format << 20) | (number << 26);
    // Swizzle the last stored channel to R, and select the integer constant 1 for A.
    user[3] = (user[3] & ~((31u << 20) | 7u)) | (tiling << 20) | (3u + layout.channels);
    arena.code(imageLoadCS, {
        0xf0000900, 0x00000400, // image_load v[4:5], v[0:1], s[0:7], dmask R/A
        0xe0702000, 0x80020400, // buffer_store_dword v4, v0, s[8:11], idxen
        0xe0702004, 0x80020500, // buffer_store_dword v5, v0, s[8:11], idxen offset:4
        0xbf810000
    });
    constexpr std::uint32_t raw[][3] = {{0x01, 0xff, 0x81}, {0x0201, 0xffff, 0x8001}, {0x01000001, 0xffffffff, 0x80000001}};
    constexpr std::uint32_t signedExpected[][3] = {{0x01, 0xffffffff, 0xffffff81}, {0x0201, 0xffffffff, 0xffff8001}, {0x01000001, 0xffffffff, 0x80000001}};
    const unsigned row = layout.componentBytes == 4 ? 2 : layout.componentBytes - 1;
    std::array<std::uint32_t, 8> expected{};
    for (unsigned x = 0; x < 3; ++x) {
        const auto address = imageLoadData + gcnElementOffset(tiling, x, 0, 3, layout.channels * layout.componentBytes);
        for (unsigned c = 0; c < layout.channels; ++c) {
            const std::uint32_t word = c + 1 == layout.channels ? raw[row][x] : 42 + c;
            arena.memory.write(address + c * layout.componentBytes, &word, layout.componentBytes);
        }
        expected[2 * x] = number == 5 ? signedExpected[row][x] : raw[row][x];
        expected[2 * x + 1] = 1;
    }
    return expected;
}

// Random ALU programs, the same for every stage of the test and every
// compiler (a fixed seed per program, one draw per statement): each lane hashes its id (v0) into v1..v12 and s16..s23 get
// fixed values, then randomCount instructions drawn from the integer (even
// programs) or the float set (odd ones, with integer conversions and
// compares) run over them, in VOP2/VOP1/VOPC and VOP3 forms (modifiers,
// constants, literals, VCC as carry and select), scalar ones in between.
// Float programs keep floats in v1..v8 and integers in v9..v12, so that no
// integer is read as a (denormal) float: GPUs may flush those. v13..v15
// keep per-lane values to read (integer programs: two hashes and the lane
// id; float ones: a hash, then two floats), so that the lanes stay apart.
// Each lane stores v1..v12, s16..s24 and its VCC bit to its record.
constexpr std::uint64_t randomCS = 0x18000, randomResults = 0x1a000, randomSource = 0x17000; // source: 4 KiB the programs load
#ifndef GCN_RANDOM_PROGRAMS
#define GCN_RANDOM_PROGRAMS 16 // more for a longer search: -DGCN_RANDOM_PROGRAMS=1000 on both stages
#endif
#ifndef GCN_RANDOM_SEED
#define GCN_RANDOM_SEED 0 // other programs of the same kinds: -DGCN_RANDOM_SEED=n on both stages
#endif
constexpr unsigned randomPrograms = GCN_RANDOM_PROGRAMS, randomCount = 160, randomRecord = 128, randomWords = 30;
// Words 22-29 of a compute program's record: its image probes (22-25 a load,
// 26-29 a sample, which filtering arithmetic may round its own way).
constexpr unsigned randomImageWords = 22, randomSampleWords = 26;
// Two image results as floats within a few ULP (filters weigh texels in
// their own order), or two NaNs.
inline bool randomClose(std::uint32_t a, std::uint32_t b) {
    float x, y; std::memcpy(&x, &a, 4); std::memcpy(&y, &b, 4);
    if (a == b || (x != x && y != y)) return true;
    const float scale = std::max(1.0f, std::max(x < 0 ? -x : x, y < 0 ? -y : y));
    const float d = x - y;
    return (d < 0 ? -d : d) <= 2e-6f * scale;
}
inline bool randomFloats(unsigned program) { return program & 1; }
// Integer programs 4 and 6 of every 8 exchange through LDS (randomLdsBytes),
// one group of 64 lanes; 6 also branches, LDS phases (and their barriers)
// inside regions and loops: the translation decides each branch for the
// whole group, so that every lane reaches every barrier.
inline bool randomShared(unsigned program) { return (program & 5) == 4; }
// Pixel programs (loadRandomCS with pixel): number p is drawn as program
// randomPixelBase + p, run over 16 lanes (four quads).
#ifndef GCN_RANDOM_PIXEL_PROGRAMS
#define GCN_RANDOM_PIXEL_PROGRAMS 8
#endif
constexpr unsigned randomPixelPrograms = GCN_RANDOM_PIXEL_PROGRAMS, randomPixelBase = 1000000;
// Attribute planes (p0 + I * p10 + J * p20) and each lane's I and J.
inline GCNAttributePlane randomPlane(unsigned attr, unsigned chan) {
    return {float(int(attr * 4 + chan) - 7) / 4.0f, float(int(chan) - 1) * 1.5f, float(int(attr) - 2) / 8.0f};
}
inline float randomI(unsigned lane) { return float(lane % 5) / 4.0f + 0.125f; }
inline float randomJ(unsigned lane) { return float(lane / 3) / 8.0f - 0.25f; }
constexpr unsigned randomLdsBytes = 2048;
inline const std::uint32_t randomSgprs[16] = {
    0, 0, 0, 0, std::uint32_t(randomResults), randomRecord << 16, 64, 0x50fac, // V#: one record per lane
    0x9e3779b1, 0x85ebca6b, 0xc2b2ae35, 0x27d4eb2f, 0x165667b1, 0xd3a2646c, 0xfd7046c5, 0xb55a4f09};
struct RandomBits {
    std::uint64_t state;
    std::uint32_t next() {
        std::uint64_t z = (state += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull; z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return std::uint32_t((z ^ (z >> 31)) >> 16);
    }
    unsigned below(unsigned n) { return next() % n; }
    bool chance(unsigned percent) { return below(100) < percent; }
    // A float in [-32, 32) in steps of 1/64: exact sums and products for a while.
    std::uint32_t smallFloat() { return bits(float(std::int32_t(next()) >> 20) / 64.0f); }
};
// limit: the first instructions only (to find the one a mismatch starts at).
// gpu: no float instruction whose result tells -0 from +0 or a denormal from
// zero (v_cvt_pkrtz_f16_f32, v_cvt_f16_f32, v_cmp_class_f32, v_frexp_*,
// v_fract_f32), and no v_div_scale/v_div_fixup (division): GPUs order equal
// zeros in min/max and flush denormals their own way, which the float
// comparison allows but these would carry into integers and masks. Each is
// replaced by one of the same register classes.
// pixel: a pixel program (randomPixelPrograms): no LDS; float programs also
// interpolate attributes 0-3 (I in v22, J in v23); the results go out as
// exports MRT0-5 instead of stores (v1..v12, s16..s24 copies, the VCC bit).
inline void loadRandomCS(Arena& arena, unsigned program, unsigned limit = randomCount, bool gpu = false, bool pixel = false) {
    const bool floats = randomFloats(program);
    RandomBits random{0x51ed270b2c9f3a1dull + program * 0x632be59bd9b4e019ull + std::uint64_t(GCN_RANDOM_SEED) * 0x9e3779b97f4a7c15ull};
    std::vector<std::uint32_t> code;
    constexpr unsigned vcc = 106, lit = 255;
    auto vop2 = [&](unsigned op, unsigned dst, unsigned src0, unsigned vsrc1) { code.push_back(op << 25 | dst << 17 | (vsrc1 - 256) << 9 | src0); };
    auto vop1 = [&](unsigned op, unsigned dst, unsigned src0) { code.push_back(0x7e000000u | dst << 17 | op << 9 | src0); };
    auto vopc = [&](unsigned op, unsigned src0, unsigned vsrc1) { code.push_back(0x7c000000u | op << 17 | (vsrc1 - 256) << 9 | src0); };
    auto vop3 = [&](unsigned op, unsigned dst, unsigned src0, unsigned src1, unsigned src2, unsigned abs = 0, unsigned neg = 0,
                    unsigned clamp = 0, unsigned omod = 0) {
        code.push_back(0xd0000000u | op << 17 | clamp << 11 | abs << 8 | dst);
        code.push_back(src0 | src1 << 9 | src2 << 18 | omod << 27 | neg << 29);
    };
    auto sop2 = [&](unsigned op, unsigned dst, unsigned src0, unsigned src1) { code.push_back(0x80000000u | op << 23 | dst << 16 | src1 << 8 | src0); };
    // Destinations v1..v12; float programs: v1..v8 for floats, v9..v12 for
    // integers. Sources add v13..v15 (integer programs; float ones: v13 an
    // integer, v14 and v15 floats).
    auto vgpr = [&](bool floatValue = true) { return !floats ? 257 + random.below(12) : floatValue ? 257 + random.below(8) : 265 + random.below(4); };
    auto vread = [&](bool floatValue = true) {
        if (!floats) return 257 + random.below(15);
        if (floatValue) { const unsigned k = random.below(10); return k < 8 ? 257 + k : 262 + k; }
        return 265 + random.below(5);
    };
    auto vpair = [&] { return 257 + random.below(11); };      // v[n:n+1], n in 1..11
    // A pixel program starts as one does: EXEC saved in s[40:41], then whole
    // quads on (s_wqm_b64: the helper lanes too); s[40:41] ANDed back before
    // the exports, which keeps the lanes v_cmpx killed.
    if (pixel) { code.push_back(0xbea8047eu); code.push_back(0xbefe0a7eu); } // s_mov_b64 s[40:41], exec; s_wqm_b64 exec, exec
    // v1..v8 = (v0 + 1) * s[8..15]; v9..v12 = v[1..4] ^ v[5..8] >> 7.
    vop2(37, 13, 129, 256);                                    // v_add_i32 v13, vcc, 1, v0
    for (unsigned k = 1; k <= 8; ++k) vop3(361, k, 269, 7 + k, 0); // v_mul_lo_u32 v[k], v13, s[7+k]
    for (unsigned k = 9; k <= 12; ++k) { vop2(22, 14, 135, 256 + k - 4); vop2(29, k, 256 + k - 8, 270); } // v_lshrrev_b32 v14, 7, v[k-4]; v_xor_b32
    vop2(37, 13, 258, 267); vop2(29, 14, 259, 268); vop1(1, 15, 256); // v13 = v2 + v11, v14 = v3 ^ v12, v15 = v0
    if (floats) {
        for (unsigned k : {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 14u}) { // float(int(v[k]) >> 20) / 64
            vop2(24, k, 148, 256 + k); vop1(5, k, 256 + k); vop2(8, k, lit, 256 + k); code.push_back(bits(1.0f / 64.0f));
        }
        vop1(6, 15, 256);                                      // v_cvt_f32_u32 v15, v0
    }
    for (unsigned k = 16; k <= 23; ++k) { code.push_back(0xbe800000u | k << 16 | 3u << 8 | lit); code.push_back(floats ? random.smallFloat() : random.next()); }
    // Loads: 4 KiB of random bytes at randomSource, read through a V# in
    // s[0:3] (stride, record count, DST_SEL, formats drawn per program),
    // with index v17 = lane & 15 and offset v18 = 4 * v17. A format's values
    // are floats (UNORM/SNORM/SCALED, 16- and 32-bit or packed FLOAT) or
    // integers (UINT/SINT, raw bytes): float programs put each in its class.
    // GPU form: no UNORM/SNORM (a division the GPU may round its own way)
    // and, in float programs, no raw 32-bit float (denormals and NaNs).
    for (unsigned k = 0; k < 4096; k += 4) arena.put(randomSource + k, random.next());
    auto layout = [](unsigned dfmt) { // channels, bits per channel (0: packed in one dword)
        switch (dfmt) {
        case 1: return std::pair<unsigned, unsigned>{1, 8};  case 2: return std::pair<unsigned, unsigned>{1, 16};
        case 3: return std::pair<unsigned, unsigned>{2, 8};  case 4: return std::pair<unsigned, unsigned>{1, 32};
        case 5: return std::pair<unsigned, unsigned>{2, 16}; case 10: return std::pair<unsigned, unsigned>{4, 8};
        case 11: return std::pair<unsigned, unsigned>{2, 32}; case 12: return std::pair<unsigned, unsigned>{4, 16};
        case 13: return std::pair<unsigned, unsigned>{3, 32}; case 14: return std::pair<unsigned, unsigned>{4, 32};
        default: return std::pair<unsigned, unsigned>{dfmt == 9 ? 4u : 3u, 0u};
        }
    };
    static const unsigned dfmts[] = {1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14};
    auto drawFormat = [&](unsigned& dfmt, unsigned& nfmt) {
        dfmt = dfmts[random.below(sizeof dfmts / sizeof dfmts[0])];
        nfmt = random.below(8);
        if (gpu && (nfmt == 0 || nfmt == 1 || nfmt == 6)) nfmt = 4;
        if (gpu && floats && nfmt == 7 && layout(dfmt).second == 32) nfmt = 2;
    };
    auto floatValues = [&](unsigned dfmt, unsigned nfmt) {
        if (nfmt == 4 || nfmt == 5) return false;
        return nfmt != 7 || layout(dfmt).second != 8;
    };
    unsigned sourceDfmt, sourceNfmt;
    drawFormat(sourceDfmt, sourceNfmt);
    {
        static const unsigned strides[] = {0, 4, 8, 12, 16, 32, 64};
        static const unsigned selects[] = {0, 1, 4, 5, 6, 7};
        const unsigned stride = strides[random.below(7)];
        const unsigned records = stride ? 4 + random.below(60) : 64 + random.below(4032);
        unsigned select = 0;
        for (unsigned c = 0; c < 4; ++c) select |= selects[random.below(6)] << (3 * c);
        const std::uint32_t words[4] = {std::uint32_t(randomSource), stride << 16, records, select | sourceNfmt << 12 | sourceDfmt << 15};
        for (unsigned k = 0; k < 4; ++k) { code.push_back(0xbe800000u | k << 16 | 3u << 8 | lit); code.push_back(words[k]); }
    }
    vop2(27, 17, 143, 256);                                    // v_and_b32 v17, 15, v0
    vop2(26, 18, 130, 273);                                    // v_lshlrev_b32 v18, 2, v17
    // A source: mostly a VGPR, else one SGPR per instruction (s8..s23, the
    // float set s16..s23), an inline constant or (when allowed) a literal.
    struct Source { bool sgpr = false, literal = false; std::uint32_t value = 0; };
    auto source = [&](Source& state, bool floatIn, bool literalOk) -> unsigned {
        const unsigned r = random.below(100);
        if (r < 80) return vread(floatIn);
        if (r < 88 && !state.sgpr && (floatIn || !floats)) { state.sgpr = true; return floats ? 16 + random.below(8) : 8 + random.below(16); }
        if (r < 96 || !literalOk || state.literal) {
            if (floats && floatIn) return 240 + random.below(8);          // 0.5, -0.5, 1, -1, 2, -2, 4, -4
            return random.chance(80) ? 128 + random.below(65) : 193 + random.below(16); // 0..64, -1..-16
        }
        state.literal = true; state.value = floats && floatIn ? random.smallFloat() : random.next();
        return lit;
    };
    struct Op { unsigned op, arity; bool floatIn, floatOut; };
    static const Op integerOps[] = {
        {265, 2, 0, 0}, {266, 2, 0, 0}, {267, 2, 0, 0}, {268, 2, 0, 0}, {273, 2, 0, 0}, {274, 2, 0, 0}, {275, 2, 0, 0}, {276, 2, 0, 0},
        {277, 2, 0, 0}, {278, 2, 0, 0}, {279, 2, 0, 0}, {280, 2, 0, 0}, {281, 2, 0, 0}, {282, 2, 0, 0}, {283, 2, 0, 0}, {284, 2, 0, 0},
        {285, 2, 0, 0}, {286, 2, 0, 0}, {290, 2, 0, 0}, {293, 2, 0, 0}, {294, 2, 0, 0}, {295, 2, 0, 0}, {296, 2, 0, 0}, {297, 2, 0, 0},
        {298, 2, 0, 0}, {256, 2, 0, 0}, {322, 3, 0, 0}, {323, 3, 0, 0}, {328, 3, 0, 0}, {329, 3, 0, 0}, {330, 3, 0, 0}, {334, 3, 0, 0},
        {335, 3, 0, 0}, {338, 3, 0, 0}, {339, 3, 0, 0}, {341, 3, 0, 0}, {342, 3, 0, 0}, {344, 3, 0, 0}, {345, 3, 0, 0}, {346, 3, 0, 0},
        {347, 3, 0, 0}, {348, 3, 0, 0}, {349, 3, 0, 0}, {361, 2, 0, 0}, {362, 2, 0, 0}, {363, 2, 0, 0}, {364, 2, 0, 0}, {374, 3, 0, 0},
        {375, 3, 0, 0}, {385, 1, 0, 0}, {439, 1, 0, 0}, {440, 1, 0, 0}, {441, 1, 0, 0}, {442, 1, 0, 0},
        {128, 2, 0, 0}, {129, 2, 0, 0}, {130, 2, 0, 0}, {131, 2, 0, 0}, {132, 2, 0, 0}, {133, 2, 0, 0}, {134, 2, 0, 0}, {135, 2, 0, 0},
        {192, 2, 0, 0}, {193, 2, 0, 0}, {194, 2, 0, 0}, {195, 2, 0, 0}, {196, 2, 0, 0}, {197, 2, 0, 0}, {198, 2, 0, 0}, {199, 2, 0, 0},
        {161, 2, 0, 0}, {164, 2, 0, 0}, {225, 2, 0, 0}, {226, 2, 0, 0}, {230, 2, 0, 0}};
    static const Op floatOps[] = {
        {259, 2, 1, 1}, {260, 2, 1, 1}, {261, 2, 1, 1}, {263, 2, 1, 1}, {264, 2, 1, 1}, {271, 2, 1, 1}, {272, 2, 1, 1}, {299, 2, 1, 1},
        {287, 2, 1, 1}, {288, 2, 1, 1}, {289, 2, 1, 1}, {303, 2, 1, 0}, {256, 2, 0, 0}, {320, 3, 1, 1}, {321, 3, 1, 1}, {331, 3, 1, 1},
        {337, 3, 1, 1}, {340, 3, 1, 1}, {343, 3, 1, 1}, {385, 1, 0, 0}, {389, 1, 0, 1}, {390, 1, 0, 1}, {391, 1, 1, 0}, {392, 1, 1, 0},
        {394, 1, 1, 0}, {395, 1, 0, 1}, {396, 1, 1, 0}, {397, 1, 1, 0}, {401, 1, 0, 1}, {402, 1, 0, 1}, {403, 1, 0, 1}, {404, 1, 0, 1},
        {416, 1, 1, 1}, {417, 1, 1, 1}, {418, 1, 1, 1}, {419, 1, 1, 1}, {420, 1, 1, 1}, {447, 1, 1, 0}, {448, 1, 1, 1},
        {324, 3, 1, 1}, {325, 3, 1, 1}, {326, 3, 1, 1}, {327, 3, 1, 1}, {398, 1, 0, 1}, {351, 3, 1, 1}, {365, 3, 1, 1}, {367, 3, 1, 1},
        {0, 2, 1, 0}, {1, 2, 1, 0}, {2, 2, 1, 0}, {3, 2, 1, 0}, {4, 2, 1, 0}, {5, 2, 1, 0}, {6, 2, 1, 0}, {7, 2, 1, 0},
        {8, 2, 1, 0}, {9, 2, 1, 0}, {10, 2, 1, 0}, {11, 2, 1, 0}, {12, 2, 1, 0}, {13, 2, 1, 0}, {14, 2, 1, 0}, {15, 2, 1, 0}, {136, 2, 1, 0}};
    static const unsigned scalarOps[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 14, 16, 18, 20, 22, 24, 26, 28, 30, 32, 34, 36, 38, 39, 40};
    unsigned emitted = 0;
    bool killing = false; // a pixel program's one v_cmpx
    // One random instruction (scalar ones only where scalarOk: outside branches and loops).
    auto alu = [&](bool scalarOk) {
        ++emitted;
        if (!floats && scalarOk && random.chance(12)) { // a scalar instruction on s16..s23, or a compare setting SCC
            auto ssrc = [&](bool& literal, std::uint32_t& value) -> unsigned {
                const unsigned r = random.below(100);
                if (r < 75) return 8 + random.below(16);
                if (r < 95 || literal) return 128 + random.below(81);
                literal = true; value = random.next(); return lit;
            };
            // 64-bit: an SGPR pair (s8..s23) or an integer constant, no literal.
            auto pair = [&]() -> unsigned { return random.chance(85) ? 8 + 2 * random.below(8) : 128 + random.below(81); };
            bool literal = false; std::uint32_t value = 0;
            const unsigned kind = random.below(100);
            if (kind < 6) { // s_buffer_load_dword/x2/x4 through s[0:3] (a constant offset in dwords)
                const unsigned op = 8 + random.below(3), d = op == 8 ? 16 + random.below(8) : op == 9 ? 16 + 2 * random.below(4) : 16 + 4 * random.below(2);
                code.push_back(0xc0000000u | op << 22 | d << 15 | 0x100u | random.below(64));
                return;
            }
            if (kind < 15) { // s_cmp_*_i32/u32, s_bitcmp0/1_b32 and _b64
                const unsigned op = random.below(16);
                const unsigned a = op >= 14 ? pair() : ssrc(literal, value);
                const unsigned b = ssrc(literal, value);
                code.push_back(0xbf000000u | op << 16 | b << 8 | a);
            } else if (kind < 35) { // SOP1 on dwords: mov, not, brev, bcnt0/1, ff0/1, flbit(_i32), sext, bitset0/1, abs
                static const unsigned ops[] = {3, 7, 11, 13, 15, 17, 19, 21, 23, 25, 26, 27, 29, 52};
                const unsigned op = ops[random.below(sizeof ops / sizeof ops[0])];
                const unsigned a = ssrc(literal, value);
                code.push_back(0xbe800000u | (16 + random.below(8)) << 16 | op << 8 | a);
            } else if (kind < 45) { // SOP1 on pairs: mov, not, brev, bcnt0/1, ff0/1, flbit(_i32), bitset0/1 (a bit number)
                static const unsigned ops[] = {4, 8, 12, 14, 16, 18, 20, 22, 24, 28, 30};
                const unsigned op = ops[random.below(sizeof ops / sizeof ops[0])];
                const unsigned a = op >= 28 ? ssrc(literal, value) : pair();
                code.push_back(0xbe800000u | (16 + 2 * random.below(4)) << 16 | op << 8 | a);
            } else if (kind < 55) { // SOPK: movk, cmovk, cmpk (signed and unsigned), addk, mulk
                static const unsigned ops[] = {0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
                const unsigned op = ops[random.below(sizeof ops / sizeof ops[0])];
                const unsigned imm = random.next() & 0xffff;
                code.push_back(0xb0000000u | op << 23 | (16 + random.below(8)) << 16 | imm);
            } else if (kind < 70) { // SOP2 on pairs: cselect, bitwise, shifts, bfm, bfe (shift, field from a dword)
                static const unsigned ops[] = {11, 15, 17, 19, 21, 23, 25, 27, 29, 31, 33, 35, 37, 41, 42};
                const unsigned op = ops[random.below(sizeof ops / sizeof ops[0])];
                const bool wordB = op == 31 || op == 33 || op == 35 || op >= 37, wordA = op == 37;
                const unsigned a = wordA ? ssrc(literal, value) : pair();
                const unsigned b = wordB ? ssrc(literal, value) : pair();
                sop2(op, 16 + 2 * random.below(4), a, b);
            } else {
                const unsigned a = ssrc(literal, value), b = ssrc(literal, value);
                // one draw per statement: the order of a call's arguments is the compiler's
                const unsigned op = random.chance(4) ? 44 : scalarOps[random.below(sizeof scalarOps / sizeof scalarOps[0])];
                sop2(op, 16 + random.below(8), a, b);
            }
            if (literal) code.push_back(value);
            return;
        }
        if (pixel && random.chance(5)) { // ds_swizzle_b32 within each quad: quad mode, or a bit mask mode keeping bits 2-4
            const bool value = !floats || random.chance(60);   // float programs: a float, else an integer
            const unsigned src = vread(value) - 256, dst = vgpr(value) - 256;
            const unsigned offset = random.chance(60) ? 0x8000u | random.below(256)
                                                      : (0x1cu | random.below(4)) | random.below(4) << 5 | random.below(4) << 10;
            code.push_back(0xd8000000u | 53u << 18 | offset);
            code.push_back(dst << 24 | src);
            return;
        }
        if (pixel && scalarOk && !killing && random.chance(2)) { // v_cmpx_*: lanes killed (EXEC and VCC), once
            killing = true;
            // A constant against the lane number (v15; a float in float programs),
            // so that some lanes live on: cond lt, eq, le, gt, ne, ge.
            const unsigned cond = 1 + random.below(6);
            const unsigned op = floats ? 16 + cond : (random.chance(50) ? 144 : 208) + cond;
            const unsigned constant = floats ? 240 + 2 * random.below(4) : 129 + random.below(15); // 0.5, 1, 2, 4; 1..15
            vopc(op, constant, 271);
            return;
        }
        if (pixel && floats && random.chance(8)) { // v_interp_p1_f32 then v_interp_p2_f32 of one attribute channel
            const unsigned dst = vgpr(true) - 256, attr = random.below(4), chan = random.below(4);
            code.push_back(0xc8000000u | dst << 18 | 0u << 16 | attr << 10 | chan << 8 | 22u);
            code.push_back(0xc8000000u | dst << 18 | 1u << 16 | attr << 10 | chan << 8 | 23u);
            return;
        }
        if (random.chance(8)) { // a buffer load (MUBUF) or typed buffer load (MTBUF) from randomSource
            const bool typed = random.chance(30);
            static const unsigned untyped[] = {0, 1, 2, 3, 8, 9, 10, 11, 12, 13, 14, 15};
            const unsigned op = typed ? random.below(4) : untyped[random.below(12)];
            unsigned dfmt = sourceDfmt, nfmt = sourceNfmt;
            if (typed) drawFormat(dfmt, nfmt);
            const bool format = op <= 3;
            const unsigned count = format ? op + 1 : op == 13 ? 2 : op == 14 ? 4 : op == 15 ? 3 : 1;
            // GPU form: aligned to the access (a Metal device pointer read at an
            // unaligned address gives the aligned word; games align theirs).
            const unsigned mode = random.below(4);
            unsigned inst = random.below(256), soffset = 128 + random.below(65);
            if (gpu) { inst &= op == 8 || op == 9 ? 0xffu : op == 10 || op == 11 ? 0xfeu : 0xfcu; soffset = 128 + 4 * ((soffset - 128) / 4); }
            const bool idxen = mode & 1, offen = mode & 2;
            const unsigned vaddr = offen && !idxen ? 18 : 17;
            const bool floatsLoaded = format && floatValues(dfmt, nfmt);
            const unsigned dst = !floats ? 1 + random.below(13 - count) : floatsLoaded ? 1 + random.below(9 - count) : 9 + random.below(5 - count);
            code.push_back((typed ? 0xe8000000u | nfmt << 23 | dfmt << 19 | op << 16 : 0xe0000000u | op << 18) |
                           unsigned(idxen) << 13 | unsigned(offen) << 12 | inst);
            code.push_back(soffset << 24 | dst << 8 | vaddr);
            return;
        }
        const Op* drawn = floats ? &floatOps[random.below(sizeof floatOps / sizeof floatOps[0])]
                                 : &integerOps[random.below(sizeof integerOps / sizeof integerOps[0])];
        static const Op toInteger = {391, 1, 1, 0}, toFloat = {417, 1, 1, 1}, less = {1, 2, 1, 0}, mad = {321, 3, 1, 1}; // cvt_u32_f32, trunc, cmp_lt, mad
        if (gpu && floats) {
            if (drawn->op == 303 || drawn->op == 394 || drawn->op == 447) drawn = &toInteger;
            else if (drawn->op == 448 || drawn->op == 416 || drawn->op == 365) drawn = &toFloat;
            else if (drawn->op == 351) drawn = &mad; // a quotient: the GPU's division may round its own way
            else if (drawn->op == 136) drawn = &less;
        }
        const Op& o = *drawn;
        const bool compare = o.op < 256, wide = o.op == 374 || o.op == 375, pairs = compare && o.op >= 160;
        const bool carryIn = o.op >= 296 && o.op <= 298, select = o.op == 256;
        const bool carry = (o.op >= 293 && o.op <= 298) || o.op == 365; // VOP3b: SGPR destination (v_div_scale_f32's VCC 0)
        const bool floatValues = o.floatOut || (o.floatIn && o.op < 256) || o.op == 256 || o.op == 385; // select and move: floats
        const unsigned dst = wide ? vpair() - 256 : vgpr(!floats || floatValues) - 256;
        // Literal forms: v_madmk_f32 (dst = s0 * K + v1), v_madak_f32 (dst = s0 * v1 + K).
        if (o.op == 288 || o.op == 289) {
            Source state;
            const unsigned src0 = source(state, true, false);
            vop2(o.op - 256, dst, src0, vread(true));
            code.push_back(random.smallFloat());
            return;
        }
        // v_mac_f32 has no VOP3 form here: dst += s0 * v1.
        const bool shortForm = o.op == 287 || (!wide && !pairs && o.op != 299 && o.op != 136 && (o.op < 320 || o.op >= 384) && random.chance(40));
        Source state;
        if (shortForm) {
            if (carryIn || select) state.sgpr = true; // VCC is read
            const bool in = o.floatIn || o.op == 256 || o.op == 385;
            const unsigned src0 = pairs ? vpair() : source(state, in, true);
            if (o.op >= 384) vop1(o.op - 384, dst, src0);
            else if (compare) vopc(o.op, src0, vread(in));
            else vop2(o.op - 256, dst, src0, vread(in));
            if (state.literal) code.push_back(state.value);
            return;
        }
        if (carryIn || select) state.sgpr = true;
        unsigned src[3] = {0, 0, 0};
        for (unsigned k = 0; k < o.arity; ++k) {
            if (pairs || (wide && k == 2)) {
                const unsigned r = random.below(10);
                src[k] = r < 8 || state.sgpr ? vpair() : (state.sgpr = true, 16 + 2 * random.below(4));
            } else if (o.op == 299 && k == 1) src[k] = random.chance(50) ? 129 + random.below(8) : 193 + random.below(8);
            else if (o.op == 136 && k == 1) { src[k] = state.sgpr ? vread(false) : 16 + random.below(8); state.sgpr = true; }
            else src[k] = source(state, o.floatIn || o.op == 256 || o.op == 385, false);
        }
        if (carryIn || select) src[2] = vcc;
        unsigned abs = 0, neg = 0, clamp = 0, omod = 0;
        if (o.floatIn && random.chance(30)) { abs = random.below(8) & ((1u << o.arity) - 1); neg = random.below(8) & ((1u << o.arity) - 1); }
        if (o.floatOut && random.chance(15)) clamp = 1;
        if (o.floatOut && random.chance(15)) omod = 1 + random.below(3);
        if (compare) vop3(o.op, vcc, src[0], src[1], 0, abs, neg);
        else if (carry || wide) vop3(o.op, dst | vcc << 8, src[0], src[1], src[2]);
        else vop3(o.op, dst, src[0], src[1], src[2], abs, neg, clamp, omod);
    };
    // Control flow (programs 2 and 3 of every 4): if/else regions on a VCC
    // compare (s_and_saveexec_b64, s_andn2_b64 for the else part, an optional
    // s_cbranch_execz over each part, EXEC restored), nested once, and loops
    // of one to four iterations per lane (v16 counts down; s_and_b64 drops
    // the lanes done; s_cbranch_execnz). Inside them only vector instructions:
    // a translated lane decides each branch alone, which stores the same
    // vector results. VCC and SCC are not defined per lane after one (a
    // skipped part leaves this lane's VCC as it was, where the wave's
    // compares clear it), so a compare redefines VCC after each region, and
    // an s_cmp SCC after each outermost one.
    const bool shared = randomShared(program) && !pixel, branches = (program & 2) != 0;
    auto branch = [&](unsigned op) { code.push_back(0xbf800000u | op << 16); return code.size() - 1; };
    auto patch = [&](std::size_t at, std::size_t target) { code[at] |= std::uint16_t(std::int16_t(std::ptrdiff_t(target) - std::ptrdiff_t(at) - 1)); };
    auto condition = [&] { // v_cmp_{lt,eq,le,gt,ne,ge} of two lane values into VCC
        const unsigned cond = 1 + random.below(6);
        const unsigned op = floats ? cond : (random.chance(50) ? 128 : 192) + cond;
        const unsigned a = vread(true);
        vopc(op, a, vread(true));
    };
    auto redefine = [&] { code.push_back(0xbf060000u | 17u << 8 | 16u); }; // s_cmp_eq_u32 s16, s17: SCC
    std::function<void(unsigned)> region;
    std::function<void()> phase; // LDS programs, below
    auto body = [&](unsigned level) {
        const unsigned count = 2 + random.below(9);
        for (unsigned k = 0; k < count && emitted < limit; ++k) {
            if (level < 2 && random.chance(10)) region(level);
            else if (shared && random.chance(12)) phase();
            else alu(false);
        }
    };
    region = [&](unsigned level) {
        const unsigned save = 26 + 2 * level;
        condition();
        code.push_back(0xbe800000u | save << 16 | 36u << 8 | vcc);        // s_and_saveexec_b64 s[save:save+1], vcc
        const bool skip = random.chance(50);
        std::size_t over = skip ? branch(8) : 0;                          // s_cbranch_execz
        body(level + 1);
        if (random.chance(40)) {
            if (skip) patch(over, code.size());
            code.push_back(0x80000000u | 21u << 23 | 126u << 16 | 126u << 8 | save); // s_andn2_b64 exec, s[save:save+1], exec
            over = skip ? branch(8) : 0;
            body(level + 1);
        }
        if (skip) patch(over, code.size());
        code.push_back(0xbefe0400u | save);                               // s_mov_b64 exec, s[save:save+1]
        condition();                                                      // VCC for what follows, inside a loop or region too
    };
    auto loop = [&] {
        vop2(27, 16, 131, 256);                                           // v_and_b32 v16, 3, v0
        code.push_back(0xbe9e047eu);                                      // s_mov_b64 s[30:31], exec
        const std::size_t top = code.size();
        body(1);
        vop3(323, 16, 272, 129, 193);                                     // v_mad_u32_u24 v16, v16, 1, -1
        vop3(134, 34, 272, 128, 0);                                       // v_cmp_ge_i32 s[34:35], v16, 0
        code.push_back(0x80000000u | 15u << 23 | 126u << 16 | 34u << 8 | 126u); // s_and_b64 exec, exec, s[34:35]
        patch(branch(9), top);                                            // s_cbranch_execnz
        code.push_back(0xbefe041eu);                                      // s_mov_b64 exec, s[30:31]
    };
    // LDS phases (shared programs), each ending at s_barrier, so that no
    // word is written by one lane and read or written by another between two
    // barriers: a lane writes its own 16 bytes at v19 = 16 * lane (dwords,
    // pairs, bytes, shorts, returning atomics); or reads another lane's at
    // v20 = 16 * (lane ^ m); or all lanes apply one commutative atomic to the
    // 16 shared words at v21 = 1024 + 4 * (lane & 15), read back after (any of
    // the 32 words from there).
    auto ds = [&](unsigned op, unsigned addr, unsigned data0, unsigned data1, unsigned dst, unsigned off0, unsigned off1 = 0) {
        code.push_back(0xd8000000u | op << 18 | off1 << 8 | off0);
        code.push_back(dst << 24 | data1 << 16 | data0 << 8 | addr);
    };
    auto barrier = [&] { code.push_back(0xbf8c007fu); code.push_back(0xbf8a0000u); }; // s_waitcnt lgkmcnt(0), s_barrier
    if (shared) {
        vop2(26, 19, 132, 256);                                // v_lshlrev_b32 v19, 4, v0
        vop2(27, 21, 143, 256); vop2(26, 21, 130, 277);        // v21 = 4 * (v0 & 15)
        vop2(28, 21, lit, 277); code.push_back(0x400);         // v_or_b32 v21, 0x400, v21
        // LDS starts undefined (on the GPU as on a PS4; the interpreter's is
        // zeros): every word a program may read is cleared first, the lanes'
        // 16 bytes and the 32 words from 1024 (atomics and their read-back).
        vop1(1, 22, 128); vop1(1, 23, 128);                    // v[22:23] = 0
        vop2(27, 24, 159, 256); vop2(26, 24, 130, 280);        // v24 = 4 * (v0 & 31)
        vop2(28, 24, lit, 280); code.push_back(0x400);         // v_or_b32 v24, 0x400, v24
        ds(77, 19, 22, 0, 0, 0); ds(77, 19, 22, 0, 0, 8);      // ds_write_b64 v19, v[22:23] offset:0 and 8
        ds(13, 24, 22, 0, 0, 0);                               // ds_write_b32 v24, v22
        barrier();
    }
    phase = [&] {
        const unsigned kind = random.below(3), count = 1 + random.below(3);
        if (kind == 0) {
            for (unsigned k = 0; k < count; ++k) {
                static const unsigned ops[] = {13, 14, 30, 31, 77, 32, 48};
                const unsigned op = ops[random.below(7)];
                const unsigned a = vread() - 256, b = vread() - 256, pair = vpair() - 256, dst = vgpr() - 256;
                if (op == 13) ds(op, 19, a, 0, 0, 4 * random.below(4));
                else if (op == 14) { const unsigned first = random.below(4); ds(op, 19, a, b, 0, first, (first + 1 + random.below(3)) & 3); }
                else if (op == 30) ds(op, 19, a, 0, 0, random.below(16));
                else if (op == 31) ds(op, 19, a, 0, 0, 2 * random.below(8));
                else if (op == 77) ds(op, 19, pair, 0, 0, 8 * random.below(2));
                else if (op == 32) ds(op, 19, a, 0, dst, 4 * random.below(4));  // ds_add_rtn_u32
                else ds(op, 19, a, b, dst, 4 * random.below(4));                // ds_cmpst_rtn_b32
            }
        } else if (kind == 1) {
            vop2(29, 20, 128 + 1 + random.below(63), 256);     // v_xor_b32 v20, m, v0
            vop2(26, 20, 132, 276);                            // v_lshlrev_b32 v20, 4, v20
            for (unsigned k = 0; k < count; ++k) {
                static const unsigned ops[] = {54, 55, 57, 58, 59, 60, 118};
                const unsigned op = ops[random.below(7)];
                const unsigned dst = vgpr() - 256, pair = vpair() - 256;
                if (op == 54) ds(op, 20, 0, 0, dst, 4 * random.below(4));
                else if (op == 55) { const unsigned first = random.below(4); ds(op, 20, 0, 0, pair, first, random.below(4)); }
                else if (op == 57 || op == 58) ds(op, 20, 0, 0, dst, random.below(16));
                else if (op == 59 || op == 60) ds(op, 20, 0, 0, dst, 2 * random.below(8));
                else ds(op, 20, 0, 0, pair, 8 * random.below(2));
            }
        } else {
            static const unsigned ops[] = {0, 5, 6, 7, 8, 9, 10, 11}; // add, min/max (signed, unsigned), and, or, xor
            const unsigned op = ops[random.below(8)], data = vread() - 256;
            ds(op, 21, data, 0, 0, 0);
            barrier();
            const unsigned dst = vgpr() - 256;
            ds(54, 21, 0, 0, dst, 4 * random.below(16));
        }
        barrier();
    };
    while (emitted < limit) {
        const unsigned r = branches || shared ? random.below(100) : 100;
        if (shared && r < 8) phase();
        else if (branches && r < (shared ? 11u : 3u)) { loop(); condition(); redefine(); }
        else if (branches && r < (shared ? 17u : 9u)) { region(0); redefine(); }
        else alu(true);
    }
    // Image probes (compute programs): a 2D image over randomSource (format,
    // size, pitch, tiling and DST_SEL drawn per program), in s[44:51], read by
    // image_load or image_load_mip at (lane & 15, lane >> 4), then sampled
    // (point or bilinear filter, wrap, mirror or clamp, S# in s[52:55]) at a
    // fractional coordinate per lane, scaled and offset so that it also falls
    // outside [0, 1]. The results (v46..v53) are stored as words 22-29 and
    // never read by the program.
    if (!pixel) {
        struct ImageFormat { unsigned dfmt, nfmt, bytes; };
        static const ImageFormat formats[] = {
            {1, 0, 1}, {1, 1, 1}, {1, 4, 1}, {1, 5, 1}, {1, 9, 1}, {2, 0, 2}, {2, 1, 2}, {2, 4, 2}, {2, 5, 2}, {2, 7, 2},
            {3, 0, 2}, {3, 4, 2}, {3, 9, 2}, {4, 4, 4}, {4, 5, 4}, {4, 7, 4}, {5, 0, 4}, {5, 1, 4}, {5, 4, 4}, {5, 7, 4},
            {10, 0, 4}, {10, 1, 4}, {10, 4, 4}, {10, 5, 4}, {10, 9, 4}, {11, 4, 8}, {11, 7, 8}, {12, 0, 8}, {12, 4, 8},
            {12, 7, 8}, {14, 4, 16}, {14, 7, 16}, {16, 0, 2}, {9, 0, 4}, {6, 7, 4}, {7, 7, 4}};
        const ImageFormat f = formats[random.below(sizeof formats / sizeof formats[0])];
        static const unsigned tilings[] = {8, 8, 8, 5, 9, 13};
        const unsigned tiling = tilings[random.below(6)];
        const bool micro = tiling != 8;
        const unsigned width = 1 + random.below(16);
        const unsigned pitch = micro ? (width + 7) & ~7u : width + random.below(4);
        unsigned height = 1 + random.below(16);
        const unsigned rows = 4096 / (pitch * f.bytes); // that fit in randomSource
        if (micro) height = std::min(height, rows & ~7u); else height = std::min(height, rows);
        unsigned select = 0;
        static const unsigned selects[] = {0, 1, 4, 5, 6, 7};
        for (unsigned c = 0; c < 4; ++c) select |= selects[random.below(6)] << (3 * c);
        const std::uint32_t image[8] = {std::uint32_t(randomSource >> 8), f.dfmt << 20 | f.nfmt << 26, (width - 1) | (height - 1) << 14,
                                        select | tiling << 20 | 9u << 28, (pitch - 1) << 13, 0, 0, 0};
        static const unsigned clamps[] = {0, 1, 2};
        const unsigned clampX = clamps[random.below(3)], clampY = clamps[random.below(3)];
        // GPU form: bilinear only where texels lie in [-1, 1] (UNORM, SNORM,
        // sRGB): weights summed in another order differ by more than a few
        // ULP of the result when large texels cancel.
        unsigned filter = random.below(2);
        if (gpu && f.nfmt != 0 && f.nfmt != 1 && f.nfmt != 9) filter = 0;
        const std::uint32_t sampler[4] = {clampX | clampY << 3, 0, filter << 20 | filter << 22, 0};
        for (unsigned k = 0; k < 8; ++k) { code.push_back(0xbe800000u | (44 + k) << 16 | 3u << 8 | lit); code.push_back(image[k]); }
        for (unsigned k = 0; k < 4; ++k) { code.push_back(0xbe800000u | (52 + k) << 16 | 3u << 8 | lit); code.push_back(sampler[k]); }
        for (unsigned k = 46; k <= 53; ++k) vop1(1, k, 128);   // v46..v53 = 0 (what a dmask leaves)
        vop1(1, 41, 273);                                      // v_mov_b32 v41, v17: x
        vop2(22, 42, 132, 256);                                // v_lshrrev_b32 v42, 4, v0: y
        vop1(1, 43, 128);                                      // v43 = 0: mip
        const unsigned dmask = 1 + random.below(15), loadOp = random.below(2); // image_load, image_load_mip
        code.push_back(0xf0000000u | dmask << 8 | loadOp << 18);
        code.push_back(11u << 16 | 46u << 8 | 41u);
        static const float scales[] = {1.0f / 16, 1.3f / 16, 0.7f / 16, 2.5f / 16};
        static const float offsets[] = {1.0f / 32, -0.2f, 0.47f, -1.3f};
        for (unsigned k = 0; k < 2; ++k) {                     // v44 = x * scale + offset, v45 = y * scale + offset
            const unsigned to = 44 + k, from = k ? 42 : 41;
            vop1(6, to, 256 + from);                           // v_cvt_f32_u32
            vop2(8, to, lit, 256 + to); code.push_back(bits(scales[random.below(4)]));  // v_mul_f32
            vop2(3, to, lit, 256 + to); code.push_back(bits(offsets[random.below(4)])); // v_add_f32
        }
        code.push_back(0xf0000000u | (1 + random.below(15)) << 8 | 32u << 18); // image_sample
        code.push_back(13u << 21 | 11u << 16 | 50u << 8 | 44u);
    }
    // Results: v1..v12, s16..s23, s24 = SCC, then this lane's VCC bit.
    unsigned offset = 0;
    auto store = [&](unsigned reg) { code.push_back(0xe0702000u | offset); code.push_back(0x80010000u | reg << 8); offset += 4; };
    if (pixel) { // exp mrt0..mrt5: v1..v12, then copies of s16..s24 and the VCC bit in v29..v38
        code.push_back(0x85188081u);                           // s_cselect_b32 s24, 1, 0
        code.push_back(0x80000000u | 15u << 23 | 126u << 16 | 40u << 8 | 126u); // s_and_b64 exec, exec, s[40:41]
        for (unsigned k = 16; k <= 24; ++k) vop1(1, 29 + (k - 16), k);
        vop3(256, 38, 128, 129, vcc);                          // v_cndmask_b32 v38, 0, 1, vcc
        const unsigned first[6] = {1, 5, 9, 29, 33, 37};
        for (unsigned t = 0; t < 6; ++t) {
            const unsigned r = first[t], r3 = t == 5 ? 13 : r + 3, r2 = t == 5 ? 13 : r + 2;
            code.push_back(0xf8000000u | (t == 5 ? 1u << 11 | 1u << 12 : 0u) | t << 4 | 15u); // done and vm on the last
            code.push_back(r3 << 24 | r2 << 16 | (r + 1) << 8 | r);
        }
        code.push_back(0xbf810000);                            // s_endpgm
        std::uint64_t at = randomCS;
        for (const auto w : code) { arena.put(at, w); at += 4; }
        return;
    }
    for (unsigned k = 1; k <= 12; ++k) store(k);
    code.push_back(0x85188081u);                               // s_cselect_b32 s24, 1, 0
    for (unsigned k = 16; k <= 24; ++k) { vop1(1, 13, k); store(13); }
    vop3(256, 13, 128, 129, vcc); store(13);                   // v_cndmask_b32 v13, 0, 1, vcc
    for (unsigned k = 46; k <= 53; ++k) store(k);              // the image probes
    code.push_back(0xbf810000);                                // s_endpgm
    std::uint64_t at = randomCS;
    for (const auto w : code) { arena.put(at, w); at += 4; }
}

} // namespace gcn_test
