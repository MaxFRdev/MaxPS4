#pragma once
// Executes PM4Draws (PM4DrawCollector.hpp) on a Metal device with the
// game's own programs translated by GCNTranslator.hpp. Objective-C++ only.
// Guest memory reaches the GPU as one MTLBuffer window, or, without one, as
// per-draw copies of the ranges PM4ResourceScan finds; code is read through
// a GCNMemory when a pipeline is built. Each colour target address owns a
// Metal texture (BGRA8 or RGBA8 per COMP_SWAP), created cleared and kept
// across draws (any format targetFormat() accepts). Pipelines are cached by program addresses, the fetch-shader
// SGPR pair (s[0:1]), PS inputs, formats and blend. Limits as the software
// renderer: colour target 0 only, instance 0. Each depth buffer address owns
// a Depth32Float_Stencil8 texture (any DB_Z_INFO format, 8-bit stencil), kept across draws
// at the size of the targets it is drawn with; draws test and write it as
// DB_DEPTH_CONTROL says, depth clears write DB_DEPTH_CLEAR, and faces are
// culled as PA_SU_SC_MODE_CNTL says (not rect lists). Depth-only draws
// (colour false) render with no colour attachment. Guest memory never
// receives depth: a game sampling its depth buffer reads stale memory.
// Compute dispatches run as Metal kernels on copies of the ranges one
// interpreted lane addresses; colour targets inside those ranges are copied
// in from their textures, and back after the kernel. A linear 8_8_8_8 image
// the kernel stores becomes a colour target texture, so draws (and the
// display) see it. Guest memory itself never receives what kernels store.
// Prototype, off by default: `nativeTextures` reads one linear 8_8_8_8 or 5_6_5 T# per
// draw through a Metal texture viewing the draw's memory buffer (no copy).
// Filtering stays the GCN arithmetic; any other T#, or a view Metal cannot
// make (alignment, partial range), keeps the buffer path.
#ifdef __OBJC__
#import <Metal/Metal.h>
#include <TargetConditionals.h>
#include "PM4CompilePriority.hpp"
#include "PM4DrawCollector.hpp"
#include "PM4ResourceScan.hpp"
#include "PM4Prescan.hpp"
#include "GCNTranslator.hpp"
#include <array>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <functional>
#include <deque>
#include <functional>
#include <unordered_map>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <unordered_set>
#include <vector>
#include <algorithm>

