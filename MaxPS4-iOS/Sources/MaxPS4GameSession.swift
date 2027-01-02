import Foundation
import Combine
import Metal
#if MAXPS4_FEX_APP
import Darwin
import AVFoundation

// Game audio: an AVAudioSourceNode pulls the engine's mixed AudioOut ports
// (48 kHz stereo). The render thread never waits: while the engine is being
// detached it plays silence. After stop() returns the engine is never read.
final class MaxPS4GameAudio: @unchecked Sendable {
    private final class Tap: @unchecked Sendable {
        static let capacity = 4096
        let lock = NSLock()
        var engine: OpaquePointer?
        var paused = false // Game menu open: silence, and the game's AudioOut waits.
        let mix = UnsafeMutablePointer<Float>.allocate(capacity: Tap.capacity * 2)
        deinit { mix.deallocate() }
    }
    private let tap = Tap()
    private let output = AVAudioEngine()
    // Sound off without stopping the game's audio (it keeps being read, so the
    // game never waits): the Mac probe starts muted and its page toggles it.
    // Main thread.
    static var muted = false { didSet { current?.output.mainMixerNode.outputVolume = muted ? 0 : 1 } }
    private static weak var current: MaxPS4GameAudio?
    // Nil on success, otherwise why playback could not start.
    func start(_ engine: OpaquePointer) -> String? {
        guard let format = AVAudioFormat(standardFormatWithSampleRate: 48000, channels: 2) else { return "format 48 kHz refusé" }
        let tap = self.tap
        let node = AVAudioSourceNode(format: format) { silence, _, frameCount, list in
            let frames = min(Int(frameCount), Tap.capacity)
            var filled: Int32 = 0
            if tap.lock.try() {
                if let engine = tap.engine, !tap.paused { filled = maxps4_fex_engine_audio_read(engine, tap.mix, UInt32(frames)) }
                tap.lock.unlock()
            }
            if filled <= 0 { silence.pointee = true }
            for (channel, buffer) in UnsafeMutableAudioBufferListPointer(list).enumerated() {
                guard let data = buffer.mData?.assumingMemoryBound(to: Float.self) else { continue }
                let count = Int(buffer.mDataByteSize) / MemoryLayout<Float>.size
                for i in 0..<count { data[i] = filled > 0 && i < frames ? tap.mix[2 * i + min(channel, 1)] : 0 }
            }
            return noErr
        }
        output.attach(node)
        output.connect(node, to: output.mainMixerNode, format: format)
        output.mainMixerNode.outputVolume = Self.muted ? 0 : 1
        DispatchQueue.main.async { [weak self] in
            MaxPS4GameAudio.current = self
            self?.output.mainMixerNode.outputVolume = MaxPS4GameAudio.muted ? 0 : 1
        }
        do {
            #if os(iOS)
            let session = AVAudioSession.sharedInstance()
            try session.setCategory(.playback, mode: .default, options: [.mixWithOthers])
            try session.setActive(true)
            #endif
            tap.lock.lock(); tap.engine = engine; tap.lock.unlock()
            try output.start()
            return nil
        } catch {
            stop()
            return error.localizedDescription
        }
    }
    func stop() {
        output.stop()
        tap.lock.lock(); tap.engine = nil; tap.lock.unlock()
    }
    func setPaused(_ paused: Bool) { tap.lock.lock(); tap.paused = paused; tap.lock.unlock() }
}

// The FEX worker owns execution and close. Concurrent display/input/stop calls
// retain the engine under lock, using only the native concurrent APIs.
final class MaxPS4GameSource: @unchecked Sendable {
    struct Frame {
        let info: maxps4_videoout_frame
        let texture: MTLTexture
        let event: MTLSharedEvent?
        let eventValue: UInt64
        let report: String
    }
    private let lock = NSLock()
    private let inputLock = NSLock()
    private var engine: OpaquePointer?
    private var bridge: MaxPS4GameMetalBridge?
    private var stopped = false
    var isStopped: Bool { lock.lock(); defer { lock.unlock() }; return stopped }
    private var ready = false
    private var port: UInt64 = 1
    private var missingSince: Date?
    private var lockWait: TimeInterval = 0 // Last snapshot's wait for `lock`.
    private var pad = MaxPS4PadState()
    // Local multiplayer: player 2's controller (nil: none). Under inputLock.
    private var pad2: MaxPS4PadState?, pad2Reported = false
    // Input routing for the report (changes only): the mode and each player's
    // sources, and immediate touch updates sent to player 1 / player 2.
    private var routing = "", touchSends = [0, 0]
    private var lastBeat = "" // The last heartbeat() text, under lock.
    // Where the run or its stop is, for the next session's loading screen.
    private let stageLock = NSLock()
    private var stage = "lancement"
    private func setStage(_ text: String) { stageLock.lock(); stage = text; stageLock.unlock() }
    func stopStatus() -> String {
        stageLock.lock(); let current = stage; stageLock.unlock()
        guard lock.try() else { return current + " (verrou de session pris)" }
        defer { lock.unlock() }
        guard let engine else { return current }
        var activity = [CChar](repeating: 0, count: 16384)
        _ = maxps4_fex_engine_thread_activity(engine, &activity, activity.count)
        // A stop that does not end: threads stuck outside HLE cannot be told
        // to stop. Where each one is in host code, read every 5 s.
        if stopStacksAt.map({ Date().timeIntervalSince($0) >= 5 }) ?? true {
            var stacks = [CChar](repeating: 0, count: 16384)
            stopStacks = maxps4_fex_engine_host_stacks(engine, &stacks, stacks.count) == 0 ? String(cString: stacks) : ""
            stopStacksAt = Date()
        }
        return current + "\n" + String(cString: activity) + stopStacks
    }
    private var stopStacks = "", stopStacksAt: Date?
    // What the last run left for the player, set before run() returns.
    struct Outcome { var missing: [String] = []; var crashed = false; var report: URL? }
    // What the last run's sceSystemServiceLoadExec asked for: the /app0
    // executable and argv[0] to boot next (nil: none).
    struct ExecRequest: Sendable { var path: String; var argument: String }
    private(set) var execRequest: ExecRequest?
    private(set) var outcome = Outcome()
    private var inputEngine: OpaquePointer?
    private var displayed = 0 // VideoOut acknowledgements, not drawable presentations.
    private let presentationStatsLock = NSLock()
    private var presentationHistory = MaxPS4PresentationHistory()
    func recordPresentation(_ sample: MaxPS4PresentationMeter.Sample, at time: TimeInterval) {
        presentationStatsLock.lock(); defer { presentationStatsLock.unlock() }
        presentationHistory.record(sample, at: time)
    }
    private func presentationStats() -> String {
        presentationStatsLock.lock(); defer { presentationStatsLock.unlock() }
        return presentationHistory.report(now: ProcessInfo.processInfo.systemUptime)
    }
    private var blankFlips = 0
    private var started: TimeInterval?
    // Rewritten each heartbeat so a run that crashes the app leaves its state.
    private var liveReport: URL?
    private var folderListing = "" // What /app0 holds, read once per run, under lock.
    private var vblanksSent = 0 // With vblankPort, under inputLock.
    private var touchesArrived = 0, touchSeconds: TimeInterval = 0 // Under inputLock.
    private var vblankPort: UInt64 = 1
    // The menu/scene can request a pause before the native engine is attached.
    // Remember it so initialization never silently resumes a backgrounded game.
    private var requestedPause = false
    private var lastTicket: UInt64 = 0
    private var relocation: UInt64 = 0
    private var vblankClock = MaxPS4VideoOutClock()
    // Screen refreshes seen by displayRefresh (under inputLock).
    private var lastRefresh: TimeInterval?, refreshInterval: TimeInterval = 1
    private var vblankTimer: DispatchSourceTimer?
    private let audio = MaxPS4GameAudio()
    private var audioFailure: String?
    private let vblanks = DispatchQueue(label: "com.enermaxfr.maxps4.vblank", qos: .userInteractive)

