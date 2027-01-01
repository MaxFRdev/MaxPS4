// A translated GCN compute program as a Metal kernel on a real GPU, against
// the interpreter: two groups of 32 threads load V# records, store them to
// an 8_8_8_8 UNORM buffer and a linear image. Guest memory must match.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "../Native/GCNTranslator.hpp"
#include "GCNTestPrograms.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace maxps4::gpu;
using namespace gcn_test;
namespace {
// Must match GCNDispatchState in gcnMetalComputeEntry().
struct DispatchState { std::uint64_t base, size; std::uint32_t user[16], userCount, rsrc2, rangeCount, pad; std::uint64_t ranges[48]; };
}
int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { std::puts("SKIP GCN compute on Metal: no Metal device"); return 0; }
        Arena interpreted, translated;
        loadComputeCS(interpreted); loadComputeCS(translated);
        for (unsigned group = 0; group < 2; ++group) {
            GCNWave wave(interpreted.memory, 32);
            for (unsigned k = 0; k < 16; ++k) wave.s[k] = computeSgprs[k];
            wave.s[16] = group;
            for (unsigned lane = 0; lane < 32; ++lane) wave.v(0, lane) = lane;
            assert(wave.run(computeCS));
        }
        GCNTranslateOptions options;
        options.stage = GCNStage::compute; options.name = "cs_copy"; options.userCount = 16;
        const auto cs = translateGCN(translated.memory, computeCS, options);
        if (!cs) { std::printf("FAIL translation: %s\n", cs.error.c_str()); return 1; }
        const std::string source = gcnMetalPrelude() + cs.source + gcnMetalComputeEntry("cs_copy");
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()] options:nil error:&error];
        if (!library) { std::printf("FAIL MSL: %s\n", error.localizedDescription.UTF8String); return 1; }
        id<MTLComputePipelineState> state = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"gcn_compute"] error:&error];
        if (!state) { std::printf("FAIL pipeline: %s\n", error.localizedDescription.UTF8String); return 1; }
        id<MTLBuffer> memory = [device newBufferWithBytes:translated.bytes.data() length:translated.bytes.size()
                                                  options:MTLResourceStorageModeShared];
        DispatchState dispatch{};
        dispatch.base = Arena::start; dispatch.size = translated.bytes.size();
        for (unsigned k = 0; k < 16; ++k) dispatch.user[k] = computeSgprs[k];
        dispatch.userCount = 16; dispatch.rsrc2 = 0x80; // thread group id x after the user SGPRs
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:state];
        [encoder setBuffer:memory offset:0 atIndex:0];
        [encoder setBytes:&dispatch length:sizeof dispatch atIndex:1];
        [encoder dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.error) { std::printf("FAIL GPU: %s\n", commands.error.localizedDescription.UTF8String); return 1; }
        const auto* gpu = static_cast<const std::uint8_t*>(memory.contents);
        std::size_t different = 0;
        for (std::size_t k = 0; k < interpreted.bytes.size(); ++k) different += gpu[k] != interpreted.bytes[k];
        if (different) { std::printf("FAIL GCN compute on Metal: %zu bytes differ from the interpreter\n", different); return 1; }
        assert(gpu[computeImage + 4 * (8 + 1) + 2 - Arena::start] == 32);
        std::puts("PASS GCN compute on Metal: buffer and image stores match the interpreter");
        // The renderer's entry marks the 4 KiB pages its stores reach (buffer 2):
        // the stored image's page, and not the pages the kernel only reads.
        {
            const std::string marked = gcnMetalPrelude() + cs.source + gcnMetalComputeEntry("cs_copy", false, true);
            id<MTLLibrary> pages = [device newLibraryWithSource:[NSString stringWithUTF8String:marked.c_str()] options:nil error:&error];
            if (!pages) { std::printf("FAIL MSL with pages: %s\n", error.localizedDescription.UTF8String); return 1; }
            id<MTLComputePipelineState> paged = [device newComputePipelineStateWithFunction:[pages newFunctionWithName:@"gcn_compute"] error:&error];
            if (!paged) { std::printf("FAIL pipeline with pages: %s\n", error.localizedDescription.UTF8String); return 1; }
            id<MTLBuffer> fresh = [device newBufferWithBytes:translated.bytes.data() length:translated.bytes.size() options:MTLResourceStorageModeShared];
            const std::size_t pageCount = (translated.bytes.size() + 4095) / 4096;
            id<MTLBuffer> bits = [device newBufferWithLength:std::max<std::size_t>((pageCount + 31) / 32 * 4, 16) options:MTLResourceStorageModeShared];
            std::memset(bits.contents, 0, bits.length);
            id<MTLCommandBuffer> run = [queue commandBuffer];
            id<MTLComputeCommandEncoder> stage = [run computeCommandEncoder];
            [stage setComputePipelineState:paged];
            [stage setBuffer:fresh offset:0 atIndex:0];
            [stage setBytes:&dispatch length:sizeof dispatch atIndex:1];
            [stage setBuffer:bits offset:0 atIndex:2];
            for (unsigned k = 5; k <= 10; ++k) [stage setBuffer:fresh offset:0 atIndex:k]; // slots, unused (offsets have no slot bits)
            [stage dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [stage endEncoding];
            [run commit];
            [run waitUntilCompleted];
            if (run.error) { std::printf("FAIL GPU with pages: %s\n", run.error.localizedDescription.UTF8String); return 1; }
            const auto* word = static_cast<const std::uint32_t*>(bits.contents);
            auto pageStored = [&](std::uint64_t address) { const std::uint64_t page = (address - Arena::start) >> 12; return ((word[page >> 5] >> (page & 31)) & 1) != 0; };
            std::size_t storedPages = 0, changedPages = 0;
            for (std::size_t page = 0; page < pageCount; ++page) {
                storedPages += (word[page >> 5] >> (page & 31)) & 1;
                bool changed = false;
                for (std::size_t k = page * 4096; k < std::min(translated.bytes.size(), (page + 1) * 4096); ++k)
                    changed = changed || static_cast<const std::uint8_t*>(fresh.contents)[k] != translated.bytes[k];
                if (changed && !((word[page >> 5] >> (page & 31)) & 1)) { std::printf("FAIL page %zu changed but not marked\n", page); return 1; }
                changedPages += changed;
            }
            assert(pageStored(computeImage + 4 * (8 + 1) + 2) && !pageStored(computeCS));
            assert(changedPages > 0 && storedPages >= changedPages && storedPages < pageCount);
            std::printf("PASS GCN compute marks its stored pages: %zu of %zu (%zu changed)\n", storedPages, pageCount, changedPages);
        }
        // Three-operand integer instructions on hashed values, one thread per
        // 64-byte record: the kernel must store what the interpreter stores.
        {
            constexpr std::uint64_t program = 0x12000, results = 0x13000;
            const std::uint32_t operations[] = {322, 329, 335, 338, 339, 341, 342, 344, 345, 364};
            const std::uint32_t sgprs[16] = {0, 0, 0, 0, std::uint32_t(results), 64u << 16, 32, 0x50fac, 0x9e3779b1, 0x85ebca6b, 0xc2b2ae35};
            auto load = [&](Arena& arena) {
                std::uint64_t at = program;
                auto emit = [&](std::uint32_t word) { arena.put(at, word); at += 4; };
                for (unsigned k = 0; k < 3; ++k) { emit(0xd2d20002 + k); emit(0x100 | (8 + k) << 9); } // v_mul_lo_u32 v[2+k], v0, s[8+k]
                unsigned k = 0;
                for (const std::uint32_t operation : operations) {
                    emit(0xd0000000 | operation << 17 | (5 + k));
                    emit(0x102 | 0x103 << 9 | 0x104u << 18);                                          // v2, v3, v4
                    emit(0xe0702000 | 4 * k); emit(0x80010000 | (5 + k) << 8);                        // buffer_store_dword v[5+k], v0, s[4:7], 0 idxen
                    ++k;
                }
                emit(0xbf810000);
            };
            Arena expected, actual;
            load(expected); load(actual);
            GCNWave wave(expected.memory, 32);
            for (unsigned k = 0; k < 16; ++k) wave.s[k] = sgprs[k];
            for (unsigned lane = 0; lane < 32; ++lane) wave.v(0, lane) = lane;
            assert(wave.run(program));
            GCNTranslateOptions integers;
            integers.stage = GCNStage::compute; integers.name = "cs_integers"; integers.userCount = 16;
            const auto cs = translateGCN(actual.memory, program, integers);
            if (!cs) { std::printf("FAIL integer translation: %s\n", cs.error.c_str()); return 1; }
            const std::string text = gcnMetalPrelude() + cs.source + gcnMetalComputeEntry("cs_integers");
            id<MTLLibrary> kernels = [device newLibraryWithSource:[NSString stringWithUTF8String:text.c_str()] options:nil error:&error];
            if (!kernels) { std::printf("FAIL integer MSL: %s\n", error.localizedDescription.UTF8String); return 1; }
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[kernels newFunctionWithName:@"gcn_compute"] error:&error];
            if (!pipeline) { std::printf("FAIL integer pipeline: %s\n", error.localizedDescription.UTF8String); return 1; }
            id<MTLBuffer> output = [device newBufferWithBytes:actual.bytes.data() length:actual.bytes.size() options:MTLResourceStorageModeShared];
            DispatchState state{};
            state.base = Arena::start; state.size = actual.bytes.size();
            for (unsigned k = 0; k < 16; ++k) state.user[k] = sgprs[k];
            state.userCount = 16;
            id<MTLCommandBuffer> run = [queue commandBuffer];
            id<MTLComputeCommandEncoder> stage = [run computeCommandEncoder];
            [stage setComputePipelineState:pipeline];
            [stage setBuffer:output offset:0 atIndex:0];
            [stage setBytes:&state length:sizeof state atIndex:1];
            [stage dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [stage endEncoding];
            [run commit];
            [run waitUntilCompleted];
            if (run.error) { std::printf("FAIL integer GPU: %s\n", run.error.localizedDescription.UTF8String); return 1; }
            const auto* stored = static_cast<const std::uint8_t*>(output.contents);
            for (std::size_t k = 0; k < expected.bytes.size(); ++k) if (stored[k] != expected.bytes[k]) {
                std::printf("FAIL integer instructions: byte 0x%zx is %u, not %u\n", k, stored[k], expected.bytes[k]);
                return 1;
            }
            assert(expected.bytes[results + 64 * 31 + 36 - Arena::start] || expected.bytes[results + 64 * 31 + 37 - Arena::start]);
            std::puts("PASS GCN compute on Metal: three-operand integer instructions match the interpreter");
        }
        // LDS and s_barrier, 64 threads per group (two Apple SIMD groups): each
        // thread stores its neighbour's id, written to LDS before the barrier.
        {
            Arena expected, actual;
            loadLdsCS(expected); loadLdsCS(actual);
            expected.put(ldsCS, 0x8f118610); actual.put(ldsCS, 0x8f118610); // s_lshl_b32 s17, s16, 6
            std::uint32_t sgprs[16];
            std::copy_n(computeSgprs, 16, sgprs);
            sgprs[6] = 128; // records: two groups of 64
            for (unsigned group = 0; group < 2; ++group) {
                GCNWave wave(expected.memory, 64);
                for (unsigned k = 0; k < 16; ++k) wave.s[k] = sgprs[k];
                wave.s[16] = group;
                for (unsigned lane = 0; lane < 64; ++lane) wave.v(0, lane) = lane;
                assert(wave.run(ldsCS));
            }
            GCNTranslateOptions options;
            options.stage = GCNStage::compute; options.name = "cs_lds"; options.userCount = 16;
            const auto cs = translateGCN(actual.memory, ldsCS, options);
            if (!cs || !cs.lds) { std::printf("FAIL LDS translation: %s\n", cs.error.c_str()); return 1; }
            // The group's vote in threadgroup memory, then in device memory
            // (an LDS of all 32 KiB leaves no room for it there).
            for (const bool deviceVote : {false, true}) {
            const std::string text = gcnMetalPrelude() + (deviceVote ? gcnDeviceVote() : std::string()) + cs.source +
                                     gcnMetalComputeEntry("cs_lds", true, false, deviceVote);
            id<MTLLibrary> kernels = [device newLibraryWithSource:[NSString stringWithUTF8String:text.c_str()] options:nil error:&error];
            if (!kernels) { std::printf("FAIL LDS MSL: %s\n", error.localizedDescription.UTF8String); return 1; }
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[kernels newFunctionWithName:@"gcn_compute"] error:&error];
            if (!pipeline) { std::printf("FAIL LDS pipeline: %s\n", error.localizedDescription.UTF8String); return 1; }
            id<MTLBuffer> output = [device newBufferWithBytes:actual.bytes.data() length:actual.bytes.size() options:MTLResourceStorageModeShared];
            DispatchState state{};
            state.base = Arena::start; state.size = actual.bytes.size();
            for (unsigned k = 0; k < 16; ++k) state.user[k] = sgprs[k];
            state.userCount = 16; state.rsrc2 = 0x80; state.pad = 512; // LDS bytes
            id<MTLCommandBuffer> run = [queue commandBuffer];
            id<MTLComputeCommandEncoder> stage = [run computeCommandEncoder];
            [stage setComputePipelineState:pipeline];
            [stage setBuffer:output offset:0 atIndex:0];
            [stage setBytes:&state length:sizeof state atIndex:1];
            [stage setThreadgroupMemoryLength:deviceVote ? 512 : 16 + 512 atIndex:0];
            if (deviceVote) [stage setBuffer:[device newBufferWithLength:2 * 4 options:MTLResourceStorageModeShared] offset:0 atIndex:3];
            [stage dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [stage endEncoding];
            [run commit];
            [run waitUntilCompleted];
            if (run.error) { std::printf("FAIL LDS GPU: %s\n", run.error.localizedDescription.UTF8String); return 1; }
            const auto* stored = static_cast<const std::uint8_t*>(output.contents);
            for (std::size_t k = 0; k < expected.bytes.size(); ++k) if (stored[k] != expected.bytes[k]) {
                std::printf("FAIL LDS%s: byte 0x%zx is %u, not %u\n", deviceVote ? " (device vote)" : "", k, stored[k], expected.bytes[k]);
                return 1;
            }
            }
            std::uint32_t last; std::memcpy(&last, expected.bytes.data() + computeBuffer + 4 * 127 - Arena::start, 4);
            assert(last == 62);
            std::puts("PASS GCN compute on Metal: LDS exchanged across a 64-thread group through s_barrier");
        }
        // Buffer atomics: 64 threads add 1 to one counter (returning the value
        // before) and take the umax of their lane id into the next word.
        {
            Arena actual;
            constexpr std::uint64_t atomicCS = 0x11a00;
            actual.code(atomicCS, {
                0x7e060281,             // v_mov_b32 v3, 1
                0xe0c84000, 0x80010300, // buffer_atomic_add v3, off, s[4:7], 0 glc
                0xe0e00004, 0x80010000, // buffer_atomic_umax v0, off, s[4:7], 0 offset:4
                0x7e0c0280,             // v_mov_b32 v6, 0
                0x7e0e0280,             // v_mov_b32 v7, 0
                0xf0440100, 0x00020306, // image_atomic_add v3, v[6:7], s[8:15] dmask:0x1 (v3: the counter before, 1000-1063)
                0xbf810000});           // s_endpgm
            actual.put(computeBuffer, 1000); actual.put(computeBuffer + 4, 7);
            GCNTranslateOptions options;
            options.stage = GCNStage::compute; options.name = "cs_atomic"; options.userCount = 16;
            const auto cs = translateGCN(actual.memory, atomicCS, options);
            if (!cs || !cs.stores) { std::printf("FAIL atomic translation: %s\n", cs.error.c_str()); return 1; }
            const std::string text = gcnMetalPrelude() + cs.source + gcnMetalComputeEntry("cs_atomic");
            id<MTLLibrary> kernels = [device newLibraryWithSource:[NSString stringWithUTF8String:text.c_str()] options:nil error:&error];
            if (!kernels) { std::printf("FAIL atomic MSL: %s\n", error.localizedDescription.UTF8String); return 1; }
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[kernels newFunctionWithName:@"gcn_compute"] error:&error];
            if (!pipeline) { std::printf("FAIL atomic pipeline: %s\n", error.localizedDescription.UTF8String); return 1; }
            id<MTLBuffer> output = [device newBufferWithBytes:actual.bytes.data() length:actual.bytes.size() options:MTLResourceStorageModeShared];
            DispatchState state{};
            state.base = Arena::start; state.size = actual.bytes.size();
            for (unsigned k = 0; k < 16; ++k) state.user[k] = computeSgprs[k];
            state.user[9] = 4u << 20; // the T# as 32-bit texels (format 4): image_atomic_add's image
            state.userCount = 16; state.rsrc2 = 0x80;
            id<MTLCommandBuffer> run = [queue commandBuffer];
            id<MTLComputeCommandEncoder> stage = [run computeCommandEncoder];
            [stage setComputePipelineState:pipeline];
            [stage setBuffer:output offset:0 atIndex:0];
            [stage setBytes:&state length:sizeof state atIndex:1];
            [stage dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [stage endEncoding];
            [run commit];
            [run waitUntilCompleted];
            if (run.error) { std::printf("FAIL atomic GPU: %s\n", run.error.localizedDescription.UTF8String); return 1; }
            std::uint32_t counter, highest;
            std::memcpy(&counter, static_cast<const std::uint8_t*>(output.contents) + computeBuffer - Arena::start, 4);
            std::memcpy(&highest, static_cast<const std::uint8_t*>(output.contents) + computeBuffer + 4 - Arena::start, 4);
            if (counter != 1064 || highest != 31) { std::printf("FAIL atomics: counter %u (1064 expected), umax %u (31 expected)\n", counter, highest); return 1; }
            // Texel (0, 0) received each thread's counter value before its add: 1000 + ... + 1063.
            std::uint32_t texel;
            std::memcpy(&texel, static_cast<const std::uint8_t*>(output.contents) + computeImage - Arena::start, 4);
            if (texel != 64 * 1000 + 63 * 64 / 2) { std::printf("FAIL image atomic: texel %u (%u expected)\n", texel, 64 * 1000 + 63 * 64 / 2); return 1; }
            std::puts("PASS GCN compute on Metal: buffer_atomic_add from 64 threads, buffer_atomic_umax and image_atomic_add");
        }
        // A compute image_load and a raw buffer store expose the exact GCN
        // register bits on Metal, including values that look like float NaNs.
        {
            Arena input;
            std::uint32_t user[12];
            loadIntegerImageCS(input, integerImageFormats[0], 4, 8, user);
            GCNTranslateOptions options;
            options.stage = GCNStage::compute; options.name = "cs_image_load"; options.userCount = 12;
            const auto shader = translateGCN(input.memory, imageLoadCS, options);
            assert(shader && shader.stores);
            const auto source = gcnPruneMetal(gcnMetalPrelude() + shader.source + gcnMetalComputeEntry("cs_image_load"));
            id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()] options:nil error:&error];
            if (!library) { std::printf("FAIL integer image load MSL: %s\n", error.localizedDescription.UTF8String); return 1; }
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"gcn_compute"] error:&error];
            if (!pipeline) { std::printf("FAIL integer image load pipeline: %s\n", error.localizedDescription.UTF8String); return 1; }
            for (const auto& layout : integerImageFormats) for (unsigned number : {4u, 5u}) {
                const auto expected = loadIntegerImageCS(input, layout, number, 8, user);
                id<MTLBuffer> memory = [device newBufferWithBytes:input.bytes.data() length:input.bytes.size() options:MTLResourceStorageModeShared];
                DispatchState state{};
                state.base = Arena::start; state.size = input.bytes.size(); state.userCount = 12;
                std::copy_n(user, 12, state.user);
                id<MTLCommandBuffer> run = [queue commandBuffer];
                id<MTLComputeCommandEncoder> stage = [run computeCommandEncoder];
                [stage setComputePipelineState:pipeline];
                [stage setBuffer:memory offset:0 atIndex:0];
                [stage setBytes:&state length:sizeof state atIndex:1];
                [stage dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
                [stage endEncoding]; [run commit]; [run waitUntilCompleted];
                assert(run.status == MTLCommandBufferStatusCompleted && !run.error);
                const auto* result = static_cast<const std::uint8_t*>(memory.contents) + imageLoadOutput - Arena::start;
                assert(std::memcmp(result, expected.data(), expected.size() * sizeof(expected[0])) == 0);
            }
            std::puts("PASS GCN image_load preserves unpacked UINT and SINT register bits on Metal");
        }
        // 64-bit scalar and bit instructions, division, byte VALU, byte and
        // short loads, 64-bit integer compares, s_movrels/d (cs_bits), then
        // 64-bit floats (cs_f64): one thread stores each result, worked out by hand.
        struct Program { const char* name; std::uint64_t at; void (*load)(Arena&); const std::uint32_t* expected; unsigned count; };
        const Program programs[] = {{"cs_bits", bitsCS, loadBitsCS, bitsExpected, unsigned(sizeof bitsExpected / sizeof bitsExpected[0])},
                                    {"cs_f64", f64CS, loadF64CS, f64Expected, unsigned(sizeof f64Expected / sizeof f64Expected[0])}};
        for (const Program& program : programs) {
            Arena actual;
            program.load(actual);
            GCNTranslateOptions options;
            options.stage = GCNStage::compute; options.name = program.name; options.userCount = 16;
            const auto cs = translateGCN(actual.memory, program.at, options);
            if (!cs) { std::printf("FAIL %s translation: %s\n", program.name, cs.error.c_str()); return 1; }
            const std::string text = gcnMetalPrelude() + cs.source + gcnMetalComputeEntry(program.name);
            id<MTLLibrary> kernels = [device newLibraryWithSource:[NSString stringWithUTF8String:text.c_str()] options:nil error:&error];
            if (!kernels) { std::printf("FAIL %s MSL: %s\n", program.name, error.localizedDescription.UTF8String); return 1; }
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[kernels newFunctionWithName:@"gcn_compute"] error:&error];
            if (!pipeline) { std::printf("FAIL %s pipeline: %s\n", program.name, error.localizedDescription.UTF8String); return 1; }
            id<MTLBuffer> output = [device newBufferWithBytes:actual.bytes.data() length:actual.bytes.size() options:MTLResourceStorageModeShared];
            DispatchState state{};
            state.base = Arena::start; state.size = actual.bytes.size();
            for (unsigned k = 0; k < 16; ++k) state.user[k] = computeSgprs[k];
            state.userCount = 16; state.rsrc2 = 0x80;
            id<MTLCommandBuffer> run = [queue commandBuffer];
            id<MTLComputeCommandEncoder> stage = [run computeCommandEncoder];
            [stage setComputePipelineState:pipeline];
            [stage setBuffer:output offset:0 atIndex:0];
            [stage setBytes:&state length:sizeof state atIndex:1];
            [stage dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [stage endEncoding];
            [run commit];
            [run waitUntilCompleted];
            if (run.error) { std::printf("FAIL %s GPU: %s\n", program.name, run.error.localizedDescription.UTF8String); return 1; }
            for (unsigned n = 0; n < program.count; ++n) {
                std::uint32_t got;
                std::memcpy(&got, static_cast<const std::uint8_t*>(output.contents) + computeBuffer + 4 * n - Arena::start, 4);
                if (got != program.expected[n]) { std::printf("FAIL %s result %u: 0x%x, not 0x%x\n", program.name, n, got, program.expected[n]); return 1; }
            }
        }
        std::puts("PASS GCN compute on Metal: 64-bit scalar and bit instructions, division, byte VALU and loads, 64-bit compares, s_movrels/d, 64-bit floats");
        // Random ALU programs (GCNTestPrograms.h), compiled as the app compiles
        // (safe math), 32 threads (64 for LDS programs) against an interpreter wave, in their GPU
        // form (no instruction telling -0 from +0 or a denormal from zero).
        // Integer results are exact; float ones also equal when both are NaN,
        // or both zero or denormal (the GPU may flush denormals; the zero sign
        // of an equal min/max is the GPU's own: program 3 stored -0 through
        // v_cvt_pkrtz_f16_f32 where the GPU had +0). Every program runs;
        // failures are listed.
        MTLCompileOptions* safe = [MTLCompileOptions new];
        if (@available(macOS 15.0, iOS 18.0, *)) safe.mathMode = MTLMathModeSafe;
        else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            safe.fastMathEnabled = NO;
