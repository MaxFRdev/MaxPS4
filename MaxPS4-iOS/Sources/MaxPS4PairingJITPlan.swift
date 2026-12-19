import Foundation

/// GDB remote serial protocol framing, as spoken by debugserver.
enum MaxPS4GDBPacket {
    static func checksum(_ payload: String) -> UInt8 {
        payload.utf8.reduce(0) { $0 &+ $1 }
    }

    /// `$payload#xx`. Payloads built here are hex, ';', ',' and ':' only,
    /// so no escaping is needed; anything else is refused.
    static func encode(_ payload: String) -> String? {
        guard !payload.isEmpty, !payload.utf8.contains(where: { [0x23, 0x24, 0x7d, 0x2a].contains($0) || $0 < 0x20 || $0 > 0x7e })
        else { return nil }
        let sum = checksum(payload)
        return "$" + payload + "#" + String(format: "%02x", sum)
    }

    static func le64(_ value: UInt64) -> String {
        (0..<8).map { String(format: "%02x", UInt8(truncatingIfNeeded: value >> (8 * UInt64($0)))) }.joined()
    }
}

/// Everything MaxPS4 sends to debugserver to activate its own JIT, built in
/// advance: once `vAttach` stops this process, the client can no longer react,
/// so each session's attach, page preparation and detach go out together.
/// The steps mirror Resources/JIT/maxps4-stik.js and StikDebug's
/// prepare_memory_region: a debugger write in every 16 KiB page. Two
/// neighbouring pages share one 2-byte write across their boundary (last byte
/// of one, first byte of the next): debugserver splits it per page and does the
/// same protection change and write on each, with half the packets.
///
/// The FEX code cache is 512 MiB (32,768 pages), far too much to send before
/// the stop, so the writes are split into rounds: each round is its own
/// debugserver session (vAttach, at most `writesPerRound` writes, D), sent in
/// one write while MaxPS4 still runs. Only the last round publishes the
/// mailbox, nonce last, so a partial preparation is never published.
///
/// With `singleConnection`, the rounds share one debugserver session instead:
/// one vAttach, then each round but the last ends with `c` (MaxPS4 runs on,
/// still attached, and reads the replies) and each round but the first starts
/// with an interrupt byte (0x03) that stops MaxPS4 again. Only the last round
/// detaches. That saves the debugserver connection, attach and detach of every
/// round but one (most of the ~0.9 s a round costs).
struct MaxPS4PairingJITPlan: Equatable {
    static let host = "10.7.0.1"           // Device address through LocalDevVPN/StosVPN.
    static let lockdownPort: UInt16 = 62078
    static let remotePairingFallbackPort: UInt16 = 49152 // When Bonjour finds nothing.
    static let preparationStride: UInt64 = 16384
    static let preparationByte = "69"
    /// Writes per session. On iPhone each session costs about 0.9 s (debugserver
    /// connection, attach, detach) and 2,048 one-page writes only about 0.25 s,
    /// so fewer rounds is what saves time. A round must leave MaxPS4 before
    /// vAttach stops it: 2,048 one-page writes (~39 KB) is what worked on
    /// iPhone (17 rounds, 19 s). 2,048 two-page writes are ~43 KB, a size
    /// never validated: MaxPS4 froze during an activation with it (Dec 19).
    /// 1,824 two-page writes keep a round at ~38 KB, under the size that
    /// worked, and still 9 rounds.
    static let writesPerRound = 1824
    /// Largest round stream validated on iPhone (2,048 one-page writes).
    static let validatedRoundBytes = 38933

    /// One debugserver session, sent in one write; replies come one per payload.
    struct Round: Equatable {
        let payloads: [String]
        /// Starts with the interrupt byte: a single-connection round after the
        /// first, sent while MaxPS4 runs attached. Its stop reply may come
        /// before or after the replies to the writes that follow it.
        var interrupt = false

        static let interruptByte = "\u{03}"

        /// Ends with `c`: MaxPS4 resumes, still attached. `c` has no reply of
        /// its own (its stop reply answers the next round's interrupt).
        var resumes: Bool { payloads.last == "c" }

        var stream: Data {
            Data(((interrupt ? Self.interruptByte : "") + payloads.compactMap(MaxPS4GDBPacket.encode).joined()).utf8)
        }

        var expectedReplies: Int { payloads.count - (resumes ? 1 : 0) + (interrupt ? 1 : 0) }