    // Under inputLock alone, like input(): the game's flips wait for vblanks,
    // so one skipped while a display copy holds `lock` would slow the game.
    // The timer sends them only while the screen does not (see displayRefresh).
    private func tick(at time: TimeInterval) {
        inputLock.lock(); defer { inputLock.unlock() }
        guard let inputEngine else { return }
        pad.send(to: inputEngine)
        guard !screenPaced(at: time), vblankClock.due(at: time) else { return }
        _ = maxps4_fex_engine_videoout_vblank(inputEngine, vblankPort)
        vblanksSent += 1
    }
    // A screen refresh, after the display took the pending flip: the guest
    // vblank follows the screen, so each refresh finds one new image instead
    // of two 60 Hz clocks drifting apart. Every refresh of a screen up to 90 Hz
    // (a 59 Hz one too), and the shared 60 Hz clock above that, so a 120 Hz
    // screen gives one in two. A screen slower than 50 Hz leaves it to the timer.
    func displayRefresh(at time: TimeInterval) {
        inputLock.lock(); defer { inputLock.unlock() }
        if let last = lastRefresh, time > last { refreshInterval = min(time - last, 1) }
        lastRefresh = time
        guard let inputEngine, screenPaced(at: time),
              refreshInterval > 1.0 / 90 || vblankClock.due(at: time) else { return }
        _ = maxps4_fex_engine_videoout_vblank(inputEngine, vblankPort)
        vblanksSent += 1
    }
    // Refreshing at least 60 times a second (with jitter) and lately.
    private func screenPaced(at time: TimeInterval) -> Bool {
        guard let lastRefresh else { return false }
        return refreshInterval < 1.0 / 50 && time - lastRefresh < 1.0 / 20
    }

