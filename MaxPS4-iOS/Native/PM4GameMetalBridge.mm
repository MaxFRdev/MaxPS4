#import "PM4GameMetalBridge.h"
#include "PM4MetalRenderer.h"
#include "PM4Capture.hpp"
#include "PM4DiagnosticCadence.hpp"
#include <mach/mach_time.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>
#include <memory>
#include <map>
#include <mutex>
#include <chrono>

using namespace maxps4::gpu;
namespace {
// A steady clock on mach_absolute_time (read from the commpage): steady_clock
// went through clock_gettime and mach_continuous_time, which with the
// renderer's watches were about 5% of the submission thread in game.
struct Clock {
    using duration = std::chrono::nanoseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<Clock>;
    static time_point now() noexcept {
        static const mach_timebase_info_data_t base = [] { mach_timebase_info_data_t b{}; mach_timebase_info(&b); if (!b.denom) b = {1, 1}; return b; }();
        const std::uint64_t ticks = mach_absolute_time();
        return time_point(duration(rep(ticks / base.denom * base.numer + ticks % base.denom * base.numer / base.denom)));
    }
};
double elapsedMs(Clock::time_point started) {
    return std::chrono::duration<double, std::milli>(Clock::now() - started).count();
}
double gpuMs(id<MTLCommandBuffer> command) {
    return command.GPUStartTime > 0 && command.GPUEndTime >= command.GPUStartTime
        ? (command.GPUEndTime - command.GPUStartTime) * 1000 : -1;
}
NSString* gpuText(double ms) { return ms < 0 ? @"n/d" : [NSString stringWithFormat:@"%.2f", ms]; }
// Disabled by default: this is a fixed-size distribution, not per-frame log
// traffic. Recording it neither waits for the GPU nor acquires a drawable.
struct FrameTimingSamples {
    static constexpr size_t capacity = 120;
    std::array<double, capacity> submit{}, encode{}, throttle{}, gpu{};
    size_t cpuCount = 0, cpuNext = 0, gpuCount = 0, gpuNext = 0;
    uint64_t gpuUnavailable = 0;
    void clear() { cpuCount = cpuNext = gpuCount = gpuNext = gpuUnavailable = 0; }
    void recordCPU(double submitMs, double encodeMs, double throttleMs) {
        submit[cpuNext] = submitMs; encode[cpuNext] = encodeMs; throttle[cpuNext] = throttleMs;
        cpuNext = (cpuNext + 1) % capacity; cpuCount = std::min(cpuCount + 1, capacity);
    }
    void recordGPU(double gpuMs) {
        if (gpuMs < 0) { ++gpuUnavailable; return; }
        gpu[gpuNext] = gpuMs; gpuNext = (gpuNext + 1) % capacity;
        gpuCount = std::min(gpuCount + 1, capacity);
    }
    static double percentile(const std::array<double, capacity>& values, size_t count, double p) {
        if (!count) return -1;
        std::array<double, capacity> sorted = values;
        std::sort(sorted.begin(), sorted.begin() + count);
        return sorted[std::min(count - 1, size_t(std::ceil((count - 1) * p)))];
    }
    std::string text() const {
        if (!cpuCount) return "\nMetal frame timing: collecting samples";
        char out[512];
        std::snprintf(out, sizeof out,
            "\nMetal frame timing (last %zu batches): submit p50/p95/p99 %.2f/%.2f/%.2f ms"
            " · encode %.2f/%.2f/%.2f ms · queue cap %.2f/%.2f/%.2f ms"
            "\nGPU (last %zu completed commands): %.2f/%.2f/%.2f ms%s",
            cpuCount, percentile(submit, cpuCount, .50), percentile(submit, cpuCount, .95), percentile(submit, cpuCount, .99),
            percentile(encode, cpuCount, .50), percentile(encode, cpuCount, .95), percentile(encode, cpuCount, .99),
            percentile(throttle, cpuCount, .50), percentile(throttle, cpuCount, .95), percentile(throttle, cpuCount, .99),
            gpuCount, percentile(gpu, gpuCount, .50), percentile(gpu, gpuCount, .95), percentile(gpu, gpuCount, .99),
            gpuUnavailable ? " · unavailable timestamps" : "");
        return out;
    }
};
// The GPU slows down with heat on a fanless Mac or an iPhone: measurements
// are only comparable at the same state (NSProcessInfo.thermalState).
NSString* thermalText() {
    switch (NSProcessInfo.processInfo.thermalState) {
    case NSProcessInfoThermalStateNominal: return @"normal";
    case NSProcessInfoThermalStateFair: return @"tiède";
    case NSProcessInfoThermalStateSerious: return @"chaud (bridé)";
    case NSProcessInfoThermalStateCritical: return @"critique";
    }
    return @"inconnu";
}
struct GameMetalState {
    std::mutex mutex;
    GCNMemory memory;
    PM4DrawStats stats;
    PM4DrawCollector collector;
    PM4MetalRenderer renderer;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    // Completion handlers only hop here: they need the lock, and a submission
    // can wait for the GPU holding it (flushComputeWrites), while Metal may not
    // finish that work until the handlers of earlier command buffers return.
    dispatch_queue_t completions = dispatch_queue_create("maxps4.metal.completions", DISPATCH_QUEUE_SERIAL);
    id<MTLSharedEvent> displayEvent;
    std::atomic<uint64_t> displayEventValue{0};
    std::string error;
    std::string drawRefusal;
    // Keep at most two render submissions ahead of the GPU. Metal preserves
    // queue order; upload buffers remain owned by their command buffers.
    std::deque<id<MTLCommandBuffer>> inflight;
    double encodeMs = 0, waitMs = 0, throttleMs = 0, renderGpuMs = -1, copyMs = 0, copyGpuMs = -1;
    // Display copies: flipped buffers found among the colour targets or not
    // (then what the game shows was never drawn by Metal), and the last one.
    unsigned shown = 0, absent = 0;
    uint64_t lastShown = 0, otherShown = 0; // The last flipped buffer, and the one before it.
    // Display copies, reused in turn (a new 8 MB texture every frame cost
    // milliseconds of CPU): three, as a swap chain, while their size holds.
    id<MTLTexture> displayRing[3] = {nil, nil, nil};
    unsigned displayNext = 0;
    // Compute dispatches run as kernels, or refused (and skipped) with the last reason.
    unsigned computeRun = 0, computeRefused = 0;
    std::map<std::string, unsigned> computeReasons; // refusals by reason (addresses removed)
    // Waits for compute results inside submissions, and how long batches took.
    unsigned barriers = 0, batchBarriers = 0, mostBarriers = 0, batches = 0, slowBatches = 0;
    uint64_t emptyMetalSubmissions = 0;
    double barrierMs = 0;
    // Where the submissions' time goes: the whole collector pass, and inside
    // it the draw and dispatch callbacks (encoding, copies, waits included).
    double executeMs = 0, drawCallMs = 0, dispatchCallMs = 0;
    // Inside "lecture des commandes" (the collector's own time): its reads of
    // guest memory (index buffers, indirect buffers, DMA sources), and the
    // compute stores written back when a submission ends. `inCallback`:
    // reads during a draw or dispatch callback are the renderer's, not counted.
    double commandReadMs = 0, endFlushMs = 0;
    std::uint64_t commandReads = 0, commandReadBytes = 0;
    int inCallback = 0;
    bool collecting = false; // inside collector.execute (the submission thread, under `mutex`)
    // Draws held back to be scanned together (PM4MetalRenderer::prescan),
    // encoded before any guest write a packet makes (DMA_DATA) and any dispatch.
    std::function<void()> beforeGuestWrite;
    std::vector<PM4Draw> heldDraws;
    // A capture (PM4Capture.hpp): armed until the next displayed frame, then
    // recording until `captureFrames` more were displayed. Under `mutex`.
    std::unique_ptr<PM4CaptureWriter> capture;
    // Reads, during a capture, what every draw's programs read (descriptors,
    // scalar tables), as the renderer does only for the draws it encodes.
    // Its lanes' stores are dropped, as the renderer's scanner's are.
    GCNMemory captureScanMemory{[this](uint64_t a, void* d, size_t n) { return memory.read(a, d, n); },
                                [](uint64_t, const void*, size_t) { return true; }};
    std::unique_ptr<PM4ResourceScanner> captureScanner;
    std::string capturePath, captureState;
    unsigned captureFrames = 0, captureFlips = 0;
    bool captureArmed = false;
    MaxPS4GameMemoryReader captureReader = nil;
    void endCapture(const std::string& why) {
        if (!capture) return;
        if (!why.empty()) capture->note(why);
        const bool ok = capture->ok();
        const double megabytes = double(capture->bytes()) / (1 << 20);
        capture->close();
        capture.reset();
        captureScanner.reset();
        char text[160];
        std::snprintf(text, sizeof text, "%s%.1f Mo, %u images%s%s", ok ? "terminée : " : "échouée (écriture) : ", megabytes, captureFlips,
                      why.empty() ? "" : " · ", why.c_str());
        captureState = text;
    }
    // Before the renderer sees it (it may wait for its pipeline, or be left
    // out after a refused draw): the draw's whole programs and what they read.
    void captureDraw(const PM4Draw& d) {
        if (!capture || !captureScanner) return;
        capture->program(d.vs);
        capture->program(d.ps);
        if (d.vsUserCount >= 2) capture->program(std::uint64_t(d.vsUser[0]) | std::uint64_t(d.vsUser[1]) << 32); // fetch shader
        captureScanner->scan(d);
    }
    void captureDispatch(const PM4Dispatch& c) {
        if (!capture || !captureScanner) return;
        capture->program(c.program);
        captureScanner->scan(c);
    }
    std::string programCosts; // GPU time per pixel program in the last timed batch.
    Clock::time_point nextTiming{};
    bool programProfiling = false;
    uint64_t profiledDraws = 0;
    bool frameTimingProfiling = false;
    uint64_t frameTimingGeneration = 0;
    FrameTimingSamples frameTimings;
    std::string computeError;
    // The draws of the last batch that had any, and the centre pixel of the
    // last displayed image (its four bytes in texture order).
    std::string lastDraws;
    PM4DiagnosticCadence detailCadence;
    uint64_t detailedBatches = 0;
    uint32_t centre = 0;
    // Diagnostic pixel copies are not needed for presentation. Sample the
    // first successful copy and every 60th thereafter, under mutex.
    unsigned displayProbeCountdown = 0;
    uint64_t displayProbeCopies = 0;
    std::string targetPixels; // the centre pixel of every colour target
    std::string samples;      // visibility results of the last batch's draws
    bool centreBGRA = false;
    bool nativeTextures;
    // Where the submission in progress is, read without the lock by the live
    // report: 0 none, 1 waiting for the previous one's GPU work, 2 waiting for
    // the lock, 3 encoding draw `phaseDraw` (PS `phasePS`), 4 committing,
    // 5 waiting for compute work, 6 writing its results to guest memory.
    std::atomic<int> phase{0};
    std::atomic<long long> phaseSince{0};
    std::atomic<unsigned> phaseDraw{0};
    std::atomic<unsigned long long> phasePS{0};
    void enter(int p) { phase = p; phaseSince = Clock::now().time_since_epoch().count(); }
    // The report (thousands of lines with program listings) was rebuilt on
    // every submission and every displayed frame, under the lock: ~12 ms a
    // frame. It is rebuilt at most every 250 ms, and at once after a failure.
    Clock::time_point reportAt{};
    bool reportDue() {
        const auto now = Clock::now();
        if (error.empty() && now - reportAt < std::chrono::milliseconds(250)) return false;
        reportAt = now; return true;
    }
    // The report's C++ strings hold UTF-8 (accents, "·"): %s read them in the
    // system's C string encoding and printed "test√©s"; they go through %@.
    static NSString* U(const std::string& text) { return [NSString stringWithUTF8String:text.c_str()] ?: @""; }
    NSString* report() const {
        const unsigned* m = renderer.nativeMisses;
        NSString* native = nativeTextures ? [NSString stringWithFormat:
            @"\nTextures natives : %u dessins, %u textures (%u images rendues par le GPU, %u liaisons réutilisées) · refus : %u sans T#, %u format, %u hors plage, %u alignement, %u vue Metal%@%@",
            renderer.nativeDraws, renderer.nativeViews, renderer.targetReads, renderer.nativeArgumentsShared, m[0], m[1], m[2], m[3], m[4],
            renderer.nativeLastMiss.empty() ? @"" : @"\nDernier refus : ", U(renderer.nativeLastMiss)] : @"";
        native = [NSString stringWithFormat:@"\nLots avec diagnostics détaillés : %llu (au plus un par seconde)%@", (unsigned long long)detailedBatches, native];
        native = [NSString stringWithFormat:@"\nSoumissions sans tampon Metal : %llu%@", (unsigned long long)emptyMetalSubmissions, native];
        {
            std::string ends;
            for (std::size_t k = 0; k < renderer.passEnds.size(); ++k)
                if (renderer.passEnds[k]) ends += " · " + std::to_string(renderer.passEnds[k]) + " " + PM4MetalRenderer::passEndNames[k];
            if (renderer.stencilClearsInPass) ends += " · " + std::to_string(renderer.stencilClearsInPass) + " effacements de stencil dans la passe ouverte";
            if (renderer.drawsInColourPass) ends += " · " + std::to_string(renderer.drawsInColourPass) + " dessins sans couleur gardés dans la passe ouverte";
            if (!ends.empty()) native = [NSString stringWithFormat:@"\nPasses fermées par%@%@", U(ends), native];
            if (renderer.scaledDraws || renderer.resamples || renderer.resampleRefused)
                native = [NSString stringWithFormat:@"\nRendu réduit : %u dessins, %u mises à l'échelle, %u cibles remises en taille jeu, %u refus, %u profondeurs d'une autre échelle%@",
                          renderer.scaledDraws, renderer.resamples, renderer.unscaled, renderer.resampleRefused, renderer.depthScaleMismatch, native];
        }
        const std::string refusal = renderer.pipelineError();
        const std::string pending = renderer.pipelineStatus();
        native = [NSString stringWithFormat:@"\nPipelines : %u construits, %u remplacés, %u en cours, %u refusés · %u dessins reportés · %u dessins de profondeur sans programme pixel (%u programmes non traduits) · traduction GCN %.0f ms, %u réutilisées, %u remises à plus tard%@ · lectures directes %u sur %u%@%@%@%@",
            renderer.pipelinesBuilt, renderer.pipelinesReplaced, renderer.pipelinesPending(), renderer.pipelinesRefused(), renderer.drawsDeferred, renderer.depthOnlyShared, renderer.depthOnlyUntranslated,
            renderer.translateMs, renderer.translationsReused, renderer.translationsPutOff,
            renderer.encodedDraws ? [NSString stringWithFormat:@"\nCoût CPU par dessin : %.0f µs (analyse %.0f µs : %u dessins sur celle du précédent, %u sur une image précédente (%u périmées, %u vidages), %u sans programme pixel, %u voies relancées, copies %.0f µs : %.1f Ko en %.1f plages par dessin (%.1f Ko d'images ; %u plages d'images lues nativement sans copie, %.1f Ko par dessin), %u sans copie, %u plages reprises d'un dessin précédent (comparaison %.0f µs, %.1f Ko), nouveaux buffers %.0f µs, textures décodées %.0f µs : %u dont %u gardées en BC, pipelines %.0f µs : %u dessins sur celui du précédent, textures natives %.0f µs : recherche %.0f ms, %u vues linéaires, %u reprises) sur %u dessins, %.1f s en tout",
                1000 * renderer.encodeMs / renderer.encodedDraws, 1000 * renderer.scanMs / renderer.encodedDraws, renderer.scansReused, renderer.scansRecalled(), renderer.scansRecallStale(), renderer.scanRecallClears(), renderer.scansWithoutPixel, renderer.scanLanesAgain(),
                1000 * renderer.copyMs / renderer.encodedDraws, double(renderer.copiedBytes) / 1024 / renderer.encodedDraws,
                double(renderer.copiedRanges) / renderer.encodedDraws, double(renderer.copiedImageBytes) / 1024 / renderer.encodedDraws,
                renderer.rangesServedNatively, double(renderer.nativeSkippedBytes) / 1024 / renderer.encodedDraws,
                renderer.copiesReused, renderer.rangesKeptInArena, 1000 * renderer.compareMs / renderer.encodedDraws,
                double(renderer.comparedBytes) / 1024 / renderer.encodedDraws, 1000 * renderer.allocateMs / renderer.encodedDraws,
                1000 * renderer.textureMs / renderer.encodedDraws, renderer.texturesDecoded, renderer.texturesKeptCompressed,
                1000 * renderer.pipelineMs / renderer.encodedDraws, renderer.pipelinesRecalled, 1000 * renderer.nativeMs / renderer.encodedDraws,
                renderer.nativeLookupMs, renderer.nativeViewsMade, renderer.nativeViewsReused,
                renderer.encodedDraws, renderer.encodeMs / 1000] : @"",
            renderer.scalarLoadsDirect, renderer.scalarLoadsAll,
            U(refusal.empty() ? "" : " · dernier refus : "), U(refusal), U(pending), native];
        if (renderer.untranslatedDraws)
            native = [NSString stringWithFormat:@"\nProgrammes non traduits : %u dessins écartés · dernier : %@ · par raison :%@%@",
                renderer.untranslatedDraws, U(renderer.lastUntranslated), U(renderer.untranslatedSummary()), native];
        native = [NSString stringWithFormat:@"\nSoumissions : %.0f ms en tout · lecture des commandes %.0f ms (dont lectures de la mémoire du jeu %.0f ms : %llu, %.0f Mio ; stockages des calculs rendus en fin de lot %.0f ms) · dessins %.0f ms · calculs %.0f ms (attentes comprises : analyse des ressources %.0f ms, remplissages %.0f ms, kernels %.0f ms, zones partagées %.0f ms, copies %.0f ms)%@",
            executeMs, std::max(0.0, executeMs - drawCallMs - dispatchCallMs), commandReadMs, (unsigned long long)commandReads,
            double(commandReadBytes) / (1 << 20), endFlushMs, drawCallMs, dispatchCallMs,
            renderer.dispatchScanMs, renderer.dispatchFillMs, renderer.dispatchKernelMs, renderer.dispatchPlaceMs, renderer.dispatchCopyMs, native];
        native = [NSString stringWithFormat:@"\nBarrières compute : %u (%u au plus par lot, %u pour une lecture, %u lectures en place sans attente) · remplissages %u (%u refus%@%@) · attente GPU %.0f ms · entrée %.0f ms (%.0f Mio, %u zones en place, %.0f Mio de cibles non copiés) · sortie %.0f ms (%.0f Mio) · lots : %u, dont %u de plus de 33 ms%@%@%@",
            barriers, mostBarriers, renderer.flushesWanted, renderer.readsInPlace, renderer.fillsDone, renderer.fillsRefused, U(renderer.fillRefusal.empty() ? "" : ", dernier : "), U(renderer.fillRefusal), barrierMs, renderer.dispatchCopyMs, double(renderer.dispatchCopyBytes) / (1 << 20), renderer.computeInPlace(),
            double(renderer.targetBytesNotCopied) / (1 << 20), renderer.writebackMs, double(renderer.writebackBytes) / (1 << 20), batches, slowBatches,
            U(programCosts.empty() ? "" : "\nGPU par programme, un lot :"), U(programCosts), native];
        native = [NSString stringWithFormat:@"\nDerniers dessins dans l'image affichée 0x%llx :%@%@",
            (unsigned long long)lastShown, U(renderer.drawsInto(lastShown)), native];
        if (renderer.coalescedDraws || renderer.rangeRefusedDraws)
            native = [NSString stringWithFormat:@"\nDessins de plus de 16 zones mémoire : %u avec zones jointes, %u écartés (plus de 8 Mio à copier en trop)%@",
                renderer.coalescedDraws, renderer.rangeRefusedDraws, native];
        if (renderer.nativeOnlyPrograms)
            native = [NSString stringWithFormat:@"\nProgrammes sans échantillonnage logiciel (%zu échantillons ou plus) : %u%@",
                renderer.manySamples, renderer.nativeOnlyPrograms, native];
        native = [NSString stringWithFormat:@"\nSondes de remplissage : %u%@", renderer.fillProbeRequests, native];
        if (const std::string probes = renderer.gpuProbes(); !probes.empty())
            native = [NSString stringWithFormat:@"\nPixel central lu sur le GPU après chaque dessin (octets de la texture) :%@%@", U(probes), native];
        if (!renderer.fades.empty()) {
            std::string fades;
            for (const auto& line : renderer.fades) fades += line;
            native = [NSString stringWithFormat:@"\nQuads plein écran au fil du temps :%@%@", U(fades), native];
        }
        if (otherShown)
            native = [NSString stringWithFormat:@"\nDerniers dessins dans l'image affichée avant 0x%llx :%@%@",
                (unsigned long long)otherShown, U(renderer.drawsInto(otherShown)), native];
        // What most likely keeps the image from showing, first: the rest of the
        // report is hundreds of lines.
        std::string summary;
        auto point = [&](const std::string& text) { summary += "\n  - " + text; };
        if (renderer.pipelinesPending() > 50 || renderer.drawsDeferred > 10000)
            point("compilation Metal en retard : " + std::to_string(renderer.pipelinesPending()) + " pipelines en attente, " +
                  std::to_string(renderer.drawsDeferred) + " dessins reportés (la scène manque tant qu'ils compilent)");
        if (renderer.untranslatedDraws)
            point(std::to_string(renderer.untranslatedDraws) + " dessins écartés, programme non traduit : " + renderer.lastUntranslated);
        if (computeRefused) {
            std::string reasons;
            for (const auto& [why, count] : computeReasons) reasons += "\n      " + std::to_string(count) + " × " + why;
            point(std::to_string(computeRefused) + " calculs refusés, par raison :" + reasons);
        }
        if (const std::string lost = stats.ignoredReport(); !lost.empty()) point("paquets PM4 sans effet" + lost);
        if (targetPixels.find(" 224 7 63 252") != std::string::npos || targetPixels.find(" 0 126 0 126") != std::string::npos)
            point("une cible contient des NaN (une passe a lu des constantes ou une image à zéro)");
        if (renderer.rangeRefusedDraws) point(std::to_string(renderer.rangeRefusedDraws) + " dessins écartés : trop de mémoire à copier");
        if (!error.empty()) point("rendu arrêté : " + error);
        NSString* head = summary.empty() ? @"" : [NSString stringWithFormat:@"À regarder d'abord :%@\n", U(summary)];
        return [head stringByAppendingString:[NSString stringWithFormat:@"Metal : %u dessins, %u rendus, %u échecs, %u passes, %u buffers créés, %u réutilisés, %u grandes zones partagées (%u lues sans copie) · %llu Mio alloués par Metal\nIgnorés : %u dessins sans cible couleur · %zu cibles\nCalculs : %u reçus, %u exécutés, %u sans effet visible, %u refusés%@%@ · %u kernels (%u avec LDS, %u optimisés ensuite, premières compilations attendues %.1f s, au plus %.1f s) · %u images synchronisées · dernier : %@\nSondes de copie : %llu (dernier échantillon, une image sur 60 au plus)\nPixel central affiché : R %u V %u B %u A %u\nPixel central des cibles (octets dans l'ordre de la texture) :%@\nÉchantillons dessinés par dessin (dernier lot) :%@\nDessins du dernier lot :%@\nProgrammes des premiers dessins :%@\nDernier ignoré : %@\nDernier calcul : %@\nAffichage : %u images copiées, %u sans cible Metal (dernière 0x%llx)\nDernier lot : CPU %.2f ms · GPU %@ ms · attente %.2f ms · état thermique %@\nCopie image : CPU %.2f ms · GPU %@ ms%@%@",
            stats.draws, stats.rendered, stats.failed, renderer.renderPasses, renderer.buffersBuilt, renderer.buffersReused, renderer.rangesShared, renderer.rangesMapped, (unsigned long long)(renderer.metalBytes() >> 20),
            stats.skipped, renderer.targetCount(), stats.dispatches, computeRun - renderer.dispatchesWithoutEffect,
            renderer.dispatchesWithoutEffect, computeRefused,
            U(computeError.empty() ? "" : " : "), U(computeError), renderer.kernelsBuilt, renderer.ldsKernelsBuilt, renderer.kernelsUpgraded, renderer.kernelCompileMs / 1000, renderer.kernelCompileMaxMs / 1000, renderer.targetsSynced,
            U(renderer.lastDispatchNote().empty() ? std::string("aucun détail") : renderer.lastDispatchNote()),
            (unsigned long long)displayProbeCopies, (centre >> (centreBGRA ? 16 : 0)) & 0xff, (centre >> 8) & 0xff, (centre >> (centreBGRA ? 0 : 16)) & 0xff, centre >> 24, U(targetPixels),
            U(samples), U(lastDraws.empty() ? std::string(" aucun") : lastDraws), U(renderer.programListings), U(stats.lastSkipped + stats.depthReport() + renderer.depthReport() + stats.ignoredReport()), U(stats.lastDispatch), shown, absent, (unsigned long long)lastShown,
            encodeMs, gpuText(renderGpuMs), waitMs, thermalText(), copyMs, gpuText(copyGpuMs), native,
            // Why rendering stopped (the draw that failed is in no batch list).
            error.empty() ? (drawRefusal.empty() ? @"" : [NSString stringWithFormat:@"\nDernier dessin écarté : %@", U(drawRefusal)])
                          : [NSString stringWithFormat:@"\nÉchec Metal : %@", U(error)]]];
    }
    GameMetalState(id<MTLDevice> device, MaxPS4GameMemoryReader reader,
                   MaxPS4GameMemoryWriter writer, bool nativeTextures)
        : memory{[this, reader](uint64_t a, void* d, size_t n) {
                     const bool counted = collecting && inCallback == 0;
                     const auto started = counted ? Clock::now() : Clock::time_point{};
                     const bool read = reader(a,d,n);
                     if (read && capture) capture->touch(a, n); // the page as it was at its first read
                     if (counted) { commandReadMs += elapsedMs(started); ++commandReads; commandReadBytes += n; }
                     return read; },
                 // DMA_DATA packets copy guest memory in submission order (PM4DrawCollector::dmaData).
                 // The renderer's copies of what they overwrite are dropped.
                 writer ? std::function<bool(uint64_t, const void*, size_t)>([this, writer](uint64_t a, const void* d, size_t n) {
                     if (beforeGuestWrite) beforeGuestWrite();
                     uint64_t failed = 0;
                     if (writer(a, d, n, &failed) != 0) return false;
                     renderer.guestWritten(a, n);
                     return true; }) : std::function<bool(uint64_t, const void*, size_t)>{}},
          collector(memory, stats), renderer(device, memory, nil, 0, nativeTextures,
              writer ? std::function<int32_t(uint64_t,const void*,size_t,uint64_t*)>([writer](uint64_t a, const void* d, size_t n, uint64_t* f) { return int32_t(writer(a,d,n,f)); }) :
                       std::function<int32_t(uint64_t,const void*,size_t,uint64_t*)>{}), device(device),
          queue([device newCommandQueue]), displayEvent([device newSharedEvent]), nativeTextures(nativeTextures) {
        captureReader = reader;
        // The engine's reader (PS4GuestMemory::read) is safe on any thread:
        // with MAXPS4_PRESCAN=1, draws' scans are made ahead on other threads
        // (PM4MetalRenderer::prescan). Off by default: Sleeping Dogs is limited
        // by the GPU once the scans are cheap, and three more busy threads only
        // heat a fanless Mac or an iPhone, whose GPU then slows down.
        if (const char* v = std::getenv("MAXPS4_PRESCAN"); v && std::strcmp(v, "1") == 0)
            renderer.threadSafeRead = [reader](uint64_t a, void* d, size_t n) { return bool(reader(a, d, n)); };
        collector.depthOnlyDraws = true; // Depth pre-passes and clears reach the renderer.
        renderer.manySamples = 1; // Every textured program native only: see PM4MetalRenderer::manySamples.
        collector.otherTargetFormats = true; // 16-bit float and other targets too.
    }
};
void recordDisplayCopy(GameMetalState& s, id<MTLCommandBuffer> command, Clock::time_point started,
                       id<MTLTexture> source, const std::vector<std::pair<uint64_t, id<MTLTexture>>>& targets,
                       id<MTLBuffer> pixel) {
    s.copyMs = elapsedMs(started); s.copyGpuMs = gpuMs(command);
    if (!pixel) return;
    const auto* bytes = static_cast<const uint8_t*>(pixel.contents);
    std::memcpy(&s.centre, bytes, 4); s.centreBGRA = source.pixelFormat == MTLPixelFormatBGRA8Unorm;
    s.targetPixels.clear();
    for (size_t k = 0; k < targets.size(); ++k) {
        char text[96];
        const uint8_t* p = bytes + 4 * (k + 1);
        std::snprintf(text, sizeof text, "\n  - 0x%llx %lux%lu %s : %u %u %u %u", (unsigned long long)targets[k].first,
                      (unsigned long)targets[k].second.width, (unsigned long)targets[k].second.height,
                      targets[k].second.pixelFormat == MTLPixelFormatBGRA8Unorm ? "BGRA" : "RGBA", p[0], p[1], p[2], p[3]);
        s.targetPixels += text;
    }
}
}
@interface MaxPS4GameMetalBridge ()
@property(atomic, copy) NSString* lastReport;
@property(atomic, readwrite) double submitMilliseconds;
@end
@implementation MaxPS4GameMetalBridge {
    std::shared_ptr<GameMetalState> state_;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device reader:(MaxPS4GameMemoryReader)reader {
    return [self initWithDevice:device reader:reader writer:nil view:nil nativeTextures:NO];
}
- (instancetype)initWithDevice:(id<MTLDevice>)device reader:(MaxPS4GameMemoryReader)reader nativeTextures:(BOOL)nativeTextures {
    return [self initWithDevice:device reader:reader writer:nil view:nil nativeTextures:nativeTextures];
}
- (instancetype)initWithDevice:(id<MTLDevice>)device reader:(MaxPS4GameMemoryReader)reader
                          view:(MaxPS4GameMemoryView)view nativeTextures:(BOOL)nativeTextures {
    return [self initWithDevice:device reader:reader writer:nil view:view nativeTextures:nativeTextures];
}
- (instancetype)initWithDevice:(id<MTLDevice>)device reader:(MaxPS4GameMemoryReader)reader
                         writer:(MaxPS4GameMemoryWriter)writer
                           view:(MaxPS4GameMemoryView)view nativeTextures:(BOOL)nativeTextures {
    if ((self = [super init])) {
        self.lastReport = @"Metal : préparation du premier rendu";
        state_ = std::make_shared<GameMetalState>(device, [reader copy], [writer copy], nativeTextures);
        if (!state_->queue) return nil;
        if (view) {
            MaxPS4GameMemoryView held = [view copy];
            GameMetalState* state = state_.get();
            state_->renderer.hostView = [held, state](uint64_t a, size_t n) {
                if (state->capture) state->capture->touch(a, n); // read in place: recorded as now
                return held(a, n);
            };
        }
    }
    return self;
}
- (void)startCaptureAtPath:(NSString*)path frames:(uint32_t)frames {
    auto& s = *state_;
    std::lock_guard<std::mutex> lock(s.mutex);
    s.endCapture("remplacée par une nouvelle capture");
    s.capturePath = path.UTF8String;
    s.captureFrames = std::max(1u, frames);
    s.captureArmed = true;
    s.captureState = "en attente de la prochaine image";
}
- (BOOL)restoreCollectorState:(const uint32_t*)words count:(size_t)count {
    auto& s = *state_;
    std::lock_guard<std::mutex> lock(s.mutex);
    return words && s.collector.restoreState(std::vector<uint32_t>(words, words + count)) ? YES : NO;
}
- (NSString*)captureState {
    auto& s = *state_;
    std::lock_guard<std::mutex> lock(s.mutex);
    return [NSString stringWithUTF8String:s.captureState.c_str()];
}
- (int32_t)submit:(const uint32_t*)words count:(size_t)count {
    @autoreleasepool {
        auto& s = *state_;
        // As many words as the GNM queue accepts (PS4GnmQueue::word_limit):
        // Sleeping Dogs' first city frame is one 74,065-word buffer, and a
        // refusal here stops the queue for good (the game then waits forever).
        if (!words || !count || count > kPM4MaxWords) return -EINVAL;
        const auto started = Clock::now();
        // The game does not wait for its work's GPU completion: every byte a
        // draw reads, large textures excepted (read in place), is copied while
        // encoding (upload buffers are reused only once their command buffer
        // has completed, constants go by value), targets are GPU-only, and display
        // copies follow on the same queue. The queue preserves dependencies
        // between submissions; cap queued work at two so a slow GPU cannot
        // build an unbounded backlog.
        struct Leave { GameMetalState& s; ~Leave() { s.phase = 0; } } leave{s};
        id<MTLCommandBuffer> waitFor = nil;
        s.enter(2);
        {
            std::lock_guard<std::mutex> peek(s.mutex);
            while (!s.inflight.empty()) {
                id<MTLCommandBuffer> front = s.inflight.front();
                if (front.status != MTLCommandBufferStatusCompleted && front.status != MTLCommandBufferStatusError) break;
                if (front.status != MTLCommandBufferStatusCompleted || front.error)
                    s.error = front.error ? front.error.localizedDescription.UTF8String : "Metal GPU completion failed";
                else if (gpuMs(front) >= 0) s.renderGpuMs = gpuMs(front);
                s.inflight.pop_front();
            }
            if (s.inflight.size() >= 2) waitFor = s.inflight.front();
        }
        if (waitFor) {
            s.enter(1);
            [waitFor waitUntilCompleted];
        }
        s.enter(2);
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.error.empty()) return -EIO;
        if (s.capture) {
            s.capture->submission(words, count);
            if (s.capture->full()) s.endCapture("limite de mémoire atteinte");
        }
        s.waitMs = 0;
        s.throttleMs = 0;
        const bool captureFrameTiming = s.frameTimingProfiling;
        const uint64_t frameTimingGeneration = s.frameTimingGeneration;
        if (waitFor) {
            s.waitMs = elapsedMs(started);
            s.throttleMs = s.waitMs;
            while (!s.inflight.empty()) {
                id<MTLCommandBuffer> front = s.inflight.front();
                if (front.status != MTLCommandBufferStatusCompleted && front.status != MTLCommandBufferStatusError) break;
                if (front.status != MTLCommandBufferStatusCompleted || front.error) {
                    s.error = front.error ? front.error.localizedDescription.UTF8String : "Metal GPU completion failed";
                    return -EIO;
                }
                if (gpuMs(front) >= 0) s.renderGpuMs = gpuMs(front);
                s.inflight.pop_front();
            }
        }
        const auto encodingStarted = Clock::now();
        // State-only PM4 submissions still execute the collector in full,
        // including DMA and constant-engine writes. They need no Metal
        // buffer until an actual draw/dispatch callback reaches the renderer.
        id<MTLCommandBuffer> command = nil;
        bool allocationFailure = false;
        const auto ensureCommand = [&]() {
            if (command) return true;
            if (allocationFailure) return false;
            command = [s.queue commandBuffer];
            if (!command) {
                allocationFailure = true;
                s.error = "Metal command buffer allocation";
                return false;
            }
            return true;
        };
        const unsigned failed = s.stats.failed;
        bool encodeFailure = false;
        const unsigned rendered = s.stats.rendered;
        bool segmentEncoded = false;
        bool barrierFailure = false;
        const auto flushComputeWrites = [&]() {
            if (!ensureCommand()) { barrierFailure = true; return; }
            s.renderer.endBatch();
            [command commit];
            const auto barrierStarted = Clock::now();
            s.enter(5);
            [command waitUntilCompleted];
            s.waitMs += elapsedMs(barrierStarted);
            s.barrierMs += elapsedMs(barrierStarted);
            ++s.barriers; ++s.batchBarriers;
            if (command.status != MTLCommandBufferStatusCompleted || command.error) {
                s.error = command.error ? command.error.localizedDescription.UTF8String : "Metal compute barrier failed";
                barrierFailure = true;
                return;
            }
            if (gpuMs(command) >= 0) s.renderGpuMs = gpuMs(command);
            s.enter(6);
            if (!s.renderer.writebackGuestWrites()) {
                s.error = s.renderer.error;
                barrierFailure = true;
                return;
            }
            command = [s.queue commandBuffer];
            if (!command) {
                s.error = "Metal command buffer allocation after compute barrier";
                barrierFailure = true;
                return;
            }
            segmentEncoded = false;
            s.enter(3);
            s.renderer.resumeBatch();
        };
        // When explicitly enabled, one batch every 10 s runs draw by draw: what
        // each pixel program costs the GPU. It stalls that batch, so it stays rare.
        const bool timing = s.programProfiling && Clock::now() >= s.nextTiming;
        if (timing) s.nextTiming = Clock::now() + std::chrono::seconds(10);
        std::map<std::uint64_t, std::pair<double, unsigned>> drawCosts;
        const auto timeDraw = [&](std::uint64_t program) {
            ++s.profiledDraws;
            s.renderer.endBatch();
            [command commit];
            [command waitUntilCompleted];
            if (gpuMs(command) >= 0) { drawCosts[program].first += gpuMs(command); ++drawCosts[program].second; }
            // Its upload buffers are free again once it completed: pending stores go back now.
            if (!s.renderer.writebackGuestWrites()) { s.error = s.renderer.error; barrierFailure = true; return; }
            command = [s.queue commandBuffer];
            if (!command) { s.error = "Metal command buffer allocation after a timed draw"; barrierFailure = true; return; }
            segmentEncoded = false;
            s.renderer.resumeBatch();
        };
        // CoD can issue ~80 submissions for one image. A batch-count based
        // diagnostic schedule can run more than once per displayed frame.
        const bool details = s.detailCadence.take(std::chrono::steady_clock::now());
        if (details) ++s.detailedBatches;
        s.renderer.beginBatch(details);
        s.phaseDraw = 0; s.phasePS = 0;
        s.batchBarriers = 0;
        s.enter(3);
        const auto executeStarted = Clock::now();
        s.collecting = true;
        const auto encodeDraw = [&](const PM4Draw& draw) {
            struct Timed { double& ms; int& depth; Clock::time_point since = (++depth, Clock::now()); ~Timed() { ms += elapsedMs(since); --depth; } } timedDraw{s.drawCallMs, s.inCallback};
            s.phasePS = draw.ps;
            // After a refused draw the rest of this submission is left out too:
            // its state may be misread, and the next one starts afresh.
            if (s.stats.failed != failed || barrierFailure || encodeFailure || !ensureCommand()) return;
            // It reads what a compute kernel stored: wait for those results, then encode it.
            bool encoded = s.renderer.encode(draw, command);
            if (!encoded && s.renderer.takeFlushWanted()) {
                s.renderer.prescanEnd(); // no worker reads while results are written back
                flushComputeWrites();
                if (barrierFailure) return;
                encoded = s.renderer.encode(draw, command);
            }
            if (encoded) { ++s.stats.rendered; segmentEncoded = true; if (timing) timeDraw(draw.ps); }
            else {
                char where[96];
                std::snprintf(where, sizeof where, " (VS 0x%llx, PS 0x%llx, cible 0x%llx)", (unsigned long long)draw.vs,
                              (unsigned long long)draw.ps, (unsigned long long)draw.target);
                s.stats.fail(s.renderer.error + where);
                encodeFailure = true;
            }
        };
        // Draws are held back in runs of up to 64, their resource scans made
        // on other threads, then encoded in order. A run ends before a
        // dispatch and before a guest write, so each draw is encoded with
        // the memory it had (prescans are checked against it anyway).
        std::vector<PM4Draw>& run = s.heldDraws;
        run.clear();
        const auto flushRun = [&]() {
            if (run.empty()) return;
            const bool prescanned = run.size() >= 2 && !timing;
            if (prescanned) s.renderer.prescan(run);
            for (const auto& draw : run) encodeDraw(draw);
            if (prescanned) s.renderer.prescanEnd();
            run.clear();
        };
        s.beforeGuestWrite = flushRun;
        s.collector.execute(words, count, [&](const PM4Draw& draw) {
            ++s.phaseDraw;
            if (s.capture) s.captureDraw(draw);
            run.push_back(draw);
            if (run.size() >= 64) flushRun();
        }, [&](const PM4Dispatch& dispatch) {
            flushRun();
            struct Timed { double& ms; int& depth; Clock::time_point since = (++depth, Clock::now()); ~Timed() { ms += elapsedMs(since); --depth; } } timedDispatch{s.dispatchCallMs, s.inCallback};
            if (s.capture) s.captureDispatch(dispatch);
            // A dispatch that cannot run is skipped, as before compute support.
            // After a refused draw the rest of this submission is left out too:
            // its state may be misread, and the next one starts afresh.
            if (s.stats.failed != failed || barrierFailure || encodeFailure || !ensureCommand()) return;
            const unsigned encodedBefore = s.renderer.dispatchesEncoded;
            // Its guest-memory stores go back when something reads them, or
            // at the end of the submission (PM4MetalRenderer::takeFlushWanted).
            bool ran = s.renderer.dispatch(dispatch, command);
            if (!ran && s.renderer.takeFlushWanted()) {
                flushComputeWrites();
                if (barrierFailure) return;
                ran = s.renderer.dispatch(dispatch, command);
            }
            if (ran) {
                ++s.computeRun;
                if (s.renderer.dispatchesEncoded != encodedBefore) segmentEncoded = true;
            }
            else {
                ++s.computeRefused; s.computeError = s.renderer.error;
                std::string reason = s.renderer.error;
                if (const auto at = reason.find(" at 0x"); at != std::string::npos) reason.erase(at);
                if (s.computeReasons.size() < 32 || s.computeReasons.count(reason)) ++s.computeReasons[reason];
            }
        });
        flushRun();
        s.beforeGuestWrite = nullptr;
        // Stores still pending go back before the queue retires the submission's labels.
        if (!allocationFailure && !barrierFailure && s.renderer.hasPendingGuestWrites()) {
            const auto flushStarted = Clock::now();
            ++s.inCallback; // its reads are the renderer's
            flushComputeWrites();
            --s.inCallback;
            s.endFlushMs += elapsedMs(flushStarted);
        }
        s.collecting = false;
        s.executeMs += elapsedMs(executeStarted);
        s.enter(4);
        s.renderer.endBatch();
        if (!s.renderer.batchDraws.empty()) s.lastDraws = s.renderer.batchDraws;
        if (timing && !drawCosts.empty()) {
            std::vector<std::pair<std::uint64_t, std::pair<double, unsigned>>> costs(drawCosts.begin(), drawCosts.end());
            std::sort(costs.begin(), costs.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
            s.programCosts.clear();
            for (size_t k = 0; k < costs.size() && k < 2; ++k) s.renderer.listCostly(costs[k].first);
            for (size_t k = 0; k < costs.size() && k < 8; ++k) {
                char text[80];
                std::snprintf(text, sizeof text, " · PS 0x%llx %.1f ms (%u)", (unsigned long long)costs[k].first,
                              costs[k].second.first, costs[k].second.second);
                s.programCosts += text;
            }
        }
        if (allocationFailure) return -ENOMEM;
        if (barrierFailure) return -EIO;
        // A draw that cannot be collected or encoded is left out and the game
        // keeps running (CoD's loading screens ended on one unreadable index
        // buffer); the report keeps the latest reason.
        // A failed encode can leave the Metal encoder half built: that stays
        // fatal, as before; only draws refused before encoding are left out.
        if (encodeFailure) { s.error = s.stats.last; return -ENOTSUP; }
        if (s.stats.failed != failed) s.drawRefusal = s.stats.last;
        const double encoding = elapsedMs(encodingStarted);
        const bool hasRenderWork = command && (segmentEncoded || s.stats.rendered != rendered);
        if (hasRenderWork) {
            auto heldState = state_;
            [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
                dispatch_async(heldState->completions, ^{ @autoreleasepool {
                    auto& state = *heldState;
                    std::lock_guard<std::mutex> completionLock(state.mutex);
                    if (completed.status != MTLCommandBufferStatusCompleted || completed.error)
                        state.error = completed.error ? completed.error.localizedDescription.UTF8String : "Metal GPU completion failed";
                    else if (gpuMs(completed) >= 0) state.renderGpuMs = gpuMs(completed);
                    if (captureFrameTiming && state.frameTimingProfiling &&
                        state.frameTimingGeneration == frameTimingGeneration)
                        state.frameTimings.recordGPU(gpuMs(completed));
                    if (state.reportDue()) self.lastReport = state.report();
                }});
            }];
            s.inflight.push_back(command);
        }
        if (command) [command commit];
        else ++s.emptyMetalSubmissions;
        if (hasRenderWork) s.encodeMs = encoding;
        const double submit = elapsedMs(started);
        if (captureFrameTiming && s.frameTimingProfiling && s.frameTimingGeneration == frameTimingGeneration)
            s.frameTimings.recordCPU(submit, encoding, s.throttleMs);
        ++s.batches; s.slowBatches += submit > 33.3;
        s.mostBarriers = std::max(s.mostBarriers, s.batchBarriers);
        self.submitMilliseconds += submit;
        if (s.reportDue()) self.lastReport = s.report();
        // The native queue retires synchronization packets only after this return.
        return 0;
    }
}
- (id<MTLTexture>)finishedTargetAtAddress:(uint64_t)address {
    auto& s = *state_;
    id<MTLTexture> target = nil;
    id<MTLCommandBuffer> after = nil;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        target = s.renderer.target(address);
        // Committed after every submission's command buffers, on their queue.
        after = [s.queue commandBuffer];
        [after commit];
    }
    [after waitUntilCompleted];
    return target;
}
- (id<MTLTexture>)copyTargetAtAddress:(uint64_t)address width:(uint32_t)width height:(uint32_t)height {
    auto& s = *state_;
    // Submissions hold the lock only while encoding (a few milliseconds):
    // waiting for it beats dropping the game's image.
    std::unique_lock<std::mutex> lock(s.mutex);
    if (!s.error.empty() || !width || !height || width > 1920 || height > 1080) return nil;
    id<MTLTexture> source = s.renderer.target(address);
    s.renderer.noteShown(address);
    // A capture starts on a displayed frame and ends captureFrames later.
    if (s.capture) {
        s.capture->flip(address, width, height);
        if (++s.captureFlips >= s.captureFrames) s.endCapture("");
    } else if (s.captureArmed) {
        s.captureArmed = false;
        MaxPS4GameMemoryReader reader = s.captureReader;
        s.capture = std::make_unique<PM4CaptureWriter>(s.capturePath, [reader](uint64_t a, void* d, size_t n) { return bool(reader(a, d, n)); });
        if (!s.capture->ok()) { s.capture.reset(); s.captureState = "échouée : fichier impossible à créer"; }
        else {
            s.captureScanner = std::make_unique<PM4ResourceScanner>(s.captureScanMemory, true);
            s.capture->state(s.collector.persistentState());
            s.capture->flip(address, width, height);
            s.captureFlips = 0;
            s.captureState = "en cours";
        }
    }
    if (s.lastShown != address) s.otherShown = s.lastShown;
    s.lastShown = address;
    // A target rendered smaller (renderScale): its game size decides, the copy
    // keeps its own pixels and the presenter scales them to the view.
    const auto guest = s.renderer.guestSize(source);
    if (!source || guest.first < width || guest.second < height) {
        ++s.absent;
        if (s.reportDue()) self.lastReport = s.report();
        return nil;
    }
    ++s.shown;
    const auto started = Clock::now();
    if (guest.first != source.width) {
        width = uint32_t(std::min<NSUInteger>(source.width, (uint64_t(width) * source.width + guest.first - 1) / guest.first));
        height = uint32_t(std::min<NSUInteger>(source.height, (uint64_t(height) * source.height + guest.second - 1) / guest.second));
    }
    __strong id<MTLTexture>& slot = s.displayRing[s.displayNext++ % 3];
    if (!slot || slot.width != width || slot.height != height || slot.pixelFormat != source.pixelFormat) {
        auto* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:source.pixelFormat
            width:width height:height mipmapped:NO];
        descriptor.usage = MTLTextureUsageShaderRead;
        descriptor.storageMode = MTLStorageModePrivate;
        slot = [s.device newTextureWithDescriptor:descriptor];
    }
    id<MTLTexture> texture = slot;
    id<MTLCommandBuffer> command = [s.queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = texture && command ? [command blitCommandEncoder] : nil;
    if (!blit) { s.error = "Metal display copy allocation"; return nil; }
    [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
        sourceSize:MTLSizeMake(width,height,1) toTexture:texture destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(0,0,0)];
    // The full texture copy above remains unconditional. Only diagnostic
    // readbacks are throttled, avoiding extra blits and buffer allocations
    // on normal frames. A failed allocation can retry on the next copy.
    std::vector<std::pair<uint64_t, id<MTLTexture>>> targets;
    id<MTLBuffer> pixel = nil;
    if (s.renderer.displayProbes && s.displayProbeCountdown == 0) {
        // Four-byte pixels only: the readback buffer holds one 32-bit pixel each.
        s.renderer.forEachTarget([&](uint64_t at, id<MTLTexture> t) {
            if (t && targets.size() < 8 && PM4MetalRenderer::bytesPerPixel(t.pixelFormat) == 4) targets.push_back({at, t});
        });
        const bool centreRead = PM4MetalRenderer::bytesPerPixel(source.pixelFormat) == 4;
        pixel = [s.device newBufferWithLength:4 * (1 + targets.size()) options:MTLResourceStorageModeShared];
        if (pixel) {
            ++s.displayProbeCopies;
            s.displayProbeCountdown = 59;
            if (centreRead)
                [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(width / 2, height / 2, 0)
                           sourceSize:MTLSizeMake(1, 1, 1) toBuffer:pixel destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
            else std::memset(pixel.contents, 0, 4);
            for (size_t k = 0; k < targets.size(); ++k)
                [blit copyFromTexture:targets[k].second sourceSlice:0 sourceLevel:0
                         sourceOrigin:MTLOriginMake(targets[k].second.width / 2, targets[k].second.height / 2, 0)
                           sourceSize:MTLSizeMake(1, 1, 1) toBuffer:pixel destinationOffset:4 * (k + 1)
               destinationBytesPerRow:4 destinationBytesPerImage:4];
        }
    } else if (s.renderer.displayProbes) {
        --s.displayProbeCountdown;
    }
    [blit endEncoding];
    if (s.displayEvent) {
        const uint64_t eventValue = s.displayEventValue.fetch_add(1, std::memory_order_relaxed) + 1;
        [command encodeSignalEvent:s.displayEvent value:eventValue];
        auto heldState = state_;
        [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
            dispatch_async(heldState->completions, ^{ @autoreleasepool {
                auto& state = *heldState;
                std::lock_guard<std::mutex> completionLock(state.mutex);
                if (completed.status != MTLCommandBufferStatusCompleted || completed.error) {
                    state.error = "Metal display copy failed";
                    state.displayEvent.signaledValue = eventValue;
                } else {
                    recordDisplayCopy(state, completed, started, source, targets, pixel);
                }
                if (state.reportDue()) self.lastReport = state.report();
            }});
        }];
        [command commit];
        s.copyMs = elapsedMs(started); // CPU encoding only; GPU completion is asynchronous.
        if (s.reportDue()) self.lastReport = s.report();
        return texture;
    }

    // Older devices without shared events keep the synchronous fallback.
    [command commit];
    lock.unlock();
    [command waitUntilCompleted];
    lock.lock();
    if (command.status != MTLCommandBufferStatusCompleted || command.error) {
        s.error = "Metal display copy failed"; return nil;
    }
    recordDisplayCopy(s, command, started, source, targets, pixel);
    if (s.reportDue()) self.lastReport = s.report();
    return texture;
}
- (id<MTLSharedEvent>)displayEvent { return state_->displayEvent; }
- (uint64_t)displayEventValue {
    return state_->displayEventValue.load(std::memory_order_relaxed);
}
- (NSString*)report {
    // An immutable atomic snapshot: reading diagnostics must not wait for the
    // next submission's encoding, shader compilation or GPU completion.
    // A submission stuck for over half a second says where, from atomics.
    auto& s = *state_;
    const int phase = s.phase;
    const double seconds = std::chrono::duration<double>(Clock::now().time_since_epoch() -
                                                         Clock::duration(s.phaseSince.load())).count();
    if (!phase || seconds < 0.5) return self.lastReport;
    static const char* const phases[] = {"", "attente du GPU (lot précédent)", "attente du verrou Metal", "encodage", "fin du lot",
                                         "attente du GPU (écritures compute)", "écriture en mémoire du jeu"};
    static const char* const work[] = {"", " · compilation MSL", " · création du pipeline", " · traduction GCN"};
    const int compiling = s.renderer.compiling;
    // UTF-8 C strings go through %@ (see GameMetalState::U).
    return [NSString stringWithFormat:@"Soumission en cours depuis %.1f s : %@, dessin %u (PS 0x%llx)%@\n%@", seconds,
            [NSString stringWithUTF8String:phases[phase]], s.phaseDraw.load(), s.phasePS.load(),
            [NSString stringWithUTF8String:compiling > 0 && compiling < 4 ? work[compiling] : ""], self.lastReport];
}
- (BOOL)displayProbes { return state_->renderer.displayProbes; }
- (void)setDisplayProbes:(BOOL)enabled {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->renderer.displayProbes != bool(enabled)) {
        state_->displayProbeCountdown = 0;
        state_->renderer.displayProbes = enabled;
    }
}
- (float)renderScale { return state_->renderer.renderScale; }
- (void)setRenderScale:(float)scale {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->renderer.renderScale = scale >= 0.5f && scale < 1.0f ? scale : 1.0f;
}
- (void)refreshReport {
    std::lock_guard<std::mutex> lock(state_->mutex);
    self.lastReport = state_->report();
}
- (BOOL)asynchronousPipelines { return state_->renderer.asyncPipelines; }
- (void)setAsynchronousPipelines:(BOOL)asynchronous {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->renderer.asyncPipelines = asynchronous;
}
- (BOOL)programProfiling {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->programProfiling;
}
- (void)setProgramProfiling:(BOOL)enabled {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->programProfiling == bool(enabled)) return;
    state_->programProfiling = enabled;
    state_->nextTiming = {};
    if (!enabled) state_->programCosts.clear();
    self.lastReport = state_->report();
}
- (uint64_t)profiledDraws {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->profiledDraws;
}
- (BOOL)frameTimingProfiling {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->frameTimingProfiling;
}
- (void)setFrameTimingProfiling:(BOOL)enabled {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->frameTimingProfiling == bool(enabled)) return;
    state_->frameTimingProfiling = enabled;
    ++state_->frameTimingGeneration;
    state_->frameTimings.clear();
}
- (NSString*)frameTimingReport {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->frameTimingProfiling) return @"Metal frame timing: disabled";
    const std::string text = state_->frameTimings.text();
    return [NSString stringWithUTF8String:text.c_str()];
}
- (NSString*)failure {
    auto& s = *state_;
    std::unique_lock<std::mutex> lock(s.mutex, std::try_to_lock);
    return lock && !s.error.empty() ? [NSString stringWithUTF8String:s.error.c_str()] : nil;
}
@end