        static func isStop(_ reply: String) -> Bool {
            reply.range(of: "^[TS][0-9a-fA-F]{2}", options: .regularExpression) != nil
        }

        /// Any refusal means the mailbox must not be trusted, even if its own
        /// writes said OK.
        func evaluate(_ replies: [String]) -> Outcome {
            guard replies.count == expectedReplies else {
                return .replyCount(expected: expectedReplies, received: replies.count)
            }
            var rest = replies
            // Commands that each get one "OK", by their index in `payloads`.
            var first = 0
            if interrupt {
                guard let stop = rest.firstIndex(where: Self.isStop) else {
                    return .interruptFailed(rest.first(where: { $0 != "OK" }) ?? rest.first ?? "")
                }
                rest.remove(at: stop)
            } else {
                let attach = rest.removeFirst()
                guard Self.isStop(attach) else { return .attachRefused(attach) }
                first = 1
            }
            let last = payloads.count - (resumes ? 1 : 0)
            for (offset, index) in (first..<last).enumerated() where rest[offset] != "OK" {
                if payloads[index] == "D" { return .detachFailed(rest[offset]) }
                return .writeRefused(index: index, reply: rest[offset])
            }
            return .activated
        }
    }

    let rounds: [Round]

    /// `sizes`: the region sizes from maxps4_jit_region_sizes, in mailbox order
    /// (dispatcher, code cache, canary page).
    init?(pid: Int32, mailbox: UInt64, nonce: UInt64, regions: [UInt64], sizes: [UInt64], hostPageSize: UInt64,
          singleConnection: Bool = false) {
        guard pid > 0, mailbox != 0, mailbox % 8 == 0, mailbox <= UInt64.max - 40, nonce > 2,
              hostPageSize > 0, hostPageSize <= 16384, 16384 % hostPageSize == 0,
              regions.count == 3, sizes.count == 3 else { return nil }
        for (index, address) in regions.enumerated() {
            let size = sizes[index]
            guard size > 0, size % hostPageSize == 0, size <= UInt64(1) << 32,
                  address != 0, address % hostPageSize == 0,
                  address <= UInt64.max - size else { return nil }
            for other in regions.indices where other < index {
                if address < regions[other] + sizes[other] && regions[other] < address + size { return nil }
            }
        }
        var writes: [String] = []
        var pages = 0
        for (index, address) in regions.enumerated() {
            var offset: UInt64 = 0
            while offset < sizes[index] {
                if offset + Self.preparationStride < sizes[index] {
                    // This page and the next: one write across their boundary.
                    writes.append("M" + String(address + offset + Self.preparationStride - 1, radix: 16) + ",2:"
                                  + Self.preparationByte + Self.preparationByte)
                    pages += 2
                    offset += 2 * Self.preparationStride
                } else {
                    writes.append("M" + String(address + offset, radix: 16) + ",1:" + Self.preparationByte)
                    pages += 1
                    offset += Self.preparationStride
                }
            }
        }
        self.pages = pages
        let attach = "vAttach;" + String(UInt32(pid), radix: 16)
        var rounds: [Round] = []
        var start = 0
        while start < writes.count {
            let end = min(start + Self.writesPerRound, writes.count)
            // One connection: only the first round attaches; later ones interrupt.
            let interrupt = singleConnection && start > 0
            var payloads = interrupt ? [] : [attach]
            payloads.append(contentsOf: writes[start..<end])
            if end == writes.count {
                // Metadata first, the per-request nonce last (maxps4_jit_prepare reads it first).
                payloads.append("M" + String(mailbox + 8, radix: 16) + ",20:" +
                                MaxPS4GDBPacket.le64(1) + regions.map(MaxPS4GDBPacket.le64).joined())
                payloads.append("M" + String(mailbox, radix: 16) + ",8:" + MaxPS4GDBPacket.le64(nonce))
            }
            payloads.append(singleConnection && end < writes.count ? "c" : "D")
            rounds.append(Round(payloads: payloads, interrupt: interrupt))
            start = end
        }
        self.rounds = rounds
        self.singleConnection = singleConnection
    }

    /// All rounds share one debugserver connection (see the type's comment).
    let singleConnection: Bool

    /// debugserver connections the activation opens.
    var sessions: Int { singleConnection ? 1 : rounds.count }

    /// Pages prepared, all rounds together.
    let pages: Int

