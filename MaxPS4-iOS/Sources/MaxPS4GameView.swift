import SwiftUI
import MetalKit
import GameController

#if MAXPS4_FEX_APP
private final class GameMetalDisplay: NSObject, MTKViewDelegate {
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
    // Each flip is copied into an owned texture and handed back to the game at
    // once (completed as presented), so the game never waits for the screen:
    // the next copy starts while this one is shown. Every refresh shows the
    // newest copy; flips the copy loop misses are skipped by VideoOut.
    func draw(in view: MTKView) {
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

private struct GameMetalSurface: UIViewRepresentable {
    let device: MTLDevice
    let source: MaxPS4GameSource?
    let active: Bool
    let scaling: String
    let report: (String) -> Void
    let failed: (String) -> Void
    let fps: (Double) -> Void
    final class Coordinator { var renderer: GameMetalDisplay? }
    func makeCoordinator() -> Coordinator { Coordinator() }
    func makeUIView(context: Context) -> MTKView {
        let view = MTKView(frame: .zero, device: device)
        view.colorPixelFormat = .bgra8Unorm_srgb
        view.clearColor = MTLClearColorMake(0, 0, 0, 1)
        // 120 Hz where the screen allows it (more chances to show a new copy
        // early). Three drawables: with two, presenting could wait for one.
        view.preferredFramesPerSecond = 120; view.isPaused = true
        do {
            context.coordinator.renderer = try GameMetalDisplay(device: device, report: report, failed: failed)
            view.delegate = context.coordinator.renderer
        } catch { DispatchQueue.main.async { failed(error.localizedDescription) } }
        return view
    }
    func updateUIView(_ view: MTKView, context: Context) {
        context.coordinator.renderer?.report = report
        context.coordinator.renderer?.failed = failed
        context.coordinator.renderer?.fps = fps
        context.coordinator.renderer?.scaling = scaling
        context.coordinator.renderer?.use(source)
        view.isPaused = !active || context.coordinator.renderer == nil
        if !active { context.coordinator.renderer?.cancel() }
    }
    static func dismantleUIView(_ view: MTKView, coordinator: Coordinator) {
        view.isPaused = true; view.delegate = nil
        coordinator.renderer?.cancel(); coordinator.renderer?.use(nil)
        view.releaseDrawables(); coordinator.renderer = nil
    }
}
#endif

struct MaxPS4GameView: View {
    let directory: URL
    // The automatic test launch (MaxPS4HomeView.autoLaunch): play at once,
    // as if Jouer had been tapped.
    let autoStart: Bool
    @Environment(\.dismiss) private var dismiss
    @Environment(\.scenePhase) private var scenePhase
    @State private var showingMenu = false
    @State private var showingDetails = false
    @State private var details = ""
    // The same snapshot as a file in Rapports (with the build line): sharing
    // a long text failed, a file shares and opens in Fichiers.
    @State private var detailsFile: URL?
    @State private var detailsCopied = false
    // A capture of two frames' GPU work (MaxPS4GameSession.startCapture) and its state.
    @State private var captureFile: URL?
    @State private var captureStatus = ""
#if MAXPS4_FEX_APP
    @StateObject private var session = MaxPS4GameSession()
    @State private var device = MTLCreateSystemDefaultDevice()
    @State private var touch: UInt32 = 0
    // The touch sticks, -1...1 on each axis, y growing downwards like the PS4's.
    @State private var leftStick = CGPoint.zero
    @State private var rightStick = CGPoint.zero
    @AppStorage("maxps4.touch.scale") private var touchScale = 1.0
    @AppStorage("maxps4.touch.opacity") private var touchOpacity = 0.85
    @AppStorage("maxps4.pad.stickDpad") private var stickAsDpad = true
    @AppStorage("maxps4.touch.rightStick") private var rightStickShown = true
    // Control mode (MaxPS4PadMode), Solo by default: every controller and the
    // touch controls drive player 1, as before. "twoControllers": controller 1
    // (+ touch) is player 1, controller 2 is player 2. "hybrid": controller 1
    // is player 1, the touch controls are player 2 (PS4 user 2).
    @AppStorage("maxps4.pad.mode") private var padModeStored = MaxPS4PadMode.solo.rawValue
    private var padMode: MaxPS4PadMode { MaxPS4PadMode(stored: padModeStored) }
    @State private var controllers = MaxPS4ControllerRouter()
    @State private var playerNames: [String?] = [nil, nil]
    @State private var hasLaunched = false
    @State private var gamepad = MaxPS4GameView.gamepadConnected()
    @AppStorage("maxps4.metal.nativeTextures") private var nativeTextures = true
    @AppStorage("maxps4.fex.tso") private var tso = true
    @AppStorage("maxps4.display.scaling") private var scaling = "fit"
    @AppStorage("maxps4.video.height") private var outputHeight = 1080
    // Ignore a game's 30 (or 20) images-per-second flip rate.
    @AppStorage("maxps4.video.unlockedRate") private var unlockedRate = false
    @AppStorage("maxps4.fex.profile") private var profiling = false
    @AppStorage("maxps4.metal.frameTiming") private var frameTiming = false
    // The images-per-second counter in the top right corner (all games).
    @AppStorage("maxps4.display.fpsCounter") private var fpsCounter = false
    @State private var fps = 0.0
    // Réglages › Mode développeur: test options and the technical session report.
    @AppStorage("maxps4.developer") private var developer = false
    private let poll = Timer.publish(every: 1.0 / 120, on: .main, in: .common).autoconnect()
#endif
    init(directory: URL, autoStart: Bool = false) {
        self.directory = directory // Every game reads the app-wide options (Réglages › Jeux).
        self.autoStart = autoStart
    }
    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()
#if MAXPS4_FEX_APP
            if let device {
                GameMetalSurface(device: device, source: session.source,
                    active: session.running && scenePhase == .active, scaling: scaling,
                    report: session.presented, failed: session.failed,
                    fps: { value in if fpsCounter { fps = value } })
                    .ignoresSafeArea()
                    .accessibilityIdentifier("maxps4.game.surface")
                if fpsCounter && session.running && session.hasPresented {
                    VStack {
                        HStack {
                            Spacer()
                            Text(verbatim: String(format: "%.0f fps", fps))
                                .font(.system(size: 13, weight: .bold, design: .monospaced))
                                .foregroundStyle(fps >= 50 ? Color.green : fps >= 25 ? Color.yellow : Color.red)
                                .padding(.horizontal, 8).padding(.vertical, 4)
                                .background(.black.opacity(0.55), in: Capsule())
                        }
                        Spacer()
                    }
                    .padding(12).allowsHitTesting(false)
                    .accessibilityIdentifier("maxps4.game.fps")
                }
                // A connected controller replaces the touch controls.
                // Hybrid mode: the touch controls are player 2's, shown beside the controller.
                if session.running && !showingMenu && (!gamepad || padMode == .hybrid) { screenControls }
                if session.running && !session.hasPresented {
                    VStack(spacing: 12) {
                        ProgressView().tint(.cyan)
                        Text(session.report).font(.footnote).multilineTextAlignment(.center)
                    }
                    .padding(20)
                    .maxGlass(RoundedRectangle(cornerRadius: 20), fallback: 0.08)
                    .padding(30).allowsHitTesting(false)
                }
                if !session.running {
                    // In landscape the panel can be taller than the screen: it scrolls then.
                    ViewThatFits(in: .vertical) { sessionPanel; ScrollView { sessionPanel } }
                }
            } else { Text("Metal indisponible sur cet appareil.") }
#else
            Text("Le runtime FEX n’est pas inclus dans cette compilation.")
#endif
            VStack {
                HStack {
                    Button {
#if MAXPS4_FEX_APP
                        releaseInputs()
#endif
                        withAnimation(.spring(duration: 0.3)) { showingMenu = true }
                    } label: {
                        Image(systemName: "ellipsis")
                            .font(.headline).frame(width: 44, height: 44)
                            .maxGlass(Circle(), tint: nil, fallbackStyle: Color.black.opacity(0.35))
                            .contentShape(Circle())
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("Menu du jeu")
                    .accessibilityIdentifier("maxps4.game.menu")
                    Spacer()
                }
                Spacer()
            }.padding(12)
            // The pause menu: a Liquid Glass bubble over the paused game.
            if showingMenu {
                Color.black.opacity(0.35).ignoresSafeArea()
                    .onTapGesture { withAnimation(.spring(duration: 0.3)) { showingMenu = false } }
                    .transition(.opacity)
                pauseBubble.transition(.scale(scale: 0.85).combined(with: .opacity))
            }
        }
        .preferredColorScheme(.dark)
        .statusBarHidden(true)
        // Games are played in landscape: turn the iPhone there while this
        // screen is shown, and back to portrait for the library after.
        .onAppear {
            MaxPS4Orientation.landscape()
#if MAXPS4_FEX_APP
            if autoStart, !hasLaunched { play() }
#endif
        }
        .onDisappear { MaxPS4Orientation.release() }
        .persistentSystemOverlays(.hidden)
        // Controls sit near the edges: touches there reach them first, not the system.
        .defersSystemGestures(on: .all)
#if MAXPS4_FEX_APP
        .onReceive(poll) { _ in
            guard session.running, scenePhase == .active, !showingMenu else { return }
            // Each player's state is rebuilt from its own sources on every poll
            // (MaxPS4InputRoute): nothing is ever merged across players.
            if controllers.refresh(mode: padMode) { routingChanged() }
            let route = controllers.route
            session.input(padState(for: route.player1))
            session.inputPlayer2(route.player2.map { padState(for: $0) })
        }
        .onReceive(NotificationCenter.default.publisher(for: .GCControllerDidConnect)) { _ in
            gamepad = Self.gamepadConnected()
            // The touch controls hide for a controller, except player 2's in hybrid mode.
            if gamepad && padMode != .hybrid { touch = 0; leftStick = .zero; rightStick = .zero }
            controllers.refresh(mode: padMode); routingChanged()
        }
        .onReceive(NotificationCenter.default.publisher(for: .GCControllerDidDisconnect)) { _ in
            gamepad = Self.gamepadConnected()
            controllers.refresh(mode: padMode); routingChanged()
        }
        .onChange(of: padModeStored) { _, _ in
            // A mode change releases every touch button and stick, so nothing
            // held under the old mode reaches another player.
            touch = 0; leftStick = .zero; rightStick = .zero
            controllers.refresh(mode: padMode); routingChanged()
        }
        // The game waits while its menu is open.
        // Keep the guest paused if iOS is inactive, even when the menu closes.
        .onChange(of: showingMenu) { _, open in
            session.setPaused(open || scenePhase != .active)
            if open { captureStatus = session.captureState }
        }
        .onDisappear { touch = 0; leftStick = .zero; rightStick = .zero; session.stop(); UIApplication.shared.isIdleTimerDisabled = false }
        .onChange(of: scenePhase) { _, phase in
            // An interruption, Control Center included (it reached .background on an
            // iPhone 15 Pro Max), only pauses the game: its flips wait for the return.
            guard phase != .active else { session.setPaused(showingMenu); return }
            releaseInputs(); session.setPaused(true)
        }
        // A running game keeps the screen awake: auto-lock would stop it.
        .onChange(of: session.running, initial: true) { _, running in UIApplication.shared.isIdleTimerDisabled = running }
#endif
    }
    // The pause menu, a Liquid Glass bubble: resume or quit, who plays in a
    // two-player mode, and the session report (to send with a problem).
    // Options are in Réglages › Jeux. In landscape the bubble can be taller
    // than the screen: it scrolls then, so the report stays reachable.
    private var pauseBubble: some View {
        ViewThatFits(in: .vertical) {
            pauseBubbleContent
            ScrollView { pauseBubbleContent }.scrollBounceBehavior(.basedOnSize)
        }
        .frame(maxWidth: 420)
        .maxGlass(RoundedRectangle(cornerRadius: 30), fallback: 0.12)
        .padding(24)
    }
#if MAXPS4_FEX_APP
    private func refreshDetails() {
        captureStatus = session.captureState
        details = session.sharedReport
        detailsCopied = false
        detailsFile = MaxPS4Reports.save(details, for: directory)
    }
#endif
    private var pauseBubbleContent: some View {
        VStack(spacing: 14) {
            Text(directory.lastPathComponent).font(.title3.bold()).lineLimit(1)
            Button { withAnimation(.spring(duration: 0.3)) { showingMenu = false } } label: {
                Label("Reprendre", systemImage: "play.fill").font(.headline).frame(maxWidth: .infinity).padding(.vertical, 6)
            }.maxGlassButton(prominent: true).tint(.cyan)
            Button(role: .destructive) { dismiss() } label: {
                Label("Quitter le jeu", systemImage: "xmark").font(.headline).frame(maxWidth: .infinity).padding(.vertical, 6)
            }.maxGlassButton()
#if MAXPS4_FEX_APP
            if padMode != .solo {
                Text(padMode == .twoControllers
                     ? "J1 : " + (playerNames[0] ?? "tactile") + " · J2 : " + (playerNames[1] ?? "aucune manette")
                     : "J1 : " + (playerNames[0] ?? "aucune manette Bluetooth") + " · J2 : tactile")
                    .font(.footnote)
                    .foregroundStyle((padMode == .twoControllers ? playerNames[1] : playerNames[0]) == nil ? .orange : .secondary)
            }
            // A snapshot of the report, refreshed on demand: the live
            // report changes every second while the game runs.
            DisclosureGroup("Détails de la session", isExpanded: $showingDetails) {
                VStack(alignment: .leading, spacing: 12) {
                    // One lazily laid-out view per line: a single Text of
                    // the whole report stalled the menu while it was laid out.
                    ScrollView {
                        LazyVStack(alignment: .leading, spacing: 2) {
                            ForEach(Array(details.split(separator: "\n", omittingEmptySubsequences: false).enumerated()), id: \.offset) {
                                Text(verbatim: String($0.element)).font(.footnote.monospaced())
                            }
                        }.textSelection(.enabled)
                    }.frame(maxHeight: 200)
                    HStack {
                        Button("Actualiser") { refreshDetails() }
                        Spacer()
                        Button {
                            UIPasteboard.general.string = details
                            detailsCopied = true
                        } label: {
                            Label(detailsCopied ? LocalizedStringKey("Copié") : "Copier", systemImage: detailsCopied ? "checkmark" : "doc.on.doc")
                        }
                        Spacer()
                        if let detailsFile {
                            ShareLink(item: detailsFile) { Label("Partager", systemImage: "square.and.arrow.up") }
                        }
                    }
                    // Two frames of the game's GPU work, to replay away from the iPhone:
                    // recorded once the menu is closed.
                    HStack {
                        Button {
                            captureFile = session.startCapture(game: directory)
                            captureStatus = session.captureState
                            withAnimation(.spring(duration: 0.3)) { showingMenu = false }
                        } label: { Label("Capturer 2 images", systemImage: "record.circle") }
                        Spacer()
                        if let captureFile, captureStatus.hasPrefix("terminée") {
                            ShareLink(item: captureFile) { Label("Partager", systemImage: "square.and.arrow.up") }
                        }
                    }
                    if !captureStatus.isEmpty {
                        Text("Capture : " + captureStatus).font(.caption2).foregroundStyle(.secondary)
                    }
                }.padding(.top, 8)
            }
            .tint(.cyan)
            .onChange(of: showingDetails) { _, open in if open { refreshDetails() } }
#endif
        }
        .padding(24)
    }
#if MAXPS4_FEX_APP
    // Jouer, or the automatic test launch (autoStart).
    private func play() {
        // Shown only with a Metal device (see body).
        guard let device else { return }
        touch = 0; leftStick = .zero; rightStick = .zero; hasLaunched = true
        MaxPS4GameFolders.shared.remember(directory)
        let update = MaxPS4GameFolders.useUpdate(for: directory) ? MaxPS4GameFolders.shared.update(for: directory)?.url : nil
        let addons = MaxPS4GameFolders.shared.addons(for: directory)
        // Without developer mode the options take their default
        // values whatever was stored: TSO and native textures on
        // (Sonic Mania stutters without TSO), the profiler off.
        session.start(url: directory, update: update, addons: addons, device: device,
                      nativeTextures: !developer || nativeTextures, tso: !developer || tso,
                      outputHeight: outputHeight, unlockedRate: unlockedRate, profiling: developer && profiling,
                      frameTiming: developer && frameTiming)
    }
    // Start, end-of-session outcome and per-game settings, shown while no game runs.
    private var sessionPanel: some View {
        VStack(spacing: 18) {
            Text(directory.lastPathComponent).font(.title2.bold())
            if hasLaunched {
                Text("Session terminée. Consulte le menu pour les détails.")
                    .font(.footnote).foregroundStyle(.secondary)
                // Why a game stopped, for the player, with the report to send.
                let outcome = session.outcome
                if !outcome.missing.isEmpty {
                    Text("Ce jeu a appelé \(outcome.missing.count) fonctions PS4 que MaxPS4 ne gère pas encore : c’est sans doute ce qui le bloque.")
                        .font(.footnote).multilineTextAlignment(.center).frame(maxWidth: 320)
                }
                if outcome.crashed {
                    Text("Le jeu s’est arrêté sur une erreur.").font(.footnote).foregroundStyle(.orange)
                }
                if let report = outcome.report {
                    ShareLink(item: report) { Label("Partager le rapport de compatibilité", systemImage: "square.and.arrow.up") }
                        .font(.footnote).tint(.cyan)
                    Text("Rapport enregistré dans Fichiers › MaxPS4 › Rapports.")
                        .font(.caption2).foregroundStyle(.secondary)
                }
            }
            Button(hasLaunched ? "Rejouer" : "Jouer") { play() }
                .maxGlassButton(prominent: true).tint(.cyan)
            Picker("Affichage", selection: $scaling) {
                Text("Ajuster").tag("fit")
                Text("Remplir").tag("fill")
                Text("Étirer").tag("stretch")
            }.pickerStyle(.segmented).frame(maxWidth: 320)
            Picker("Résolution du jeu", selection: $outputHeight) {
                Text("1080p").tag(1080)
                Text("720p").tag(720)
            }.pickerStyle(.segmented).frame(maxWidth: 320)
            Text("Résolution annoncée au jeu : 720p peut alléger le rendu si le jeu s’y adapte.")
                .font(.caption2).foregroundStyle(.secondary).multilineTextAlignment(.center).frame(maxWidth: 320)
            Toggle("Débloquer 60 images/s", isOn: $unlockedRate)
                .font(.footnote).frame(maxWidth: 320)
            Text("Pour les jeux limités à 30 images/s par la PS4. Certains jeux peuvent alors tourner trop vite.")
                .font(.caption2).foregroundStyle(.secondary).multilineTextAlignment(.center).frame(maxWidth: 320)
            if developer {
                Toggle("Textures Metal natives (expérimental)", isOn: $nativeTextures)
                    .font(.footnote).frame(maxWidth: 320)
                Toggle("Ordre mémoire x86 (TSO)", isOn: $tso)
                    .font(.footnote).frame(maxWidth: 320)
                Toggle("Profileur processeur/GPU (diagnostic)", isOn: $profiling)
                    .font(.footnote).frame(maxWidth: 320)
                Toggle("Mesures de régularité Metal (diagnostic)", isOn: $frameTiming)
                    .font(.footnote).frame(maxWidth: 320)
            }
            Text("Les autres options sont dans Réglages › Jeux.")
                .font(.caption2).foregroundStyle(.secondary).frame(maxWidth: 320)
        }
        .padding(28)
        .maxGlass(RoundedRectangle(cornerRadius: 24), fallback: 0.08)
        .padding(24)
    }
    // The touch controls plus every connected controller, as one DualShock 4.
    // `stickAsDpad` also presses the D-pad with the left stick (2D games that
    // read only the D-pad); the stick's analog position is always sent.
    // Immediate touch update (between 120 Hz polls), for the player that owns
    // the touch controls only, with that player's whole state (touch plus its
    // own controllers). Sending the touch state to player 1 here put every
    // hybrid-mode touch on player 1 until the next poll, where PS4Pad kept it
    // as a tap, and blanked player 1's held controller buttons meanwhile.
    private func touchChanged() {
        // The current mode, even before the first poll of a session.
        if controllers.refresh(mode: padMode) { routingChanged() }
        let route = controllers.route
        switch route.touchPlayer {
        case 0?: session.input(padState(for: route.player1)); session.noteTouch(player: 0)
        case 1?: if let second = route.player2 { session.inputPlayer2(padState(for: second)); session.noteTouch(player: 1) }
        default: break
        }
    }
    // The menu's player lines and the session report's routing line, on
    // changes only (never per poll).
    private func routingChanged() {
        playerNames = controllers.names
        let modeName: String
        switch padMode {
        case .solo: modeName = "Solo"
        case .twoControllers: modeName = "2 manettes"
        case .hybrid: modeName = "Manette + tactile"
        }
        func describe(_ sources: MaxPS4InputSources<ObjectIdentifier>?) -> String {
            guard let sources, !sources.isEmpty else { return "aucune entrée" }
            var parts = controllers.controllers(sources).map { $0.vendorName ?? "manette" }
            if sources.touch { parts.append("tactile") }
            return parts.joined(separator: " + ")
        }
        session.setInputRouting("mode \(modeName) · J1 " + describe(controllers.route.player1)
            + " · J2 " + (controllers.route.player2 == nil ? "absent" : describe(controllers.route.player2)))
    }
    // Menu or interruption: every player's buttons and sticks are released,
    // player 2's too (a held hybrid-mode touch must not stay pressed there).
    private func releaseInputs() {
        touch = 0; leftStick = .zero; rightStick = .zero
        session.input(MaxPS4PadState())
        if controllers.route.player2 != nil { session.inputPlayer2(MaxPS4PadState()) }
    }
    // One player's state from its sources only: the touch controls when they
    // are this player's, and this player's controllers.
    private func padState(for sources: MaxPS4InputSources<ObjectIdentifier>) -> MaxPS4PadState {
        Self.padState(sources.touch ? touchPad : MaxPS4PadState(),
                      touchLeft: sources.touch ? leftStick : .zero, touchRight: sources.touch ? rightStick : .zero,
                      stickAsDpad: stickAsDpad, controllers: controllers.controllers(sources))
    }
    private static func padState(_ touchPad: MaxPS4PadState, touchLeft: CGPoint, touchRight: CGPoint,
                                 stickAsDpad: Bool, controllers: [GCController] = GCController.controllers()) -> MaxPS4PadState {
        typealias P = MaxPS4PadState
        var state = touchPad
        // Deflection to beat (dead zone first); the touch sticks compete too.
        var left = max(0.1, Float(abs(touchLeft.x) + abs(touchLeft.y)))
        var right = max(0.1, Float(abs(touchRight.x) + abs(touchRight.y)))
        func axis(_ value: Float) -> UInt8 { UInt8(max(0, min(255, ((value + 1) * 127.5).rounded()))) }
        func analog(_ value: Float) -> UInt8 { UInt8(max(0, min(255, (value * 255).rounded()))) }
        for controller in controllers {
            var b: UInt32 = 0
            if let pad = controller.extendedGamepad {
                let lx = pad.leftThumbstick.xAxis.value, ly = pad.leftThumbstick.yAxis.value
                let rx = pad.rightThumbstick.xAxis.value, ry = pad.rightThumbstick.yAxis.value
                if pad.dpad.left.isPressed || (stickAsDpad && lx < -0.3) { b |= P.left }
                if pad.dpad.right.isPressed || (stickAsDpad && lx > 0.3) { b |= P.right }
                if pad.dpad.up.isPressed || (stickAsDpad && ly > 0.3) { b |= P.up }
                if pad.dpad.down.isPressed || (stickAsDpad && ly < -0.3) { b |= P.down }
                if pad.buttonA.isPressed { b |= P.cross }
                if pad.buttonB.isPressed { b |= P.circle }
                if pad.buttonX.isPressed { b |= P.square }
                if pad.buttonY.isPressed { b |= P.triangle }
                if pad.buttonMenu.isPressed { b |= P.options }
                if pad.leftShoulder.isPressed { b |= P.l1 }
                if pad.rightShoulder.isPressed { b |= P.r1 }
                if pad.leftTrigger.isPressed { b |= P.l2 }
                if pad.rightTrigger.isPressed { b |= P.r2 }
                if pad.leftThumbstickButton?.isPressed == true { b |= P.l3 }
                if pad.rightThumbstickButton?.isPressed == true { b |= P.r3 }
                // The touchpad click; on other controllers the View/Select button.
                if let dualSense = pad as? GCDualSenseGamepad {
                    if dualSense.touchpadButton.isPressed { b |= P.touchpad }
                } else if let dualShock = pad as? GCDualShockGamepad {
                    if dualShock.touchpadButton.isPressed { b |= P.touchpad }
                } else if pad.buttonOptions?.isPressed == true { b |= P.touchpad }
                state.l2 = max(state.l2, analog(pad.leftTrigger.value))
                state.r2 = max(state.r2, analog(pad.rightTrigger.value))
                // PS4 sticks grow downwards; the most deflected controller wins.
                if abs(lx) + abs(ly) > left { left = abs(lx) + abs(ly); state.lx = axis(lx); state.ly = axis(-ly) }
                if abs(rx) + abs(ry) > right { right = abs(rx) + abs(ry); state.rx = axis(rx); state.ry = axis(-ry) }
            } else if let pad = controller.microGamepad {
                if pad.dpad.xAxis.value < -0.3 { b |= P.left }
                if pad.dpad.xAxis.value > 0.3 { b |= P.right }
                if pad.dpad.yAxis.value > 0.3 { b |= P.up }
                if pad.dpad.yAxis.value < -0.3 { b |= P.down }
                if pad.buttonA.isPressed { b |= P.cross }
                if pad.buttonX.isPressed { b |= P.square }
                if pad.buttonMenu.isPressed { b |= P.options }
            }
            state.buttons |= b
        }
        return state
    }
    // The touch buttons and sticks; with `stickAsDpad` the left stick also
    // presses the D-pad (the touch arrows stay beside it).
    private var touchPad: MaxPS4PadState {
        typealias P = MaxPS4PadState
        func axis(_ value: CGFloat) -> UInt8 { UInt8(max(0, min(255, ((value + 1) * 127.5).rounded()))) }
        var state = P.touch(touch)
        if leftStick != .zero { state.lx = axis(leftStick.x); state.ly = axis(leftStick.y) }
        if rightStick != .zero { state.rx = axis(rightStick.x); state.ry = axis(rightStick.y) }
        if stickAsDpad {
            if leftStick.x < -0.3 { state.buttons |= P.left }
            if leftStick.x > 0.3 { state.buttons |= P.right }
            if leftStick.y < -0.3 { state.buttons |= P.up }
            if leftStick.y > 0.3 { state.buttons |= P.down }
        }
        return state
    }
    private static func gamepadConnected() -> Bool {
        GCController.controllers().contains { $0.extendedGamepad != nil || $0.microGamepad != nil }
    }
    private var screenControls: some View {
        GeometryReader { geometry in
            let base: CGFloat = max(44, min(56, (geometry.size.width - 32) / 6))
            let size: CGFloat = max(36, min(80, base * CGFloat(touchScale)))
            // Select and Start, as on retro pads: the PS4's touchpad click and
            // Options (a PS4 game reads no Share button).
            VStack(spacing: 0) {
                HStack(spacing: 10) {
                    pill("Select", label: "Select, pavé tactile", bit: MaxPS4PadState.touchpad)
                    pill("Start", label: "Start, Options", bit: MaxPS4PadState.options)
                }
                Spacer(minLength: 0)
            }.frame(maxWidth: .infinity)
            // Shoulder buttons below the menu button's corner.
            VStack {
                HStack {
                    VStack(spacing: 8) {
                        control("L2", label: "L2", bit: MaxPS4PadState.l2, size: size * 0.8)
                        control("L1", label: "L1", bit: MaxPS4PadState.l1, size: size * 0.8)
                    }
                    Spacer(minLength: 0)
                    VStack(spacing: 8) {
                        control("R2", label: "R2", bit: MaxPS4PadState.r2, size: size * 0.8)
                        control("R1", label: "R1", bit: MaxPS4PadState.r1, size: size * 0.8)
                    }
                }
                Spacer(minLength: 0)
            }.padding(.top, 56)
            HStack(alignment: .bottom, spacing: 0) {
                // The D-pad, then the left stick beside it.
                HStack(alignment: .bottom, spacing: size * 0.25) {
                    VStack(spacing: 0) {
                        controlFace("↑", label: "Haut", bit: 0x10, size: size)
                        HStack(spacing: 0) {
                            controlFace("←", label: "Gauche", bit: 0x80, size: size)
                            Color.clear.frame(width: size, height: size).allowsHitTesting(false)
                            controlFace("→", label: "Droite", bit: 0x20, size: size)
                        }
                        controlFace("↓", label: "Bas", bit: 0x40, size: size)
                    }.overlay(ControlTouchLayer(reading: ControlTouchLayer.arrows,
                                                  changed: { bits in touch = touch & ~0xf0 | bits; touchChanged() },
                                                  arrived: { session.touchArrived($0) }).accessibilityHidden(true))
                    stickControl($leftStick, name: "L", label: "Stick gauche", click: MaxPS4PadState.l3, size: size * 2)
                }
                Spacer(minLength: 0)
                // Where a DualShock 4 has it: below and left of the face buttons.
                if rightStickShown {
                    stickControl($rightStick, name: "R", label: "Stick droit", click: MaxPS4PadState.r3, size: size * 1.9).padding(.trailing, size * 0.25)
                }
                VStack(spacing: 0) {
                    control("△", label: "Triangle", bit: 0x1000, size: size)
                    HStack(spacing: 0) {
                        control("□", label: "Carré", bit: 0x8000, size: size)
                        Color.clear.frame(width: size, height: size).allowsHitTesting(false)
                        control("○", label: "Rond", bit: 0x2000, size: size)
                    }
                    control("✕", label: "Croix, sauter", bit: 0x4000, size: size)
                }
            }.frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
        }
        .padding(6)
        .opacity(touchOpacity)
        .accessibilityIdentifier("maxps4.game.controls")
    }

    // A touch stick: full deflection at 80% of the radius; the knob stays inside the ring.
    private func stickControl(_ stick: Binding<CGPoint>, name: String, label: LocalizedStringKey, click: UInt32, size: CGFloat) -> some View {
        let radius = size / 2, position = stick.wrappedValue, active = position != .zero || touch & click != 0
        return ZStack {
            Circle().fill(Color.black.opacity(0.25))
                .overlay(Circle().stroke(active ? Color.cyan : Color.white.opacity(0.35), lineWidth: 1))
            Text(verbatim: name).font(.system(size: 14, weight: .bold, design: .rounded))
                .foregroundStyle(.white.opacity(active ? 1 : 0.85))
                .frame(width: size * 0.42, height: size * 0.42)
                .background(active ? Color.cyan.opacity(0.50) : Color.white.opacity(0.18), in: Circle())
                .overlay(Circle().stroke(active ? Color.cyan : Color.white.opacity(0.35), lineWidth: 1))
                .offset(x: position.x * radius * 0.6, y: position.y * radius * 0.6)
        }
        .frame(width: size, height: size)
        .shadow(color: .purple.opacity(active ? 0.45 : 0.15), radius: 6)
        .contentShape(Circle())
        .accessibilityLabel(label)
        .overlay(StickTouchLayer(moved: { point in
            guard let point else { stick.wrappedValue = .zero; touchChanged(); return }
            var x = (point.x - radius) / (radius * 0.8)
            var y = (point.y - radius) / (radius * 0.8)
            let length = (x * x + y * y).squareRoot()
            if length > 1 { x /= length; y /= length }
            stick.wrappedValue = CGPoint(x: x, y: y)
            touchChanged()
        }, clicked: { down in
            touch = down ? touch | click : touch & ~click
            touchChanged()
        }, arrived: { session.touchArrived($0) }).accessibilityHidden(true))
    }


    private func control(_ name: String, label: LocalizedStringKey, bit: UInt32, size: CGFloat) -> some View {
        controlFace(name, label: label, bit: bit, size: size)
            .overlay(ControlTouchLayer(reading: { _, _ in bit },
                                       changed: { bits in touch = touch & ~bit | bits; touchChanged() },
                                       arrived: { session.touchArrived($0) }).accessibilityHidden(true))
    }

    // A small pill-shaped button (Select, Start); its touch area stays 44 pt
    // tall around the 22 pt pill.
    private func pill(_ name: String, label: LocalizedStringKey, bit: UInt32) -> some View {
        let pressed = touch & bit != 0
        return Text(verbatim: name)
            .font(.system(size: 9, weight: .bold, design: .rounded))
            .foregroundStyle(.white.opacity(pressed ? 1 : 0.85))
            .frame(width: 46, height: 22)
            .background(pressed ? Color.cyan.opacity(0.50) : Color.black.opacity(0.25), in: Capsule())
            .overlay(Capsule().stroke(pressed ? Color.cyan : Color.white.opacity(0.35), lineWidth: 1))
            .shadow(color: .purple.opacity(pressed ? 0.45 : 0.15), radius: 4)
            .frame(width: 46, height: 44)
            .contentShape(Rectangle())
            .accessibilityLabel(label).accessibilityAddTraits(.isButton)
            .accessibilityAction { touch |= bit; touchChanged(); touch &= ~bit }
            .overlay(ControlTouchLayer(reading: { _, _ in bit },
                                       changed: { bits in touch = touch & ~bit | bits; touchChanged() },
                                       arrived: { session.touchArrived($0) }).accessibilityHidden(true))
    }

    private func controlFace(_ name: String, label: LocalizedStringKey, bit: UInt32, size: CGFloat) -> some View {
        let pressed = touch & bit != 0
        return Text(name)
            .font(.system(size: name.count > 3 ? 10 : name.count == 2 ? 14 : 22, weight: .bold, design: .rounded))
            .foregroundStyle(.white.opacity(pressed ? 1 : 0.85))
            .frame(width: size, height: size)
            .background(pressed ? Color.cyan.opacity(0.50) : Color.black.opacity(0.25), in: Circle())
            .overlay(Circle().stroke(pressed ? Color.cyan : Color.white.opacity(0.35), lineWidth: 1))
            .shadow(color: .purple.opacity(pressed ? 0.45 : 0.15), radius: 6)
            .contentShape(Circle())
            .accessibilityLabel(label).accessibilityAddTraits(.isButton)
            .accessibilityAction {
                touch |= bit; touchChanged()
                touch &= ~bit
            }
    }
#endif
}

#if MAXPS4_FEX_APP
// The touch pad's vibrations: a short tap when a button goes down (stronger
// for a stick click), unless "Vibrations des touches" is off.
final class MaxPS4Haptics {
    static let key = "maxps4.touch.haptics"
    private let light = UIImpactFeedbackGenerator(style: .light)
    private let medium = UIImpactFeedbackGenerator(style: .medium)
    private var enabled: Bool { UserDefaults.standard.object(forKey: Self.key) as? Bool ?? true }
    func prepare() { if enabled { light.prepare() } }
    func tap(heavier: Bool = false) {
        guard enabled else { return }
        let generator = heavier ? medium : light
        generator.impactOccurred(intensity: heavier ? 1.0 : 0.75)
        generator.prepare()
    }
}
// A touch control read straight from UIKit touches: no gesture recognizer or
// SwiftUI update between the finger and the pad. `reading` gives the buttons a
// point of the control presses, `changed` receives them.
private struct ControlTouchLayer: UIViewRepresentable {
    let reading: (CGPoint, CGSize) -> UInt32
    let changed: (UInt32) -> Void
    let arrived: (TimeInterval) -> Void
    // The arrows: a thumb slides between them and reaches the diagonals, in
    // eight 45° sectors around the centre.
    static func arrows(at point: CGPoint, in size: CGSize) -> UInt32 {
        let x = point.x - size.width / 2, y = point.y - size.height / 2
        guard max(abs(x), abs(y)) > size.width * 0.08 else { return 0 }
        var bits: UInt32 = 0
        if abs(x) > abs(y) * 0.414 { bits |= x < 0 ? 0x80 : 0x20 }
        if abs(y) > abs(x) * 0.414 { bits |= y < 0 ? 0x10 : 0x40 }
        return bits
    }
    final class Surface: UIView {
        // A tap stays pressed this long: the game reads the pad twice a frame
        // and passes it on between threads, so a shorter one can get lost.
        private static let shortestPress: TimeInterval = 0.08
        var reading: (CGPoint, CGSize) -> UInt32 = { _, _ in 0 }
        var changed: (UInt32) -> Void = { _ in }
        var arrived: (TimeInterval) -> Void = { _ in }
        private var finger: UITouch?
        private var pressed: UInt32 = 0
        private var pressedAt: TimeInterval = 0
        private var release: DispatchWorkItem?
        private let haptics = MaxPS4Haptics()
        private func press(_ bits: UInt32) {
            release?.cancel(); release = nil
            guard bits != pressed else { return }
            // A tap for each button newly down, a thumb sliding onto a diagonal included.
            if bits & ~pressed != 0 { haptics.tap() }
            if pressed == 0 { pressedAt = ProcessInfo.processInfo.systemUptime }
            pressed = bits
            changed(bits)
        }
        private func lift() {
            finger = nil
            let left = Self.shortestPress - (ProcessInfo.processInfo.systemUptime - pressedAt)
            guard pressed != 0, left > 0 else { press(0); return }
            let work = DispatchWorkItem { [weak self] in self?.press(0) }
            release = work
            DispatchQueue.main.asyncAfter(deadline: .now() + left, execute: work)
        }
        override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
            guard finger == nil, let touch = touches.first else { return }
            finger = touch
            haptics.prepare()
            press(reading(touch.location(in: self), bounds.size))
            arrived(ProcessInfo.processInfo.systemUptime - touch.timestamp)
        }
        override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
            if let finger, touches.contains(finger) { press(reading(finger.location(in: self), bounds.size)) }
        }
        override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
            if let finger, touches.contains(finger) { lift() }
        }
        override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
            if let finger, touches.contains(finger) { lift() }
        }
    }
    func makeUIView(context: Context) -> Surface {
        let surface = Surface()
        surface.backgroundColor = .clear
        return surface
    }
    func updateUIView(_ surface: Surface, context: Context) {
        surface.reading = reading; surface.changed = changed; surface.arrived = arrived
    }
}
#endif
#if MAXPS4_FEX_APP
// A touch stick, read like the buttons. A second touch soon after the last one
// clicks it (L3, R3) until the finger lifts, and it still moves meanwhile.
private struct StickTouchLayer: UIViewRepresentable {
    let moved: (CGPoint?) -> Void
    let clicked: (Bool) -> Void
    let arrived: (TimeInterval) -> Void
    final class Surface: UIView {
        private static let secondTouch: TimeInterval = 0.3, shortestClick: TimeInterval = 0.08
        var moved: (CGPoint?) -> Void = { _ in }
        var clicked: (Bool) -> Void = { _ in }
        var arrived: (TimeInterval) -> Void = { _ in }
        private var finger: UITouch?
        private var lifted: TimeInterval = 0
        private var clickedAt: TimeInterval?
        private let haptics = MaxPS4Haptics()
        private func lift(_ touch: UITouch) {
            finger = nil; lifted = touch.timestamp
            moved(nil)
            guard let clickedAt else { return }
            self.clickedAt = nil
            let left = Self.shortestClick - (touch.timestamp - clickedAt)
            DispatchQueue.main.asyncAfter(deadline: .now() + max(left, 0)) { [weak self] in self?.clicked(false) }
        }
        override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
            guard finger == nil, let touch = touches.first else { return }
            finger = touch
            if touch.timestamp - lifted < Self.secondTouch { clickedAt = touch.timestamp; clicked(true); haptics.tap(heavier: true) }
            else { haptics.prepare() }
            moved(touch.location(in: self))
            arrived(ProcessInfo.processInfo.systemUptime - touch.timestamp)
        }
        override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
            if let finger, touches.contains(finger) { moved(finger.location(in: self)) }
        }
        override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
            if let finger, touches.contains(finger) { lift(finger) }
        }
        override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
            if let finger, touches.contains(finger) { lift(finger) }
        }
    }
    func makeUIView(context: Context) -> Surface {
        let surface = Surface()
        surface.backgroundColor = .clear
        return surface
    }
    func updateUIView(_ surface: Surface, context: Context) {
        surface.moved = moved; surface.clicked = clicked; surface.arrived = arrived
    }
}
#endif

