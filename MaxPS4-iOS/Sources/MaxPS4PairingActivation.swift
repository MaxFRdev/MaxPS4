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

    /// Experimental: every round shares one debugserver connection and one
    /// attach (MaxPS4 runs, attached, between rounds) instead of a session each.
    /// Off by default until validated on iPhone.
    static let singleConnectionKey = "maxps4.jit.pairingSingleConnection"

    static var isAvailable: Bool {
#if MAXPS4_FEX_APP
        maxps4_pairing_jit_available() == 1
#else
        false
#endif
    }

    /// Blocking: run off the main thread. This whole process is stopped by
    /// debugserver during each round's page preparation (a fraction of a
    /// second each). `progress(done, total)` is called before each round.
    static func run(store: MaxPS4PairingFileStore = .standard,
                    progress: ((Int, Int) -> Void)? = nil) -> Result {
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
        // The sizes come from the JIT pool itself, so the regions reserved and
        // prepared here are exactly the ones maxps4_jit_prepare checks.
        var sizes: [UInt64] = [0, 0, 0]
        let sized = sizes.withUnsafeMutableBufferPointer { maxps4_jit_region_sizes($0.baseAddress) }
        guard sized == 0 else {
            return Result(succeeded: false, message: String(localized: "iOS refuse de réserver la mémoire JIT (\(sized)).", bundle: .maxps4), detail: "")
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
                                             regions: reserved, sizes: sizes, hostPageSize: page,
                                             singleConnection: UserDefaults.standard.bool(forKey: singleConnectionKey)) else {
            _ = maxps4_jit_self_abort(nonce, EINVAL)
            return Result(succeeded: false, message: String(localized: "Demande JIT invalide : activation refusée.", bundle: .maxps4), detail: "")
        }
        // Timings go in the detail, to see where an activation spends its time.
        let started = DispatchTime.now().uptimeNanoseconds
        func seconds(since start: UInt64) -> String {
            String(format: "%.2f s", Double(DispatchTime.now().uptimeNanoseconds - start) / 1e9)
        }
        var output = [CChar](repeating: 0, count: 131072)
        var stage: Int32 = 0
        var opened: OpaquePointer?
        let openStatus: Int32 = pairing.data.withUnsafeBytes { pairingBytes in
            output.withUnsafeMutableBufferPointer { out in
                maxps4_pairing_session_open(
                    pairing.kind.rawValue, pairingBytes.bindMemory(to: UInt8.self).baseAddress, pairingBytes.count,
                    host, port, &opened, out.baseAddress, out.count, &stage)
            }
        }
        guard openStatus == 0, let session = opened else {
            let text = output.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
            _ = maxps4_jit_self_abort(nonce, openStatus < 0 ? -openStatus : EIO)
            return Result(succeeded: false, message: MaxPS4PairingJITMessage.connection(stage: stage, detail: text),
                          detail: "\(route)\nÉtape \(stage), statut \(openStatus), après \(seconds(since: started))")
        }
        defer { maxps4_pairing_session_close(session) }
        let tunnel = seconds(since: started)
        let roundsStarted = DispatchTime.now().uptimeNanoseconds
        var slowest: UInt64 = 0
        // Per-round split from the bridge: connection + no-ack, attached, close.
        var timings: [UInt64] = [0, 0, 0]
        var split: [UInt64] = [0, 0, 0]
        // One debugserver session per round, or one for all of them with
        // singleConnection; only the last round publishes the mailbox.
        let connections = plan.sessions
        for (index, round) in plan.rounds.enumerated() {
            // Single connection: every round but the last keeps the connection
            // for the next one; the bridge closes it after any failure.
            let keep: Int32 = plan.singleConnection && index < plan.rounds.count - 1 ? 1 : 0
            progress?(index + 1, plan.rounds.count)
            let position = "Manche \(index + 1)/\(plan.rounds.count)"
            let roundStarted = DispatchTime.now().uptimeNanoseconds
            let stream = round.stream
            let status: Int32 = stream.withUnsafeBytes { streamBytes in
                output.withUnsafeMutableBufferPointer { out in
                    timings.withUnsafeMutableBufferPointer { measured in
                        maxps4_pairing_session_round(
                            session, streamBytes.bindMemory(to: UInt8.self).baseAddress, streamBytes.count,
                            UInt32(round.expectedReplies), out.baseAddress, out.count, &stage, measured.baseAddress, keep)
                    }
                }
            }
            for part in 0..<3 { split[part] += timings[part] }
            let text = output.withUnsafeBufferPointer { String(cString: $0.baseAddress!) }
            slowest = max(slowest, DispatchTime.now().uptimeNanoseconds - roundStarted)
            guard status == 0 else {
                _ = maxps4_jit_self_abort(nonce, status < 0 ? -status : EIO)
                return Result(succeeded: false, message: MaxPS4PairingJITMessage.connection(stage: stage, detail: text),
                              detail: "\(route)\n\(position) · étape \(stage), statut \(status), après \(seconds(since: started))")
            }
            var replies = text.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
            if replies.last == "" { replies.removeLast() }
            let outcome = round.evaluate(replies)
            if let failure = MaxPS4PairingJITMessage.outcome(outcome) {
                // Only the last round's detach comes after the mailbox publication.
                let published = index == plan.rounds.count - 1
                if case .detachFailed = outcome, published {} else { _ = maxps4_jit_self_abort(nonce, EACCES) }
                return Result(succeeded: false, message: failure,
                              detail: "\(route)\n\(position)\(plan.singleConnection ? " (connexion unique)" : ""), après \(seconds(since: started))\nRéponse d’attachement : \(replies.first ?? "")")
            }
        }
        let roundsTotal = Double(DispatchTime.now().uptimeNanoseconds - roundsStarted) / 1e9
        let average = roundsTotal / Double(plan.rounds.count)
        let rounds = Double(plan.rounds.count)
        let timing = String(format: "manches %.2f s (%.2f s en moyenne, %.2f s au plus ; par manche : connexion %.2f s, attaché %.2f s, fermeture %.2f s)",
                            roundsTotal, average, Double(slowest) / 1e9,
                            Double(split[0]) / 1e9 / rounds, Double(split[1]) / 1e9 / rounds, Double(split[2]) / 1e9 / rounds)
        let total = seconds(since: started)
        return Result(succeeded: true,
                      message: String(localized: "Mémoire JIT préparée par debugserver. Vérification du JIT…", bundle: .maxps4),
                      detail: "\(route)\n\(plan.rounds.count) manches, \(connections) connexion(s) debugserver\(plan.singleConnection ? " (connexion unique)" : ""), \(plan.pages) pages préparées en \(plan.pageWrites) écritures, \(plan.expectedReplies) commandes acceptées (processus \(getpid())).\nDurée \(total) : tunnel \(tunnel), \(timing).")
#else
        return Result(succeeded: false, message: String(localized: "Cette configuration ne contient pas le fournisseur FEXCore.", bundle: .maxps4), detail: "")
#endif
    }
}
