import SwiftUI
import AppKit

// MaxPS4 on a Mac with Apple silicon: the iPhone app's engine (FEXCore JIT,
// PS4 system functions, GNM/PM4 to Metal) in a window, with a game library,
// controllers and the keyboard. macOS gives JIT memory directly, so nothing
// has to be activated before playing.
@main
struct MaxPS4MacApp: App {
    @NSApplicationDelegateAdaptor(MaxPS4MacAppDelegate.self) private var appDelegate
    var body: some Scene {
        WindowGroup("MaxPS4") {
            MaxPS4MacRootView()
                .frame(minWidth: 960, minHeight: 600)
                .preferredColorScheme(.dark)
        }
        .defaultSize(width: 1280, height: 760)
        .commands {
            // One game at a time: the engine runs one session per process.
            CommandGroup(replacing: .newItem) {}
        }
        Settings {
            MaxPS4MacSettingsView()
                .preferredColorScheme(.dark)
        }
    }
}

final class MaxPS4MacAppDelegate: NSObject, NSApplicationDelegate {
    // --serve runs in the background: no Dock icon, no menu bar, no window
    // (the game goes on hidden; the live page shows it and can stop it).
    // --show keeps the window.
    private var background: Bool { MaxPS4MacLaunch.serve != nil && !CommandLine.arguments.contains("--show") }
    func applicationWillFinishLaunching(_ notification: Notification) {
        if background { NSApp.setActivationPolicy(.accessory) }
    }
    private func hideWindows() {
        guard background else { return }
        for window in NSApp.windows where window.isVisible { window.orderOut(nil) }
    }
    func applicationDidFinishLaunching(_ notification: Notification) {
        // A run that ended with the app left a live report: keep it as a closure report.
        MaxPS4Reports.recoverClosures()
        if let game = MaxPS4MacLaunch.game { FileHandle.standardError.write(Data("MaxPS4: --play \(game.path)\n".utf8)) }
        _ = MaxPS4MacProbe.shared
        // The probe plays silently unless --sound; its page toggles the sound.
        if MaxPS4MacLaunch.serve != nil || MaxPS4MacLaunch.frames != nil {
            MaxPS4GameAudio.muted = !CommandLine.arguments.contains("--sound")
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.5) { [weak self] in self?.ensureGameWindow() }
        // Once the game window exists and the game started (hidden, it goes on).
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) { [weak self] in self?.hideWindows() }
        MaxPS4MacProbeServer.shared?.start()
        if let seconds = MaxPS4MacLaunch.quitAfter {
            DispatchQueue.main.asyncAfter(deadline: .now() + seconds) {
                if let probe = MaxPS4MacProbe.shared { MaxPS4MacProbe.log("\(probe.flips) image(s) présentée(s)") }
                MaxPS4MacQuit.now(reason: "--quit-after \(Int(seconds)) s reached")
            }
        }
    }
    // Launched hidden (open -g -j) after a quit, SwiftUI may restore no
    // window, so --play would never start: open one ourselves.
    private var fallbackWindow: NSWindow?
    private func ensureGameWindow() {
        guard MaxPS4MacLaunch.game != nil, !NSApp.windows.contains(where: { $0.contentView != nil && $0.frame.height > 200 }) else { return }
        FileHandle.standardError.write(Data("MaxPS4: no window restored, opening the game window\n".utf8))
        let window = NSWindow(contentRect: NSRect(x: 80, y: 80, width: 1280, height: 760),
                              styleMask: [.titled, .closable, .miniaturizable, .resizable], backing: .buffered, defer: false)
        window.title = "MaxPS4"
        window.isReleasedWhenClosed = false
        window.contentView = NSHostingView(rootView: MaxPS4MacRootView()
            .frame(minWidth: 960, minHeight: 600).preferredColorScheme(.dark))
        window.orderFront(nil)
        fallbackWindow = window
    }
    // Opening MaxPS4 again (Dock, Finder) while the probe runs hidden: no new
    // window, which tore the hidden game view down and ended the session;
    // the live page opens in the browser instead.
    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        guard background, let port = MaxPS4MacLaunch.serve,
              let page = URL(string: "http://127.0.0.1:\(port)/") else { return true }
        FileHandle.standardError.write(Data("MaxPS4: opened again while serving, showing the live page\n".utf8))
        NSWorkspace.shared.open(page)
        hideWindows()
        return false
    }
    // ⌘Q or a Quit Apple event while the probe runs hidden: the live page's
    // Arrêter button quits it (MaxPS4MacQuit), not a stray shortcut.
    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        guard background else { return .terminateNow }
        FileHandle.standardError.write(Data("MaxPS4: quit refused while serving, use the live page's Arrêter button\n".utf8))
        hideWindows()
        return .terminateCancel
    }
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { !background }
}