    // Progress counters refreshed even when no new image arrives, so a stalled
    // game can be told apart from a slow one. Nil while another call holds the lock.
    func heartbeat() -> String? {
        guard lock.try() else { return nil }
        defer { lock.unlock() }
        guard let started, let engine else { return nil }
        let now = ProcessInfo.processInfo.systemUptime
        let seconds = Int(now - started)
        var activity = [CChar](repeating: 0, count: 16384)
        _ = maxps4_fex_engine_thread_activity(engine, &activity, activity.count)
        inputLock.lock(); let sent = vblanksSent; inputLock.unlock()
        let missing = missingImports(engine)
        let compatibility = missing.called.isEmpty ? "" : "Fonctions PS4 manquantes appelées : \(missing.called.count) sur \(missing.total) absentes · "
            + missing.called.prefix(5).joined(separator: " · ") + "\n"
        let text = compatibility + inputDelays(engine) + padPlayers(engine) + "Depuis le démarrage du JIT : \(seconds) s · dernier ticket VideoOut \(lastTicket) · copies acquittées \(displayed) · flips sans image \(blankFlips) · sautées \(maxps4_fex_engine_videoout_dropped(engine)) · VBlank envoyés \(sent)\n" + rates(engine, now: now) + presentationStats() + audioStatus(engine) + "\n" + memoryStatus() + String(cString: activity) + profile(engine) + mainThreadSample(engine)
        lastBeat = text
        if let liveReport {
            MaxPS4Reports.write(text + "\n\n" + movedMappings(engine) + "\n\nDerniers appels PS4 en échec :\n" + failedCalls(engine)
                + "\nFichiers ouverts par le jeu :\n" + openedFiles(engine)
                + "\nDerniers appels PS4 :\n" + recentCalls(engine)
                + "\n" + memoryLayout(engine) + "\n\n" + (bridge?.report ?? "Metal : pas encore de rendu")
                + "\n\n" + folderListing, to: liveReport)
        }
        return text
    }
    // Fixed PS4 addresses iOS refused: the game got another address and may
    // still write at the one it asked for, into MaxPS4's own memory.
    private func movedMappings(_ engine: OpaquePointer) -> String {
        var text = [CChar](repeating: 0, count: 4096)
        let total = maxps4_fex_engine_moved_mappings(engine, &text, text.count)
        guard total > 0 else { return "Mémoire refusée ou déplacée : rien" }
        return "Mémoire refusée (-> 0x0, code d'erreur PS4) ou déplacée (\(total)) :\n" + String(cString: text)
    }
    // Whether the PS4 application area and the mmap window were granted, and where.
    private func memoryLayout(_ engine: OpaquePointer) -> String {
        var area: UInt64 = 0, areaSize: UInt64 = 0, window: UInt64 = 0, windowSize: UInt64 = 0
        var status: Int32 = 0
        _ = maxps4_fex_engine_memory_layout(engine, &area, &areaSize, &window, &windowSize, &status)
        let gib = { (bytes: UInt64) in bytes >> 30 }
        let zone = areaSize == 0 ? "zone PS4 0x1000000000 refusée par iOS (code \(status))"
            : "zone PS4 0x\(String(area, radix: 16)) (\(gib(areaSize)) Gio)"
        let spare = maxps4_fex_engine_spare_address_space(engine) >> 20
        var hostMap = [CChar](repeating: 0, count: 1024)
        let mapped = maxps4_fex_engine_host_map(engine, &hostMap, hostMap.count) > 0
            ? "\niOS avant la fenêtre : " + String(cString: hostMap) : ""
        return "Mémoire : \(zone) · fenêtre 0x\(String(window, radix: 16)) (\(gib(windowSize)) Gio) · encore libre après elle : \(spare) Mio\(mapped)"
    }
    // What the game printed last (its own error messages), invalid UTF-8 replaced.
    private func console(_ engine: OpaquePointer) -> String {
        var text = [CChar](repeating: 0, count: 4097)
        guard maxps4_fex_engine_console(engine, &text, text.count) > 0 else { return "rien" }
        let bytes = text.prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }
        return String(decoding: bytes, as: UTF8.self)
    }
    // The run's last PS4 calls, oldest first: what a game did before it quit.
    private func recentCalls(_ engine: OpaquePointer) -> String {
        var text = [CChar](repeating: 0, count: 32768)
        return maxps4_fex_engine_recent_calls(engine, &text, text.count) > 0 ? String(cString: text) : "aucun"
    }
    // The last calls that returned an error: what MaxPS4 refused the game.
    private func failedCalls(_ engine: OpaquePointer) -> String {
        var text = [CChar](repeating: 0, count: 16384)
        return maxps4_fex_engine_failed_calls(engine, &text, text.count) > 0 ? String(cString: text) : "aucun"
    }
    // The last files the game opened: where its data really is.
    private func openedFiles(_ engine: OpaquePointer) -> String {
        var text = [CChar](repeating: 0, count: 8192)
        return maxps4_fex_engine_opened_files(engine, &text, text.count) > 0 ? String(cString: text) : "aucun"
    }
    // The game folder's (and update's) top level: each folder with its file
    // count and size, so a file the game cannot find can be looked for.
    static func listing(of folders: [URL]) -> String {
        let manager = FileManager.default
        let mib = { (bytes: UInt64) in String(format: "%.1f Mio", Double(bytes) / 1_048_576) }
        var lines: [String] = []
        for folder in folders {
            lines.append("Dossier \(folder.lastPathComponent) :")
            guard let entries = try? manager.contentsOfDirectory(at: folder, includingPropertiesForKeys: [.isDirectoryKey, .fileSizeKey]) else {
                lines.append("  illisible"); continue
            }
            for entry in entries.sorted(by: { $0.lastPathComponent < $1.lastPathComponent }).prefix(60) {
                let values = try? entry.resourceValues(forKeys: [.isDirectoryKey, .fileSizeKey])
                guard values?.isDirectory == true else {
                    lines.append("  \(entry.lastPathComponent) · \(mib(UInt64(values?.fileSize ?? 0)))"); continue
                }
                var files = 0, bytes: UInt64 = 0
                var names: [String] = []
                let walker = manager.enumerator(at: entry, includingPropertiesForKeys: [.isRegularFileKey, .fileSizeKey])
                while let file = walker?.nextObject() as? URL, files < 20000 {
                    let info = try? file.resourceValues(forKeys: [.isRegularFileKey, .fileSizeKey])
                    guard info?.isRegularFile == true else { continue }
                    files += 1; bytes += UInt64(info?.fileSize ?? 0)
                    if names.count < 4 { names.append(file.lastPathComponent) }
                }
                lines.append("  \(entry.lastPathComponent)/ · \(files) fichiers · \(mib(bytes))"
                    + (names.isEmpty ? "" : " · ex. " + names.joined(separator: ", ")))
            }
            if entries.count > 60 { lines.append("  … \(entries.count - 60) autres") }
        }
        return lines.joined(separator: "\n")
    }
    // The game's imports MaxPS4 stubs: those it called ("<library> <NID> (n appels)"), and how many exist.
    private func missingImports(_ engine: OpaquePointer) -> (called: [String], total: Int) {
        var text = [CChar](repeating: 0, count: 16384)
        let total = maxps4_fex_engine_missing_imports(engine, &text, text.count)
        let called = String(cString: text).split(separator: "\n").compactMap { line -> String? in
            let parts = line.split(separator: " ")
            guard parts.count == 3, let calls = Int(parts[2]), calls > 0 else { return nil }
            return "\(parts[0]) \(parts[1]) (\(calls) appels)"
        }
        return (called, max(0, Int(total)))
    }
    // Since the previous heartbeat: images the game asked to flip, images the
    // host displayed, and the share of the time its thread spent in Metal
    // submissions (the rest is emulated CPU and HLE calls).
    private var lastRates: (time: TimeInterval, requested: UInt64, displayed: Int, submitMs: Double)?
    private func rates(_ engine: OpaquePointer, now: TimeInterval) -> String {
        let requested = maxps4_fex_engine_videoout_requested(engine)
        let submitMs = bridge?.submitMilliseconds ?? 0
        defer { lastRates = (now, requested, displayed, submitMs) }
        guard let last = lastRates, now > last.time else { return "" }
        let span = now - last.time
        let requestedDelta = requested >= last.requested ? requested - last.requested : 0
        let displayedDelta = max(0, displayed - last.displayed)
        let game = Double(requestedDelta) / span
        let shown = Double(displayedDelta) / span
        let metal = (submitMs - last.submitMs) / (span * 10)
        return String(format: "Cadence VideoOut : jeu %.1f images/s · copies acquittées %.1f/s · rendu Metal %.0f %% · fenêtre %.1f s (+%llu demandées, +%d acquittées)\n",
                      game, shown, metal, span, requestedDelta, displayedDelta)
    }
    // The app's memory as iOS counts it against its limit: a closure without a
    // crash trace is often iOS taking the memory back (jetsam) near that limit.
    private func memoryStatus() -> String {
        var info = task_vm_info_data_t()
        var count = mach_msg_type_number_t(MemoryLayout<task_vm_info_data_t>.size / MemoryLayout<natural_t>.size)
        let result = withUnsafeMutablePointer(to: &info) {
            $0.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
                task_info(mach_task_self_, task_flavor_t(TASK_VM_INFO), $0, &count)
            }
        }
#if os(iOS)
        let available = MaxPS4Entitlements.availableMemory() / 1_048_576
        let limit = " · encore \(available) Mio avant la limite d'iOS"
#else
        let limit = "" // macOS sets no such limit.
