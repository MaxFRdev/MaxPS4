import Foundation
import Metal
import MetalKit

#if MAXPS4_FEX_APP
// Shows the game's VideoOut flips in an MTKView, shared by the iPhone and Mac
// apps (each wraps the view for its own UI framework).
final class GameMetalDisplay: NSObject, MTKViewDelegate {
    private let queue: MTLCommandQueue
    private let pipeline: MTLRenderPipelineState
    private var source: MaxPS4GameSource?
    private var lastTexture: MTLTexture?
    private let snapshots = DispatchQueue(label: "com.enermaxfr.maxps4.display-copy", qos: .userInteractive)
    private var snapshotID: UUID?
    private struct PendingFrame {
        let texture: MTLTexture
        let event: MTLSharedEvent?
        let eventValue: UInt64
        let isNewGameFrame: Bool
    }
    private var pendingFrame: PendingFrame?
    private var reportTime = ProcessInfo.processInfo.systemUptime
    private var reportFrames = 0
    private let presentationMeter = MaxPS4PresentationMeter(now: ProcessInfo.processInfo.systemUptime)
    private var presentationRate = 0.0
    private var presentationP95: Double?
    // MTKView refresh callbacks (not the redraws a finished copy asks for):
    // the screen's real rate, 30 Hz in Low Power Mode.
    private var refreshes = 0
    private var preparationSeconds = 0.0
    private var needsRedraw = true
    // "fit" (whole image, black bars), "fill" (cropped) or "stretch".
    var scaling = "fit" { didSet { if scaling != oldValue { needsRedraw = true } } }
    var report: (String) -> Void
    var failed: (String) -> Void
    // New game images shown per second, once per second (the on-screen counter).
    var fps: (Double) -> Void = { _ in }
    // Each new game image once copied, with the event its copy signals,
    // shown or not (the Mac app's boot-probe mode saves some of them).
    var presentedFrame: ((MTLTexture, MTLSharedEvent?, UInt64) -> Void)?
    init(device: MTLDevice, report: @escaping (String) -> Void, failed: @escaping (String) -> Void) throws {
        guard let queue = device.makeCommandQueue() else { throw NSError(domain: "MaxPS4.Game", code: -12) }
        self.queue = queue; self.pipeline = try MaxPS4VideoOutMetal.make(device: device)
        self.report = report; self.failed = failed
        super.init()
    }
    func use(_ source: MaxPS4GameSource?) {
        if self.source !== source {
            cancel(); self.source = source; lastTexture = nil
            needsRedraw = true
            reportTime = ProcessInfo.processInfo.systemUptime; reportFrames = 0; preparationSeconds = 0; refreshes = 0
        }
    }
    func cancel() {
        snapshotID = nil; pendingFrame = nil
        presentationMeter.reset(now: ProcessInfo.processInfo.systemUptime)
        presentationRate = 0; presentationP95 = nil
    }
    func mtkView(_ view: MTKView, drawableSizeWillChange size: CGSize) { needsRedraw = true }
    private var lastDraw = -Double.infinity
    // Mac: macOS stops calling draw(in:) for a hidden or covered window, and
    // with it the copies and vblanks the game waits for. Called on a timer,
    // this keeps the game going without the screen once no draw came for
    // 100 ms, and hands each copy to presentedFrame (the probe's live page).
    func refreshWithoutScreen(active: Bool) {
        let now = ProcessInfo.processInfo.systemUptime
        guard active, let source, now - lastDraw > 0.1 else { return }
        if let frame = pendingFrame {
            pendingFrame = nil
            lastTexture = frame.texture; needsRedraw = true
        }
        guard snapshotID == nil else { source.displayRefresh(at: now); return }
        let id = UUID(); snapshotID = id
        snapshots.async { [weak self, source] in
            let result = Result { try source.snapshot() }
            if case .success(let frame?) = result { source.complete(ticket: frame.info.ticket, presented: true) }
            source.displayRefresh(at: now)
            DispatchQueue.main.async { [weak self] in
                guard let self, self.snapshotID == id, self.source === source else { return }
                self.snapshotID = nil
                switch result {
                case .success(let frame?):
                    self.lastTexture = frame.texture; self.needsRedraw = true
                    self.presentedFrame?(frame.texture, frame.event, frame.eventValue)
                case .success(nil): break
                case .failure(let error): self.failed(error.localizedDescription)
                }
            }
        }
    }
    // Each flip is copied into an owned texture and handed back to the game at
    // once (completed as presented), so the game never waits for the screen:
    // the next copy starts while this one is shown. Every refresh shows the
    // newest copy; flips the copy loop misses are skipped by VideoOut.
    func draw(in view: MTKView) {
        lastDraw = ProcessInfo.processInfo.systemUptime
        refreshes += 1
        guard !view.isPaused, view.drawableSize.width > 0, view.drawableSize.height > 0, let source else { return }
        // Acquire the drawable and encode only inside MTKView's draw cycle.
        if let frame = pendingFrame {
            pendingFrame = nil
            present(frame, in: view)
        } else if needsRedraw, let lastTexture {
            present(PendingFrame(texture: lastTexture, event: nil, eventValue: 0, isNewGameFrame: false), in: view)
        }
        let refreshed = ProcessInfo.processInfo.systemUptime
        if let sample = presentationMeter.sample(now: refreshed) {
            presentationRate = sample.fps
            presentationP95 = sample.p95Milliseconds
            source.recordPresentation(sample, at: refreshed)
            fps(sample.fps)
        }
        // Keep a frame whose drawable was unavailable for retry instead of
        // replacing it with another copy that cannot be presented. Vblank
        // still reaches the guest while the drawable or copy is unavailable.
        guard snapshotID == nil, pendingFrame == nil else { source.displayRefresh(at: refreshed); return }
        let id = UUID(); snapshotID = id
        snapshots.async { [weak self, weak view, source] in
            let started = ProcessInfo.processInfo.systemUptime
            let result = Result { try source.snapshot() }
            if case .success(let frame?) = result { source.complete(ticket: frame.info.ticket, presented: true) }
            // Only once the pending flip is taken, so the game's next image
            // cannot replace it before it is seen.
            source.displayRefresh(at: refreshed)
            let elapsed = ProcessInfo.processInfo.systemUptime - started
            DispatchQueue.main.async { [weak self, weak view] in
                guard let self, let view, self.snapshotID == id, self.source === source, !view.isPaused else { return }
                self.snapshotID = nil
                switch result {
                case .success(let frame):
                    guard let frame else { return }
                    self.preparationSeconds += elapsed
                    self.reportFrames += 1
                    let now = ProcessInfo.processInfo.systemUptime
                    let span = now - self.reportTime
                    // Report once per second instead of invalidating the
                    // entire SwiftUI game view for every displayed frame.
                    if span >= 1 {
                        let copyRate = Double(self.reportFrames) / span
                        let ms = self.preparationSeconds * 1000 / Double(self.reportFrames)
                        let hertz = Double(self.refreshes) / span
                        let info = ProcessInfo.processInfo
                        let power = (info.isLowPowerModeEnabled ? " (économie d’énergie)" : "")
                            + (info.thermalState == .serious ? " (chauffe)" : info.thermalState == .critical ? " (chauffe critique)" : "")
                        let p95 = self.presentationP95.map { String(format: "%.2f ms", $0) } ?? "n/d"
                        self.report(String(format: "%.1f images présentées/s · %.1f copies/s · p95 %@ · écran %.0f Hz%@ · préparation image %.2f ms · ", self.presentationRate, copyRate, p95, hertz, power, ms) + frame.report)
                        self.reportTime = now; self.reportFrames = 0; self.preparationSeconds = 0; self.refreshes = 0
                    }
                    // Shown on the next refresh, which also starts the next copy.
                    // Drawing at once here could wait for a free drawable and
                    // make the main thread miss every other refresh (31 Hz).
                    self.pendingFrame = PendingFrame(texture: frame.texture, event: frame.event, eventValue: frame.eventValue, isNewGameFrame: true)
                    // As soon as copied, not once shown: a covered Mac window
                    // still gets draws but its images are never presented.
                    self.presentedFrame?(frame.texture, frame.event, frame.eventValue)
                case .failure(let error): self.failed(error.localizedDescription)
                }
            }
        }
    }
    private func present(_ frame: PendingFrame, in view: MTKView) {
        guard let pass = view.currentRenderPassDescriptor, let drawable = view.currentDrawable else {
            pendingFrame = frame // Retry on the next draw cycle.
            return
        }
        guard let command = queue.makeCommandBuffer() else {
            failed("Metal display command buffer allocation failed.")
            return
        }
        if let event = frame.event { command.encodeWaitForEvent(event, value: frame.eventValue) }
        guard let encoder = command.makeRenderCommandEncoder(descriptor: pass) else {
            failed("Création de la présentation Metal impossible."); return
        }
        MaxPS4VideoOutMetal.encode(encoder: encoder, pipeline: pipeline, texture: frame.texture,
            output: view.drawableSize, fill: scaling == "fill", stretch: scaling == "stretch")
        encoder.endEncoding()
        let meter = presentationMeter
        let token = meter.token()
        command.addCompletedHandler { [weak self] buffer in
            guard buffer.status != .completed || buffer.error != nil else { return }
            let reason = buffer.error?.localizedDescription ?? "statut \(buffer.status.rawValue)"
            DispatchQueue.main.async {
                // A completion from a cancelled session cannot stop the next.
                guard meter.token() == token else { return }
                self?.failed("Présentation Metal : échec de la commande GPU (\(reason)).")
            }
        }
        lastTexture = frame.texture
        needsRedraw = false
        if frame.isNewGameFrame {
            drawable.addPresentedHandler { shown in
                meter.record(token: token, presentedAt: shown.presentedTime)
            }
        }
        command.present(drawable); command.commit()
    }
}
#endif
