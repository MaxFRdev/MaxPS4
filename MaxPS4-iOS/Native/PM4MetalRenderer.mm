#import "PM4MetalRenderer.h"
#include "GCNTranslator.hpp"
#include "PM4ResourceScan.hpp"
#include "PM4Blend.hpp"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wall"
#pragma clang diagnostic ignored "-Wextra"
#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#include "bcdec.h"
#pragma clang diagnostic pop
#include <algorithm>
#include <mach/mach_time.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <unistd.h>
#include <vector>

namespace maxps4::gpu {
// Where the binary archives of compiled pipelines live (AsyncPipelines::openArchive).
static NSURL* archiveFolder() {
    NSURL* caches = [[NSFileManager defaultManager] URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
    return caches ? [caches URLByAppendingPathComponent:@"MaxPS4/metal" isDirectory:YES] : nil;
}
namespace {
// Must match GCNDrawState in gcnMetalPrelude().
// posScale: the game's pixels per texture pixel of a scaled target (GCN_DRAW_SCALED), in what was padding.
struct DrawState { std::uint64_t base, size; std::uint32_t vsUser[16], psUser[17]; std::uint32_t flags, rangeCount; float posScale; std::uint64_t ranges[48]; std::uint32_t stepRate[2]; };
static_assert(sizeof(DrawState) == 552, "GCNDrawState layout");
// Must match GCNDispatchState in gcnMetalComputeEntry().
struct DispatchState { std::uint64_t base, size; std::uint32_t user[16], userCount, rsrc2, rangeCount, ldsBytes; std::uint64_t ranges[48]; };
static_assert(sizeof(DispatchState) == 480, "GCNDispatchState layout");
constexpr std::uint32_t rectList = 1, flipY = 2, scalarSites = 4, indexedDraw = 8, vertexScalarSites = 16, scaledTarget = 32;
// MAXPS4_VS_SITES=0: vertex programs read their constants from memory per vertex.
bool vertexSitesEnabled() {
    static const bool on = [] { const char* v = std::getenv("MAXPS4_VS_SITES"); return !v || std::strcmp(v, "0") != 0; }();
    return on;
}

// CB_BLEND factor codes to Metal; dual-source factors remain unsupported.
bool blendFactor(unsigned code, MTLBlendFactor& out) {
    static const MTLBlendFactor factors[] = {
        MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorSourceColor, MTLBlendFactorOneMinusSourceColor,
        MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendFactorDestinationAlpha,
        MTLBlendFactorOneMinusDestinationAlpha, MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusDestinationColor};
    if (code < sizeof(factors) / sizeof(factors[0])) { out = factors[code]; return true; }
    switch (code) {
    case 10: out = MTLBlendFactorSourceAlphaSaturated; return true;
    case 13: out = MTLBlendFactorBlendColor; return true;
    case 14: out = MTLBlendFactorOneMinusBlendColor; return true;
    case 19: out = MTLBlendFactorBlendAlpha; return true;
    case 20: out = MTLBlendFactorOneMinusBlendAlpha; return true;
    default: return false;
    }
}
bool blendChannel(PM4BlendChannel channel, MTLBlendOperation& operation,
                  MTLBlendFactor& source, MTLBlendFactor& destination) {
    if (!channel.supported()) return false;
    static const MTLBlendOperation operations[] = {MTLBlendOperationAdd, MTLBlendOperationSubtract,
        MTLBlendOperationMin, MTLBlendOperationMax, MTLBlendOperationReverseSubtract};
    operation = operations[channel.operation];
    if (channel.ignoresFactors()) { source = destination = MTLBlendFactorOne; return true; }
    return blendFactor(channel.source, source) && blendFactor(channel.destination, destination);
}
// CB_BLEND_CONTROL as it shapes a pipeline: 0 when blending is off or
// writes the source unchanged (ONE, ZERO, add on both channels), which
// Metal's own no blending does, without a pipeline of its own.
std::uint32_t effectiveBlend(std::uint32_t control) {
    if (!((control >> 30) & 1)) return 0;
    const auto blend = decodePM4Blend(control);
    auto plain = [](const PM4BlendChannel& c) { return c.operation == 0 && c.source == 1 && c.destination == 0; };
    return plain(blend.rgb) && plain(blend.alpha) ? 0 : control;
}
// A point's size in pixels from PA_SU_POINT_SIZE: twice the larger half
// size, 12.4 fixed point; at least one pixel.
float pointPixels(std::uint32_t pointSize) {
    const std::uint32_t half = std::max(pointSize & 0xffffu, pointSize >> 16);
    return std::max(1.0f, 2.0f * float(half) / 16.0f);
}
std::string inputKey(const PM4Draw& d) {
    std::string key(reinterpret_cast<const char*>(d.inputCntl), sizeof d.inputCntl);
    // Points: their size is part of the vertex stage (gcnMetalEntryPoints).
    if (d.primitive == 1) { key += 'P'; key.append(reinterpret_cast<const char*>(&d.pointSize), sizeof d.pointSize); }
    // Colour targets 1-7: their formats, masks and blends shape the pipeline.
    for (const auto& t : d.more) {
        if (!t.base) { key += '\0'; continue; }
        const std::uint32_t words[5] = {t.format | t.number << 8 | t.swap << 16, t.mask, effectiveBlend(t.blend), 1, 0};
        key.append(reinterpret_cast<const char*>(words), sizeof words);
    }
    return key;
}
// The colour attachments a draw renders: bit k for slot k.
unsigned colourSlots(const PM4Draw& d) {
    if (!d.colour) return 0;
    unsigned slots = 1;
    for (unsigned k = 1; k < 8; ++k) if (d.more[k - 1].base) slots |= 1u << k;
    return slots;
}
}

namespace {
// Adds the time until it goes out of scope to `total`, in milliseconds.
// mach_absolute_time reads the counter from the commpage: steady_clock went
// through clock_gettime and mach_continuous_time, about 5% of the submission
// thread for the fifteen watches a draw (Sleeping Dogs, sample in game).
inline double stopwatchMsPerTick() {
    static const double scale = [] {
        mach_timebase_info_data_t base{};
        mach_timebase_info(&base);
        return base.denom ? double(base.numer) / double(base.denom) / 1e6 : 1e-6;
    }();
    return scale;
}
struct Stopwatch {
    double& total; std::uint64_t since = mach_absolute_time();
    ~Stopwatch() { total += double(mach_absolute_time() - since) * stopwatchMsPerTick(); }
};
}

// The previous draw's pipeline when everything findPipeline keys it by is the
// same and no build finished since (a size build replaced by its default one):
// most draws follow one with the same programs and state, and the key (a
// string of the pixel inputs and targets) and its map lookups cost CoD's
// draws microseconds each.
id<MTLRenderPipelineState> PM4MetalRenderer::pipeline(const PM4Draw& d, MTLPixelFormat format, MTLPixelFormat depth) {
    PipelineInputs inputs;
    std::memset(&inputs, 0, sizeof inputs);
    inputs.vs = d.vs; inputs.ps = d.ps;
    inputs.words[0] = d.vsUser[0]; inputs.words[1] = d.vsUser[1]; inputs.words[2] = d.psInputAddr;
    inputs.words[3] = unsigned(format); inputs.words[4] = unsigned(depth); inputs.words[5] = d.blend; inputs.words[6] = d.mask;
    inputs.words[7] = d.primitive; inputs.words[8] = d.pointSize; inputs.words[9] = d.colour;
    std::copy(d.inputCntl, d.inputCntl + 32, inputs.inputCntl);
    for (unsigned k = 0; k < 7; ++k) {
        const auto& t = d.more[k];
        inputs.more[k][0] = std::uint32_t(t.base); inputs.more[k][1] = std::uint32_t(t.base >> 32);
        inputs.more[k][2] = t.format | t.number << 8 | t.swap << 16; inputs.more[k][3] = t.mask; inputs.more[k][4] = t.blend;
    }
    if (riding_) {
        inputs.spare = 1;
        for (unsigned k = 0; k < 7; ++k) inputs.more[k][1] = unsigned(ride_[k + 1]);
    }
    const unsigned readyAdds = async_->readyAdds.load(std::memory_order_acquire);
    if (lastPipeline_.state && lastPipeline_.readyAdds == readyAdds && std::memcmp(&inputs, &lastPipeline_.inputs, sizeof inputs) == 0) {
        untranslated_ = false;
        if (lastPipeline_.depthOnly) ++depthOnlyShared;
        ++pipelinesRecalled;
        return lastPipeline_.state;
    }
    bool depthOnly = false;
    id<MTLRenderPipelineState> state = findPipeline(d, format, depth, depthOnly);
    // Kept only if findPipeline would choose the same now: a depth-only draw
    // whose pixel program was translated just now takes the shared pipeline next.
    bool now = !d.ps;
    if (!d.colour && d.ps) {
        const auto known = psMayKill_.find(d.ps);
        now = known != psMayKill_.end() && !known->second;
    }
    lastPipeline_.state = now == depthOnly ? state : nil;
    if (lastPipeline_.state) { lastPipeline_.inputs = inputs; lastPipeline_.readyAdds = readyAdds; lastPipeline_.depthOnly = depthOnly; }
    return state;
}

id<MTLRenderPipelineState> PM4MetalRenderer::findPipeline(const PM4Draw& d, MTLPixelFormat format, MTLPixelFormat depth, bool& depthOnlyOut) {
    // A depth-only draw (shadow maps, depth prepasses: most of CoD's) runs no
    // pixel program unless it may discard: its pipeline is the vertex
    // program's alone, one for all its pixel programs. Known after the
    // program's first translation; until then the draw builds as before.
    // Gnm's null PS (address 0) writes no colour even with a target bound:
    // its clears of depth and stencil carry one. Translated at address 0, it
    // was refused, and the refusal of {VS, 0} then took every depth and
    // stencil clear with that VS too (Sleeping Dogs: the light volumes'
    // stencil was never cleared and the city stayed black).
    bool depthOnly = !d.ps;
    if (!d.colour && d.ps) {
        const auto known = psMayKill_.find(d.ps);
        depthOnly = known != psMayKill_.end() && !known->second;
    }
    if (depthOnly) ++depthOnlyShared;
    depthOnlyOut = depthOnly;
    // With a colour target (a null PS), the full key: its targets' formats.
    const PipelineKey key = depthOnly && !d.colour ?
        PipelineKey{d.vs, 0, d.vsUser[0], d.vsUser[1], 0, (d.primitive == 1 ? std::to_string(d.pointSize) : std::string()) + rideKey(), unsigned(format), 0u, 0u, unsigned(depth)} :
        PipelineKey{d.vs, d.ps, d.vsUser[0], d.vsUser[1], d.psInputAddr, inputKey(d), unsigned(format),
                    effectiveBlend(d.blend), d.mask, unsigned(depth)};
    untranslated_ = false;
    if (untranslatedPrograms_.count({d.vs, d.ps})) { untranslated_ = true; return nil; }
    if (asyncPipelines) {
        std::lock_guard<std::mutex> lock(async_->mutex);
        const auto ready = async_->ready.find(key);
        if (ready != async_->ready.end()) {
            id<MTLRenderPipelineState> built = ready->second;
            async_->ready.erase(ready);
            // A pipeline Metal refused stays deferred: its draws are skipped.
            if (built) {
                if (pipelines_.count(key)) ++pipelinesReplaced; else ++pipelinesBuilt;
                pipelines_[key] = built;
                return built;
            }
            if (!pipelines_.count(key)) async_->refused.insert(key);
        }
    }
    const auto found = pipelines_.find(key);
    if (found != pipelines_.end()) return found->second;
    if (asyncPipelines) {
        std::lock_guard<std::mutex> lock(async_->mutex);
        // A draw waiting for its pipeline marks it wanted now (the queues' order).
        const auto waiting = async_->pending.find(key);
        if (waiting != async_->pending.end()) {
            waiting->second.wanted->requestAt(AsyncPipelines::nowNs());
            deferred_ = true; return nil;
        }
        if (async_->refused.count(key)) { deferred_ = true; return nil; }
    }
    // A mission's first frames met hundreds of new pipelines, each translated
    // here on the game's submission thread (some programs make 372 KB of MSL):
    // 1-2 images/s. Past 6 ms of translation in a 16 ms window, the draw waits
    // for a later frame, like a pipeline Metal is still building.
    const auto translateStart = std::chrono::steady_clock::now();
    if (asyncPipelines) {
        if (translateStart - translateWindow_ > std::chrono::milliseconds(16)) { translateWindow_ = translateStart; translateWindowMs_ = 0; }
        if (translateWindowMs_ > 6.0) { ++translationsPutOff; deferred_ = true; return nil; }
    }
    struct Spent {
        PM4MetalRenderer& r; std::chrono::steady_clock::time_point since;
        ~Spent() {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count();
            r.translateMs += ms; r.translateWindowMs_ += ms;
        }
    } spent{*this, translateStart};
    GCNTranslateOptions vsOptions;
    vsOptions.stage = GCNStage::vertex; vsOptions.name = "vs_program"; vsOptions.userCount = d.vsUserCount;
    for (unsigned k = 0; k < 16; ++k) vsOptions.userData[k] = d.vsUser[k];
    vsOptions.vertexSites = vertexSitesEnabled() && (native_ || !guest_); // A table built from memory each draw.
    GCNTranslateOptions psOptions;
    psOptions.name = "ps_program"; psOptions.userCount = d.psUserCount;
    psOptions.directLoads = native_ || !guest_; // Each draw is scanned: its table is complete.
    for (unsigned k = 0; k < 16; ++k) psOptions.userData[k] = d.psUser[k];
    compiling = 3;
    const auto vs = translateCached(d.vs, vsOptions);
    // A depth-only draw may have no pixel program (Gnm's null PS): an empty one.
    GCNTranslation ps;
    if ((d.ps || d.colour) && !depthOnly) ps = translateCached(d.ps, psOptions);
    else ps.source = "GCN_FN void ps_program(GCN_THREAD GCNLane& L, GCNMemory M, GCN_THREAD GCNQuad& Q) { (void)L; (void)M; (void)Q; }\n";
    if (d.ps && !depthOnly && ps) psMayKill_[d.ps] = ps.mayKill;
    compiling = 0;
    // A program MaxPS4 cannot translate yet: its draws are left out and the
    // game goes on (CoD's missions met a new instruction every few minutes).
    // A depth-only draw whose pixel program cannot be translated still
    // writes depth, without the program (any discard lost): left out, a
    // depth pre-pass leaves its colour pass (depth test EQUAL) drawing nothing.
    if (vs && !ps && !d.colour && d.ps) {
        if (psMayKill_.emplace(d.ps, false).second) {
            ++depthOnlyUntranslated;
            lastUntranslated = "PS (profondeur seule, dessinée sans) : " + ps.error;
        }
        return findPipeline(d, format, depth, depthOnlyOut);
    }
    if (!vs || !ps) {
        char where[96];
        std::snprintf(where, sizeof where, " (VS 0x%llx, PS 0x%llx)", (unsigned long long)d.vs, (unsigned long long)d.ps);
        lastUntranslated = (!vs ? "VS : " + vs.error : "PS : " + ps.error) + where;
        std::string reason = !vs ? "VS : " + vs.error : "PS : " + ps.error;
        if (const auto at = reason.find(" at 0x"); at != std::string::npos) reason.erase(at);
        if (untranslatedPrograms_.insert({d.vs, d.ps}).second) ++untranslatedReasons[reason];
        untranslated_ = true;
        return nil;
    }
    if (!vs.sites.empty()) {
        auto& kept = vertexSites_[d.vs];
        auto same = std::find_if(kept.begin(), kept.end(), [&](const VertexSites& e) {
            if (e.userRead != vs.userRead) return false;
            for (unsigned k = 0; k < 16; ++k) if ((vs.userRead >> k & 1) && e.user[k] != d.vsUser[k]) return false;
            return true;
        });
        if (same == kept.end()) { if (kept.size() >= 16) kept.clear(); kept.emplace_back(); same = kept.end() - 1; }
        same->userRead = vs.userRead;
        std::copy(d.vsUser, d.vsUser + 16, same->user);
        same->list = vs.sites; same->words = vs.siteWords;
        std::sort(same->list.begin(), same->list.end(), [](const GCNScalarSite& a, const GCNScalarSite& b) { return a.pc < b.pc; });
    }
    if (!depthOnly) {
        ScalarSites& sites = scalarSites_[d.ps];
        sites.list = ps.sites; sites.words = ps.siteWords;
        sites.picks = ps.picks;
        sites.offsets.clear();
        for (const auto& site : ps.sites) sites.offsets.push_back(site.offset);
        scalarLoadsAll += unsigned(ps.sites.size());
        sites.table.clear();
        for (const auto& site : ps.sites) if (site.from[0]) { ++scalarLoadsDirect; sites.table.push_back(site.pc); }
        std::sort(sites.list.begin(), sites.list.end(), [](const GCNScalarSite& a, const GCNScalarSite& b) { return a.pc < b.pc; });
        std::sort(sites.table.begin(), sites.table.end());
    }
    unsigned uintSlots = 0, intSlots = 0;
    if (d.colour) {
        auto note = [&](unsigned slot, MTLPixelFormat f) {
            const int kind = integerFormat(f);
            if (kind == 1) uintSlots |= 1u << slot; else if (kind == 2) intSlots |= 1u << slot;
        };
        note(0, format);
        for (unsigned k = 1; k < 8; ++k)
            if (d.more[k - 1].base) note(k, targetFormat(d.more[k - 1].format, d.more[k - 1].number, d.more[k - 1].swap));
    }
    // Without colour, the pixel program only matters when it may discard.
    const bool fragment = d.colour || ps.mayKill;
    // Each stage in a library of its own: a vertex program drawn with many
    // pixel programs (CoD: one per material) is compiled once, not with each
    // of them (564 libraries for 648 pipelines, about one a second on the
    // iPhone, the mission's scene missing for minutes). The interface is
    // declared the same in both (gcnMetalVertexEntry).
    static const std::uint32_t noInputs[32] = {};
    const std::uint32_t flatParams = fragment ? gcnFlatParams(ps, d.inputCntl) : 0u;
    std::string vertexSource = gcnMetalPrelude(native_, gcnHighestUsed(vs.params), 1, 1) + vs.source +
                               gcnMetalVertexEntry(vs, "vs_program", flatParams, native_, d.primitive == 1 ? pointPixels(d.pointSize) : 0.0f);
    std::string source = fragment ?
        gcnMetalPrelude(native_, 1, gcnHighestUsed(ps.attributes), gcnHighestUsed(ps.colors)) + ps.source +
        gcnMetalFragmentEntry(vs.params, ps, "ps_program", depthOnly ? 0u : d.psInputAddr, depthOnly ? noInputs : d.inputCntl, native_,
                              colourSlots(d), uintSlots, intSlots) : std::string();
    // Tests: a sample Metal's sampler refuses reads as zero instead of filtering in
    // software, which shows whether a draw really takes the native path.
    // Programs with many samples get the same: each inlined gcn_sample carries
    // the whole software sampler (every format, tiling, BC blocks), and CoD's
    // final composite (19 samples of colour targets, always native) never
    // finished its pipeline on the iPhone, so the menu never reached the screen.
    std::size_t sampleSites = 0;
    for (const char* call : {"gcn_sample(M", "gcn_sample_pick(M", "gcn_sample_compare(M", "gcn_gather4(M"})
        for (std::size_t at = 0; (at = ps.source.find(call, at)) != std::string::npos; ++at) ++sampleSites;
    if (native_ && fragment && (nativeSamplesOnly || sampleSites >= manySamples)) {
        if (!nativeSamplesOnly) ++nativeOnlyPrograms;
        // Both forms of gcn_sample (two and three coordinates), the software
        // sampler dropped from the source (gcnNativeOnlyMetal).
        source = gcnNativeOnlyMetal(std::move(source));
    }
    // The vertex program's own samples (rare) too when every sample is native:
    // decided by its pixel program, it would no longer be one library for all.
    if (native_ && nativeSamplesOnly) vertexSource = gcnNativeOnlyMetal(std::move(vertexSource));
    // Only the functions the program reaches: Metal compiles all of them.
    mslBytes += vertexSource.size() + source.size();
    vertexSource = pruneVertex(gcnOutlineMetal(std::move(vertexSource), outline));
    if (fragment) source = gcnPruneMetal(gcnOutlineMetal(std::move(source), outline));
    mslPrunedBytes += vertexSource.size() + source.size();
    // MAXPS4_DUMP_MSL=<adresse PS> (diagnostic) : le MSL final de ce programme pixel et de son VS,
    // dans maxps4-ps-<adresse>.metal du dossier temporaire (code dérivé du jeu : ne pas publier).
    static const std::uint64_t dumpPs = [] { const char* v = std::getenv("MAXPS4_DUMP_MSL"); return v ? std::strtoull(v, nullptr, 0) : 0ull; }();
    if (dumpPs && d.ps == dumpPs) {
        char path[512];
        const char* folder = std::getenv("TMPDIR");
        std::snprintf(path, sizeof path, "%s/maxps4-ps-%llx.metal", folder ? folder : "/tmp", (unsigned long long)d.ps);
        if (FILE* file = std::fopen(path, "w")) {
            std::fprintf(file, "// VS 0x%llx, PS 0x%llx, %zu échantillonnages\n%s\n// ---- pixel ----\n%s\n", (unsigned long long)d.vs,
                         (unsigned long long)d.ps, sampleSites, vertexSource.c_str(), source.c_str());
            std::fclose(file);
            std::fprintf(stderr, "[dump-msl] %s\n", path);
        }
    }
    // MAXPS4_OVERRIDE_MSL=<adresse PS> (diagnostic) : le source pixel de ce programme est lu dans
    // maxps4-ps-<adresse>.override.metal du dossier temporaire, pour mesurer des variantes à la main.
    static const std::uint64_t overridePs = [] { const char* v = std::getenv("MAXPS4_OVERRIDE_MSL"); return v ? std::strtoull(v, nullptr, 0) : 0ull; }();
    if (overridePs && fragment && d.ps == overridePs) {
        char path[512];
        const char* folder = std::getenv("TMPDIR");
        std::snprintf(path, sizeof path, "%s/maxps4-ps-%llx.override.metal", folder ? folder : "/tmp", (unsigned long long)d.ps);
        if (FILE* file = std::fopen(path, "r")) {
            std::string text;
            char chunk[65536];
            for (std::size_t got; (got = std::fread(chunk, 1, sizeof chunk, file)) > 0;) text.append(chunk, got);
            std::fclose(file);
            source = std::move(text);
            std::fprintf(stderr, "[override-msl] %s\n", path);
        }
    }
    MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
    NSError* failure = nil;
    descriptor.depthAttachmentPixelFormat = depth;
    // The depth texture carries the stencil too.
    descriptor.stencilAttachmentPixelFormat = depth == MTLPixelFormatDepth32Float_Stencil8 ? depth : MTLPixelFormatInvalid;
    // Slot 0 is CB_COLOR0; slots 1-7 are the draw's other targets.
    auto attach = [&](unsigned slot, MTLPixelFormat pixelFormat, unsigned mask, std::uint32_t blendControl, bool exported) {
        MTLRenderPipelineColorAttachmentDescriptor* color = descriptor.colorAttachments[slot];
        color.pixelFormat = pixelFormat;
        // A target the program does not export keeps its pixels.
        if (!exported) mask = 0;
        color.writeMask = ((mask & 1) ? MTLColorWriteMaskRed : 0) | ((mask & 2) ? MTLColorWriteMaskGreen : 0) |
                          ((mask & 4) ? MTLColorWriteMaskBlue : 0) | ((mask & 8) ? MTLColorWriteMaskAlpha : 0);
        // Integer attachments cannot blend in Metal (GCN skips it for them too).
        if (!d.colour || !effectiveBlend(blendControl) || integerFormat(pixelFormat)) return true;
        const auto blend = decodePM4Blend(blendControl);
        auto alpha = blend.alpha;
        // Saturation has an alpha factor of one, independently of RGB.
        if (alpha.source == 10) alpha.source = 1;
        if (alpha.destination == 10) alpha.destination = 1;
        MTLBlendFactor cs, cd, as, ad;
        MTLBlendOperation colorOperation, alphaOperation;
        if (!blendChannel(blend.rgb, colorOperation, cs, cd) ||
            !blendChannel(alpha, alphaOperation, as, ad)) {
            fail("blend mode");
            return false;
        }
        color.blendingEnabled = YES;
        color.rgbBlendOperation = colorOperation; color.alphaBlendOperation = alphaOperation;
        color.sourceRGBBlendFactor = cs; color.destinationRGBBlendFactor = cd;
        color.sourceAlphaBlendFactor = as; color.destinationAlphaBlendFactor = ad;
        return true;
    };
    if (riding_) {
        // The open pass's targets, nothing written to them.
        for (unsigned k = 0; k < 8; ++k)
            if (ride_[k] != MTLPixelFormatInvalid && !attach(k, ride_[k], 0, 0, false)) return nil;
    } else {
        if (!attach(0, format, d.mask, d.blend, d.ps != 0)) return nil;
        for (unsigned k = 1; k < 8; ++k) {
            const auto& t = d.more[k - 1];
            if (t.base && !attach(k, targetFormat(t.format, t.number, t.swap), t.mask, t.blend, (ps.colors >> k) & 1)) return nil;
        }
    }
    if (asyncPipelines) {
        // Metal compiles on its own threads: this submission and the next go
        // on without the draws (a new screen's large programs took the iPhone
        // over 10 s each, the game's image frozen meanwhile).
        std::string programs = programWords("VS", d.vs, d.vsUser, d.vsUserCount);
        if (d.vsUserCount >= 2) programs += programWords("Fetch", std::uint64_t(d.vsUser[0]) | std::uint64_t(d.vsUser[1]) << 32, d.vsUser, 0);
        programs += programWords("PS", d.ps, d.psUser, d.psUserCount);
        programs += "\nSources Metal : " + std::to_string(vertexSource.size()) + " octets (sommets), " + std::to_string(source.size()) + " (pixels)";
        auto async = async_;
        const auto wanted = std::make_shared<PM4CompilePriority>();
        wanted->requestAt(AsyncPipelines::nowNs());
        { std::lock_guard<std::mutex> lock(async->mutex);
          async->pending[key] = {std::chrono::steady_clock::now(), "MSL compilation", std::move(programs), wanted}; }
        // Publish under the mutex. A failed upgrade leaves the size build usable.
        auto publish = [key](AsyncPipelines& pool, id<MTLRenderPipelineState> state, NSError* error) {
            const auto built = pool.pending.find(key);
            if (built == pool.pending.end() && !state) return;
            if (built != pool.pending.end()) {
                pool.slowest = std::max(pool.slowest, std::chrono::duration<double>(AsyncPipelines::Clock::now() - built->second.since).count());
                pool.pending.erase(built);
            }
            pool.ready[key] = state;
            pool.readyAdds.fetch_add(1, std::memory_order_release);
            if (!state) pool.lastError = error ? error.localizedDescription.UTF8String : "unknown";
        };
        id<MTLDevice> device = device_;
        async->openArchive(device);
        // The stages' sources: each library is compiled once for all the
        // pipelines whose stage has the same source (AsyncPipelines::libraries).
        struct Stage { NSString* text; std::size_t hash, length; };
        const Stage stages[2] = {{[NSString stringWithUTF8String:vertexSource.c_str()], std::hash<std::string>{}(vertexSource), vertexSource.size()},
                                 {fragment ? [NSString stringWithUTF8String:source.c_str()] : nil, std::hash<std::string>{}(source), source.size()}};
        if (pipelineSources_.insert(stages[0].hash).second) ++vertexSourcesSeen;
        if (fragment && pipelineSources_.insert(stages[1].hash).second) ++pipelineSourcesSeen;
        if (programPairs_.insert({d.vs, fragment ? d.ps : 0}).second) ++programPairsSeen;
        if (vertexPrograms_.insert(d.vs).second) ++vertexProgramsSeen;
        if (fragment && pixelPrograms_.insert(d.ps).second) ++pixelProgramsSeen;
        // Both stages' libraries (the vertex one alone without a pixel program),
        // in whichever order they arrive: the pipeline is made with the last.
        struct Libraries { std::mutex mutex; id<MTLLibrary> got[2]; NSError* error = nil; unsigned left = 0; };
        using Completion = std::function<void(id<MTLRenderPipelineState>, NSError*)>;
        auto build = [=](std::shared_ptr<AsyncPipelines> async, MTLCompileOptions* options, bool fast,
                         AsyncPipelines::Wanted order, Completion finished) {
            auto made = [=](id<MTLLibrary> vertexLibrary, id<MTLLibrary> fragmentLibrary, NSError* error) {
                if (!vertexLibrary || (fragment && !fragmentLibrary)) { finished(nil, error); return; }
                { std::lock_guard<std::mutex> lock(async->mutex);
                  const auto pending = async->pending.find(key);
                  if (pending != async->pending.end()) pending->second.stage = "pipeline Metal (file ou création)"; }
                MTLRenderPipelineDescriptor* own = [descriptor copy];
                own.vertexFunction = [vertexLibrary newFunctionWithName:@"gcn_vertex"];
                own.fragmentFunction = fragment ? [fragmentLibrary newFunctionWithName:@"gcn_fragment"] : nil;
                // The blocks below capture plain locals only: a block in a lambda
                // nested in this one, reading that lambda's captured descriptor,
                // was copied by Metal from a stack address (the app died in
                // _Block_copy on the first archive builds).
                std::shared_ptr<AsyncPipelines> pool = async;
                Completion done = finished;
                MTLRenderPipelineDescriptor* desc = own;
                id<MTLDevice> gpu = device;
                NSArray<id<MTLBinaryArchive>>* lookups = nil;
                { std::lock_guard<std::mutex> lock(pool->mutex); lookups = pool->lookups; }
                if (!lookups) { pool->compile(gpu, desc, done, order); return; }
                // From earlier launches' archives only: a miss compiles as before.
                // Synchronous (a lookup is quick): the asynchronous call with
                // FailOnBinaryArchiveMiss crashed the iPhone's driver, copying a
                // block from a stack address inside dispatch_async.
                desc.binaryArchives = lookups;
                id<MTLRenderPipelineState> found = nil;
                @try {
                    NSError* missed = nil;
                    found = [gpu newRenderPipelineStateWithDescriptor:desc options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                           reflection:nil error:&missed];
                } @catch (NSException*) { found = nil; }
                bool first = false;
                { std::lock_guard<std::mutex> lock(pool->mutex);
                  ++(found ? pool->archiveHits : pool->archiveMisses);
                  first = found && pool->archiveHits == 1; }
                // A lookup that worked: this launch got past the archive code.
                if (first) [[NSFileManager defaultManager] removeItemAtURL:[archiveFolder() URLByAppendingPathComponent:@"unfinished"] error:nil];
                if (found) done(found, nil); else pool->compile(gpu, desc, done, order);
            };
            auto libraries = std::make_shared<Libraries>();
            libraries->left = fragment ? 2 : 1;
            auto arrived = [libraries, made](unsigned which, id<MTLLibrary> library, NSError* error) {
                id<MTLLibrary> vertexLibrary = nil, fragmentLibrary = nil;
                NSError* failure = nil;
                { std::lock_guard<std::mutex> lock(libraries->mutex);
                  libraries->got[which] = library;
                  if (!library && !libraries->error) libraries->error = error;
                  if (--libraries->left) return;
                  vertexLibrary = libraries->got[0]; fragmentLibrary = libraries->got[1]; failure = libraries->error; }
                made(vertexLibrary, fragmentLibrary, failure);
            };
            for (unsigned which = 0; which < (fragment ? 2u : 1u); ++which) {
                const AsyncPipelines::LibraryKey libraryKey{stages[which].hash, stages[which].length, fast};
                NSString* text = stages[which].text;
                AsyncPipelines::LibraryWaiter waiter =
                    [arrived, which](id<MTLLibrary> library, NSError* error) { arrived(which, library, error); };
                id<MTLLibrary> have = nil;
                bool start = false;
                AsyncPipelines::Wanted libraryOrder;
                { std::lock_guard<std::mutex> lock(async->mutex);
                  id<MTLLibrary> kept = async->findLibrary(libraryKey);
                  // A stage already built with default optimisation serves a size build too.
                  if (!kept && !fast) kept = async->findLibrary(AsyncPipelines::LibraryKey{stages[which].hash, stages[which].length, true});
                  if (kept) { have = kept; ++async->librariesShared; }
                  else {
                      auto& build = async->compiling[libraryKey];
                      start = build.waiters.empty();
                      if (start) {
                          ++async->librariesRequested;
                          if (order) build.wanted = std::make_shared<PM4CompilePriority>();
                      } else ++async->librariesShared;
                      build.waiters.push_back(std::move(waiter));
                      libraryOrder = build.wanted;
                      if (order) order->waitFor(which, libraryOrder);
                  } }
                if (have) { waiter(have, nil); continue; }
                if (!start) continue; // the compile in flight calls it
                async->startCompile([=] {
                    const auto asked = AsyncPipelines::Clock::now();
                    [device newLibraryWithSource:text options:options completionHandler:^(id<MTLLibrary> library, NSError* error) {
                        std::vector<AsyncPipelines::LibraryWaiter> waiters;
                        { std::lock_guard<std::mutex> lock(async->mutex);
                          const auto took = AsyncPipelines::Clock::now() - asked;
                          async->libraryMetal.add(took);
                          if (took < std::chrono::milliseconds(100)) ++async->librariesUnder100ms;
                          if (library) async->keepLibrary(libraryKey, library);
                          // Its size build is no longer asked for (see above): its memory goes.
                          if (library && std::get<2>(libraryKey))
                              async->libraries.erase(AsyncPipelines::LibraryKey{std::get<0>(libraryKey), std::get<1>(libraryKey), false});
                          const auto built = async->compiling.find(libraryKey);
                          waiters.swap(built->second.waiters);
                          async->compiling.erase(built); }
                        // Queue the pipelines this library unblocks before the
                        // pump hands its freed compiler slot to another job.
                        for (auto& waiter : waiters) waiter(library, error);
                        async->compileDone();
                    }];
                }, std::move(libraryOrder));
            }
        };
        // Default optimisation did not finish some programs on the iPhone, large or
        // small (over 52 s for one, 2.8 s for size; 0.4 s on a Mac), their draws
        // deferred and the screen black. Upgrade successful size builds after
        // a quiet spell. If the size build fails, the default build is the only
        // way to show its draws: start it without waiting for upgrades.
        MTLCompileOptions* fastest = compileOptions();
        MTLCompileOptions* size = compileOptions();
        if (@available(macOS 13.0, iOS 16.0, *)) size.optimizationLevel = MTLLibraryOptimizationLevelSize;
        auto defaultJob = [weak = std::weak_ptr<AsyncPipelines>(async), build, publish, fastest, ps = d.ps](AsyncPipelines::Wanted order) {
            return [=] {
                const auto pool = weak.lock();
                if (!pool) return;
                { std::lock_guard<std::mutex> lock(pool->mutex);
                  pool->buildingPS = ps;
                  pool->buildingSince = AsyncPipelines::Clock::now(); }
                build(pool, fastest, true, order, [pool, publish](id<MTLRenderPipelineState> state, NSError* error) {
                    { std::lock_guard<std::mutex> lock(pool->mutex);
                      publish(*pool, state, error);
                      char done[48];
                      std::snprintf(done, sizeof done, " 0x%llx %.1f s%s", (unsigned long long)pool->buildingPS,
                                    std::chrono::duration<double>(AsyncPipelines::Clock::now() - pool->buildingSince).count(), state ? "" : " (refus)");
                      pool->defaultsDone += done;
                      pool->running = false; }
                    pool->next();
                });
            };
        };
        { std::lock_guard<std::mutex> lock(async->mutex);
          ++async->sizing;
          async->lastSizeAsked = AsyncPipelines::Clock::now(); }
        build(async, size, false, wanted, [async, publish, defaultJob, key, fragment, wanted](id<MTLRenderPipelineState> state, NSError*) {
            { std::lock_guard<std::mutex> lock(async->mutex);
              --async->sizing;
              if (!state) {
                  async->pending.at(key).stage = "repli Metal (optimisation par défaut)";
                  async->defaults.deferFallback(defaultJob(wanted));
              } else {
                  publish(*async, state, nil);
                  if (fragment) async->defaults.deferUpgrade(defaultJob(nullptr));
                  else ++async->defaultsSkipped;
              } }
            async->next();
        });
        deferred_ = true;
        return nil;
    }
    id<MTLLibrary> vertexLibrary = this->library(vertexSource);
    if (!vertexLibrary) return nil;
    id<MTLLibrary> fragmentLibrary = fragment ? this->library(source) : nil;
    if (fragment && !fragmentLibrary) return nil;
    descriptor.vertexFunction = [vertexLibrary newFunctionWithName:@"gcn_vertex"];
    descriptor.fragmentFunction = fragment ? [fragmentLibrary newFunctionWithName:@"gcn_fragment"] : nil;
    compiling = 2;
    id<MTLRenderPipelineState> state = [device_ newRenderPipelineStateWithDescriptor:descriptor error:&failure];
    compiling = 0;
    if (!state) { fail(std::string("pipeline: ") + failure.localizedDescription.UTF8String); return nil; }
    ++pipelinesBuilt;
    pipelines_[key] = state;
    return state;
}

// One program draws with many render states (targets, blends, depth): each
// state is a pipeline, but the program's translation is the same. Its user
// SGPRs only matter where the translation read them (userRead: the fetch
// shader's address): CoD's draws change the others (constant buffers,
// tables) all the time, and of 1302 translations, 5 were found here.
const PM4MetalRenderer::VertexSites* PM4MetalRenderer::findVertexSites(const PM4Draw& d) const {
    const auto found = vertexSites_.find(d.vs);
    if (found == vertexSites_.end()) return nullptr;
    for (const auto& e : found->second) {
        bool same = true;
        for (unsigned k = 0; k < 16 && same; ++k) same = !(e.userRead >> k & 1) || e.user[k] == d.vsUser[k];
        if (same) return &e;
    }
    return nullptr;
}

GCNTranslation PM4MetalRenderer::translateCached(std::uint64_t address, const GCNTranslateOptions& options) {
    std::string key(reinterpret_cast<const char*>(&address), sizeof address);
    const std::uint32_t flags[3] = {std::uint32_t(options.stage), options.userCount, options.directLoads | std::uint32_t(options.vertexSites) << 1};
    key.append(reinterpret_cast<const char*>(flags), sizeof flags);
    key += options.name;
    // The program's memory may hold another program later (a level loaded):
    // its first words are part of the key, and a called program's are kept.
    auto head = [&](std::uint64_t at, std::uint32_t (&words)[8]) {
        for (unsigned k = 0; k < 8; ++k) words[k] = 0;
        for (unsigned k = 0; k < 8 && code_.read(at + 4 * k, &words[k], 4); ++k) {}
    };
    std::uint32_t words[8];
    head(address, words);
    key.append(reinterpret_cast<const char*>(words), sizeof words);
    // The words at each target of a pair of user SGPRs the translation read.
    auto callees = [&](std::uint32_t read) {
        std::vector<std::uint32_t> out;
        for (unsigned k = 0; k + 1 < 16; ++k)
            if ((read >> k & 3) == 3) {
                head(std::uint64_t(options.userData[k]) | std::uint64_t(options.userData[k + 1]) << 32, words);
                out.insert(out.end(), words, words + 8);
                ++k;
            }
        return out;
    };
    auto& kept = translations_[key];
    for (const auto& entry : kept) {
        bool same = true;
        for (unsigned k = 0; k < 16 && same; ++k)
            if ((entry.made.userRead >> k & 1) && options.userData[k] != entry.user[k]) same = false;
        if (same && entry.made.userRead && callees(entry.made.userRead) != entry.callees) same = false;
        if (same) { ++translationsReused; return entry.made; }
    }
    GCNTranslation made = translateGCN(code_, address, options);
    Translated entry{made, {}, callees(made.userRead)};
    std::copy(options.userData, options.userData + 16, entry.user);
    if (translationBytes_ > (48u << 20)) { translations_.clear(); translationBytes_ = 0; }
    translationBytes_ += made.source.size() + key.size();
    translations_[key].push_back(std::move(entry));
    return made;
}

std::string PM4MetalRenderer::pruneVertex(std::string source) {
    // A second hash, eight bytes at a time.
    std::uint64_t mixed = 0xcbf29ce484222325ull;
    std::size_t at = 0;
    for (std::uint64_t word; at + 8 <= source.size(); at += 8) {
        std::memcpy(&word, source.data() + at, 8);
        mixed = (mixed ^ word) * 0x100000001b3ull; mixed ^= mixed >> 29;
    }
    for (; at < source.size(); ++at) mixed = (mixed ^ static_cast<unsigned char>(source[at])) * 0x100000001b3ull;
    const auto key = std::make_tuple(std::hash<std::string>{}(source), mixed, source.size());
    const auto found = prunedVertex_.find(key);
    if (found != prunedVertex_.end()) return found->second;
    std::string pruned = gcnPruneMetal(source);
    if (prunedVertexBytes_ > (16u << 20)) { prunedVertex_.clear(); prunedVertexBytes_ = 0; }
    prunedVertexBytes_ += pruned.size();
    prunedVertex_.emplace(key, pruned);
    return pruned;
}

// The words of a program, to study a slow pipeline: up to the first
// word that is no instruction, past s_endpgm for code it branches over.
std::string PM4MetalRenderer::programWords(const char* stage, std::uint64_t address, const std::uint32_t* user, unsigned userCount) const {
    std::vector<std::uint32_t> words;
    unsigned zeros = 0;
    for (std::uint32_t word = 0; words.size() < 4096 && zeros < 4 && code_.read(address + 4 * words.size(), &word, 4);) { words.push_back(word); zeros = word ? 0 : zeros + 1; }
    std::size_t end = 0;
    for (GCNInstruction i; end < words.size() && decodeGCNInstruction(words.data() + end, words.size() - end, end, i) == GCNError::none;) end += i.size;
    char text[64];
    std::snprintf(text, sizeof text, "\n%s 0x%llx, %zu mots, SGPR :", stage, (unsigned long long)address, end);
    std::string out = text;
    for (unsigned k = 0; k < userCount && k < 16; ++k) { std::snprintf(text, sizeof text, " %x", user[k]); out += text; }
    out += "\n   ";
    for (std::size_t k = 0; k < end; ++k) { std::snprintf(text, sizeof text, " %08x", words[k]); out += text; }
    return out;
}

void PM4MetalRenderer::listCostly(std::uint64_t address) {
    if (costly_.insert(address).second) programListings += programWords("PS couteux", address, nullptr, 0);
}

std::string PM4MetalRenderer::pipelineStatus() const {
    std::lock_guard<std::mutex> lock(async_->mutex);
    // Which programs still run their size build, and what the queue is doing.
    char queue[512];
    std::snprintf(queue, sizeof queue,
                  " · bibliothèques : %u demandées, %u partagées, %u en compilation, %zu en file, appel Metal moy. %.2f s, max %.1f s, %u en moins de 0,1 s"
                  " (sources MSL : %u de sommets pour %u programmes, %u de pixels pour %u programmes, %u paires) · pipelines Metal : %u en création, %zu en file",
                  async_->librariesRequested, async_->librariesShared, async_->compilesRunning, async_->compileQueue.size(),
                  async_->libraryMetal.mean(), async_->libraryMetal.maximum, async_->librariesUnder100ms,
                  vertexSourcesSeen.load(), vertexProgramsSeen.load(), pipelineSourcesSeen.load(), pixelProgramsSeen.load(), programPairsSeen.load(),
                  async_->pipelinesRunning, async_->pipelineQueue.size());
    std::string defaults = queue;
    const auto now = AsyncPipelines::Clock::now();
    const double oldestLibrary = async_->compileQueue.empty() ? 0 :
        std::chrono::duration<double>(now - async_->compileQueue.front().enqueued).count();
    std::snprintf(queue, sizeof queue, " · attente bibliothèque : moy. %.2f s, max %.2f s (%u départs), plus ancienne %.2f s",
                  async_->libraryWait.mean(), async_->libraryWait.maximum, async_->libraryWait.count, oldestLibrary);
    defaults += queue;
    const double oldestQueued = async_->pipelineQueue.empty() ? 0 :
        std::chrono::duration<double>(now - async_->pipelineQueue.front().enqueued).count();
    const double oldestActive = async_->pipelineActive.empty() ? 0 :
        std::chrono::duration<double>(now - *async_->pipelineActive.begin()).count();
    std::snprintf(queue, sizeof queue,
                  " · attente pipeline : moy. %.2f s, max %.2f s (%u départs), plus ancienne %.2f s"
                  " · appel Metal : moy. %.2f s, max %.2f s (%u retours), plus ancien actif %.2f s",
                  async_->pipelineWait.mean(), async_->pipelineWait.maximum, async_->pipelineWait.count, oldestQueued,
                  async_->pipelineMetal.mean(), async_->pipelineMetal.maximum, async_->pipelineMetal.count, oldestActive);
    defaults += queue;
    std::snprintf(queue, sizeof queue, " · builds par défaut : %zu replis, %zu optimisations en attente, %u inutiles (profondeur seule), %u optimisations abandonnées · bibliothèques gardées : %zu, %u libérées · MSL : %llu Ko, %llu Ko après élagage",
                  async_->defaults.fallbacks(), async_->defaults.upgrades(), async_->defaultsSkipped, async_->defaults.dropped(), async_->libraries.size(), async_->librariesDropped, (unsigned long long)(mslBytes >> 10), (unsigned long long)(mslPrunedBytes >> 10));
    defaults = async_->archiveReport() + defaults + queue;
    if (async_->running) {
        std::snprintf(queue, sizeof queue, ", PS 0x%llx depuis %.1f s", (unsigned long long)async_->buildingPS,
                      std::chrono::duration<double>(std::chrono::steady_clock::now() - async_->buildingSince).count());
        defaults += queue;
    }
    if (!async_->defaultsDone.empty()) defaults += ", finies :" + async_->defaultsDone;
    if (async_->pending.empty()) {
        if (async_->slowest <= 0) return {};
        char built[48];
        std::snprintf(built, sizeof built, " · plus lent construit %.1f s", async_->slowest);
        return built + defaults;
    }
    const auto oldest = std::min_element(async_->pending.begin(), async_->pending.end(),
        [](const auto& a, const auto& b) { return a.second.since < b.second.since; });
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - oldest->second.since).count();
    char text[192];
    std::snprintf(text, sizeof text, " · plus lent construit %.1f s · plus ancien : %s %.1f s, VS 0x%llx / PS 0x%llx", async_->slowest,
                  oldest->second.stage, seconds, (unsigned long long)std::get<0>(oldest->first),
                  (unsigned long long)std::get<1>(oldest->first));
    // Long enough to be worth rebuilding on a Mac.
    return seconds < 5 ? text + defaults : text + defaults + oldest->second.programs;
}

MTLCompileOptions* PM4MetalRenderer::compileOptions() {
    MTLCompileOptions* options = [MTLCompileOptions new];
    if (@available(macOS 15.0, iOS 18.0, *)) options.mathMode = MTLMathModeSafe;
    else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        options.fastMathEnabled = NO;
#pragma clang diagnostic pop
    }
    return options;
}