// Test launches from the Terminal, so a run can be reproduced and its stderr
// kept: `MaxPS4 --play <game folder> [--quit-after <seconds>]` starts the
// game at once and quits after that many seconds (the live report stays in
// ~/Documents/MaxPS4/Rapports). --frames <directory> and --press make it the
// boot probe with Metal (MaxPS4MacProbe.swift).
// Quits once the game's threads are stopped, with _exit: exit() ran the C++
// static destructors under the game's still running threads ("mutex lock
// failed" aborts), and after a stop it ended with the main thread gone and
// the process left alive. The game view stops its session on this
// notification; the close runs on the engine's serial queue, so a block
// queued after it marks the end. 5 s at most, timed on a thread of its own.
enum MaxPS4MacQuit {
    static let notification = Notification.Name("MaxPS4MacQuit")
    static func now(reason: String) {
        FileHandle.standardError.write(Data("MaxPS4: \(reason), stopping the game then quitting\n".utf8))
        // Off the main thread: the stop has been seen to end the main thread.
        Thread.detachNewThread {
            Thread.sleep(forTimeInterval: 0.3)
            MaxPS4FEXMetalExecution.queue.async {
                FileHandle.standardError.write(Data("MaxPS4: game stopped, quitting\n".utf8))
                _exit(0)
            }
            Thread.sleep(forTimeInterval: 5)
            FileHandle.standardError.write(Data("MaxPS4: the game did not stop within 5 s, leaving\n".utf8))
            _exit(0)
        }
        NotificationCenter.default.post(name: notification, object: nil)
    }
}

enum MaxPS4MacLaunch {
    static func value(after flag: String) -> String? {
        let arguments = CommandLine.arguments
        guard let index = arguments.firstIndex(of: flag), index + 1 < arguments.count else { return nil }
        return arguments[index + 1]
    }
    static let game: URL? = value(after: "--play").map { URL(fileURLWithPath: $0, isDirectory: true) }
    // The game of --play goes to the first window only: one session per process.
    private static var gameTaken = false
    static func takeGame() -> URL? {
        guard !gameTaken else { return nil }
        gameTaken = true
        return game
    }
    static let quitAfter: Double? = value(after: "--quit-after").flatMap(Double.init)
    // Boot-probe mode (MaxPS4MacProbe.swift).
    static let frames: URL? = value(after: "--frames").map { URL(fileURLWithPath: $0, isDirectory: true) }
    static let press = CommandLine.arguments.contains("--press")
    static let serve: UInt16? = value(after: "--serve").flatMap { UInt16($0) }
}

// The library, or the game being played in the same window.
struct MaxPS4MacRootView: View {
    // Taken when a window really appears (a window SwiftUI builds but never
    // shows, launched hidden, must not keep the game from the fallback one).
    @State private var playing: URL?
    var body: some View {
        if let playing {
            MaxPS4MacGameView(directory: playing) { self.playing = nil }
                .id(playing)
        } else {
            MaxPS4MacLibraryView { playing = $0 }
                .onAppear { if let game = MaxPS4MacLaunch.takeGame() { playing = game } }
        }
    }
}

// Réglages (⌘,): the display options the iPhone app keeps under the same keys.
struct MaxPS4MacSettingsView: View {
    @AppStorage("maxps4.display.scaling") private var scaling = "fit"
    @AppStorage("maxps4.video.height") private var outputHeight = 1080
    @AppStorage("maxps4.display.fpsCounter") private var fpsCounter = true
    @AppStorage("maxps4.video.unlockedRate") private var unlockedRate = false
    var body: some View {
        Form {
            Picker("Image", selection: $scaling) {
                Text("Adapter (bandes noires)").tag("fit")
                Text("Remplir (rognée)").tag("fill")
                Text("Étirer").tag("stretch")
            }
            Picker("Résolution annoncée au jeu", selection: $outputHeight) {
                Text("1080p").tag(1080)
                Text("720p").tag(720)
            }
            Toggle("Compteur d’images par seconde", isOn: $fpsCounter)
            Toggle("Débloquer 60 images/s (jeux limités à 30 par la PS4)", isOn: $unlockedRate)
            Text("La résolution et les 60 images/s s’appliquent au prochain lancement d’un jeu.")
                .font(.footnote).foregroundStyle(.secondary)
        }
        .formStyle(.grouped)
        .frame(width: 460)
        .padding()
    }
}
