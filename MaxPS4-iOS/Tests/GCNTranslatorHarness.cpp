// Stage 2 of the translator test: compiles the functions stage 1 generated
// (GCN_GENERATED, a quoted path) as C++ and checks every lane against the
// GCN interpreter on the same programs and guest memory.
#include "../Native/GCNShaderRuntime.hpp"
#include "GCNTestPrograms.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

namespace maxps4::gpu::gcnrt {
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif
#include GCN_GENERATED
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
}
using namespace maxps4::gpu;
using namespace gcn_test;
namespace rt = maxps4::gpu::gcnrt;
namespace {
bool same(float a, float b) { return a == b || (std::isnan(a) && std::isnan(b)); }
rt::GCNMemory window(const Arena& arena) { return {arena.bytes.data(), Arena::start, arena.bytes.size()}; }
}
int main() {
    Arena arena;
    loadEmbeddedVS(arena); loadQuadPS(arena); loadFetchVS(arena); loadResinfoVS(arena);
    const rt::GCNMemory M = window(arena);
    rt::GCNQuad unusedQuad;
    // Vertex programs: one lane per vertex, against one interpreter wave.
    {
        GCNWave wave(arena.memory, 3);
        for (unsigned lane = 0; lane < 3; ++lane) wave.v(0, lane) = lane;
        assert(wave.run(embeddedVS));
        for (unsigned lane = 0; lane < 3; ++lane) {
            rt::GCNLane L;
            L.vinit[0] = lane;
            rt::vs_embedded(L, M, unusedQuad);
            for (unsigned c = 0; c < 4; ++c) {
                assert(same(L.pos[c], gcn_detail::f32(wave.exports[0].value[c][lane])));
                assert(same(L.param[0][c], gcn_detail::f32(wave.exports[1].value[c][lane])));
            }
        }
    }
    {
        GCNWave wave(arena.memory, 4);
        wave.s[0] = std::uint32_t(fetchShader); wave.s[2] = std::uint32_t(vertexTable);
        for (unsigned lane = 0; lane < 4; ++lane) wave.v(0, lane) = lane;
        assert(wave.run(fetchVS));
        for (unsigned lane = 0; lane < 4; ++lane) {
            rt::GCNLane L;
            L.user[0] = std::uint32_t(fetchShader); L.user[2] = std::uint32_t(vertexTable);
            L.vinit[0] = lane;
            rt::vs_fetch(L, M, unusedQuad);
            for (unsigned c = 0; c < 4; ++c) {
                assert(same(L.pos[c], gcn_detail::f32(wave.exports[0].value[c][lane])));
                assert(same(L.param[0][c], gcn_detail::f32(wave.exports[1].value[c][lane])));
            }
        }
        // Spot check against the known data, not only the interpreter.
        rt::GCNLane L; L.user[0] = std::uint32_t(fetchShader); L.user[2] = std::uint32_t(vertexTable); L.vinit[0] = 2;
        rt::vs_fetch(L, M, unusedQuad);
        assert(L.pos[0] == 5 && L.pos[1] == 6 && L.param[0][0] == 5 * 9 + 6);
        // A fetch shader below the VS (Mortal Kombat: Legacy Kollection): the
        // program still starts at its own first block.
        rt::GCNLane B; B.user[0] = std::uint32_t(fetchShaderBelow); B.user[2] = std::uint32_t(vertexTable); B.vinit[0] = 2;
        rt::vs_fetch_below(B, M, unusedQuad);
        assert(B.pos[0] == 5 && B.pos[1] == 6 && B.param[0][0] == 5 * 9 + 6);
        // The same program on copies of two ranges only (the V# table, then the
        // vertices) packed at other offsets, as the Metal renderer feeds the GPU.
        std::vector<unsigned char> packed(0x100 + 0x40, 0);
        std::memcpy(packed.data(), arena.bytes.data() + (vertexTable - Arena::start), 16);
        std::memcpy(packed.data() + 0x100, arena.bytes.data() + (0x10e00 - Arena::start), 48);
        const rt::ulong ranges[6] = {vertexTable, 16, 0, 0x10e00, 48, 0x100};
        rt::GCNMemory P{packed.data(), 0, 0, ranges, 2};
        rt::GCNLane R; R.user[0] = std::uint32_t(fetchShader); R.user[2] = std::uint32_t(vertexTable); R.vinit[0] = 2;
        rt::vs_fetch(R, P, unusedQuad);
        assert(R.pos[0] == 5 && R.pos[1] == 6 && R.param[0][0] == 5 * 9 + 6);
        // Outside every range reads zero.
        assert(rt::gcn_ld32(P, 0x10e00 + 48) == 0 && rt::gcn_ld32(P, Arena::start) == 0);
    }
    // The VS without its loop, blocks in order (the fetch shader above and
    // below it), against the interpreter.
    {
        Arena straight;
        loadStraightFetchVS(straight);
        const rt::GCNMemory S = window(straight);
        for (const auto shader : {fetchShader, fetchShaderBelow}) {
            GCNWave wave(straight.memory, 3);
            wave.s[0] = std::uint32_t(shader); wave.s[2] = std::uint32_t(vertexTable);
            for (unsigned lane = 0; lane < 3; ++lane) wave.v(0, lane) = lane;
            assert(wave.run(fetchVS));
            for (unsigned lane = 0; lane < 3; ++lane) {
                rt::GCNLane L;
                L.user[0] = std::uint32_t(shader); L.user[2] = std::uint32_t(vertexTable); L.vinit[0] = lane;
                if (shader == fetchShader) rt::vs_straight(L, S, unusedQuad); else rt::vs_straight_below(L, S, unusedQuad);
                for (unsigned c = 0; c < 4; ++c) {
                    assert(same(L.pos[c], gcn_detail::f32(wave.exports[0].value[c][lane])));
                    assert(same(L.param[0][c], gcn_detail::f32(wave.exports[1].value[c][lane])));
                }
                if (lane == 2) assert(L.pos[0] == 5 && L.param[0][0] == 5 * 3 + 6);
            }
        }
    }
    // image_get_resinfo per mip level (the lane), against the interpreter.
    {
        GCNWave wave(arena.memory, 4);
        for (unsigned n = 0; n < 8; ++n) wave.s[n] = resinfoSgprs[n];
        for (unsigned lane = 0; lane < 4; ++lane) wave.v(0, lane) = lane;
        assert(wave.run(resinfoVS));
        for (unsigned lane = 0; lane < 4; ++lane) {
            rt::GCNLane L;
            for (unsigned n = 0; n < 8; ++n) L.user[n] = resinfoSgprs[n];
            L.vinit[0] = lane;
            rt::vs_resinfo(L, M, unusedQuad);
            for (unsigned c = 0; c < 4; ++c) assert(gcn_detail::u32(L.pos[c]) == wave.exports[0].value[c][lane]);
            const std::uint32_t expected[4] = {std::max(1024u >> lane, 1u), std::max(512u >> lane, 1u), 1, 4};
            for (unsigned c = 0; c < 4; ++c) assert(wave.exports[0].value[c][lane] == expected[c]);
        }
    }
    // The pixel quad: four lanes on four threads in lockstep, lane 3 a helper.
    {
        GCNWave wave(arena.memory, 4);
        for (unsigned n = 0; n < 16; ++n) wave.s[n] = quadSgprs[n];
        wave.setExec(0x7);
        for (unsigned lane = 0; lane < 4; ++lane) { wave.v(0, lane) = bits(quadI[lane]); wave.v(1, lane) = 0; }
        wave.attribute = [](unsigned, unsigned chan) { return quadPlanes[chan & 1]; };
        assert(wave.run(quadPS));
        rt::GCNQuad quad;
        rt::GCNLane lanes[4];
        std::thread threads[4];
        for (unsigned lane = 0; lane < 4; ++lane) {
            rt::GCNLane& L = lanes[lane];
            for (unsigned n = 0; n < 16; ++n) L.user[n] = quadSgprs[n];
            L.vinit[0] = bits(quadI[lane]); L.vinit[1] = 0;
            L.exec = lane != 3; L.quadLane = lane;
            for (unsigned c = 0; c < 2; ++c) L.plane[0][c] = {quadPlanes[c].p0, quadPlanes[c].p10, quadPlanes[c].p20};
            threads[lane] = std::thread([&, lane] { rt::ps_quad(lanes[lane], M, quad); });
        }
        for (auto& t : threads) t.join();
        const GCNExport& ddx = wave.exports[0];
        const GCNExport& color = wave.exports[1];
        for (unsigned lane = 0; lane < 4; ++lane) {
            const rt::GCNLane& L = lanes[lane];
            const bool live = (color.mask >> lane) & 1;
            assert(L.killed == !live && ((L.colorWritten & 1) != 0) == live && ((L.colorWritten & 2) != 0) == live);
            if (!live) continue;
            assert(same(L.color[1][0], gcn_detail::f32(ddx.value[0][lane])));
            const float expected[4] = {gcn_detail::f16(color.value[0][lane] & 0xffff), gcn_detail::f16(color.value[0][lane] >> 16),
                                       gcn_detail::f16(color.value[1][lane] & 0xffff), gcn_detail::f16(color.value[1][lane] >> 16)};
            for (unsigned c = 0; c < 4; ++c) assert(same(L.color[0][c], expected[c]));
        }
        assert(lanes[0].color[0][0] == 1.0f && lanes[0].color[0][1] == 0.5f && lanes[1].color[0][1] == 1.0f);
    }
    // A nonuniform 3x2 texture distinguishes all four taps. A negative
    // offset and comparison exercise the compare form's address registers.
    {
        loadGatherPS(arena);
        GCNWave wave(arena.memory, 4);
        std::copy_n(gatherSgprs, 12, wave.s.begin());
        rt::GCNLane lanes[4];
        for (unsigned lane = 0; lane < 4; ++lane) {
            const float u = (lane & 1) ? 2.0f / 3.0f : 1.0f / 3.0f;
            const std::uint32_t coords[6] = {bits(u), bits(0.5f), 63u, bits(0.5f), bits(u), bits(0.5f)};
            std::copy_n(gatherSgprs, 12, lanes[lane].user);
            const std::uint32_t depthCoords[3] = {bits(0.75f), bits(u), bits(0.25f)};
            for (unsigned reg = 0; reg < 3; ++reg)
                wave.v(6 + reg, lane) = lanes[lane].vinit[6 + reg] = depthCoords[reg];
            const std::uint32_t offsetCoords[6] = {0x3f01u, bits(0.25f), bits(0.75f),
                                                   0x3f01u, bits(0.75f), bits(1.5f)};
            for (unsigned reg = 0; reg < 6; ++reg)
                wave.v(16 + reg, lane) = lanes[lane].vinit[16 + reg] = offsetCoords[reg];
            for (unsigned reg = 0; reg < 6; ++reg)
                wave.v(reg, lane) = lanes[lane].vinit[reg] = coords[reg];
        }
        assert(wave.run(gatherPS) && wave.exports.size() == 4);
        for (unsigned lane = 0; lane < 4; ++lane) {
            rt::ps_gather(lanes[lane], M, unusedQuad);
            for (unsigned target = 0; target < 2; ++target)
                for (unsigned c = 0; c < 4; ++c)
                    assert(same(lanes[lane].color[target][c], gcn_detail::f32(wave.exports[target].value[c][lane])));
            for (unsigned c = 0; c < 4; ++c) {
                const float value = lanes[lane].color[2][c];
                assert(std::fabs(value - gcn_detail::f32(wave.exports[2].value[c][lane])) < 1e-6f);
                assert(std::lround(value * 255) == 75); // 25% of texel 105, 75% of texel 65
                const float shadow = lanes[lane].color[3][c];
                assert(same(shadow, gcn_detail::f32(wave.exports[3].value[c][lane])));
                assert(shadow == ((lane & 1) ? 1.0f : 0.5f));
            }
        }
        const unsigned expected[4] = {145, 185, 65, 25};
        for (unsigned c = 0; c < 4; ++c)
            assert(std::lround(lanes[0].color[0][c] * 255) == expected[c]);
        assert(lanes[1].color[1][0] == 1 && lanes[1].color[1][1] == 1 &&
               lanes[1].color[1][2] == 0 && lanes[1].color[1][3] == 0);
    }
    // Integer texels reach the result buffer verbatim, including bit patterns
    // that cannot travel through a numerical or bit-cast float intermediate.
    for (const auto& layout : integerImageFormats) for (unsigned number : {4u, 5u}) for (unsigned tiling : {8u, 13u}) {
        Arena interpreted, translated;
        std::uint32_t user[12];
        const auto expected = loadIntegerImageCS(interpreted, layout, number, tiling, user);
        loadIntegerImageCS(translated, layout, number, tiling, user);
        GCNWave wave(interpreted.memory, 4);
        std::copy_n(user, 12, wave.s.begin());
        for (unsigned lane = 0; lane < 4; ++lane) wave.v(0, lane) = lane;
        assert(wave.run(imageLoadCS));
        for (unsigned lane = 0; lane < 4; ++lane) {
            rt::GCNLane L;
            std::copy_n(user, 12, L.user);
            L.vinit[0] = lane;
            rt::cs_image_load(L, window(translated), unusedQuad);
        }
        std::uint32_t cpu[8]{}, generated[8]{};
        assert(interpreted.memory.read(imageLoadOutput, cpu, sizeof cpu));
        assert(translated.memory.read(imageLoadOutput, generated, sizeof generated));
        assert(std::equal(std::begin(cpu), std::end(cpu), expected.begin()));
        assert(std::equal(std::begin(generated), std::end(generated), expected.begin()));
    }
    // Compute: two groups of 32 threads; the stores leave identical memory.
    {
        Arena interpreted, translated;
        loadComputeCS(interpreted); loadComputeCS(translated);
        const rt::GCNMemory T = window(translated);
        for (unsigned group = 0; group < 2; ++group) {
            GCNWave wave(interpreted.memory, 32);
            for (unsigned k = 0; k < 16; ++k) wave.s[k] = computeSgprs[k];
            wave.s[16] = group;
            for (unsigned lane = 0; lane < 32; ++lane) wave.v(0, lane) = lane;
            assert(wave.run(computeCS));
            for (unsigned lane = 0; lane < 32; ++lane) {
                rt::GCNLane L;
                for (unsigned k = 0; k < 16; ++k) L.user[k] = computeSgprs[k];
                L.user[16] = group; L.vinit[0] = lane;
                rt::cs_copy(L, T, unusedQuad);
            }
        }
        assert(interpreted.bytes == translated.bytes);
        // Record 33 (group 1, thread 1): z = (237 % 13) / 8 - 0.25 = 0.125, so 32 of 255.
        assert(translated.bytes[computeBuffer + 4 * 33 + 2 - Arena::start] == 32);
        // Pixel (1, 1) of the image holds the same record; x = 8 and beyond are outside it.
        assert(translated.bytes[computeImage + 4 * (8 + 1) + 2 - Arena::start] == 32);
        assert(translated.bytes[computeImage + 4 * 64 - Arena::start] == 0);
    }
    // LDS through the interpreter, one wave per group: each thread stores
    // its neighbour's id (n ^ 1). Translated, one lane per call: a lane reads
    // the LDS words it wrote itself (the GPU test exchanges across threads).
    {
        Arena interpreted;
        loadLdsCS(interpreted);
        for (unsigned group = 0; group < 2; ++group) {
            GCNWave wave(interpreted.memory, 32);
            for (unsigned k = 0; k < 16; ++k) wave.s[k] = computeSgprs[k];
            wave.s[16] = group;
            for (unsigned lane = 0; lane < 32; ++lane) wave.v(0, lane) = lane;
            assert(wave.run(ldsCS));
        }
        for (unsigned n = 0; n < 64; ++n) {
            std::uint32_t got; std::memcpy(&got, interpreted.bytes.data() + computeBuffer + 4 * n - Arena::start, 4);
            assert(got == ((n & 31) ^ 1));
        }
        Arena translated;
        loadLdsCS(translated);
        const rt::GCNMemory T = window(translated);
        std::uint32_t lds[32] = {};
        for (unsigned lane = 0; lane < 32; lane += 2) lds[lane + 1] = 100 + lane; // what lane n ^ 1 would write
        for (unsigned lane = 0; lane < 32; lane += 2) {
            rt::GCNLane L;
            for (unsigned k = 0; k < 16; ++k) L.user[k] = computeSgprs[k];
            L.user[16] = 0; L.vinit[0] = lane;
            rt::cs_lds(L, T, unusedQuad, lds, sizeof lds);
        }
        for (unsigned lane = 0; lane < 32; lane += 2) {
            std::uint32_t got; std::memcpy(&got, translated.bytes.data() + computeBuffer + 4 * lane - Arena::start, 4);
            assert(got == 100 + lane && lds[lane] == lane);
        }
    }
    // A store to a macro-tiled image (tile mode 14) is linear, rows of
    // `pitch` texels, as the renderer copies colour targets in and out of a
    // kernel's memory; a compute load reads it back the same way.
    {
        Arena image;
        const rt::GCNMemory T = window(image);
        constexpr std::uint64_t base = Arena::start + 0x1000;
        constexpr unsigned width = 6, height = 4, pitch = 8;
        rt::GCNRes8 t{{std::uint32_t(base >> 8), std::uint32_t(base >> 40) | 10u << 20, (width - 1) | (height - 1) << 14,
                       4u | 5u << 3 | 6u << 6 | 7u << 9 | 14u << 20 | 9u << 28, (pitch - 1) << 13, 0, 0, 0}};
        auto bits = [](float f) { std::uint32_t u; std::memcpy(&u, &f, 4); return u; };
        rt::gcn_image_store(T, t, 3, 2, rt::uint4(bits(1.0f), bits(0.0f), bits(0.5f), bits(1.0f)), 15u);
        const std::uint8_t* texel = image.bytes.data() + (base - Arena::start) + (2 * pitch + 3) * 4;
        assert(texel[0] == 255 && texel[1] == 0 && texel[2] == 128 && texel[3] == 255);
        const rt::float4 back = rt::gcn_image_load_linear(T, t, 3, 2);
        assert(back[0] == 1.0f && back[1] == 0.0f && std::fabs(back[2] - 128.0f / 255.0f) < 1e-6f && back[3] == 1.0f);
        // Outside the image: nothing stored.
        rt::gcn_image_store(T, t, width, 0, rt::uint4(bits(1.0f), 0u, 0u, 0u), 15u);
        assert(image.bytes[(base - Arena::start) + width * 4] == 0);
    }
    // cs_bits: each result against the value worked out by hand (bitsExpected),
    // translated and through the interpreter.
    {
        Arena memory, interpreted;
        const rt::GCNMemory T = window(memory);
        rt::GCNLane L;
        for (unsigned k = 0; k < 16; ++k) L.user[k] = computeSgprs[k];
        rt::cs_bits(L, T, unusedQuad);
        loadBitsCS(interpreted);
        GCNWave wave(interpreted.memory, 1);
        for (unsigned k = 0; k < 16; ++k) wave.s[k] = computeSgprs[k];
        if (!wave.run(bitsCS)) { std::printf("FAIL cs_bits interpreted: %s\n", wave.error.c_str()); return 1; }
        for (unsigned n = 0; n < sizeof bitsExpected / sizeof bitsExpected[0]; ++n) {
            std::uint32_t got, by; std::memcpy(&got, memory.bytes.data() + computeBuffer + 4 * n - Arena::start, 4);
            std::memcpy(&by, interpreted.bytes.data() + computeBuffer + 4 * n - Arena::start, 4);
            if (got != bitsExpected[n]) { std::printf("FAIL cs_bits result %u: 0x%x, not 0x%x\n", n, got, bitsExpected[n]); return 1; }
            if (by != bitsExpected[n]) { std::printf("FAIL cs_bits interpreted result %u: 0x%x, not 0x%x\n", n, by, bitsExpected[n]); return 1; }
        }
    }
    // A 3D image (TYPE 10) of two 4x4 slices, red then blue: the depth
    // coordinate blends them when filtered, picks one at a slice's centre; a 2D
    // T# of the same memory ignores it.
    {
        Arena volume;
        const rt::GCNMemory T = window(volume);
        constexpr std::uint64_t base = Arena::start + 0x2000;
        for (unsigned n = 0; n < 16; ++n) { volume.put(base + 4 * n, 0xff0000ffu); volume.put(base + 256 + 4 * n, 0xffff0000u); }
        rt::GCNRes8 t{{std::uint32_t(base >> 8), 10u << 20, 3u | 3u << 14, 0xa0800facu, 1u | 3u << 13, 0, 0, 0}};
        const rt::GCNRes4 s{{2u | 2u << 3, 0, 0x500000u, 0}};
        const rt::float4 middle = rt::gcn_sample(T, t, s, false, 0.5f, 0.5f, 0.5f), front = rt::gcn_sample(T, t, s, false, 0.5f, 0.5f, 0.25f);
        assert(std::fabs(middle[0] - 0.5f) < 1e-6f && middle[1] == 0.0f && std::fabs(middle[2] - 0.5f) < 1e-6f && middle[3] == 1.0f);
        assert(front[0] == 1.0f && front[2] == 0.0f);
        t.d[3] = 0x90800facu; // the same memory as a 2D image
        const rt::float4 flat = rt::gcn_sample(T, t, s, false, 0.5f, 0.5f, 0.75f);
        assert(flat[0] == 1.0f && flat[2] == 0.0f);
    }
    std::puts("PASS GCN translator stage 2: translated C++ matches the interpreter lane for lane (VS, fetch VS, pixel quad, compute stores, tiled image store, LDS, 64-bit scalar and bit instructions, 3D images)");
}