id<MTLLibrary> PM4MetalRenderer::library(const std::string& source, MTLCompileOptions* options) {
    NSError* failure = nil;
    compiling = 1;
    id<MTLLibrary> library = [device_ newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                                   options:options ? options : compileOptions() error:&failure];
    compiling = 0;
    if (!library) fail(std::string("MSL: ") + failure.localizedDescription.UTF8String);
    return library;
}

id<MTLComputePipelineState> PM4MetalRenderer::kernel(const PM4Dispatch& c) {
    const auto key = std::make_pair(c.program, c.rsrc2);
    if (asyncPipelines) {
        // Its default build, done in the background, replaces the size build.
        id<MTLComputePipelineState> upgraded = nil;
        { std::lock_guard<std::mutex> lock(async_->mutex);
          const auto ready = async_->kernelsReady.find(key);
          if (ready != async_->kernelsReady.end()) { upgraded = ready->second; async_->kernelsReady.erase(ready); } }
        if (upgraded) { kernels_[key] = upgraded; ++kernelsUpgraded; }
    }
    const auto found = kernels_.find(key);
    if (found != kernels_.end()) return found->second;
    // Refused once, refused again: not translated at every dispatch (CoD's
    // missions retranslated one 8176 times).
    if (const auto failed = kernelFailures_.find(key); failed != kernelFailures_.end()) { fail(failed->second); return nil; }
    struct Remember {
        PM4MetalRenderer& r; std::pair<std::uint64_t, std::uint32_t> key; bool done = false;
        ~Remember() { if (!done && !r.error.empty()) r.kernelFailures_[key] = r.error; }
    } remember{*this, key};
    GCNTranslateOptions options;
    options.stage = GCNStage::compute; options.name = "cs_program"; options.userCount = c.userCount;
    // The translator's own limit: 1024 refused CoD's larger kernels (lighting, post-processing).
    for (unsigned k = 0; k < 16; ++k) options.userData[k] = c.user[k];
    compiling = 3;
    const auto cs = translateGCN(code_, c.program, options);
    compiling = 0;
    if (!cs) { fail("CS translation: " + cs.error); return nil; }
    const unsigned ldsBytes = ((c.rsrc2 >> 15) & 0x1ff) * 512;
    if (cs.lds && ldsBytes > device_.maxThreadgroupMemoryLength)
        { fail("compute LDS of " + std::to_string(ldsBytes) + " bytes, over Metal's threadgroup memory"); return nil; }
    // An LDS that takes all of it (32 KiB) leaves no room for the group's
    // vote: that goes to device memory instead (gcnDeviceVote).
    const bool deviceVote = cs.lds && 16 + ldsBytes > device_.maxThreadgroupMemoryLength;
    std::string source = gcnPruneMetal(gcnOutlineMetal(gcnMetalPrelude(native_, 1, 1, 1) + (deviceVote ? gcnDeviceVote() : std::string()) +
                                                       cs.source + gcnMetalComputeEntry("cs_program", cs.lds, true, deviceVote, native_), outline));
    // MAXPS4_DUMP_MSL=<adresse> et MAXPS4_OVERRIDE_MSL=<adresse> (diagnostic) valent aussi pour un
    // programme de calcul : maxps4-cs-<adresse>.metal, et .override.metal lu à sa place.
    {
        static const std::uint64_t dumpCs = [] { const char* v = std::getenv("MAXPS4_DUMP_MSL"); return v ? std::strtoull(v, nullptr, 0) : 0ull; }();
        static const std::uint64_t overrideCs = [] { const char* v = std::getenv("MAXPS4_OVERRIDE_MSL"); return v ? std::strtoull(v, nullptr, 0) : 0ull; }();
        const char* folder = std::getenv("TMPDIR");
        char path[512];
        if (dumpCs && c.program == dumpCs) {
            std::snprintf(path, sizeof path, "%s/maxps4-cs-%llx.metal", folder ? folder : "/tmp", (unsigned long long)c.program);
            if (FILE* file = std::fopen(path, "w")) {
                std::fprintf(file, "%s", source.c_str());
                std::fclose(file);
                std::fprintf(stderr, "[dump-msl] %s\n", path);
            }
        }
        if (overrideCs && c.program == overrideCs) {
            std::snprintf(path, sizeof path, "%s/maxps4-cs-%llx.override.metal", folder ? folder : "/tmp", (unsigned long long)c.program);
            if (FILE* file = std::fopen(path, "r")) {
                std::string text;
                char chunk[65536];
                for (std::size_t got; (got = std::fread(chunk, 1, sizeof chunk, file)) > 0;) text.append(chunk, got);
                std::fclose(file);
                source = std::move(text);
                std::fprintf(stderr, "[override-msl] %s\n", path);
            }
        }
    }
    // A dispatch waits for its kernel: the game's submission stops meanwhile
    // (CoD's mission: 5.9 s stuck on a kernel's compile behind the pipelines',
    // then closed by iOS). In game (asyncPipelines), it is built for size, which
    // the iPhone compiles many times faster than default optimisation (see
    // pipeline()), and its default build follows in the background.
    MTLCompileOptions* sizeBuild = nil;
    if (asyncPipelines) {
        sizeBuild = compileOptions();
        if (@available(macOS 13.0, iOS 16.0, *)) sizeBuild.optimizationLevel = MTLLibraryOptimizationLevelSize;
    }
    // In game, asked at user-interactive QoS from a queue of its own: Metal's
    // compiler service works at the asking thread's priority, and this compile,
    // which the submission waits for, queued behind the pipelines' (CoD's
    // mission: 38.9 s of submissions in compute, 4.9 s the time before).
    id<MTLDevice> device = device_;
    NSString* text = [NSString stringWithUTF8String:source.c_str()];
    MTLCompileOptions* settings = sizeBuild ? sizeBuild : compileOptions();
    __block id<MTLLibrary> library = nil;
    __block id<MTLComputePipelineState> state = nil;
    __block NSError* failure = nil;
    dispatch_block_t build = ^{
        NSError* error = nil;
        library = [device newLibraryWithSource:text options:settings error:&error];
        if (!library) { failure = error; return; }
        state = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"gcn_compute"] error:&error];
        if (!state) failure = error;
    };
    compiling = 1;
    const auto compileStarted = std::chrono::steady_clock::now();
    if (asyncPipelines) {
        static dispatch_queue_t urgent = dispatch_queue_create("maxps4.metal.kernel",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        dispatch_semaphore_t built = dispatch_semaphore_create(0);
        dispatch_async(urgent, ^{ build(); dispatch_semaphore_signal(built); });
        dispatch_semaphore_wait(built, DISPATCH_TIME_FOREVER);
    } else build();
    compiling = 0;
    const double compileMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compileStarted).count();
    kernelCompileMs += compileMs;
    kernelCompileMaxMs = std::max(kernelCompileMaxMs, compileMs);
    if (!library) { fail(std::string("MSL: ") + (failure ? failure.localizedDescription.UTF8String : "unknown")); return nil; }
    if (!state) { fail(std::string("compute pipeline: ") + (failure ? failure.localizedDescription.UTF8String : "unknown")); return nil; }
    ++kernelsBuilt;
    if (cs.lds) { ldsKernels_[key] = ldsBytes; ++ldsKernelsBuilt; }
    if (deviceVote) voteKernels_.insert(key); else voteKernels_.erase(key);
    if (kernelsBuilt <= 4) listProgram("CS", c.program, c.user, c.userCount, true);
    kernels_[key] = state;
    remember.done = true;
    if (sizeBuild) upgradeKernel(key, source);
    return state;
}

void PM4MetalRenderer::upgradeKernel(std::pair<std::uint64_t, std::uint32_t> key, const std::string& source) {
    std::shared_ptr<AsyncPipelines> async = async_;
    id<MTLDevice> device = device_;
    NSString* text = [NSString stringWithUTF8String:source.c_str()];
    MTLCompileOptions* options = compileOptions();
    { std::lock_guard<std::mutex> lock(async->mutex);
      // A default build, as the pipelines': one at a time once no size build is
      // left (AsyncPipelines::next), which it lets run again when it ends.
      async->defaults.deferUpgrade([weak = std::weak_ptr<AsyncPipelines>(async), device, text, options, key] {
          // The blocks capture plain locals only (see pipeline()).
          std::shared_ptr<AsyncPipelines> pool = weak.lock();
          if (!pool) return;
          id<MTLDevice> gpu = device;
          NSString* program = text;
          MTLCompileOptions* settings = options;
          const auto which = key;
          pool->startCompile([pool, gpu, program, settings, which] {
              std::shared_ptr<AsyncPipelines> owner = pool;
              id<MTLDevice> metal = gpu;
              const auto kernelKey = which;
              [metal newLibraryWithSource:program options:settings completionHandler:^(id<MTLLibrary> library, NSError*) {
                  owner->compileDone();
                  auto end = [owner, kernelKey](id<MTLComputePipelineState> state) {
                      { std::lock_guard<std::mutex> lock(owner->mutex);
                        if (state) owner->kernelsReady[kernelKey] = state;
                        owner->running = false; }
                      owner->next();
                  };
                  id<MTLFunction> function = library ? [library newFunctionWithName:@"gcn_compute"] : nil;
                  if (!function) { end(nil); return; }
                  [metal newComputePipelineStateWithFunction:function
                                           completionHandler:^(id<MTLComputePipelineState> state, NSError*) { end(state); }];
              }];
          });
      }); }
    async->next();
}

// Gnmx's buffer fill (cs_set_uint): out[i] = table[i & mask] below a count (1).
// CoD's clear: out[i] = constant buffer's first word below out's record count (2).
int PM4MetalRenderer::fillProgram(std::uint64_t address) {
    const auto known = fillPrograms_.find(address);
    if (known != fillPrograms_.end()) return known->second;
    static const char* const table[] = {
        "s_mov_b32 vcc_hi, 0xd", "s_lshl_b32 vcc_lo, s12, 6", "s_buffer_load_dword s12, s[8:11], 0x0",
        "v_add_i32 v0, vcc, vcc_lo, v0", "s_waitcnt lgkmcnt(0)", "v_cmpx_gt_u32 vcc, s12, v0", "s_cbranch_execz 18",
        "s_buffer_load_dword s8, s[8:11], 0x1", "s_waitcnt lgkmcnt(0)", "v_and_b32 v1, s8, v0",
        "buffer_load_format_x v1, v1, s[0:3], 0 idxen", "v_cmpx_gt_u32 s[0:1], s6, v0", "s_waitcnt vmcnt(0) lgkmcnt(15)",
        "buffer_store_format_x v1, v0, s[4:7], 0 idxen", "s_endpgm", nullptr};
    // CoD's missions ran it about 75 times a second, each a GPU wait and 2.3 MiB
    // copied in and out (22 s of waiting in 80 s, 2 images/s).
    static const char* const constant[] = {
        "s_mov_b32 vcc_hi, 0x9", "s_buffer_load_dword s4, s[4:7], 0x0", "s_mul_i32 vcc_lo, s8, 64",
        "v_sad_u32 v0, vcc_lo, 0, v0", "s_waitcnt lgkmcnt(0)", "v_mov_b32 v1, s4", "v_cmpx_gt_u32 s[4:5], s2, v0",
        "buffer_store_format_x v1, v0, s[0:3], 0 idxen", "s_endpgm", nullptr};
    std::uint32_t words[32] = {};
    const bool readable = code_.read(address, words, sizeof words);
    auto matches = [&](const char* const* expected, const char* shifted, const char* multiplied) {
        if (!readable) return false;
        std::size_t at = 0;
        for (const char* const* line = expected; *line; ++line) {
            GCNInstruction i;
            if (decodeGCNInstruction(words + at, 32 - at, at, i) != GCNError::none) return false;
            const std::string text = gcnDisassemble(i);
            // Sonic Mania's compiler multiplies where Mortal Kombat's shifts.
            if (text != *line && !(std::string(*line) == shifted && text == multiplied) &&
                !(std::string(*line) == multiplied && text == shifted)) return false;
            at += i.size;
        }
        return true;
    };
    int kind = matches(table, "s_lshl_b32 vcc_lo, s12, 6", "s_mul_i32 vcc_lo, s12, 64") ? 1
             : matches(constant, "s_lshl_b32 vcc_lo, s8, 6", "s_mul_i32 vcc_lo, s8, 64") ? 2 : 0;
    return fillPrograms_[address] = kind;
}

