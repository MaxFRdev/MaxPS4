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
        let mailboxWrite = "M100008008,20:0100000000000000" + "0000000002000000" + "0000000003000000" + "0000000004000000"
        let nonceWrite = "M100008000,8:0df0fecaefbeadde"
        func isPageWrite(_ payload: String) -> Bool { payload.hasPrefix("M") && payload.hasSuffix(",1:69") }

        // 32 MiB code cache: 1 + 2048 + 1 page writes, in two rounds of at most 2048.
        let mib16: UInt64 = 16 * 1024 * 1024
        let mib32: UInt64 = 32 * 1024 * 1024
        let small: [UInt64] = [16384, mib32, 16384]
        guard let plan = MaxPS4PairingJITPlan(pid: 0x1a2b, mailbox: mailbox, nonce: nonce,
                                             regions: regions, sizes: small, hostPageSize: 16384) else {
            preconditionFailure("valid plan refused")
        }
        precondition(MaxPS4PairingJITPlan.pagesPerRound == 2048)
        precondition(plan.rounds.count == 2, "\(plan.rounds.count)")
        precondition(plan.pageWrites == 2050, "\(plan.pageWrites)")
        let first = plan.rounds[0].payloads
        precondition(first.count == 1 + 2048 + 1, "\(first.count)")
        precondition(first.first == "vAttach;1a2b" && first.last == "D")
        precondition(first[1] == "M200000000,1:69")
        precondition(first[2] == "M300000000,1:69")
        precondition(first[3] == "M300004000,1:69")
        precondition(first[2048] == "M301ff8000,1:69")
        precondition(!first.contains(mailboxWrite) && !first.contains(nonceWrite)) // Never published early.
        precondition(plan.rounds[1].payloads == ["vAttach;1a2b", "M301ffc000,1:69", "M400000000,1:69",
                                                 mailboxWrite, nonceWrite, "D"], "\(plan.rounds[1].payloads)")
        precondition(plan.expectedReplies == 2050 + 6)
        for round in plan.rounds {
            // Each round is sent before the stop: it must fit easily in one TCP window.
            let stream = String(decoding: round.stream, as: UTF8.self)
            precondition(stream.hasPrefix("$vAttach;1a2b#") && stream.hasSuffix("$D#44"))
            precondition(round.stream.count < 48 * 1024, "\(round.stream.count)")
            precondition(stream.components(separatedBy: "$").count - 1 == round.payloads.count)
            precondition(round.expectedReplies == round.payloads.count)
        }

        // The real 512 MiB code cache: 32,770 page writes in 17 rounds, every
        // page exactly once and in address order, the mailbox in the last one.
        let full: [UInt64] = [16384, 512 * 1024 * 1024, 16384]
        let fullRegions: [UInt64] = [0x2_0000_0000, 0x3_0000_0000, 0x5_0000_0000]
        guard let large = MaxPS4PairingJITPlan(pid: 0x1a2b, mailbox: mailbox, nonce: nonce,
                                              regions: fullRegions, sizes: full, hostPageSize: 16384) else {
            preconditionFailure("512 MiB plan refused")
        }
        precondition(large.pageWrites == 32770, "\(large.pageWrites)")
        precondition(large.rounds.count == 17, "\(large.rounds.count)")
        var expected: [String] = ["M200000000,1:69"]
        for pageIndex in 0..<UInt64(32768) { expected.append("M" + String(0x3_0000_0000 + pageIndex * 16384, radix: 16) + ",1:69") }
        expected.append("M500000000,1:69")
        precondition(large.rounds.flatMap { $0.payloads.filter(isPageWrite) } == expected)
        for (index, round) in large.rounds.enumerated() {
            precondition(round.payloads.first == "vAttach;1a2b" && round.payloads.last == "D")
            precondition(round.payloads.filter(isPageWrite).count <= MaxPS4PairingJITPlan.pagesPerRound)
            precondition(round.stream.count < 48 * 1024, "round \(index): \(round.stream.count)")
            let publishes = round.payloads.contains { $0.hasPrefix("M100008") }
            precondition(publishes == (index == large.rounds.count - 1))
        }
        let last = large.rounds[large.rounds.count - 1].payloads
        precondition(last[last.count - 2] == nonceWrite) // Nonce last, then D.

        // 4 KiB host pages: the canary region still gets one write.
        let paged = MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce,
                                         regions: [0x2_0000_0000, 0x3_0000_0000, 0x4_0000_1000],
                                         sizes: [16384, mib32, 4096], hostPageSize: 4096)!
        precondition(paged.rounds[1].payloads[2] == "M400001000,1:69")

        // Invalid requests are refused before anything is sent.
        func refused(_ pid: Int32, _ box: UInt64, _ challenge: UInt64, _ addresses: [UInt64],
                     _ lengths: [UInt64], _ hostPage: UInt64) -> Bool {
            MaxPS4PairingJITPlan(pid: pid, mailbox: box, nonce: challenge, regions: addresses,
                                 sizes: lengths, hostPageSize: hostPage) == nil
        }
        precondition(!refused(7, mailbox, nonce, regions, small, 16384))
        precondition(refused(0, mailbox, nonce, regions, small, 16384))
        precondition(refused(7, mailbox + 4, nonce, regions, small, 16384))
        precondition(refused(7, mailbox, 2, regions, small, 16384))
        precondition(refused(7, mailbox, nonce, regions, small, 32768))
        precondition(refused(7, mailbox, nonce, [regions[0], 0, regions[2]], small, 16384))
        precondition(refused(7, mailbox, nonce, [regions[0], regions[1] + 8, regions[2]], small, 16384))
        precondition(refused(7, mailbox, nonce, [regions[0], regions[1]], small, 16384))
        precondition(refused(7, mailbox, nonce, regions, [16384, mib16], 16384))
        precondition(refused(7, mailbox, nonce, regions, [16384, 0, 16384], 16384))
        precondition(refused(7, mailbox, nonce, regions, [16384, mib16 + 8, 16384], 16384))
        // Overlap: canary inside the code cache.
        precondition(refused(7, mailbox, nonce, [regions[0], regions[1], regions[1] + 0x4000], small, 16384))
        // Overlap only visible with the real code-cache size.
        precondition(!refused(7, mailbox, nonce, [regions[0], regions[1], regions[1] + 0x100_0000], [16384, mib16, 16384], 16384))
        precondition(refused(7, mailbox, nonce, [regions[0], regions[1], regions[1] + 0x100_0000], full, 16384))

        // Reply evaluation, per round.
        let round = plan.rounds[0]
        let ok = ["T11thread:1a2b;00:0000000000000000;"] + Array(repeating: "OK", count: round.payloads.count - 1)
        precondition(round.evaluate(ok) == .activated)
        precondition(MaxPS4PairingJITMessage.outcome(.activated) == nil)
        precondition(round.evaluate(Array(ok.dropLast())) == .replyCount(expected: round.payloads.count, received: round.payloads.count - 1))
        var refusedAttach = ok; refusedAttach[0] = "E01"
        precondition(round.evaluate(refusedAttach) == .attachRefused("E01"))
        precondition(MaxPS4PairingJITMessage.outcome(.attachRefused("E01"))!.contains("get-task-allow"))
        var page = ok; page[500] = "E08"
        precondition(round.evaluate(page) == .writeRefused(index: 500, reply: "E08"))
        var detach = ok; detach[detach.count - 1] = "E10"
        precondition(round.evaluate(detach) == .detachFailed("E10"))
        let publishing = plan.rounds[1]
        var publication = ["S11"] + Array(repeating: "OK", count: publishing.payloads.count - 1)
        precondition(publishing.evaluate(publication) == .activated)
        publication[4] = "E09"
        precondition(publishing.evaluate(publication) == .writeRefused(index: 4, reply: "E09"))

        // A launch after an unfinished activation or check explains it.
        precondition(MaxPS4PairingJITMessage.interruptedActivation(step: "manche 3/17").contains("manche 3/17"))
        precondition(MaxPS4PairingJITMessage.interruptedCheck().contains("Vérifier l’activation"))

        // Messages for each connection stage.
        precondition(MaxPS4PairingJITMessage.vpnUnreachable(status: -61).contains("LocalDevVPN"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 3, detail: "").contains("lockdownd"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 6, detail: "x").contains("DDI"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 6, detail: "x").hasSuffix("Détail : x"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 4, detail: "").contains("VPN"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 10, detail: "").contains("RPPairing"))
        precondition(MaxPS4PairingJITMessage.vpnUnreachable(status: -61, port: 49152).contains("10.7.0.1:49152"))
        precondition(MaxPS4PairingJITPlan.remotePairingFallbackPort == 49152)
        print("PASS pairing JIT plan: GDB framing, 512 MiB prepared in rounds (attach/prepare/detach, mailbox last), invalid requests refused, replies and failures explained")
    }
}
