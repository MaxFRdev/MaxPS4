// BC6H (T# DFMT 40, HDR textures): the renderer decodes it on the CPU with
// bcdec (iPhones cannot sample BC formats). On a Mac GPU that samples BC6H,
// bcdec's halves must match the GPU's own decoding of the same blocks,
// unsigned and signed, texel for texel.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wall"
#pragma clang diagnostic ignored "-Wextra"
#define BCDEC_IMPLEMENTATION
#include "../Native/bcdec.h"
#pragma clang diagnostic pop
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
namespace {
std::uint32_t noise(std::uint32_t n) { n *= 2654435761u; n ^= n >> 13; n *= 0x5bd1e995u; return n ^ (n >> 15); }
float half(std::uint16_t h) {
    const int sign = h >> 15, exponent = (h >> 10) & 31, mantissa = h & 1023;
    float value = exponent == 0 ? std::ldexp(float(mantissa), -24) : exponent == 31 ? INFINITY : std::ldexp(float(mantissa | 1024), exponent - 25);
    return sign ? -value : value;
}
}
int main() {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { std::puts("SKIP BC6H: no Metal device"); return 0; }
        bool bc = false;
        if (@available(macOS 11.0, iOS 16.4, *)) bc = device.supportsBCTextureCompression;
        if (!bc) { std::puts("SKIP BC6H: this GPU does not sample BC formats"); return 0; }
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void texels(texture2d<half, access::read> image [[texture(0)]], device half4* out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {\n"
            "    out[p.y * image.get_width() + p.x] = image.read(p);\n}\n" options:nil error:&error];
        if (!library) { std::printf("FAIL BC6H kernel: %s\n", error.localizedDescription.UTF8String); return 1; }
        id<MTLComputePipelineState> state = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"texels"] error:&error];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        constexpr unsigned side = 64, blocksWide = side / 4, blockCount = blocksWide * blocksWide;
        // Random blocks: every mode, reserved ones included (both decode those as 0).
        std::vector<std::uint8_t> blocks(blockCount * 16);
        for (std::size_t k = 0; k < blocks.size(); k += 4) { const std::uint32_t w = noise(std::uint32_t(k) + 11); std::memcpy(blocks.data() + k, &w, 4); }
        for (const bool isSigned : {false, true}) {
            MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
                isSigned ? MTLPixelFormatBC6H_RGBFloat : MTLPixelFormatBC6H_RGBUfloat width:side height:side mipmapped:NO];
            descriptor.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
            [texture replaceRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0 withBytes:blocks.data() bytesPerRow:blocksWide * 16];
            id<MTLBuffer> output = [device newBufferWithLength:side * side * 8 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> command = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
            [encoder setComputePipelineState:state];
            [encoder setTexture:texture atIndex:0];
            [encoder setBuffer:output offset:0 atIndex:0];
            [encoder dispatchThreads:MTLSizeMake(side, side, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [encoder endEncoding];
            [command commit];
            [command waitUntilCompleted];
            if (command.error) { std::printf("FAIL BC6H GPU: %s\n", command.error.localizedDescription.UTF8String); return 1; }
            const auto* gpu = static_cast<const std::uint16_t*>(output.contents);
            unsigned exact = 0, close = 0, wrong = 0;
            for (unsigned b = 0; b < blockCount; ++b) {
                std::uint16_t rgb[48];
                bcdec_bc6h_half(blocks.data() + 16 * b, rgb, 12, isSigned ? 1 : 0);
                const unsigned bx = b % blocksWide, by = b / blocksWide;
                for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 4; ++x) for (unsigned c = 0; c < 3; ++c) {
                    const std::uint16_t mine = rgb[y * 12 + x * 3 + c], theirs = gpu[((by * 4 + y) * side + bx * 4 + x) * 4 + c];
                    if (mine == theirs) { ++exact; continue; }
                    const float a = half(mine), g = half(theirs);
                    if ((std::isnan(a) && std::isnan(g)) || std::fabs(a - g) <= std::fabs(g) * 2e-3f) { ++close; continue; }
                    if (wrong++ < 4) std::printf("BC6H %s block %u texel (%u, %u) channel %u: bcdec 0x%04x, GPU 0x%04x\n",
                                                 isSigned ? "signed" : "unsigned", b, x, y, c, mine, theirs);
                }
            }
            std::printf("BC6H %s: %u exact, %u within one rounding, %u different of %u channels\n", isSigned ? "signed" : "unsigned", exact, close, wrong,
                        exact + close + wrong);
            if (wrong) { std::puts("FAIL BC6H: bcdec and the GPU disagree"); return 1; }
        }
        std::puts("PASS BC6H: bcdec decodes like the GPU, unsigned and signed");
    }
    return 0;
}