namespace maxps4::gpu {
class PM4MetalRenderer {
public:
    // `guest` nil: each draw copies the memory ranges its programs read.
    PM4MetalRenderer(id<MTLDevice> device, const GCNMemory& code, id<MTLBuffer> guest, std::uint64_t guestBase,
                     bool nativeTextures = false,
                     std::function<std::int32_t(std::uint64_t, const void*, std::size_t, std::uint64_t*)> writeGuest = {})
        : device_(device), code_(code), guest_(guest), guestBase_(guestBase),
          scanMemory_{code.read, [](std::uint64_t, const void*, std::size_t) { return true; }},
          scanner_(scanMemory_, nativeTextures), native_(nativeTextures), writeGuest_(std::move(writeGuest)) {
#if TARGET_OS_OSX
        // A Mac's compiler service can run many compiles at once, but only
        // up to a few by default; the limits below count on more.
        if (@available(macOS 13.3, *)) device.shouldMaximizeConcurrentCompilation = YES;
#endif
    }
    // Encodes one draw as a render pass into `commands`. False with `error`
    // set (and nothing encoded) when the draw cannot be expressed.
    bool encode(const PM4Draw& draw, id<MTLCommandBuffer> commands);
    // Encodes one compute dispatch into `commands`, false with `error` set
    // (and nothing encoded) when it cannot be expressed.
    bool dispatch(const PM4Dispatch& dispatch, id<MTLCommandBuffer> commands);
    unsigned depthOnlyShared = 0; // depth-only draws on a pipeline without their pixel program
    unsigned depthOnlyUntranslated = 0; // of their programs, those MaxPS4 cannot translate (drawn without)
    std::uint64_t mslBytes = 0, mslPrunedBytes = 0; // pipelines' MSL before and after gcnPruneMetal
    unsigned kernelsBuilt = 0, ldsKernelsBuilt = 0, targetsSynced = 0, dispatchesWithoutEffect = 0;
    unsigned kernelsUpgraded = 0; // size-built kernels replaced by their default build (asyncPipelines)
    // Time the submission waited for kernels' first builds (kernel()), in all and the longest.
    double kernelCompileMs = 0, kernelCompileMaxMs = 0;
    // Distinct sources of each stage's library and program pairs (VS, PS or
    // none) behind them (asyncPipelines): many more sources than programs say
    // draw state, not programs, makes the libraries Metal compiles.
    std::atomic<unsigned> vertexSourcesSeen{0}, pipelineSourcesSeen{0}, programPairsSeen{0};
    std::atomic<unsigned> vertexProgramsSeen{0}, pixelProgramsSeen{0}; // distinct VS and PS addresses behind them
    unsigned dispatchesEncoded = 0;
    // Compute traffic with guest memory, cumulated: copied in while encoding,
    // written back after the GPU.
    double dispatchCopyMs = 0, writebackMs = 0;
    // Where dispatch() spends the rest: the resource scan, fills done without
    // their kernel, the kernel's lookup or compile, and the large ranges
    // placed in shared buffers.
    double dispatchScanMs = 0, dispatchFillMs = 0, dispatchKernelMs = 0, dispatchPlaceMs = 0;
    std::uint64_t dispatchCopyBytes = 0, writebackBytes = 0;
    unsigned fillsDone = 0; // Fill dispatches done without their kernel.
    unsigned fillsRefused = 0; // Recognised fills sent to their kernel, the last with its reason.
    std::string fillRefusal;
    unsigned pipelinesReplaced = 0; // Size builds replaced by their default build.
    unsigned scalarLoadsDirect = 0, scalarLoadsAll = 0; // Pixel programs translated so far.
    unsigned vertexSiteDraws = 0;
    unsigned picksMade = 0, picksOk = 0; // Native texture choices made per draw on the CPU. // Draws whose vertex program read its constants from a table.
    bool nativeSamplesOnly = false; // Tests only: no software filtering, see the pipeline source.
    bool refuseNativeSamplers = false; // Tests only: every S# refused by Metal, filtered in software (the reference).
    GCNOutline outline;             // runtime functions kept out of line (gcnOutlineMetal)
    // Pixel programs with this many samples or more sample native textures only (see pipeline()).
    // 2: each inlined software sampler (every format, tiling, BC block) made
    // the Metal compile slow, and CoD's libraries queued by the hundred (547
    // waiting in a mission); native textures now cover almost every T# (64475
    // bound, 2252 refused), so only single-sample programs keep the fallback.
    // The game sets 1 (PM4GameMetalBridge): with 2D macro tiling and BC6H
    // native too (300 refused of 97132), CoD's single-sample programs were the
    // slow ones, one of 39 words still waiting after 134 s, its 42 KB of Metal
    // half software sampler. Linear BC1-5 then decode on the CPU (nativeTexture).
    std::size_t manySamples = 2;
    unsigned nativeOnlyPrograms = 0;
    void listCostly(std::uint64_t address); // Adds a program's words to programListings, once.
    const std::string& lastDispatchNote() const { return lastDispatchNote_; }
    bool hasPendingGuestWrites() const { return !pendingGuestWrites_.empty(); }
    bool writebackGuestWrites();
    // A compute kernel's guest-memory stores are written back once its command
    // buffer completed, which the caller waits for. Not after every dispatch
    // (9970 waits in a CoD session, the renderer at 1.2 images/s): when a
    // draw or dispatch reads memory a pending store covers, encode() or
    // dispatch() encode nothing, return false and set this; the caller waits,
    // writes back (writebackGuestWrites) and calls again. Read once: it clears.
    bool takeFlushWanted() { const bool wanted = flushWanted_; flushWanted_ = false; return wanted; }
    unsigned flushesWanted = 0; // such waits, for the report
    // The draws of the current batch, described for the session report, and
    // the disassembly of the first programs drawn (VS and PS, with user SGPRs).
    std::string batchDraws, programListings;
    // batchDraws: consecutive draws with the same target and programs (a shadow
    // pass, dozens of them) become one entry with its count.
    struct BatchRun { std::uint64_t serial = ~0ull, target = 0, vs = 0, ps = 0; unsigned repeats = 0; std::size_t suffix = 0; } batchRun_;
    // Opt-in for a single submission: consecutive draws to the same texture
    // share a render pass. Always end the batch before committing commands.
    // `details`: also describe its draws and count their samples, which costs
    // every draw CPU and GPU time.
    void beginBatch(bool details = true) {
        endBatch(); batching_ = true; batchDraws.clear(); ++batchSerial_;
        details_ = details;
        startVisibility();
    }
    // The samples each draw of the last batch that drew rasterized (Metal
    // visibility results, readable once its commands completed).
    id<MTLBuffer> lastVisibility = nil;
    unsigned lastVisibilityCount = 0;
    void endBatch();
    // Start another render segment in the same logical PM4 submission after
    // a synchronous compute writeback barrier. Existing draw diagnostics stay.
    void resumeBatch() {
        batching_ = true;
        startVisibility();
    }
    // The texture holding colour target `address`, or nil if never drawn.
    id<MTLTexture> target(std::uint64_t address) const;
    std::size_t targetCount() const { return targets_.size(); }
    // What Metal has allocated for this process (textures, buffers, pipelines), in bytes.
    std::uint64_t metalBytes() const { return std::uint64_t(device_.currentAllocatedSize); }
    // The depth texture of depth buffer `address`, or nil if never drawn.
    id<MTLTexture> depthTarget(std::uint64_t address) const;
    // Draws given a depth buffer, of which without colour; draws whose faces
    // were all culled (front and back); depth textures resized with a copy.
    unsigned depthDraws = 0, depthOnlyDraws = 0, culledDraws = 0, depthResized = 0, depthSparesTaken = 0;
    // Below 1: colour and depth targets of at least 1280x640 are rendered at
    // this scale (2/3: 1920x1088 as 1280x725), the game's coordinates scaled
    // on the way (viewport, scissor, the pixel program's position, samples of
    // those targets). Copies to and from guest memory go through a full-size
    // texture. 1: every target at the game's size.
    float renderScale = 1.0f;
    // Colour targets' guest bytes a kernel's copy leaves out (blitted from their textures);
    // MAXPS4_COPY_TARGETS=1 copies them anyway (comparison).
    std::uint64_t targetBytesNotCopied = 0;
    bool refuseTargetCopySkip = std::getenv("MAXPS4_COPY_TARGETS") != nullptr;
    unsigned scaledDraws = 0, resamples = 0, unscaled = 0, resampleRefused = 0, depthScaleMismatch = 0;
    // The game's size of `texture` when it is a target rendered smaller, else its own.
    std::pair<unsigned, unsigned> guestSize(id<MTLTexture> texture) const;
    // Draws with a stencil test or clear; those whose GCN stencil operations
    // Metal has no exact equivalent for (logic ops, a step other than 1, an
    // operation value other than the reference).
    unsigned stencilDraws = 0, stencilApproximated = 0, mrtDraws = 0;
    unsigned embeddedDepthDraws = 0; // Colourless draws with Gnm's embedded VS: not drawn.
    std::string depthReport() const;
    // The last draws and compute stores into colour target `address`, newest
    // last (recorded on detailed batches): what made the image shown.
    std::string drawsInto(std::uint64_t address) const;
    // Flipped buffers (the bridge says), whose centre pixel is read back after
    // each draw or fill into them: the readings that changed it, bytes in texture order.
    // Called on each flip. Probes run for the draws of one frame in 60 only:
    // each ends the render pass (a full store and load of the target on the
    // iPhone's tiled GPU), and every draw of the HUD and composite paid it.
    // Guest memory the command stream itself wrote (DMA_DATA, the constant
    // engine's dumps): copies of it taken earlier in this command buffer for
    // later draws are stale.
    void guestWritten(std::uint64_t address, std::uint64_t size) {
        if (size) ++guestWrites_;
        if (!size || shared_.empty()) return;
        for (auto it = shared_.begin(); it != shared_.end();)
            it = it->first.first < address + size && address < it->first.first + it->first.second ? shared_.erase(it) : std::next(it);
    }
    void noteShown(std::uint64_t address) {
        if (displayProbes && shown_.size() < 8) shown_.insert(address);
        probeFrame_ = displayProbes && (flips_++ % 60) == 0;
    }
    bool displayProbes = true;
    unsigned fillProbeRequests = 0; // diagnostic readbacks requested by fill dispatches
    std::string gpuProbes() const;
    // Full-screen quads whose first vertex changed colour (or every 10 s), with the time.
    std::deque<std::string> fades;
    // The Metal format of a colour target (CB_COLOR0_INFO FORMAT, NUMBER_TYPE,
    // COMP_SWAP), MTLPixelFormatInvalid when unsupported: 8_8_8_8 UNORM/SRGB
    // (swap 0 or 1) or SNORM, 16_16_16_16 and 16_16 and 16 FLOAT/UNORM/SNORM,
    // 32 32_32 32_32_32_32 FLOAT, 2_10_10_10 UNORM, 10_11_11 FLOAT, 8_8 and
    // 8 UNORM/SNORM; others swap 0 only.
    static MTLPixelFormat targetFormat(unsigned format, unsigned number, unsigned swap);
    static MTLClearColor fastClearColour(unsigned format, unsigned number, const std::uint32_t words[2]);
    unsigned fastClearsApplied = 0; // colour targets cleared for an eliminated fast clear
    // Bytes per pixel of a colour target format (0 for others).
    static unsigned bytesPerPixel(MTLPixelFormat format);
    // 1 for an unsigned integer pixel format, 2 for a signed one, else 0.
    static int integerFormat(MTLPixelFormat format);
    // f(address, texture) for every colour target.
    template <class F> void forEachTarget(F&& f) const { for (const auto& [address, t] : targets_) f(address, t.texture); }
    std::string error;
    unsigned pipelinesBuilt = 0;
    // Read from other threads while encoding: 1 compiling MSL, 2 building a
    // render pipeline, 3 translating GCN programs, 0 none of these.
    std::atomic<int> compiling{0};
    // Build new pipelines on Metal's threads: their draws are skipped (counted
    // in drawsDeferred) until ready, instead of blocking the submission.
    bool asyncPipelines = false;
    unsigned drawsDeferred = 0;
    // GCN translations reused (same program and user SGPRs, another render
    // state), and new pipelines put off to keep the frame within its budget.
    unsigned translationsReused = 0, translationsPutOff = 0;
    double translateMs = 0; // GCN translation time on the submission thread, in all
    // CPU time of encode() for the draws it rendered, and of its parts: resource
    // scans (the GCN interpreter), guest copies, new Metal buffers.
    double encodeMs = 0, scanMs = 0, copyMs = 0, allocateMs = 0;
    // Its pipeline lookups (translations of new programs included) and the
    // native textures' binding (their lookups, decodes and argument buffer).
    double pipelineMs = 0, nativeMs = 0;
    // Inside nativeMs: finding each draw's textures (nativeTexture: targets,
    // decoded textures and their checks, linear views), and the linear views
    // made (a texture over a draw's copy, one per draw that reads it).
    double nativeLookupMs = 0;
    unsigned nativeViewsMade = 0, nativeViewsReused = 0; // linear texture views made, and taken again in a command buffer
    unsigned encodedDraws = 0;
    // Draws left out because a program of theirs could not be translated
    // (the run goes on); the latest reason.
    unsigned untranslatedDraws = 0;
    std::string lastUntranslated;
    // Distinct reasons programs could not be translated (the instruction, not
    // its address), with the number of program pairs each stopped.
    std::map<std::string, unsigned> untranslatedReasons;
    std::string untranslatedSummary() const {
        std::vector<std::pair<unsigned, std::string>> sorted;
        for (const auto& [why, count] : untranslatedReasons) sorted.push_back({count, why});
        std::sort(sorted.rbegin(), sorted.rend());
        std::string text;
        for (std::size_t k = 0; k < sorted.size() && k < 8; ++k)
            text += "\n  - " + sorted[k].second + " : " + std::to_string(sorted[k].first) + " programme(s)";
        return text;
    }
    unsigned pipelinesPending() const { std::lock_guard<std::mutex> lock(async_->mutex); return unsigned(async_->pending.size()); }
    unsigned pipelinesRefused() const { std::lock_guard<std::mutex> lock(async_->mutex); return unsigned(async_->refused.size()); }
    std::string pipelineError() const { std::lock_guard<std::mutex> lock(async_->mutex); return async_->lastError; }
    std::string pipelineStatus() const;
    unsigned lastRanges = 0; // memory ranges copied for the last draw (copy mode)
    unsigned renderPasses = 0;
    // Why an open render pass was closed (each closing loads and stores its
    // attachments again): passEndNames gives each slot's name for the report.
    std::array<unsigned, 16> passEnds{};
    static constexpr const char* passEndNames[16] = {"remplissage", "calcul", "fin de lot", "effacement de profondeur", "effacement rapide",
        "cible redimensionnée", "autre tampon de commandes", "autre cible couleur", "autre profondeur", "autres cibles MRT", "trace",
        "sondes", "copie de profondeur", "copie partielle de profondeur", "profondeur reprise", "mise à l'échelle"};
    unsigned buffersBuilt = 0, buffersReused = 0;
    unsigned nativeArgumentsShared = 0; // draws reusing a native argument buffer of their command buffer
    unsigned depthCopiesMade = 0, depthReads = 0; // depth buffers copied for, and read by, programs
    unsigned rangesShared = 0; // large ranges copied once for a submission's draws (copy mode)
    unsigned rangesKeptInArena = 0; // ranges a draw read from an earlier draw's copy in the arena
    unsigned copiesReused = 0; // draws whose small ranges were all in the arena already (no write since)
    std::uint64_t copiedImageBytes = 0, comparedBytes = 0; // of copiedBytes, in ranges holding a T#; bytes compared to reuse a copy
    double compareMs = 0; // comparing arena copies with guest memory (inside copyMs)
    std::uint64_t copiedBytes = 0, copiedRanges = 0; // guest bytes and ranges copied into draws' buffers
    unsigned scansReused = 0;  // draws that took the previous draw's resource scan (the same inputs, no write since)
    unsigned pipelinesRecalled = 0; // draws that took the previous draw's pipeline without a lookup
    unsigned scansWithoutPixel = 0; // draws scanned without their pixel program (no fragment function)
    // Resource scans of a run of draws on other threads (PM4Prescan), before
    // they are encoded in order: `draws` stay in place until prescanEnd.
    // Nothing without threadSafeRead (a guest reader safe on any thread).
    void prescan(const std::vector<PM4Draw>& draws);
    void prescanEnd() { if (prescan_) prescan_->finish(); }
    std::function<bool(std::uint64_t, void*, std::size_t)> threadSafeRead;
    unsigned prescanThreads = 3;
    unsigned prescansTaken = 0; // draws whose scan a worker made
    unsigned prescansMade() const { return prescan_ ? prescan_->scanned.load() : 0; }
    unsigned scansRecalled() const { return scanner_.recalled; } // draws that took an earlier frame's scan (PM4ResourceScanner::recall)
    unsigned scansRecallStale() const { return scanner_.recallsStale; }
    unsigned scanRecallClears() const { return scanner_.recallClears; }
    unsigned scanLanesAgain() const { return scanner_.skipsMissed; } // lanes run again whole (gcnScanSkips did not follow them)
    unsigned rangesMapped = 0; // of which, textures read in place through hostView instead
    // The host bytes backing guest [address, address + size), or null. When
    // set, a large range holding a T# is a no-copy buffer over them: the GPU
    // reads the texture in place. Vertex and constant ranges stay copied (the
    // game may rewrite them while the GPU still runs).
    std::function<const void*(std::uint64_t, std::size_t)> hostView;
    unsigned nativeDraws = 0; // draws given a native texture (nativeTextures)
    unsigned nativeViews = 0; // native textures given to those draws, up to 3 each
    unsigned coalescedDraws = 0; // draws whose memory ranges were joined to fit 16
    unsigned rangeRefusedDraws = 0; // left out: joining their ranges would copy over 8 MiB more
    unsigned targetReads = 0; // of which, a colour target an earlier draw rendered
    // T#s refused: none captured (per draw), format/tiling, outside the copied
    // ranges, alignment, Metal view refused; and the last refused T#.
    unsigned rangesServedNatively = 0; std::uint64_t nativeSkippedBytes = 0; // image ranges left uncopied, read natively
    bool refuseNativeSkips = false; // tests: copy image ranges even when read natively
    bool refuseRiding = false; // tests: colourless draws always open their own pass
    bool refuseIndexed = false; // tests: every draw runs the vertex program once per index
    unsigned siteImagesAdded = 0; // T#s bound from a draw's site table that its scan did not sample
    unsigned targetsResizedKept = 0; // colour targets drawn at another height, their rows kept
    unsigned nativeMisses[5] = {};
    std::string nativeLastMiss;
    // A Metal sampler with S# `s`'s address modes and filters, for an argument
    // buffer; nil for modes Metal has no match for (border, mirror once) or
    // depth compare, which keep GCN's filtering.
    static MTLSamplerDescriptor* nativeSamplerDescriptor(const std::array<std::uint32_t, 4>& s);

private:
    // Programs, fetch SGPRs, PS inputs, colour format, blend, mask, depth format.
    using PipelineKey = std::tuple<std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t, std::uint32_t, std::string, unsigned, std::uint32_t, unsigned, unsigned>;
    // `format`: CB FORMAT (also its T# data format) of a colour target.
    // `gw` x `gh`: the game's size of a target rendered smaller (renderScale), else 0.
    struct Target {
        id<MTLTexture> texture; bool fresh; unsigned format = 0xa; unsigned gw = 0, gh = 0;
        unsigned width() const { return gw ? gw : unsigned(texture.width); }
        unsigned height() const { return gh ? gh : unsigned(texture.height); }
        bool scaled() const { return gw && texture && (texture.width != gw || texture.height != gh); }
    };
    // The texture size for a target of w x h (renderScale); true when smaller.
    bool scaledSize(unsigned w, unsigned h, NSUInteger& sw, NSUInteger& sh) const;
    // Scaled textures by identity: their game size and their own (a stale
    // entry for a released texture does not match a new one's size).
    struct GuestSize { unsigned gw, gh; NSUInteger tw, th; };
    std::unordered_map<const void*, GuestSize> guestSizes_;
    void noteGuestSize(id<MTLTexture> texture, unsigned w, unsigned h);
    // `from` drawn into all of `to` filtered (any float colour format): a
    // target between its game size and its scaled size.
    std::map<MTLPixelFormat, id<MTLRenderPipelineState>> resamplePipelines_;
    bool resample(id<MTLTexture> from, id<MTLTexture> to, id<MTLCommandBuffer> commands);
    bool unscale(Target& target, id<MTLCommandBuffer> commands);
    // A full-size private texture in `format`, for guest-memory copies of scaled targets.
    id<MTLTexture> fullSizeTexture(MTLPixelFormat format, unsigned w, unsigned h);
    std::map<std::uint64_t, Target> depthTargets_;
    // Depth textures a buffer had at other sizes (depthTexture), by buffer and size.
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, id<MTLTexture>> depthSpares_;
    // drawsInto(): per target (32 at most), the last 10 runs of writes by the same
    // program or fill, each with its first line and how many writes it holds.
    std::map<std::uint64_t, std::deque<std::pair<std::string, unsigned>>> into_;
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
    std::set<std::uint64_t> shown_;
    std::uint64_t flips_ = 0;
    bool probeFrame_ = false;
    static constexpr unsigned probeSlots = 512;
    id<MTLBuffer> probeRing_ = nil;
    std::uint64_t probeNext_ = 0;
    struct Probe {
        unsigned slot;
        std::uint64_t address, inputAddress;
        std::string line;
    };
    std::deque<Probe> probes_;
    mutable char text_[64] = {};
    void probe(id<MTLTexture> texture, std::uint64_t address, std::string line, id<MTLCommandBuffer> commands,
               id<MTLTexture> input = nil, std::uint64_t inputAddress = 0);
    std::map<std::uint64_t, std::pair<double, std::array<float, 4>>> fadeLast_; // per pixel program
    void noteInto(std::uint64_t address, std::string line);
    std::map<std::uint64_t, float> depthClearTo_; // Clears waiting for a pass, by address.
    std::map<std::uint64_t, MTLClearColor> colourClearTo_; // fast clears waiting for a pass, by target
    std::map<std::uint64_t, unsigned> stencilClearTo_; // The same for stencil.
    // By depth function and write, then stencil faces (see depthState).
    std::map<std::array<std::uint32_t, 5>, id<MTLDepthStencilState>> depthStates_;
    id<MTLDepthStencilState> depthState(unsigned function, bool write);
    // The draw's depth and stencil state; its stencil reference values in `ref`.
    id<MTLDepthStencilState> depthStencilState(const PM4Draw& d, unsigned ref[2]);
    // The depth texture for `d` (d.pitch x d.height), copied from a texture of
    // another size when the buffer was drawn with other targets before.
    Target* depthTexture(const PM4Draw& d, id<MTLCommandBuffer> commands);
    // Depth buffers read as textures (deferred lighting, SSAO, fog, shadows):
    // they live only in their Metal depth texture, so a T# at a depth
    // buffer's address reads an R32Float copy, redone when the depth changed.
    struct DepthCopy { id<MTLTexture> texture = nil; std::uint64_t version = ~0ull; };
    std::map<std::uint64_t, DepthCopy> depthCopies_;
    std::map<std::uint64_t, std::uint64_t> depthVersion_;
    id<MTLRenderPipelineState> depthCopyPipeline_ = nil;
    bool depthCopyBroken_ = false;
    bool copyDepth(std::uint64_t address, id<MTLCommandBuffer> commands);
    // A T# inside a depth buffer (a shadow cascade in an atlas): the rows it
    // starts at, copied out of that buffer's R32Float copy, by T# address.
    struct DepthPart { id<MTLTexture> texture = nil; std::uint64_t version = ~0ull; };
    std::map<std::uint64_t, DepthPart> depthParts_;
    bool copyDepthPart(std::uint64_t address, unsigned width, unsigned height, id<MTLCommandBuffer> commands);
    id<MTLTexture> depthAttachment_ = nil;
    id<MTLDevice> device_;
    const GCNMemory& code_;
    id<MTLBuffer> guest_;
    std::uint64_t guestBase_;
    GCNMemory scanMemory_; // code_ reads; scanned lanes' stores are dropped
    PM4ResourceScanner scanner_;
    std::unique_ptr<PM4Prescan> prescan_;
    std::map<std::uint64_t, std::vector<std::uint64_t>> prescanTables_; // the pixel programs' tables, as the workers read them
    bool native_;
    std::function<std::int32_t(std::uint64_t, const void*, std::size_t, std::uint64_t*)> writeGuest_;
    id<MTLArgumentEncoder> nativeArguments_ = nil;
    void makeNativeArguments();
    unsigned computeNativeImages = 0; // T#s kernels read from a target through a native texture
    std::map<PipelineKey, id<MTLRenderPipelineState>> pipelines_;
    std::set<std::size_t> pipelineSources_;
    std::set<std::pair<std::uint64_t, std::uint64_t>> programPairs_;
    std::set<std::uint64_t> vertexPrograms_, pixelPrograms_;
    // Pixel programs that may discard (GCNTranslation::mayKill), by address:
    // a depth-only draw whose program cannot runs no pixel program, so its
    // pipeline leaves the program out and is shared by every such draw.
    std::map<std::uint64_t, bool> psMayKill_;
    // Each pixel program's scalar loads, by program address, sorted by pc.
    // `table`: the sites read from the table alone (from[0] set), sorted, for the scan.
    // `picks`: its native texture choices (GCNTranslation::picks), made here
    // per draw, after the sites in the table; `offsets`: the sites' offsets
    // in the translation's order, which the picks name.
    struct ScalarSites { std::vector<GCNScalarSite> list; std::size_t words = 0; std::vector<std::uint64_t> table;
                         std::vector<std::array<std::uint32_t, 12>> picks; std::vector<std::uint32_t> offsets; };
    std::map<std::uint64_t, ScalarSites> scalarSites_;
    std::vector<std::uint32_t> siteTable_;
    // Each vertex program's scalar loads, by address, per translation (its
    // fetch shader: the user SGPRs it read). Their values, the same for every
    // vertex, are read once per draw (vertexSiteTable_, GCN_DRAW_VS_SITES).
    struct VertexSites { std::uint32_t userRead = 0; std::uint32_t user[16] = {}; std::vector<GCNScalarSite> list; std::size_t words = 0; };
    std::map<std::uint64_t, std::vector<VertexSites>> vertexSites_;
    std::vector<std::uint32_t> vertexSiteTable_;
    const VertexSites* findVertexSites(const PM4Draw& d) const;
    std::vector<std::pair<std::array<std::uint32_t, 8>, id<MTLTexture>>> preNative_; // this draw's images looked up before its copies
    std::vector<std::array<std::uint32_t, 8>> siteImages_;
    std::vector<std::array<std::uint32_t, 4>> siteSamplers_;
    // Translations by program and options (translateCached), each with the
    // user SGPRs it read and its callees' first words; emptied past 48 MB.
    struct Translated { GCNTranslation made; std::uint32_t user[16]; std::vector<std::uint32_t> callees; };
    std::map<std::string, std::vector<Translated>> translations_;
    std::size_t translationBytes_ = 0;
    GCNTranslation translateCached(std::uint64_t address, const GCNTranslateOptions& options);
    // Pruned vertex sources by two hashes and the size of the unpruned text:
    // a vertex program drawn with many pixel programs was pruned for each
    // pipeline (CoD: 145 vertex sources for about 650 pipelines). Emptied past 16 MB.
    std::map<std::tuple<std::size_t, std::uint64_t, std::size_t>, std::string> prunedVertex_;
    std::size_t prunedVertexBytes_ = 0;
    std::string pruneVertex(std::string source);
    // Translation time spent in the current 16 ms window (asyncPipelines).
    std::chrono::steady_clock::time_point translateWindow_{};
    double translateWindowMs_ = 0;
    // Pipelines Metal is building (asyncPipelines), shared with its completion handlers.
    struct AsyncPipelines : std::enable_shared_from_this<AsyncPipelines> {
        // `wanted`: when a draw last asked for the pipeline (steady clock, ns),
        // shared with its queued jobs to give recently deferred draws priority.
        using Wanted = std::shared_ptr<PM4CompilePriority>;
        static std::int64_t nowNs() {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }
        struct Pending { std::chrono::steady_clock::time_point since; const char* stage; std::string programs; Wanted wanted; };
        // A queued job and the pipeline's `wanted`.
        using Clock = std::chrono::steady_clock;
        struct Queued { Wanted wanted; std::function<void()> job; Clock::time_point enqueued = Clock::now(); };
        static Queued takeNext(std::deque<Queued>& queue, unsigned& priorityStarts) {
            const auto next = pm4NextCompile(queue, priorityStarts);
            Queued selected = std::move(*next);
            queue.erase(next);
            return selected;
        }
        std::mutex mutex;
        std::map<PipelineKey, Pending> pending;
        std::set<PipelineKey> refused;
        std::map<PipelineKey, id<MTLRenderPipelineState>> ready; // nil: refused
        std::atomic<unsigned> readyAdds{0}; // builds put in `ready`, for pipeline()'s cache
        // Kernels whose default build finished, taken by the next dispatch (kernel()).
        std::map<std::pair<std::uint64_t, std::uint32_t>, id<MTLComputePipelineState>> kernelsReady;
        PM4DefaultCompileQueue defaults;
        unsigned sizing = 0, defaultsSkipped = 0; // default builds left out: depth-only pipelines whose size build worked
        bool running = false;
        std::uint64_t buildingPS = 0; // The default build running, for the report.
        std::chrono::steady_clock::time_point buildingSince;
        std::string defaultsDone;
        // Upgrades wait for a quiet compiler too: started the moment no size
        // build was left, one ran 42 s in CoD's mission (default optimisation
        // of a 383-instruction pixel program) while 163 pipelines queued behind
        // it and the scene stayed missing. They begin once no size build was
        // asked for quietBeforeDefaults; the renderer calls next() after each
        // batch to notice that.
        static constexpr std::chrono::seconds quietBeforeDefaults{20};
        std::chrono::steady_clock::time_point lastSizeAsked{};
        void next() {
            std::function<void()> start;
            { std::lock_guard<std::mutex> lock(mutex);
              if (running) return;
              const bool upgradesAllowed = !sizing && Clock::now() - lastSizeAsked >= quietBeforeDefaults;
              start = defaults.take(upgradesAllowed);
              if (!start) return;
              running = true; }
            start();
        }
        std::string lastError;
        double slowest = 0; // Seconds the slowest finished build took.
        // Pipelines the iPhone compiled, kept on disk between launches (a
        // binary archive in Caches): a pipeline found there skips the backend
        // compile, a minute for some of CoD's. See openArchive.
        NSArray<id<MTLBinaryArchive>>* lookups = nil; // earlier launches', read only
        id<MTLBinaryArchive> building = nil;          // this launch's, on archiveQueue
        NSURL* buildingURL = nil;
        bool archiveOpened = false;
        id<MTLDevice> archiveDevice = nil; // for a new archive after a failed write
        unsigned archiveRestarts = 0;
        dispatch_queue_t archiveQueue = nil;
        unsigned archiveHits = 0, archiveMisses = 0, archiveAdded = 0, archiveUnsaved = 0, archiveSaves = 0;
        unsigned long long archiveBytes = 0;
        std::chrono::steady_clock::time_point archiveSavedAt;
        std::string archiveState, archiveError;
        void openArchive(id<MTLDevice> device);
        void remember(MTLRenderPipelineDescriptor* descriptor);
        // Builds the pipeline from source, then adds it to this launch's archive.
        void compile(id<MTLDevice> device, MTLRenderPipelineDescriptor* descriptor,
                     std::function<void(id<MTLRenderPipelineState>, NSError*)> done, Wanted wanted = nullptr);
        void saveArchive(); // on archiveQueue
        std::string archiveReport() const; // with mutex held
        // Libraries by source (hash, length, optimisation): many pipelines
        // differ only in state and share one program pair, and CoD's are up
        // to 370 KB of Metal; each is compiled once. Waiters of a compile in
        // flight are called when it finishes.
        using LibraryKey = std::tuple<std::size_t, std::size_t, bool>;
        // Kept for later pipelines of the same source (another render state), at
        // most libraryLimit, the least recently used let go first: a mission
        // after another made thousands, all kept until now. One let go is
        // compiled again if a pipeline asks for it (Metal's cache may answer).
        struct Kept { id<MTLLibrary> library = nil; std::uint64_t used = 0; };
        std::map<LibraryKey, Kept> libraries;
        static constexpr std::size_t libraryLimit = 1024;
        std::uint64_t libraryTick = 0;
        unsigned librariesDropped = 0;
        // With mutex held.
        id<MTLLibrary> findLibrary(const LibraryKey& key) {
            const auto found = libraries.find(key);
            if (found == libraries.end()) return nil;
            found->second.used = ++libraryTick;
            return found->second.library;
        }
        void keepLibrary(const LibraryKey& key, id<MTLLibrary> library) {
            libraries[key] = {library, ++libraryTick};
            if (libraries.size() <= libraryLimit) return;
            auto oldest = libraries.begin();
            for (auto it = libraries.begin(); it != libraries.end(); ++it)
                if (it->second.used < oldest->second.used) oldest = it;
            libraries.erase(oldest);
            ++librariesDropped;
        }
        using LibraryWaiter = std::function<void(id<MTLLibrary>, NSError*)>;
        struct LibraryBuild {
            std::vector<LibraryWaiter> waiters;
            Wanted wanted;
        };
        std::map<LibraryKey, LibraryBuild> compiling;
        unsigned librariesShared = 0, librariesRequested = 0;
        // At most compileLimit library compiles in flight: hundreds started
        // together (CoD's mission) left the iPhone's compiler service
        // thrashing, each taking a minute. Queued libraries follow draw priority.
        // Pipeline creations stay outside it (counted in pipelinesRunning).
        // Six since compiles go through launchQueue: CoD's next report had 467
        // libraries waiting and 70 pipelines, both stages ten at a time in all.
#if TARGET_OS_OSX
        // A Mac (Apple M-series, shouldMaximizeConcurrentCompilation) builds
        // many at once: with the iPhone's limits Sleeping Dogs' city waited
        // up to 59 s for a pipeline, 437717 draws deferred.
        static constexpr unsigned compileLimit = 16;
#else
        static constexpr unsigned compileLimit = 6;
#endif
        unsigned compilesRunning = 0, pipelinesRunning = 0;
        std::deque<Queued> compileQueue;
        unsigned libraryPriorityStarts = 0;
        // Library compiles and pipeline creations share the compiler service:
        // ten in flight in all, as before, but a freed place goes to a pipeline
        // waiting for creation first (its libraries are done: its draws appear
        // once it is made), then to a library. CoD's mission had 163 pipelines
        // waiting behind four creations while six library compiles went on.
#if TARGET_OS_OSX
        static constexpr unsigned jobLimit = 28;
#else
        static constexpr unsigned jobLimit = 10;
#endif
        // Every compile and pipeline creation is asked from this queue, at
        // user-initiated QoS: Metal's compiler service works at the asking
        // thread's priority, and the asks came from the game's submission
        // thread or Metal's completion queues while the game's threads kept
        // the CPU busy (a pipeline took the iPhone 40 to 160 s, the CI's Mac
        // 0.3 s). Until they are built the scene is not drawn at all.
        dispatch_queue_t launchQueue = dispatch_queue_create("maxps4.metal.compile",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
        void launch(std::function<void()> job) {
            if (!launchQueue) { job(); return; }
            dispatch_async(launchQueue, ^{ job(); });
        }
        void startCompile(std::function<void()> job, Wanted wanted = nullptr) {
            { std::lock_guard<std::mutex> lock(mutex); compileQueue.push_back({std::move(wanted), std::move(job)}); }
            pump();
        }
        // Starts what the limits allow, pipelines first (see jobLimit).
        void pump() {
            std::vector<std::function<void()>> jobs;
            { std::lock_guard<std::mutex> lock(mutex);
              while (compilesRunning + pipelinesRunning < jobLimit) {
                  if (!pipelineQueue.empty() && pipelinesRunning < pipelineLimit) {
                      jobs.push_back(takeNext(pipelineQueue, pipelinePriorityStarts).job);
                      ++pipelinesRunning;
                  } else if (!compileQueue.empty() && compilesRunning < compileLimit) {
                      auto selected = takeNext(compileQueue, libraryPriorityStarts);
                      jobs.push_back([self = shared_from_this(), job = std::move(selected.job), enqueued = selected.enqueued] {
                          const auto started = Clock::now();
                          { std::lock_guard<std::mutex> lock(self->mutex);
                            self->libraryWait.add(started - enqueued); }
                          job();
                      });
                      ++compilesRunning;
                  } else break;
              } }
            for (auto& job : jobs) launch(std::move(job));
        }
        // Pipeline creations have a queue of their own: unbounded, 49 ran at once
        // and the slowest took 70 s (59 built in a session, 756 waiting);
        // sharing the library limit starved them (38 built).
        // Six since they come first (jobLimit): four left a slow one (32 s) holding a quarter of them.
#if TARGET_OS_OSX
        static constexpr unsigned pipelineLimit = 12;
#else
        static constexpr unsigned pipelineLimit = 6;
#endif
        static constexpr bool kUseBinaryArchive = false; // see openArchive
        std::deque<Queued> pipelineQueue;
        unsigned pipelinePriorityStarts = 0;
        struct PipelineTiming {
            unsigned count = 0;
            double total = 0, maximum = 0;
            void add(Clock::duration elapsed) {
                const double seconds = std::chrono::duration<double>(elapsed).count();
                ++count;
                total += seconds;
                if (seconds > maximum) maximum = seconds;
            }
            double mean() const { return count ? total / count : 0; }
        };
        PipelineTiming pipelineWait, pipelineMetal;
        // Library compiles from asking Metal to its answer. The API does not
        // say whether a quick response came from its own cache.
        PipelineTiming libraryWait, libraryMetal;
        unsigned librariesUnder100ms = 0;
        std::multiset<Clock::time_point> pipelineActive;
        void startPipeline(std::function<void()> job, Wanted wanted) {
            { std::lock_guard<std::mutex> lock(mutex); pipelineQueue.push_back({std::move(wanted), std::move(job)}); }
            pump();
        }
        void pipelineDone(Clock::time_point started, Clock::time_point finished) {
            { std::lock_guard<std::mutex> lock(mutex);
              pipelineActive.erase(pipelineActive.find(started));
              pipelineMetal.add(finished - started);
              --pipelinesRunning; }
            pump();
        }
        void compileDone() {
            { std::lock_guard<std::mutex> lock(mutex); --compilesRunning; }
            pump();
        }
    };
    std::shared_ptr<AsyncPipelines> async_ = std::make_shared<AsyncPipelines>();
    bool deferred_ = false; // the last pipeline() call left its draw to a pending build
    bool untranslated_ = false; // the last pipeline() call met a program it cannot translate
    std::set<std::pair<std::uint64_t, std::uint64_t>> untranslatedPrograms_; // (VS, PS)
    std::string lastDispatchNote_;
    // `dirty`: the kernel's stored pages of `buffer`, one bit per 4 KiB (gcnMetalComputeEntry).
    struct PendingGuestWrite { std::uint64_t address, size, offset; id<MTLBuffer> buffer; id<MTLBuffer> dirty; };
    std::vector<PendingGuestWrite> pendingGuestWrites_;
    bool flushWanted_ = false;
    // Whether [base, base + size) meets a pending store; if so flushWanted_ is set.
    // `inPlace`: the reader binds this range in place (a no-copy buffer over
    // guest memory), after computeFence_: stores made in place need no wait then.
    bool pendingOverlap(std::uint64_t base, std::uint64_t size, bool inPlace = false);
    // Kernels storing in place update it; later passes of the same command
    // buffer wait for it before reading (their buffers alias guest memory
    // under other MTLBuffer objects, which Metal's tracking does not order).
    id<MTLFence> computeFence_ = nil;
    id<MTLCommandBuffer> fencedCommands_ = nil;
public:
    unsigned readsInPlace = 0; // draws and kernels reading in place what a kernel stored, without a wait
private:
    static MTLCompileOptions* compileOptions();
    std::map<std::pair<std::uint64_t, std::uint32_t>, id<MTLComputePipelineState>> kernels_;
    std::map<std::pair<std::uint64_t, std::uint32_t>, std::string> kernelFailures_; // a program that cannot be a kernel: its error, once
    // Kernels using LDS (GCNTranslation::lds), with its size in bytes (from
    // COMPUTE_PGM_RSRC2.LDS_SIZE, 512-byte units): threadgroup memory 0.
    std::map<std::pair<std::uint64_t, std::uint32_t>, unsigned> ldsKernels_;
    std::set<std::pair<std::uint64_t, std::uint32_t>> voteKernels_; // of those, with their votes in device memory
    id<MTLComputePipelineState> kernel(const PM4Dispatch& dispatch);
    // 0: not a fill; 1: Gnmx's table fill; 2: a fill with one value from a constant buffer.
    int fillProgram(std::uint64_t address);
    bool fillDispatch(const PM4Dispatch& dispatch, id<MTLCommandBuffer> commands);
    id<MTLLibrary> library(const std::string& source, MTLCompileOptions* options = nil);
    // asyncPipelines: a kernel built for size now, its default build queued after
    // the pipeline upgrades (AsyncPipelines::defaults) to replace it.
    void upgradeKernel(std::pair<std::uint64_t, std::uint32_t> key, const std::string& source);
    std::map<std::uint64_t, Target> targets_;
    std::vector<std::uint64_t> listed_;
    id<MTLBuffer> visibility_ = nil;
    unsigned visibilityCount_ = 0;
    bool details_ = true;
    void startVisibility() {
        visibility_ = details_ ? [device_ newBufferWithLength:8 * 64 options:MTLResourceStorageModeShared] : nil;
        if (visibility_) std::memset(visibility_.contents, 0, 8 * 64);
        visibilityCount_ = 0;
    }
    void listProgram(const char* stage, std::uint64_t address, const std::uint32_t* user, unsigned userCount, bool always = false);
    std::string programWords(const char* stage, std::uint64_t address, const std::uint32_t* user, unsigned userCount) const;
    bool batching_ = false;
    id<MTLRenderCommandEncoder> encoder_ = nil;
    id<MTLCommandBuffer> commands_ = nil;
    id<MTLTexture> attachment_ = nil;
    id<MTLTexture> moreAttachments_[7] = {}; // colour targets 1-7 of the open encoder
    // A draw without colour nor pixel program (a light's stencil mark) on the
    // open pass's depth buffer is drawn in that pass, its colour targets kept
    // with nothing written: ride_ holds their formats (slot 0, then 1-7), for
    // its pipeline. A separate pass stored and loaded the lit target again
    // for each of the city's lights.
    id<MTLBuffer> indexArena_ = nil; // this command buffer's indices (indexed draws)
    id<MTLCommandBuffer> indexOwner_ = nil;
    std::size_t indexUsed_ = 0;
    unsigned drawsInPass_ = 0; // draws in the open pass (MAXPS4_LABEL_PASSES)
    struct HeldIndices { id<MTLBuffer> buffer; id<MTLCommandBuffer> owner; };
    std::vector<HeldIndices> indexPool_;
    id<MTLBuffer> indexBufferFor(std::size_t bytes, id<MTLCommandBuffer> commands);
    bool clearStencilInPass(unsigned value);
    std::map<std::string, id<MTLRenderPipelineState>> stencilClearPipelines_;
    id<MTLLibrary> stencilClearLibrary_ = nil;
    id<MTLDepthStencilState> stencilClearState_ = nil;
    bool riding_ = false;
    MTLPixelFormat ride_[8] = {};
    std::string rideKey() const {
        if (!riding_) return std::string();
        std::string key = "|ride";
        for (const auto f : ride_) key += ":" + std::to_string(unsigned(f));
        return key;
    }
public:
    unsigned drawsInColourPass = 0; // colourless draws kept in an open colour pass (riding_)
    unsigned stencilClearsInPass = 0; // stencil clears drawn in the open pass (clearStencilInPass)
private:
    id<MTLTexture> drawingMore_[7] = {};     // colour targets 1-7 of the draw being encoded
    // `free`: its owner completed (checked once, Metal's status is a message send).
    // Pooled upload buffers by length, each length's in submission order:
    // command buffers finish in order, so only the oldest needs checking.
    struct Upload { id<MTLBuffer> buffer; id<MTLCommandBuffer> owner; };
    std::map<std::size_t, std::deque<Upload>> uploads_;
    std::size_t uploadCount_ = 0;
    std::uint64_t pooledBytes_ = 0;
    id<MTLBuffer> uploadBuffer(std::size_t bytes, id<MTLCommandBuffer> commands);
    id<MTLBuffer> emptyDrawBuffer_ = nil; // Immutable binding for draws with no private upload.
    // Ranges of at least sharedRangeBytes get one of the shader's GCN_SLOTS
    // buffers (buffer(5) up), copied once per command buffer: the draws of a
    // submission sampling one atlas share its copy.
    static constexpr unsigned slotCount = 6;
    // Guest memory written by the command stream or the renderer (DMA_DATA,
    // fills, compute results written back): a count, so that a copy taken
    // before tells it may be stale.
    std::uint64_t guestWrites_ = 0;
    std::vector<std::uint8_t> compare_; // guest bytes read by sameGuest (no hostView)
    // This command buffer's arena: the small ranges of its draws, each copied
    // once (by guest base and size, at its offset) while no kernel stored.
    static constexpr std::uint64_t arenaBytes = 8ull << 20;
    id<MTLCommandBuffer> arenaOwner_ = nil;
    id<MTLBuffer> arena_ = nil;
    std::uint64_t arenaUsed_ = 0, arenaWrites_ = 0;
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint64_t> arenaRanges_;
    // Linear texture views by buffer, offset, format, size and row pitch, for
    // the command buffer `viewsOwner_` (nativeTexture).
    using ViewKey = std::tuple<void*, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t>;
    std::map<ViewKey, id<MTLTexture>> views_;
    id<MTLCommandBuffer> viewsOwner_ = nil;
    bool sameGuest(std::uint64_t address, const std::uint8_t* copy, std::uint64_t size);
    // The command buffer and guest write count of the last draw scan: a draw
    // with the same scan inputs (PM4ResourceScanner::sameDraw) takes its results.
    id<MTLCommandBuffer> scanCommands_ = nil;
    std::uint64_t scanWrites_ = 0;
    const std::vector<PM4Range>& scanDraw(const PM4Draw& d, id<MTLCommandBuffer> commands, bool pixel);
    static constexpr std::uint64_t sharedRangeBytes = 1ull << 20;
    static constexpr std::uint64_t sharedImageBytes = 64ull << 10; // An image's range, with hostView.
    struct Shared { id<MTLBuffer> buffer; std::uint64_t offset; }; // the range's first byte in `buffer`
    std::map<std::pair<std::uint64_t, std::uint64_t>, Shared> shared_;
    std::set<std::pair<std::uint64_t, std::uint64_t>> inPlace_; // Guest ranges the GPU reads directly.
    std::set<std::uint64_t> costly_;
    // `checked`: when its guest memory was last sampled for changes, again
    // after `wait` ms (doubled each time it is unchanged, up to 2 s);
    // `bytes`: its decoded size.
    struct Decoded { id<MTLTexture> texture; std::uint64_t mark, batch; std::chrono::steady_clock::time_point checked; std::uint64_t bytes; unsigned wait = 250; };
    unsigned decodedChecks = 0; // samplings of a kept texture's guest memory
    std::uint64_t batchSerial_ = 0;
    using DecodedKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
    std::map<DecodedKey, Decoded> bc7Textures_;
    std::uint64_t decodedBytes_ = 0;
    // A decoded texture still current (nil otherwise, with its memory's mark).
    id<MTLTexture> decodedTexture(const DecodedKey& key, std::uint64_t base, std::uint64_t bytes, std::uint64_t& mark);
    void keepDecoded(const DecodedKey& key, id<MTLTexture> texture, std::uint64_t mark, std::uint64_t bytes);
public:
    double textureMs = 0; unsigned texturesDecoded = 0;
    // BC images given to the GPU as blocks (of texturesDecoded), not decoded.
    unsigned texturesKeptCompressed = 0;
    // Tests: decode BC on the CPU even where the GPU samples it.
    bool decodeBC = false;
private:
    int bcSampled_ = -1; // supportsBCTextureCompression, asked once.
    MTLPixelFormat bcFormat(unsigned dfmt, bool snorm);
    id<MTLTexture> bc7Texture(std::uint64_t base, std::uint64_t width, std::uint64_t height, std::uint64_t pitch, unsigned dfmt, bool snorm = false,
                              unsigned tiling = 13);
    id<MTLTexture> thinTexture(std::uint64_t base, std::uint64_t width, std::uint64_t height, std::uint64_t pitch, unsigned dfmt,
                               MTLPixelFormat format, unsigned pixelBytes, unsigned tiling = 13);
    // A 3D image (T# TYPE 10): its slices side by side in one 2D texture, as
    // gcn_native_sample3 samples it; tile mode 19 (thick), linear or 2D tilings.
    id<MTLTexture> volumeTexture(std::uint64_t base, std::uint64_t width, std::uint64_t height, std::uint64_t depth, std::uint64_t pitch,
                                 unsigned dfmt, MTLPixelFormat format, unsigned pixelBytes, unsigned tiling);
    // The Metal format a T#'s DFMT/NFMT reads as through texture2d<float>
    // (unorm or float only), and its bytes per pixel; Invalid when none.
    MTLPixelFormat nativeFormat(unsigned dfmt, unsigned nfmt, unsigned& pixelBytes) const;
    unsigned nativeBound_ = 0, nativeFiltered_ = 0; // Of the draw being encoded.
    // Native argument buffers of this command buffer and what they hold:
    // draws binding the same textures share one, consecutive or not (a
    // material's draws between other passes), up to nativeBindingsMax, the
    // one used last tried first.
    struct NativeBinding {
        id<MTLTexture> images[8] = {};
        id<MTLSamplerState> samplers[8] = {};
        std::array<std::uint32_t, 8> descriptors[8] = {};
        std::array<std::uint32_t, 4> samplerWords[8] = {};
        unsigned enabled = 0;
        id<MTLBuffer> arguments = nil;
    } lastNative_; // the one the last draw bound (the report's screen-pass probe reads it)
    static constexpr std::size_t nativeBindingsMax = 64;
    std::vector<NativeBinding> nativeBindings_;
    std::size_t nativeBindingLast_ = 0, nativeBindingNext_ = 0;
    id<MTLCommandBuffer> nativeBindingsOwner_ = nil;
    // Textures given to useResource in the encoder `usedEncoder_` (held, so
    // that a later encoder never has its address): once per encoder is enough.
    id<MTLRenderCommandEncoder> usedEncoder_ = nil;
    std::unordered_set<const void*> usedTextures_;
    std::map<std::uint64_t, int> fillPrograms_;
    std::map<std::uint32_t, id<MTLBuffer>> fills_; // Immutable, by fill value.
    id<MTLCommandBuffer> sharedOwner_ = nil;
    // Large ranges a kernel reads and stores in place (dispatch): guest
    // memory itself through hostView, page aligned, one buffer per range and
    // command buffer. No copy in (CoD's skinning kernels copied a 26 MB
    // vertex buffer each, 385 GB in a session) and nothing to write back.
    std::map<std::pair<std::uint64_t, std::uint64_t>, Shared> hostRanges_;
    id<MTLCommandBuffer> hostOwner_ = nil;
    Shared hostRange(std::uint64_t base, std::uint64_t size, id<MTLCommandBuffer> commands);
    void endPass(id<MTLRenderCommandEncoder> encoder, id<MTLCommandBuffer> commands);
    unsigned computeRangesInPlace = 0;
public:
    unsigned computeInPlace() const { return computeRangesInPlace; }
private:
    Shared sharedRange(std::uint64_t base, std::uint64_t size, bool texture, id<MTLCommandBuffer> commands);
    // Guest [address, address + size) into `out`; unreadable pages read as zero.
    void copyGuest(std::uint64_t address, std::uint8_t* out, std::uint64_t size) const;
    // `format` MTLPixelFormatInvalid: no colour attachment (a depth-only draw).
    id<MTLRenderPipelineState> pipeline(const PM4Draw& draw, MTLPixelFormat format, MTLPixelFormat depth);
    id<MTLRenderPipelineState> findPipeline(const PM4Draw& draw, MTLPixelFormat format, MTLPixelFormat depth, bool& depthOnly);
    // What findPipeline keys a draw's pipeline by, raw (pipeline()'s cache).
    struct PipelineInputs {
        std::uint64_t vs, ps;
        std::uint32_t words[10]; // fetch SGPRs, PS input address, formats, blend, mask, primitive, point size, colour
        std::uint32_t inputCntl[32];
        std::uint32_t more[7][5]; // colour targets 1-7: base, format, mask, blend
        std::uint32_t spare;      // no padding: compared with memcmp
    };
    struct LastPipeline {
        PipelineInputs inputs{};
        unsigned readyAdds = 0; // AsyncPipelines::readyAdds when found
        bool depthOnly = false;
        id<MTLRenderPipelineState> state = nil;
    } lastPipeline_;
    // `ranges`: (guest start, length, buffer offset) triples; none for the guest
    // window. An offset's bits 48 and up select slots[n - 1] instead of `memory`.
    id<MTLTexture> nativeTexture(const std::array<std::uint32_t, 8>& t, id<MTLBuffer> memory, id<MTLBuffer> const* slots,
                                 const std::uint64_t* ranges, unsigned rangeCount, id<MTLTexture> drawing);
    // The Metal sampler for S# `s` (cached), nil when Metal's cannot match it.
    std::map<std::array<std::uint32_t, 4>, id<MTLSamplerState>> samplers_;
    id<MTLSamplerState> nativeSampler(const std::array<std::uint32_t, 4>& s);
    bool fail(const std::string& message) { error = message; return false; }
};
} // namespace maxps4::gpu
#endif
