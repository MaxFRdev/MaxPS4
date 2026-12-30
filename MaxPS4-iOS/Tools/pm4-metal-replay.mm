// Replays a MaxPS4 capture (Native/PM4Capture.hpp) with the Metal renderer on
// a Mac: the game's bridge (PM4GameMetalBridge, as on the iPhone) receives the
// captured submissions over the captured guest memory, and each displayed
// frame is read back and saved as a PNG, with its average colour. With
// --native both (the default), the capture is replayed twice, with and without
// native Metal textures (the app's "Textures Metal natives" setting), to see
// whether a wrong image comes from them. Captures come from the iPhone app or
// from ps4-boot-probe (MAXPS4_CAPTURE). They hold the game's own data, and so
// do the images: keep both out of the repository.
//
//   xcrun clang++ -std=c++17 -O2 -fobjc-arc -I MaxPS4-iOS MaxPS4-iOS/Native/PM4MetalRenderer.mm \
//     MaxPS4-iOS/Native/PM4GameMetalBridge.mm MaxPS4-iOS/Tools/pm4-metal-replay.mm \
//     -framework Foundation -framework Metal -o pm4-metal-replay
//   pm4-metal-replay capture.mxcap <image directory> [--native both|on|off] [--report] [--passes] [--repeat N] [--sans-vue]
// --gpu-programmes: GPU time by pixel program, from submissions drawn draw by draw (with --report).
// --sans-vue: guest memory is copied for every read, without the in-place view the game gives the renderer.
//
// --passes: the capture also runs through the software GPU (PM4SoftwareRenderer,
// the boot probe's renderer), and after each submission every colour target
// drawn in it is compared, as its average colour, between the software GPU
// and Metal: the first target that differs shows the pass where Metal loses
// the image (Sleeping Dogs' city: lit in software, nearly black in Metal).
// The software GPU is slow: a city frame takes minutes.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "Native/PM4CapturedMemory.hpp"
#include "Native/PM4GameMetalBridge.h"
#include "Native/PM4SoftwareRenderer.hpp"
#include "StoredPNG.hpp"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

using namespace maxps4::gpu;

namespace {
float halfToFloat(uint16_t h) {
    const int e = (h >> 10) & 31;
    const float m = float(h & 1023), s = (h & 0x8000) ? -1.0f : 1.0f;
    if (e == 0) return s * m * std::ldexp(1.0f, -24);
    if (e == 31) return 0;
    return s * (1 + m / 1024) * std::ldexp(1.0f, e - 15);
}
uint8_t unorm8(float v) { return uint8_t(std::lround(std::fmin(1.0f, std::fmax(0.0f, v)) * 255)); }

// The texture's pixels as RGBA8 (bytes as stored: sRGB targets stay encoded),
// or an empty vector and the reason for a format this tool does not convert.
std::vector<uint8_t> readBack(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLTexture> texture,
                              id<MTLSharedEvent> event, uint64_t eventValue, std::string& why) {
    const MTLPixelFormat format = texture.pixelFormat;
    unsigned bytes = 0;
    switch (format) {
    case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatBGR10A2Unorm: bytes = 4; break;
    case MTLPixelFormatRGBA16Float: bytes = 8; break;
    default: why = "format Metal " + std::to_string(unsigned(format)) + " non converti"; return {};
    }
    const NSUInteger width = texture.width, height = texture.height, row = width * bytes;
    id<MTLBuffer> buffer = [device newBufferWithLength:row * height options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    if (!buffer || !command) { why = "allocation Metal"; return {}; }
    if (event) [command encodeWaitForEvent:event value:eventValue]; // the bridge's display copy
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1) toBuffer:buffer destinationOffset:0
   destinationBytesPerRow:row destinationBytesPerImage:row * height];
    [blit endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) { why = "lecture Metal échouée"; return {}; }
    const auto* p = static_cast<const uint8_t*>(buffer.contents);
    std::vector<uint8_t> rgba(width * height * 4);
    for (NSUInteger i = 0; i < width * height; ++i) {
        uint8_t* out = rgba.data() + 4 * i;
        const uint8_t* in = p + bytes * i;
        if (format == MTLPixelFormatRGBA16Float) {
            uint16_t h[4];
            std::memcpy(h, in, 8);
            for (int c = 0; c < 4; ++c) out[c] = unorm8(halfToFloat(h[c]));
        } else if (format == MTLPixelFormatRGB10A2Unorm || format == MTLPixelFormatBGR10A2Unorm) {
            uint32_t v;
            std::memcpy(&v, in, 4);
            const uint8_t low = uint8_t((v & 1023) >> 2), mid = uint8_t(((v >> 10) & 1023) >> 2), high = uint8_t(((v >> 20) & 1023) >> 2);
            const bool bgr = format == MTLPixelFormatBGR10A2Unorm;
            out[0] = bgr ? high : low; out[1] = mid; out[2] = bgr ? low : high; out[3] = uint8_t((v >> 30) * 85);
        } else {
            const bool bgra = format == MTLPixelFormatBGRA8Unorm || format == MTLPixelFormatBGRA8Unorm_sRGB;
            out[0] = bgra ? in[2] : in[0]; out[1] = in[1]; out[2] = bgra ? in[0] : in[2]; out[3] = in[3];
        }
    }
    return rgba;
}