// A fill without its kernel, whose lanes cost far more than the stores: a blit
// into a target, or a write to guest memory. False: run it as any dispatch.
bool PM4MetalRenderer::fillDispatch(const PM4Dispatch& c, id<MTLCommandBuffer> commands) {
    if ((c.rsrc2 & 0x380) != 0x80 || c.threads[0] != 64 || c.threads[1] != 1 || c.threads[2] != 1 ||
        c.groups[1] != 1 || c.groups[2] != 1) return false;
    const int kind = fillProgram(c.program);
    if (!kind || c.userCount != (kind == 1 ? 12u : 8u)) return false;
    // A fill that goes to its kernel costs a GPU wait: the report says why.
    auto refuse = [&](const char* why, std::uint64_t at = 0, std::uint64_t length = 0) {
        ++fillsRefused;
        char text[128];
        std::snprintf(text, sizeof text, "%s 0x%llx, %llu octets", why, (unsigned long long)at, (unsigned long long)length);
        fillRefusal = text;
        return false;
    };
    auto base = [&](unsigned k) { return std::uint64_t(c.user[k]) | std::uint64_t(c.user[k + 1] & 0xfff) << 32; };
    auto dwords = [&](unsigned k) { // One 32-bit uint per 4-byte record, unswizzled.
        return ((c.user[k + 1] >> 16) & 0x3fff) == 4 && !(c.user[k + 1] >> 30) && (c.user[k + 3] & 7) == 4 &&
               ((c.user[k + 3] >> 12) & 7) == 4 && ((c.user[k + 3] >> 15) & 15) == 4;
    };
    std::uint32_t limits[2], value = 0; // Count and mask.
    std::uint64_t bytes = 0, address = 0;
    if (kind == 1) {
        if (!dwords(0) || !dwords(4)) return refuse("format", base(4));
        if (!c.user[10] || !code_.read(base(8), limits, sizeof limits)) return refuse("limites illisibles", base(8));
        if (limits[1]) return refuse("motif de plusieurs valeurs", base(4), limits[1]);
        if (c.user[2] && !code_.read(base(0), &value, 4)) return refuse("valeur illisible", base(0));
        bytes = 4 * std::min<std::uint64_t>({std::uint64_t(c.groups[0]) * 64, limits[0], c.user[6]});
        address = base(4);
    } else {
        // s[0:3]: the buffer written, its record count the limit; s[4:7]: the value's constant buffer.
        if (!dwords(0)) return refuse("format", base(0));
        if (!c.user[6] || !code_.read(base(4), &value, 4)) return refuse("valeur illisible", base(4));
        bytes = 4 * std::min<std::uint64_t>(std::uint64_t(c.groups[0]) * 64, c.user[2]);
        address = base(0);
    }
    if (std::getenv("MAXPS4_TRACE_DEPTH"))
        std::fprintf(stderr, "[trace-fill] 0x%llx, %llu octets, valeur 0x%08x\n", (unsigned long long)address, (unsigned long long)bytes, value);
    if (!bytes || bytes > (256ull << 20)) return refuse("taille", address, bytes);
    auto overlaps = [&](std::uint64_t at, std::uint64_t length) { return address < at + length && at < address + bytes; };
    Target* target = nullptr;
    for (auto& [at, candidate] : targets_) {
        if (!candidate.texture) continue;
        const std::uint64_t row = candidate.width() * bytesPerPixel(candidate.texture.pixelFormat), length = row * candidate.height();
        if (!overlaps(at, length)) continue;
        if (target) return refuse("deux cibles", address, bytes);
        if (at != address) return refuse("cible decalee", at, bytes);
        if (bytes % row) return refuse("lignes partielles", at, bytes);
        if (bytes > length) return refuse("plus grand que la cible", at, bytes);
        if (candidate.fresh && bytes < length) return refuse("cible neuve partielle", at, bytes);
        target = &candidate;
    }
    if (!target && !writeGuest_) return refuse("sans ecriture", address, bytes);
    if (!target) for (const auto& [at, length] : inPlace_) if (overlaps(at, length)) return refuse("zone partagee", address, bytes);
    auto fill = fills_.find(value);
    if (fill == fills_.end() || fill->second.length < bytes) {
        if (fills_.size() >= 4) fills_.clear();
        id<MTLBuffer> buffer = [device_ newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        if (!buffer) return false;
        std::fill_n(static_cast<std::uint32_t*>(buffer.contents), bytes / 4, value);
        fill = fills_.insert_or_assign(value, buffer).first;
    }
    if (target) {
        if (encoder_) { ++passEnds[0]; endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil; }
        // Rendered smaller: the whole target filled at its own size, a part of it once back at the game's.
        const std::uint64_t guestRow = target->width() * bytesPerPixel(target->texture.pixelFormat);
        if (target->scaled() && bytes != guestRow * target->height() && !unscale(*target, commands)) return refuse("cible reduite partielle", address, bytes);
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        if (!blit) return false;
        const std::uint64_t row = target->texture.width * bytesPerPixel(target->texture.pixelFormat);
        const std::uint64_t rows = target->scaled() ? target->texture.height : bytes / row;
        [blit copyFromBuffer:fill->second sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row * rows
                  sourceSize:MTLSizeMake(target->texture.width, rows, 1)
                   toTexture:target->texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        target->fresh = false;
        ++dispatchesEncoded;
        ++targetsSynced;
        char line[96];
        std::snprintf(line, sizeof line, "\n  - remplissage 0x%08x, %llu octets", value, (unsigned long long)bytes);
        if (displayProbes && probeFrame_ && shown_.count(address)) {
            ++fillProbeRequests;
            char probeLine[128];
            std::snprintf(probeLine, sizeof probeLine, "\n  - 0x%llx apres remplissage 0x%08x :", (unsigned long long)address, value);
            probe(target->texture, address, probeLine, commands);
        }
        noteInto(address, line);
    } else {
        std::uint64_t failedAddress = address;
        ++guestWrites_;
        if (writeGuest_(address, fill->second.contents, bytes, &failedAddress) != 0) return false;
        writebackBytes += bytes;
        // Copies taken for this command buffer predate the fill.
        for (auto it = shared_.begin(); it != shared_.end();)
            it = overlaps(it->first.first, it->first.second) ? shared_.erase(it) : std::next(it);
    }
    ++fillsDone;
    lastDispatchNote_ = target ? "remplissage d'une cible" : "remplissage de la memoire du jeu";
    return true;
}

// The GCNNativeTexture argument encoder, made once (draws and kernels).
void PM4MetalRenderer::makeNativeArguments() {
    if (nativeArguments_) return;
    auto argument = [](MTLDataType type, NSUInteger index) {
        MTLArgumentDescriptor* a = [MTLArgumentDescriptor argumentDescriptor];
        a.dataType = type; a.index = index;
        if (type == MTLDataTypeTexture) a.textureType = MTLTextureType2D;
        return a;
    };
    nativeArguments_ = [device_ newArgumentEncoderWithArguments:@[argument(MTLDataTypeTexture, 0), argument(MTLDataTypeUInt, 1),
                                                                  argument(MTLDataTypeUInt4, 2), argument(MTLDataTypeUInt4, 3),
                                                                  argument(MTLDataTypeTexture, 4), argument(MTLDataTypeUInt4, 5),
                                                                  argument(MTLDataTypeUInt4, 6), argument(MTLDataTypeTexture, 7),
                                                                  argument(MTLDataTypeUInt4, 8), argument(MTLDataTypeUInt4, 9),
                                                                  argument(MTLDataTypeSampler, 10), argument(MTLDataTypeSampler, 11),
                                                                  argument(MTLDataTypeSampler, 12), argument(MTLDataTypeUInt4, 13),
                                                                  argument(MTLDataTypeUInt4, 14), argument(MTLDataTypeUInt4, 15),
                                                                  argument(MTLDataTypeTexture, 16), argument(MTLDataTypeUInt4, 17),
                                                                  argument(MTLDataTypeUInt4, 18), argument(MTLDataTypeSampler, 19),
                                                                  argument(MTLDataTypeUInt4, 20),
                                                                  argument(MTLDataTypeTexture, 21), argument(MTLDataTypeUInt4, 22), argument(MTLDataTypeUInt4, 23), argument(MTLDataTypeSampler, 24), argument(MTLDataTypeUInt4, 25), argument(MTLDataTypeTexture, 26), argument(MTLDataTypeUInt4, 27), argument(MTLDataTypeUInt4, 28), argument(MTLDataTypeSampler, 29), argument(MTLDataTypeUInt4, 30), argument(MTLDataTypeTexture, 31), argument(MTLDataTypeUInt4, 32), argument(MTLDataTypeUInt4, 33), argument(MTLDataTypeSampler, 34), argument(MTLDataTypeUInt4, 35), argument(MTLDataTypeTexture, 36), argument(MTLDataTypeUInt4, 37), argument(MTLDataTypeUInt4, 38), argument(MTLDataTypeSampler, 39), argument(MTLDataTypeUInt4, 40),
                                                                  argument(MTLDataTypeUInt4, 41), argument(MTLDataTypeUInt4, 42), argument(MTLDataTypeUInt4, 43), argument(MTLDataTypeUInt4, 44)]];
}

bool PM4MetalRenderer::dispatch(const PM4Dispatch& c, id<MTLCommandBuffer> commands) {
    error.clear();
    lastDispatchNote_.clear();
    if (!c.program || !c.groups[0] || !c.groups[1] || !c.groups[2]) return true; // nothing to run
    const std::uint64_t tx = std::max(1u, c.threads[0]), ty = std::max(1u, c.threads[1]), tz = std::max(1u, c.threads[2]);
    // Copies of the ranges the program addresses, as for a draw (copy mode only).
    if (guest_) return fail("compute with a guest memory window");
    // A fill writes guest memory at once: stores still pending go back first.
    if (!pendingGuestWrites_.empty() && fillProgram(c.program)) { flushWanted_ = true; ++flushesWanted; return false; }
    struct Timed {
        double& ms; std::uint64_t since = mach_absolute_time();
        ~Timed() { ms += double(mach_absolute_time() - since) * stopwatchMsPerTick(); }
    };
    {
        Timed timed{dispatchFillMs};
        if (fillDispatch(c, commands)) return true;
    }
    const auto scanStarted = std::chrono::steady_clock::now();
    const auto& scanned = scanner_.scan(c);
    dispatchScanMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - scanStarted).count();
    if (!scanner_.dispatchError().empty())
        return fail("compute resource scan stopped: " + scanner_.dispatchError());
    // A kernel that addresses no memory (LDS only, or registers alone) has
    // nothing visible to change.
    auto stored = [&](std::uint64_t address, std::uint64_t length) {
        for (const auto& s : scanner_.stored()) if (address < s.base + s.size && s.base < address + length) return true;
        return false;
    };
    // Images the kernel stores that no target holds yet become targets. In
    // the kernel's memory every stored image is linear, rows of `pitch`
    // texels (gcn_image_store ignores the tile mode), as colour targets are
    // copied in and out: a tiled image never reaches guest memory.
    struct Output { std::uint64_t base; unsigned pitch, height; MTLPixelFormat format; unsigned cbFormat; };
    std::vector<Output> outputs;
    std::vector<PM4Range> augmented;
    for (const auto& t : scanner_.images()) {
        const std::uint64_t base = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
        const unsigned dfmt = (t[1] >> 20) & 63, nfmt = (t[1] >> 26) & 15, tiling = (t[3] >> 20) & 31;
        const unsigned pitch = ((t[4] >> 13) & 0x3fff) + 1, height = ((t[2] >> 14) & 0x3fff) + 1;
        const auto held = targets_.find(base);
        if (!stored(base, 1)) {
            // A target the kernel only reads: its whole texture in the kernel's
            // memory, else locate() finds no range holding it and the kernel reads
            // guest memory, which never holds a target. The scan's footprint is
            // the T#'s (Sleeping Dogs' lighting: 960x540 of a 1024x576 target),
            // shorter than the texture, so the copy below was skipped and the
            // city's light read zero.
            if (held != targets_.end() && held->second.texture && !held->second.fresh)
                augmented.push_back({base, std::uint64_t(held->second.width()) * held->second.height() *
                                               bytesPerPixel(held->second.texture.pixelFormat)});
            continue;
        }
        if (std::any_of(outputs.begin(), outputs.end(), [&](const Output& o) { return o.base == base; })) continue;
        if (held != targets_.end() && held->second.texture) {
            if (tiling == 8) continue;
            if (held->second.width() != pitch) {
                lastDispatchNote_ = "compute refusé : image tuilée écrite avec un pas différent de sa cible";
                return fail("compute writes a tiled image whose pitch differs from its target");
            }
            augmented.push_back({base, std::uint64_t(pitch) * held->second.height() * bytesPerPixel(held->second.texture.pixelFormat)});
            continue;
        }
        // T# NUM_FORMAT to CB NUMBER_TYPE: SRGB is 9 in a T#, 6 in a CB.
        const unsigned number = nfmt == 9 ? 6 : nfmt;
        const MTLPixelFormat format = targetFormat(dfmt, number, 0);
        const unsigned bpp = bytesPerPixel(format);
        if (tiling == 8 && dfmt != 10) continue; // stays a guest-memory write
        if (format == MTLPixelFormatInvalid || !bpp || (tiling != 8 && (dfmt == 6 || dfmt == 7 || dfmt == 9))) {
            if (tiling == 8) continue;
            lastDispatchNote_ = "compute refusé : écriture dans une image tuilée d'un format non pris en charge";
            return fail("compute writes a tiled image in format " + std::to_string(dfmt) + "/" + std::to_string(nfmt));
        }
        const std::uint64_t length = std::uint64_t(pitch) * height * bpp;
        if (tiling == 8 && !stored(base, length)) continue;
        outputs.push_back({base, pitch, height, format, dfmt});
        if (tiling != 8) augmented.push_back({base, length});
    }
    // Overlapping ranges joined: locate() needs each image inside one.
    if (!augmented.empty()) {
        augmented.insert(augmented.end(), scanned.begin(), scanned.end());
        std::sort(augmented.begin(), augmented.end(), [](const PM4Range& a, const PM4Range& b) { return a.base < b.base; });
        std::vector<PM4Range> joined;
        for (const auto& r : augmented) {
            if (!joined.empty() && r.base <= joined.back().base + joined.back().size)
                joined.back().size = std::max(joined.back().base + joined.back().size, r.base + r.size) - joined.back().base;
            else joined.push_back(r);
        }
        augmented.swap(joined);
    }
    const auto& wanted = augmented.empty() ? scanned : augmented;
    if (wanted.empty() && !scanner_.stored().empty()) return fail("compute program addresses no memory");
    if (wanted.empty()) { ++dispatchesWithoutEffect; lastDispatchNote_ = "aucune mémoire adressée"; return true; }
    // As for draws: over 16 ranges, joined across their smallest gaps, unless
    // that copies 8 MiB more than the kernel's own ranges.
    std::vector<PM4Range> coalesced;
    if (wanted.size() > 16) {
        coalesced = coalesceRanges(wanted, 16);
        std::uint64_t own = 0, joined = 0;
        for (const auto& r : wanted) own += r.size;
        for (const auto& r : coalesced) joined += r.size;
        if (joined > own + (8ull << 20)) return fail("compute reads more than 16 memory ranges");
    }
    const auto& ranges = coalesced.empty() ? wanted : coalesced;
    // Only stores to targets and new images are kept (guest memory never
    // receives the rest): a kernel storing nothing else changes nothing.
    bool visible = !outputs.empty();
    for (const auto& [address, target] : targets_)
        if (target.texture && stored(address, 1)) visible = true;
    if (!visible && (scanner_.stored().empty() || !writeGuest_)) {
        if (!scanner_.stored().empty()) {
            lastDispatchNote_ = "compute refusé : écritures mémoire hors des images visibles, writeback invité non pris en charge";
            return fail("compute writes guest memory outside visible images; guest writeback is unsupported");
        }
        ++dispatchesWithoutEffect;
        lastDispatchNote_ = "aucune écriture atteinte par la lane de diagnostic";
        return true;
    }
    lastDispatchNote_ = "écriture vers une image visible détectée";
    id<MTLComputePipelineState> state = nil;
    {
        Timed timed{dispatchKernelMs};
        state = kernel(c);
    }
    if (!state) return false;
    if (tx * ty * tz > state.maxTotalThreadsPerThreadgroup) return fail("threads per group");
    // Large ranges in place (hostRanges_), unless a colour target or an image
    // the kernel stores lies in them: those live in their textures, copied in
    // and out of the kernel's own buffer, never into guest memory.
    auto holdsImage = [&](const PM4Range& r) {
        for (const auto& [address, target] : targets_)
            if (target.texture && address < r.base + r.size &&
                r.base < address + std::uint64_t(target.width()) * target.height() * bytesPerPixel(target.texture.pixelFormat)) return true;
        for (const auto& o : outputs)
            if (o.base < r.base + r.size && r.base < o.base + std::uint64_t(o.pitch) * o.height * bytesPerPixel(o.format)) return true;
        return false;
    };
    Shared placed[16] = {};
    id<MTLBuffer> slotBuffers[slotCount] = {};
    unsigned slotsUsed = 0;
    {
        Timed timed{dispatchPlaceMs};
        for (std::size_t k = 0; k < ranges.size() && k < 16 && hostView; ++k)
            if (ranges[k].size >= sharedRangeBytes && slotsUsed < slotCount && !holdsImage(ranges[k]))
                if ((placed[k] = hostRange(ranges[k].base, ranges[k].size, commands)).buffer) slotBuffers[slotsUsed++] = placed[k].buffer;
    }
    // Memory an earlier kernel stored, its results not back yet (takeFlushWanted),
    // unless it was stored in place and this kernel binds it in place too, after it.
    for (std::size_t k = 0; k < ranges.size(); ++k) {
        const bool fenced = placed[k].buffer && fencedCommands_ == commands;
        if (pendingOverlap(ranges[k].base, ranges[k].size, fenced)) return false;
        if (fenced && pendingOverlap(ranges[k].base, ranges[k].size)) { flushWanted_ = false; --flushesWanted; ++readsInPlace; }
    }
    DispatchState dispatchState{};
    std::uint64_t total = 0;
    for (std::size_t k = 0; k < ranges.size(); ++k)
        if (!placed[k].buffer) dispatchState.ranges[3 * k + 2] = appendPM4UploadRange(ranges[k], total);
    if (total > (256ull << 20)) return fail("compute reads more than 256 MiB");
    const auto uploadBytes = std::max<std::uint64_t>(total, 256);
    id<MTLBuffer> memory = uploadBuffer(uploadBytes, commands);
    if (!memory) return fail("compute memory buffer");
    // One bit per 4 KiB page of `memory`, set by the kernel's stores: only those go back.
    const std::uint64_t dirtyBytes = std::max<std::uint64_t>(((uploadBytes + 4095) / 4096 + 31) / 32 * 4, 16);
    id<MTLBuffer> dirty = uploadBuffer(dirtyBytes, commands);
    if (!dirty) return fail("compute page buffer");
    std::memset(dirty.contents, 0, dirtyBytes);
    const auto copyStarted = std::chrono::steady_clock::now();
    auto* bytes = static_cast<std::uint8_t*>(memory.contents);
    for (std::size_t k = 0, slot = 0; k < ranges.size(); ++k) {
        dispatchState.ranges[3 * k] = ranges[k].base;
        dispatchState.ranges[3 * k + 1] = ranges[k].size;
        if (placed[k].buffer) { dispatchState.ranges[3 * k + 2] = std::uint64_t(++slot) << 48 | placed[k].offset; ++computeRangesInPlace; continue; }
        // A colour target wholly inside the range is blitted over its bytes
        // below (they live in its texture): its guest bytes are not copied
        // (Sleeping Dogs' lighting kernel copied its 1024x576 targets each time).
        const std::uint64_t rangeBase = ranges[k].base, rangeEnd = rangeBase + ranges[k].size;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> covered;
        if (!refuseTargetCopySkip)
            for (const auto& [address, target] : targets_) {
                if (!target.texture || target.fresh) continue;
                const std::uint64_t end = address + std::uint64_t(target.width()) * target.height() * bytesPerPixel(target.texture.pixelFormat);
                if (address >= rangeBase && end <= rangeEnd && end > address) covered.push_back({address, end});
            }
        std::sort(covered.begin(), covered.end());
        std::uint64_t from = rangeBase;
        for (const auto& [start, end] : covered) {
            if (start > from) copyGuest(from, bytes + dispatchState.ranges[3 * k + 2] + (from - rangeBase), start - from);
            if (end > from) { targetBytesNotCopied += end - std::max(from, start); from = end; }
        }
        if (rangeEnd > from) copyGuest(from, bytes + dispatchState.ranges[3 * k + 2] + (from - rangeBase), rangeEnd - from);
    }
    dispatchCopyMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - copyStarted).count();
    dispatchCopyBytes += total;
    dispatchState.rangeCount = std::uint32_t(ranges.size());
    dispatchState.userCount = c.userCount; dispatchState.rsrc2 = c.rsrc2;
    for (unsigned k = 0; k < 16; ++k) dispatchState.user[k] = c.user[k];
    // Where [address, address + length) lies in `memory`, if inside one range.
    auto locate = [&](std::uint64_t address, std::uint64_t length, std::uint64_t& at) {
        for (std::size_t k = 0; k < ranges.size(); ++k)
            if (address >= ranges[k].base && address - ranges[k].base <= ranges[k].size && length <= ranges[k].size - (address - ranges[k].base)) {
                at = dispatchState.ranges[3 * k + 2] + (address - ranges[k].base);
                return true;
            }
        return false;
    };
    std::vector<PM4Range> stores = scanner_.stored();
    std::sort(stores.begin(), stores.end(), [](const PM4Range& a, const PM4Range& b) { return a.base < b.base; });
    std::vector<PM4Range> guestWrites;
    for (const auto& span : stores) {
        if (!guestWrites.empty() && span.base <= guestWrites.back().base + guestWrites.back().size) {
            const auto end = std::max(guestWrites.back().base + guestWrites.back().size, span.base + span.size);
            guestWrites.back().size = end - guestWrites.back().base;
        } else guestWrites.push_back(span);
    }
    auto subtractTexture = [&](std::uint64_t base, std::uint64_t length) {
        if (!length || base > UINT64_MAX - length) return;
        const std::uint64_t end = base + length;
        std::vector<PM4Range> remaining;
        for (const auto& span : guestWrites) {
            const auto spanEnd = span.base + span.size;
            if (end <= span.base || base >= spanEnd) { remaining.push_back(span); continue; }
            if (span.base < base) remaining.push_back({span.base, base - span.base});
            if (end < spanEnd) remaining.push_back({end, spanEnd - end});
        }
        guestWrites.swap(remaining);
    };
    for (const auto& output : outputs) subtractTexture(output.base, std::uint64_t(output.pitch) * output.height * bytesPerPixel(output.format));
    for (const auto& [address, target] : targets_) if (target.texture)
        subtractTexture(address, std::uint64_t(target.width()) * target.height() * bytesPerPixel(target.texture.pixelFormat));
    std::vector<PendingGuestWrite> pending;
    for (const auto& span : guestWrites) {
        std::uint64_t at = 0;
        if (!locate(span.base, span.size, at)) return fail("compute guest write is outside copied memory ranges");
        // Stored in place: nothing to copy back, but readers still wait for the kernel.
        if (at >> 48) pending.push_back({span.base, span.size, 0, nil, nil});
        else pending.push_back({span.base, span.size, std::size_t(at), memory, dirty});
    }
    if (!pending.empty() && !writeGuest_) return fail("compute guest-memory writeback is unavailable");
    if (encoder_) { ++passEnds[1]; endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil; }
    // A kernel reads and writes targets in the game's size: those rendered
    // smaller (renderScale) go back to it first, the next draw scales them again.
    for (auto& [address, target] : targets_) {
        if (!target.scaled()) continue;
        std::uint64_t at = 0;
        const std::uint64_t length = std::uint64_t(target.width()) * target.height() * bytesPerPixel(target.texture.pixelFormat);
        if ((!target.fresh && locate(address, length, at)) || stored(address, length))
            if (!unscale(target, commands)) return fail("compute on a target rendered smaller");
    }
    // Colour targets live in their textures: the kernel reads their current contents.
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    if (!blit) return fail("compute blit encoder");
    for (auto& [address, target] : targets_) {
        std::uint64_t at = 0;
        const std::uint64_t row = target.texture.width * bytesPerPixel(target.texture.pixelFormat), length = row * target.texture.height;
        if (!target.texture || target.fresh || !locate(address, length, at)) continue;
        [blit copyFromTexture:target.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(target.texture.width, target.texture.height, 1)
                     toBuffer:memory destinationOffset:at destinationBytesPerRow:row destinationBytesPerImage:length];
    }
    [blit endEncoding];
    id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
    if (!compute) return fail("compute encoder");
    if (computeFence_ && fencedCommands_ == commands) [compute waitForFence:computeFence_];
    [compute setComputePipelineState:state];
    [compute setBuffer:memory offset:0 atIndex:0];
    const auto lds = ldsKernels_.find(std::make_pair(c.program, c.rsrc2));
    if (lds != ldsKernels_.end()) {
        dispatchState.ldsBytes = lds->second;
        if (voteKernels_.count(lds->first)) {
            // The LDS alone in threadgroup memory; a vote word per group in buffer(3).
            [compute setThreadgroupMemoryLength:(lds->second + 15) & ~15u atIndex:0];
            const std::uint64_t groups = std::uint64_t(c.groups[0]) * c.groups[1] * c.groups[2];
            id<MTLBuffer> votes = uploadBuffer(std::max<std::uint64_t>(4, groups * 4), commands);
            if (!votes) { [compute endEncoding]; return fail("compute vote buffer"); }
            [compute setBuffer:votes offset:0 atIndex:3];
        } else [compute setThreadgroupMemoryLength:(16 + lds->second + 15) & ~15u atIndex:0];
    }
    [compute setBytes:&dispatchState length:sizeof dispatchState atIndex:1];
    [compute setBuffer:dirty offset:0 atIndex:2];
    if (native_) {
        // The colour targets and depth copies the kernel only reads, as for a draw
        // (GCNNativeTexture at buffer(4)): it sampled them in software from its
        // copy in memory (Sleeping Dogs' lighting kernel: two gather4, 10 ms of
        // its 3 ms without them).
        makeNativeArguments();
        id<MTLBuffer> arguments = nativeArguments_ ? uploadBuffer(nativeArguments_.encodedLength, commands) : nil;
        if (!arguments) { [compute endEncoding]; return fail("compute native texture arguments"); }
        [nativeArguments_ setArgumentBuffer:arguments offset:0];
        static const NSUInteger fields[8] = {0, 4, 7, 16, 21, 26, 31, 36}, samplerFields[8] = {10, 11, 12, 19, 24, 29, 34, 39},
                                wordFields[8] = {13, 14, 15, 20, 25, 30, 35, 40};
        unsigned found = 0, enabled = 0;
        std::array<std::uint32_t, 16> guestWords{};
        const auto& images = scanner_.images();
        const auto& samplerList = scanner_.samplers();
        auto bind = [&](const std::array<std::uint32_t, 8>& words, const std::array<std::uint32_t, 4>& samplerWords, id<MTLTexture> texture) {
            if (found >= 8) return;
            const NSUInteger at = fields[found], low = found ? at + 1 : 2;
            id<MTLSamplerState> sampler = refuseNativeSamplers ? nil : nativeSampler(samplerWords);
            enabled |= 1u << (found < 4 ? found : found + 4);
            if (sampler) enabled |= 1u << (found < 4 ? found + 4 : found + 8);
            [nativeArguments_ setTexture:texture atIndex:at];
            [nativeArguments_ setSamplerState:sampler atIndex:samplerFields[found]];
            std::memcpy([nativeArguments_ constantDataAtIndex:wordFields[found]], samplerWords.data(), 16);
            std::memcpy([nativeArguments_ constantDataAtIndex:low], words.data(), 16);
            std::memcpy([nativeArguments_ constantDataAtIndex:low + 1], words.data() + 4, 16);
            const auto g = guestSize(texture);
            if (texture && (g.first != texture.width || g.second != texture.height)) {
                guestWords[2 * found] = g.first; guestWords[2 * found + 1] = g.second;
                enabled |= 1u << 24;
            }
            ++found;
        };
        for (std::size_t k = 0; k < images.size() && found < 8; ++k) {
            const auto& t = images[k];
            const std::uint64_t base = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
            if (stored(base, 1) || (t[3] >> 28) == 10) continue;
            if (!targets_.count(base) && !depthCopies_.count(base) && !depthParts_.count(base)) continue;
            id<MTLTexture> texture = nativeTexture(t, nil, nullptr, nullptr, 0, nil);
            if (!texture) continue;
            const std::array<std::uint32_t, 4> samplerWords = k < samplerList.size() ? samplerList[k] : std::array<std::uint32_t, 4>{};
            // A kernel samples its T# linear (gcn_compute_linear) and loads it as it is: both match.
            std::array<std::uint32_t, 8> linear = t;
            const unsigned tiling = (t[3] >> 20) & 31;
            if (tiling != 8 && tiling != 5 && tiling != 9 && tiling != 13) linear[3] = (t[3] & ~(0x1fu << 20)) | (8u << 20);
            bind(linear, samplerWords, texture);
            if (linear != t) bind(t, samplerWords, texture);
            [compute useResource:texture usage:MTLResourceUsageRead];
            ++computeNativeImages;
        }
        *static_cast<std::uint32_t*>([nativeArguments_ constantDataAtIndex:1]) = enabled;
        if (enabled & (1u << 24))
            for (unsigned k = 0; k < 4; ++k) std::memcpy([nativeArguments_ constantDataAtIndex:41 + k], guestWords.data() + 4 * k, 16);
        [compute setBuffer:arguments offset:0 atIndex:4];
    }
    for (unsigned k = 0; k < slotCount; ++k) [compute setBuffer:slotBuffers[k] ? slotBuffers[k] : memory offset:0 atIndex:5 + k];
    [compute dispatchThreadgroups:MTLSizeMake(c.groups[0], c.groups[1], c.groups[2])
            threadsPerThreadgroup:MTLSizeMake(tx, ty, tz)];
    if (slotsUsed) {
        if (!computeFence_) computeFence_ = [device_ newFence];
        if (computeFence_) { [compute updateFence:computeFence_]; fencedCommands_ = commands; }
    }
    [compute endEncoding];
    ++dispatchesEncoded;
    for (const auto& o : outputs) {
        MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:o.format
                                                                                              width:o.pitch height:o.height mipmapped:NO];
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        descriptor.storageMode = MTLStorageModePrivate;
        id<MTLTexture> texture = [device_ newTextureWithDescriptor:descriptor];
        if (texture) targets_[o.base] = {texture, false, o.cbFormat};
    }
    // What the kernel stored in targets goes back to their textures.
    blit = [commands blitCommandEncoder];
    if (!blit) return fail("compute blit encoder");
    for (auto& [address, target] : targets_) {
        std::uint64_t at = 0;
        const std::uint64_t row = target.texture.width * bytesPerPixel(target.texture.pixelFormat), length = row * target.texture.height;
        if (!target.texture || !stored(address, length) || !locate(address, length, at)) continue;
        [blit copyFromBuffer:memory sourceOffset:at sourceBytesPerRow:row sourceBytesPerImage:length
                  sourceSize:MTLSizeMake(target.texture.width, target.texture.height, 1)
                   toTexture:target.texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        target.fresh = false;
        ++targetsSynced;
        char line[160];
        std::snprintf(line, sizeof line, "\n  - calcul programme 0x%llx, groupes %ux%ux%u", (unsigned long long)c.program,
                      c.groups[0], c.groups[1], c.groups[2]);
        noteInto(address, line);
    }
    [blit endEncoding];
    std::uint64_t written = 0;
    for (const auto& write : pending) written += write.size;
    char note[96];
    std::snprintf(note, sizeof note, "%zu zones, %.1f Mio en entree, %.1f Mio en sortie, %zu images", ranges.size(),
                  double(total) / (1 << 20), double(written) / (1 << 20), outputs.size());
    lastDispatchNote_ = note;
    pendingGuestWrites_.insert(pendingGuestWrites_.end(), pending.begin(), pending.end());
    return true;
}

bool PM4MetalRenderer::pendingOverlap(std::uint64_t base, std::uint64_t size, bool inPlace) {
    for (const auto& write : pendingGuestWrites_)
        if (base < write.address + write.size && write.address < base + std::max<std::uint64_t>(size, 1) && (write.buffer || !inPlace)) {
            flushWanted_ = true;
            ++flushesWanted;
            return true;
        }
    return false;
}

bool PM4MetalRenderer::writebackGuestWrites() {
    if (pendingGuestWrites_.empty()) return true;
    if (!writeGuest_) return fail("compute guest-memory writeback is unavailable");
    const auto writeStarted = std::chrono::steady_clock::now();
    // Only the runs of pages the kernel stored to (PendingGuestWrite::dirty).
    std::vector<PendingGuestWrite> runs;
    for (const auto& whole : pendingGuestWrites_) {
        if (!whole.size || !whole.buffer) continue; // stored in place
        if (!whole.dirty) { runs.push_back(whole); continue; }
        const auto* bits = static_cast<const std::uint32_t*>(whole.dirty.contents);
        auto stored = [&](std::uint64_t page) { return ((bits[page >> 5] >> (page & 31)) & 1) != 0; };
        const std::uint64_t end = whole.offset + whole.size, lastPage = (end - 1) >> 12;
        for (std::uint64_t page = whole.offset >> 12; page <= lastPage;) {
            if (!stored(page)) { ++page; continue; }
            std::uint64_t last = page;
            while (last < lastPage && stored(last + 1)) ++last;
            const std::uint64_t from = std::max(page << 12, whole.offset), to = std::min((last + 1) << 12, end);
            runs.push_back({whole.address + (from - whole.offset), to - from, from, whole.buffer, nil});
            page = last + 1;
        }
    }
    if (!runs.empty()) ++guestWrites_;
    for (const auto& write : runs) {
        const auto* source = static_cast<const std::uint8_t*>(write.buffer.contents) + write.offset;
        writebackBytes += write.size;
        std::uint64_t failedAddress = write.address;
        const std::int32_t status = writeGuest_(write.address, source, write.size, &failedAddress);
        if (status != 0) {
            char detail[192];
            std::snprintf(detail, sizeof(detail),
                          "compute guest-memory writeback failed at 0x%llx (fault 0x%llx, %llu bytes, guest memory status %d)",
                          static_cast<unsigned long long>(write.address),
                          static_cast<unsigned long long>(failedAddress),
                          static_cast<unsigned long long>(write.size), int(status));
            pendingGuestWrites_.clear();
            return fail(detail);
        }
    }
    writebackMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - writeStarted).count();
    pendingGuestWrites_.clear();
    return true;
}

void PM4MetalRenderer::listProgram(const char* stage, std::uint64_t address, const std::uint32_t* user, unsigned userCount, bool always) {
    if ((!always && listed_.size() >= 9) || std::find(listed_.begin(), listed_.end(), address) != listed_.end()) return;
    listed_.push_back(address);
    std::vector<std::uint32_t> words;
    for (std::uint32_t word = 0; words.size() < 1024 && code_.read(address + 4 * words.size(), &word, 4);) words.push_back(word);
    // Up to s_endpgm, or s_setpc_b64 (a fetch shader's return).
    std::vector<GCNInstruction> code;
    for (std::size_t at = 0; at < words.size() && code.size() < 120;) {
        GCNInstruction i;
        if (decodeGCNInstruction(words.data() + at, words.size() - at, at, i) != GCNError::none) break;
        code.push_back(i);
        at += i.size;
        if ((i.encoding == GCNEncoding::sopp && i.opcode == 1) || (i.encoding == GCNEncoding::sop1 && i.opcode == 32)) break;
    }
    char text[160];
    std::snprintf(text, sizeof text, "\n%s 0x%llx, %zu instructions, SGPR utilisateur :", stage, (unsigned long long)address, code.size());
    programListings += text;
    for (unsigned k = 0; k < userCount && k < 16; ++k) { std::snprintf(text, sizeof text, " %x", user[k]); programListings += text; }
    for (const auto& i : code) programListings += "\n    " + gcnDisassemble(i);
}