#pragma clang diagnostic pop
        }
        { // What this GPU does where GCN's rules are its own (printed, not checked):
          // min/max of equal zeros (GCN: -0 below +0), denormals (flushed?).
            const char* probe =
                "#include <metal_stdlib>\nusing namespace metal;\n"
                "kernel void probe(device uint* io [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
                "    if (i != 0u) return;\n"
                "    float pz = as_type<float>(io[0]), nz = as_type<float>(io[1]), dn = as_type<float>(io[2]), one = as_type<float>(io[3]);\n"
                "    io[4] = as_type<uint>(fmin(pz, nz)); io[5] = as_type<uint>(fmin(nz, pz));\n"
                "    io[6] = as_type<uint>(fmax(pz, nz)); io[7] = as_type<uint>(fmax(nz, pz));\n"
                "    io[8] = as_type<uint>(dn * one); io[9] = dn > 0.0f ? 1u : 0u; io[10] = as_type<uint>(dn + dn);\n"
                "    io[11] = as_type<uint>(fmin(fmax(nz, 0.0f), 1.0f)); io[12] = as_type<uint>(saturate(nz));\n"
                "}\n";
            id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:probe] options:safe error:&error];
            id<MTLComputePipelineState> pipeline = library ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"probe"] error:&error] : nil;
            if (pipeline) {
                const std::uint32_t in[16] = {0x00000000u, 0x80000000u, 0x00400000u, 0x3f800000u};
                id<MTLBuffer> io = [device newBufferWithBytes:in length:sizeof in options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> run = [queue commandBuffer];
                id<MTLComputeCommandEncoder> stage = [run computeCommandEncoder];
                [stage setComputePipelineState:pipeline];
                [stage setBuffer:io offset:0 atIndex:0];
                [stage dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                [stage endEncoding]; [run commit]; [run waitUntilCompleted];
                const auto* o = static_cast<const std::uint32_t*>(io.contents);
                std::printf("INFO Metal float rules: fmin(+0,-0) %08x fmin(-0,+0) %08x fmax(+0,-0) %08x fmax(-0,+0) %08x | "
                            "denormal*1 %08x, >0 %u, +itself %08x | clamp(-0) %08x saturate(-0) %08x\n",
                            o[4], o[5], o[6], o[7], o[8], o[9], o[10], o[11], o[12]);
            } else std::printf("INFO Metal float rules: probe not built: %s\n", error.localizedDescription.UTF8String);
        }
        unsigned failed = 0;
        for (unsigned n = 0; n < randomPrograms; ++n) {
            Arena expected, actual;
            loadRandomCS(expected, n, randomCount, true); loadRandomCS(actual, n, randomCount, true);
            // LDS programs: one group of 64 threads (two Apple SIMD groups) meeting at barriers.
            const bool shared = randomShared(n);
            const unsigned lanes = shared ? 64 : 32;
            GCNWave wave(expected.memory, lanes);
            wave.ldsBytes = randomLdsBytes;
            for (unsigned k = 0; k < 16; ++k) wave.s[k] = randomSgprs[k];
            for (unsigned lane = 0; lane < lanes; ++lane) wave.v(0, lane) = lane;
            if (!wave.run(randomCS)) { std::printf("FAIL random program %u interpreted: %s\n", n, wave.error.c_str()); return 1; }
            GCNTranslateOptions options;
            options.stage = GCNStage::compute; options.name = "cs_random"; options.userCount = 16;
            const auto cs = translateGCN(actual.memory, randomCS, options);
            if (!cs || cs.lds != shared) { std::printf("FAIL random program %u translation: %s\n", n, cs.error.c_str()); return 1; }
            const std::string text = gcnPruneMetal(gcnMetalPrelude() + cs.source + gcnMetalComputeEntry("cs_random", shared));
            id<MTLLibrary> kernels = [device newLibraryWithSource:[NSString stringWithUTF8String:text.c_str()] options:safe error:&error];
            if (!kernels) { std::printf("FAIL random program %u MSL: %s\n", n, error.localizedDescription.UTF8String); return 1; }
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[kernels newFunctionWithName:@"gcn_compute"] error:&error];
            if (!pipeline) { std::printf("FAIL random program %u pipeline: %s\n", n, error.localizedDescription.UTF8String); return 1; }
            id<MTLBuffer> output = [device newBufferWithBytes:actual.bytes.data() length:actual.bytes.size() options:MTLResourceStorageModeShared];
            DispatchState state{};
            state.base = Arena::start; state.size = actual.bytes.size();
            for (unsigned k = 0; k < 16; ++k) state.user[k] = randomSgprs[k];
            state.userCount = 16;
            state.pad = shared ? randomLdsBytes : 0; // LDS bytes
            id<MTLCommandBuffer> run = [queue commandBuffer];
            id<MTLComputeCommandEncoder> stage = [run computeCommandEncoder];
            [stage setComputePipelineState:pipeline];
            [stage setBuffer:output offset:0 atIndex:0];
            [stage setBytes:&state length:sizeof state atIndex:1];
            if (shared) [stage setThreadgroupMemoryLength:16 + randomLdsBytes atIndex:0];
            [stage dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(lanes, 1, 1)];
            [stage endEncoding];
            [run commit];
            [run waitUntilCompleted];
            if (run.error) { std::printf("FAIL random program %u GPU: %s\n", n, run.error.localizedDescription.UTF8String); return 1; }
            auto isTiny = [](std::uint32_t x) { return (x & 0x7f800000u) == 0; }; // zero or denormal
            auto isNan = [](std::uint32_t x) { return (x & 0x7f800000u) == 0x7f800000u && (x & 0x7fffffu); };
            unsigned different = 0;
            for (unsigned lane = 0; lane < lanes; ++lane)
                for (unsigned k = 0; k < randomWords; ++k) {
                    const std::uint64_t at = randomResults + randomRecord * lane + 4 * k - Arena::start;
                    std::uint32_t got, want;
                    std::memcpy(&got, static_cast<const std::uint8_t*>(output.contents) + at, 4);
                    std::memcpy(&want, expected.bytes.data() + at, 4);
                    if (got == want || (randomFloats(n) && ((isNan(got) && isNan(want)) || (isTiny(got) && isTiny(want))))) continue;
                    // Image results: format conversions and filters round their own way on the GPU.
                    if (k >= randomImageWords && (randomClose(got, want) || (isTiny(got) && isTiny(want)))) continue;
                    if (!different++) std::printf("FAIL random program %u (%s), lane %u, word %u: GPU 0x%08x, interpreter 0x%08x\n",
                                                  n, randomFloats(n) ? "floats" : "integers", lane, k, got, want);
                }
            if (different) { std::printf("     %u words differ in program %u\n", different, n); ++failed; }
        }
        if (failed) { std::printf("FAIL GCN random ALU programs on Metal: %u of %u differ\n", failed, randomPrograms); return 1; }
        std::printf("PASS GCN compute on Metal: %u random ALU programs match the interpreter\n", randomPrograms);
        {
            // The f16 conversions by the GPU's own (gcn_cvt_f16rtz, gcn_cvt_f16)
            // give the integer versions' bits: floats spread over every exponent,
            // around half's smallest normal and its largest value, and every half.
            const std::string f16Source = gcnMetalPrelude() + R"MSL(
kernel void f16_check(device atomic_uint* bad [[buffer(0)]], device uint* first [[buffer(1)]], uint id [[thread_position_in_grid]]) {
    const uint xs[4] = { id * 1021u + (id >> 12), 0x38000000u + (id & 0x00ffffffu), 0x477fc000u + (id & 0xffffu), (id * 1021u + (id >> 12)) ^ 0x80000000u };
    for (uint n = 0u; n < 4u; ++n) {
        const float f = as_type<float>(xs[n]);
        if (gcn_cvt_f16rtz(f) != gcn_f16rtz(f)) { if (atomic_fetch_add_explicit(bad, 1u, memory_order_relaxed) == 0u) first[0] = xs[n]; }
    }
    const uint h = id & 0xffffu;
    if (as_type<uint>(gcn_cvt_f16(h)) != as_type<uint>(gcn_f16(h))) { if (atomic_fetch_add_explicit(bad, 1u, memory_order_relaxed) == 0u) first[0] = 0xf1600000u | h; }
}
)MSL";
            NSError* f16Error = nil;
            MTLCompileOptions* f16Options = [MTLCompileOptions new];
            if (@available(macOS 15.0, iOS 18.0, *)) f16Options.mathMode = MTLMathModeSafe;
            id<MTLLibrary> f16Library = [device newLibraryWithSource:[NSString stringWithUTF8String:f16Source.c_str()] options:f16Options error:&f16Error];
            if (!f16Library) { std::printf("FAIL f16 MSL: %s\n", f16Error.localizedDescription.UTF8String); return 1; }
            id<MTLComputePipelineState> f16State = [device newComputePipelineStateWithFunction:[f16Library newFunctionWithName:@"f16_check"] error:&f16Error];
            if (!f16State) { std::printf("FAIL f16 pipeline: %s\n", f16Error.localizedDescription.UTF8String); return 1; }
            id<MTLBuffer> bad = [device newBufferWithLength:4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> first = [device newBufferWithLength:4 options:MTLResourceStorageModeShared];
            std::memset(bad.contents, 0, 4);
            id<MTLCommandBuffer> f16Commands = [queue commandBuffer];
            id<MTLComputeCommandEncoder> f16Encoder = [f16Commands computeCommandEncoder];
            [f16Encoder setComputePipelineState:f16State];
            [f16Encoder setBuffer:bad offset:0 atIndex:0];
            [f16Encoder setBuffer:first offset:0 atIndex:1];
            const NSUInteger f16Threads = NSUInteger(1) << 22;
            [f16Encoder dispatchThreads:MTLSizeMake(f16Threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [f16Encoder endEncoding];
            [f16Commands commit];
            [f16Commands waitUntilCompleted];
            if (f16Commands.error) { std::printf("FAIL f16 GPU: %s\n", f16Commands.error.localizedDescription.UTF8String); return 1; }
            const std::uint32_t wrong = *static_cast<const std::uint32_t*>(bad.contents);
            if (wrong) { std::printf("FAIL GCN f16 conversions on Metal: %u differ, first 0x%08x\n", wrong, *static_cast<const std::uint32_t*>(first.contents)); return 1; }
            std::printf("PASS GCN f16 conversions on Metal: %lu floats and every half match the integer versions\n", (unsigned long)(4 * f16Threads));
        }
    }
    return 0;
}
