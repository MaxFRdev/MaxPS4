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
#include <vector>

namespace maxps4::gpu::gcnrt {
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wtautological-compare" // random programs compare a register with itself
#pragma GCC diagnostic ignored "-Wtype-limits"          // or an unsigned one with 0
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
    // cs_f64: 64-bit floats, translated (bits, float arithmetic) and through
    // the interpreter (host doubles), against the values worked out by hand.
    {
        Arena memory, interpreted;
        const rt::GCNMemory T = window(memory);
        rt::GCNLane L;
        for (unsigned k = 0; k < 16; ++k) L.user[k] = computeSgprs[k];
        rt::cs_f64(L, T, unusedQuad);
        loadF64CS(interpreted);
        GCNWave wave(interpreted.memory, 1);
        for (unsigned k = 0; k < 16; ++k) wave.s[k] = computeSgprs[k];
        if (!wave.run(f64CS)) { std::printf("FAIL cs_f64 interpreted: %s\n", wave.error.c_str()); return 1; }
        for (unsigned n = 0; n < sizeof f64Expected / sizeof f64Expected[0]; ++n) {
            std::uint32_t got, by; std::memcpy(&got, memory.bytes.data() + computeBuffer + 4 * n - Arena::start, 4);
            std::memcpy(&by, interpreted.bytes.data() + computeBuffer + 4 * n - Arena::start, 4);
            if (got != f64Expected[n]) { std::printf("FAIL cs_f64 result %u: 0x%x, not 0x%x\n", n, got, f64Expected[n]); return 1; }
            if (by != f64Expected[n]) { std::printf("FAIL cs_f64 interpreted result %u: 0x%x, not 0x%x\n", n, by, f64Expected[n]); return 1; }
        }
    }
    // Random ALU programs: 64 lanes, translated and interpreted, every result
    // word equal (two NaNs count as equal).
    for (unsigned n = 0; n < randomPrograms; ++n) {
        Arena memory, interpreted;
        loadRandomCS(interpreted, n); loadRandomCS(memory, n); // the data the programs load too
        GCNWave wave(interpreted.memory, 64);
        wave.ldsBytes = randomLdsBytes;
        // LDS starts undefined: two different fillings, so that a word read
        // before any write tells (the GPU's is whatever was there).
        wave.lds.assign(16384, 0xdeadbeefu);
        for (unsigned k = 0; k < 16; ++k) wave.s[k] = randomSgprs[k];
        for (unsigned lane = 0; lane < 64; ++lane) wave.v(0, lane) = lane;
        if (!wave.run(randomCS)) { std::printf("FAIL random program %u interpreted: %s\n", n, wave.error.c_str()); return 1; }
        const rt::GCNMemory T = window(memory);
        std::vector<std::uint32_t> lds(randomLdsBytes / 4, 0x5eed1234u);
        auto lane = [&](unsigned id) {
            rt::GCNLane L;
            for (unsigned k = 0; k < 16; ++k) L.user[k] = randomSgprs[k];
            L.vinit[0] = id;
            GCN_RANDOM_CALL(n, L, T, unusedQuad, lds.data(), randomLdsBytes);
        };
        if (randomShared(n)) { // the group's 64 lanes on threads of their own, meeting at each barrier
            rt::GCNGroupSync group(64);
            std::vector<std::thread> lanes;
            for (unsigned id = 0; id < 64; ++id) lanes.emplace_back([&, id] { rt::gcn_group_sync = &group; lane(id); });
            for (auto& t : lanes) t.join();
        } else for (unsigned id = 0; id < 64; ++id) lane(id);
        for (unsigned lane = 0; lane < 64; ++lane)
            for (unsigned k = 0; k < randomWords; ++k) {
                const std::uint64_t at = randomResults + randomRecord * lane + 4 * k - Arena::start;
                std::uint32_t got, by; std::memcpy(&got, memory.bytes.data() + at, 4); std::memcpy(&by, interpreted.bytes.data() + at, 4);
                float fg, fb; std::memcpy(&fg, &got, 4); std::memcpy(&fb, &by, 4);
                if (got != by && !(std::isnan(fg) && std::isnan(fb)) && !(k >= randomSampleWords && randomClose(got, by))) {
                    std::printf("FAIL random program %u (%s), lane %u, word %u: translated 0x%08x, interpreted 0x%08x\n",
                                n, randomFloats(n) ? "floats" : "integers", lane, k, got, by);
                    return 1;
                }
            }
    }
    // Random pixel programs: four quads of lanes on threads of their own
    // (branches and swizzles decided per quad, lane 3 of each a helper),
    // against one 16-lane wave; the same lanes export (helpers and killed
    // ones do not), every exported word equal (two NaNs count as equal).
    for (unsigned n = 0; n < randomPixelPrograms; ++n) {
        Arena memory, interpreted;
        loadRandomCS(interpreted, randomPixelBase + n, randomCount, false, true);
        loadRandomCS(memory, randomPixelBase + n, randomCount, false, true);
        GCNWave wave(interpreted.memory, 16);
        for (unsigned k = 0; k < 16; ++k) wave.s[k] = randomSgprs[k];
        for (unsigned lane = 0; lane < 16; ++lane) {
            wave.v(0, lane) = lane; wave.v(22, lane) = bits(randomI(lane)); wave.v(23, lane) = bits(randomJ(lane));
        }
        wave.attribute = [](unsigned attr, unsigned chan) { return randomPlane(attr, chan); };
        wave.setExec(0x7777); // lane 3 of each quad a helper
        if (!wave.run(randomCS)) { std::printf("FAIL random pixel program %u interpreted: %s\n", n, wave.error.c_str()); return 1; }
        const rt::GCNMemory T = window(memory);
        rt::GCNQuad quads[4];
        rt::GCNLane lanes[16];
        std::vector<std::thread> threads;
        for (unsigned lane = 0; lane < 16; ++lane) {
            rt::GCNLane& L = lanes[lane];
            for (unsigned k = 0; k < 16; ++k) L.user[k] = randomSgprs[k];
            L.vinit[0] = lane; L.vinit[22] = bits(randomI(lane)); L.vinit[23] = bits(randomJ(lane));
            L.exec = (lane & 3) != 3; L.quadLane = lane & 3;
            for (unsigned attr = 0; attr < 4; ++attr)
                for (unsigned chan = 0; chan < 4; ++chan) {
                    const GCNAttributePlane plane = randomPlane(attr, chan);
                    L.plane[attr][chan] = {plane.p0, plane.p10, plane.p20};
                }
            threads.emplace_back([&, lane] { GCN_RANDOM_PIXEL_CALL(n, lanes[lane], T, quads[lane / 4]); });
        }
        for (auto& t : threads) t.join();
        unsigned exported = 0;
        for (const GCNExport& e : wave.exports) {
            if (e.target >= 6) continue;
            exported |= 1u << e.target;
            for (unsigned lane = 0; lane < 16; ++lane) {
                // Helpers and killed lanes export nothing, in both.
                const bool live = (e.mask >> lane) & 1;
                if (live != (((lanes[lane].colorWritten >> e.target) & 1) != 0)) {
                    std::printf("FAIL random pixel program %u, lane %u: MRT%u exported by one only\n", n, lane, e.target); return 1;
                }
                if (!live) continue;
                for (unsigned c = 0; c < 4; ++c) {
                    const std::uint32_t got = rt::gu(lanes[lane].color[e.target][c]), by = e.value[c][lane];
                    if (got != by && !(std::isnan(gcn_detail::f32(got)) && std::isnan(gcn_detail::f32(by)))) {
                        std::printf("FAIL random pixel program %u (%s), lane %u, MRT%u.%u: translated 0x%08x, interpreted 0x%08x\n",
                                    n, randomFloats(randomPixelBase + n) ? "floats" : "integers", lane, e.target, c, got, by);
                        return 1;
                    }
                }
            }
        }
        if (exported != 0x3f) { std::printf("FAIL random pixel program %u: exports 0x%x\n", n, exported); return 1; }
    }
    // The f64 bit helpers against host doubles on random bits and edge values
    // (denormal doubles read as zero: those are left out where it matters).
    {
        std::uint64_t seed = 0x9e3779b97f4a7c15ull;
        auto next = [&] { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
        auto dbl = [](std::uint64_t x) { double d; std::memcpy(&d, &x, 8); return d; };
        auto bits = [](double d) { std::uint64_t x; std::memcpy(&x, &d, 8); return x; };
        auto fbits = [](float f) { std::uint32_t x; std::memcpy(&x, &f, 4); return x; };
        const std::uint64_t edges[] = {0, 0x8000000000000000ull, 0x3ff0000000000000ull, 0xbfe0000000000000ull, 0x3fe0000000000000ull,
                                       0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull, 0x0010000000000000ull,
                                       0x36a0000000000000ull, 0x369fffffffffffffull, 0x47efffffe0000000ull, 0x47efffffefffffffull,
                                       0x47effffff0000000ull, 0x4330000000000001ull, 0xc1e0000000000000ull, 0x41dfffffffc00000ull,
                                       0x41efffffffe00000ull, 0x400c000000000000ull, 0xc004000000000000ull, 0x3fdfffffffffffffull};
        for (unsigned n = 0; n < 400000; ++n) {
            std::uint64_t x = n < sizeof edges / sizeof edges[0] ? edges[n] : next();
            // Mostly near the float range, where conversions round.
            if (n >= sizeof edges / sizeof edges[0] && n % 3) x = (x & 0x800fffffffffffffull) | (std::uint64_t(0x340 + next() % 0x170) << 52);
            const double d = dbl(x);
            const bool denormal = ((x >> 52) & 0x7ff) == 0 && (x << 12);
            const bool nan = std::isnan(d);
            const float f = rt::gcn_d2f(x);
            if (nan ? !std::isnan(f) : fbits(f) != fbits(denormal ? (std::signbit(d) ? -0.0f : 0.0f) : float(d))) {
                std::printf("FAIL gcn_d2f(0x%llx)\n", (unsigned long long)x); return 1;
            }
            const std::uint32_t w = std::uint32_t(next());
            float g; std::memcpy(&g, &w, 4);
            if (!std::isnan(g) && rt::gcn_f2d(g) != bits(double(g))) { std::printf("FAIL gcn_f2d(0x%x)\n", w); return 1; }
            if (rt::gcn_i2d(int(w)) != bits(double(int(w))) || rt::gcn_u2d(w) != bits(double(w))) { std::printf("FAIL i2d/u2d(0x%x)\n", w); return 1; }
            if (nan || denormal) continue;
            const std::uint32_t asInt = std::isnan(d) ? 0 : d >= 2147483647.0 ? 0x7fffffffu : d <= -2147483648.0 ? 0x80000000u : std::uint32_t(std::int32_t(d));
            const std::uint32_t asUint = d <= 0 ? 0 : d >= 4294967295.0 ? 0xffffffffu : std::uint32_t(d);
            if (rt::gcn_d2i(x) != asInt || rt::gcn_d2u(x) != asUint) { std::printf("FAIL d2i/d2u(0x%llx)\n", (unsigned long long)x); return 1; }
            const double rounded[4] = {std::trunc(d), std::floor(d), std::ceil(d), std::nearbyint(d)};
            for (unsigned mode = 0; mode < 4; ++mode)
                if (rt::gcn_d_round(x, mode) != bits(rounded[mode])) { std::printf("FAIL gcn_d_round(0x%llx, %u)\n", (unsigned long long)x, mode); return 1; }
            if (!std::isinf(d)) {
                const double fract = std::fmin(d - std::floor(d), 0x1.fffffffffffffp-1);
                const bool tiny = fract != 0 && std::fabs(fract) < 0x1p-1022;
                if (!tiny && rt::gcn_d_fract(x) != bits(fract)) { std::printf("FAIL gcn_d_fract(0x%llx)\n", (unsigned long long)x); return 1; }
                int e = 0; const double mant = std::frexp(d, &e);
                if (d != 0 && (rt::gcn_d_frexp_mant(x) != bits(mant) || rt::gcn_d_frexp_exp(x) != std::uint32_t(e))) { std::printf("FAIL frexp(0x%llx)\n", (unsigned long long)x); return 1; }
                const int k = int(next() % 64) - 32;
                const double scaled = std::ldexp(d, k);
                if ((std::fabs(scaled) >= 0x1p-1022 || scaled == 0) && rt::gcn_d_ldexp(x, k) != bits(scaled)) { std::printf("FAIL gcn_d_ldexp(0x%llx, %d)\n", (unsigned long long)x, k); return 1; }
            }
            const std::uint64_t y = n % 5 ? next() : x ^ 0x8000000000000000ull;
            if (std::isnan(dbl(y))) continue;
            for (unsigned cond = 0; cond < 16; ++cond)
                if (rt::gcn_cmpd(cond, x, y) != gcn_detail::compareF(cond, d, dbl(y))) { std::printf("FAIL gcn_cmpd(%u, 0x%llx, 0x%llx)\n", cond, (unsigned long long)x, (unsigned long long)y); return 1; }
            for (std::uint32_t mask = 1; mask < 1024; mask <<= 1)
                if (rt::gcn_classd(x, mask) != gcn_detail::doubleClass(x, mask)) { std::printf("FAIL gcn_classd(0x%llx)\n", (unsigned long long)x); return 1; }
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
    std::puts("PASS GCN translator stage 2: translated C++ matches the interpreter lane for lane (VS, fetch VS, pixel quad, compute stores, tiled image store, LDS, 64-bit scalar and bit instructions, 64-bit floats, 3D images, random ALU programs, random pixel programs)");
}