void PM4MetalRenderer::endBatch() {
    // Default builds start once the compiler has been quiet a while (AsyncPipelines::next).
    if (asyncPipelines) async_->next();
    if (visibility_ && visibilityCount_) { lastVisibility = visibility_; lastVisibilityCount = visibilityCount_; }
    visibility_ = nil; visibilityCount_ = 0;
    if (encoder_) ++passEnds[2];
    endPass(encoder_, commands_);
    encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil; batching_ = false;
}

void PM4MetalRenderer::copyGuest(std::uint64_t address, std::uint8_t* out, std::uint64_t size) const {
    if (code_.read(address, out, size)) return;
    // A descriptor's extent may run past mapped memory (a constant buffer
    // declaring 64 KiB of which the program reads 64 bytes): keep every
    // readable page instead of zeroing the whole range.
    constexpr std::uint64_t page = 4096;
    for (std::uint64_t done = 0; done < size;) {
        const std::uint64_t chunk = std::min(size - done, page - (address + done) % page);
        if (!code_.read(address + done, out + done, chunk)) std::memset(out + done, 0, chunk);
        done += chunk;
    }
}

// Guest [address, address + size) holds `copy` (as copyGuest would make it).
bool PM4MetalRenderer::sameGuest(std::uint64_t address, const std::uint8_t* copy, std::uint64_t size) {
    if (hostView)
        if (const void* host = hostView(address, size)) return std::memcmp(host, copy, size) == 0;
    compare_.resize(size);
    copyGuest(address, compare_.data(), size);
    return std::memcmp(compare_.data(), copy, size) == 0;
}

// Ends a render pass; after a kernel stored in place in its command buffer,
// it first updates computeFence_, so that the next kernel waits for what the
// pass read (a vertex buffer the next skinning dispatch rewrites).
void PM4MetalRenderer::endPass(id<MTLRenderCommandEncoder> encoder, id<MTLCommandBuffer> commands) {
    if (!encoder) return;
    if (computeFence_ && fencedCommands_ && fencedCommands_ == commands)
        [encoder updateFence:computeFence_ afterStages:MTLRenderStageVertex | MTLRenderStageFragment];
    // MAXPS4_LABEL_PASSES: the pass's draws, at its end (a pass of few draws
    // and long GPU time is the cost of loading and storing its targets).
    if (encoder.label && encoder == encoder_)
        encoder.label = [encoder.label stringByAppendingFormat:@" n=%u", drawsInPass_];
    [encoder endEncoding];
}

PM4MetalRenderer::Shared PM4MetalRenderer::hostRange(std::uint64_t base, std::uint64_t size, id<MTLCommandBuffer> commands) {
    if (commands != hostOwner_) { hostRanges_.clear(); hostOwner_ = commands; }
    const auto found = hostRanges_.find({base, size});
    if (found != hostRanges_.end()) return found->second;
    Shared shared{nil, 0};
    const std::uint64_t page = getpagesize(), start = base & ~(page - 1), end = (base + size + page - 1) & ~(page - 1);
    const void* host = hostView ? hostView(start, end - start) : nullptr;
    if (host && reinterpret_cast<std::uintptr_t>(host) % page == 0)
        shared = {[device_ newBufferWithBytesNoCopy:const_cast<void*>(host) length:end - start
                                            options:MTLResourceStorageModeShared deallocator:nil], base - start};
    if (shared.buffer) hostRanges_[{base, size}] = shared;
    return shared;
}

PM4MetalRenderer::Shared PM4MetalRenderer::sharedRange(std::uint64_t base, std::uint64_t size, bool texture,
                                                        id<MTLCommandBuffer> commands) {
    const auto found = shared_.find({base, size});
    if (found != shared_.end()) return found->second;
    Shared shared{nil, 0};
    if (texture && hostView) {
        // The whole host pages around the range, read in place.
        const std::uint64_t page = getpagesize(), start = base & ~(page - 1), end = (base + size + page - 1) & ~(page - 1);
        const void* host = hostView(start, end - start);
        if (host && reinterpret_cast<std::uintptr_t>(host) % page == 0)
            shared = {[device_ newBufferWithBytesNoCopy:const_cast<void*>(host) length:end - start
                                                options:MTLResourceStorageModeShared deallocator:nil], base - start};
        if (shared.buffer) { ++rangesMapped; inPlace_.insert({start, end - start}); }
    }
    if (!shared.buffer) {
        // At its guest address modulo 256, as in a draw's buffer (native texture views).
        shared = {uploadBuffer(size + (base & 255), commands), base & 255};
        if (!shared.buffer) return shared;
        Stopwatch watch{copyMs};
        copyGuest(base, static_cast<std::uint8_t*>(shared.buffer.contents) + shared.offset, size);
    }
    ++rangesShared;
    shared_[{base, size}] = shared;
    return shared;
}

id<MTLBuffer> PM4MetalRenderer::uploadBuffer(std::size_t bytes, id<MTLCommandBuffer> commands) {
    // Each draw keeps its own immutable snapshot until its command buffer has
    // finished. In particular, two draws in the same batch cannot share a slot.
    // Small requests are rounded up to a power of two so that slots match again
    // (CoD's missions made 126 000 new buffers in 75 s with exact sizes).
    if (bytes <= (1u << 20)) { std::size_t rounded = 4096; while (rounded < bytes) rounded <<= 1; bytes = rounded; }
    // The smallest length that fits with its oldest buffer done, at most four
    // times the request. A scan of the whole pool (up to 4096 buffers, each
    // asking its command buffer's status) ran several times per draw.
    for (auto it = uploads_.lower_bound(bytes); it != uploads_.end() && it->first / 4 <= bytes; ++it) {
        auto& queue = it->second;
        if (queue.empty()) continue;
        Upload oldest = queue.front();
        // Only the command buffer being encoded is ever left uncommitted: an
        // older one not enqueued was given up after a failure, its buffers free.
        if (oldest.owner) {
            const auto status = oldest.owner.status;
            const bool abandoned = status == MTLCommandBufferStatusNotEnqueued && oldest.owner != commands;
            if (!abandoned && status != MTLCommandBufferStatusCompleted && status != MTLCommandBufferStatusError) continue;
        }
        queue.pop_front();
        oldest.owner = commands;
        queue.push_back(oldest);
        ++buffersReused;
        return oldest.buffer;
    }
    Stopwatch watch{allocateMs};
    id<MTLBuffer> buffer = [device_ newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    if (buffer) {
        ++buffersBuilt;
        // Shared ranges are atlases of up to 64 MiB: keep a frame's worth or two.
        constexpr std::uint64_t budget = 384ull << 20;
        if (uploadCount_ < 4096 && bytes <= budget - pooledBytes_) {
            uploads_[bytes].push_back({buffer, commands});
            ++uploadCount_;
            pooledBytes_ += bytes;
        }
    }
    return buffer;
}

// A BC1-BC5 or BC7 T# (dfmt 35-39, 41) in tile mode 13 (Thin_1dThin:
// blocks in 8x8 micro tiles, Morton order inside) decoded once into a
// texture: Metal cannot sample BC formats on iPhone. CoD's menus and fonts
// are BC3 and BC1.
namespace {
// A signed (SNORM) BC4 block: 4x4 int8 values, every `step` bytes in a row of
// `pitch` bytes (bcdec decodes BC4/BC5 unsigned only). BC5 normal maps are
// often SNORM.
void decodeBC4Signed(const std::uint8_t* block, std::uint8_t* out, int pitch, int step) {
    int a = std::int8_t(block[0]), b = std::int8_t(block[1]);
    a = std::max(a, -127); b = std::max(b, -127);
    int palette[8] = {a, b};
    if (a > b) for (int k = 1; k < 7; ++k) palette[k + 1] = ((7 - k) * a + k * b) / 7;
    else { for (int k = 1; k < 5; ++k) palette[k + 1] = ((5 - k) * a + k * b) / 5; palette[6] = -127; palette[7] = 127; }
    std::uint64_t bits = 0;
    for (int k = 0; k < 6; ++k) bits |= std::uint64_t(block[2 + k]) << (8 * k);
    for (int i = 0; i < 16; ++i)
        out[(i / 4) * pitch + (i % 4) * step] = std::uint8_t(std::int8_t(palette[(bits >> (3 * i)) & 7]));
}
}

// Decoded textures stay until 512 MB of them, least recently used first out
// (a mission uses many more than the 32 kept before: each was decoded again
// on the CPU, batches of 400 ms). A game fills its atlases as it loads: 16
// bytes of every 4 KiB tell whether any part has changed since the decode,
// sampled at most every 250 ms, and less often (up to 2 s) while unchanged.
id<MTLTexture> PM4MetalRenderer::decodedTexture(const DecodedKey& key, std::uint64_t base, std::uint64_t bytes, std::uint64_t& mark) {
    const auto found = bc7Textures_.find(key);
    const auto now = std::chrono::steady_clock::now();
    if (found != bc7Textures_.end()) {
        if (found->second.batch == batchSerial_) return found->second.texture;
        if (now - found->second.checked < std::chrono::milliseconds(found->second.wait)) { found->second.batch = batchSerial_; return found->second.texture; }
        ++decodedChecks;
    }
    mark = 1469598103934665603ull;
    // The guest's own bytes when the whole image is mapped in one view: one
    // lookup instead of one guarded read per 4 KiB page (a 4 MiB city texture
    // was 1024 reads, every check, for every texture of the frame).
    const std::uint8_t* host = hostView ? static_cast<const std::uint8_t*>(hostView(base, bytes)) : nullptr;
    for (std::uint64_t at = 0; at < bytes; at += 4096) {
        std::uint8_t sample[16] = {};
        const std::uint64_t size = std::min<std::uint64_t>(bytes - at, sizeof sample);
        if (host) std::memcpy(sample, host + at, size);
        else copyGuest(base + at, sample, size);
        for (const std::uint8_t byte : sample) mark = (mark ^ byte) * 1099511628211ull;
    }
    if (found != bc7Textures_.end() && found->second.mark == mark) {
        // Unchanged: sampled less often (the city's textures were sampled
        // every 250 ms each, 9% of the submission thread in game).
        found->second.batch = batchSerial_; found->second.checked = now;
        found->second.wait = std::min(2000u, found->second.wait * 2);
        return found->second.texture;
    }
    return nil;
}

void PM4MetalRenderer::keepDecoded(const DecodedKey& key, id<MTLTexture> texture, std::uint64_t mark, std::uint64_t bytes) {
    if (const auto old = bc7Textures_.find(key); old != bc7Textures_.end()) { decodedBytes_ -= old->second.bytes; bc7Textures_.erase(old); }
    constexpr std::uint64_t budget = 512ull << 20;
    while (!bc7Textures_.empty() && decodedBytes_ + bytes > budget) {
        auto oldest = bc7Textures_.begin();
        for (auto at = bc7Textures_.begin(); at != bc7Textures_.end(); ++at) if (at->second.batch < oldest->second.batch) oldest = at;
        decodedBytes_ -= oldest->second.bytes;
        bc7Textures_.erase(oldest);
    }
    bc7Textures_[key] = {texture, mark, batchSerial_, std::chrono::steady_clock::now(), bytes};
    decodedBytes_ += bytes;
}

id<MTLTexture> PM4MetalRenderer::bc7Texture(std::uint64_t base, std::uint64_t width, std::uint64_t height, std::uint64_t pitch, unsigned dfmt, bool snorm,
                                            unsigned tiling) {
    const std::uint64_t blockBytes = dfmt == 35 || dfmt == 38 ? 8 : 16;
    // BC4 decodes to one channel, BC5 to two, the others to RGBA8.
    // BC6H (40) decodes to RGBA16Float (its RGB halves, alpha 1).
    const std::uint64_t pixelBytes = dfmt == 38 ? 1 : dfmt == 39 ? 2 : dfmt == 40 ? 8 : 4;
    const std::uint64_t blocksWide = (pitch + 3) / 4, blocksHigh = (height + 3) / 4;
    // Blocks in 8x8 micro tiles (tiling 13), or 2D macro tiles (10, 14): gcnElementOffset.
    const std::uint64_t bytes = gcnSurfaceBytes(tiling, unsigned(blocksWide), unsigned(blocksHigh), unsigned(blockBytes));
    if (!bytes || bytes > (64ull << 20)) return nil;
    const DecodedKey key = std::make_tuple(base, width | std::uint64_t(dfmt) << 32 | std::uint64_t(snorm) << 40 | std::uint64_t(tiling) << 48, height);
    std::uint64_t mark = 0;
    if (id<MTLTexture> kept = decodedTexture(key, base, bytes, mark)) return kept;
    Stopwatch watch{textureMs};
    ++texturesDecoded;
    std::vector<std::uint8_t> blocks(bytes);
    copyGuest(base, blocks.data(), bytes);
    // A GPU that samples BC itself (A17 Pro and M1 or later) gets the blocks
    // as they are, only put back in linear order: no CPU decode (about 2 ms a
    // texture, 23 s of 110 in Sleeping Dogs' city) and a texture 4 to 8 times
    // smaller, so the 512 MiB budget keeps the city's textures instead of
    // decoding them again. Sizes that are not whole blocks stay decoded.
    if (const MTLPixelFormat compressed = bcFormat(dfmt, snorm); compressed != MTLPixelFormatInvalid && width % 4 == 0 && height % 4 == 0) {
        const std::uint64_t linearRow = blocksWide * blockBytes;
        std::vector<std::uint8_t> linear(linearRow * blocksHigh);
        for (std::uint64_t y = 0; y < blocksHigh; ++y) for (std::uint64_t x = 0; x < blocksWide; ++x) {
            const std::uint64_t at = gcnElementOffset(tiling, unsigned(x), unsigned(y), unsigned(blocksWide), unsigned(blockBytes));
            std::memcpy(linear.data() + y * linearRow + x * blockBytes, blocks.data() + at, blockBytes);
        }
        auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:compressed width:width height:height mipmapped:NO];
        descriptor.usage = MTLTextureUsageShaderRead;
        if (id<MTLTexture> texture = [device_ newTextureWithDescriptor:descriptor]) {
            [texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:linear.data() bytesPerRow:linearRow];
            ++texturesKeptCompressed;
            keepDecoded(key, texture, mark, linear.size());
            return texture;
        }
    }
    const std::uint64_t rowBytes = blocksWide * 4 * pixelBytes;
    std::vector<std::uint8_t> pixels(rowBytes * blocksHigh * 4);
    for (std::uint64_t y = 0; y < blocksHigh; ++y) for (std::uint64_t x = 0; x < blocksWide; ++x) {
        const std::uint64_t at = gcnElementOffset(tiling, unsigned(x), unsigned(y), unsigned(blocksWide), unsigned(blockBytes));
        auto* out = pixels.data() + y * 4 * rowBytes + x * 4 * pixelBytes;
        switch (dfmt) {
        case 38:
            if (snorm) decodeBC4Signed(blocks.data() + at, out, int(rowBytes), 1);
            else bcdec_bc4(blocks.data() + at, out, int(rowBytes));
            break;
        case 39:
            if (snorm) { decodeBC4Signed(blocks.data() + at, out, int(rowBytes), 2); decodeBC4Signed(blocks.data() + at + 8, out + 1, int(rowBytes), 2); }
            else bcdec_bc5(blocks.data() + at, out, int(rowBytes));
            break;
        case 35: bcdec_bc1(blocks.data() + at, out, int(rowBytes)); break;
        case 36: bcdec_bc2(blocks.data() + at, out, int(rowBytes)); break;
        case 37: bcdec_bc3(blocks.data() + at, out, int(rowBytes)); break;
        case 40: { // BC6H: `snorm` means the signed variant (SF16)
            std::uint16_t rgb[48];
            bcdec_bc6h_half(blocks.data() + at, rgb, 12, snorm ? 1 : 0);
            for (unsigned row = 0; row < 4; ++row) for (unsigned column = 0; column < 4; ++column) {
                const std::uint16_t texel[4] = {rgb[row * 12 + column * 3], rgb[row * 12 + column * 3 + 1], rgb[row * 12 + column * 3 + 2], 0x3c00};
                std::memcpy(out + row * rowBytes + column * 8, texel, 8);
            }
            break;
        }
        default: bcdec_bc7(blocks.data() + at, out, int(rowBytes)); break;
        }
    }
    const MTLPixelFormat pixelFormat = dfmt == 40 ? MTLPixelFormatRGBA16Float
                                     : dfmt == 38 ? (snorm ? MTLPixelFormatR8Snorm : MTLPixelFormatR8Unorm)
                                     : dfmt == 39 ? (snorm ? MTLPixelFormatRG8Snorm : MTLPixelFormatRG8Unorm)
                                     // BC1-3 and BC7: `snorm` means sRGB (NFMT 9), converted to linear when sampled.
                                     : snorm ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
    auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixelFormat width:width height:height mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device_ newTextureWithDescriptor:descriptor];
    if (!texture) return nil;
    [texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:pixels.data() bytesPerRow:rowBytes];
    keepDecoded(key, texture, mark, pixels.size());
    return texture;
}

// The Metal BC format of a BC T# (DFMT 35-41), or Invalid when this GPU does
// not sample BC: the renderer then decodes on the CPU. `snorm` as bc7Texture:
// signed BC4/BC5/BC6H, sRGB BC1-3 and BC7.
MTLPixelFormat PM4MetalRenderer::bcFormat(unsigned dfmt, bool snorm) {
    if (bcSampled_ < 0) {
        bcSampled_ = 0;
        if (@available(macOS 11.0, iOS 16.4, *)) bcSampled_ = device_.supportsBCTextureCompression && !decodeBC ? 1 : 0;
    }
    if (!bcSampled_ || decodeBC) return MTLPixelFormatInvalid;
    switch (dfmt) {
    case 35: return snorm ? MTLPixelFormatBC1_RGBA_sRGB : MTLPixelFormatBC1_RGBA;
    case 36: return snorm ? MTLPixelFormatBC2_RGBA_sRGB : MTLPixelFormatBC2_RGBA;
    case 37: return snorm ? MTLPixelFormatBC3_RGBA_sRGB : MTLPixelFormatBC3_RGBA;
    case 38: return snorm ? MTLPixelFormatBC4_RSnorm : MTLPixelFormatBC4_RUnorm;
    case 39: return snorm ? MTLPixelFormatBC5_RGSnorm : MTLPixelFormatBC5_RGUnorm;
    case 40: return snorm ? MTLPixelFormatBC6H_RGBFloat : MTLPixelFormatBC6H_RGBUfloat;
    case 41: return snorm ? MTLPixelFormatBC7_RGBAUnorm_sRGB : MTLPixelFormatBC7_RGBAUnorm;
    default: return MTLPixelFormatInvalid;
    }
}

// An uncompressed T# in tile mode 13 (Thin_1dThin, non-displayable micro
// tiles: 8x8 pixels, x0 y0 x1 y1 x2 y2 order) read into a linear texture.
MTLPixelFormat PM4MetalRenderer::nativeFormat(unsigned dfmt, unsigned nfmt, unsigned& pixelBytes) const {
    // 32-bit float channels filter only where the GPU says so (A14 and later).
    bool floatFilter = false;
    if (@available(macOS 11.0, iOS 14.0, *)) floatFilter = device_.supports32BitFloatFiltering;
    pixelBytes = 0;
    switch (dfmt) {
    // SNORM (nfmt 1) as Metal's: -128 and -127 both read -1, as on GCN.
    case 1: if (nfmt <= 1) { pixelBytes = 1; return nfmt ? MTLPixelFormatR8Snorm : MTLPixelFormatR8Unorm; } break;
    case 2: if (nfmt <= 1 || nfmt == 7) { pixelBytes = 2; return nfmt == 7 ? MTLPixelFormatR16Float : nfmt ? MTLPixelFormatR16Snorm : MTLPixelFormatR16Unorm; } break;
    case 3: if (nfmt <= 1) { pixelBytes = 2; return nfmt ? MTLPixelFormatRG8Snorm : MTLPixelFormatRG8Unorm; } break;
    case 4: if (nfmt == 7 && floatFilter) { pixelBytes = 4; return MTLPixelFormatR32Float; } break;
    case 5: if (nfmt <= 1 || nfmt == 7) { pixelBytes = 4; return nfmt == 7 ? MTLPixelFormatRG16Float : nfmt ? MTLPixelFormatRG16Snorm : MTLPixelFormatRG16Unorm; } break;
    // 10_11_11: X and Y 11 bits from the low end, Z 10 bits, as RG11B10Float.
    case 6: if (nfmt == 7) { pixelBytes = 4; return MTLPixelFormatRG11B10Float; } break;
    // 2_10_10_10 lists its channels high to low: X in the low 10 bits, as RGB10A2.
    case 9: if (nfmt == 0) { pixelBytes = 4; return MTLPixelFormatRGB10A2Unorm; } break;
    // SNORM (normal maps) as such; other nfmts read as unorm, sRGB (9)
    // converted to linear as GCN does.
    case 10: pixelBytes = 4; return nfmt == 9 ? MTLPixelFormatRGBA8Unorm_sRGB : nfmt == 1 ? MTLPixelFormatRGBA8Snorm : MTLPixelFormatRGBA8Unorm;
    case 11: if (nfmt == 7 && floatFilter) { pixelBytes = 8; return MTLPixelFormatRG32Float; } break;
    case 12: if (nfmt <= 1 || nfmt == 7) { pixelBytes = 8; return nfmt == 7 ? MTLPixelFormatRGBA16Float : nfmt ? MTLPixelFormatRGBA16Snorm : MTLPixelFormatRGBA16Unorm; } break;
    case 14: if (nfmt == 7 && floatFilter) { pixelBytes = 16; return MTLPixelFormatRGBA32Float; } break;
    case 16: pixelBytes = 2; return MTLPixelFormatB5G6R5Unorm;
    // 4_4_4_4: X in the low 4 bits, W in the high ones, as ABGR4 (Apple GPUs).
    case 19:
        if (@available(macOS 11.0, iOS 8.0, *)) { if (nfmt == 0) { pixelBytes = 2; return MTLPixelFormatABGR4Unorm; } }
        break;
    default: break;
    }
    return MTLPixelFormatInvalid;
}

id<MTLTexture> PM4MetalRenderer::thinTexture(std::uint64_t base, std::uint64_t width, std::uint64_t height, std::uint64_t pitch, unsigned dfmt,
                                             MTLPixelFormat format, unsigned pixelBytesIn, unsigned tiling) {
    const std::uint64_t pixelBytes = pixelBytesIn;
    // 8x8 micro tiles (tiling 13) or 2D macro tiles (10, 14): gcnElementOffset.
    const std::uint64_t bytes = gcnSurfaceBytes(tiling, unsigned(pitch), unsigned(height), unsigned(pixelBytes));
    if (!bytes || bytes > (64ull << 20) || width > pitch) return nil;
    const DecodedKey key = std::make_tuple(base, width | std::uint64_t(dfmt) << 32 | std::uint64_t(format) << 40 | std::uint64_t(tiling) << 56, height);
    std::uint64_t mark = 0;
    if (id<MTLTexture> kept = decodedTexture(key, base, bytes, mark)) return kept;
    Stopwatch watch{textureMs};
    ++texturesDecoded;
    std::vector<std::uint8_t> tiled(bytes);
    copyGuest(base, tiled.data(), bytes);
    const std::uint64_t rowBytes = width * pixelBytes;
    std::vector<std::uint8_t> pixels(rowBytes * height);
    for (std::uint64_t y = 0; y < height; ++y) for (std::uint64_t x = 0; x < width; ++x) {
        const std::uint64_t at = gcnElementOffset(tiling, unsigned(x), unsigned(y), unsigned(pitch), unsigned(pixelBytes));
        std::memcpy(pixels.data() + y * rowBytes + x * pixelBytes, tiled.data() + at, pixelBytes);
    }
    auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device_ newTextureWithDescriptor:descriptor];
    if (!texture) return nil;
    [texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:pixels.data() bytesPerRow:rowBytes];
    keepDecoded(key, texture, mark, pixels.size());
    return texture;
}

id<MTLTexture> PM4MetalRenderer::volumeTexture(std::uint64_t base, std::uint64_t width, std::uint64_t height, std::uint64_t depth,
                                               std::uint64_t pitch, unsigned dfmt, MTLPixelFormat format, unsigned pixelBytes, unsigned tiling) {
    if (width > pitch || width * depth > 16384 || (tiling != 8 && tiling != 13 && tiling != 19 && !gcnMacroTiled(tiling))) return nil;
    const std::uint64_t bytes = gcnVolumeBytes(tiling, unsigned(pitch), unsigned(height), unsigned(depth), pixelBytes);
    if (!bytes || bytes > (64ull << 20)) return nil;
    const DecodedKey key = std::make_tuple(base, width | std::uint64_t(dfmt) << 32 | std::uint64_t(format) << 40 | std::uint64_t(tiling) << 56,
                                           height | depth << 32);
    std::uint64_t mark = 0;
    if (id<MTLTexture> kept = decodedTexture(key, base, bytes, mark)) return kept;
    Stopwatch watch{textureMs};
    ++texturesDecoded;
    std::vector<std::uint8_t> tiled(bytes);
    copyGuest(base, tiled.data(), bytes);
    const std::uint64_t rowBytes = width * depth * pixelBytes;
    std::vector<std::uint8_t> pixels(rowBytes * height);
    for (std::uint64_t z = 0; z < depth; ++z) for (std::uint64_t y = 0; y < height; ++y) for (std::uint64_t x = 0; x < width; ++x) {
        const std::uint64_t at = gcnVolumeOffset(tiling, unsigned(x), unsigned(y), unsigned(z), unsigned(pitch), unsigned(height), pixelBytes);
        std::memcpy(pixels.data() + y * rowBytes + (z * width + x) * pixelBytes, tiled.data() + at, pixelBytes);
    }
    auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width * depth height:height mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device_ newTextureWithDescriptor:descriptor];
    if (!texture) return nil;
    [texture replaceRegion:MTLRegionMake2D(0, 0, width * depth, height) mipmapLevel:0 withBytes:pixels.data() bytesPerRow:rowBytes];
    keepDecoded(key, texture, mark, pixels.size());
    return texture;
}

id<MTLTexture> PM4MetalRenderer::nativeTexture(const std::array<std::uint32_t, 8>& t, id<MTLBuffer> memory, id<MTLBuffer> const* slots,
                                               const std::uint64_t* ranges, unsigned rangeCount, id<MTLTexture> drawing) {
    // dfmt 8_8_8_8 or 5_6_5 (gcn_texel_at reads both as unorm whatever the nfmt), linear tiling.
    const unsigned dfmt = (t[1] >> 20) & 63;
    const std::uint64_t base = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
    const std::uint64_t width = (t[2] & 0x3fff) + 1, height = ((t[2] >> 14) & 0x3fff) + 1, pitch = ((t[4] >> 13) & 0x3fff) + 1;
    auto miss = [&](unsigned reason, std::uint64_t detail) -> id<MTLTexture> {
        ++nativeMisses[reason];
        char text[160];
        std::snprintf(text, sizeof text, "dfmt %u tiling %u %llux%llu pitch %llu base 0x%llx (%llu)", dfmt, (t[3] >> 20) & 31,
                      (unsigned long long)width, (unsigned long long)height, (unsigned long long)pitch,
                      (unsigned long long)base, (unsigned long long)detail);
        nativeLastMiss = text;
        return nil;
    };
    // A colour target lives only in its Metal texture, never written back to
    // guest memory: a T# at its address in its format reads it there (an
    // emulator renders its console's frame, then draws that frame scaled on
    // screen; a 3D game samples its 16-bit float scene to tone-map it). Before
    // the tiled decoders below: a tiled T# of a target reads the target too.
    if (dfmt == 4 || dfmt == 2) {
        if (const auto copy = depthCopies_.find(base); copy != depthCopies_.end() && copy->second.texture &&
            guestSize(copy->second.texture).first >= width && guestSize(copy->second.texture).second >= height) {
            ++depthReads;
            return copy->second.texture;
        }
        if (const auto part = depthParts_.find(base); part != depthParts_.end() && part->second.texture &&
            guestSize(part->second.texture).first >= width && guestSize(part->second.texture).second >= height) {
            ++depthReads;
            return part->second.texture;
        }
    }
    if (const auto rendered = targets_.find(base); rendered != targets_.end() && rendered->second.format == dfmt) {
        id<MTLTexture> texture = rendered->second.texture;
        bool attached = texture == drawing;
        for (id<MTLTexture> other : drawingMore_) attached = attached || (other && texture == other);
        // texture2d<float> cannot read an integer target.
        if (texture && !attached && !rendered->second.fresh && rendered->second.width() >= width && rendered->second.height() >= height &&
            !integerFormat(texture.pixelFormat)) {
            ++targetReads;
            return texture;
        }
    }
    // A 3D image (TYPE 10: CoD's 32x32x32 colour grading table in tile mode 19,
    // refused before, so its final image read the table as zero).
    if ((t[3] >> 28) == 10) {
        unsigned pixelBytes = 0;
        const MTLPixelFormat format = nativeFormat(dfmt, (t[1] >> 26) & 15, pixelBytes);
        if (format == MTLPixelFormatInvalid) return miss(1, (t[1] >> 26) & 15);
        id<MTLTexture> volume = volumeTexture(base, width, height, (t[4] & 0x1fff) + 1, pitch, dfmt, format, pixelBytes, (t[3] >> 20) & 31);
        return volume ? volume : miss(4, 0);
    }
    if (dfmt >= 35 && dfmt <= 41) {
        // NFMT 0 unorm; BC4/BC5 also 1 snorm (normal maps), the others 9 sRGB.
        // BC6H (40, HDR): float (7) or 0 unsigned, 1 signed.
        const unsigned nfmt = (t[1] >> 26) & 15;
        const bool snorm = dfmt == 40 ? nfmt == 1 : (nfmt == 1 && (dfmt == 38 || dfmt == 39)) || (nfmt == 9 && dfmt != 38 && dfmt != 39);
        const unsigned blockTiling = (t[3] >> 20) & 31;
        // 1D micro (13) or 2D macro (10, 14) tiled blocks: gcnElementOffset reads each. Linear (8)
        // BC6H and BC7 too: the shader's own sampler reads linear BC1-5, not those
        // (all linear BC when no program keeps that sampler, manySamples 1).
        const bool linear = blockTiling == 8 && (dfmt == 40 || dfmt == 41 || manySamples <= 1);
        if ((!linear && blockTiling != 13 && !gcnMacroTiled(blockTiling)) || (nfmt != 0 && !snorm && !(dfmt == 40 && nfmt == 7)))
            return miss(1, nfmt);
        id<MTLTexture> decoded = bc7Texture(base, width, height, pitch, dfmt, snorm, blockTiling);
        return decoded ? decoded : miss(4, 0);
    }
    // Unorm and float formats (nativeFormat). Programs with many samples
    // read any other T# as zero (see manySamples): CoD's lighting reads
    // 16-bit float and 16_16 images that were all refused, 68861 in a mission.
    unsigned pixelBytes = 0;
    const unsigned nfmt = (t[1] >> 26) & 15, tiling = (t[3] >> 20) & 31;
    const MTLPixelFormat format = nativeFormat(dfmt, nfmt, pixelBytes);
    if (format == MTLPixelFormatInvalid) return miss(1, nfmt);
    // Tile mode 13: 8x8 pixel micro tiles, Morton order inside, decoded once
    // (CoD's menu frames and gradients). 5_6_5 and 4_4_4_4 stay linear only.
    // 2D macro tiles (10, 14): the same decode through AddrLib's macro address.
    if ((tiling == 13 || (gcnMacroTiled(tiling) && gcnMacroElement(pixelBytes))) && dfmt != 16 && dfmt != 19) {
        id<MTLTexture> decoded = thinTexture(base, width, height, pitch, dfmt, format, pixelBytes, tiling);
        return decoded ? decoded : miss(4, 0);
    }
    // Linear (tile mode 8): read, and filtered by Metal's sampler, through a view.
    if (tiling != 8 || pitch < width) return miss(1, 100 + tiling);
    const std::uint64_t rowBytes = pitch * pixelBytes, bytes = rowBytes * height;
    std::uint64_t offset = 0;
    bool inside = false;
    if (!rangeCount && guest_) {
        inside = base >= guestBase_ && base - guestBase_ <= memory.length && bytes <= memory.length - (base - guestBase_);
        offset = base - guestBase_;
    }
    id<MTLBuffer> holder = memory;
    for (unsigned k = 0; k < rangeCount && !inside; ++k) {
        const std::uint64_t start = ranges[3 * k], size = ranges[3 * k + 1], at = ranges[3 * k + 2];
        inside = base >= start && base - start <= size && bytes <= size - (base - start);
        // Bits 48 and up of a range offset name its shared buffer (slot 1 up).
        holder = at >> 48 ? slots[(at >> 48) - 1] : memory;
        offset = (at & 0xffffffffffffull) + (base - start);
    }
    if (!inside) return miss(2, bytes);
    const NSUInteger alignment = [device_ minimumLinearTextureAlignmentForPixelFormat:format];
    if (!alignment || offset % alignment || rowBytes % alignment) return miss(3, alignment ? offset % alignment : 0);
    // A view only aliases the buffer's bytes: the same one serves every draw
    // of this command buffer reading the same image from the same buffer (a
    // shared range, the guest window, a copy reused), instead of a new
    // texture object each draw.
    const ViewKey key{(__bridge void*)holder, offset, std::uint64_t(format), width, height, rowBytes};
    if (const auto kept = views_.find(key); kept != views_.end()) { ++nativeViewsReused; return kept->second; }
    MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                          width:width height:height mipmapped:NO];
    descriptor.storageMode = holder.storageMode;
    descriptor.cpuCacheMode = holder.cpuCacheMode;
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> view = [holder newTextureWithDescriptor:descriptor offset:offset bytesPerRow:rowBytes];
    if (view) { ++nativeViewsMade; views_.emplace(key, view); }
    return view ? view : miss(4, alignment);
}

