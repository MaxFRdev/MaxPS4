// Stage 1 of the translator test: translates the shared test programs and
// writes the generated functions to argv[1] for the C++ harness (stage 2,
// GCNTranslatorHarness.cpp), which runs them against the interpreter.
#include "../Native/GCNTranslator.hpp"
#include "GCNTestPrograms.h"
#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
using namespace maxps4::gpu;
using namespace gcn_test;
int main(int argc, char** argv) {
    assert(argc == 2);
    Arena arena;
    loadEmbeddedVS(arena); loadQuadPS(arena); loadFetchVS(arena); loadResinfoVS(arena);
    GCNTranslateOptions vs; vs.stage = GCNStage::vertex; vs.name = "vs_embedded";
    const auto embedded = translateGCN(arena.memory, embeddedVS, vs);
    assert(embedded && embedded.position && embedded.params == 1 && !embedded.quad);
    GCNTranslateOptions ps; ps.name = "ps_quad";
    const auto quad = translateGCN(arena.memory, quadPS, ps);
    if (!quad) std::printf("%s\n", quad.error.c_str());
    assert(quad && quad.colors == 3 && quad.attributes == 1 && quad.flat == 0 && quad.quad);
    assert(!quad.mayKill); // save EXEC, enable WQM, restore the original coverage
    {
        // v_movrels/v_movreld/v_movrelsd: M0 selects among the VGPRs after the base.
        constexpr uint64_t relative = 0x11900;
        arena.code(relative, {0xbefc0382,                    // s_mov_b32 m0, 2
                              0x7e028704,                    // v_movrels_b32 v1, v4   (v1 = v6)
                              0x7e048502,                    // v_movreld_b32 v2, v2   (v4 = v2)
                              0x7e0a8908,                    // v_movrelsd_b32 v5, v8  (v7 = v10)
                              0xbf810000});
        GCNTranslateOptions rel; rel.stage = GCNStage::vertex; rel.name = "vs_relative";
        const auto moved = translateGCN(arena.memory, relative, rel);
        if (!moved) std::printf("%s\n", moved.error.c_str());
        assert(moved && moved.source.find("case 2u: r = v6;") != std::string::npos &&
               moved.source.find("case 2u: v4 = r;") != std::string::npos &&
               moved.source.find("case 2u: r = v10;") != std::string::npos && moved.source.find("case 2u: v7 = r;") != std::string::npos);
    }
    {
        // ds_swizzle_b32 v1, v0 offset:0x041f (bitmask: and 0x1f, or 0, xor 1).
        constexpr uint64_t swizzle = 0x11a00;
        arena.code(swizzle, {0xd8d4041f, 0x01000000, 0xbf810000});
        const auto swapped = translateGCN(arena.memory, swizzle, ps);
        if (!swapped) std::printf("%s\n", swapped.error.c_str());
        assert(swapped && swapped.quad && swapped.source.find("(((L.quadLane & 0x1fu) | 0x0u) ^ 0x1u) & 3u") != std::string::npos);
    }
    constexpr uint64_t coverageProgram=0x11800;
    arena.code(coverageProgram,{0xbeeb03ff,7,0xbe94047e,0xbefe0a7e,0xbefe0414,0xf800180f,0,0xbf810000});
    const auto prologue=translateGCN(arena.memory,coverageProgram,ps);
    assert(prologue && !prologue.mayKill);
    arena.code(coverageProgram,{0xbe94047e,0xbe940480,0xbefe0414,0xf800180f,0,0xbf810000});
    const auto overwritten=translateGCN(arena.memory,coverageProgram,ps);
    assert(overwritten && overwritten.mayKill); // the saved mask was overwritten
    arena.code(coverageProgram,{0xbefe0480,0xf800180f,0,0xbf810000});
    const auto killed=translateGCN(arena.memory,coverageProgram,ps);
    assert(killed && killed.mayKill);
    // Forward branches only: blocks in order, without the dispatcher's loop.
    arena.code(coverageProgram,{0xbf840000,0xbf810000});
    const auto ordered=translateGCN(arena.memory,coverageProgram,ps);
    assert(ordered && ordered.source.find("while (running)")==std::string::npos && ordered.source.find("if (pc == 1u) do {")!=std::string::npos);
    GCNTranslateOptions dispatched=ps; dispatched.dispatcher=true;
    assert(translateGCN(arena.memory,coverageProgram,dispatched).source.find("while (running)")!=std::string::npos);
    arena.code(coverageProgram,{0xbf84ffff,0xbf810000}); // A branch back to itself.
    assert(translateGCN(arena.memory,coverageProgram,ps).source.find("while (running)")!=std::string::npos);
    // Scalar loads whose address only comes from user SGPRs and other such loads
    // take the table's words; one through a register changed otherwise keeps the check.
    GCNTranslateOptions direct=ps; direct.directLoads=true;
    arena.code(coverageProgram,{0xc0880d00,0xc20a1100,0xbf810000});
    const auto chained=translateGCN(arena.memory,coverageProgram,direct);
    assert(chained && chained.source.find("gcn_site_hit")==std::string::npos && chained.sites.size()==2);
    assert(chained.sites[0].from[0]==13 && chained.sites[0].from[1]==14 && chained.sites[1].from[0]==0x1000 && chained.sites[1].from[3]==0x1003);
    arena.code(coverageProgram,{0xc0880d00,0xbe900380,0xc20a1100,0xbf810000});
    const auto changed=translateGCN(arena.memory,coverageProgram,direct);
    assert(changed && changed.source.find("gcn_site_hit")!=std::string::npos && changed.sites[1].from[0]==0);
    // A register written on one path only is not proved after the paths join.
    arena.code(coverageProgram,{0xc0880d00,0xbf840001,0xc0880d04,0xc20a1100,0xbf810000});
    const auto joined=translateGCN(arena.memory,coverageProgram,direct);
    assert(joined && joined.sites.size()==3 && joined.sites[1].from[0]==13 && joined.sites[2].from[0]==0);
    // A sample whose T# and S# are the draw's (direct loads): its native texture is
    // chosen once at the program's start, not at each sample.
    arena.code(coverageProgram,{0xc0c80100,0xc08c0108,0xf0800f00,0x00c40802,0xf800180f,0x0b0a0908,0xbf810000});
    const auto picked=translateGCN(arena.memory,coverageProgram,direct);
    if (!picked) std::printf("%s\n", picked.error.c_str());
    // The draw may make the choice itself, after the sites in their table.
    assert(picked && picked.siteWords == 16 && picked.picks.size() == 1);
    assert(picked.picks[0][0] == 0x1000 && picked.picks[0][7] == 0x1007 && picked.picks[0][8] == 0x1010 && picked.picks[0][11] == 0x1013);
    assert(picked.source.find("GCNPick gcn_pick0 = gcn_pick_ready(M, 16u) ? gcn_pick_at(M, 16u) : gcn_native_pick(M, GCNRes8{{gcn_site_word(M, 0u, 0u), ")!=std::string::npos);
    {
        const std::uint32_t cntl[32] = {};
        const std::string entry = gcnMetalFragmentEntry(1, picked, "ps_quad", 0x302, cntl, true);
        assert(entry.find("constant uint* U [[buffer(4)]]") != std::string::npos && entry.find("M.u = U;") != std::string::npos);
    }
    assert(picked.source.find("GCNRes4{{gcn_site_word(M, 10u, 0u), ")!=std::string::npos);
    assert(picked.source.find("gcn_sample_pick(M, t, sm, gcn_pick0, false, gf(v2), gf(v3), gf(v4))")!=std::string::npos);
    {
        const std::string kept = gcnPruneMetal(gcnMetalPrelude(true) + picked.source +
            "fragment float4 gcn_fragment(GCNMemory M) { GCNLane L; GCNQuad Q; ps_quad(L, M, Q); return L.color[0]; }\n");
        assert(kept.find("GCNPick gcn_native_pick(") != std::string::npos && kept.find("float4 gcn_sample_picked(") != std::string::npos && kept.find("gcn_sample_unpicked3(") != std::string::npos);
        assert(kept.find("GCNPick gcn_pick_at(") != std::string::npos && kept.find("bool gcn_pick_ready(") != std::string::npos);
        assert(kept.find("return p.plain ? sampled : gcn_texture_swizzle(t, gcn_native_order(t, sampled));") != std::string::npos);
        assert(kept.find("struct GCNPick {") != std::string::npos && kept.find("gcn_native_match(GCNMemory") != std::string::npos);
    }
    const auto unpicked=translateGCN(arena.memory,coverageProgram,ps);
    assert(unpicked && unpicked.source.find("gcn_pick")==std::string::npos);
    // image_sample_d v[8:11], v[2:7]: derivatives in v2..v5, coordinates in v6..v7.
    arena.code(coverageProgram,{0xf0880f00,0x00400802,0xf800180f,0x0b0a0908,0xbf810000});
    const auto derivatives=translateGCN(arena.memory,coverageProgram,ps);
    if (!derivatives) std::printf("%s\n", derivatives.error.c_str());
    assert(derivatives && derivatives.source.find("gcn_sample(M, t, sm, false, gf(v6), gf(v7), gf(v8))")!=std::string::npos);
    // v_writelane_b32 v1, s0, 1: in a pixel program, the quad lane the selector names.
    arena.code(coverageProgram,{0xd2040001,0x00010200,0xf800180f,0x01010101,0xbf810000});
    const auto written=translateGCN(arena.memory,coverageProgram,ps);
    if (!written) std::printf("%s\n", written.error.c_str());
    assert(written && written.source.find("== L.quadLane) v1 = ")!=std::string::npos);
    // image_sample v[8:11], v[2:4] da: the slice (v4) picks the array layer or cube face.
    arena.code(coverageProgram,{0xf0804f00,0x00400802,0xf800180f,0x0b0a0908,0xbf810000});
    const auto layered=translateGCN(arena.memory,coverageProgram,ps);
    if (!layered) std::printf("%s\n", layered.error.c_str());
    assert(layered && layered.source.find("t = gcn_slice(t, gf(v4));")!=std::string::npos);
    {
        // An integer target gets the exported bits, typed, through the struct return.
        std::uint32_t cntl[32] = {};
        const std::string uintEntry = gcnMetalEntryPoints(embedded, quad, "vs_embedded", "ps_quad", 0x302, cntl, false, 1, 1);
        assert(uintEntry.find("uint4 c0 [[color(0)]]") != std::string::npos && uintEntry.find("out.c0 = as_type<uint4>(L.color[0]);") != std::string::npos);
        const std::string plain = gcnMetalEntryPoints(embedded, quad, "vs_embedded", "ps_quad", 0x302, cntl);
        assert(plain.find("as_type<uint4>") == std::string::npos && plain.find("GCNFragmentMRT") == std::string::npos);
    }
    {
        // Each stage in a library of its own: the vertex entry without the pixel
        // program, the fragment entry without the vertex one, the interface
        // (GCNVaryings) declared alike in both, flat parameters included; the
        // one-library form is the same pieces together.
        std::uint32_t cntl[32] = {};
        GCNTranslation flatQuad = quad;
        flatQuad.flat = quad.attributes;
        GCNTranslation exporting = embedded;
        exporting.params |= 1;
        const std::uint32_t flats = gcnFlatParams(flatQuad, cntl);
        assert(flats == (quad.attributes ? 1u : 0u) && gcnFlatParams(quad, cntl) == 0);
        const std::string vertex = gcnMetalVertexEntry(exporting, "vs_embedded", flats, true);
        const std::string fragment = gcnMetalFragmentEntry(exporting.params, flatQuad, "ps_quad", 0x302, cntl, true);
        assert(vertex.find("vertex GCNVaryings gcn_vertex(") != std::string::npos && vertex.find("gcn_fragment") == std::string::npos &&
               vertex.find("ps_quad") == std::string::npos && vertex.find("constant GCNNativeTexture& N [[buffer(3)]]") != std::string::npos);
        assert(fragment.find("gcn_fragment(GCNVaryings in [[stage_in]]") != std::string::npos && fragment.find("gcn_vertex") == std::string::npos &&
               fragment.find("vs_embedded") == std::string::npos && fragment.find("constant GCNNativeTexture& N [[buffer(3)]]") != std::string::npos);
        const std::string varyings = gcnMetalVaryings(exporting.params, flats);
        assert(vertex.compare(0, varyings.size(), varyings) == 0 && fragment.compare(0, varyings.size(), varyings) == 0);
        assert(!flats || varyings.find("[[user(locn0), flat]]") != std::string::npos);
        const std::string together = gcnMetalEntryPoints(exporting, flatQuad, "vs_embedded", "ps_quad", 0x302, cntl, true);
        assert(together == varyings + vertex.substr(varyings.size()) + fragment.substr(varyings.size()));
        // Points: their own vertex output, the fragment's input unchanged.
        const std::string points = gcnMetalVertexEntry(exporting, "vs_embedded", 0, false, 4.0f);
        assert(points.find("vertex GCNPointVaryings gcn_vertex(") != std::string::npos && points.find("q.point_size = 4.0000f;") != std::string::npos);
    }
    GCNTranslateOptions fetch; fetch.stage = GCNStage::vertex; fetch.name = "vs_fetch";
    fetch.userCount = 4; fetch.userData[0] = std::uint32_t(fetchShader); fetch.userData[2] = std::uint32_t(vertexTable);
    const auto fetched = translateGCN(arena.memory, fetchVS, fetch);
    if (!fetched) std::printf("%s\n", fetched.error.c_str());
    assert(fetched && fetched.position && fetched.params == 1);
    GCNTranslateOptions below = fetch; below.name = "vs_fetch_below"; below.userData[0] = std::uint32_t(fetchShaderBelow);
    const auto fetchedBelow = translateGCN(arena.memory, fetchVS, below);
    assert(fetchedBelow && fetchedBelow.position && fetchedBelow.params == 1);
    // The translation depends on the call's user SGPRs alone (s[0:1]): the
    // others (here the vertex table) leave it unchanged (translateCached).
    assert(fetched.userRead == 3u && fetchedBelow.userRead == 3u);
    // Vertex sites: the fetch shader's V# load checks the draw's table first,
    // and the entry takes the table before the native patterns' anchors.
    {
        assert(fetched.sites.empty() && gcnMetalVertexEntry(fetched, "vs_fetch").find("buffer(4)") == std::string::npos);
        GCNTranslateOptions tabled = fetch; tabled.vertexSites = true; tabled.directLoads = true;
        const auto t = translateGCN(arena.memory, fetchVS, tabled);
        assert(t && !t.sites.empty() && t.siteWords >= 2 + t.sites[0].count);
        assert(t.source.find("gcn_site_hit(M, ") != std::string::npos);
        for (const auto& site : t.sites) assert(!site.from[0]); // Never direct: each load checks its address.
        const std::string entry = gcnMetalVertexEntry(t, "vs_fetch", 0, true);
        assert(entry.find("constant uint* U [[buffer(4)]], device const uchar* mem [[buffer(0)]]") != std::string::npos);
        assert(entry.find("gcn_run_vertex(uint index, constant uint* U, uint iid, device const uchar* mem, thread const GCNSlots& S, constant GCNDrawState& D, constant GCNNativeTexture& N) {") != std::string::npos);
        assert(entry.find("indices[at[j]], U, iid, mem, S, D, N);") != std::string::npos);
        assert(entry.find("if ((D.flags & GCN_DRAW_VS_SITES) != 0u) M.u = U;") != std::string::npos);
        assert(entry.find("constant GCNNativeTexture& N [[buffer(3)]]") != std::string::npos);
    }
    GCNTranslateOptions otherTable = fetch; otherTable.userData[2] = 0x12345678u; otherTable.userData[3] = 9;
    assert(translateGCN(arena.memory, fetchVS, otherTable).source == fetched.source);
    // With a loop the dispatcher stays; straight, a call to a fetch shader
    // above or below the VS runs its blocks in order, without the loop.
    assert(fetched.source.find("while (running)") != std::string::npos);
    Arena straightArena;
    loadStraightFetchVS(straightArena);
    GCNTranslateOptions straightOptions = fetch; straightOptions.name = "vs_straight";
    const auto straight = translateGCN(straightArena.memory, fetchVS, straightOptions);
    GCNTranslateOptions straightBelowOptions = below; straightBelowOptions.name = "vs_straight_below";
    const auto straightBelow = translateGCN(straightArena.memory, fetchVS, straightBelowOptions);
    assert(straight && straightBelow);
    for (const auto* t : {&straight, &straightBelow})
        assert(t->source.find("while (running)") == std::string::npos && t->source.find("if (pc == ") != std::string::npos);
    GCNTranslateOptions sizes; sizes.stage = GCNStage::vertex; sizes.name = "vs_resinfo";
    const auto resinfo = translateGCN(arena.memory, resinfoVS, sizes);
    if (!resinfo) std::printf("%s\n", resinfo.error.c_str());
    assert(resinfo && resinfo.position);
    // Refusals: no fetch-shader address, interpolation in a vertex program,
    // unmapped code.
    GCNTranslateOptions noUser = fetch; noUser.userCount = 0;
    assert(translateGCN(arena.memory, fetchVS, noUser).error == "s_swappc_b64 target not in user SGPRs");
    GCNTranslateOptions psAsVertex = ps; psAsVertex.stage = GCNStage::vertex;
    assert(translateGCN(arena.memory, quadPS, psAsVertex).error.find("interpolation outside a pixel program") == 0);
    assert(translateGCN(arena.memory, 0x40000, ps).error == "unreadable code");
    // A compute program with buffer and image stores; stores elsewhere are refused.
    loadComputeCS(arena);
    GCNTranslateOptions cs; cs.stage = GCNStage::compute; cs.name = "cs_copy"; cs.userCount = 16;
    const auto copied = translateGCN(arena.memory, computeCS, cs);
    if (!copied) std::printf("%s\n", copied.error.c_str());
    assert(copied && copied.stores);
    // Outside a compute program stores are dropped, the rest translated.
    GCNTranslateOptions csAsPixel = cs; csAsPixel.stage = GCNStage::pixel;
    const auto storesDropped = translateGCN(arena.memory, computeCS, csAsPixel);
    assert(storesDropped && !storesDropped.stores && storesDropped.source.find("dropped outside a compute program") != std::string::npos);
    { // buffer_atomic_add v3, v4, s[4:7] idxen glc: a returning atomic in a kernel; 0, nothing written, in a pixel program.
        constexpr std::uint64_t atomicCS = 0x1f800;
        arena.code(atomicCS, {0xe0c86000, 0x80010304, 0xbf810000});
        const auto added = translateGCN(arena.memory, atomicCS, cs);
        if (!added) std::printf("%s\n", added.error.c_str());
        assert(added && added.stores && added.source.find("v3 = gcn_buffer_atomic(M, r, v4, 0u, ") != std::string::npos &&
               added.source.find(", 2u, v3, 0u); }") != std::string::npos);
        // image_atomic_add v3, v[6:7], s[8:15] dmask:0x1 glc.
        arena.code(atomicCS + 0x40, {0xf0442100, 0x00020306, 0xbf810000});
        const auto imaged = translateGCN(arena.memory, atomicCS + 0x40, cs);
        if (!imaged) std::printf("%s\n", imaged.error.c_str());
        assert(imaged && imaged.stores && imaged.source.find("v3 = gcn_image_atomic(M, t, v6, v7, 2u, v3, 0u); }") != std::string::npos);
        const auto imageDropped = translateGCN(arena.memory, atomicCS + 0x40, csAsPixel);
        assert(imageDropped && !imageDropped.stores && imageDropped.source.find("v3 = 0u;") != std::string::npos);
        const auto dropped = translateGCN(arena.memory, atomicCS, csAsPixel);
        assert(dropped && !dropped.stores && dropped.source.find("v3 = 0u;") != std::string::npos &&
               dropped.source.find("gcn_buffer_atomic(") == std::string::npos);
    }
    assert(gcnMetalComputeEntry("cs_copy").find("kernel void gcn_compute(") != std::string::npos);
    // A kernel with native textures reads the dispatch's at buffer(4).
    assert(gcnMetalComputeEntry("cs_copy", false, true, false, true).find("constant GCNNativeTexture& N [[buffer(4)]]") != std::string::npos);
    assert(gcnMetalComputeEntry("cs_copy", false, true, false, true).find("D.rangeCount, &N };") != std::string::npos);
    assert(gcnMetalComputeEntry("cs_copy").find("GCNNativeTexture") == std::string::npos);
    // LDS and s_barrier: the group's LDS after Q, branches decided for the group.
    loadLdsCS(arena);
    GCNTranslateOptions ldsOptions = cs; ldsOptions.name = "cs_lds";
    const auto shared = translateGCN(arena.memory, ldsCS, ldsOptions);
    if (!shared) std::printf("%s\n", shared.error.c_str());
    assert(shared && shared.lds && shared.stores);
    assert(shared.source.find("GCN_TG gcn_lds_word* T, uint ldsBytes)") != std::string::npos);
    assert(shared.source.find("gcn_lds_store(T, ldsBytes, a + 0u, v0)") != std::string::npos);
    assert(shared.source.find("v3 = gcn_lds_load(T, ldsBytes, a + 0u)") != std::string::npos);
    assert(shared.source.find("gcn_barrier();") != std::string::npos && shared.source.find("gcn_group_any(T, ") != std::string::npos);
    assert(!copied.lds && copied.source.find("gcn_group_any") == std::string::npos);
    assert(gcnMetalComputeEntry("cs_lds", true).find("threadgroup atomic_uint* gcn_group [[threadgroup(0)]]") != std::string::npos);
    assert(gcnMetalComputeEntry("cs_lds", true).find("cs_lds(L, M, Q, gcn_group + 4, D.ldsBytes)") != std::string::npos);
    // LDS in a vertex program is still refused.
    GCNTranslateOptions ldsAsVertex = ldsOptions; ldsAsVertex.stage = GCNStage::vertex;
    assert(translateGCN(arena.memory, ldsCS, ldsAsVertex).error.find("LDS access other than a swizzle") == 0);
    // The Metal prelude carries the shared runtime text.
    const std::string prelude = gcnMetalPrelude();
    assert(prelude.find("#include <metal_stdlib>") != std::string::npos && prelude.find("GCN_FN float4 gcn_sample(") != std::string::npos);
    { // The shared runtime also compiles as C++, which accepts Metal's type
      // and address-space names as variables; Metal does not ("ulong a, half"
      // broke the CI's Metal build). Such a name is only ever followed by what
      // follows a type (a name, "(", "<", ">", "*", "&"), never by an operator,
      // a separator or a closing parenthesis other than a cast's.
        static const char* const metalOnly[] = {"half", "half2", "half3", "half4", "float2", "float3", "float4", "uint2", "uint3",
            "uint4", "int2", "int3", "int4", "bool2", "bool3", "bool4", "uchar", "ushort", "device", "constant", "threadgroup",
            "thread", "kernel", "vertex", "fragment", "sampler", "texture2d", "packed_float3"};
        static const char* const after[] = {"=", ";", ",", "[", "?", ":", "|", "+", "-", "^", "/", "%", "!", "]", "}"};
        auto word = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
        const std::string text = prelude + gcnMetalPrelude(true); // with the native texture path
        std::vector<std::string> tokens;
        for (size_t i = 0; i < text.size();) {
            if (text.compare(i, 2, "//") == 0) { i = text.find('\n', i); if (i == std::string::npos) break; continue; }
            if (text.compare(i, 2, "/*") == 0) { i = text.find("*/", i); if (i == std::string::npos) break; i += 2; continue; }
            if (word(text[i])) { size_t j = i; while (j < text.size() && word(text[j])) ++j; tokens.push_back(text.substr(i, j - i)); i = j; continue; }
            if (!std::isspace(static_cast<unsigned char>(text[i]))) tokens.push_back(std::string(1, text[i]));
            ++i;
        }
        size_t uses = 0;
        for (size_t t = 1; t + 1 < tokens.size(); ++t) {
            if (std::find(std::begin(metalOnly), std::end(metalOnly), tokens[t]) == std::end(metalOnly)) continue;
            ++uses;
            const std::string& next = tokens[t + 1];
            const bool variable = std::find(std::begin(after), std::end(after), next) != std::end(after) || (next == ")" && tokens[t - 1] != "(");
            if (variable) std::fprintf(stderr, "Metal name used as a variable in the prelude: %s %s %s\n", tokens[t - 1].c_str(), tokens[t].c_str(), next.c_str());
            assert(!variable);
        }
        assert(uses > 50); // The scan sees the prelude's real types.
    }
    // Pruning: only what the entry points reach, through others; overloads
    // together; comments and preprocessor lines do not count as uses.
    const std::string pruned = gcnPruneMetal(
        "#define GCN_FN inline\n#if X\n// gcn_dead() in a comment\n#endif\n"
        "GCN_FN uint gcn_leaf(uint a) { return a + 1u; }\n"
        "GCN_FN uint gcn_mid(uint a) { if (a) { return gcn_leaf(a); } return 0u; } /* gcn_dead */\n"
        "GCN_FN uint gcn_over(uint a) { return a; }\nGCN_FN float gcn_over(float a) { return a; }\n"
        "GCN_FN uint gcn_dead(uint a) { return gcn_leaf(a); }\ninline float gcn_dead_too(float a) { return a; }\n"
        "GCN_FN uint gcn_declared(uint a);\n"
        "kernel void gcn_compute(uint i [[thread_position_in_grid]]) { (void)gcn_mid(gcn_over(i)); }\n");
    assert(pruned.find("gcn_leaf(uint a)") != std::string::npos && pruned.find("gcn_mid(uint a)") != std::string::npos);
    assert(pruned.find("gcn_over(uint a)") != std::string::npos && pruned.find("gcn_over(float a)") != std::string::npos);
    assert(pruned.find("gcn_dead") == std::string::npos && pruned.find("gcn_declared") == std::string::npos);
    assert(pruned.find("#define GCN_FN inline") != std::string::npos && pruned.find("kernel void gcn_compute(") != std::string::npos);
    { // Out-of-line definitions: named after the attribute, pruned like the others.
        const std::string outlined = gcnPruneMetal(
            "__attribute__((noinline)) uint gcn_used(uint a) { return a; }\n__attribute__((noinline)) uint gcn_unused(uint a) { return a; }\n"
            "kernel void gcn_compute(uint i [[thread_position_in_grid]]) { (void)gcn_used(i); }\n");
        assert(outlined.find("gcn_used(uint a)") != std::string::npos && outlined.find("gcn_unused") == std::string::npos);
        const std::string marked = gcnPruneMetal("GCN_OUTLINE uint gcn_kept(uint a) { return a; }\nGCN_OUTLINE uint gcn_dropped(uint a) { return a; }\n"
                                                 "kernel void gcn_compute(uint i [[thread_position_in_grid]]) { (void)gcn_kept(i); }\n");
        assert(marked.find("gcn_kept(uint a)") != std::string::npos && marked.find("gcn_dropped") == std::string::npos);
    }
    { // gcnOutlineMetal marks the three runtime functions; the native one exists only with native textures.
        GCNOutline all; all.loads = all.software = all.native = true;
        const std::string marked = gcnOutlineMetal(gcnMetalPrelude(true), all);
        assert(marked.find("__attribute__((noinline)) void gcn_scalar_words(") != std::string::npos);
        assert(marked.find("__attribute__((noinline)) float4 gcn_sample_software(") != std::string::npos);
        assert(marked.find("__attribute__((noinline)) bool gcn_native_sample(") != std::string::npos);
        assert(gcnOutlineMetal(prelude, GCNOutline{}) == prelude);
    }
    { // Native-only sampling drops the software sampler from the source, not only from the path.
        const std::string use = "kernel void gcn_compute(uint i [[thread_position_in_grid]]) { (void)gcn_sample; }\n";
        const std::string both = gcnPruneMetal(gcnMetalPrelude(true) + use);
        const std::string only = gcnPruneMetal(gcnNativeOnlyMetal(gcnMetalPrelude(true)) + use);
        assert(both.find("gcn_sample_software(") != std::string::npos);
        assert(only.find("gcn_sample_software") == std::string::npos && only.find("gcn_slice_at") == std::string::npos);
        assert(only.find("GCN_FN float4 gcn_sample(") != std::string::npos && only.find("bool gcn_native_sample(") != std::string::npos);
        assert(only.find("if (gcn_native_sample3(M, t, s, unorm, u, v, w, filtered)) return gcn_texture_swizzle(t, filtered);\n    if (true) return") != std::string::npos);
        assert(only.size() < both.size() / 2);
    }
    assert(gcnPruneMetal("GCN_FN uint f(uint a) { return a; ") == "GCN_FN uint f(uint a) { return a; ");
    {
        const std::string vsOnly = prelude + straight.source + gcnMetalComputeEntry("vs_straight");
        const std::string kept = gcnPruneMetal(vsOnly);
        assert(kept.size() < vsOnly.size() / 2 && kept.find("GCN_FN float4 gcn_sample(") == std::string::npos);
        assert(kept.find("GCN_FN void vs_straight(") != std::string::npos);
    }
    // 64-bit scalar and bit instructions, division and byte VALU (stage 2 runs it).
    loadBitsCS(arena);
    GCNTranslateOptions bitsOptions = cs; bitsOptions.name = "cs_bits";
    const auto bits = translateGCN(arena.memory, bitsCS, bitsOptions);
    if (!bits) std::printf("%s\n", bits.error.c_str());
    assert(bits && bits.stores);
    loadF64CS(arena);
    GCNTranslateOptions f64Options = cs; f64Options.name = "cs_f64";
    const auto doubles = translateGCN(arena.memory, f64CS, f64Options);
    if (!doubles) std::printf("%s\n", doubles.error.c_str());
    assert(doubles && doubles.stores && doubles.source.find("gcn_cmpd(1u") != std::string::npos);
    loadGatherPS(arena);
    GCNTranslateOptions gatherOptions = ps; gatherOptions.name = "ps_gather";
    const auto gather = translateGCN(arena.memory, gatherPS, gatherOptions);
    assert(gather && gather.colors == 15 && gather.source.find("gcn_gather4(M") != std::string::npos);
    assert(std::string(gcn_detail::mimg(0x49)) == "image_gather4_c_cl");
    assert(std::string(gcn_detail::mimg(0x5f)) == "image_gather4_c_lz_o");
    assert(std::string(gcn_detail::mimg(0x60)) == "image_get_lod");
    const std::uint32_t gatherInputs[32] = {};
    const auto metalGather = gcnPruneMetal(gcnMetalPrelude(false) + embedded.source + gather.source +
        gcnMetalEntryPoints(embedded, gather, "vs_embedded", "ps_gather", 0, gatherInputs));
    assert(metalGather.find("float4 gcn_gather4(") != std::string::npos);
    assert(metalGather.find("float4 gcn_sample_compare(") != std::string::npos);
    std::uint32_t loadUser[12];
    loadIntegerImageCS(arena, integerImageFormats[0], 4, 8, loadUser);
    GCNTranslateOptions loadOptions = cs; loadOptions.name = "cs_image_load"; loadOptions.userCount = 12;
    const auto integerLoad = translateGCN(arena.memory, imageLoadCS, loadOptions);
    assert(integerLoad && integerLoad.stores && integerLoad.source.find("uint4 c = gcn_image_load_words(") != std::string::npos);
    // Random ALU programs (stage 2 runs each against the interpreter), and
    // the call of program n by number.
    std::string randomSource, randomCall = "#define GCN_RANDOM_CALL(n, L, T, Q, LDS, BYTES) switch (n) {";
    for (unsigned n = 0; n < randomPrograms; ++n) {
        Arena random;
        loadRandomCS(random, n);
        GCNTranslateOptions options = cs; options.name = "cs_random_" + std::to_string(n);
        const auto program = translateGCN(random.memory, randomCS, options);
        if (!program) { std::printf("FAIL random program %u: %s\n", n, program.error.c_str()); return 1; }
        assert(program.stores && program.lds == randomShared(n));
        randomSource += program.source;
        randomCall += " case " + std::to_string(n) + ": " + options.name + (program.lds ? "(L, T, Q, LDS, BYTES); break;" : "(L, T, Q); break;");
    }
    randomCall += " default: break; }\n";
    // Pixel ones, the same drawn as pixel programs (exports, interpolation).
    randomCall += "#define GCN_RANDOM_PIXEL_CALL(n, L, T, Q) switch (n) {";
    for (unsigned n = 0; n < randomPixelPrograms; ++n) {
        Arena random;
        loadRandomCS(random, randomPixelBase + n, randomCount, false, true);
        GCNTranslateOptions options; options.stage = GCNStage::pixel; options.userCount = 16;
        options.name = "ps_random_" + std::to_string(n);
        const auto program = translateGCN(random.memory, randomCS, options);
        if (!program) { std::printf("FAIL random pixel program %u: %s\n", n, program.error.c_str()); return 1; }
        assert(program.colors == 0x3f);
        randomSource += program.source;
        randomCall += " case " + std::to_string(n) + ": " + options.name + "(L, T, Q); break;";
    }
    randomCall += " default: break; }\n";
    std::ofstream out(argv[1]);
    out << randomSource << randomCall << integerLoad.source << gather.source << bits.source << doubles.source << embedded.source << quad.source << fetched.source << fetchedBelow.source << resinfo.source << copied.source << shared.source << straight.source << straightBelow.source;
    std::puts("PASS GCN translator stage 1: embedded VS, quad PS, fetch-shader VS, compute stores and LDS translated; refusals reported");
}
