import Foundation
import Metal
import CoreGraphics
import ImageIO
import UniformTypeIdentifiers

// Boot-probe mode of the Mac app: the Linux boot probe's outputs
// (Tools/ps4-boot-probe.cpp) with the Metal renderer instead of the software
// GPU. `MaxPS4 --play <game> --frames <directory> [--press] [--quit-after <s>]`
// saves, among the images shown, the first 30 then one in 30, when they differ
// from the last saved one, as frame-NNNN.png (NNNN being the flip, at most 400),
// and prints each on stderr with the session's report. With --press, cross is
// held 3 flips out of 10 (never options, which pauses a mission) to pass
// title screens and menus; the keyboard and controllers still work alongside.
// --serve <port> also serves the live page on 127.0.0.1 (MaxPS4MacProbeServer.swift).
final class MaxPS4MacProbe {
    static let shared: MaxPS4MacProbe? = (MaxPS4MacLaunch.frames
        ?? (MaxPS4MacLaunch.serve != nil ? MaxPS4Storage.documents.appendingPathComponent("Sonde/frames", isDirectory: true) : nil)).map {
        MaxPS4MacProbe(directory: $0, press: MaxPS4MacLaunch.press)
    }

    let directory: URL
    // Automatic presses: on with --press, off at the first press from the
    // live page (in a mission they paused the game with options), or by /press.
    private(set) var press: Bool
    // Main thread only.
    private(set) var flips: UInt64 = 0
    private var saved = 0
    private var busy = false
    private var queue: MTLCommandQueue?
    private var liveAt = -Double.infinity
    private var busySince = 0.0
    private var pageSeenShared = -Double.infinity
    private var pageSeen: Double { lock.lock(); defer { lock.unlock() }; return pageSeenShared }
    // The live page asked for something (server thread).
    func pageAsked() { lock.lock(); pageSeenShared = ProcessInfo.processInfo.systemUptime; lock.unlock() }
    private var dropped = 0
    private var droppedShared = 0
    // Mirrors MaxPS4GameAudio.muted for the server thread.
    var sound: Bool {
        if Thread.isMainThread { return !MaxPS4GameAudio.muted }
        return DispatchQueue.main.sync { !MaxPS4GameAudio.muted }
    }
    var droppedCaptures: Int { lock.lock(); defer { lock.unlock() }; return droppedShared }
    // Buttons and left stick held from the live page (main thread).
    private var manual: [(buttons: UInt32, until: Double)] = []
    private var manualStick: (lx: UInt8, ly: UInt8, until: Double)?
    func setPress(_ on: Bool) {
        guard press != on else { return }
        press = on
        Self.log("sonde Metal : appuis automatiques \(on ? "activés" : "arrêtés")")
        lock.lock(); pressShared = on; lock.unlock()
    }
    private var pressShared = false
    var pressing: Bool { lock.lock(); defer { lock.unlock() }; return pressShared }
    func hold(buttons: UInt32, lx: UInt8?, ly: UInt8?, seconds: Double) {
        setPress(false)
        let until = ProcessInfo.processInfo.systemUptime + seconds
        if buttons != 0 { manual.append((buttons, until)) }
        if lx != nil || ly != nil { manualStick = (lx ?? 128, ly ?? 128, until) }
    }
    // Shared with the server (lock).
    private let lock = NSLock()
    private var latest: (flip: UInt64, png: Data)?
    private var savedCount = 0
    private var lines: [String] = []
    private var report = ""
    private var fps = 0.0
    func snapshot() -> (latest: (flip: UInt64, png: Data)?, count: Int, lines: [String], report: String, fps: Double, flips: UInt64) {
        lock.lock(); defer { lock.unlock() }
        return (latest, savedCount, lines, report, fps, flipsShared)
    }
    private var flipsShared: UInt64 = 0
    // Whether the game session runs, and why it ended (shown by the page).
    private var sessionShared = 0, sessionFlipsBase: UInt64 = 0
    private var runningShared = true, endedShared = "", lastFlipShared = ProcessInfo.processInfo.systemUptime
    static let restart = Notification.Name("MaxPS4MacProbeRestart")
    func setRunning(_ running: Bool, reason: String) {
        lock.lock()
        runningShared = running
        if running { sessionShared += 1; sessionFlipsBase = flipsShared }
        endedShared = running ? "" : reason
        if running { lastFlipShared = ProcessInfo.processInfo.systemUptime }
        lock.unlock()
        Self.log(running ? "sonde Metal : session démarrée" : "sonde Metal : session arrêtée : \(reason)")
    }
    // Running, why it ended, and seconds since the last image.
    // Plus the session's number (1 for the first, +1 per restart) and its own flips.
    func health() -> (running: Bool, ended: String, idle: Double, session: Int, sessionFlips: UInt64) {
        lock.lock(); defer { lock.unlock() }
        return (runningShared, endedShared, ProcessInfo.processInfo.systemUptime - lastFlipShared,
                sessionShared, flipsShared - sessionFlipsBase)
    }
    func update(report: String? = nil, fps: Double? = nil) {
        lock.lock(); defer { lock.unlock() }
        if let report { self.report = report }
        if let fps { self.fps = fps }
    }
    // Writer queue only.
    private var last: Data?
    private let writer = DispatchQueue(label: "com.enermaxfr.maxps4.probe", qos: .utility)