struct Totals { unsigned frames = 0, saved = 0, absent = 0, green = 0; };
// The renderer reads guest memory in place through PM4CapturedMemory::view, as the game's (false: --sans-vue).
static bool memoryView = true;
// --gpu-programmes: one submission every 10 s drawn draw by draw, GPU time by pixel program (in --report).
static bool programTiming = false;

// One replay of the whole capture into a fresh bridge. Returns false when the
// bridge cannot be created or refuses a submission.
bool replay(const PM4Capture& capture, id<MTLDevice> device, bool native, const std::string& directory, bool fullReport, Totals& totals,
            unsigned repeat = 1) {
    // Memory is rebuilt for each replay: the renderer writes into it.
    PM4CapturedMemory memory;
    const std::vector<std::uint8_t> zeros(PM4CapturedMemory::page, 0);
    auto load = [&] {
        memory.clear();
        for (const auto& r : capture.records) {
            if (r.kind == 3) memory.put(r.b, r.payload.data(), r.payload.size());
            else if (r.kind == 6) memory.put(r.b, zeros.data(), zeros.size());
        }
    };
    load();
    // As in the game, the renderer reads guest memory in place (large ranges,
    // textures) through a view; --sans-vue replays it copied, as before.
    if (memoryView) memory.place();
    PM4CapturedMemory* held = &memory;
    MaxPS4GameMemoryReader reader = ^BOOL(uint64_t a, void* d, size_t n) { return held->read(a, d, n) ? YES : NO; };
    MaxPS4GameMemoryWriter writer = ^int32_t(uint64_t a, const void* d, size_t n, uint64_t* failed) {
        if (failed) *failed = 0;
        return held->write(a, d, n) ? 0 : -14;
    };
    MaxPS4GameMemoryView view = nil;
    if (memoryView) view = ^const void*(uint64_t a, size_t n) { return held->view(a, n); };
    MaxPS4GameMetalBridge* bridge = [[MaxPS4GameMetalBridge alloc] initWithDevice:device reader:reader writer:writer view:view
                                                                   nativeTextures:native ? YES : NO];
    if (!bridge) { std::fprintf(stderr, "pont Metal impossible à créer\n"); return false; }
    bridge.asynchronousPipelines = NO; // every draw waits for its pipeline, as a capture should be drawn whole
    if (programTiming) bridge.programProfiling = YES;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    const char* mode = native ? "natives" : "decodees";
    std::printf("\n== textures %s ==\n", native ? "natives (réglage activé)" : "décodées (réglage désactivé)");
    unsigned flip = 0, submissions = 0;
    // --repeat N: the capture N times into the same bridge, its memory reloaded
    // each time, so Metal's targets keep what the frame before left in them
    // (as on the device), unlike a first frame that starts from empty textures.
    bool refused = false;
    for (unsigned pass = 0; pass < repeat && !refused; ++pass) {
    if (pass) { load(); std::printf("-- passage %u de la capture\n", pass + 1); }
    for (const auto& r : capture.records) {
        if (r.kind == 1) {
            if (![bridge restoreCollectorState:reinterpret_cast<const uint32_t*>(r.payload.data()) count:r.payload.size() / 4])
                std::printf("attention : état du collecteur d'une autre taille, ignoré\n");
        } else if (r.kind == 2) {
            ++submissions;
            const int32_t status = [bridge submit:reinterpret_cast<const uint32_t*>(r.payload.data()) count:r.payload.size() / 4];
            if (status) {
                std::printf("soumission %u refusée (%d) : %s\n", submissions, status,
                            bridge.failure ? bridge.failure.UTF8String : "sans détail");
                refused = true;
                break;
            }
        } else if (r.kind == 4) {
            const uint32_t width = r.a & 0xffff, height = r.a >> 16;
            ++flip; ++totals.frames;
            id<MTLTexture> texture = [bridge copyTargetAtAddress:r.b width:width height:height];
            if (!texture) {
                ++totals.absent;
                std::printf("image %u : aucune cible Metal à 0x%llx (%ux%u)\n", flip, (unsigned long long)r.b, width, height);
                continue;
            }
            std::string why;
            const auto rgba = readBack(device, queue, texture, bridge.displayEvent, bridge.displayEventValue, why);
            if (rgba.empty()) { std::printf("image %u : %s\n", flip, why.c_str()); continue; }
            double sum[3] = {};
            for (size_t i = 0; i < rgba.size(); i += 4) for (int c = 0; c < 3; ++c) sum[c] += rgba[i + size_t(c)];
            const double pixels = double(rgba.size() / 4);
            const double R = sum[0] / pixels, G = sum[1] / pixels, B = sum[2] / pixels;
            const uint8_t* centre = rgba.data() + 4 * (size_t(height / 2) * width + width / 2);
            const bool green = G > 48 && G > 2 * R && G > 2 * B;
            totals.green += green;
            char name[64];
            std::snprintf(name, sizeof name, "/metal-%s-%04u.png", mode, flip);
            const bool saved = maxps4::png::write(directory + name, uint32_t(texture.width), uint32_t(texture.height), rgba);
            totals.saved += saved;
            std::printf("image %u : 0x%llx %ux%u, format Metal %u, couleur moyenne R %.0f V %.0f B %.0f, centre R %u V %u B %u A %u%s -> %s%s\n",
                        flip, (unsigned long long)r.b, width, height, unsigned(texture.pixelFormat), R, G, B,
                        centre[0], centre[1], centre[2], centre[3], green ? " · VERT" : "", name + 1, saved ? "" : " (échec)");
        }
    }
    }
    [bridge refreshReport];
    const std::string report = bridge.report.UTF8String;
    if (fullReport) std::printf("\nrapport Metal :\n%s\n", report.c_str());
    else {
        // The lines that say what was drawn, refused or not found.
        size_t at = 0;
        while (at < report.size()) {
            const size_t end = std::min(report.find('\n', at), report.size());
            const std::string line = report.substr(at, end - at);
            for (const char* key : {"Metal : ", "Ignorés", "Calculs", "Affichage", "Dernier ignoré", "Dernier dessin écarté", "Échec Metal"})
                if (line.rfind(key, 0) == 0) { std::printf("%s\n", line.c_str()); break; }
            at = end + 1;
        }
    }
    if (memory.misses) std::printf("lectures hors capture : %llu\n", (unsigned long long)memory.misses.load());
    return true;
}

