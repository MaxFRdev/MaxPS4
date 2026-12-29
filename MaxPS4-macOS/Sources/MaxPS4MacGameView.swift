import SwiftUI
import AppKit
import MetalKit

// The game's MTKView, shown by the shared display (MaxPS4GameDisplay.swift).
struct MaxPS4MacMetalSurface: NSViewRepresentable {
    let handle: Handle
    let device: MTLDevice
    let source: MaxPS4GameSource?
    let active: Bool
    let scaling: String
    let report: (String) -> Void
    let failed: (String) -> Void
    let fps: (Double) -> Void
    // Lets the game view drive the display while the window is hidden.
    final class Handle { weak var renderer: GameMetalDisplay? }
    final class Coordinator { var renderer: GameMetalDisplay? }
    func makeCoordinator() -> Coordinator { Coordinator() }
    func makeNSView(context: Context) -> MTKView {
        let view = MTKView(frame: .zero, device: device)
        view.colorPixelFormat = .bgra8Unorm_srgb
        view.clearColor = MTLClearColorMake(0, 0, 0, 1)
        // 120 Hz on a ProMotion screen: more chances to show a new copy early.
        view.preferredFramesPerSecond = 120; view.isPaused = true
        do {
            context.coordinator.renderer = try GameMetalDisplay(device: device, report: report, failed: failed)
            view.delegate = context.coordinator.renderer
            handle.renderer = context.coordinator.renderer
        } catch { DispatchQueue.main.async { failed(error.localizedDescription) } }
        return view
    }
    func updateNSView(_ view: MTKView, context: Context) {
        context.coordinator.renderer?.report = report
        context.coordinator.renderer?.failed = failed
        context.coordinator.renderer?.fps = fps
        if let probe = MaxPS4MacProbe.shared {
            context.coordinator.renderer?.presentedFrame = { [weak probe] texture, event, value in
                probe?.presented(texture, event: event, value: value)
            }
        }
        context.coordinator.renderer?.scaling = scaling
        context.coordinator.renderer?.use(source)
        view.isPaused = !active || context.coordinator.renderer == nil
        if !active { context.coordinator.renderer?.cancel() }
    }
    static func dismantleNSView(_ view: MTKView, coordinator: Coordinator) {
        view.isPaused = true; view.delegate = nil
        coordinator.renderer?.cancel(); coordinator.renderer?.use(nil)
        view.releaseDrawables(); coordinator.renderer = nil
    }
}

// One game in the window: it starts at once, Échap opens its menu (pause).
struct MaxPS4MacGameView: View {
    let directory: URL
    let quit: () -> Void
    @StateObject private var session = MaxPS4GameSession()
    @State private var device = MTLCreateSystemDefaultDevice()
    @State private var input = MaxPS4MacInput()
    @State private var surface = MaxPS4MacMetalSurface.Handle()
    @State private var activity: NSObjectProtocol?
    @State private var started = false
    @State private var paused = false
    @State private var fps = 0.0
    @State private var showingReport = false
    @State private var reportText = ""
    @State private var savedReport: URL?
    @AppStorage("maxps4.display.scaling") private var scaling = "fit"
    @AppStorage("maxps4.video.height") private var outputHeight = 1080
    @AppStorage("maxps4.video.unlockedRate") private var unlockedRate = false
    @AppStorage("maxps4.display.fpsCounter") private var fpsCounter = true
    private let poll = Timer.publish(every: 1.0 / 120, on: .main, in: .common).autoconnect()
    private let probeReport = Timer.publish(every: 5, on: .main, in: .common).autoconnect()
    private var title: String { MaxPS4GameFolders.shared.describe(directory).name }