    init(directory: URL, press: Bool) {
        self.directory = directory; self.press = press; self.pressShared = press
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        // Not Self.log: `shared` is still being initialized here.
        let line = "sonde Metal : images dans \(directory.path)\(press ? ", appuis automatiques" : "")"
        FileHandle.standardError.write(Data((line + "\n").utf8))
        keep(line)
    }

    static func log(_ line: String) {
        FileHandle.standardError.write(Data((line + "\n").utf8))
        shared?.keep(line)
    }
    private func keep(_ line: String) {
        lock.lock(); defer { lock.unlock() }
        lines.append(line)
        if lines.count > 40 { lines.removeFirst(lines.count - 40) }
    }

    // The pad state sent to the game, with the automatic presses.
    func pad(_ state: MaxPS4PadState) -> MaxPS4PadState {
        var state = state
        let now = ProcessInfo.processInfo.systemUptime
        manual.removeAll { $0.until <= now }
        for held in manual { state.buttons |= held.buttons }
        if let stick = manualStick, stick.until > now { state.lx = stick.lx; state.ly = stick.ly }
        guard press else { return state }
        if flips % 10 >= 7 {
            // Cross only: the Linux probe's options (one time in four) opened
            // the pause menu again and again once in a mission.
            state.buttons |= MaxPS4PadState.cross
        }
        return state
    }