#endif
        guard result == KERN_SUCCESS else { return "Mémoire de l'app : inconnue\(limit)\n" }
        let footprint = UInt64(info.phys_footprint) / 1_048_576
        let peak = UInt64(max(info.ledger_phys_footprint_peak, 0)) / 1_048_576
        return "Mémoire de l'app : \(footprint) Mio (au plus \(peak) Mio)\(limit)\n"
    }
    private func audioStatus(_ engine: OpaquePointer) -> String {
        if let audioFailure { return "Audio : sortie iOS indisponible (\(audioFailure))" }
        var outputs: UInt64 = 0, written: UInt64 = 0, dropped: UInt64 = 0, silent: UInt64 = 0, audible: UInt64 = 0
        var ports: UInt32 = 0
        _ = maxps4_fex_engine_audio_status(engine, &outputs, &written, &dropped, &silent, &ports, &audible)
        var jobs: UInt64 = 0, decoded: UInt64 = 0
        _ = maxps4_fex_engine_ajm_status(engine, &jobs, &decoded)
        var note = [CChar](repeating: 0, count: 1024)
        _ = maxps4_fex_engine_ajm_note(engine, &note, note.count)
        return "Audio : \(ports) ports · \(outputs) appels Output · \(written) trames écrites (\(audible) non muettes) · \(dropped) perdues · \(silent) silencieuses · décodeur AJM : \(jobs) tâches, \(decoded) échantillons (MP3, AT9) · \(String(cString: note))"
    }
    // The CPU profile since the run started; empty unless profiling was asked.
    private func profile(_ engine: OpaquePointer) -> String {
        var text = [CChar](repeating: 0, count: 4096)
        _ = maxps4_fex_engine_profile_report(engine, &text, text.count)
        return String(cString: text)
    }
    // One sample of where the main guest thread is (only while outside HLE).
    private func mainThreadSample(_ engine: OpaquePointer) -> String {
        var sample = maxps4_fex_thread_sample()
        let status = maxps4_fex_engine_sample_main_thread(engine, &sample)
        guard status == 0 else { return status == -EBUSY ? "" : "Échantillon thread 1 : indisponible (\(status))" }
        func text<T>(_ field: T) -> String {
            withUnsafeBytes(of: field) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        }
        let rip = sample.guest_rip, relative = rip >= relocation ? rip - relocation : rip
        let position = "RIP 0x\(String(rip, radix: 16)) (relatif 0x\(String(relative, radix: 16)))"
        // Method 1: the signal was never taken; the thread was read through Mach.
        let mach = sample.method == 1
        let label = mach ? "Échantillon thread 1 (Mach, signal non reçu)" : "Échantillon thread 1"
        let pc = "PC 0x\(String(sample.host_pc, radix: 16))"
        let place: String
        switch sample.location {
        case 1: place = mach ? "\(label) : code JIT (\(pc)), \(position)" : "\(label) : code JIT, \(position)"
        case 2: place = "\(label) : répartiteur FEX, dernier \(position)"
        default: place = "\(label) : code hôte \(text(sample.symbol)) appelé depuis \(text(sample.caller)), dernier \(position)"
        }
        guard mach else { return place }
        func words<T>(_ field: T) -> [UInt64] {
            withUnsafeBytes(of: field) { Array($0.bindMemory(to: UInt64.self)) }
        }
        func hex(_ value: UInt64) -> String { "0x" + String(value, radix: 16) }
        let rips = words(sample.rips).prefix(Int(sample.rip_count))
            .map { hex($0 >= relocation ? $0 - relocation : $0) }
        let registers = words(sample.registers).enumerated().map { "x\($0.offset)=\(hex($0.element))" }
        var lines = [place]
        lines.append("RIP JIT relatifs (16 lectures) : " + (rips.isEmpty ? "aucun" : rips.joined(separator: " ")))
        lines.append("Registres hôte : " + registers.joined(separator: " "))
        let frames = text(sample.backtrace)
        if !frames.isEmpty { lines.append("Pile thread 1 : " + frames) }
        // Thread 1 frozen outside HLE: where every other thread is stuck too.
        var stacks = [CChar](repeating: 0, count: 16384)
        if maxps4_fex_engine_host_stacks(engine, &stacks, stacks.count) == 0 {
            let all = String(cString: stacks).trimmingCharacters(in: .newlines)
            if !all.isEmpty { lines.append(all) }
        }
        return lines.joined(separator: "\n")
    }

    // The GPU work of the next displayed frames, recorded into `path`
    // (PM4Capture.hpp) to replay it away from the iPhone (Tools/pm4-replay).
    func startCapture(path: String, frames: UInt32) -> Bool {
        lock.lock(); defer { lock.unlock() }
        guard let bridge else { return false }
        bridge.startCapture(path: path, frames: frames)
        return true
    }
    var captureState: String { lock.lock(); defer { lock.unlock() }; return bridge?.captureState ?? "" }

    // Input goes straight to the engine under inputLock alone, never waiting
    // for `lock` (display copies, completions, reports). `inputEngine` is set
    // while the game runs and cleared under inputLock before the engine closes.
    func setPaused(_ paused: Bool) {
        audio.setPaused(paused)
        inputLock.lock(); defer { inputLock.unlock() }
        requestedPause = paused
        if let inputEngine { maxps4_fex_engine_videoout_pause(inputEngine, paused ? 1 : 0) }
    }
    // How long presses took: iOS to the app, the app to the game's read.
    func touchArrived(_ seconds: TimeInterval) {
        inputLock.lock(); touchesArrived += 1; touchSeconds += seconds; inputLock.unlock()
    }
    // Called by the game view when the mode or a player's controller changes
    // (not per poll), and for each immediate touch update with its player.
    func setInputRouting(_ text: String) { inputLock.lock(); routing = text; inputLock.unlock() }
    func noteTouch(player: Int) {
        inputLock.lock(); if touchSends.indices.contains(player) { touchSends[player] += 1 }; inputLock.unlock()
    }
    // Each logged-in PS4 user's virtual pad: the handle the game opened for it
    // and how often the game read it (does the game read player 2 at all?).
    private func padPlayers(_ engine: OpaquePointer) -> String {
        inputLock.lock(); let route = routing, sends = touchSends; inputLock.unlock()
        var players: [String] = []
        for player in 0..<4 {
            var status = maxps4_pad_player_status()
            guard maxps4_fex_engine_pad_status(engine, UInt32(player), &status) == 0, status.logged_in != 0 else { continue }
            players.append("J\(player + 1) " + (status.connected != 0 ? "connecté" : "déconnecté")
                + (status.handle > 0 ? " · handle \(status.handle) · \(status.reads) lectures" : " · non ouvert par le jeu")
                + String(format: " · boutons 0x%x", status.buttons))
        }
        guard players.count > 1 || !route.isEmpty else { return "" }
        return "Joueurs : " + (route.isEmpty ? "" : route + " · ") + "tactile vers J1 \(sends[0]), vers J2 \(sends[1])\n"
            + "Manettes PS4 : " + players.joined(separator: " | ") + "\n"
    }
    private func inputDelays(_ engine: OpaquePointer) -> String {
        var count: UInt64 = 0, total: UInt64 = 0, most: UInt64 = 0
        maxps4_fex_engine_pad_latency(engine, &count, &total, &most)
        inputLock.lock(); let touches = touchesArrived, seconds = touchSeconds; inputLock.unlock()
        guard count > 0 else { return "" }
        return String(format: "Commandes : %llu appuis lus par le jeu en %.1f ms en moyenne (au plus %.1f ms) · %ld touches livrées par iOS en %.1f ms en moyenne\n",
                      count, Double(total) / Double(count) / 1000, Double(most) / 1000, touches, touches > 0 ? seconds * 1000 / Double(touches) : 0)
    }
    func input(_ pad: MaxPS4PadState) {
        inputLock.lock(); defer { inputLock.unlock() }
        self.pad = pad
        if let inputEngine { pad.send(to: inputEngine) }
    }
    // Player 2 (PS4 user 2) from its own controller. The first state logs
    // user 2 in; nil afterwards reports its controller disconnected (user 2
    // stays logged in, as on a PS4). Never mixed into player 1's input.
    func inputPlayer2(_ state: MaxPS4PadState?) {
        inputLock.lock(); defer { inputLock.unlock() }
        if state == nil && !pad2Reported { return }
        pad2 = state; pad2Reported = true
        if let inputEngine { MaxPS4PadState.send(state, player: 1, to: inputEngine) }
    }
    private func sendInputLocked(_ engine: OpaquePointer) {
        inputLock.lock(); let latest = pad, second = pad2, reported = pad2Reported; inputLock.unlock()
        latest.send(to: engine)
        if reported { MaxPS4PadState.send(second, player: 1, to: engine) }
    }
    private func snapshotTarget() throws -> (maxps4_videoout_frame, UInt64, MaxPS4GameMetalBridge)? {
        let asked = ProcessInfo.processInfo.systemUptime
        lock.lock(); defer { lock.unlock() }
        lockWait = ProcessInfo.processInfo.systemUptime - asked
        guard ready, !stopped, let engine, let bridge else { return nil }
        if let failure = bridge.failure { throw self.failure(failure, -EIO) }
        var info = maxps4_videoout_frame(), address: UInt64 = 0
        let status = maxps4_fex_engine_videoout_target(engine, &info, &address)
        if status == -EAGAIN { return nil }
        guard status == 0, info.ticket != 0 else { throw failure("VideoOut", status) }
        port = info.port; lastTicket = info.ticket
        inputLock.lock(); vblankPort = info.port; inputLock.unlock()
        return (info, address, bridge)
    }
    func snapshot() throws -> Frame? {
        let started = ProcessInfo.processInfo.systemUptime
        guard let (info, address, bridge) = try snapshotTarget() else { return nil }
        let located = ProcessInfo.processInfo.systemUptime
        // The retained bridge owns the texture copy. No engine pointer is used
        // here, so GPU completion need not block pad updates, vblank or stop.
        let copied = bridge.copyTarget(address: address, width: info.width, height: info.height)
        let displayEvent = bridge.displayEvent
        let displayEventValue = bridge.displayEventValue
        let timing = String(format: "Préparation : verrou session %.1f ms · cible %.1f ms · copie %.1f ms",
                            lockWait * 1000, (located - started - lockWait) * 1000,
                            (ProcessInfo.processInfo.systemUptime - located) * 1000)
        // A flipped buffer the GPU never drew (CoD during its loading): the
        // screen stays black and the game carries on; stopping it after 5 s
        // ended every CoD run before its first drawn frame.
        // The flip still has to happen for the game: CoD's flip thread signals
        // a semaphore on each flip event, and a ticket left pending forever
        // (no flip event, every later flip refused) deadlocked its loading.
        guard let texture = copied else {
            if missingSince == nil { missingSince = Date() }
            retireBlank(ticket: info.ticket)
            return nil
        }
        missingSince = nil
        return Frame(info: info, texture: texture, event: displayEvent, eventValue: displayEventValue,
                     report: bridge.report + "\n" + timing)
    }
    // A flip whose buffer has no picture yet: done for the game (flip event,
    // current buffer), black on screen, not counted as displayed.
    private func retireBlank(ticket: UInt64) {
        lock.lock(); defer { lock.unlock() }
        guard let engine, !stopped else { return }
        if maxps4_fex_engine_videoout_complete(engine, ticket, 1) == 0 { blankFlips += 1 }
    }
    @discardableResult func complete(ticket: UInt64, presented: Bool) -> Bool {
        lock.lock(); defer { lock.unlock() }
        guard let engine else { return false }
        let confirmed = presented && !stopped
        let result = maxps4_fex_engine_videoout_complete(engine, ticket, confirmed ? 1 : 0)
        if result == 0 && confirmed { displayed += 1 }
        return result == 0 && confirmed
    }
    func stop() {
        // Silence at once: a stop interrupts AudioOut's pacing, so until the
        // run ends the game's audio thread would queue its last buffers in a
        // tight loop and the speaker would stutter them. close() repeats this.
        audio.stop()
        // A paused game must run again for the stop to reach its threads.
        inputLock.lock()
        if let inputEngine { maxps4_fex_engine_videoout_pause(inputEngine, 0) }
        inputEngine = nil; inputLock.unlock()
        lock.lock()
        stopped = true; ready = false
        vblankTimer?.cancel(); vblankTimer = nil
        if let engine { _ = maxps4_fex_engine_request_stop(engine) }
        lock.unlock()
        setStage("arrêt demandé, threads du jeu en cours d’arrêt")
        // close runs after run_orbis returns, never while FEX/GPU uses memory.
        MaxPS4FEXMetalExecution.queue.async { self.close() }
    }
    private func close() {
        dispatchPrecondition(condition: .onQueue(MaxPS4FEXMetalExecution.queue))
        inputLock.lock(); inputEngine = nil; inputLock.unlock()
        lock.lock(); defer { lock.unlock() }
        ready = false
        vblankTimer?.cancel(); vblankTimer = nil
        if let engine {
            setStage("fermeture : audio")
            audio.stop()
            setStage("fermeture : GPU")
            _ = maxps4_fex_engine_gnm_backend(engine, 0)
            _ = maxps4_fex_engine_gnm_host_consumer(engine, nil, nil)
            bridge = nil; self.engine = nil
            setStage("fermeture : moteur")
            maxps4_fex_engine_close(engine)
        }
        setStage("fermée")
    }
    func run(url: URL, update: URL? = nil, addons: [MaxPS4GameFolders.Addon] = [], device: MTLDevice, nativeTextures: Bool = false, tso: Bool = true, outputHeight: Int = 1080, unlockedRate: Bool = false, profiling: Bool = false, frameTiming: Bool = false, exec: ExecRequest? = nil, progress: @escaping @Sendable (String) -> Void) -> String {
        execRequest = nil
        dispatchPrecondition(condition: .onQueue(MaxPS4FEXMetalExecution.queue))
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }
        defer { close() }
        do {
            progress(String(localized: "Ouverture du moteur…", bundle: .maxps4))
            _ = maxps4_fex_set_tso_emulation(tso ? 1 : 0)
            var opened: OpaquePointer?
            let status = maxps4_fex_engine_open(&opened)
            guard status == 0, let opened else { throw failure("Ouverture FEX", status) }
            lock.lock()
            if stopped { lock.unlock(); maxps4_fex_engine_close(opened); return String(localized: "Arrêté.", bundle: .maxps4) }
            engine = opened; lock.unlock()
            // Same permissive import probe as the validated Sonic boot probe.
            // This remains experimental: unresolved imports are reported by FEX.
            // Mode 2: stubs without the per-call stderr trace, which cost the
            // game's thread thousands of formatted lines per second.
            _ = maxps4_fex_engine_set_import_probe(opened, 2)
            var diagnostic = [CChar](repeating: 0, count: 2048)
            var relocation: UInt64 = 0
            progress(String(localized: "Lecture du dossier et chargement de eboot.bin et des PRX…", bundle: .maxps4))
            // An extracted update: its eboot.bin and modules first, and over /app0.
            _ = (update?.path ?? "").withCString { maxps4_fex_engine_set_update(opened, $0) }
            // A previous run's sceSystemServiceLoadExec: its executable and argv[0].
            if let exec {
                _ = exec.path.withCString { path in exec.argument.withCString { maxps4_fex_engine_set_exec(opened, path, $0) } }
            }
            let loaded = url.path.withCString { path in
                diagnostic.withUnsafeMutableBufferPointer {
                    maxps4_fex_engine_load_game(opened, path, &relocation, $0.baseAddress, $0.count)
                }
            }
            guard loaded == 0 else { throw failure(String(cString: diagnostic), loaded) }
            // The output resolution the game is told (sceVideoOutGetResolutionStatus).
            _ = maxps4_fex_engine_videoout_output(opened, outputHeight == 720 ? 1280 : 1920, outputHeight == 720 ? 720 : 1080)
            _ = maxps4_fex_engine_videoout_unlock_rate(opened, unlockedRate ? 1 : 0)
            _ = maxps4_fex_engine_set_profiling(opened, profiling ? 1 : 0)
            _ = maxps4_fex_engine_set_system_language(opened, MaxPS4Language.ps4LanguageID)
            // Installed add-on contents: listed to the game, mounted at /addcont0 on request.
            for addon in addons {
                _ = addon.label.withCString { label in addon.url.path.withCString { maxps4_fex_engine_add_addcont(opened, label, $0) } }
            }
            if let saves = MaxPS4Saves.root(for: url) {
                _ = saves.path.withCString { maxps4_fex_engine_set_savedata_root(opened, $0) }
            }
            progress(String(localized: "Jeu chargé. Préparation du rendu Metal…", bundle: .maxps4))
            guard let metal = MaxPS4GameMetalBridge(device: device, reader: { address, destination, count in
                maxps4_fex_engine_read_memory(opened, address, destination, count) == 0
            }, writer: { address, source, count, failedAddress in
                maxps4_fex_engine_write_memory(opened, address, source, count, failedAddress)
            }, view: { address, count in
                var pointer: UnsafeRawPointer?
                return maxps4_fex_engine_gpu_view(opened, address, count, &pointer) == 0 ? pointer : nil
            }, nativeTextures: nativeTextures) else { throw failure("Création du renderer Metal", -ENOMEM) }
            // A new screen's pipelines build on Metal's threads: the game goes on meanwhile.
            metal.asynchronousPipelines = true
            // Draw-by-draw GPU waits are a developer diagnostic, never a cost
            // paid by normal game execution.
            metal.programProfiling = profiling
            // A separate low-overhead distribution for repeatable combat
            // traces. It is opt-in and does not add GPU completion waits.
            metal.frameTimingProfiling = frameTiming
            // 720p: besides the size announced to the game, its full-screen
            // passes render at 2/3 of their size (a game that keeps 1080p
            // targets, as Sleeping Dogs does, draws a third of the pixels).
            metal.renderScale = outputHeight == 720 ? 2.0 / 3.0 : 1.0
            let attached = maxps4_fex_engine_gnm_host_consumer(opened,
                Unmanaged.passUnretained(metal).toOpaque(), { context, words, count in
                    guard let context, let words else { return -EINVAL }
                    return Unmanaged<MaxPS4GameMetalBridge>.fromOpaque(context).takeUnretainedValue().submit(words, count: count)
                })
            guard attached == 0 else { throw failure("Connexion GNM", attached) }
            let graphics = maxps4_fex_engine_gnm_backend(opened, 4)
            guard graphics == 0 else { throw failure("Backend Metal", graphics) }
            progress(String(localized: "Initialisation du JIT…", bundle: .maxps4))
            let initialized = maxps4_fex_engine_initialize(opened)
            guard initialized == 0 else { throw failure(String(localized: "Activer le JIT avec StikDebug puis réessayer", bundle: .maxps4), initialized) }
            let listing = Self.listing(of: [url] + (update.map { [$0] } ?? []))
            lock.lock()
            bridge = metal; ready = !stopped
            started = ProcessInfo.processInfo.systemUptime
            liveReport = MaxPS4Reports.live(for: url)
            folderListing = listing
            self.relocation = relocation
            let cancelled = stopped
            if ready {
                sendInputLocked(opened)
                inputLock.lock()
                inputEngine = opened
                maxps4_fex_engine_videoout_pause(opened, requestedPause ? 1 : 0)
                inputLock.unlock()
            }
            if ready {
                let timer = DispatchSource.makeTimerSource(queue: vblanks)
                timer.schedule(deadline: .now(), repeating: 1.0 / 60, leeway: .milliseconds(1))
                timer.setEventHandler { [weak self] in self?.tick(at: ProcessInfo.processInfo.systemUptime) }
                vblankTimer = timer; timer.resume()
            }
            lock.unlock()
            if cancelled { return String(localized: "Arrêté.", bundle: .maxps4) }
            let audioError = audio.start(opened)
            lock.lock(); audioFailure = audioError; lock.unlock()
            progress(String(localized: "Jeu en cours d’exécution. En attente de la première image…", bundle: .maxps4))
            var value: UInt64 = 0, entry: UInt64 = 0
            var backend: UInt32 = 0
            setStage("jeu en cours")
            let ran = maxps4_fex_engine_run_orbis(opened, &value, &backend, &entry)
            setStage("jeu arrêté, rapport de fin")
            lock.lock(); let wasStopped = stopped; let frames = displayed; lock.unlock()
            var execPath = [CChar](repeating: 0, count: 512), execArgument = [CChar](repeating: 0, count: 8192)
            if !wasStopped, maxps4_fex_engine_exec_request(opened, &execPath, execPath.count, &execArgument, execArgument.count) == 1 {
                execRequest = ExecRequest(path: String(cString: execPath), argument: String(cString: execArgument))
            }
            var fault = maxps4_fex_guest_fault()
            _ = maxps4_fex_engine_last_guest_fault(opened, &fault)
            let relativeRIP = fault.rip >= relocation ? fault.rip - relocation : fault.rip
            let missing = missingImports(opened)
            let crashed = !wasStopped && (ran != 0 || fault.signal != 0)
            // The last live report, not a new one: reading the engine now would
            // sample the main guest thread, which is this very thread.
            lock.lock(); let live = lastBeat; lock.unlock()
            let metalReport = presentationStats() + metal.report + (frameTiming ? "\n" + metal.frameTimingReport : "")
            defer {
                let text = [result(of: ran, backend: backend, wasStopped: wasStopped, frames: frames, metal: metalReport, fault: fault, relative: relativeRIP),
                            "Fonctions PS4 manquantes appelées (\(missing.called.count) sur \(missing.total) absentes) :",
                            missing.called.isEmpty ? "aucune" : missing.called.joined(separator: "\n"), "",
                            "Derniers appels PS4 en échec :", failedCalls(opened), "",
                            "Fichiers ouverts par le jeu :", openedFiles(opened), "",
                            "Derniers appels PS4 :", recentCalls(opened), "",
                            "Sortie du jeu :", console(opened), "", memoryLayout(opened), movedMappings(opened), "", live, "", folderListing].joined(separator: "\n")
                outcome = Outcome(missing: missing.called, crashed: crashed, report: MaxPS4Reports.save(text, for: url))
                // The run ended normally: its final report replaces the live one.
                lock.lock(); let liveFile = liveReport; liveReport = nil; lock.unlock()
                if let liveFile { try? FileManager.default.removeItem(at: liveFile) }
            }
            return result(of: ran, backend: backend, wasStopped: wasStopped, frames: frames, metal: metalReport, fault: fault, relative: relativeRIP)
        } catch {
            let text = String(localized: "Échec : \(error.localizedDescription)", bundle: .maxps4)
            outcome = Outcome(missing: [], crashed: true, report: MaxPS4Reports.save(text, for: url))
            return text
        }
    }
    private func result(of ran: Int32, backend: UInt32, wasStopped: Bool, frames: Int, metal: String, fault: maxps4_fex_guest_fault, relative relativeRIP: UInt64) -> String {
            // A stop interrupts the main thread: where it was shows what a stalled game waits on.
            if wasStopped {
                return "Arrêté après \(frames) copies acquittées par VideoOut. \(metal)\nThread principal interrompu à RIP 0x\(String(fault.rip, radix: 16)) (relatif 0x\(String(relativeRIP, radix: 16)), relocation 0x\(String(relocation, radix: 16)))."
            }
            // 0x4d50 (maxps4_dispatch_fault.h): FEX could not compile the guest block at RIP.
            let uncompilable = fault.code == 0x4d50
                ? "\nInstruction x86 non prise en charge par FEX à RIP 0x\(String(fault.rip, radix: 16)) : octets dans Documents/maxps4-fatal-fault.txt." : ""
            return "Exécution terminée (\(ran)), backend \(backend), \(frames) copies acquittées. \(metal)\(uncompilable)\nSignal \(fault.signal), code \(fault.code), adresse mémoire 0x\(String(fault.address, radix: 16)), RIP 0x\(String(fault.rip, radix: 16)).\nRelocation 0x\(String(relocation, radix: 16)), RIP relatif 0x\(String(relativeRIP, radix: 16)).\(registers(fault))"
    }
    // Where the guest was: its registers and the first words at RSP (a
    // return address there shows a call that went astray).
    private func pointed(_ fault: maxps4_fex_guest_fault) -> String {
        func words(_ tuple: (UInt64, UInt64, UInt64, UInt64)) -> String {
            [tuple.0, tuple.1, tuple.2, tuple.3].map { "0x" + String($0, radix: 16) }.joined(separator: " ")
        }
        var out = ""
        if fault.at_words & 1 != 0 { out += "\nÀ RBX : " + words(fault.at_rbx) }
        if fault.at_words & 2 != 0 { out += "\nÀ RAX : " + words(fault.at_rax) }
        if fault.at_words & 4 != 0 { out += "\nÀ R12 : " + words(fault.at_r12) }
        return out
    }
    private func registers(_ fault: maxps4_fex_guest_fault) -> String {
        func hex(_ value: UInt64) -> String { "0x" + String(value, radix: 16) }
        let words = withUnsafeBytes(of: fault.stack) { raw in
            Array(raw.bindMemory(to: UInt64.self).prefix(Int(min(fault.stack_words, 16))))
        }
        let stack = words.isEmpty ? "illisible" : words.map(hex).joined(separator: " ")
        return "\nRegistres : RSP \(hex(fault.rsp)) · RBP \(hex(fault.rbp)) · RAX \(hex(fault.rax)) · RDI \(hex(fault.rdi)) · RSI \(hex(fault.rsi))" +
            "\nRBX \(hex(fault.rbx)) · RCX \(hex(fault.rcx)) · RDX \(hex(fault.rdx)) · R8 \(hex(fault.r8)) · R9 \(hex(fault.r9)) · R10 \(hex(fault.r10)) · R11 \(hex(fault.r11))" +
            "\nR12 \(hex(fault.r12)) · R13 \(hex(fault.r13)) · R14 \(hex(fault.r14)) · R15 \(hex(fault.r15))" +
            pointed(fault) + "\nPile à RSP : \(stack)"
    }
    private func failure(_ text: String, _ code: Int32) -> NSError {
        NSError(domain: "MaxPS4.Game", code: Int(code), userInfo: [NSLocalizedDescriptionKey: "\(text) (\(code))"])
    }
}