    var body: some View {
        ZStack {
            Color.black
            if let device {
                MaxPS4MacMetalSurface(handle: surface, device: device, source: session.source, active: session.running,
                    scaling: scaling, report: session.presented, failed: session.failed,
                    fps: { value in fps = value; MaxPS4MacProbe.shared?.update(fps: value) })
                if fpsCounter && session.running && session.hasPresented { fpsBadge }
                if session.running && !session.hasPresented { loading }
                if !session.running { ended }
            } else {
                Text("Metal n’est pas disponible sur ce Mac.")
            }
            if paused && session.running { menu }
        }
        .navigationTitle(title)
        .onAppear {
            // App Nap would slow the game's timers while the window is hidden.
            activity = ProcessInfo.processInfo.beginActivity(options: [.userInitiated, .latencyCritical],
                reason: "MaxPS4 : jeu en cours")
            input.onEscape = { escape() }
            input.start()
            // onAppear runs again when a hidden window is shown again (the probe):
            // starting again would stop the running game.
            if !started { started = true; play() }
        }
        .onDisappear {
            input.stop(); session.stop()
            if let activity { ProcessInfo.processInfo.endActivity(activity) }
        }
        .onReceive(poll) { _ in
            // A hidden or covered window gets no draws: the game goes on anyway.
            surface.renderer?.refreshWithoutScreen(active: session.running && !paused)
            guard session.running, !paused else { return }
            let state = input.state()
            session.input(MaxPS4MacProbe.shared?.pad(state) ?? state)
        }
        .onReceive(NotificationCenter.default.publisher(for: MaxPS4MacQuit.notification)) { _ in
            input.stop(); session.stop()
        }
        .onChange(of: session.running) { _, running in
            MaxPS4MacProbe.shared?.setRunning(running, reason: session.report)
        }
        // The live page's Redémarrer: the game starts again in the same window.
        .onReceive(NotificationCenter.default.publisher(for: MaxPS4MacProbe.restart)) { _ in
            if session.running { session.stop() }
            DispatchQueue.main.asyncAfter(deadline: .now() + 1) { play() }
        }
        .onReceive(probeReport) { _ in
            guard MaxPS4MacProbe.shared != nil, session.running else { return }
            MaxPS4MacProbe.shared?.update(report: session.report)
            MaxPS4MacProbe.log("rapport : \(session.report)")
        }
        // Keys held while another app takes the focus would stay pressed.
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didResignActiveNotification)) { _ in
            input.release(); session.input(MaxPS4PadState())
        }
        .onChange(of: paused) { _, open in
            input.capturing = !open
            session.setPaused(open)
            if open { session.input(MaxPS4PadState()) }
        }
        .sheet(isPresented: $showingReport) { reportSheet }
    }

    private func play() {
        guard let device else { return }
        paused = false
        MaxPS4GameFolders.shared.remember(directory)
        let update = MaxPS4GameFolders.useUpdate(for: directory) ? MaxPS4GameFolders.shared.update(for: directory)?.url : nil
        let addons = MaxPS4GameFolders.shared.addons(for: directory)
        // The iPhone app's defaults: TSO and native textures on, no profiler.
        session.start(url: directory, update: update, addons: addons, device: device,
                      nativeTextures: true, tso: true, outputHeight: outputHeight,
                      unlockedRate: unlockedRate)
    }
    private func escape() {
        if showingReport { showingReport = false; return }
        if session.running { withAnimation(.easeOut(duration: 0.15)) { paused.toggle() } } else { quit() }
    }
    private func leave() {
        input.stop(); session.stop(); quit()
    }
    private func openReport() {
        reportText = session.sharedReport
        savedReport = MaxPS4Reports.save(reportText, for: directory)
        showingReport = true
    }

    private var fpsBadge: some View {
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
    }

    private var loading: some View {
        VStack(spacing: 12) {
            ProgressView().controlSize(.large)
            Text(session.report).font(.callout).multilineTextAlignment(.center)
                .frame(maxWidth: 520)
            Text("Échap : menu du jeu").font(.footnote).foregroundStyle(.secondary)
        }
        .padding(24)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 20))
    }

    // After the game stopped (quit, crash or end): why, and what next.
    private var ended: some View {
        VStack(spacing: 14) {
            Text(title).font(.title2.bold())
            let outcome = session.outcome
            if !outcome.missing.isEmpty {
                Text("Ce jeu a appelé \(outcome.missing.count) fonctions PS4 que MaxPS4 ne gère pas encore : c’est sans doute ce qui le bloque.")
                    .multilineTextAlignment(.center).frame(maxWidth: 460)
            }
            if outcome.crashed { Text("Le jeu s’est arrêté sur une erreur.").foregroundStyle(.orange) }
            ScrollView {
                Text(session.report).font(.system(.footnote, design: .monospaced))
                    .textSelection(.enabled).frame(maxWidth: .infinity, alignment: .leading)
            }
            .frame(maxWidth: 640, maxHeight: 220)
            HStack {
                Button("Relancer") { play() }.buttonStyle(.borderedProminent)
                Button("Rapport complet") { openReport() }
                if let report = outcome.report {
                    Button("Afficher dans le Finder") { NSWorkspace.shared.activateFileViewerSelecting([report]) }
                }
                Button("Bibliothèque") { leave() }.keyboardShortcut(.cancelAction)
            }
        }
        .padding(28)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 24))
        .padding(40)
    }

    // The game menu, over the paused game.
    private var menu: some View {
        ZStack {
            Color.black.opacity(0.45).onTapGesture { paused = false }
            VStack(spacing: 12) {
                Text(title).font(.title3.bold()).lineLimit(1)
                Button { paused = false } label: {
                    Label("Reprendre", systemImage: "play.fill").frame(maxWidth: .infinity)
                }
                .buttonStyle(.borderedProminent).controlSize(.large)
                Button { NSApp.keyWindow?.toggleFullScreen(nil) } label: {
                    Label("Plein écran", systemImage: "arrow.up.left.and.arrow.down.right").frame(maxWidth: .infinity)
                }
                .controlSize(.large)
                Button { openReport() } label: {
                    Label("Rapport de session", systemImage: "doc.text").frame(maxWidth: .infinity)
                }
                .controlSize(.large)
                Button(role: .destructive) { leave() } label: {
                    Label("Quitter le jeu", systemImage: "xmark").frame(maxWidth: .infinity)
                }
                .controlSize(.large)
                Text("Échap : reprendre").font(.footnote).foregroundStyle(.secondary)
            }
            .padding(24)
            .frame(width: 320)
            .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 24))
        }
    }

    private var reportSheet: some View {
        VStack(alignment: .leading, spacing: 12) {
            Text("Rapport de session").font(.title3.bold())
            ScrollView {
                Text(reportText).font(.system(.footnote, design: .monospaced))
                    .textSelection(.enabled).frame(maxWidth: .infinity, alignment: .leading)
            }
            HStack {
                Button("Copier") {
                    NSPasteboard.general.clearContents()
                    NSPasteboard.general.setString(reportText, forType: .string)
                }
                if let savedReport {
                    Button("Afficher dans le Finder") { NSWorkspace.shared.activateFileViewerSelecting([savedReport]) }
                }
                Spacer()
                Button("Fermer") { showingReport = false }.keyboardShortcut(.defaultAction)
            }
        }
        .padding(20)
        .frame(width: 720, height: 520)
    }
}