    // Called on the main thread for each new game image shown.
    func presented(_ texture: MTLTexture, event: MTLSharedEvent?, value: UInt64) {
        let flip = flips
        flips += 1
        lock.lock(); flipsShared = flips; lastFlipShared = ProcessInfo.processInfo.systemUptime; lock.unlock()
        let now = ProcessInfo.processInfo.systemUptime
        let keep = (flip < 30 || flip % 30 == 0) && saved < 400
        // The live page shows the newest image, once a second at most.
        // Only while the page is open (asked within 5 s): encoding took a core.
        let live = MaxPS4MacProbeServer.shared != nil && now - liveAt >= 1 && now - pageSeen < 5
        // A capture that never completes (seen while the window was covered)
        // must not stop the next ones.
        if busy, now - busySince > 2 {
            busy = false
            dropped += 1
            if dropped == 1 { Self.log("sonde Metal : capture sans réponse depuis 2 s, abandonnée (compte dans /status)") }
            lock.lock(); droppedShared = dropped; lock.unlock()
        }
        guard keep || live, !busy else { return }
        if live { liveAt = now }
        busySince = now
        let width = texture.width, height = texture.height, row = width * 4
        let format = texture.pixelFormat
        guard [.bgra8Unorm, .bgra8Unorm_srgb, .rgba8Unorm, .rgba8Unorm_srgb].contains(format) else {
            if flip == 0 { Self.log("sonde Metal : format d'image \(format.rawValue) non enregistré") }
            return
        }
        if queue == nil { queue = texture.device.makeCommandQueue() }
        guard let queue, let buffer = texture.device.makeBuffer(length: row * height, options: .storageModeShared),
              let command = queue.makeCommandBuffer() else { return }
        if let event { command.encodeWaitForEvent(event, value: value) }
        guard let blit = command.makeBlitCommandEncoder() else { return }
        blit.copy(from: texture, sourceSlice: 0, sourceLevel: 0, sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0),
                  sourceSize: MTLSize(width: width, height: height, depth: 1), to: buffer, destinationOffset: 0,
                  destinationBytesPerRow: row, destinationBytesPerImage: row * height)
        blit.endEncoding()
        busy = true
        let bgra = format == .bgra8Unorm || format == .bgra8Unorm_srgb
        command.addCompletedHandler { [weak self] done in
            guard let self else { return }
            let pixels = done.status == .completed ? Data(bytes: buffer.contents(), count: row * height) : nil
            self.writer.async {
                let wrote = pixels.flatMap { self.write($0, flip: flip, width: width, height: height, bgra: bgra, keep: keep, live: live) }
                DispatchQueue.main.async {
                    self.busy = false
                    if wrote != nil { self.saved += 1 }
                }
            }
        }
        command.commit()
    }

    // Writer queue: saves the image unless it matches the last saved one,
    // and hands it to the live page.
    private func write(_ pixels: Data, flip: UInt64, width: Int, height: Int, bgra: Bool, keep: Bool, live: Bool) -> URL? {
        let info: CGBitmapInfo = bgra
            ? CGBitmapInfo(rawValue: CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.noneSkipFirst.rawValue)
            : CGBitmapInfo(rawValue: CGBitmapInfo.byteOrder32Big.rawValue | CGImageAlphaInfo.noneSkipLast.rawValue)
        guard let provider = CGDataProvider(data: pixels as CFData),
              let space = CGColorSpace(name: CGColorSpace.sRGB),
              let image = CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32,
                                  bytesPerRow: width * 4, space: space, bitmapInfo: info, provider: provider,
                                  decode: nil, shouldInterpolate: false, intent: .defaultIntent) else { return nil }
        if live {
            let data = NSMutableData()
            // JPEG: PNG's filters kept a core busy (png_write_find_filter).
            if let destination = CGImageDestinationCreateWithData(data, UTType.jpeg.identifier as CFString, 1, nil) {
                CGImageDestinationAddImage(destination, image, [kCGImageDestinationLossyCompressionQuality: 0.8] as CFDictionary)
                if CGImageDestinationFinalize(destination) {
                    lock.lock(); latest = (flip, data as Data); lock.unlock()
                }
            }
        }
        guard keep, pixels != last else { return nil }
        last = pixels
        let name = String(format: "frame-%04llu.png", flip)
        let url = directory.appendingPathComponent(name)
        var ok = false
        if let destination = CGImageDestinationCreateWithURL(url as CFURL, UTType.png.identifier as CFString, 1, nil) {
            CGImageDestinationAddImage(destination, image, nil)
            ok = CGImageDestinationFinalize(destination)
        }
        if ok {
            lock.lock(); savedCount += 1; let count = savedCount; lock.unlock()
            if count == 400 { Self.log("sonde Metal : 400 images enregistrées, les suivantes ne sont plus que sur la page en direct") }
        }
        Self.log("flip \(flip) : \(width)x\(height) Metal -> \(name)\(ok ? "" : " (échec)")")
        return ok ? url : nil
    }
}