MTLSamplerDescriptor* PM4MetalRenderer::nativeSamplerDescriptor(const std::array<std::uint32_t, 4>& s) {
    // S# CLAMP_X/Y: wrap, mirror, clamp to last texel, or to a transparent black
    // border (BORDER_COLOR_TYPE 0); XY_MAG/MIN_FILTER: point, bilinear
    // (anisotropic filters read as bilinear). DEPTH_COMPARE_FUNC is left out:
    // only image_sample_c and gather4_c compare, and they filter in software
    // (gcn_sample_compare), never through this sampler. Refusing an S# that
    // names one (Sleeping Dogs' legal screen: ALWAYS, read by image_sample)
    // left native-only programs drawing transparent black.
    auto mode = [&s](std::uint32_t clamp, MTLSamplerAddressMode& out) {
        if (clamp == 6 && !(s[3] >> 30)) { out = MTLSamplerAddressModeClampToZero; return true; }
        if (clamp > 2) return false;
        out = clamp == 0 ? MTLSamplerAddressModeRepeat : clamp == 1 ? MTLSamplerAddressModeMirrorRepeat : MTLSamplerAddressModeClampToEdge;
        return true;
    };
    MTLSamplerAddressMode x, y;
    if (!mode(s[0] & 7, x) || !mode((s[0] >> 3) & 7, y)) return nil;
    MTLSamplerDescriptor* descriptor = [MTLSamplerDescriptor new];
    descriptor.sAddressMode = x; descriptor.tAddressMode = y;
    descriptor.magFilter = ((s[2] >> 20) & 3) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    descriptor.minFilter = ((s[2] >> 22) & 3) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    descriptor.mipFilter = MTLSamplerMipFilterNotMipmapped;
    descriptor.supportArgumentBuffers = YES;
    return descriptor;
}

id<MTLSamplerState> PM4MetalRenderer::nativeSampler(const std::array<std::uint32_t, 4>& s) {
    const auto found = samplers_.find(s);
    if (found != samplers_.end()) return found->second;
    MTLSamplerDescriptor* descriptor = nativeSamplerDescriptor(s);
    id<MTLSamplerState> sampler = descriptor ? [device_ newSamplerStateWithDescriptor:descriptor] : nil;
    samplers_[s] = sampler;
    return sampler;
}

// The draw's resource scan, or the previous draw's when its inputs and the
// guest bytes it read were the same (PM4ResourceScanner::sameDraw), in this
// command buffer, with no guest write since: a mesh drawn again, a pass over
// the same programs and tables.
void PM4MetalRenderer::prescan(const std::vector<PM4Draw>& draws) {
    if (!threadSafeRead || !prescanThreads || draws.size() < 2) return;
    if (!prescan_) prescan_ = std::make_unique<PM4Prescan>(threadSafeRead, prescanThreads, native_);
    prescan_->finish(); // the tables below are the workers'
    prescanTables_.clear();
    // As encode and scanDraw will set them (a pipeline built meanwhile can
    // change them: that draw's scan is then not found, and made again).
    std::vector<PM4Prescan::Job> jobs(draws.size());
    for (std::size_t k = 0; k < draws.size(); ++k) {
        const PM4Draw& d = draws[k];
        bool pixel = d.colour;
        if (!pixel && d.ps) {
            const auto kill = psMayKill_.find(d.ps);
            pixel = kill == psMayKill_.end() || kill->second;
        }
        jobs[k].pixel = pixel;
        const auto sites = pixel ? scalarSites_.find(d.ps) : scalarSites_.end();
        // A copy: building a pipeline rewrites its table while the workers run.
        if (sites != scalarSites_.end() && !sites->second.table.empty())
            jobs[k].table = &prescanTables_.try_emplace(d.ps, sites->second.table).first->second;
    }
    prescan_->start(draws.data(), std::move(jobs), details_ || (displayProbes && probeFrame_));
}

const std::vector<PM4Range>& PM4MetalRenderer::scanDraw(const PM4Draw& d, id<MTLCommandBuffer> commands, bool pixel) {
    if (!pixel) ++scansWithoutPixel;
    // The vertex lane's exports (position, parameters) only feed the
    // report's probes and draw details: without them, its arithmetic is left out.
    scanner_.vertexExportsWanted = details_ || (displayProbes && probeFrame_);
    // The pixel program's scalar loads read from the draw's table: not copied.
    const auto sites = pixel ? scalarSites_.find(d.ps) : scalarSites_.end();
    scanner_.tableLoads = sites != scalarSites_.end() && !sites->second.table.empty() ? &sites->second.table : nullptr;
    if (scanCommands_ == commands && scanWrites_ == guestWrites_ && scanner_.sameDraw(d, pixel, hostView)) {
        ++scansReused;
        return scanner_.lastRanges();
    }
    Stopwatch watch{scanMs};
    scanCommands_ = commands; scanWrites_ = guestWrites_;
    // Scanned by a worker (prescan): checked as a remembered scan below.
    if (prescan_) {
        const PM4Draw* draws = prescan_->draws();
        if (draws && &d >= draws && &d < draws + prescan_->count()) {
            PM4ResourceScanner::Prepared prepared;
            if (prescan_->take(std::size_t(&d - draws), prepared)) {
                // Made with a copy of the table this draw now reads, if still the same.
                const auto* table = static_cast<const std::vector<std::uint64_t>*>(prepared.key.table);
                if (table == scanner_.tableLoads || (table && scanner_.tableLoads && *table == *scanner_.tableLoads)) {
                    prepared.key.table = scanner_.tableLoads;
                    scanner_.adopt(std::move(prepared));
                    ++prescansTaken;
                }
            }
        }
    }
    // The same draw in an earlier frame, its bytes unchanged.
    if (scanner_.recall(d, pixel, hostView)) return scanner_.lastRanges();
    return scanner_.scan(d, pixel);
}

