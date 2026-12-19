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
        func isPageWrite(_ payload: String) -> Bool {
            payload.hasPrefix("M") && (payload.hasSuffix(",1:69") || payload.hasSuffix(",2:6969"))
        }
        // The 16 KiB pages a write touches: one, or two across a page boundary.
        func pagesTouched(_ payload: String) -> [UInt64] {
            let parts = payload.dropFirst().split(separator: ",")
            let address = UInt64(parts[0], radix: 16)!
            let length: UInt64 = parts[1].hasPrefix("2:") ? 2 : 1
            return Array(Set((0..<length).map { (address + $0) / 16384 * 16384 })).sorted()
        }

        // 64 MiB code cache: 4,096 pages in 2,048 two-page writes, plus one
        // single-page write each for the dispatcher and the canary: 2 rounds.
        let mib16: UInt64 = 16 * 1024 * 1024
        let mib64: UInt64 = 64 * 1024 * 1024
        let small: [UInt64] = [16384, mib64, 16384]
        guard let plan = MaxPS4PairingJITPlan(pid: 0x1a2b, mailbox: mailbox, nonce: nonce,
                                             regions: regions, sizes: small, hostPageSize: 16384) else {
            preconditionFailure("valid plan refused")
        }
        precondition(MaxPS4PairingJITPlan.writesPerRound == 2048)
        precondition(plan.rounds.count == 2, "\(plan.rounds.count)")
        precondition(plan.pages == 4098, "\(plan.pages)")
        precondition(plan.pageWrites == 2050, "\(plan.pageWrites)")
        let first = plan.rounds[0].payloads
        precondition(first.count == 1 + 2048 + 1, "\(first.count)")
        precondition(first.first == "vAttach;1a2b" && first.last == "D")
        precondition(first[1] == "M200000000,1:69")
        precondition(first[2] == "M300003fff,2:6969") // Last byte of page 0, first byte of page 1.
        precondition(pagesTouched(first[2]) == [0x3_0000_0000, 0x3_0000_4000])
        precondition(first[3] == "M30000bfff,2:6969")
        precondition(first[2048] == "M303ff3fff,2:6969")
        precondition(!first.contains(mailboxWrite) && !first.contains(nonceWrite)) // Never published early.
        precondition(plan.rounds[1].payloads == ["vAttach;1a2b", "M303ffbfff,2:6969", "M400000000,1:69",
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

        // An odd page count: the last page of the region gets a write of its own.
        let threePages: UInt64 = 3 * 16384
        let odd = MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce, regions: regions,
                                       sizes: [16384, threePages, 16384], hostPageSize: 16384)!
        precondition(odd.pages == 5 && odd.rounds.count == 1)
        precondition(Array(odd.rounds[0].payloads[1...3]) == ["M200000000,1:69", "M300003fff,2:6969", "M300008000,1:69"])

        // The real 512 MiB code cache: 32,770 pages in 16,386 writes and 9
        // rounds, every page exactly once and in address order, the mailbox in
        // the last round only.
        let full: [UInt64] = [16384, 512 * 1024 * 1024, 16384]
        let fullRegions: [UInt64] = [0x2_0000_0000, 0x3_0000_0000, 0x5_0000_0000]
        guard let large = MaxPS4PairingJITPlan(pid: 0x1a2b, mailbox: mailbox, nonce: nonce,
                                              regions: fullRegions, sizes: full, hostPageSize: 16384) else {
            preconditionFailure("512 MiB plan refused")
        }
        precondition(large.pages == 32770, "\(large.pages)")
        precondition(large.pageWrites == 16386, "\(large.pageWrites)")
        precondition(large.rounds.count == 9, "\(large.rounds.count)")
        var expected: [UInt64] = [0x2_0000_0000]
        for pageIndex in 0..<UInt64(32768) { expected.append(0x3_0000_0000 + pageIndex * 16384) }
        expected.append(0x5_0000_0000)
        precondition(large.rounds.flatMap { $0.payloads.filter(isPageWrite).flatMap(pagesTouched) } == expected)
        for (index, round) in large.rounds.enumerated() {
            precondition(round.payloads.first == "vAttach;1a2b" && round.payloads.last == "D")
            precondition(round.payloads.filter(isPageWrite).count <= MaxPS4PairingJITPlan.writesPerRound)
            precondition(round.stream.count < 48 * 1024, "round \(index): \(round.stream.count)")
            let publishes = round.payloads.contains { $0.hasPrefix("M100008") }
            precondition(publishes == (index == large.rounds.count - 1))
        }
        let last = large.rounds[large.rounds.count - 1].payloads
        precondition(last[last.count - 2] == nonceWrite) // Nonce last, then D.

        // 4 KiB host pages: the canary region still gets one write.
        let paged = MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce,
                                         regions: [0x2_0000_0000, 0x3_0000_0000, 0x4_0000_1000],
                                         sizes: [16384, mib64, 4096], hostPageSize: 4096)!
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

        // One debugserver connection for every round: a single vAttach and D,
        // `c` after the first round only; later rounds are sent while MaxPS4
        // runs, attached, with no interrupt byte and no stop to wait for.
        precondition(!plan.singleConnection && plan.sessions == 2)
        guard let single = MaxPS4PairingJITPlan(pid: 0x1a2b, mailbox: mailbox, nonce: nonce, regions: regions,
                                                sizes: small, hostPageSize: 16384, singleConnection: true) else {
            preconditionFailure("valid single-connection plan refused")
        }
        precondition(single.singleConnection && single.sessions == 1 && single.rounds.count == 2)
        precondition(single.pages == plan.pages && single.pageWrites == plan.pageWrites, "\(single.pageWrites)")
        let opening = single.rounds[0], closing = single.rounds[1]
        precondition(!opening.running && opening.resumes)
        precondition(opening.payloads.first == "vAttach;1a2b" && opening.payloads.last == "c")
        precondition(opening.payloads.filter { $0 == "D" || $0.hasPrefix("vAttach") }.count == 1)
        precondition(opening.expectedReplies == opening.payloads.count - 1)
        precondition(String(decoding: opening.stream, as: UTF8.self).hasPrefix("$vAttach;1a2b#"))
        precondition(String(decoding: opening.stream, as: UTF8.self).hasSuffix("$c#63"))
        precondition(closing.running && !closing.resumes)
        precondition(closing.payloads == ["M303ffbfff,2:6969", "M400000000,1:69", mailboxWrite, nonceWrite, "D"],
                     "\(closing.payloads)")
        // No interrupt byte anywhere: the stream is plain packets.
        precondition(closing.stream.first == UInt8(ascii: "$") && !closing.stream.contains(0x03))
        precondition(closing.expectedReplies == closing.payloads.count)
        // Every page still written exactly once, in the same order.
        precondition(single.rounds.flatMap { $0.payloads.filter(isPageWrite) } == plan.rounds.flatMap { $0.payloads.filter(isPageWrite) })
        // Replies: the attach stop, then one OK per write; `c` has none.
        let opened = ["T11thread:1a2b;"] + Array(repeating: "OK", count: opening.expectedReplies - 1)
        precondition(opening.evaluate(opened) == .activated)
        var openingRefused = opened; openingRefused[opened.count - 1] = "E08"
        precondition(opening.evaluate(openingRefused) == .writeRefused(index: opening.payloads.count - 2, reply: "E08"))
        // A running round: one OK per write and for D, no stop reply.
        let closed = Array(repeating: "OK", count: closing.payloads.count)
        precondition(closing.evaluate(closed) == .activated)
        var withStop = closed; withStop[0] = "T11"
        precondition(closing.evaluate(withStop) == .writeRefused(index: 0, reply: "T11"))
        var nonceRefused = closed; nonceRefused[3] = "E09"
        precondition(closing.evaluate(nonceRefused) == .writeRefused(index: 3, reply: "E09"))
        var lastDetach = closed; lastDetach[lastDetach.count - 1] = "E10"
        precondition(closing.evaluate(lastDetach) == .detachFailed("E10"))
        precondition(closing.evaluate(Array(closed.dropLast())) == .replyCount(expected: closing.expectedReplies, received: closing.expectedReplies - 1))
        // The real 512 MiB cache: 9 rounds, still one connection; only the
        // first resumes with `c`, the middle ones end with their last write.
        let fullSingle = MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce, regions: regions,
                                              sizes: full, hostPageSize: 16384, singleConnection: true)!
        precondition(fullSingle.rounds.count == 9 && fullSingle.sessions == 1)
        precondition(fullSingle.rounds.dropFirst().allSatisfy { $0.running } && !fullSingle.rounds[0].running)
        precondition(fullSingle.rounds.filter { $0.resumes }.count == 1 && fullSingle.rounds[0].resumes)
        precondition(fullSingle.rounds.dropFirst().dropLast().allSatisfy { $0.payloads.allSatisfy(isPageWrite) })
        precondition(fullSingle.rounds.flatMap { $0.payloads }.filter { $0 == "D" || $0 == "c" || $0.hasPrefix("vAttach") }
                     == ["vAttach;7", "c", "D"])
        precondition(fullSingle.rounds.allSatisfy { $0.stream.count < 48 * 1024 })
        // A plan that fits in one round attaches and detaches as before.
        let oneRound = MaxPS4PairingJITPlan(pid: 7, mailbox: mailbox, nonce: nonce, regions: regions,
                                            sizes: [16384, 65536, 16384], hostPageSize: 16384, singleConnection: true)!
        precondition(oneRound.rounds.count == 1 && !oneRound.rounds[0].running && oneRound.rounds[0].payloads.last == "D")

        // A launch after an unfinished activation or check explains it.
        precondition(MaxPS4PairingJITMessage.interruptedActivation(step: "manche 3/9").contains("manche 3/9"))
        precondition(MaxPS4PairingJITMessage.interruptedCheck().contains("Vérifier l’activation"))
        let fallback = MaxPS4PairingJITMessage.singleConnectionFallback(step: "manche 2/9 · connexion unique")
        precondition(fallback.contains("manche 2/9") && fallback.contains("mode normal"))

        // Messages for each connection stage.
        precondition(MaxPS4PairingJITMessage.vpnUnreachable(status: -61).contains("LocalDevVPN"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 3, detail: "").contains("lockdownd"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 6, detail: "x").contains("DDI"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 6, detail: "x").hasSuffix("Détail : x"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 4, detail: "").contains("VPN"))
        precondition(MaxPS4PairingJITMessage.connection(stage: 10, detail: "").contains("RPPairing"))
        precondition(MaxPS4PairingJITMessage.vpnUnreachable(status: -61, port: 49152).contains("10.7.0.1:49152"))
        precondition(MaxPS4PairingJITPlan.remotePairingFallbackPort == 49152)
        print("PASS pairing JIT plan: GDB framing, 512 MiB prepared two pages per write in 9 rounds (attach/prepare/detach, mailbox last), invalid requests refused, replies and failures explained")
    }
}