    /// Page-preparation writes (one or two pages each), all rounds together.
    var pageWrites: Int { rounds.reduce(0) { $0 + $1.payloads.filter { $0.hasPrefix("M") }.count } - 2 }

    var expectedReplies: Int { rounds.reduce(0) { $0 + $1.expectedReplies } }

    enum Outcome: Equatable {
        case activated
        case replyCount(expected: Int, received: Int)
        case attachRefused(String)
        case writeRefused(index: Int, reply: String)
        case detachFailed(String)
        case interruptFailed(String)
    }
}

/// User-facing explanations for each failure, kept pure for tests.
enum MaxPS4PairingJITMessage {
    static func vpnUnreachable(status: Int32, port: UInt16 = MaxPS4PairingJITPlan.lockdownPort) -> String {
        "Le VPN local ne répond pas (10.7.0.1:\(port), erreur \(-status)). Active LocalDevVPN ou StosVPN, puis réessaie. Sans ce VPN, MaxPS4 ne peut pas joindre les services de l’iPhone."
    }

    static func connection(stage: Int32, detail: String) -> String {
        let reason: String
        switch stage {
        case 1:
            reason = "Le pairing file est refusé à la lecture. Réimporte celui de SideStore."
        case 2, 3:
            reason = "lockdownd refuse la connexion. Le pairing file ne correspond pas à cet iPhone, ou il a été invalidé (code modifié, mise à jour iOS, réinitialisation). Régénère-le, puis réimporte-le."
        case 4, 5:
            reason = "Le tunnel vers l’iPhone n’a pas pu s’ouvrir. Vérifie que le VPN est actif et que le Mode développeur est activé."
        case 10:
            reason = "L’appairage RemotePairing est refusé. Le fichier RPPairing ne correspond pas à cet iPhone, ou l’iPhone l’a oublié (code modifié, mise à jour, réinitialisation). Refais l’appairage dans StikDebug, réexporte le fichier, puis réimporte-le."
        case 6:
            reason = "Le service debugserver est indisponible. L’image disque développeur (DDI) n’est sans doute pas montée : monte-la une fois avec StikDebug ou SideStore (elle reste montée jusqu’au redémarrage), puis réessaie."
        default:
            reason = "debugserver n’a pas répondu comme prévu."
        }
        return detail.isEmpty ? reason : reason + "\nDétail : " + detail
    }

    /// The previous launch's activation never returned (`step`: where it was).
    static func interruptedActivation(step: String) -> String {
        "La dernière activation par pairing file ne s’est pas terminée (\(step)) : MaxPS4 s’est fermé ou figé pendant l’activation. L’activation automatique est suspendue pour ce lancement. Appuie sur « Activer avec le pairing file » pour réessayer, ou utilise StikDebug."
    }

    /// The previous launch's JIT check never returned: MaxPS4 closed during it.
    static func interruptedCheck() -> String {
        "La dernière vérification du JIT a fermé MaxPS4, elle n’est donc pas relancée toute seule. Appuie sur « Vérifier l’activation » pour réessayer. Si MaxPS4 se ferme encore, envoie le rapport de plantage : Réglages › Confidentialité et sécurité › Analyse et améliorations › Données d’analyse, fichier qui commence par MaxPS4."
    }

    static func outcome(_ outcome: MaxPS4PairingJITPlan.Outcome) -> String? {
        switch outcome {
        case .activated:
            return nil
        case .replyCount(let expected, let received):
            return "Réponses debugserver incomplètes (\(received)/\(expected)). Le JIT n’est pas activé."
        case .attachRefused(let reply):
            return "debugserver refuse de s’attacher à MaxPS4 (réponse « \(reply) »). La signature de l’app doit contenir get-task-allow ; dans LiveContainer, c’est celle de LiveContainer qui compte."
        case .writeRefused(let index, let reply):
            return "Préparation de la mémoire JIT refusée (commande \(index), réponse « \(reply) »). Le JIT n’est pas activé."
        case .interruptFailed(let reply):
            return "debugserver n’a pas arrêté MaxPS4 pour la manche suivante (réponse « \(reply) »). Le JIT n’est pas activé. Désactive « Une seule connexion debugserver » et réessaie."
        case .detachFailed(let reply):
            return "Détachement de debugserver incertain (réponse « \(reply) »). Redémarre MaxPS4 avant de réessayer."
        }
    }
}