// The average of a colour target's texels as Metal reads them (texture2d<float>),
// or false for a format it does not read as floats.
bool metalMean(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLTexture> texture, double mean[4]) {
    switch (texture.pixelFormat) {
    case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRG11B10Float: case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatBGR10A2Unorm:
    case MTLPixelFormatR32Float: case MTLPixelFormatRG32Float: case MTLPixelFormatRGBA32Float: case MTLPixelFormatRG16Float:
    case MTLPixelFormatR16Float: case MTLPixelFormatR8Unorm: case MTLPixelFormatRG8Unorm: case MTLPixelFormatR16Unorm:
    case MTLPixelFormatRG16Unorm: case MTLPixelFormatRGBA16Unorm: break;
    default: return false;
    }
    static id<MTLComputePipelineState> rows = nil;
    if (!rows) {
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void rows(texture2d<float, access::read> t [[texture(0)]], device float4* out [[buffer(0)]], uint y [[thread_position_in_grid]]) {\n"
            "    if (y >= t.get_height()) return;\n"
            "    float4 s = 0.0f;\n"
            "    for (uint x = 0; x < t.get_width(); ++x) { float4 v = t.read(uint2(x, y)); s += select(v, float4(0.0f), isnan(v) || isinf(v)); }\n"
            "    out[y] = s;\n}\n" options:nil error:&error];
        if (!library) { std::fprintf(stderr, "kernel de moyenne : %s\n", error.localizedDescription.UTF8String); return false; }
        rows = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"rows"] error:&error];
        if (!rows) return false;
    }
    const NSUInteger height = texture.height;
    id<MTLBuffer> sums = [device newBufferWithLength:height * 16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
    [encoder setComputePipelineState:rows];
    [encoder setTexture:texture atIndex:0];
    [encoder setBuffer:sums offset:0 atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(height, 1, 1) threadsPerThreadgroup:MTLSizeMake(std::min<NSUInteger>(64, height), 1, 1)];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) return false;
    const auto* row = static_cast<const float*>(sums.contents);
    for (int c = 0; c < 4; ++c) mean[c] = 0;
    for (NSUInteger y = 0; y < height; ++y) for (int c = 0; c < 4; ++c) mean[c] += row[4 * y + c];
    const double count = double(texture.width) * double(height);
    for (int c = 0; c < 4; ++c) mean[c] /= count;
    return true;
}

