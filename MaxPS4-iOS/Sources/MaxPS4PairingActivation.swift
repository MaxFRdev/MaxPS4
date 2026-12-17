import Foundation

/// Activates MaxPS4's JIT with the imported pairing file, without StikDebug:
/// MaxPS4 connects to its own iPhone's debugserver (through the loopback VPN),
/// attaches to itself, prepares the RX regions it reserved and detaches.
/// On success the mailbox is published exactly as by the StikDebug script, and
/// the usual verification (maxps4_jit_prepare + FEX probe) decides readiness.
enum MaxPS4PairingActivation {
    struct Result: Sendable {
        let succeeded: Bool
        let message: String
        let detail: String
    }

    static var isAvailable: Bool {
#if MAXPS4_FEX_APP
        maxps4_pairing_jit_available() == 1
#else
        false
#endif
    }

    /// Blocking: run off the main thread. This whole process is stopped by
    /// debugserver for the duration of the page preparation (about a second).
    static func run(store: MaxPS4PairingFileStore = .standard) -> Result {
#if MAXPS4_FEX_APP
        guard isAvailable else {
            return Result(succeeded: false, message: String(localized: "Cette version de MaxPS4 n’inclut pas l’activation par pairing file. Utilise StikDebug.", bundle: .maxps4), detail: "")
        }
        guard let pairing = store.load() else {
            return Result(succeeded: false, message: String(localized: "Aucun pairing file valide n’est importé. Importe le fichier RPPairing de StikDebug, ou celui de SideStore, depuis Fichiers.", bundle: .maxps4), detail: "")
        }
        let host = MaxPS4PairingJITPlan.host
        // RPPairing (recent StikDebug) goes through the RemotePairing service,
        // whose port Bonjour advertises; a lockdown file goes through lockdownd.
        var port = MaxPS4PairingJITPlan.lockdownPort
        var route = "lockdown \(host):\(port)"
        if pairing.kind == .remotePairing {
            let resolution = MaxPS4RemotePairingPort.resolve()
            port = resolution.port
            route = "RemotePairing \(host):\(port) (\(resolution.source))"
        }
        let probe = maxps4_pairing_probe(host, port, 3000)
        guard probe == 0 else {
            return Result(succeeded: false, message: MaxPS4PairingJITMessage.vpnUnreachable(status: probe, port: port), detail: route)
        }
        var mailbox: UInt64 = 0, nonce: UInt64 = 0, page: UInt64 = 0
        let begun = maxps4_jit_begin(&mailbox, &nonce, &page)
        guard begun == 0 else {
            return Result(succeeded: false, message: String(localized: "Une activation JIT est déjà en cours ou prête (\(begun)). Vérifie l’activation, ou réinitialise le JIT.", bundle: .maxps4), detail: "")
        }
        MaxPS4JITRequestRecord.remember(pid: getpid())
        var reserved: [UInt64] = [0, 0, 0]
        let reservation = reserved.withUnsafeMutableBufferPointer { maxps4_jit_reserve_self(nonce, $0.baseAddress) }
        guard reservation == 0 else {
            _ = maxps4_jit_self_abort(nonce, -reservation)
            return Result(succeeded: false, message: String(localized: "iOS refuse de réserver la mémoire JIT (\(reservation)).", bundle: .maxps4), detail: "")
        }
        guard let plan = MaxPS4PairingJITPlan(pid: getpid(), mailbox: mailbox, nonce: nonce,
                                             regions: reserved, hostPageSize: page) else {
            _ = maxps4_jit_self_abort(nonce, EINVAL)
            return Result(succeeded: false, message: String(localized: "Demande JIT invalide : activation refusée.", bundle: .maxps4), detail: "")
        }
        let stream = plan.stream
        var output = [CChar](repeating: 0, count: 65536)
        var stage: Int32 = 0
        let status: Int32 = pairing.data.withUnsafeBytes { pairingBytes in
            stream.withUnsafeBytes { streamBytes in
                output.withUnsafeMutableBufferPointer { out in
                    maxps4_pairing_jit_run(
                        pairing.kind.rawValue, pairingBytes.bindMemory(to: UInt8.self).baseAddress, pairingBytes.count,
                        host, port,
                        streamBytes.bindMemory(to: UInt8.self).baseAddress, streamBytes.count,
                        UInt32(plan.expectedReplies), out.baseAddress, out.count, &stage)
                }
            }
        }
        let text = output.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
        guard status == 0 else {
            _ = maxps4_jit_self_abort(nonce, status < 0 ? -status : EIO)
            return Result(succeeded: false, message: MaxPS4PairingJITMessage.connection(stage: stage, detail: text),
                          detail: "\(route)\nÉtape \(stage), statut \(status)")
        }
        var replies = text.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
        if replies.last == "" { replies.removeLast() }
        let outcome = plan.evaluate(replies)
        if let failure = MaxPS4PairingJITMessage.outcome(outcome) {
            if case .detachFailed = outcome {} else { _ = maxps4_jit_self_abort(nonce, EACCES) }
            return Result(succeeded: false, message: failure, detail: "\(route)\nRéponse d’attachement : \(replies.first ?? "")")
        }
        return Result(succeeded: true,
                      message: String(localized: "Mémoire JIT préparée par debugserver. Vérification du JIT…", bundle: .maxps4),
                      detail: "\(route)\n\(plan.expectedReplies) commandes debugserver acceptées (processus \(getpid())).")
#else
        return Result(succeeded: false, message: String(localized: "Cette configuration ne contient pas le fournisseur FEXCore.", bundle: .maxps4), detail: "")
#endif
    }
}