bool PM4MetalRenderer::encode(const PM4Draw& d, id<MTLCommandBuffer> commands) {
    Stopwatch watch{encodeMs};
    ++encodedDraws;
    error.clear();
    if (!d.colour && !d.depthTarget) return fail("draw with neither colour nor depth");
    // Gnm's embedded full-screen VS has no guest code (address 0). A game clears
    // depth with it, several times a frame: no draw, the next pass that uses
    // this buffer clears it on load, so an unused buffer costs nothing.
    // MAXPS4_TRACE_DEPTH=<adresse> (diagnostic) : une ligne par dessin sur ce tampon de profondeur.
    static const std::uint64_t traceDepth = [] { const char* v = std::getenv("MAXPS4_TRACE_DEPTH"); return v ? std::strtoull(v, nullptr, 0) : 0ull; }();
    if (traceDepth && d.depthTarget == traceDepth)
        std::fprintf(stderr, "[trace-depth] %ux%u cible %ux%u | VS 0x%llx prim %u | PS 0x%llx couleur 0x%llx | z test %d écrit %d func %u clear %d (%.3f) | stencil test %d clear %d (%u) "
                             "func %u/%u ref %u/%u masque %x/%x écriture %x/%x ops %u.%u.%u/%u.%u.%u | cull %u | %zu index\n",
                     d.depthWidth, d.depthHeight, d.pitch, d.height, (unsigned long long)d.vs, unsigned(d.primitive),
                     (unsigned long long)d.ps, (unsigned long long)(d.colour ? d.target : 0), d.depthTest, d.depthWrite, d.depthFunc, d.depthClear,
                     d.depthClearValue, d.stencilTest, d.stencilClear, d.stencilClearValue, d.stencil[0].func, d.stencil[1].func, d.stencil[0].ref,
                     d.stencil[1].ref, d.stencil[0].mask, d.stencil[1].mask, d.stencil[0].writeMask, d.stencil[1].writeMask, d.stencil[0].fail,
                     d.stencil[0].zpass, d.stencil[0].zfail, d.stencil[1].fail, d.stencil[1].zpass, d.stencil[1].zfail, d.cull, d.indices.size());
    // Where a traced draw stopped, if it was not drawn.
    struct TraceExit {
        bool on; const char* stage = "début"; bool drawn = false; std::uint64_t ps; const std::string* why;
        ~TraceExit() {
            if (on && !drawn)
                std::fprintf(stderr, "[trace-exit] PS 0x%llx non dessiné, arrêté après : %s%s%s\n", (unsigned long long)ps, stage,
                             why->empty() ? "" : " · erreur : ", why->c_str());
        }
    } traceExit{traceDepth && d.depthTarget == traceDepth, "début", false, d.ps, &error};
    if (!d.vs && !d.colour) {
        ++embeddedDepthDraws;
        if (!d.depthClear && !d.stencilClear) return true;
        Target& cleared = depthTargets_[d.depthTarget];
        // A stencil clear of the open pass's depth buffer, drawn in that pass
        // (a light's stencil cleared, marked and lit, then the next light,
        // all in one pass instead of one per light).
        if (d.stencilClear && !d.depthClear && cleared.texture && encoder_ && depthAttachment_ == cleared.texture && commands_ == commands &&
            batching_ && !refuseRiding && clearStencilInPass(d.stencilClearValue)) {
            ++stencilClearsInPass;
            return true;
        }
        if (cleared.texture && encoder_ && depthAttachment_ == cleared.texture) {
            ++passEnds[3]; endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil;
        }
        // Depth and stencil load separately: a clear of one keeps the other.
        if (d.depthClear) depthClearTo_[d.depthTarget] = d.depthClearValue;
        if (d.stencilClear) stencilClearTo_[d.depthTarget] = d.stencilClearValue;
        // The version tells the R32Float copies (copyDepth) the depth changed:
        // a stencil clear alone does not (Sleeping Dogs clears and marks the
        // stencil for each light, and each light copied the depth again, a
        // render pass of its own between the mark and the light).
        if (d.depthClear) ++depthVersion_[d.depthTarget];
        return true;
    }
    traceExit.stage = "programme présent";
    if ((d.vte & 0x3f) != 0x3f) return fail("viewport without scale and offset");
    const MTLPixelFormat format = d.colour ? targetFormat(d.format, d.number, d.swap) : MTLPixelFormatInvalid;
    if (d.colour && format == MTLPixelFormatInvalid)
        return fail(d.format == 0xa && d.number == 0 ? "colour target component swap " + std::to_string(d.swap) :
                    "colour target format " + std::to_string(d.format) + " number " + std::to_string(d.number) + " swap " + std::to_string(d.swap));
    // Apple GPUs do not blend 32-bit float targets.
    if (d.colour && ((d.blend >> 30) & 1) &&
        (format == MTLPixelFormatR32Float || format == MTLPixelFormatRG32Float || format == MTLPixelFormatRGBA32Float))
        return fail("blending into a 32-bit float colour target");
    MTLPixelFormat moreFormats[7] = {};
    for (unsigned k = 0; k < 7; ++k) {
        const auto& t = d.more[k];
        if (!t.base) continue;
        moreFormats[k] = targetFormat(t.format, t.number, t.swap);
        if (moreFormats[k] == MTLPixelFormatInvalid)
            return fail("colour target " + std::to_string(k + 1) + " format " + std::to_string(t.format) + " number " + std::to_string(t.number));
        if (((t.blend >> 30) & 1) && (moreFormats[k] == MTLPixelFormatR32Float || moreFormats[k] == MTLPixelFormatRG32Float ||
                                      moreFormats[k] == MTLPixelFormatRGBA32Float))
            return fail("blending into a 32-bit float colour target");
    }
    const MTLPixelFormat depthFormat = d.depthTarget ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatInvalid;
    traceExit.stage = "viewport";
    if (d.scissor[2] <= d.scissor[0] || d.scissor[3] <= d.scissor[1]) return true; // nothing visible
    // Front and back faces culled: no triangle is left (rectangles are never culled).
    traceExit.stage = "ciseaux";
    if (d.cull == 3 && d.primitive != 0x11 && d.primitive != 2 && d.primitive != 1 && !d.depthClear) { ++culledDraws; return true; }
    // A fast clear due on this target (PM4Draw::fastClear) loads its next
    // pass cleared, even if this draw waits for its pipeline.
    if (d.colour && d.fastClear) {
        colourClearTo_[d.target] = fastClearColour(d.format, d.number, d.clearWords);
        ++fastClearsApplied;
        const auto open = targets_.find(d.target);
        if (encoder_ && open != targets_.end() && attachment_ == open->second.texture) {
            ++passEnds[4]; endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil;
        }
    }
    traceExit.stage = "cull";
    deferred_ = false;
    id<MTLRenderPipelineState> state = nil;
    riding_ = false;
    MTLPixelFormat pipelineFormat = format;
    if (!d.colour && d.depthTarget && encoder_ && commands_ == commands && batching_ && attachment_ && depthAttachment_) {
        bool noFragment = !d.ps;
        if (d.ps) { const auto kill = psMayKill_.find(d.ps); noFragment = kill != psMayKill_.end() && !kill->second; }
        const auto open = depthTargets_.find(d.depthTarget);
        if (noFragment && open != depthTargets_.end() && open->second.texture == depthAttachment_ && !refuseRiding) {
            riding_ = true;
            ride_[0] = attachment_.pixelFormat;
            for (unsigned k = 0; k < 7; ++k) ride_[k + 1] = moreAttachments_[k] ? moreAttachments_[k].pixelFormat : MTLPixelFormatInvalid;
            pipelineFormat = ride_[0];
        }
    }
    { Stopwatch watch{pipelineMs}; state = pipeline(d, pipelineFormat, depthFormat); }
    if (!state && traceExit.on)
        std::fprintf(stderr, "[trace-pipeline] VS 0x%llx PS 0x%llx prim %u : %s · dernier non traduit : %s\n", (unsigned long long)d.vs,
                     (unsigned long long)d.ps, d.primitive, deferred_ ? "différé" : untranslated_ ? "non traduit" : "échec", lastUntranslated.c_str());
    if (!state && deferred_) { ++drawsDeferred; return true; } // its pipeline is still being built
    if (!state && untranslated_) { ++untranslatedDraws; return true; }
    if (!state) return false;
    // The pipeline runs the pixel program (colour, or a discard): else (most
    // of CoD's draws, depth only) its lane, resources and scalar values are
    // left out of the scan and the copies.
    traceExit.stage = "pipeline";
    bool pixel = d.colour;
    if (!pixel && d.ps) {
        const auto kill = psMayKill_.find(d.ps);
        pixel = kill == psMayKill_.end() || kill->second;
    }
    DrawState drawState{};
    preNative_.clear();
    id<MTLBuffer> memory = guest_;
    // buffer(5) up: the shared ranges (see sharedRange), else the draw's buffer.
    id<MTLBuffer> slots[slotCount] = {};
    unsigned slotsUsed = 0;
    if (memory) {
        drawState.base = guestBase_; drawState.size = memory.length;
        if (native_) scanDraw(d, commands, pixel); // only for its T#s
    } else {
        // Copies of the ranges this draw's programs read. Each starts at a buffer
        // offset congruent to its guest address modulo 256, so guest alignment
        // (up to 256 bytes) holds in the buffer: a T# base inside a merged range
        // stays aligned for a native texture view.
        // The previous draw's scan when its inputs were the same, in this command
        // buffer, with no guest write since (a mesh drawn again).
        const auto& scanned = scanDraw(d, commands, pixel);
        // Memory a compute kernel stored and its results are not back yet
        // (takeFlushWanted): the caller waits for them and encodes this again.
        if (!pendingGuestWrites_.empty()) {
            bool wanted = false;
            for (const auto& t : scanner_.images()) {
                const std::uint64_t image = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
                const std::uint64_t rows = ((t[2] >> 14) & 0x3fff) + 1, pitch = ((t[4] >> 13) & 0x3fff) + 1, depth = (t[4] & 0x1fff) + 1;
                wanted = wanted || pendingOverlap(image, rows * pitch * depth * 16);
            }
            if (wanted) { --encodedDraws; return false; }
        }
        // The draw state holds 16 ranges: more are joined across their
        // smallest gaps (CoD's scene draws read more, and the refusal stopped
        // the whole renderer). The 256 MiB check below still bounds the copy.
        std::vector<PM4Range> coalesced;
        if (scanned.size() > 16) {
            coalesced = coalesceRanges(scanned, 16);
            // Joined across wide gaps, a draw would copy megabytes it never
            // reads, every frame (the iPhone ends the app for less): over
            // 8 MiB more than its own ranges, the draw is left out instead.
            std::uint64_t own = 0, joined = 0;
            for (const auto& r : scanned) own += r.size;
            for (const auto& r : coalesced) joined += r.size;
            if (joined > own + (8ull << 20)) { ++rangeRefusedDraws; return true; }
            ++coalescedDraws;
        }
        const auto& ranges = coalesced.empty() ? scanned : coalesced;
        // A range holding only images the GPU reads from their own textures
        // (tiled, BC, rendered: decoded from guest memory or kept, never a view
        // of this buffer) is not copied: 88% of the city's 77 KB a draw were
        // such images, read by no instruction once bound natively. Each image
        // is looked up here, its texture kept for the binding below.
        bool skipped[16] = {};
        if (native_ && !refuseNativeSkips) {
            const auto& images = scanner_.images();
            for (std::size_t n = 0; n < images.size() && n < 8; ++n) {
                const auto& t = images[n];
                if (((t[3] >> 20) & 31) == 8) continue; // a linear view aliases the copy
                const std::uint64_t image = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
                std::size_t k = 0;
                while (k < ranges.size() && !(image >= ranges[k].base && image - ranges[k].base < ranges[k].size)) ++k;
                if (k >= ranges.size() || k >= 16 || skipped[k]) continue;
                // Only the range's own reads: every one found in it starts at an image this draw binds natively.
                bool alone = true;
                for (const auto& f : scanner_.found()) {
                    if (f.base + f.size <= ranges[k].base || f.base >= ranges[k].base + ranges[k].size) continue;
                    bool known = false;
                    for (std::size_t m = 0; m < images.size() && m < 8 && !known; ++m) {
                        const auto& u = images[m];
                        known = ((u[3] >> 20) & 31) != 8 && f.base == ((std::uint64_t(u[0]) | std::uint64_t(u[1] & 0x3f) << 32) << 8);
                    }
                    alone = alone && known;
                }
                if (!alone) continue;
                id<MTLTexture> texture = nativeTexture(t, nil, nullptr, nullptr, 0, nil);
                preNative_.push_back({t, texture});
                if (!texture) continue;
                // Every image in the range must be served the same way.
                bool all = true;
                for (std::size_t m = 0; m < images.size() && m < 8 && all; ++m) {
                    const auto& u = images[m];
                    const std::uint64_t other = (std::uint64_t(u[0]) | std::uint64_t(u[1] & 0x3f) << 32) << 8;
                    if (m == n || !(other >= ranges[k].base && other - ranges[k].base < ranges[k].size)) continue;
                    if (((u[3] >> 20) & 31) == 8) { all = false; break; }
                    id<MTLTexture> served = nativeTexture(u, nil, nullptr, nullptr, 0, nil);
                    preNative_.push_back({u, served});
                    all = served != nil;
                }
                if (all) { skipped[k] = true; ++rangesServedNatively; nativeSkippedBytes += ranges[k].size; }
            }
        }
        // A large range (a texture atlas, a vertex pool) gets a buffer of its
        // own, copied once per submission and shared by every draw reading it;
        // the rest is copied into this draw's buffer.
        if (commands != sharedOwner_) { shared_.clear(); sharedOwner_ = commands; }
        bool own[16] = {};
        std::uint64_t total = 0;
        // An image of 64 KiB or more (and under 1 MiB) is shared too when the
        // guest can be mapped in place: Sleeping Dogs' city draws copied
        // 150 KB each, mostly the same textures draw after draw (18 s of 110).
        auto holdsImage = [&](const PM4Range& r) {
            for (const auto& t : scanner_.images()) {
                const std::uint64_t image = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
                if (image >= r.base && image - r.base < r.size) return true;
            }
            return false;
        };
        // Only where the pages map in place: a range copied whole once per
        // command buffer cost more than the draw's own bytes (Mac replay).
        auto mapsInPlace = [&](const PM4Range& r) {
            if (shared_.count({r.base, r.size})) return true;
            const std::uint64_t page = getpagesize(), start = r.base & ~(page - 1), end = (r.base + r.size + page - 1) & ~(page - 1);
            const void* host = hostView(start, end - start);
            return host && reinterpret_cast<std::uintptr_t>(host) % page == 0;
        };
        for (std::size_t k = 0, n = 0; k < ranges.size(); ++k) {
            if (k < 16 && skipped[k]) continue;
            const bool large = ranges[k].size >= sharedRangeBytes ||
                (hostView && ranges[k].size >= sharedImageBytes && holdsImage(ranges[k]) && mapsInPlace(ranges[k]));
            if (large && n < slotCount) { own[k] = true; ++n; }
            else drawState.ranges[3 * k + 2] = appendPM4UploadRange(ranges[k], total);
        }
        // A range a kernel stored in place is read in place too, after the
        // kernel (computeFence_): the vertices CoD skins every frame, no
        // wait. Other ranges meeting a pending store wait for it (takeFlushWanted).
        Shared placed[16] = {};
        if (!pendingGuestWrites_.empty()) {
            bool wanted = false;
            for (std::size_t k = 0; k < ranges.size() && !wanted; ++k) {
                // A store to copy back first, or none at all.
                if (pendingOverlap(ranges[k].base, ranges[k].size, true)) { wanted = true; continue; }
                if (!pendingOverlap(ranges[k].base, ranges[k].size)) continue;
                // Only stores made in place: read in place, without the wait just asked for.
                if (own[k] && fencedCommands_ == commands && (placed[k] = hostRange(ranges[k].base, ranges[k].size, commands)).buffer) {
                    flushWanted_ = false; --flushesWanted; ++readsInPlace;
                    continue;
                }
                wanted = true;
            }
            if (wanted) { --encodedDraws; return false; }
        }
        if (total > (256ull << 20)) return fail("draw reads more than 256 MiB");
        // The small ranges go to this command buffer's arena: one buffer
        // shared by its draws, each range copied once and bound again by every
        // later draw reading the same range, as long as no kernel stored since
        // and the guest bytes are still those copied (the game may write
        // between two draws: each sees memory as it is). Sleeping Dogs' city
        // made one buffer per draw (345 000 in 110 s, 11 µs each) and copied
        // 150 KB a draw, mostly the materials and meshes of the draw before.
        if (commands != arenaOwner_ || arenaWrites_ != guestWrites_) {
            if (commands != arenaOwner_) { arena_ = nil; arenaUsed_ = 0; }
            arenaRanges_.clear(); arenaOwner_ = commands; arenaWrites_ = guestWrites_;
        }
        std::uint64_t placedAt[16] = {};
        bool kept[16] = {};
        unsigned keptCount = 0, copiedCount = 0;
        auto place = [&](bool reuse) {
            keptCount = copiedCount = 0;
            std::uint64_t end = arenaUsed_;
            for (std::size_t k = 0; k < ranges.size(); ++k) {
                kept[k] = false;
                if (own[k] || (k < 16 && skipped[k])) continue;
                if (reuse) {
                    const auto found = arenaRanges_.find({ranges[k].base, ranges[k].size});
                    bool same = false;
                    if (found != arenaRanges_.end()) {
                        Stopwatch compareWatch{compareMs};
                        comparedBytes += ranges[k].size;
                        same = sameGuest(ranges[k].base, static_cast<const std::uint8_t*>(arena_.contents) + found->second, ranges[k].size);
                    }
                    if (same) {
                        placedAt[k] = found->second; kept[k] = true; ++keptCount;
                        continue;
                    }
                }
                placedAt[k] = appendPM4UploadRange(ranges[k], end);
                ++copiedCount;
            }
            return end;
        };
        std::uint64_t arenaEnd = 0;
        if (total) {
            Stopwatch watch{copyMs};
            arenaEnd = arena_ ? place(true) : 0;
            if (!arena_ || arenaEnd > arena_.length) {
                // A new arena (the draw's ranges all go in it): the old one
                // stays with the draws already encoded against it.
                const std::uint64_t length = std::max<std::uint64_t>(arenaBytes, total + 256);
                arena_ = uploadBuffer(length, commands);
                arenaUsed_ = 0; arenaRanges_.clear();
                if (arena_) arenaEnd = place(false);
            }
            memory = arena_;
        } else {
            // The shader still declares buffer(0) and its unused slots, even
            // when all valid reads go to shared ranges or there are no reads.
            if (!emptyDrawBuffer_) {
                const std::uint8_t zeros[256] = {};
                emptyDrawBuffer_ = [device_ newBufferWithBytes:zeros length:sizeof zeros options:MTLResourceStorageModeShared];
            }
            memory = emptyDrawBuffer_;
        }
        if (!memory) return fail("memory buffer");
        auto* bytes = static_cast<std::uint8_t*>(memory.contents);
        for (std::size_t k = 0; k < ranges.size(); ++k) {
            drawState.ranges[3 * k] = ranges[k].base;
            drawState.ranges[3 * k + 1] = ranges[k].size;
            if (k < 16 && skipped[k]) { drawState.ranges[3 * k + 1] = 0; drawState.ranges[3 * k + 2] = 0; continue; } // read natively only
            if (own[k]) {
                bool texture = false;
                for (const auto& t : scanner_.images()) {
                    const std::uint64_t image = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
                    texture = texture || (image >= ranges[k].base && image - ranges[k].base < ranges[k].size);
                }
                const Shared shared = placed[k].buffer ? placed[k] : sharedRange(ranges[k].base, ranges[k].size, texture, commands);
                if (!shared.buffer) return fail("shared memory buffer");
                slots[slotsUsed] = shared.buffer;
                drawState.ranges[3 * k + 2] = std::uint64_t(++slotsUsed) << 48 | shared.offset;
                continue;
            }
            drawState.ranges[3 * k + 2] = placedAt[k];
            if (kept[k]) continue; // already there, copied by an earlier draw
            // An unreadable range stays zero rather than exposing anything else.
            Stopwatch watch{copyMs};
            copyGuest(ranges[k].base, bytes + placedAt[k], ranges[k].size);
            copiedBytes += ranges[k].size; ++copiedRanges;
            if (holdsImage(ranges[k])) copiedImageBytes += ranges[k].size;
            arenaRanges_[{ranges[k].base, ranges[k].size}] = placedAt[k];
        }
        if (total) {
            arenaUsed_ = arenaEnd;
            if (!copiedCount) ++copiesReused;
            rangesKeptInArena += keptCount;
        }
        drawState.rangeCount = std::uint32_t(ranges.size());
        lastRanges = drawState.rangeCount;
    }
    // Depth buffers this draw samples: their R32Float copies are brought up to
    // date before its pass opens (a copy is a pass of its own).
    if (native_ && !depthTargets_.empty())
        for (const auto& t : scanner_.images()) {
            const std::uint64_t at = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
            const unsigned format = (t[1] >> 20) & 63;
            if (format != 4 && format != 2) continue;
            if (depthTargets_.count(at)) copyDepth(at, commands);
            else copyDepthPart(at, (t[2] & 0x3fff) + 1, ((t[2] >> 14) & 0x3fff) + 1, commands);
        }
    traceExit.stage = "copies et analyse";
    Target none{nil, false};
    Target& target = d.colour ? targets_[d.target] : none;
    // The texture size of this draw's attachments (renderScale).
    NSUInteger drawWidth = d.pitch, drawHeight = d.height;
    const bool drawScaled = scaledSize(d.pitch, d.height, drawWidth, drawHeight);
    if (drawScaled) ++scaledDraws;
    if (d.colour && (!target.texture || target.texture.width != drawWidth || target.texture.height != drawHeight ||
        target.texture.pixelFormat != format)) {
        MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                              width:drawWidth height:drawHeight mipmapped:NO];
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        // These colour targets are rendered, sampled and copied only by the
        // GPU. CPU-visible shared storage is unnecessary for this path.
        descriptor.storageMode = MTLStorageModePrivate;
        id<MTLTexture> previous = target.texture;
        const unsigned previousWidth = previous ? target.width() : 0, previousHeight = previous ? target.height() : 0;
        const bool kept = previous && !target.fresh && previous.width == drawWidth && previous.pixelFormat == format;
        // The same game size at another scale (a kernel's output, made at the
        // game's size): its picture carries over, filtered to the new size.
        const bool rescaled = previous && !target.fresh && !kept && previousWidth == d.pitch && previousHeight == d.height &&
                              previous.pixelFormat == format;
        target = {[device_ newTextureWithDescriptor:descriptor], true, d.format, drawScaled ? d.pitch : 0u, drawScaled ? d.height : 0u};
        if (!target.texture) return fail("colour target texture");
        noteGuestSize(target.texture, d.pitch, d.height);
        if (rescaled && resample(previous, target.texture, commands)) target.fresh = false;
        // Only its height changed (a kernel made it from a T# of 540 rows, the
        // draw's CB says 576): its rows carry over, as the guest's memory would
        // keep them, instead of a cleared texture losing what the kernel wrote.
        if (kept) {
            if (encoder_) { ++passEnds[5]; endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil; }
            if (id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder]) {
                [blit copyFromTexture:previous sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(previous.width, std::min<NSUInteger>(previous.height, drawHeight), 1)
                            toTexture:target.texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                target.fresh = false;
                ++targetsResizedKept;
            }
        }
    }
    // The other colour targets, at target 0's size (see PM4DrawCollector).
    Target* more[7] = {};
    for (unsigned k = 0; k < 7; ++k) {
        if (!d.colour || !d.more[k].base) continue;
        Target& extra = targets_[d.more[k].base];
        if (!extra.texture || extra.texture.width != drawWidth || extra.texture.height != drawHeight || extra.texture.pixelFormat != moreFormats[k]) {
            MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:moreFormats[k]
                                                                                                  width:drawWidth height:drawHeight mipmapped:NO];
            descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            descriptor.storageMode = MTLStorageModePrivate;
            id<MTLTexture> previous = extra.texture;
            const bool rescaled = previous && !extra.fresh && extra.width() == d.pitch && extra.height() == d.height &&
                                  previous.pixelFormat == moreFormats[k];
            extra = {[device_ newTextureWithDescriptor:descriptor], true, d.more[k].format, drawScaled ? d.pitch : 0u, drawScaled ? d.height : 0u};
            if (!extra.texture) return fail("colour target texture");
            noteGuestSize(extra.texture, d.pitch, d.height);
            if (rescaled && resample(previous, extra.texture, commands)) extra.fresh = false;
        }
        more[k] = &extra;
    }
    if (more[0] || more[1] || more[2] || more[3] || more[4] || more[5] || more[6]) ++mrtDraws;
    // A draw never samples its own attachments (see nativeTexture).
    for (unsigned k = 0; k < 7; ++k) drawingMore_[k] = more[k] ? more[k]->texture : nil;
    bool sameMore = true;
    for (unsigned k = 0; k < 7; ++k) sameMore = sameMore && moreAttachments_[k] == (more[k] ? more[k]->texture : nil);
    Target* depth = nullptr;
    traceExit.stage = "cibles couleur";
    if (d.depthTarget && !(depth = depthTexture(d, commands))) return false;
    if (depth && (d.depthWrite || d.depthClear)) ++depthVersion_[d.depthTarget]; // stencil alone: see the embedded clears
    id<MTLTexture> depthView = depth ? depth->texture : nil;
    // Riding in the open pass, but that pass was closed or its depth buffer
    // replaced meanwhile (a depth copy, a clear):
    // drawn in a pass of its own, with its own pipeline (deferred if not built).
    if (riding_ && (!encoder_ || commands_ != commands || depthAttachment_ != depthView)) {
        riding_ = false;
        { Stopwatch watch{pipelineMs}; state = pipeline(d, format, depthFormat); }
        if (!state && deferred_) { ++drawsDeferred; return true; }
        if (!state && untranslated_) { ++untranslatedDraws; return true; }
        if (!state) return false;
    }
    if (riding_) ++drawsInColourPass;
    if (encoder_ && (commands_ != commands || depthAttachment_ != depthView || (!riding_ && (attachment_ != target.texture || !sameMore)))) {
        ++passEnds[commands_ != commands ? 6 : attachment_ != target.texture ? 7 : depthAttachment_ != depthView ? 8 : 9];
        endPass(encoder_, commands_); encoder_ = nil;
    }
    id<MTLRenderCommandEncoder> encoder = encoder_;
    if (!encoder) {
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (target.texture) {
        pass.colorAttachments[0].texture = target.texture;
        const auto clearTo = colourClearTo_.find(d.target);
        pass.colorAttachments[0].loadAction = target.fresh || clearTo != colourClearTo_.end() ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.colorAttachments[0].clearColor = clearTo != colourClearTo_.end() ? clearTo->second : MTLClearColorMake(0, 0, 0, 0);
        if (clearTo != colourClearTo_.end()) colourClearTo_.erase(clearTo);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    }
    for (unsigned k = 0; k < 7; ++k) {
        if (!more[k]) continue;
        pass.colorAttachments[k + 1].texture = more[k]->texture;
        pass.colorAttachments[k + 1].loadAction = more[k]->fresh ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.colorAttachments[k + 1].clearColor = MTLClearColorMake(0, 0, 0, 0);
        pass.colorAttachments[k + 1].storeAction = MTLStoreActionStore;
    }
    if (depth) {
        // A new depth buffer starts at the clear value the game set.
        pass.depthAttachment.texture = depth->texture;
        const auto clearTo = depthClearTo_.find(d.depthTarget);
        pass.depthAttachment.loadAction = depth->fresh || clearTo != depthClearTo_.end() ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.depthAttachment.clearDepth = clearTo != depthClearTo_.end() ? clearTo->second : d.depthClearValue;
        if (clearTo != depthClearTo_.end()) depthClearTo_.erase(clearTo);
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.stencilAttachment.texture = depth->texture;
        const auto stencilTo = stencilClearTo_.find(d.depthTarget);
        pass.stencilAttachment.loadAction = depth->fresh || stencilTo != stencilClearTo_.end() ? MTLLoadActionClear : MTLLoadActionLoad;
        pass.stencilAttachment.clearStencil = stencilTo != stencilClearTo_.end() ? stencilTo->second : d.stencilClearValue;
        if (stencilTo != stencilClearTo_.end()) stencilClearTo_.erase(stencilTo);
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    if (batching_) pass.visibilityResultBuffer = visibility_;
    encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return fail("render encoder");
    // MAXPS4_LABEL_PASSES (diagnostic) : chaque passe porte sa cible, sa taille, ses formats et le premier PS
    // (lisible dans une trace Metal System Trace ou une capture Xcode).
    static const bool labelPasses = std::getenv("MAXPS4_LABEL_PASSES") != nullptr;
    if (labelPasses) {
        unsigned extra = 0;
        for (const auto* m : more) extra += m != nullptr;
        char label[192];
        std::snprintf(label, sizeof label, "cible 0x%llx %ux%u fmt %u+%u MRT%s%s z 0x%llx %ux%u PS 0x%llx", (unsigned long long)(d.colour ? d.target : 0),
                      d.colour ? d.pitch : 0u, d.colour ? d.height : 0u, unsigned(format), extra,
                      pass.colorAttachments[0].loadAction == MTLLoadActionLoad ? " charge" : "", depth ? "" : " sans z",
                      (unsigned long long)d.depthTarget, depth ? unsigned(depth->texture.width) : 0u, depth ? unsigned(depth->texture.height) : 0u,
                      (unsigned long long)d.ps);
        encoder.label = [NSString stringWithUTF8String:label];
    }
    if (computeFence_ && fencedCommands_ == commands) [encoder waitForFence:computeFence_ beforeStages:MTLRenderStageVertex];
    target.fresh = false;
    for (auto* extra : more) if (extra) extra->fresh = false;
    if (depth) depth->fresh = false;
    ++renderPasses;
    drawsInPass_ = 0;
    if (batching_) {
        encoder_ = encoder; commands_ = commands; attachment_ = target.texture; depthAttachment_ = depthView;
        for (unsigned k = 0; k < 7; ++k) moreAttachments_[k] = more[k] ? more[k]->texture : nil;
    }
    }
    [encoder setRenderPipelineState:state];
    [encoder setBlendColorRed:pm4BlendConstant(d.blendConstant[0]) green:pm4BlendConstant(d.blendConstant[1])
                        blue:pm4BlendConstant(d.blendConstant[2]) alpha:pm4BlendConstant(d.blendConstant[3])];
    // PA_CL_VPORT: x = xscale * ndc + xoffset. A positive Y scale points NDC +1 down: flip it.
    const float xs = d.viewport[0], xo = d.viewport[1], ys = d.viewport[2], yo = d.viewport[3];
    MTLViewport viewport;
    viewport.originX = xo - xs; viewport.width = 2 * xs;
    viewport.originY = yo - std::fabs(ys); viewport.height = 2 * std::fabs(ys);
    // Attachments rendered smaller (renderScale): the game's pixels to theirs.
    double scaleX = 1.0, scaleY = 1.0;
    if (const Target* sizedBy = target.texture ? &target : depth; sizedBy && sizedBy->scaled()) {
        scaleX = double(sizedBy->texture.width) / sizedBy->gw;
        scaleY = double(sizedBy->texture.height) / sizedBy->gh;
        viewport.originX *= scaleX; viewport.width *= scaleX;
        viewport.originY *= scaleY; viewport.height *= scaleY;
    }
    viewport.znear = d.viewport[5]; viewport.zfar = d.viewport[5] + d.viewport[4];
    // A depth clear writes DB_DEPTH_CLEAR wherever the draw covers.
    if (d.depthClear) viewport.znear = viewport.zfar = d.depthClearValue;
    // A stencil-only clear leaves depth where it is: the clear draw's depth
    // writes are off (see depthStencilState).
    [encoder setViewport:viewport];
    traceExit.stage = "passe ouverte";
    {
        // Inside the attachments: a depth-only draw may keep a depth texture
        // smaller than its buffer (depthTexture).
        id<MTLTexture> sized = target.texture ? target.texture : depth ? depth->texture : nil;
        const NSUInteger left = NSUInteger(std::floor(d.scissor[0] * scaleX)), top = NSUInteger(std::floor(d.scissor[1] * scaleY));
        const NSUInteger scissorRight = NSUInteger(std::ceil(d.scissor[2] * scaleX)), scissorBottom = NSUInteger(std::ceil(d.scissor[3] * scaleY));
        NSUInteger right = sized ? std::min<NSUInteger>(scissorRight, sized.width) : scissorRight;
        NSUInteger bottom = sized ? std::min<NSUInteger>(scissorBottom, sized.height) : scissorBottom;
        // Riding in a colour pass: inside its colour targets too.
        if (riding_ && attachment_) { right = std::min<NSUInteger>(right, attachment_.width); bottom = std::min<NSUInteger>(bottom, attachment_.height); }
        for (unsigned k = 0; riding_ && k < 7; ++k)
            if (moreAttachments_[k]) { right = std::min<NSUInteger>(right, moreAttachments_[k].width); bottom = std::min<NSUInteger>(bottom, moreAttachments_[k].height); }
        if (right <= left || bottom <= top) {
            if (!batching_) endPass(encoder, commands);
            return true; // nothing inside
        }
        [encoder setScissorRect:MTLScissorRect{left, top, right - left, bottom - top}];
    }
    // Encoders are shared by draws: every draw sets its own depth and faces.
    unsigned stencilRef[2] = {0, 0};
    [encoder setDepthStencilState:depthStencilState(d, stencilRef)];
    [encoder setStencilFrontReferenceValue:stencilRef[0] backReferenceValue:stencilRef[1]];
    if (d.stencilTest || d.stencilClear) ++stencilDraws;
    // Screen positions match the PS4's (Y flipped above when needed), so
    // FACE's winding on screen is Metal's.
    const bool culls = d.primitive != 0x11 && !d.depthClear && d.cull;
    [encoder setCullMode:!culls ? MTLCullModeNone : d.cull == 1 ? MTLCullModeFront : MTLCullModeBack];
    [encoder setFrontFacingWinding:d.frontClockwise ? MTLWindingClockwise : MTLWindingCounterClockwise];
    if (depth) { ++depthDraws; if (!d.colour) ++depthOnlyDraws; }
    for (unsigned k = 0; k < 16; ++k) { drawState.vsUser[k] = d.vsUser[k]; drawState.psUser[k] = d.psUser[k]; }
    drawState.stepRate[0] = d.stepRate[0]; drawState.stepRate[1] = d.stepRate[1];
    // Indexed in Metal (every list and strip; rectangles are expanded by the
    // vertex function): the vertex programs ran once per index, about six
    // times per vertex of a mesh, most of the city's GPU time.
    const bool indexed = d.primitive != 0x11 && !refuseIndexed;
    drawState.flags = (d.primitive == 0x11 ? rectList : 0) | (ys > 0 ? flipY : 0) | (indexed ? indexedDraw : 0);
    if (scaleX != 1.0) { drawState.flags |= scaledTarget; drawState.posScale = float(1.0 / scaleX); }
    // The pixel program's scalar values as this draw's scan read them. Always
    // bound for a program that declares them, even empty: the compiler may read
    // a buffer argument before the test that guards it.
    // Bound after the native textures, whose choices (picks) it ends with.
    bool siteTableBound = false;
    const auto sites = pixel ? scalarSites_.find(d.ps) : scalarSites_.end();
    if (sites != scalarSites_.end() && (sites->second.words || !sites->second.picks.empty())) {
        if (guest_ && !native_) siteTable_.assign(sites->second.words, 0); // Not scanned.
        else scanner_.scalarTable(sites->second.list, sites->second.words, siteTable_);
        // Picks left 0: each pixel makes its own (gcn_pick_ready).
        siteTable_.resize(sites->second.words + gcnPickWords * sites->second.picks.size(), 0u);
        siteTableBound = true;
        drawState.flags |= scalarSites;
    }
    // The vertex program's constants, read here once instead of per vertex.
    // A load whose address the table does not hold reads memory as before.
    id<MTLBuffer> vertexSiteBuffer = nil;
    bool vertexSiteBytes = false;
    if (vertexSitesEnabled() && (native_ || !guest_)) {
        const VertexSites* vsSites = findVertexSites(d);
        if (vsSites && vsSites->words &&
            scanner_.vertexScalarTable(vsSites->list, vsSites->words, vertexSiteTable_, d.vsUser, d.vsUserCount)) {
            const std::size_t length = vertexSiteTable_.size() * sizeof(std::uint32_t);
            if (length <= 4096) vertexSiteBytes = true;
            else if ((vertexSiteBuffer = uploadBuffer(length, commands))) std::memcpy(vertexSiteBuffer.contents, vertexSiteTable_.data(), length);
            if (vertexSiteBytes || vertexSiteBuffer) { drawState.flags |= vertexScalarSites; ++vertexSiteDraws; }
        }
        // A program that declares the table has it bound, even unused (its
        // flag clear): the compiler may read a buffer before the test.
        if (!vertexSiteBytes && !vertexSiteBuffer) { vertexSiteTable_.assign(4, 0); vertexSiteBytes = true; }
    }
    // A pipeline without a pixel program (most of CoD's draws, depth only)
    // reads nothing bound to the fragment stage.
    [encoder setVertexBuffer:memory offset:0 atIndex:0];
    if (pixel) [encoder setFragmentBuffer:memory offset:0 atIndex:0];
    for (unsigned k = slotsUsed; k < slotCount; ++k) slots[k] = memory;
    const NSUInteger slotOffsets[slotCount] = {};
    [encoder setVertexBuffers:slots offsets:slotOffsets withRange:NSMakeRange(5, slotCount)];
    if (pixel) [encoder setFragmentBuffers:slots offsets:slotOffsets withRange:NSMakeRange(5, slotCount)];
    [encoder setVertexBytes:&drawState length:sizeof drawState atIndex:1];
    if (pixel) [encoder setFragmentBytes:&drawState length:sizeof drawState atIndex:1];
    if (vertexSiteBytes) [encoder setVertexBytes:vertexSiteTable_.data() length:vertexSiteTable_.size() * sizeof(std::uint32_t) atIndex:4];
    else if (vertexSiteBuffer) [encoder setVertexBuffer:vertexSiteBuffer offset:0 atIndex:4];
    if (native_) {
        Stopwatch nativeWatch{nativeMs};
        // GCNNativeTexture at buffer(3), always bound: `enabled` 0 means none.
        makeNativeArguments();
        // Up to eight T#s (a video's Y, U and V planes, Mortal Kombat 1's
        // lighting, a deferred light's G-buffer: programs with many samples
        // read any T# left out as zero), see GCNNativeTexture for the fields.
        constexpr unsigned slotsMax = 8;
        id<MTLTexture> images[slotsMax] = {};
        id<MTLSamplerState> samplers[slotsMax] = {};
        std::array<std::uint32_t, 8> descriptors[slotsMax] = {};
        std::array<std::uint32_t, 4> samplerWords[slotsMax] = {};
        unsigned found = 0, enabled = 0, filtered = 0;
        std::string traceMiss[8];
        if (scanner_.images().empty()) ++nativeMisses[0];
        if (commands != viewsOwner_) { views_.clear(); viewsOwner_ = commands; }
        // The T#s the scan's pixel sampled, then those the program's scalar
        // loads read into its site table (eight words of an image type) on a
        // path that pixel did not take: Sleeping Dogs' city lights sample their
        // scene that way, which read as zero, without a native texture.
        siteImages_.assign(scanner_.images().begin(), scanner_.images().end());
        siteSamplers_.assign(scanner_.samplers().begin(), scanner_.samplers().end());
        if (sites != scalarSites_.end() && sites->second.words && siteTable_.size() >= sites->second.words) {
            const auto& list = sites->second.list;
            for (std::size_t n = 0; n < list.size() && siteImages_.size() < slotsMax; ++n) {
                if (list[n].count != 8 || list[n].offset + 10 > siteTable_.size()) continue;
                std::array<std::uint32_t, 8> t;
                std::copy_n(siteTable_.begin() + list[n].offset + 2, 8, t.begin());
                const unsigned type = t[3] >> 28;
                if (type < 8 || type > 13 || !t[0] || !((t[1] >> 20) & 63)) continue;
                if (std::find(siteImages_.begin(), siteImages_.end(), t) != siteImages_.end()) continue;
                // Its S#: the next four-word load, as the program pairs them.
                std::array<std::uint32_t, 4> sampler{};
                for (std::size_t m = n + 1; m < list.size(); ++m)
                    if (list[m].count == 4 && list[m].offset + 6 <= siteTable_.size()) {
                        std::copy_n(siteTable_.begin() + list[m].offset + 2, 4, sampler.begin());
                        break;
                    }
                siteImages_.push_back(t);
                siteSamplers_.push_back(sampler);
                ++siteImagesAdded;
            }
        }
        for (std::size_t k = 0; k < siteImages_.size() && found < slotsMax; ++k) {
            const auto& t = siteImages_[k];
            Stopwatch lookupWatch{nativeLookupMs};
            images[found] = nil;
            bool looked = false;
            for (const auto& [words, texture] : preNative_)
                if (words == t) { images[found] = texture; looked = true; break; }
            // A target bound as an attachment is never read by its own draw (see nativeTexture).
            if (looked && images[found]) {
                bool attached = images[found] == target.texture;
                for (id<MTLTexture> other : drawingMore_) attached = attached || (other && images[found] == other);
                if (attached) { images[found] = nil; looked = false; }
            }
            if (!looked) images[found] = nativeTexture(t, memory, slots, drawState.ranges, drawState.rangeCount, target.texture);
            if (!images[found]) {
                if (k < 8) traceMiss[k] = nativeLastMiss;
                continue;
            }
            if (k < 8) traceMiss[k] = "lue";
            samplerWords[found] = siteSamplers_[k];
            enabled |= 1u << (found < 4 ? found : found + 4);
            if (!refuseNativeSamplers && (samplers[found] = nativeSampler(samplerWords[found]))) { enabled |= 1u << (found < 4 ? found + 4 : found + 8); ++filtered; }
            descriptors[found++] = t;
        }
        nativeBound_ = found; nativeFiltered_ = filtered;
        // The program's texture choices, as gcn_native_pick makes them from
        // the same words and slots: made once here, not by every pixel.
        // MAXPS4_CPU_PICKS=0: every pixel makes them, as before.
        static const bool cpuPicks = [] { const char* v = std::getenv("MAXPS4_CPU_PICKS"); return !v || std::strcmp(v, "0") != 0; }();
        if (cpuPicks && siteTableBound && !sites->second.picks.empty()) {
            const auto& info = sites->second;
            for (std::size_t n = 0; n < info.picks.size(); ++n) {
                std::uint32_t w[12];
                bool known = true;
                for (unsigned j = 0; j < 12 && known; ++j) {
                    const std::uint32_t from = info.picks[n][j];
                    if (from >= 0x1000) {
                        const std::uint32_t site = (from - 0x1000) / 16, word = (from - 0x1000) % 16;
                        known = site < info.offsets.size() && info.offsets[site] + 2 + word < info.words;
                        if (known) w[j] = siteTable_[info.offsets[site] + 2 + word];
                    } else if (from >= 1 && from <= 17) w[j] = drawState.psUser[from - 1];
                    else known = false;
                }
                if (!known) continue;
                std::uint32_t* out = siteTable_.data() + info.words + gcnPickWords * n;
                const std::array<std::uint32_t, 8> t = {w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]};
                const std::array<std::uint32_t, 4> sd = {w[8], w[9], w[10], w[11]};
                int k = -1;
                for (unsigned m = 0; m < found && k < 0; ++m) if (descriptors[m] == t) k = int(m);
                const float one = 1.0f;
                std::uint32_t oneBits; std::memcpy(&oneBits, &one, 4);
                // gcn_native_pick's defaults: no slot, or a 3D image.
                out[0] = 1u | 8u; out[1] = std::uint32_t(-1); out[2] = out[3] = 0;
                out[4] = out[5] = out[6] = out[7] = oneBits;
                ++picksMade;
                if (k < 0 || (t[3] >> 28) == 10u) continue;
                const bool usable = ((enabled >> unsigned(k < 4 ? 4 + k : 8 + k)) & 1u) && samplerWords[k] == sd;
                const std::uint32_t tw = (t[2] & 0x3fff) + 1, th = ((t[2] >> 14) & 0x3fff) + 1;
                const auto guest = guestSize(images[k]); // the game's size of a target rendered smaller
                const std::uint32_t iw = guest.first, ih = guest.second;
                const bool sunorm = (sd[0] >> 15) & 1, exact = iw == tw && ih == th;
                const std::uint32_t cx = sd[0] & 7, cy = (sd[0] >> 3) & 7;
                const bool ok = usable && iw >= tw && ih >= th && (exact || ((cx == 0 || cx == 2) && (cy == 0 || cy == 2)));
                const float sizes[4] = {float(tw), float(th), float(iw), float(ih)};
                // Swizzle x, y, z, w (dst_sel 4, 5, 6, 7) and no BGR order (dfmt 16):
                // the sample as Metal returns it, no per-pixel swizzle.
                const bool plain = (t[3] & 0xfffu) == (4u | 5u << 3 | 6u << 6 | 7u << 9) && ((t[1] >> 20) & 63) != 16;
                out[0] = 1u | (ok ? 2u : 0u) | (sunorm ? 4u : 0u) | (exact ? 8u : 0u) | (plain ? 16u : 0u);
                out[1] = std::uint32_t(k); out[2] = cx; out[3] = cy;
                std::memcpy(out + 4, sizes, sizeof sizes);
                if (ok) ++picksOk;
            }
        }
        // MAXPS4_TRACE_PS=<adresse> : les T# d'un programme de pixels, lues ou refusées, et sa table de sites.
        // MAXPS4_TRACE_TARGET=<adresse> : de même pour chaque dessin dans cette cible de couleur.
        static const std::uint64_t tracePs = [] { const char* v = std::getenv("MAXPS4_TRACE_PS"); return v ? std::strtoull(v, nullptr, 0) : 0ull; }();
        static const std::uint64_t traceTarget = [] { const char* v = std::getenv("MAXPS4_TRACE_TARGET"); return v ? std::strtoull(v, nullptr, 0) : 0ull; }();
        if ((tracePs && d.ps == tracePs) || (traceTarget && d.colour && d.target == traceTarget)) {
            std::fprintf(stderr, "[trace-ps 0x%llx] %zu T# vues par l'analyse, %u liées, erreur PS « %s »\n", (unsigned long long)d.ps,
                         scanner_.images().size(), found, scanner_.pixelError().c_str());
            for (std::size_t k = 0; k < siteImages_.size() && k < 8; ++k) {
                const auto& t = siteImages_[k];
                const auto& sm = siteSamplers_[k];
                const std::uint64_t base = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
                std::fprintf(stderr, "  T#%zu base 0x%llx dfmt %u nfmt %u tiling %u type %u %ux%u : %s | S# %08x %08x %08x %08x | cible %s\n", k,
                             (unsigned long long)base, (t[1] >> 20) & 63, (t[1] >> 26) & 15, (t[3] >> 20) & 31, t[3] >> 28,
                             (t[2] & 0x3fff) + 1, ((t[2] >> 14) & 0x3fff) + 1, traceMiss[k].c_str(), sm[0], sm[1], sm[2], sm[3],
                             targets_.count(base) ? "oui" : depthCopies_.count(base) || depthParts_.count(base) ? "profondeur" : "non");
            }
            std::fprintf(stderr, "  cible 0x%llx fmt %u/%u %ux%u masque %x blend %08x | profondeur 0x%llx %ux%u test %d écrit %d func %u | stencil %d "
                                 "func %u/%u ref %u/%u masque %x/%x ops %u.%u.%u | cull %u cw %d | prim %u %zu index x%u | ciseaux %u,%u-%u,%u | vp %.1f %.1f %.1f %.1f %.3f %.3f\n",
                         (unsigned long long)d.target, d.format, d.number, d.pitch, d.height, d.mask, d.blend,
                         (unsigned long long)d.depthTarget, d.depthWidth, d.depthHeight, d.depthTest, d.depthWrite, d.depthFunc,
                         d.stencilTest, d.stencil[0].func, d.stencil[1].func, d.stencil[0].ref, d.stencil[1].ref, d.stencil[0].mask, d.stencil[1].mask,
                         d.stencil[0].fail, d.stencil[0].zpass, d.stencil[0].zfail, d.cull, d.frontClockwise, d.primitive, d.indices.size(), d.instances,
                         d.scissor[0], d.scissor[1], d.scissor[2], d.scissor[3], d.viewport[0], d.viewport[1], d.viewport[3], d.viewport[4], d.viewport[2], d.viewport[5]);
            std::fprintf(stderr, "  fast clear %d mots %08x %08x · relevé de la cible :%s\n", d.fastClear, d.clearWords[0], d.clearWords[1],
                         drawsInto(d.target).c_str());
            std::fprintf(stderr, "  sites (%zu mots) :", siteTable_.size());
            for (std::size_t k = 0; k < siteTable_.size(); ++k) std::fprintf(stderr, " %08x", siteTable_[k]);
            std::fprintf(stderr, "\n");
        }
        if (encoder != usedEncoder_) { usedEncoder_ = encoder; usedTextures_.clear(); }
        auto use = [&](id<MTLTexture> image) {
            if (image && usedTextures_.insert((__bridge const void*)image).second)
                [encoder useResource:image usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        };
        // Images rendered smaller (renderScale): their game sizes, `enabled` bit 24.
        std::array<std::uint32_t, 16> guestWords{};
        for (unsigned k = 0; k < found; ++k) {
            const auto g = guestSize(images[k]);
            if (images[k] && (g.first != images[k].width || g.second != images[k].height)) {
                guestWords[2 * k] = g.first; guestWords[2 * k + 1] = g.second;
                enabled |= 1u << 24;
            }
        }
        if (commands != nativeBindingsOwner_) { nativeBindings_.clear(); nativeBindingLast_ = nativeBindingNext_ = 0; nativeBindingsOwner_ = commands; }
        auto holds = [&](const NativeBinding& b) {
            if (!b.arguments || b.enabled != enabled) return false;
            for (unsigned k = 0; k < found; ++k)
                if (b.images[k] != images[k] || b.samplers[k] != samplers[k] || b.descriptors[k] != descriptors[k] || b.samplerWords[k] != samplerWords[k])
                    return false;
            return true;
        };
        const NativeBinding* kept = nullptr;
        if (nativeBindingLast_ < nativeBindings_.size() && holds(nativeBindings_[nativeBindingLast_])) kept = &nativeBindings_[nativeBindingLast_];
        for (std::size_t k = 0; !kept && k < nativeBindings_.size(); ++k)
            if (holds(nativeBindings_[k])) { kept = &nativeBindings_[k]; nativeBindingLast_ = k; }
        if (kept) {
            ++nativeArgumentsShared;
            lastNative_ = *kept;
            for (unsigned k = 0; k < found; ++k) use(images[k]);
            [encoder setVertexBuffer:kept->arguments offset:0 atIndex:3];
            if (pixel) [encoder setFragmentBuffer:kept->arguments offset:0 atIndex:3];
            if (found) ++nativeDraws;
            nativeViews += found;
        } else {
            id<MTLBuffer> arguments = nativeArguments_ ? uploadBuffer(nativeArguments_.encodedLength, commands) : nil;
            if (!arguments) {
                if (!batching_) endPass(encoder, commands);
                return fail("native texture arguments");
            }
            lastNative_.arguments = arguments; lastNative_.enabled = enabled;
            for (unsigned k = 0; k < slotsMax; ++k) {
                lastNative_.images[k] = images[k]; lastNative_.samplers[k] = samplers[k];
                lastNative_.descriptors[k] = descriptors[k]; lastNative_.samplerWords[k] = samplerWords[k];
            }
            if (nativeBindings_.size() < nativeBindingsMax) { nativeBindingLast_ = nativeBindings_.size(); nativeBindings_.push_back(lastNative_); }
            else { nativeBindingLast_ = nativeBindingNext_; nativeBindings_[nativeBindingNext_] = lastNative_; nativeBindingNext_ = (nativeBindingNext_ + 1) % nativeBindingsMax; }
            [nativeArguments_ setArgumentBuffer:arguments offset:0];
            *static_cast<std::uint32_t*>([nativeArguments_ constantDataAtIndex:1]) = enabled;
            static const NSUInteger fields[slotsMax] = {0, 4, 7, 16, 21, 26, 31, 36}, samplerFields[slotsMax] = {10, 11, 12, 19, 24, 29, 34, 39},
                                    wordFields[slotsMax] = {13, 14, 15, 20, 25, 30, 35, 40};
            // The slots in use only: the programs read a slot's texture, sampler
            // and words only where `enabled` has its bits (gcn_native_match),
            // so the rest of the buffer may hold anything. Eight slots of five
            // calls each were most of the arguments' cost for one texture.
            for (unsigned k = 0; k < found; ++k) {
                const NSUInteger at = fields[k], low = k ? at + 1 : 2;
                [nativeArguments_ setTexture:images[k] atIndex:at];
                [nativeArguments_ setSamplerState:samplers[k] atIndex:samplerFields[k]];
                std::memcpy([nativeArguments_ constantDataAtIndex:wordFields[k]], samplerWords[k].data(), 16);
                std::memcpy([nativeArguments_ constantDataAtIndex:low], descriptors[k].data(), 16);
                std::memcpy([nativeArguments_ constantDataAtIndex:low + 1], descriptors[k].data() + 4, 16);
                use(images[k]);
            }
            if (enabled & (1u << 24))
                for (unsigned k = 0; k < 4; ++k) std::memcpy([nativeArguments_ constantDataAtIndex:41 + k], guestWords.data() + 4 * k, 16);
            [encoder setVertexBuffer:arguments offset:0 atIndex:3];
            if (pixel) [encoder setFragmentBuffer:arguments offset:0 atIndex:3];
            if (found) ++nativeDraws;
            nativeViews += found;
        }
    }
    // Always bound for a program that declares it, even empty: the compiler
    // may read a buffer argument before the test that guards it.
    if (siteTableBound) {
        const std::size_t length = siteTable_.size() * sizeof(std::uint32_t);
        if (length <= 4096) [encoder setFragmentBytes:siteTable_.data() length:length atIndex:4];
        else if (id<MTLBuffer> siteBuffer = uploadBuffer(length, commands)) {
            std::memcpy(siteBuffer.contents, siteTable_.data(), length);
            [encoder setFragmentBuffer:siteBuffer offset:0 atIndex:4];
        } else {
            if (!batching_) endPass(encoder, commands);
            return fail("scalar value table");
        }
    }
    const std::size_t bytes = d.indices.size() * sizeof(std::uint32_t);
    id<MTLBuffer> indexBuffer = nil;
    NSUInteger indexOffset = 0;
    if (indexed) {
        // The command buffer's index arena, filled in turn (a buffer per draw
        // cost more than its indices).
        if (commands != indexOwner_ || !indexArena_ || indexUsed_ + bytes > indexArena_.length) {
            indexArena_ = indexBufferFor(bytes, commands);
            indexUsed_ = 0; indexOwner_ = commands;
        }
        if (!indexArena_) {
            if (!batching_) endPass(encoder, commands);
            return fail("index buffer");
        }
        std::memcpy(static_cast<std::uint8_t*>(indexArena_.contents) + indexUsed_, d.indices.data(), bytes);
        indexBuffer = indexArena_; indexOffset = indexUsed_;
        indexUsed_ += (bytes + 15) & ~std::size_t(15);
        [encoder setVertexBuffer:indexBuffer offset:indexOffset atIndex:2]; // declared by the vertex function, unread
    } else if (bytes <= 4096) [encoder setVertexBytes:d.indices.data() length:bytes atIndex:2];
    else {
        id<MTLBuffer> indices = uploadBuffer(bytes, commands);
        if (!indices) {
            if (!batching_) endPass(encoder, commands);
            return fail("index buffer");
        }
        std::memcpy(indices.contents, d.indices.data(), bytes);
        [encoder setVertexBuffer:indices offset:0 atIndex:2];
    }
    const NSUInteger count = d.primitive == 0x11 ? NSUInteger(d.indices.size() / 3 * 6) : NSUInteger(d.indices.size());
    const bool counted = batching_ && visibility_ && visibilityCount_ < 64;
    ++drawsInPass_;
    if (counted) [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8 * visibilityCount_++];
    const MTLPrimitiveType topology = d.primitive == 6 ? MTLPrimitiveTypeTriangleStrip : d.primitive == 2 ? MTLPrimitiveTypeLine :
                                      d.primitive == 1 ? MTLPrimitiveTypePoint : MTLPrimitiveTypeTriangle;
    if (indexed && count)
        [encoder drawIndexedPrimitives:topology indexCount:count indexType:MTLIndexTypeUInt32 indexBuffer:indexBuffer
                     indexBufferOffset:indexOffset instanceCount:std::max<NSUInteger>(1, d.instances)];
    else if (count)
        [encoder drawPrimitives:topology vertexStart:0 vertexCount:count instanceCount:std::max<NSUInteger>(1, d.instances)];
    if (counted) [encoder setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    if (!batching_) endPass(encoder, commands);
    traceExit.drawn = true;
    // MAXPS4_TRACE_DEPTH : après chaque dessin sur ce tampon, la profondeur et le stencil
    // de quelques pixels (centre, quarts), lus sur le GPU à la fin du lot.
    if (traceDepth && d.depthTarget == traceDepth && depth && depth->texture) {
        if (encoder_) { endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil; }
        id<MTLTexture> probed = depth->texture;
        static unsigned traced = 0;
        const unsigned number = ++traced;
        constexpr unsigned points = 5;
        id<MTLBuffer> readings = [device_ newBufferWithLength:points * 8 options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> blit = readings ? [commands blitCommandEncoder] : nil;
        if (blit) {
            const NSUInteger w = probed.width, h = probed.height;
            const NSUInteger xs[points] = {w / 2, w / 4, 3 * w / 4, w / 4, 3 * w / 4}, ys[points] = {h / 2, h / 4, h / 4, 3 * h / 4, 3 * h / 4};
            for (unsigned k = 0; k < points; ++k) {
                [blit copyFromTexture:probed sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(xs[k], ys[k], 0) sourceSize:MTLSizeMake(1, 1, 1)
                             toBuffer:readings destinationOffset:8 * k destinationBytesPerRow:4 destinationBytesPerImage:4
                              options:MTLBlitOptionDepthFromDepthStencil];
                [blit copyFromTexture:probed sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(xs[k], ys[k], 0) sourceSize:MTLSizeMake(1, 1, 1)
                             toBuffer:readings destinationOffset:8 * k + 4 destinationBytesPerRow:1 destinationBytesPerImage:1
                              options:MTLBlitOptionStencilFromDepthStencil];
            }
            [blit endEncoding];
            const unsigned long long ps = d.ps;
            [commands addCompletedHandler:^(id<MTLCommandBuffer>) {
                const auto* bytes = static_cast<const std::uint8_t*>(readings.contents);
                std::string line;
                char text[48];
                for (unsigned k = 0; k < points; ++k) {
                    float z; std::memcpy(&z, bytes + 8 * k, 4);
                    std::snprintf(text, sizeof text, " (%.4f s%u)", z, bytes[8 * k + 4]);
                    line += text;
                }
                std::fprintf(stderr, "[trace-stencil] %u PS 0x%llx :%s\n", number, ps, line.c_str());
            }];
        }
    }
    // The GPU's own result: a flipped buffer's centre pixel right after each
    // draw into it. The pass ends here (the next draw reopens it, loading what
    // is there) and a blit copies the pixel to a ring the report reads.
    if (displayProbes && probeFrame_ && d.colour && shown_.count(d.target) && target.texture && commands) {
        float pos[4] = {0, 0, 0, 0}, colour[4] = {-1, -1, -1, -1};
        for (const auto& e : scanner_.vertexExports()) {
            float* into = e[0] == 12 ? pos : e[0] == 32 ? colour : nullptr;
            if (into) for (unsigned k = 0; k < 4; ++k) into[k] = gcn_detail::f32(e[1 + k]);
        }
        char line[200];
        std::snprintf(line, sizeof line, "\n  - 0x%llx apres PS 0x%llx (%zu sommets, blend 0x%x, pos %.3g %.3g, param0 %.3g %.3g %.3g %.3g) :",
                      (unsigned long long)d.target, (unsigned long long)d.ps, d.indices.size(), d.blend, pos[0], pos[1],
                      colour[0], colour[1], colour[2], colour[3]);
        // A screen pass can sample another colour target. Read the bound
        // texture in the same blit as the output, before later draws change it.
        id<MTLTexture> input = nil;
        std::uint64_t inputAddress = 0;
        if (native_ && count >= 3 && count <= 6 && !d.depthTarget && nativeBound_ == 1) {
            const auto& t = lastNative_.descriptors[0];
            const std::uint64_t base = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
            const auto source = targets_.find(base);
            if (source != targets_.end() && source->second.texture == lastNative_.images[0] &&
                source->second.texture != target.texture && bytesPerPixel(source->second.texture.pixelFormat) == 4) {
                input = source->second.texture;
                inputAddress = base;
            }
        }
        probe(target.texture, d.target, line, commands, input, inputAddress);
    }
    if (details_ && batchDraws.size() < 20000) {
        const std::size_t entryStart = batchDraws.size();
        char text[256];
        std::snprintf(text, sizeof text, "\n  - cible 0x%llx %ux%u (swap %u, masque 0x%x, blend 0x%x), %zu sommets, ciseaux %u,%u-%u,%u, PS 0x%llx",
                      (unsigned long long)d.target, d.pitch, d.height, d.swap, d.mask, d.blend, d.indices.size(),
                      d.scissor[0], d.scissor[1], d.scissor[2], d.scissor[3], (unsigned long long)d.ps);
        batchDraws += text;
        // The first vertex as the interpreter computes it (position, parameters).
        if (!scanner_.vertexError().empty()) batchDraws += ", VS interpreté : " + scanner_.vertexError();
        for (const auto& e : scanner_.vertexExports()) {
            if (e[0] != 12 && !(e[0] >= 32 && e[0] < 36)) continue;
            std::snprintf(text, sizeof text, ", %s%u (%g %g %g %g)", e[0] == 12 ? "pos" : "param", e[0] == 12 ? 0u : e[0] - 32,
                          gcn_detail::f32(e[1]), gcn_detail::f32(e[2]), gcn_detail::f32(e[3]), gcn_detail::f32(e[4]));
            batchDraws += text;
        }
        std::snprintf(text, sizeof text, ", primitive %u, viewport %g %g %g %g %g %g, vte 0x%x", d.primitive, d.viewport[0], d.viewport[1],
                      d.viewport[2], d.viewport[3], d.viewport[4], d.viewport[5], d.vte);
        batchDraws += text;
        std::snprintf(text, sizeof text, ", entrees PS 0x%x (attr0 0x%x, attr1 0x%x)", d.psInputAddr, d.inputCntl[0], d.inputCntl[1]);
        batchDraws += text;
        if (d.colour) {
            std::string line;
            std::snprintf(text, sizeof text, "\n  - dessin PS 0x%llx, %zu sommets, primitive %u, masque 0x%x, blend 0x%x, format %u/%u, profondeur %s%s",
                          (unsigned long long)d.ps, d.indices.size(), d.primitive, d.mask, d.blend, d.format, d.number,
                          d.depthTarget ? (d.depthTest ? "testée" : "effacée") : "aucune", scanner_.pixelError().empty() ? "" : ", PS interprété : ");
            line = text + (scanner_.pixelError().empty() ? std::string() : scanner_.pixelError());
            std::snprintf(text, sizeof text, ", natives %u sur %zu", nativeBound_, scanner_.images().size());
            line += text;
            // The first vertex as interpreted: position and parameters 0-1
            // (a fade quad's colour and alpha).
            float pos[4] = {0, 0, 0, 0}, colour[4] = {-1, -1, -1, -1};
            for (const auto& e : scanner_.vertexExports()) {
                if (e[0] != 12 && e[0] != 32 && e[0] != 33) continue;
                std::snprintf(text, sizeof text, ", %s (%g %g %g %g)", e[0] == 12 ? "pos" : e[0] == 32 ? "param0" : "param1",
                              gcn_detail::f32(e[1]), gcn_detail::f32(e[2]), gcn_detail::f32(e[3]), gcn_detail::f32(e[4]));
                line += text;
                float* into = e[0] == 12 ? pos : e[0] == 32 ? colour : nullptr;
                if (into) for (unsigned k = 0; k < 4; ++k) into[k] = gcn_detail::f32(e[1 + k]);
            }
            // Full-screen quads over time: a fade's colour and alpha, to see
            // whether it moves on or stays put.
            if (d.indices.size() == 6 && pos[0] <= -0.99f && pos[1] <= -0.99f) {
                const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
                auto& last = fadeLast_[d.ps];
                bool moved = now - last.first > 10;
                for (unsigned k = 0; k < 4; ++k) moved |= std::fabs(colour[k] - last.second[k]) > 0.02f;
                if (moved) {
                    last.first = now;
                    for (unsigned k = 0; k < 4; ++k) last.second[k] = colour[k];
                    std::snprintf(text, sizeof text, "\n  - %.1f s : PS 0x%llx dans 0x%llx, param0 (%.3g %.3g %.3g %.3g), blend 0x%x", now,
                                  (unsigned long long)d.ps, (unsigned long long)d.target, colour[0], colour[1], colour[2], colour[3], d.blend);
                    std::string fade = text;
                    // The pixel program's widest scalar load (its constants): a
                    // pass whose constants read as zero writes NaN or black.
                    const PM4ScalarLoad* widest = nullptr;
                    for (const auto& load : scanner_.scalarLoads()) if (!widest || load.count > widest->count) widest = &load;
                    if (widest && widest->count >= 4) {
                        std::snprintf(text, sizeof text, ", constantes 0x%llx :", (unsigned long long)widest->address);
                        fade += text;
                        for (unsigned k = 0; k < std::min(8u, widest->count); ++k) {
                            std::snprintf(text, sizeof text, " %.4g", gcn_detail::f32(widest->words[k]));
                            fade += text;
                        }
                    }
                    fades.push_back(fade);
                    if (fades.size() > 24) fades.pop_front();
                }
            }
            unsigned shown = 0;
            for (const auto& t : scanner_.images()) {
                if (shown++ == 4) break;
                const std::uint64_t base = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
                const unsigned dfmt = (t[1] >> 20) & 63, tiling = (t[3] >> 20) & 31;
                const unsigned w = (t[2] & 0x3fff) + 1, h = ((t[2] >> 14) & 0x3fff) + 1, pitch = ((t[4] >> 13) & 0x3fff) + 1;
                std::snprintf(text, sizeof text, ", texture dfmt %u nfmt %u %ux%u tuilage %u 0x%llx%s", dfmt, (t[1] >> 26) & 15,
                              w, h, tiling, (unsigned long long)base, targets_.count(base) ? " (rendue GPU)" : "");
                line += text;
                // Its memory at the centre, and the mean of 256 samples, for linear 8 and 8_8_8_8
                // textures the GPU did not render (a video plane, a fade's white texel).
                const unsigned bpp = dfmt == 1 ? 1 : dfmt == 10 ? 4 : 0;
                if (bpp && (tiling == 8 || (w == 1 && h == 1)) && !targets_.count(base)) {
                    std::uint8_t px[4] = {};
                    const std::uint64_t centre = base + (std::uint64_t(h / 2) * pitch + w / 2) * bpp;
                    if (code_.read(centre, px, bpp)) {
                        unsigned sum = 0, read = 0;
                        for (unsigned k = 0; k < 256; ++k) {
                            std::uint8_t b = 0;
                            const std::uint64_t at = base + (std::uint64_t(h) * k / 256 * pitch + std::uint64_t(w) * (k * 37 % 256) / 256) * bpp;
                            if (code_.read(at, &b, 1)) { sum += b; ++read; }
                        }
                        std::snprintf(text, sizeof text, " (memoire : centre %u %u %u %u, moyenne %u)", px[0], px[1], px[2], px[3],
                                      read ? sum / read : 0);
                        line += text;
                    } else line += " (memoire illisible)";
                }
            }
            noteInto(d.target, std::move(line));
        }
        listProgram("VS", d.vs, d.vsUser, d.vsUserCount);
        if (d.vsUserCount >= 2) listProgram("Fetch", std::uint64_t(d.vsUser[0]) | std::uint64_t(d.vsUser[1]) << 32, d.vsUser, 0);
        listProgram("PS", d.ps, d.psUser, d.psUserCount, listed_.size() < 20); // every pixel program of the batch (menus)
        if (native_) {
            unsigned shown = 0;
            // A pixel lane that stopped before its image instructions names no texture: say why.
            if (!scanner_.pixelError().empty()) batchDraws += ", PS interprété : " + scanner_.pixelError();
            std::snprintf(text, sizeof text, ", natives %u dont %u filtrees sur %zu", nativeBound_, nativeFiltered_, scanner_.images().size());
            batchDraws += text;
            for (const auto& t : scanner_.images()) {
                if (shown++ == 4) break;
                const std::uint64_t base = (std::uint64_t(t[0]) | std::uint64_t(t[1] & 0x3f) << 32) << 8;
                std::snprintf(text, sizeof text, ", texture dfmt %u nfmt %u %ux%u tuilage %u 0x%llx%s", (t[1] >> 20) & 63, (t[1] >> 26) & 15,
                              (t[2] & 0x3fff) + 1, ((t[2] >> 14) & 0x3fff) + 1, (t[3] >> 20) & 31, (unsigned long long)base,
                              targets_.count(base) ? " (rendue GPU)" : "");
                batchDraws += text;
                // A texture the CPU writes (Mortal Kombat Trilogy's PS1 frame):
                // whether its memory holds anything but black, from 1024
                // pixels spread over it (tiling only reorders them).
                if (!targets_.count(base) && ((t[1] >> 20) & 63) == 10) {
                    const std::uint64_t pixels = std::uint64_t((t[2] & 0x3fff) + 1) * (((t[2] >> 14) & 0x3fff) + 1);
                    unsigned lit = 0, read = 0;
                    for (unsigned k = 0; k < 1024; ++k) {
                        std::uint8_t px[4];
                        if (!code_.read(base + 4 * (pixels * k / 1024), px, 4)) continue;
                        ++read;
                        lit += (px[0] | px[1] | px[2]) != 0;
                    }
                    std::snprintf(text, sizeof text, " (memoire : %u/%u pixels non noirs)", lit, read);
                    batchDraws += text;
                }
            }
        }
        // The same target and programs as the entry before it: counted there.
        BatchRun& run = batchRun_;
        if (run.serial == batchSerial_ && run.target == d.target && run.vs == d.vs && run.ps == d.ps && entryStart >= run.suffix) {
            batchDraws.resize(entryStart - run.suffix);
            ++run.repeats;
            std::snprintf(text, sizeof text, " (x%u, mêmes cible et programmes)", run.repeats + 1);
            run.suffix = std::strlen(text);
            batchDraws += text;
        } else run = {batchSerial_, d.target, d.vs, d.ps, 0, 0};
    }
    return true;
}

id<MTLTexture> PM4MetalRenderer::target(std::uint64_t address) const {
    const auto found = targets_.find(address);
    return found == targets_.end() ? nil : found->second.texture;
}

// MAXPS4_RENDER_SCALE (0.5 to 1) when the bridge leaves renderScale at 1.
static float environmentRenderScale() {
    static const float scale = [] {
        const char* v = std::getenv("MAXPS4_RENDER_SCALE");
        const float f = v ? float(std::strtod(v, nullptr)) : 1.0f;
        return f >= 0.5f && f < 1.0f ? f : 1.0f;
    }();
    return scale;
}

bool PM4MetalRenderer::scaledSize(unsigned w, unsigned h, NSUInteger& sw, NSUInteger& sh) const {
    sw = w; sh = h;
    const float scale = renderScale < 0.999f ? std::max(renderScale, 0.5f) : environmentRenderScale();
    // The full-screen passes only: shadow maps, half-size and small targets
    // keep their size (their pixels are few, their texel positions matter).
    if (scale >= 0.999f || w < 1280 || h < 640) return false;
    sw = std::max<NSUInteger>(1, NSUInteger(std::lround(double(w) * scale)));
    sh = std::max<NSUInteger>(1, NSUInteger(std::lround(double(h) * scale)));
    return true;
}

void PM4MetalRenderer::noteGuestSize(id<MTLTexture> texture, unsigned w, unsigned h) {
    if (!texture) return;
    if (texture.width == w && texture.height == h) { guestSizes_.erase((__bridge const void*)texture); return; }
    if (guestSizes_.size() > 4096) guestSizes_.clear(); // stale entries of released textures
    guestSizes_[(__bridge const void*)texture] = {w, h, texture.width, texture.height};
}

std::pair<unsigned, unsigned> PM4MetalRenderer::guestSize(id<MTLTexture> texture) const {
    if (!texture) return {0, 0};
    const auto found = guestSizes_.find((__bridge const void*)texture);
    if (found != guestSizes_.end() && found->second.tw == texture.width && found->second.th == texture.height)
        return {found->second.gw, found->second.gh};
    return {unsigned(texture.width), unsigned(texture.height)};
}

id<MTLTexture> PM4MetalRenderer::fullSizeTexture(MTLPixelFormat format, unsigned w, unsigned h) {
    MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModePrivate;
    return [device_ newTextureWithDescriptor:descriptor];
}

bool PM4MetalRenderer::resample(id<MTLTexture> from, id<MTLTexture> to, id<MTLCommandBuffer> commands) {
    auto depthFormat = [](MTLPixelFormat f) {
        return f == MTLPixelFormatDepth32Float || f == MTLPixelFormatDepth16Unorm || f == MTLPixelFormatDepth32Float_Stencil8 || f == MTLPixelFormatStencil8;
    };
    if (!from || !to || !commands || integerFormat(to.pixelFormat) || integerFormat(from.pixelFormat) || depthFormat(to.pixelFormat) ||
        depthFormat(from.pixelFormat)) { ++resampleRefused; return false; }
    __strong id<MTLRenderPipelineState>& state = resamplePipelines_[to.pixelFormat];
    if (!state) {
        static const char* const text = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct ResampleVertex { float4 position [[position]]; float2 uv; };
vertex ResampleVertex resample_vertex(uint id [[vertex_id]]) {
    const float2 corner = float2(float((id << 1) & 2u), float(id & 2u));
    ResampleVertex out; out.position = float4(corner * 2.0f - 1.0f, 0.0f, 1.0f); out.uv = float2(corner.x, 1.0f - corner.y); return out;
}
fragment float4 resample_fragment(ResampleVertex in [[stage_in]], texture2d<float> image [[texture(0)]]) {
    constexpr sampler linear(filter::linear, address::clamp_to_edge);
    return image.sample(linear, in.uv);
}
)MSL";
        NSError* error = nil;
        id<MTLLibrary> library = [device_ newLibraryWithSource:[NSString stringWithUTF8String:text] options:nil error:&error];
        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [library newFunctionWithName:@"resample_vertex"];
        descriptor.fragmentFunction = [library newFunctionWithName:@"resample_fragment"];
        descriptor.colorAttachments[0].pixelFormat = to.pixelFormat;
        state = library ? [device_ newRenderPipelineStateWithDescriptor:descriptor error:&error] : nil;
        if (!state) { ++resampleRefused; return false; }
    }
    if (encoder_) { ++passEnds[15]; endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil; }
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = to;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) { ++resampleRefused; return false; }
    [encoder setRenderPipelineState:state];
    [encoder setFragmentTexture:from atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    ++resamples;
    return true;
}

// A target rendered smaller back at the game's size (a kernel or a partial fill
// uses its memory layout). A fresh one needs no copy.
bool PM4MetalRenderer::unscale(Target& target, id<MTLCommandBuffer> commands) {
    if (!target.scaled()) return true;
    id<MTLTexture> full = fullSizeTexture(target.texture.pixelFormat, target.gw, target.gh);
    if (!full || (!target.fresh && !resample(target.texture, full, commands))) return false;
    target.texture = full;
    ++unscaled;
    return true;
}

// CB_COLOR0_CLEAR_WORD0/1 hold one pixel in the target's format: its value
// as Metal's clear colour (formats without a decoding clear to zero).
MTLClearColor PM4MetalRenderer::fastClearColour(unsigned format, unsigned number, const std::uint32_t words[2]) {
    auto half = [](std::uint32_t h) -> double {
        const int e = int((h >> 10) & 31); const double m = double(h & 1023), s = (h & 0x8000) ? -1 : 1;
        if (e == 0) return s * m * std::ldexp(1.0, -24);
        if (e == 31) return 0; // inf or NaN: a clear never wants either
        return s * (1 + m / 1024) * std::ldexp(1.0, e - 15);
    };
    auto small = [](std::uint32_t bits, int mantissa) -> double { // unsigned 11- or 10-bit float
        const int e = int(bits >> mantissa); const double m = double(bits & ((1u << mantissa) - 1));
        if (e == 0) return m * std::ldexp(1.0, -14 - mantissa);
        if (e == 31) return 0;
        return (1 + m / double(1u << mantissa)) * std::ldexp(1.0, e - 15);
    };
    auto unorm = [](std::uint32_t v, unsigned bits) { return double(v) / double((1u << bits) - 1); };
    auto snorm8 = [](std::uint32_t v) { return std::max(-1.0, double(std::int8_t(v)) / 127); };
    const std::uint32_t w0 = words[0], w1 = words[1];
    switch (format) {
    case 0xa:
        if (number == 1) return MTLClearColorMake(snorm8(w0), snorm8(w0 >> 8), snorm8(w0 >> 16), snorm8(w0 >> 24));
        return MTLClearColorMake(unorm(w0 & 255, 8), unorm((w0 >> 8) & 255, 8), unorm((w0 >> 16) & 255, 8), unorm(w0 >> 24, 8));
    case 0xc:
        if (number == 7) return MTLClearColorMake(half(w0 & 0xffff), half(w0 >> 16), half(w1 & 0xffff), half(w1 >> 16));
        return MTLClearColorMake(unorm(w0 & 0xffff, 16), unorm(w0 >> 16, 16), unorm(w1 & 0xffff, 16), unorm(w1 >> 16, 16));
    case 0x5:
        if (number == 7) return MTLClearColorMake(half(w0 & 0xffff), half(w0 >> 16), 0, 1);
        return MTLClearColorMake(unorm(w0 & 0xffff, 16), unorm(w0 >> 16, 16), 0, 1);
    case 0x2: return MTLClearColorMake(number == 7 ? half(w0 & 0xffff) : unorm(w0 & 0xffff, 16), 0, 0, 1);
    case 0x4: { float v; std::memcpy(&v, &w0, 4); return MTLClearColorMake(std::isfinite(v) ? v : 0, 0, 0, 1); }
    case 0x6: return MTLClearColorMake(small(w0 & 0x7ff, 6), small((w0 >> 11) & 0x7ff, 6), small(w0 >> 22, 5), 1);
    case 0x9: return MTLClearColorMake(unorm(w0 & 1023, 10), unorm((w0 >> 10) & 1023, 10), unorm((w0 >> 20) & 1023, 10), unorm(w0 >> 30, 2));
    case 0x3: return MTLClearColorMake(unorm(w0 & 255, 8), unorm((w0 >> 8) & 255, 8), 0, 1);
    case 0x1: return MTLClearColorMake(unorm(w0 & 255, 8), 0, 0, 1);
    default: return MTLClearColorMake(0, 0, 0, 0);
    }
}

MTLPixelFormat PM4MetalRenderer::targetFormat(unsigned format, unsigned number, unsigned swap) {
    if (format == 0xa && swap == 1) // 8_8_8_8 with COMP_SWAP ALT: BGRA in memory.
        return number == 0 ? MTLPixelFormatBGRA8Unorm : number == 6 ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatInvalid;
    if (format == 0x9 && swap == 1) // 2_10_10_10 with COMP_SWAP ALT: B in the low 10 bits (G-buffer normals).
        return number == 0 ? MTLPixelFormatBGR10A2Unorm : MTLPixelFormatInvalid;
    if (swap != 0) return MTLPixelFormatInvalid;
    // Integer targets (NUMBER_TYPE 4 uint, 5 sint): the program's raw bits.
    if (number == 4 || number == 5) {
        const bool u = number == 4;
        switch (format) {
        case 0x1: return u ? MTLPixelFormatR8Uint : MTLPixelFormatR8Sint;
        case 0x2: return u ? MTLPixelFormatR16Uint : MTLPixelFormatR16Sint;
        case 0x3: return u ? MTLPixelFormatRG8Uint : MTLPixelFormatRG8Sint;
        case 0x4: return u ? MTLPixelFormatR32Uint : MTLPixelFormatR32Sint;
        case 0x5: return u ? MTLPixelFormatRG16Uint : MTLPixelFormatRG16Sint;
        case 0xa: return u ? MTLPixelFormatRGBA8Uint : MTLPixelFormatRGBA8Sint;
        case 0xb: return u ? MTLPixelFormatRG32Uint : MTLPixelFormatRG32Sint;
        case 0xc: return u ? MTLPixelFormatRGBA16Uint : MTLPixelFormatRGBA16Sint;
        case 0xe: return u ? MTLPixelFormatRGBA32Uint : MTLPixelFormatRGBA32Sint;
        default: return MTLPixelFormatInvalid;
        }
    }
    switch (format) {
    case 0xa: return number == 0 ? MTLPixelFormatRGBA8Unorm : number == 1 ? MTLPixelFormatRGBA8Snorm :
                     number == 6 ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatInvalid;
    case 0xc: return number == 7 ? MTLPixelFormatRGBA16Float : number == 0 ? MTLPixelFormatRGBA16Unorm :
                     number == 1 ? MTLPixelFormatRGBA16Snorm : MTLPixelFormatInvalid;
    case 0x5: return number == 7 ? MTLPixelFormatRG16Float : number == 0 ? MTLPixelFormatRG16Unorm :
                     number == 1 ? MTLPixelFormatRG16Snorm : MTLPixelFormatInvalid;
    case 0x2: return number == 7 ? MTLPixelFormatR16Float : number == 0 ? MTLPixelFormatR16Unorm :
                     number == 1 ? MTLPixelFormatR16Snorm : MTLPixelFormatInvalid;
    case 0x4: return number == 7 ? MTLPixelFormatR32Float : MTLPixelFormatInvalid;
    case 0xb: return number == 7 ? MTLPixelFormatRG32Float : MTLPixelFormatInvalid;
    case 0xe: return number == 7 ? MTLPixelFormatRGBA32Float : MTLPixelFormatInvalid;
    case 0x9: return number == 0 ? MTLPixelFormatRGB10A2Unorm : MTLPixelFormatInvalid;  // R in the low 10 bits
    case 0x6: return number == 7 ? MTLPixelFormatRG11B10Float : MTLPixelFormatInvalid;  // R in the low 11 bits
    case 0x3: return number == 0 ? MTLPixelFormatRG8Unorm : number == 1 ? MTLPixelFormatRG8Snorm : MTLPixelFormatInvalid;
    case 0x1: return number == 0 ? MTLPixelFormatR8Unorm : number == 1 ? MTLPixelFormatR8Snorm : MTLPixelFormatInvalid;
    default: return MTLPixelFormatInvalid;
    }
}

int PM4MetalRenderer::integerFormat(MTLPixelFormat format) {
    switch (format) {
    case MTLPixelFormatR8Uint: case MTLPixelFormatR16Uint: case MTLPixelFormatRG8Uint: case MTLPixelFormatR32Uint:
    case MTLPixelFormatRG16Uint: case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRG32Uint: case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatRGBA32Uint: return 1;
    case MTLPixelFormatR8Sint: case MTLPixelFormatR16Sint: case MTLPixelFormatRG8Sint: case MTLPixelFormatR32Sint:
    case MTLPixelFormatRG16Sint: case MTLPixelFormatRGBA8Sint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatRGBA32Sint: return 2;
    default: return 0;
    }
}

unsigned PM4MetalRenderer::bytesPerPixel(MTLPixelFormat format) {
    switch (format) {
    case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint: return 1;
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Snorm: case MTLPixelFormatR16Float:
    case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint:
    case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint: return 2;
    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Snorm:
    case MTLPixelFormatRG32Float: case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint:
    case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRGBA16Sint: return 8;
    case MTLPixelFormatRGBA32Float: case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: return 16;
    case MTLPixelFormatInvalid: return 0;
    default: return 4; // 8_8_8_8 in any order or number, RG16, R32, RGB10A2, RG11B10.
    }
}

void PM4MetalRenderer::noteInto(std::uint64_t address, std::string line) {
    if (!into_.count(address) && into_.size() >= 32) into_.erase(into_.begin());
    auto& runs = into_[address];
    // A run is writes whose line starts alike up to the first comma (same pixel
    // program, same fill value): text drawn glyph by glyph then leaves room for
    // what drew the background before it.
    const auto key = [](const std::string& s) { return s.substr(0, s.find(',')); };
    if (!runs.empty() && key(runs.back().first) == key(line)) { ++runs.back().second; return; }
    runs.emplace_back(std::move(line), 1u);
    if (runs.size() > 10) runs.pop_front();
}

namespace {
constexpr unsigned probePixelBytes = 16;
constexpr unsigned probeStride = 2 * probePixelBytes;
}

void PM4MetalRenderer::probe(id<MTLTexture> texture, std::uint64_t address, std::string line, id<MTLCommandBuffer> commands,
                             id<MTLTexture> input, std::uint64_t inputAddress) {
    if (!probeRing_) {
        probeRing_ = [device_ newBufferWithLength:probeStride * probeSlots options:MTLResourceStorageModeShared];
        if (!probeRing_) return;
        std::memset(probeRing_.contents, 0xee, probeStride * probeSlots);
    }
    if (encoder_) { ++passEnds[11]; endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil; }
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    if (!blit) return;
    const unsigned slot = unsigned(probeNext_++ % probeSlots);
    const NSUInteger offset = probeStride * slot;
    std::memset(static_cast<std::uint8_t*>(probeRing_.contents) + offset, 0xee, probeStride);
    auto copyCentre = [&](id<MTLTexture> source, NSUInteger destination) {
        const auto bpp = bytesPerPixel(source.pixelFormat);
        [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(source.width / 2, source.height / 2, 0)
                   sourceSize:MTLSizeMake(1, 1, 1) toBuffer:probeRing_ destinationOffset:destination
       destinationBytesPerRow:bpp ? bpp : 4 destinationBytesPerImage:bpp ? bpp : 4];
    };
    if (input) copyCentre(input, offset + probePixelBytes);
    copyCentre(texture, offset);
    [blit endEncoding];
    probes_.push_back({slot, address, input ? inputAddress : 0, std::move(line)});
    if (probes_.size() > probeSlots - 8) probes_.pop_front();
}

std::string PM4MetalRenderer::gpuProbes() const {
    // Only the readings where a buffer's pixel changed (and its first one):
    // what turned it from one colour to another.
    std::deque<std::string> changes; // the last 60
    std::map<std::uint64_t, std::uint32_t> last;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::pair<std::uint32_t, std::uint32_t>> lastPaired;
    for (const auto& p : probes_) {
        const auto* b = static_cast<const std::uint8_t*>(probeRing_.contents) + probeStride * p.slot;
        std::uint32_t value;
        std::memcpy(&value, b, 4);
        if (value == 0xeeeeeeeeu) continue; // not run yet
        const auto found = last.find(p.address);
        const bool changed = found == last.end() || found->second != value;
        last[p.address] = value;
        if (p.inputAddress) {
            const auto* input = b + probePixelBytes;
            std::uint32_t inputValue;
            std::memcpy(&inputValue, input, 4);
            const auto key = std::make_pair(p.address, p.inputAddress);
            const auto pair = std::make_pair(value, inputValue);
            const auto previous = lastPaired.find(key);
            if (!changed && previous != lastPaired.end() && previous->second == pair) continue;
            lastPaired[key] = pair;
            char text[128];
            std::snprintf(text, sizeof text, " %u %u %u %u (entrée GPU 0x%llx : %u %u %u %u)",
                          b[0], b[1], b[2], b[3], (unsigned long long)p.inputAddress, input[0], input[1], input[2], input[3]);
            changes.push_back(p.line + text);
        } else if (changed) {
            char text[40];
            std::snprintf(text, sizeof text, " %u %u %u %u", b[0], b[1], b[2], b[3]);
            changes.push_back(p.line + text);
        }
        if (changes.size() > 60) changes.pop_front();
    }
    std::string out;
    for (const auto& change : changes) out += change;
    std::snprintf(text_, sizeof text_, "\n  (%zu lectures, les 60 derniers changements au plus)", probes_.size());
    return out + text_;
}

std::string PM4MetalRenderer::drawsInto(std::uint64_t address) const {
    const auto found = into_.find(address);
    if (found == into_.end()) return " aucun relevé";
    std::string out;
    for (const auto& [line, count] : found->second) {
        out += line;
        if (count > 1) out += " (x" + std::to_string(count) + ")";
    }
    return out;
}

id<MTLTexture> PM4MetalRenderer::depthTarget(std::uint64_t address) const {
    const auto found = depthTargets_.find(address);
    return found == depthTargets_.end() ? nil : found->second.texture;
}

std::string PM4MetalRenderer::depthReport() const {
    char text[512];
    std::snprintf(text, sizeof text, "\nProfondeur Metal : %u effacements sans programme · %u dessins avec profondeur, dont %u sans couleur · %u dessins entièrement cullés · %zu tampons, %u redimensionnés (%u sur une texture gardée) · stencil : %u dessins, %u états approchés · MRT : %u dessins · profondeur lue par les programmes : %u copies, %u lectures%s",
                  embeddedDepthDraws, depthDraws, depthOnlyDraws, culledDraws, depthTargets_.size(), depthResized, depthSparesTaken, stencilDraws, stencilApproximated, mrtDraws,
                  depthCopiesMade, depthReads, depthCopyBroken_ ? " (copie impossible)" : "");
    return text;
}

// ZFUNC/STENCILFUNC codes in order: never, less, equal, less or equal, greater, not equal, greater or equal, always.
static const MTLCompareFunction pm4CompareFunctions[8] = {
    MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual, MTLCompareFunctionLessEqual,
    MTLCompareFunctionGreater, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways};

id<MTLDepthStencilState> PM4MetalRenderer::depthState(unsigned function, bool write) {
    PM4Draw d;
    d.depthTest = true; d.depthFunc = function & 7; d.depthWrite = write;
    unsigned ref[2];
    return depthStencilState(d, ref);
}

// GCN stencil operation (DB_STENCIL_CONTROL): KEEP, ZERO, ONES, REPLACE_TEST,
// REPLACE_OP, ADD_CLAMP, SUB_CLAMP, INVERT, ADD_WRAP, SUB_WRAP, AND, OR, XOR,
// NAND, NOR, XNOR. Metal replaces with the reference and steps by one;
// `exact` turns false where the result can differ.
static MTLStencilOperation pm4StencilOperation(unsigned op, const PM4Draw::StencilFace& face, bool& exact) {
    switch (op) {
    case 0: return MTLStencilOperationKeep;
    case 1: return MTLStencilOperationZero;
    case 2: exact = exact && face.ref == 0xff; return MTLStencilOperationReplace;
    case 3: return MTLStencilOperationReplace;
    case 4: exact = exact && face.opValue == face.ref; return MTLStencilOperationReplace;
    case 5: exact = exact && face.opValue == 1; return MTLStencilOperationIncrementClamp;
    case 6: exact = exact && face.opValue == 1; return MTLStencilOperationDecrementClamp;
    case 7: return MTLStencilOperationInvert;
    case 8: exact = exact && face.opValue == 1; return MTLStencilOperationIncrementWrap;
    case 9: exact = exact && face.opValue == 1; return MTLStencilOperationDecrementWrap;
    default: exact = false; return MTLStencilOperationKeep;
    }
}

id<MTLDepthStencilState> PM4MetalRenderer::depthStencilState(const PM4Draw& d, unsigned ref[2]) {
    // A depth clear passes everywhere and writes; a stencil-only clear keeps depth.
    const bool depthTest = d.depthClear || d.depthTest;
    const unsigned function = d.depthClear ? 7 : d.depthTest ? d.depthFunc : 7;
    const bool write = d.depthClear || (d.depthTest && d.depthWrite);
    // A stencil clear replaces the stencil with DB_STENCIL_CLEAR wherever the draw covers.
    PM4Draw::StencilFace faces[2] = {d.stencil[0], d.stencil[1]};
    // MAXPS4_NO_STENCIL=1 (diagnostic) : le stencil ignoré, comme le GPU logiciel.
    static const bool noStencil = std::getenv("MAXPS4_NO_STENCIL") != nullptr;
    const bool stencil = !noStencil && (d.stencilTest || d.stencilClear);
    if (d.stencilClear) for (auto& face : faces) face = {7, 3, 3, 3, d.stencilClearValue, 0xff, 0xff, d.stencilClearValue};
    ref[0] = stencil ? faces[0].ref : 0; ref[1] = stencil ? faces[1].ref : 0;
    // The key packs both faces; an ONES operation also changes the reference.
    std::array<std::uint32_t, 5> key{(function & 7) | (write ? 8u : 0u) | (depthTest ? 16u : 0u) | (stencil ? 32u : 0u), 0, 0, 0, 0};
    if (stencil) for (unsigned k = 0; k < 2; ++k) {
        const auto& f = faces[k];
        key[1 + 2 * k] = f.func | f.fail << 4 | f.zpass << 8 | f.zfail << 12 | f.opValue << 16;
        key[2 + 2 * k] = f.mask | f.writeMask << 8 | f.ref << 16;
    }
    const auto found = depthStates_.find(key);
    if (found != depthStates_.end()) return found->second;
    MTLDepthStencilDescriptor* descriptor = [MTLDepthStencilDescriptor new];
    descriptor.depthCompareFunction = depthTest ? pm4CompareFunctions[function & 7] : MTLCompareFunctionAlways;
    descriptor.depthWriteEnabled = write;
    if (stencil) {
        bool exact = true;
        MTLStencilDescriptor* metal[2] = {[MTLStencilDescriptor new], [MTLStencilDescriptor new]};
        for (unsigned k = 0; k < 2; ++k) {
            const auto& f = faces[k];
            metal[k].stencilCompareFunction = pm4CompareFunctions[f.func & 7];
            metal[k].stencilFailureOperation = pm4StencilOperation(f.fail, f, exact);
            metal[k].depthStencilPassOperation = pm4StencilOperation(f.zpass, f, exact);
            metal[k].depthFailureOperation = pm4StencilOperation(f.zfail, f, exact);
            metal[k].readMask = f.mask;
            metal[k].writeMask = f.writeMask;
        }
        if (!exact) ++stencilApproximated;
        descriptor.frontFaceStencil = metal[0];
        descriptor.backFaceStencil = metal[1];
    }
    id<MTLDepthStencilState> state = [device_ newDepthStencilStateWithDescriptor:descriptor];
    depthStates_[key] = state;
    return state;
}

// The open pass's whole stencil set to `value` by a full-screen triangle that
// writes nothing else: as the clear on load the next pass would make, when
// every attachment has the depth buffer's size (else false, nothing done).
// An index arena of at least `bytes` for `commands`: one whose command buffer
// completed, else a new one. Apart from uploadBuffer's pool and counts.
id<MTLBuffer> PM4MetalRenderer::indexBufferFor(std::size_t bytes, id<MTLCommandBuffer> commands) {
    const std::size_t length = std::max<std::size_t>(bytes, 4u << 20);
    for (auto& held : indexPool_) {
        if (held.buffer.length < length || held.owner == commands) continue;
        const auto status = held.owner ? held.owner.status : MTLCommandBufferStatusCompleted;
        const bool abandoned = status == MTLCommandBufferStatusNotEnqueued;
        if (!abandoned && status != MTLCommandBufferStatusCompleted && status != MTLCommandBufferStatusError) continue;
        held.owner = commands;
        return held.buffer;
    }
    id<MTLBuffer> buffer = [device_ newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (buffer && indexPool_.size() < 16) indexPool_.push_back({buffer, commands});
    return buffer;
}

bool PM4MetalRenderer::clearStencilInPass(unsigned value) {
    if (!encoder_ || !depthAttachment_) return false;
    const NSUInteger width = depthAttachment_.width, height = depthAttachment_.height;
    MTLPixelFormat formats[8] = {};
    if (attachment_) {
        if (attachment_.width != width || attachment_.height != height) return false;
        formats[0] = attachment_.pixelFormat;
    }
    for (unsigned k = 0; k < 7; ++k) {
        if (!moreAttachments_[k]) continue;
        if (moreAttachments_[k].width != width || moreAttachments_[k].height != height) return false;
        formats[k + 1] = moreAttachments_[k].pixelFormat;
    }
    std::string key = std::to_string(unsigned(depthAttachment_.pixelFormat));
    for (const auto f : formats) key += ":" + std::to_string(unsigned(f));
    __strong id<MTLRenderPipelineState>& state = stencilClearPipelines_[key];
    if (!state) {
        if (!stencilClearLibrary_) {
            static const char* const text = R"MSL(
#include <metal_stdlib>
using namespace metal;
vertex float4 stencil_clear_vertex(uint id [[vertex_id]]) {
    const float2 corner = float2(float((id << 1) & 2u), float(id & 2u));
    return float4(corner * 2.0f - 1.0f, 0.0f, 1.0f);
}
)MSL";
            NSError* error = nil;
            stencilClearLibrary_ = [device_ newLibraryWithSource:[NSString stringWithUTF8String:text] options:nil error:&error];
            if (!stencilClearLibrary_) return false;
        }
        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [stencilClearLibrary_ newFunctionWithName:@"stencil_clear_vertex"];
        descriptor.depthAttachmentPixelFormat = depthAttachment_.pixelFormat;
        descriptor.stencilAttachmentPixelFormat = depthAttachment_.pixelFormat;
        for (unsigned k = 0; k < 8; ++k) {
            descriptor.colorAttachments[k].pixelFormat = formats[k];
            descriptor.colorAttachments[k].writeMask = MTLColorWriteMaskNone;
        }
        NSError* error = nil;
        state = [device_ newRenderPipelineStateWithDescriptor:descriptor error:&error];
        if (!state) { stencilClearPipelines_.erase(key); return false; }
    }
    if (!stencilClearState_) {
        MTLStencilDescriptor* stencil = [MTLStencilDescriptor new];
        stencil.stencilCompareFunction = MTLCompareFunctionAlways;
        stencil.stencilFailureOperation = stencil.depthFailureOperation = stencil.depthStencilPassOperation = MTLStencilOperationReplace;
        stencil.readMask = stencil.writeMask = 0xff;
        MTLDepthStencilDescriptor* descriptor = [MTLDepthStencilDescriptor new];
        descriptor.depthCompareFunction = MTLCompareFunctionAlways;
        descriptor.depthWriteEnabled = NO;
        descriptor.frontFaceStencil = stencil;
        descriptor.backFaceStencil = stencil;
        stencilClearState_ = [device_ newDepthStencilStateWithDescriptor:descriptor];
        if (!stencilClearState_) return false;
    }
    [encoder_ setRenderPipelineState:state];
    [encoder_ setDepthStencilState:stencilClearState_];
    [encoder_ setStencilReferenceValue:value & 0xff];
    [encoder_ setCullMode:MTLCullModeNone];
    [encoder_ setViewport:MTLViewport{0, 0, double(width), double(height), 0, 1}];
    [encoder_ setScissorRect:MTLScissorRect{0, 0, width, height}];
    [encoder_ drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    return true;
}

bool PM4MetalRenderer::copyDepth(std::uint64_t address, id<MTLCommandBuffer> commands) {
    const auto found = depthTargets_.find(address);
    if (found == depthTargets_.end() || !found->second.texture || found->second.fresh || depthCopyBroken_ || !commands) return false;
    id<MTLTexture> source = found->second.texture;
    const std::uint64_t version = depthVersion_[address];
    DepthCopy& copy = depthCopies_[address];
    if (copy.texture && copy.version == version && copy.texture.width == source.width && copy.texture.height == source.height) return true;
    if (!depthCopyPipeline_) {
        static const char* const source_text = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct DepthCopyVertex { float4 position [[position]]; };
vertex DepthCopyVertex depth_copy_vertex(uint id [[vertex_id]]) {
    const float2 corner = float2(float((id << 1) & 2u), float(id & 2u));
    DepthCopyVertex out; out.position = float4(corner * 2.0f - 1.0f, 0.0f, 1.0f); return out;
}
fragment float depth_copy_fragment(DepthCopyVertex in [[stage_in]], depth2d<float> depth [[texture(0)]]) {
    return depth.read(uint2(in.position.xy));
}
)MSL";
        NSError* error = nil;
        id<MTLLibrary> library = [device_ newLibraryWithSource:[NSString stringWithUTF8String:source_text] options:nil error:&error];
        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [library newFunctionWithName:@"depth_copy_vertex"];
        descriptor.fragmentFunction = [library newFunctionWithName:@"depth_copy_fragment"];
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
        depthCopyPipeline_ = library ? [device_ newRenderPipelineStateWithDescriptor:descriptor error:&error] : nil;
        if (!depthCopyPipeline_) { depthCopyBroken_ = true; return false; }
    }
    if (!copy.texture || copy.texture.width != source.width || copy.texture.height != source.height) {
        MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                              width:source.width height:source.height mipmapped:NO];
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        descriptor.storageMode = MTLStorageModePrivate;
        copy.texture = [device_ newTextureWithDescriptor:descriptor];
        if (!copy.texture) return false;
    }
    noteGuestSize(copy.texture, found->second.width(), found->second.height());
    if (encoder_) { ++passEnds[12]; endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil; }
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = copy.texture;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    // A clear still waiting for the depth buffer's next pass: the copy is that value.
    const auto cleared = depthClearTo_.find(address);
    pass.colorAttachments[0].loadAction = cleared != depthClearTo_.end() ? MTLLoadActionClear : MTLLoadActionDontCare;
    if (cleared != depthClearTo_.end()) pass.colorAttachments[0].clearColor = MTLClearColorMake(cleared->second, 0, 0, 1);
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return false;
    if (cleared == depthClearTo_.end()) {
        [encoder setRenderPipelineState:depthCopyPipeline_];
        [encoder setFragmentTexture:source atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [encoder endEncoding];
    copy.version = version;
    ++depthCopiesMade;
    return true;
}

bool PM4MetalRenderer::copyDepthPart(std::uint64_t address, unsigned width, unsigned height, id<MTLCommandBuffer> commands) {
    // The depth buffer holding `address`: 32-bit depth, rows of its width.
    for (auto& [base, depth] : depthTargets_) {
        if (!depth.texture || address <= base) continue;
        const std::uint64_t row = std::uint64_t(depth.width()) * 4, size = row * depth.height();
        if (address >= base + size) continue;
        if (depth.scaled()) return false; // its rows are not the game's
        const std::uint64_t top = (address - base) / row;
        if ((address - base) % row || width > depth.texture.width || top + height > depth.texture.height) return false;
        if (!copyDepth(base, commands)) return false;
        const DepthCopy& whole = depthCopies_[base];
        DepthPart& part = depthParts_[address];
        if (part.texture && part.version == whole.version && part.texture.width == width && part.texture.height == height) return true;
        if (!part.texture || part.texture.width != width || part.texture.height != height) {
            MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                                  width:width height:height mipmapped:NO];
            descriptor.usage = MTLTextureUsageShaderRead;
            descriptor.storageMode = MTLStorageModePrivate;
            part.texture = [device_ newTextureWithDescriptor:descriptor];
            if (!part.texture) return false;
        }
        if (encoder_) { ++passEnds[13]; endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil; }
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        if (!blit) return false;
        [blit copyFromTexture:whole.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, top, 0)
                   sourceSize:MTLSizeMake(width, height, 1) toTexture:part.texture destinationSlice:0 destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        part.version = whole.version;
        return true;
    }
    return false;
}

PM4MetalRenderer::Target* PM4MetalRenderer::depthTexture(const PM4Draw& d, id<MTLCommandBuffer> commands) {
    Target& depth = depthTargets_[d.depthTarget];
    NSUInteger width = d.pitch, height = d.height;
    const bool scaled = scaledSize(d.pitch, d.height, width, height);
    if (depth.texture && depth.texture.width == width && depth.texture.height == height) return &depth;
    // A draw without colour (a stencil mark, a depth pre-pass) has no target
    // to match: it keeps the texture as the colour draws sized it. Sized at
    // the buffer's 2048x1152 instead, each of Sleeping Dogs' light volumes
    // (clear, mark at 2048x1152, light at 1920x1088) swapped the texture
    // twice, the stencil marks were lost and the city's lights were rejected.
    if (!d.colour && depth.texture && !depth.fresh) return &depth;
    MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                          width:width height:height mipmapped:NO];
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; // read by copyDepth
    ++depthVersion_[d.depthTarget];
    descriptor.storageMode = MTLStorageModePrivate;
    // A depth buffer drawn with targets of two sizes in turn (CoD: 763 times
    // in a session) takes back its texture of that size instead of a new
    // one (10 MB at 1920x1088) each time; what it holds is copied in below.
    const auto sizeKey = std::make_tuple(d.depthTarget, std::uint64_t(width), std::uint64_t(height));
    id<MTLTexture> texture = nil;
    if (const auto spare = depthSpares_.find(sizeKey); spare != depthSpares_.end()) {
        texture = spare->second;
        depthSpares_.erase(spare);
        ++depthSparesTaken;
    } else texture = [device_ newTextureWithDescriptor:descriptor];
    if (!texture) { fail("depth texture"); return nullptr; }
    noteGuestSize(texture, d.pitch, d.height);
    const unsigned gw = scaled ? d.pitch : 0u, gh = scaled ? d.height : 0u;
    if (depth.texture) {
        depthSpares_[std::make_tuple(d.depthTarget, std::uint64_t(depth.texture.width), std::uint64_t(depth.texture.height))] = depth.texture;
        // At most two others per buffer, the smallest let go first.
        const auto first = std::make_tuple(d.depthTarget, std::uint64_t(0), std::uint64_t(0));
        unsigned others = 0;
        for (auto at = depthSpares_.lower_bound(first); at != depthSpares_.end() && std::get<0>(at->first) == d.depthTarget; ++at) ++others;
        while (others-- > 2) depthSpares_.erase(depthSpares_.lower_bound(first));
    }
    // Drawn with a target of another size (a depth pre-pass at the depth
    // buffer's size, then colour at the target's): keep what overlaps.
    if (depth.texture && !depth.fresh) {
        // Copied texel for texel: right only at the same scale.
        if (depth.scaled() != scaled) ++depthScaleMismatch;
        if (encoder_) { ++passEnds[14]; endPass(encoder_, commands_); encoder_ = nil; commands_ = nil; attachment_ = nil; depthAttachment_ = nil; }
        if (texture.width > depth.texture.width || texture.height > depth.texture.height) {
            // Pixels the copy does not reach start at the clear value.
            MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.depthAttachment.texture = texture;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = d.depthClearValue;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.stencilAttachment.texture = texture;
            pass.stencilAttachment.loadAction = MTLLoadActionClear;
            pass.stencilAttachment.clearStencil = d.stencilClearValue;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> clear = [commands renderCommandEncoderWithDescriptor:pass];
            if (!clear) { fail("depth clear encoder"); return nullptr; }
            [clear endEncoding];
        }
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        if (!blit) { fail("depth copy encoder"); return nullptr; }
        [blit copyFromTexture:depth.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(std::min(depth.texture.width, texture.width), std::min(depth.texture.height, texture.height), 1)
                    toTexture:texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        ++depthResized;
        depth = {texture, false, 0xa, gw, gh};
        return &depth;
    }
    depth = {texture, true, 0xa, gw, gh};
    return &depth;
}


// Archives from earlier launches are only read (lookups never race with
// additions); this launch's compiles go to a new archive of its own, touched
// on archiveQueue only and written to its own file. The newest 8 files are
// kept. A marker counts launches that did not reach their first write: after
// two in a row (a crash in the archive code?), the archive is left off.
void PM4MetalRenderer::AsyncPipelines::openArchive(id<MTLDevice> device) {
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (archiveOpened) return;
        archiveOpened = true;
        archiveDevice = device;
    }
    NSFileManager* files = [NSFileManager defaultManager];
    NSURL* folder = archiveFolder();
    // Left off: on the iPhone no lookup ever hit (0 found in 147 over 8
    // archives, 120 MB read at each launch), while each addition compiled the
    // pipeline a second time, behind the compile backlog. Its files are removed.
    if (!kUseBinaryArchive) {
        if (folder) [files removeItemAtURL:folder error:nil];
        std::lock_guard<std::mutex> lock(mutex);
        archiveState = "desactivee (aucune reussite sur l'iPhone, chaque ajout recompilait)";
        return;
    }
    std::string state;
    NSMutableArray<id<MTLBinaryArchive>>* found = [NSMutableArray array];
    id<MTLBinaryArchive> fresh = nil;
    NSURL* freshURL = nil;
    @try {
        if (!folder) { std::lock_guard<std::mutex> lock(mutex); archiveState = "pas de dossier Caches"; return; }
        [files createDirectoryAtURL:folder withIntermediateDirectories:YES attributes:nil error:nil];
        // Old single-file archive of the first version: dropped.
        [files removeItemAtURL:[[folder URLByDeletingLastPathComponent] URLByAppendingPathComponent:@"metal-pipelines.bin"] error:nil];
        NSURL* marker = [folder URLByAppendingPathComponent:@"unfinished"];
        const int unfinished = [[NSString stringWithContentsOfURL:marker encoding:NSUTF8StringEncoding error:nil] intValue];
        if (unfinished >= 2) {
            for (NSURL* url in [files contentsOfDirectoryAtURL:folder includingPropertiesForKeys:nil options:0 error:nil]) [files removeItemAtURL:url error:nil];
            std::lock_guard<std::mutex> lock(mutex);
            archiveState = "coupee (deux lancements arretes avant leur premiere ecriture), effacee";
            return;
        }
        [[NSString stringWithFormat:@"%d", unfinished + 1] writeToURL:marker atomically:YES encoding:NSUTF8StringEncoding error:nil];
        NSArray<NSURL*>* listed = [files contentsOfDirectoryAtURL:folder includingPropertiesForKeys:@[NSURLContentModificationDateKey, NSURLFileSizeKey]
                                                          options:0 error:nil];
        NSMutableArray<NSURL*>* archives = [NSMutableArray array];
        for (NSURL* url in listed) if ([url.pathExtension isEqualToString:@"bin"]) [archives addObject:url];
        [archives sortUsingComparator:^NSComparisonResult(NSURL* x, NSURL* y) {
            NSDate *dx = nil, *dy = nil;
            [x getResourceValue:&dx forKey:NSURLContentModificationDateKey error:nil];
            [y getResourceValue:&dy forKey:NSURLContentModificationDateKey error:nil];
            return [dy compare:dx ?: [NSDate distantPast]]; // newest first
        }];
        unsigned long long total = 0;
        for (NSUInteger k = 0; k < archives.count; ++k) {
            NSNumber* size = nil;
            [archives[k] getResourceValue:&size forKey:NSURLFileSizeKey error:nil];
            total += size.unsignedLongLongValue;
            if (k >= 8 || total > (1ull << 30)) { [files removeItemAtURL:archives[k] error:nil]; continue; }
            MTLBinaryArchiveDescriptor* descriptor = [MTLBinaryArchiveDescriptor new];
            descriptor.url = archives[k];
            NSError* error = nil;
            id<MTLBinaryArchive> archive = [device newBinaryArchiveWithDescriptor:descriptor error:&error];
            if (archive) [found addObject:archive]; else [files removeItemAtURL:archives[k] error:nil];
        }
        char text[96];
        std::snprintf(text, sizeof text, "%lu fichiers relus (%.1f Mo)", (unsigned long)found.count, double(total) / (1 << 20));
        state = text;
        NSError* error = nil;
        fresh = [device newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&error];
        freshURL = [folder URLByAppendingPathComponent:[NSString stringWithFormat:@"%lld.bin", (long long)[NSDate date].timeIntervalSince1970]];
    } @catch (NSException* exception) {
        state = std::string("exception a l'ouverture : ") + exception.reason.UTF8String;
        [found removeAllObjects];
        fresh = nil;
    }
    std::lock_guard<std::mutex> lock(mutex);
    lookups = found.count ? [found copy] : nil;
    building = fresh;
    buildingURL = freshURL;
    if (fresh) archiveQueue = dispatch_queue_create("maxps4.metal-archive", DISPATCH_QUEUE_SERIAL);
    archiveSavedAt = std::chrono::steady_clock::now();
    archiveState = state;
}