@MainActor final class MaxPS4GameSession: ObservableObject {
    @Published private(set) var source: MaxPS4GameSource?
    @Published private(set) var running = false
    @Published private(set) var hasPresented = false
    @Published private(set) var report = String(localized: "Activer le JIT avec StikDebug avant de lancer le jeu.", bundle: .maxps4)
    @Published private(set) var heartbeat = ""
    @Published private(set) var outcome = MaxPS4GameSource.Outcome()
    private var worker: MaxPS4GameSource?
    private var generation = UUID()
    private var stopping: UUID?
    private var heartbeatTimer: Timer?
    private var beating = false // A heartbeat is being read in the background.
    // The stopped source a new run waits for (one serial FEX queue), and
    // whether the new run has started, for the loading screen.
    private static var draining: MaxPS4GameSource? // App-wide: a new game screen waits for it too.
    private var launched = false
    private var diagnosticSessionStart: Date?
    func start(url: URL, update: URL? = nil, addons: [MaxPS4GameFolders.Addon] = [], device: MTLDevice, nativeTextures: Bool = false, tso: Bool = true, outputHeight: Int = 1080, unlockedRate: Bool = false, profiling: Bool = false, frameTiming: Bool = false) {
        stop()
        let source = MaxPS4GameSource(), id = UUID()
        generation = id; self.source = source; worker = source; running = true
        hasPresented = false; heartbeat = ""; outcome = .init()
        report = String(localized: "Chargement du jeu et préparation Metal…", bundle: .maxps4)
        launched = false
        diagnosticSessionStart = Date()
        heartbeatTimer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self, self.generation == id else { return }
                // Still waiting for the previous run to end: say where its stop is.
                if !self.launched, let previous = Self.draining {
                    let status = previous.stopStatus()
                    self.report = String(localized: "Chargement du jeu et préparation Metal…", bundle: .maxps4)
                        + "\n\nLa session précédente n’est pas encore arrêtée : " + status
                    return
                }
                guard !self.beating else { return }
                self.beating = true
                // Off the main thread: reading the engine (thread activity,
                // profiler, main thread sample) stalled the interface each second.
                DispatchQueue.global(qos: .utility).async {
                    let beat = source.heartbeat()
                    DispatchQueue.main.async { [weak self] in
                        guard let self else { return }
                        self.beating = false
                        if self.generation == id, let beat { self.heartbeat = beat }
                    }
                }
            }
        }
        MaxPS4FEXMetalExecution.queue.async { [weak self] in
            let progress: @Sendable (String) -> Void = { [weak self] text in
                DispatchQueue.main.async { [weak self] in
                    guard let self, self.generation == id, self.running else { return }
                    self.launched = true; Self.draining = nil
                    self.report = text
                }
            }
            var result = source.run(url: url, update: update, addons: addons, device: device, nativeTextures: nativeTextures, tso: tso, outputHeight: outputHeight, unlockedRate: unlockedRate, profiling: profiling, frameTiming: frameTiming, progress: progress)
            // The game replaced itself (sceSystemServiceLoadExec): boot what it
            // asked for, a few times at most, unless the session was stopped.
            var relaunches = 0
            while let exec = source.execRequest, relaunches < 4, !source.isStopped {
                relaunches += 1
                result = source.run(url: url, update: update, addons: addons, device: device, nativeTextures: nativeTextures, tso: tso, outputHeight: outputHeight, unlockedRate: unlockedRate, profiling: profiling, frameTiming: frameTiming, exec: exec, progress: progress)
            }
            DispatchQueue.main.async {
                guard let self else { return }
                // A stopped session's result (where its main thread was) still
                // replaces "Arrêt demandé." unless another session has started.
                if Self.draining === source { Self.draining = nil } // Its run is over.
                if self.generation == id || (self.stopping == id && !self.running) {
                    self.report = result; self.running = false; self.outcome = source.outcome
                }
            }
        }
    }
    func input(_ pad: MaxPS4PadState) { worker?.input(pad) }
    func inputPlayer2(_ state: MaxPS4PadState?) { worker?.inputPlayer2(state) }
    func setInputRouting(_ text: String) { worker?.setInputRouting(text) }
    func noteTouch(player: Int) { worker?.noteTouch(player: player) }
    func touchArrived(_ seconds: TimeInterval) { worker?.touchArrived(seconds) }
    func presented(_ text: String) { if running { hasPresented = true; report = text } }
    func failed(_ text: String) { stop(); stopping = nil; report = text }
    // The game menu's pause: no vblank and no audio read, so a game paced on
    // them (Sonic Mania) waits where it is.
    func setPaused(_ paused: Bool) { worker?.setPaused(paused) }
    // Test data: the next two displayed frames' GPU work, in
    // Fichiers › MaxPS4 › Captures, to replay away from the device.
    func startCapture(game: URL) -> URL? {
        guard let worker else { return nil }
        let folder = MaxPS4Storage.documents
            .appendingPathComponent("Captures", isDirectory: true)
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        let stamp = DateFormatter(); stamp.dateFormat = "yyyyMMdd-HHmmss"; stamp.locale = Locale(identifier: "en_US_POSIX")
        let file = folder.appendingPathComponent("\(MaxPS4Saves.gameID(for: game))-\(stamp.string(from: Date())).mxcap")
        return worker.startCapture(path: file.path, frames: 2) ? file : nil
    }
    var captureState: String { worker?.captureState ?? "" }
    func stop() {
        stopping = worker == nil ? nil : generation
        if let worker { Self.draining = worker }
        generation = UUID(); worker?.stop(); worker = nil; source = nil; running = false
        heartbeatTimer?.invalidate(); heartbeatTimer = nil
        report = String(localized: "Arrêt demandé.", bundle: .maxps4)
    }
    // Include the native fatal-fault log when exporting diagnostics. The Metal
    // heartbeat is only a snapshot and does not contain FEX's link-rip/bytes.
    // Ignore old logs from earlier runs; never misattribute a stale crash.
    var sharedReport: String {
        var text = heartbeat.isEmpty ? report : report + "\n" + heartbeat
        guard let documents = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask).first else { return text }
        let faultURL = documents.appendingPathComponent("maxps4-fatal-fault.txt")
        guard let attributes = try? FileManager.default.attributesOfItem(atPath: faultURL.path),
              let modified = attributes[.modificationDate] as? Date,
              let sessionStart = diagnosticSessionStart,
              modified >= sessionStart,
              let contents = try? String(contentsOf: faultURL, encoding: .utf8) else { return text }
        text += "\n\nJournal FEXCore (maxps4-fatal-fault.txt) :\n" + String(contents.suffix(16_384))
        return text
    }
    deinit { worker?.stop() }
}
#endif