// The capture through the software GPU and Metal side by side (--passes).
bool comparePasses(const PM4Capture& capture, id<MTLDevice> device, bool native) {
    PM4CapturedMemory softMemory, metalMemory;
    const std::vector<std::uint8_t> zeros(PM4CapturedMemory::page, 0);
    for (const auto& r : capture.records) {
        if (r.kind == 3) { softMemory.put(r.b, r.payload.data(), r.payload.size()); metalMemory.put(r.b, r.payload.data(), r.payload.size()); }
        else if (r.kind == 6) { softMemory.put(r.b, zeros.data(), zeros.size()); metalMemory.put(r.b, zeros.data(), zeros.size()); }
    }
    PM4CapturedMemory* soft = &softMemory;
    GCNMemory gcn{[soft](std::uint64_t a, void* d, std::size_t n) { return soft->read(a, d, n); },
                  [soft](std::uint64_t a, const void* d, std::size_t n) { return soft->write(a, d, n); }};
    PM4SoftwareRenderer software(gcn);
    // The colour targets each submission drew into: format and size, draws, programs.
    struct Drawn { unsigned format = 0, number = 0, swap = 0, pitch = 0, height = 0, draws = 0; std::uint64_t firstPS = 0, lastPS = 0; };
    std::map<std::uint64_t, Drawn> drawn;
    auto note = [&](std::uint64_t base, unsigned format, unsigned number, unsigned swap, const PM4Draw& d) {
        if (!base) return;
        Drawn& t = drawn[base];
        if (!t.draws) t.firstPS = d.ps;
        t.format = format; t.number = number; t.swap = swap; t.pitch = d.pitch; t.height = d.height; t.lastPS = d.ps; ++t.draws;
    };
    software.onDraw = [&](const PM4Draw& d) {
        if (!d.colour) return;
        note(d.target, d.format, d.number, d.swap, d);
        for (const auto& more : d.more) note(more.base, more.format, more.number, more.swap, d);
    };
    if (memoryView) metalMemory.place();
    PM4CapturedMemory* held = &metalMemory;
    MaxPS4GameMemoryReader reader = ^BOOL(uint64_t a, void* d, size_t n) { return held->read(a, d, n) ? YES : NO; };
    MaxPS4GameMemoryWriter writer = ^int32_t(uint64_t a, const void* d, size_t n, uint64_t* failed) {
        if (failed) *failed = 0;
        return held->write(a, d, n) ? 0 : -14;
    };
    MaxPS4GameMemoryView view = nil;
    if (memoryView) view = ^const void*(uint64_t a, size_t n) { return held->view(a, n); };
    MaxPS4GameMetalBridge* bridge = [[MaxPS4GameMetalBridge alloc] initWithDevice:device reader:reader writer:writer view:view
                                                                   nativeTextures:native ? YES : NO];
    if (!bridge) { std::fprintf(stderr, "pont Metal impossible à créer\n"); return false; }
    bridge.asynchronousPipelines = NO;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    std::printf("\n== passes : GPU logiciel contre Metal (textures %s), couleur moyenne RVBA par cible ==\n", native ? "natives" : "décodées");
    unsigned submission = 0, flip = 0, differing = 0;
    for (const auto& r : capture.records) {
        if (r.kind == 1) {
            const std::vector<std::uint32_t> words(reinterpret_cast<const std::uint32_t*>(r.payload.data()),
                                                   reinterpret_cast<const std::uint32_t*>(r.payload.data()) + r.payload.size() / 4);
            software.restoreState(words);
            [bridge restoreCollectorState:words.data() count:words.size()];
        } else if (r.kind == 4) {
            std::printf("-- image %u affichée : 0x%llx\n", ++flip, (unsigned long long)r.b);
        } else if (r.kind == 2) {
            ++submission;
            drawn.clear();
            const auto* words = reinterpret_cast<const std::uint32_t*>(r.payload.data());
            const std::size_t count = r.payload.size() / 4;
            const auto started = std::chrono::steady_clock::now();
            software.execute(words, count);
            const double softSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            const int32_t status = [bridge submit:words count:count];
            std::printf("soumission %u : %zu mots, %zu cibles, logiciel %.1f s%s%s\n", submission, count, drawn.size(), softSeconds,
                        status ? " · Metal refusée : " : "", status && bridge.failure ? bridge.failure.UTF8String : "");
            for (const auto& [base, t] : drawn) {
                double sm[4] = {0, 0, 0, 0}, mm[4] = {0, 0, 0, 0};
                const PM4SurfaceFormat f = PM4SurfaceFormat::make(t.format, t.number, t.swap);
                bool softOk = f.bytes && !f.integer() && t.pitch && t.height;
                if (softOk) {
                    std::vector<std::uint8_t> bytes(std::size_t(t.pitch) * t.height * f.bytes);
                    // The pages as the software GPU left them, whatever the
                    // capture knew of them (a target is written, never read
                    // first, so its pages are often missing or partial).
                    for (std::size_t done = 0; done < bytes.size();) {
                        const std::uint64_t at = base + done, page = PM4CapturedMemory::page;
                        const std::size_t chunk = std::min<std::size_t>(bytes.size() - done, page - (at & (page - 1)));
                        const auto found = softMemory.pages.find(at & ~(page - 1));
                        if (found != softMemory.pages.end()) std::memcpy(bytes.data() + done, found->second + (at & (page - 1)), chunk);
                        done += chunk;
                    }
                    for (std::size_t k = 0; softOk && k < std::size_t(t.pitch) * t.height; ++k) {
                        float c[4]; std::uint32_t raw[4];
                        f.load(bytes.data() + k * f.bytes, c, raw);
                        for (int i = 0; i < 4; ++i) sm[i] += std::isfinite(c[i]) ? c[i] : 0;
                    }
                    for (int i = 0; softOk && i < 4; ++i) sm[i] /= double(t.pitch) * t.height;
                }
                id<MTLTexture> texture = [bridge finishedTargetAtAddress:base];
                const bool metalOk = texture && metalMean(device, queue, texture, mm);
                double gap = 0;
                for (int i = 0; i < 3; ++i) gap = std::max(gap, std::fabs(sm[i] - mm[i]));
                const bool differs = softOk && metalOk && gap > 0.05;
                differing += differs;
                std::printf("  %s 0x%llx %ux%u format %u/%u, %u dessins (PS 0x%llx .. 0x%llx) : logiciel %s(%.3f %.3f %.3f %.3f) · Metal %s(%.3f %.3f %.3f %.3f)%s\n",
                            differs ? "≠" : " ", (unsigned long long)base, t.pitch, t.height, t.format, t.number, t.draws,
                            (unsigned long long)t.firstPS, (unsigned long long)t.lastPS, softOk ? "" : "illisible ", sm[0], sm[1], sm[2], sm[3],
                            metalOk ? "" : texture ? "format non lu " : "sans cible ", mm[0], mm[1], mm[2], mm[3], differs ? " · ÉCART" : "");
            }
            if (status) break;
        }
    }
    std::printf("passes comparées : %u soumissions, %u cibles en écart (plus de 0,05 sur R, V ou B) · logiciel : %u dessins rendus, %u échecs%s%s\n",
                submission, differing, software.stats.rendered, software.stats.failed,
                software.stats.error.empty() ? "" : ", dernier : ", software.stats.error.c_str());
    return true;
}
} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc < 3) {
            std::fprintf(stderr, "usage: %s capture.mxcap <dossier des images> [--native both|on|off] [--report] [--passes] [--repeat N] [--sans-vue] [--gpu-programmes]\n", argv[0]);
            return 2;
        }
        std::string native = "both";
        bool fullReport = false, passes = false;
        unsigned repeat = 1;
        for (int k = 3; k < argc; ++k) {
            if (!std::strcmp(argv[k], "--native") && k + 1 < argc) native = argv[++k];
            else if (!std::strcmp(argv[k], "--report")) fullReport = true;
            else if (!std::strcmp(argv[k], "--passes")) passes = true;
            else if (!std::strcmp(argv[k], "--sans-vue")) memoryView = false;
            else if (!std::strcmp(argv[k], "--gpu-programmes")) programTiming = fullReport = true;
            else if (!std::strcmp(argv[k], "--repeat") && k + 1 < argc) repeat = std::max(1, std::atoi(argv[++k]));
            else { std::fprintf(stderr, "option inconnue : %s\n", argv[k]); return 2; }
        }
        if (native != "both" && native != "on" && native != "off") { std::fprintf(stderr, "--native : both, on ou off\n"); return 2; }
        const std::string directory = argv[2];
        [[NSFileManager defaultManager] createDirectoryAtPath:[NSString stringWithUTF8String:directory.c_str()]
                                  withIntermediateDirectories:YES attributes:nil error:nil];
        const PM4Capture capture = PM4Capture::load(argv[1]);
        if (!capture.error.empty() && capture.records.empty()) { std::fprintf(stderr, "%s\n", capture.error.c_str()); return 1; }
        unsigned submissions = 0, flips = 0;
        uint64_t memoryBytes = 0;
        std::string notes;
        for (const auto& r : capture.records) {
            submissions += r.kind == 2; flips += r.kind == 4;
            if (r.kind == 3) memoryBytes += r.payload.size();
            if (r.kind == 5) notes += std::string(r.payload.begin(), r.payload.end()) + "; ";
        }
        std::printf("capture : %zu enregistrements, %u soumissions, %u images, %.1f Mio de mémoire%s%s%s%s\n", capture.records.size(),
                    submissions, flips, double(memoryBytes) / (1 << 20), capture.error.empty() ? "" : " · ", capture.error.c_str(),
                    notes.empty() ? "" : " · notes : ", notes.c_str());
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { std::fprintf(stderr, "aucun GPU Metal\n"); return 1; }
        std::printf("GPU : %s\n", device.name.UTF8String);
        if (passes) return comparePasses(capture, device, native != "off") ? 0 : 1;
        Totals on, off;
        bool ok = true;
        if (native != "off") ok = replay(capture, device, true, directory, fullReport, on, repeat) && ok;
        if (native != "on") ok = replay(capture, device, false, directory, fullReport, off, repeat) && ok;
        std::printf("\nrésumé :");
        if (native != "off") std::printf(" textures natives %u images (%u enregistrées, %u sans cible, %u vertes) ·", on.frames, on.saved, on.absent, on.green);
        if (native != "on") std::printf(" textures décodées %u images (%u enregistrées, %u sans cible, %u vertes)", off.frames, off.saved, off.absent, off.green);
        std::printf("\n");
        return ok ? 0 : 1;
    }
}
