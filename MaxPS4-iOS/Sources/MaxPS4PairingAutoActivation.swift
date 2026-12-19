import Foundation
import SwiftUI

/// Marks left in UserDefaults while a JIT step that can stop or kill MaxPS4
/// runs: the pairing activation (debugserver stops the process) and the JIT
/// check (prepare + canary + FEX probe). A mark still present at the next
/// launch means that step never returned, so it is not retried by itself.
/// UserDefaults writes reach cfprefsd at once, so they survive a kill.
enum MaxPS4JITInterruption {
    static let activationKey = "maxps4.jit.pairingInProgress"
    static let checkKey = "maxps4.jit.checkInProgress"

    static func begin(_ key: String, _ step: String) { UserDefaults.standard.set(step, forKey: key) }

    /// Appended to the activation step while the single-connection mode runs,
    /// so the next launch knows which mode left MaxPS4 frozen.
    static let singleConnectionTag = " · connexion unique"

    /// `step`, tagged when the single-connection option is on.
    static func activationStep(_ step: String) -> String {
        UserDefaults.standard.bool(forKey: MaxPS4PairingActivation.singleConnectionKey) ? step + singleConnectionTag : step
    }
    static func end(_ key: String) { UserDefaults.standard.removeObject(forKey: key) }

    /// The step a previous launch left unfinished, once; the mark is cleared.
    static func take(_ key: String) -> String? {
        guard let step = UserDefaults.standard.string(forKey: key) else { return nil }
        UserDefaults.standard.removeObject(forKey: key)
        return step
    }
}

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
    /// Round in progress (done, total) while `running`.
    @Published private(set) var progress: (done: Int, total: Int)?
    /// The JIT check of the previous launch never returned (MaxPS4 closed).
    @Published private(set) var interruptedCheck: String?
    private var attempted = false
    /// Shown before the next activation's result (single-connection fallback).
    private var pendingNotice: String?

    /// On by default; the JIT screen has the switch.
    static var isEnabled: Bool {
        UserDefaults.standard.object(forKey: enabledKey) as? Bool ?? true
    }

    /// A pairing file is imported and the option is on: launches activate the
    /// JIT by themselves (the automatic test launch waits for it).
    static var configured: Bool {
        isEnabled && MaxPS4PairingActivation.isAvailable && MaxPS4PairingFileStore.standard.load() != nil
    }

    /// Once per process, at launch. Silent when there is nothing to do.
    @MainActor func startAtLaunch() {
        guard !attempted else { return }
        attempted = true
        interruptedCheck = MaxPS4JITInterruption.take(MaxPS4JITInterruption.checkKey)
        // The previous activation never returned: MaxPS4 crashed, froze or was
        // closed during it. Retrying by itself could do it again at every launch.
        if let step = MaxPS4JITInterruption.take(MaxPS4JITInterruption.activationKey) {
            // Frozen in the experimental single-connection mode: turn it off
            // and activate at once in the normal mode, which works.
            if step.hasSuffix(MaxPS4JITInterruption.singleConnectionTag) {
                UserDefaults.standard.set(false, forKey: MaxPS4PairingActivation.singleConnectionKey)
                let notice = MaxPS4PairingJITMessage.singleConnectionFallback(step: step)
                guard Self.configured else {
                    lastResult = MaxPS4PairingActivation.Result(succeeded: false, message: notice,
                                                                detail: "Activation précédente interrompue : \(step)")
                    return
                }
#if MAXPS4_FEX_APP
                guard maxps4_jit_state() == 0 else { return }
#endif
                pendingNotice = notice
                run()
                return
            }
            lastResult = MaxPS4PairingActivation.Result(
                succeeded: false, message: MaxPS4PairingJITMessage.interruptedActivation(step: step),
                detail: "Activation précédente interrompue : \(step)")
            return
        }
        guard Self.configured else { return }
#if MAXPS4_FEX_APP
        guard maxps4_jit_state() == 0 else { return } // Already requested or ready.
#endif
        run()
    }

    /// The JIT screen has shown the interrupted check: forget it.
    @MainActor func clearInterruptedCheck() { interruptedCheck = nil }

    /// Shared by the launch and the JIT screen, so two activations never overlap.
    @MainActor func run(completion: ((MaxPS4PairingActivation.Result) -> Void)? = nil) {
        guard !running else { return }
        running = true
        progress = nil
        MaxPS4JITInterruption.begin(MaxPS4JITInterruption.activationKey, MaxPS4JITInterruption.activationStep("connexion"))
        Task {
            let result = await withCheckedContinuation { continuation in
                DispatchQueue.global(qos: .userInitiated).async {
                    let result = MaxPS4PairingActivation.run { done, total in
                        MaxPS4JITInterruption.begin(MaxPS4JITInterruption.activationKey,
                                                    MaxPS4JITInterruption.activationStep("manche \(done)/\(total)"))
                        DispatchQueue.main.async { self.progress = (done, total) }
                    }
                    MaxPS4JITInterruption.end(MaxPS4JITInterruption.activationKey)
                    continuation.resume(returning: result)
                }
            }
            running = false
            progress = nil
            if let notice = pendingNotice {
                pendingNotice = nil
                lastResult = MaxPS4PairingActivation.Result(succeeded: result.succeeded,
                                                            message: notice + "\n" + result.message, detail: result.detail)
            } else {
                lastResult = result
            }
            completion?(result)
        }
    }
}
