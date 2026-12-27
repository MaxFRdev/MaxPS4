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
    func applicationDidFinishLaunching(_ notification: Notification) {
        // A run that ended with the app left a live report: keep it as a closure report.
        MaxPS4Reports.recoverClosures()
    }
    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool { true }
}

// The library, or the game being played in the same window.
struct MaxPS4MacRootView: View {
    @State private var playing: URL?
    var body: some View {
        if let playing {
            MaxPS4MacGameView(directory: playing) { self.playing = nil }
                .id(playing)
        } else {
            MaxPS4MacLibraryView { playing = $0 }
        }
    }
}

// Réglages (⌘,): the display options the iPhone app keeps under the same keys.
struct MaxPS4MacSettingsView: View {
    @AppStorage("maxps4.display.scaling") private var scaling = "fit"
    @AppStorage("maxps4.video.height") private var outputHeight = 1080
    @AppStorage("maxps4.display.fpsCounter") private var fpsCounter = true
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
            Text("La résolution s’applique au prochain lancement d’un jeu.")
                .font(.footnote).foregroundStyle(.secondary)
        }
        .formStyle(.grouped)
        .frame(width: 460)
        .padding()
    }
}
