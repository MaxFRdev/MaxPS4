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
/// so attach, page preparation, mailbox publication and detach go out together.
/// The steps mirror Resources/JIT/maxps4-stik.js and StikDebug's
/// prepare_memory_region (one-byte debugger write per 16 KiB page).
struct MaxPS4PairingJITPlan: Equatable {
    static let host = "10.7.0.1"           // Device address through LocalDevVPN/StosVPN.
    static let lockdownPort: UInt16 = 62078
    static let remotePairingFallbackPort: UInt16 = 49152 // When Bonjour finds nothing.
    static let preparationStride: UInt64 = 16384
    static let preparationByte = "69"

    let payloads: [String]

    /// Region sizes, in mailbox order: dispatcher, code cache, canary page.
    static func regionSizes(hostPageSize: UInt64) -> [UInt64] {
        [16384, 16 * 1024 * 1024, hostPageSize]
    }

    init?(pid: Int32, mailbox: UInt64, nonce: UInt64, regions: [UInt64], hostPageSize: UInt64) {
        guard pid > 0, mailbox != 0, mailbox % 8 == 0, mailbox <= UInt64.max - 40, nonce > 2,
              hostPageSize > 0, hostPageSize <= 16384, 16384 % hostPageSize == 0,
              regions.count == 3 else { return nil }
        let sizes = Self.regionSizes(hostPageSize: hostPageSize)
        for (index, address) in regions.enumerated() {
            guard address != 0, address % hostPageSize == 0,
                  address <= UInt64.max - sizes[index] else { return nil }
            for other in regions.indices where other < index {
                if address < regions[other] + sizes[other] && regions[other] < address + sizes[index] { return nil }
            }
        }
        var payloads = ["vAttach;" + String(UInt32(pid), radix: 16)]
        for (index, address) in regions.enumerated() {
            var offset: UInt64 = 0
            while offset < sizes[index] {
                payloads.append("M" + String(address + offset, radix: 16) + ",1:" + Self.preparationByte)
                offset += Self.preparationStride
            }
        }
        // Metadata first, the per-request nonce last (maxps4_jit_prepare reads it first).
        payloads.append("M" + String(mailbox + 8, radix: 16) + ",20:" +
                        MaxPS4GDBPacket.le64(1) + regions.map(MaxPS4GDBPacket.le64).joined())
        payloads.append("M" + String(mailbox, radix: 16) + ",8:" + MaxPS4GDBPacket.le64(nonce))
        payloads.append("D")
        self.payloads = payloads
    }

    var stream: Data {
        Data(payloads.compactMap(MaxPS4GDBPacket.encode).joined().utf8)
    }

    var expectedReplies: Int { payloads.count }

    enum Outcome: Equatable {
        case activated
        case replyCount(expected: Int, received: Int)
        case attachRefused(String)
        case writeRefused(index: Int, reply: String)
        case detachFailed(String)
    }

    /// Replies come one per payload, in order. Any refusal means the mailbox
    /// must not be trusted, even if its own writes said OK.
    func evaluate(_ replies: [String]) -> Outcome {
        guard replies.count == payloads.count else {
            return .replyCount(expected: payloads.count, received: replies.count)
        }
        let attach = replies[0]
        guard attach.range(of: "^[TS][0-9a-fA-F]{2}", options: .regularExpression) != nil else {
            return .attachRefused(attach)
        }
        for index in 1..<(replies.count - 1) where replies[index] != "OK" {
            return .writeRefused(index: index, reply: replies[index])
        }
        guard replies[replies.count - 1] == "OK" else { return .detachFailed(replies[replies.count - 1]) }
        return .activated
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
        case .detachFailed(let reply):
            return "Détachement de debugserver incertain (réponse « \(reply) »). Redémarre MaxPS4 avant de réessayer."
        }
    }
}
