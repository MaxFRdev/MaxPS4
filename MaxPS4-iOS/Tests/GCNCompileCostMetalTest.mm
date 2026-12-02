// Measurement, the same at every commit: what Metal's compiler spends on
// translated programs (library from MSL, then render pipeline), the cost
// that kept CoD's scene from the iPhone's screen (up to 70 s a pipeline).
// Each case compiles cold `runs` times (its entry points renamed every run,
// so neither the MSL nor the pipeline cache answers) and prints medians in
// one table: blocks in order against the dispatcher's loop, size against
// default optimisation, a depth-only pipeline (vertex program alone)
// against one with its pixel program, the source as built against it
// pruned (gcnPruneMetal). Timings only, on the CI's GPU: they
// compare forms, not the iPhone's speed. Never fails on a timing.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "../Native/GCNTranslator.hpp"
#include "GCNTestPrograms.h"
#include "GCNGamePrograms.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <iterator>
#include <string>
#include <vector>
using namespace maxps4::gpu;
using namespace gcn_test;
namespace {
std::string renamed(std::string s, const std::string& from, const std::string& to) {
    for (std::size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size()) s.replace(at, from.size(), to);
    return s;
}
double median(std::vector<double> v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; }
}
int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { std::puts("SKIP compile cost: no Metal device"); return 0; }
        constexpr unsigned runs = 5;
        Arena arena;
        loadFetchVS(arena);
        Arena straightArena;
        loadStraightFetchVS(straightArena);
        constexpr uint64_t ps1800At = 0x14000, ps2000At = 0x15000;
        for (std::size_t n = 0; n < std::size(mk1PS1800); ++n) arena.put(ps1800At + 4 * n, mk1PS1800[n]);
        for (std::size_t n = 0; n < std::size(mk1PS2000); ++n) arena.put(ps2000At + 4 * n, mk1PS2000[n]);
        GCNTranslateOptions vsOptions; vsOptions.stage = GCNStage::vertex; vsOptions.name = "vs_program"; vsOptions.userCount = 4;
        vsOptions.userData[0] = std::uint32_t(fetchShader); vsOptions.userData[2] = std::uint32_t(vertexTable);
        GCNTranslateOptions vsLoopOptions = vsOptions; vsLoopOptions.dispatcher = true;
        GCNTranslateOptions psOptions; psOptions.name = "ps_program"; psOptions.userCount = 15;
        GCNTranslateOptions psLoopOptions = psOptions; psLoopOptions.dispatcher = true;
        const auto vs = translateGCN(straightArena.memory, fetchVS, vsOptions);
        const auto vsLoop = translateGCN(straightArena.memory, fetchVS, vsLoopOptions);
        const auto ps1800 = translateGCN(arena.memory, ps1800At, psOptions), loop1800 = translateGCN(arena.memory, ps1800At, psLoopOptions);
        const auto ps2000 = translateGCN(arena.memory, ps2000At, psOptions), loop2000 = translateGCN(arena.memory, ps2000At, psLoopOptions);
        if (!vs || !vsLoop || !ps1800 || !loop1800 || !ps2000 || !loop2000) { std::puts("FAIL compile cost: translation"); return 1; }
        assert(vs.source.find("while (running)") == std::string::npos && vsLoop.source.find("while (running)") != std::string::npos);
        GCNTranslation noPS;
        noPS.source = "GCN_FN void ps_program(GCN_THREAD GCNLane& L, GCNMemory M, GCN_THREAD GCNQuad& Q) { (void)L; (void)M; (void)Q; }\n";
        const std::uint32_t inputCntl[32] = {};
        auto program = [&](const GCNTranslation& v, const GCNTranslation& p, bool native = false) {
            return gcnMetalPrelude(native, gcnHighestUsed(v.params), gcnHighestUsed(p.attributes), gcnHighestUsed(p.colors)) + v.source + p.source +
                   gcnMetalEntryPoints(v, p, "vs_program", "ps_program", 0x302, inputCntl, native);
        };
        // Trials: forms the renderer does not build (yet); Metal may refuse them.
        auto noinlineSampler = [](std::string source) {
            const std::string from = "GCN_FN float4 gcn_sample_software(", to = "__attribute__((noinline)) float4 gcn_sample_software(";
            const auto at = source.find(from);
            if (at != std::string::npos) source.replace(at, from.size(), to);
            return source;
        };
        auto noinlineNative = [](std::string source) {
            const std::string from = "GCN_FN bool gcn_native_sample(", to = "__attribute__((noinline)) bool gcn_native_sample(";
            const auto at = source.find(from);
            if (at != std::string::npos) source.replace(at, from.size(), to);
            return source;
        };
        auto nativeOnly = [](std::string source) { return gcnNativeOnlyMetal(std::move(source)); }; // as the renderer's
        // Timing only, never drawn: what the texture choice costs at each sample
        // site. `known`: the slot read from the table at run time, without
        // comparing the T# to the eight; `fixed`: slot 0, the choice folded away.
        auto slotChoice = [](std::string source, const char* body) {
            const std::string head = "GCN_FN int gcn_native_match(GCNMemory M, GCNRes8 t) {";
            const auto at = source.find(head);
            if (at != std::string::npos) source.insert(at + head.size(), body);
            return source;
        };
        // Each stage in a library of its own, as the game's renderer builds them:
        // the vertex library is compiled once for all its pixel programs, so a
        // pair costs its pixel library and the pipeline (`fragmentOnly` cases
        // take their vertex function from a library compiled beforehand).
        const std::string splitVertex = gcnPruneMetal(gcnMetalPrelude(false, gcnHighestUsed(vs.params), 1, 1) + vs.source +
                                                      gcnMetalVertexEntry(vs, "vs_program", gcnFlatParams(ps1800, inputCntl)));
        auto splitFragment = [&](const GCNTranslation& p) {
            return gcnPruneMetal(gcnMetalPrelude(false, 1, gcnHighestUsed(p.attributes), gcnHighestUsed(p.colors)) + p.source +
                                 gcnMetalFragmentEntry(vs.params, p, "ps_program", 0x302, inputCntl));
        };
        struct Case { const char* name; std::string source; bool fragment; bool size; bool trial = false; bool fragmentOnly = false; };
        const std::vector<Case> cases = {
            {"PS 1800 in order, size", program(vs, ps1800), true, true},
            {"PS 1800 loop, size", program(vs, loop1800), true, true},
            {"PS 1800 in order, default", program(vs, ps1800), true, false},
            {"PS 1800 loop, default", program(vs, loop1800), true, false},
            {"PS 2000 in order, size", program(vs, ps2000), true, true},
            {"PS 2000 loop, size", program(vs, loop2000), true, true},
            {"fetch VS in order, depth only", program(vs, noPS), false, true},
            {"fetch VS loop, depth only", program(vsLoop, noPS), false, true},
            {"fetch VS + PS 1800, depth only", program(vs, ps1800), false, true},
            // What the renderer compiles since gcnPruneMetal: the functions reached.
            {"PS 1800 in order, size, pruned", gcnPruneMetal(program(vs, ps1800)), true, true},
            {"PS 1800 in order, default, pruned", gcnPruneMetal(program(vs, ps1800)), true, false},
            {"fetch VS in order, depth, pruned", gcnPruneMetal(program(vs, noPS)), false, true},
            {"PS 1800 native, size, pruned", gcnPruneMetal(program(vs, ps1800, true)), true, true},
            {"PS 1800 native only, size, pruned", gcnPruneMetal(nativeOnly(program(vs, ps1800, true))), true, true},
            {"PS 1800 native only, outlined, pruned", gcnPruneMetal(noinlineNative(nativeOnly(program(vs, ps1800, true)))), true, true, true},
            {"PS 1800 native, all outlined, pruned", gcnPruneMetal(noinlineNative(noinlineSampler(program(vs, ps1800, true)))), true, true, true},
            {"PS 1800 sampler noinline, size", gcnPruneMetal(noinlineSampler(program(vs, ps1800))), true, true, true},
            {"PS 1800 native only, slot known", gcnPruneMetal(slotChoice(nativeOnly(program(vs, ps1800, true)),
                "\n    if (M.native) return int(M.native->enabled >> 29);")), true, true, true},
            {"PS 1800 native only, slot fixed", gcnPruneMetal(slotChoice(nativeOnly(program(vs, ps1800, true)), "\n    return 0;")), true, true, true},
            {"split: fetch VS library, size", splitVertex, false, true},
            {"split: PS 1800 library, size", splitFragment(ps1800), true, true, false, true},
            // A trial: its flat parameters may differ from PS 1800's, which the vertex library declares.
            {"split: PS 2000 library, size", splitFragment(ps2000), true, true, true, true},
        };
        MTLCompileOptions* defaults = [MTLCompileOptions new];
        if (@available(macOS 15.0, iOS 18.0, *)) defaults.mathMode = MTLMathModeSafe;
        MTLCompileOptions* size = [defaults copy];
        if (@available(macOS 13.0, iOS 16.0, *)) size.optimizationLevel = MTLLibraryOptimizationLevelSize;
        NSError* vertexError = nil;
        id<MTLLibrary> sharedVertex = [device newLibraryWithSource:[NSString stringWithUTF8String:splitVertex.c_str()] options:size error:&vertexError];
        if (!sharedVertex) { std::printf("FAIL compile cost split vertex library: %s\n", vertexError.localizedDescription.UTF8String); return 1; }
        std::printf("COMPILE COST on %s, cold compiles, median of %u (ms):\n", device.name.UTF8String, runs);
        std::printf("COMPILE %-34s %10s %10s %10s %9s\n", "case", "library", "pipeline", "total", "MSL KiB");
        // Runs interleaved (every case once, then again): a runner slowing
        // down mid-test weighs on all cases alike.
        static unsigned nonce = 0;
        std::vector<std::vector<double>> library(cases.size()), pipeline(cases.size()), total(cases.size());
        std::vector<std::string> refused(cases.size());
        for (unsigned r = 0; r < runs; ++r) {
            for (std::size_t k = 0; k < cases.size(); ++k) {
                const Case& c = cases[k];
                if (!refused[k].empty()) continue;
                // New entry point names: a new function to the caches.
                const std::string tag = "_" + std::to_string(++nonce);
                const std::string vertexName = "gcn_vertex" + tag, fragmentName = "gcn_fragment" + tag;
                std::string source = renamed(renamed(c.source, "gcn_vertex", vertexName), "gcn_fragment", fragmentName);
                NSError* error = nil;
                NSDate* started = [NSDate date];
                id<MTLLibrary> built = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()] options:c.size ? size : defaults error:&error];
                const double libraryMs = -[started timeIntervalSinceNow] * 1000;
                id<MTLRenderPipelineState> state = nil;
                double pipelineMs = 0;
                if (built) {
                    MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
                    descriptor.vertexFunction = c.fragmentOnly ? [sharedVertex newFunctionWithName:@"gcn_vertex"]
                                                               : [built newFunctionWithName:[NSString stringWithUTF8String:vertexName.c_str()]];
                    if (c.fragment) descriptor.fragmentFunction = [built newFunctionWithName:[NSString stringWithUTF8String:fragmentName.c_str()]];
                    descriptor.colorAttachments[0].pixelFormat = c.fragment ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatInvalid;
                    descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
                    NSDate* piped = [NSDate date];
                    state = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
                    pipelineMs = -[piped timeIntervalSinceNow] * 1000;
                }
                if (!state) {
                    const std::string why = error ? error.localizedDescription.UTF8String : "no function";
                    if (!c.trial) { std::printf("FAIL compile cost %s: %s\n", c.name, why.c_str()); return 1; }
                    refused[k] = why.substr(0, 160);
                    continue;
                }
                library[k].push_back(libraryMs); pipeline[k].push_back(pipelineMs); total[k].push_back(libraryMs + pipelineMs);
            }
        }
        for (std::size_t k = 0; k < cases.size(); ++k) {
            if (!refused[k].empty()) { std::printf("COMPILE %-34s refused: %s\n", cases[k].name, refused[k].c_str()); continue; }
            std::printf("COMPILE %-34s %10.1f %10.1f %10.1f %9.1f\n", cases[k].name, median(library[k]), median(pipeline[k]), median(total[k]),
                        double(cases[k].source.size()) / 1024);
        }
        std::puts("PASS compile cost measured (timings only, CI GPU, not the iPhone)");
    }
    return 0;
}