void PM4MetalRenderer::AsyncPipelines::compile(id<MTLDevice> device, MTLRenderPipelineDescriptor* descriptor,
                                               std::function<void(id<MTLRenderPipelineState>, NSError*)> done, Wanted wanted) {
    auto self = shared_from_this();
    // Through the pipeline queue (pipelineLimit), apart from library compiles.
    const auto requested = Clock::now();
    startPipeline([self, device, descriptor, done, requested] {
        const auto started = Clock::now();
        {
            std::lock_guard<std::mutex> lock(self->mutex);
            self->pipelineWait.add(started - requested);
            self->pipelineActive.insert(started);
        }
        [device newRenderPipelineStateWithDescriptor:descriptor completionHandler:^(id<MTLRenderPipelineState> state, NSError* failed) {
            self->pipelineDone(started, Clock::now());
            if (state) self->remember(descriptor);
            done(state, failed);
        }];
    }, std::move(wanted));
}

void PM4MetalRenderer::AsyncPipelines::remember(MTLRenderPipelineDescriptor* descriptor) {
    { std::lock_guard<std::mutex> lock(mutex); if (!building || !archiveQueue) return; }
    MTLRenderPipelineDescriptor* plain = [descriptor copy];
    plain.binaryArchives = nil;
    // The renderer may go before the queue drains: the block keeps this alive.
    auto self = shared_from_this();
    dispatch_async(archiveQueue, ^{
        NSError* error = nil;
        bool added = false;
        std::string failure;
        @try { added = [self->building addRenderPipelineFunctionsWithDescriptor:plain error:&error]; }
        @catch (NSException* exception) { failure = std::string("exception : ") + exception.reason.UTF8String; }
        bool save = false;
        {
            std::lock_guard<std::mutex> lock(self->mutex);
            if (added) { ++self->archiveAdded; ++self->archiveUnsaved; }
            else self->archiveError = !failure.empty() ? failure : error ? error.localizedDescription.UTF8String : "ajout refuse";
            save = self->archiveUnsaved >= 16 ||
                (self->archiveUnsaved && std::chrono::steady_clock::now() - self->archiveSavedAt > std::chrono::seconds(30));
        }
        if (save) self->saveArchive();
    });
}