#if MAXPS4_FEX_APP
// Which GCController drives which player (MaxPS4InputRoute). A reference type
// held in @State, so the 120 Hz input poll updates it without redrawing the
// view; `names` feeds the menu only when controllers or the mode change.
final class MaxPS4ControllerRouter {
    private var slots = MaxPS4ControllerSlots<ObjectIdentifier>(players: 1)
    private var byKey: [ObjectIdentifier: GCController] = [:]
    private var mode = MaxPS4PadMode.solo
    private(set) var route = MaxPS4InputRoute<ObjectIdentifier>()
    // True when the route or the mode changed since the previous call.
    @discardableResult
    func refresh(mode: MaxPS4PadMode) -> Bool {
        let previous = (route, self.mode)
        let present = GCController.controllers().filter { $0.extendedGamepad != nil || $0.microGamepad != nil }
        byKey = Dictionary(uniqueKeysWithValues: present.map { (ObjectIdentifier($0), $0) })
        self.mode = mode
        route = .route(mode: mode, connected: present.map(ObjectIdentifier.init), slots: &slots)
        let changed = previous.0 != route || previous.1 != mode
        // The controller's own player light, outside Solo (left as it was there).
        guard mode != .solo else { return changed }
        for controller in present {
            let key = ObjectIdentifier(controller)
            let index: GCControllerPlayerIndex = route.player1.controllers.contains(key) ? .index1
                : route.player2?.controllers.contains(key) == true ? .index2 : .indexUnset
            if controller.playerIndex != index { controller.playerIndex = index }
        }
        return changed
    }
    func controllers(_ sources: MaxPS4InputSources<ObjectIdentifier>) -> [GCController] {
        sources.controllers.compactMap { byKey[$0] }
    }
    // Controller names of players 1 and 2 for the menu (nil: none).
    var names: [String?] {
        guard mode != .solo else { return [nil, nil] }
        func name(_ sources: MaxPS4InputSources<ObjectIdentifier>?) -> String? {
            sources.flatMap { controllers($0).first }.map { $0.vendorName ?? "Manette" }
        }
        return [name(route.player1), name(route.player2)]
    }
}
#endif
