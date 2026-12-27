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
//   pm4-metal-replay capture.mxcap <image directory> [--native both|on|off] [--report]
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "Native/PM4CapturedMemory.hpp"
#include "Native/PM4GameMetalBridge.h"
#include "StoredPNG.hpp"
#include <cmath>
#include <cstdio>
#include <cstring>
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

// One replay of the whole capture into a fresh bridge. Returns false when the
// bridge cannot be created or refuses a submission.
bool replay(const PM4Capture& capture, id<MTLDevice> device, bool native, const std::string& directory, bool fullReport, Totals& totals) {
    // Memory is rebuilt for each replay: the renderer writes into it.
    PM4CapturedMemory memory;
    const std::vector<std::uint8_t> zeros(PM4CapturedMemory::page, 0);
    for (const auto& r : capture.records) {
        if (r.kind == 3) memory.put(r.b, r.payload.data(), r.payload.size());
        else if (r.kind == 6) memory.put(r.b, zeros.data(), zeros.size());
    }
    PM4CapturedMemory* held = &memory;
    MaxPS4GameMemoryReader reader = ^BOOL(uint64_t a, void* d, size_t n) { return held->read(a, d, n) ? YES : NO; };
    MaxPS4GameMemoryWriter writer = ^int32_t(uint64_t a, const void* d, size_t n, uint64_t* failed) {
        if (failed) *failed = 0;
        return held->write(a, d, n) ? 0 : -14;
    };
    MaxPS4GameMetalBridge* bridge = [[MaxPS4GameMetalBridge alloc] initWithDevice:device reader:reader writer:writer view:nil
                                                                   nativeTextures:native ? YES : NO];
    if (!bridge) { std::fprintf(stderr, "pont Metal impossible à créer\n"); return false; }
    bridge.asynchronousPipelines = NO; // every draw waits for its pipeline, as a capture should be drawn whole
    id<MTLCommandQueue> queue = [device newCommandQueue];
    const char* mode = native ? "natives" : "decodees";
    std::printf("\n== textures %s ==\n", native ? "natives (réglage activé)" : "décodées (réglage désactivé)");
    unsigned flip = 0, submissions = 0;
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
    if (memory.misses) std::printf("lectures hors capture : %llu\n", (unsigned long long)memory.misses);
    return true;
}
} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc < 3) {
            std::fprintf(stderr, "usage: %s capture.mxcap <dossier des images> [--native both|on|off] [--report]\n", argv[0]);
            return 2;
        }
        std::string native = "both";
        bool fullReport = false;
        for (int k = 3; k < argc; ++k) {
            if (!std::strcmp(argv[k], "--native") && k + 1 < argc) native = argv[++k];
            else if (!std::strcmp(argv[k], "--report")) fullReport = true;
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
        Totals on, off;
        bool ok = true;
        if (native != "off") ok = replay(capture, device, true, directory, fullReport, on) && ok;
        if (native != "on") ok = replay(capture, device, false, directory, fullReport, off) && ok;
        std::printf("\nrésumé :");
        if (native != "off") std::printf(" textures natives %u images (%u enregistrées, %u sans cible, %u vertes) ·", on.frames, on.saved, on.absent, on.green);
        if (native != "on") std::printf(" textures décodées %u images (%u enregistrées, %u sans cible, %u vertes)", off.frames, off.saved, off.absent, off.green);
        std::printf("\n");
        return ok ? 0 : 1;
    }
}