void PM4MetalRenderer::AsyncPipelines::saveArchive() {
    NSFileManager* files = [NSFileManager defaultManager];
    NSURL* folder = archiveFolder();
    if (!building || !buildingURL || !folder) return;
    NSURL* partial = [folder URLByAppendingPathComponent:@"partial.tmp"];
    NSError* error = nil;
    bool written = false;
    std::string failure;
    @try {
        [files removeItemAtURL:partial error:nil];
        // Written beside it, then swapped in: a launch cut short never leaves half a file.
        written = [building serializeToURL:partial error:&error] &&
            ([files fileExistsAtPath:buildingURL.path]
                 ? [files replaceItemAtURL:buildingURL withItemAtURL:partial backupItemName:nil options:0 resultingItemURL:nil error:&error]
                 : [files moveItemAtURL:partial toURL:buildingURL error:&error]);
        if (written) [files removeItemAtURL:[folder URLByAppendingPathComponent:@"unfinished"] error:nil];
    } @catch (NSException* exception) { failure = std::string("exception : ") + exception.reason.UTF8String; }
    NSNumber* size = nil;
    if (written) [buildingURL getResourceValue:&size forKey:NSURLFileSizeKey error:nil];
    // A write that failed ("cannot pack" on the iPhone) fails again with the
    // same contents, every 16 additions, and nothing later gets saved: this
    // launch goes on in a new archive file (the last one written stays).
    id<MTLBinaryArchive> next = nil;
    NSURL* nextURL = nil;
    if (!written && archiveDevice) {
        @try {
            NSError* failed = nil;
            next = [archiveDevice newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&failed];
            nextURL = [folder URLByAppendingPathComponent:[NSString stringWithFormat:@"%lld-%u.bin",
                                                           (long long)[NSDate date].timeIntervalSince1970, archiveRestarts + 1]];
        } @catch (NSException*) { next = nil; }
    }
    std::lock_guard<std::mutex> lock(mutex);
    archiveSavedAt = std::chrono::steady_clock::now();
    if (written) { archiveUnsaved = 0; ++archiveSaves; archiveBytes = size ? size.unsignedLongLongValue : 0; }
    else {
        archiveError = !failure.empty() ? failure : error ? error.localizedDescription.UTF8String : "ecriture refusee";
        archiveUnsaved = 0;
        if (next) { building = next; buildingURL = nextURL; ++archiveRestarts; }
    }
}

std::string PM4MetalRenderer::AsyncPipelines::archiveReport() const {
    if (!archiveOpened) return std::string();
    char text[256];
    std::snprintf(text, sizeof text, " · archive Metal %s : %u trouvés, %u compilés, %u ajoutés, %u écritures (%.1f Mo), %u reprises%s%s",
                  archiveState.c_str(), archiveHits, archiveMisses, archiveAdded, archiveSaves, double(archiveBytes) / (1 << 20), archiveRestarts,
                  archiveError.empty() ? "" : ", erreur : ", archiveError.c_str());
    return text;
}

} // namespace maxps4::gpu