// What the virtual DualShock 4 reports: PS4 button bits (sceKernel pad
// layout), sticks (0...255, 128 centred, Y down) and analog L2/R2.
struct MaxPS4PadState: Equatable {
    static let l3: UInt32 = 0x2, r3: UInt32 = 0x4, options: UInt32 = 0x8
    static let up: UInt32 = 0x10, right: UInt32 = 0x20, down: UInt32 = 0x40, left: UInt32 = 0x80
    static let l2: UInt32 = 0x100, r2: UInt32 = 0x200, l1: UInt32 = 0x400, r1: UInt32 = 0x800
    static let triangle: UInt32 = 0x1000, circle: UInt32 = 0x2000, cross: UInt32 = 0x4000, square: UInt32 = 0x8000
    static let touchpad: UInt32 = 0x100000
    var buttons: UInt32 = 0
    var lx: UInt8 = 128, ly: UInt8 = 128, rx: UInt8 = 128, ry: UInt8 = 128
    var l2: UInt8 = 0, r2: UInt8 = 0
    // Touch buttons: L2/R2 pressed all the way.
    static func touch(_ buttons: UInt32) -> Self {
        Self(buttons: buttons, l2: buttons & l2 != 0 ? 255 : 0, r2: buttons & r2 != 0 ? 255 : 0)
    }
#if MAXPS4_FEX_APP
    func send(to engine: OpaquePointer) {
        _ = maxps4_fex_engine_pad_update(engine, buttons, lx, ly, rx, ry, l2, r2, 1)
    }
    // Player 1...3 (PS4 users 2...4); nil reports that player's controller gone.
    static func send(_ state: MaxPS4PadState?, player: UInt32, to engine: OpaquePointer) {
        let s = state ?? MaxPS4PadState()
        _ = maxps4_fex_engine_pad_update_player(engine, player, s.buttons, s.lx, s.ly, s.rx, s.ry, s.l2, s.r2, state == nil ? 0 : 1)
    }
#endif
}
