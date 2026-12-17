import Foundation

// The debugserver packet stream for pairing-file activation, off device.
@main
struct PairingJITPlanTest {
    static func main() {
        // GDB framing: checksum is the byte sum mod 256, two lowercase hex digits.
        precondition(MaxPS4GDBPacket.encode("OK") == "$OK#9a")
        precondition(MaxPS4GDBPacket.encode("D") == "$D#44")
        precondition(MaxPS4GDBPacket.encode("QStartNoAckMode") == "$QStartNoAckMode#b0")
        precondition(MaxPS4GDBPacket.encode("") == nil)
        for forbidden in ["a#b", "a$b", "a}b", "a*b", "a\nb"] { precondition(MaxPS4GDBPacket.encode(forbidden) == nil) }
        precondition(MaxPS4GDBPacket.le64(1) == "0100000000000000")
        precondition(MaxPS4GDBPacket.le64(0x1122334455667788) == "8877665544332211")

        let mailbox: UInt64 = 0x1_0000_8000
        let nonce: UInt64 = 0xdead_beef_cafe_f00d
        let regions: [UInt64] = [0x2_0000_0000, 0x3_0000_0000, 0x4_0000_0000]
        guard let plan = MaxPS4PairingJITPlan(pid: 0x1a2b, mailbox: mailbox, nonce: nonce,
                                             regions: regions, hostPageSize: 16384) else {
            preconditionFailure("valid plan refused")
        }
        // vAttach, one write per 16 KiB page (1 + 1024 + 1), mailbox, nonce, D.
        precondition(plan.payloads.count == 1 + 1026 + 2 + 1, "\(plan.payloads.count)")
        precondition(plan.expectedReplies == plan.payloads.count)
        precondition(plan.payloads.first == "vAttach;1a2b")
        precondition(plan.payloads[1] == "M200000000,1:69")
        precondition(plan.payloads[2] == "M300000000,1:69")
        precondition(plan.payloads[3] == "M300004000,1:69")
        precondition(plan.payloads[1025] == "M300ffc000,1:69")
        precondition(plan.payloads[1026] == "M400000000,1:69")
        precondition(plan.payloads[1027] == "M100008008,20:0100000000000000" +
                     "0000000002000000" + "0000000003000000" + "0000000004000000")
        precondition(plan.payloads[1028] == "M100008000,8:0df0fecaefbeadde")
        precondition(plan.payloads.last == "D")
        // The whole stream must fit easily in one TCP window (it is sent before the stop).
        let stream = String(decoding: plan.stream, as: UTF8.self)
        precondition(stream.hasPrefix("$vAttach;1a2b#") && stream.hasSuffix("$D#44"))
        precondition(plan.stream.count < 48 * 1024, "\(plan.stream.count)")
        precondition(stream.components(separatedBy: "$").count - 1 == plan.payloads.count)

        // 4 KiB host pages: the canary region still gets one write.
        let small = MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce,
                                         regions: [0x2_0000_0000, 0x3_0000_0000, 0x4_0000_1000], hostPageSize: 4096)!
        precondition(small.payloads[1026] == "M400001000,1:69")

        // Invalid requests are refused before anything is sent.
        precondition(MaxPS4PairingJITPlan(pid: 0, mailbox: mailbox, nonce: nonce, regions: regions, hostPageSize: 16384) == nil)
        precondition(MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox + 4, nonce: nonce, regions: regions, hostPageSize: 16384) == nil)
        precondition(MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: 2, regions: regions, hostPageSize: 16384) == nil)
        precondition(MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce, regions: regions, hostPageSize: 32768) == nil)
        precondition(MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce, regions: [regions[0], 0, regions[2]], hostPageSize: 16384) == nil)
        precondition(MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce, regions: [regions[0], regions[1] + 8, regions[2]], hostPageSize: 16384) == nil)
        precondition(MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce, regions: [regions[0], regions[1]], hostPageSize: 16384) == nil)
        // Overlap: canary inside the code cache.
        precondition(MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce, regions: [regions[0], regions[1], regions[1] + 0x4000], hostPageSize: 16384) == nil)

        // Reply evaluation.
        let ok = ["T11thread:1a2b;00:0000000000000000;"] + Array(repeating: "OK", count: plan.payloads.count - 1)
        precondition(plan.evaluate(ok) == .activated)
        precondition(MaxPS4PairingJITMessage.outcome(.activated) == nil)
        precondition(plan.evaluate(Array(ok.dropLast())) == .replyCount(expected: plan.payloads.count, received: plan.payloads.count - 1))
        var refused = ok; refused[0] = "E01"
        precondition(plan.evaluate(refused) == .attachRefused("E01"))
        precondition(MaxPS4PairingJITMessage.outcome(.attachRefused("E01"))!.contains("get-task-allow"))
        var page = ok; page[500] = "E08"
        precondition(plan.evaluate(page) == .writeRefused(index: 500, reply: "E08"))
        var publication = ok; publication[1028] = "E09"
        precondition(plan.evaluate(publication) == .writeRefused(index: 1028, reply: "E09"))
        var detach = ok; detach[detach.count - 1] = "E10"
        precondition(plan.evaluate(detach) == .detachFailed("E10"))

        // Messages for each connection stage.
        precondition(MaxPS4PairingJITMessage.vpnUnreachable(status: -61).contains("LocalDevVPN"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 3, detail: "").contains("lockdownd"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 6, detail: "x").contains("DDI"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 6, detail: "x").hasSuffix("Détail : x"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 4, detail: "").contains("VPN"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 10, detail: "").contains("RPPairing"))
        precondition(MaxPS4PairingJITMessage.vpnUnreachable(status: -61, port: 49152).contains("10.7.0.1:49152"))
        precondition(MaxPS4PairingJITPlan.remotePairingFallbackPort == 49152)
        print("PASS pairing JIT plan: GDB framing, attach/prepare/publish/detach stream, invalid requests refused, replies and failures explained")
    }
}
