import Foundation
import SwiftUI

/// Enables the JIT by itself when MaxPS4 launches, if a pairing file is
/// imported and the option is on. The JIT belongs to one process, so it has
/// to be enabled at every launch; this saves the trip to the JIT screen.
// Not @MainActor as a whole, so views can hold `shared` from any context;
// every state change happens on the main actor.
final class MaxPS4PairingAutoActivation: ObservableObject {
    static let shared = MaxPS4PairingAutoActivation()
    static let enabledKey = "maxps4.jit.autoPairing"

    @Published private(set) var running = false
    @Published private(set) var lastResult: MaxPS4PairingActivation.Result?
    private var attempted = false

    /// On by default; the JIT screen has the switch.
    static var isEnabled: Bool {
        UserDefaults.standard.object(forKey: enabledKey) as? Bool ?? true
    }

    /// Once per process, at launch. Silent when there is nothing to do.
    @MainActor func startAtLaunch() {
        guard !attempted else { return }
        attempted = true
        guard Self.isEnabled, MaxPS4PairingActivation.isAvailable,
              MaxPS4PairingFileStore.standard.load() != nil else { return }
#if MAXPS4_FEX_APP
        guard maxps4_jit_state() == 0 else { return } // Already requested or ready.
#endif
        run()
    }

    /// Shared by the launch and the JIT screen, so two activations never overlap.
    @MainActor func run(completion: ((MaxPS4PairingActivation.Result) -> Void)? = nil) {
        guard !running else { return }
        running = true
        Task {
            let result = await withCheckedContinuation { continuation in
                DispatchQueue.global(qos: .userInitiated).async {
                    continuation.resume(returning: MaxPS4PairingActivation.run())
                }
            }
            running = false
            lastResult = result
            completion?(result)
        }
    }
}
