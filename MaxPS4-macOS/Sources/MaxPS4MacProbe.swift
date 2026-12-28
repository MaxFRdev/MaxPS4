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
// held 3 flips out of 10 (and options one time in four) to pass title screens
// and menus; the keyboard and controllers still work alongside.
final class MaxPS4MacProbe {
    static let shared: MaxPS4MacProbe? = MaxPS4MacLaunch.frames.map {
        MaxPS4MacProbe(directory: $0, press: MaxPS4MacLaunch.press)
    }

    let directory: URL
    let press: Bool
    // Main thread only.
    private(set) var flips: UInt64 = 0
    private var saved = 0
    private var busy = false
    private var queue: MTLCommandQueue?
    // Writer queue only.
    private var last: Data?
    private let writer = DispatchQueue(label: "com.enermaxfr.maxps4.probe", qos: .utility)

    init(directory: URL, press: Bool) {
        self.directory = directory; self.press = press
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        Self.log("sonde Metal : images dans \(directory.path)\(press ? ", appuis automatiques" : "")")
    }

    static func log(_ line: String) {
        FileHandle.standardError.write(Data((line + "\n").utf8))
    }

    // The pad state sent to the game, with the automatic presses.
    func pad(_ state: MaxPS4PadState) -> MaxPS4PadState {
        guard press else { return state }
        var state = state
        if flips % 10 < 3 {
            state.buttons |= MaxPS4PadState.cross
            if (flips / 10) % 4 == 3 { state.buttons |= MaxPS4PadState.options }
        }
        return state
    }

    // Called on the main thread for each new game image shown.
    func presented(_ texture: MTLTexture, event: MTLSharedEvent?, value: UInt64) {
        let flip = flips
        flips += 1
        guard flip < 30 || flip % 30 == 0, saved < 400, !busy else { return }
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
                let wrote = pixels.flatMap { self.write($0, flip: flip, width: width, height: height, bgra: bgra) }
                DispatchQueue.main.async {
                    self.busy = false
                    if wrote != nil { self.saved += 1 }
                }
            }
        }
        command.commit()
    }

    // Writer queue: saves the image unless it matches the last saved one.
    private func write(_ pixels: Data, flip: UInt64, width: Int, height: Int, bgra: Bool) -> URL? {
        guard pixels != last else { return nil }
        last = pixels
        let name = String(format: "frame-%04llu.png", flip)
        let url = directory.appendingPathComponent(name)
        let info: CGBitmapInfo = bgra
            ? CGBitmapInfo(rawValue: CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.noneSkipFirst.rawValue)
            : CGBitmapInfo(rawValue: CGBitmapInfo.byteOrder32Big.rawValue | CGImageAlphaInfo.noneSkipLast.rawValue)
        var ok = false
        if let provider = CGDataProvider(data: pixels as CFData),
           let space = CGColorSpace(name: CGColorSpace.sRGB),
           let image = CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32,
                               bytesPerRow: width * 4, space: space, bitmapInfo: info, provider: provider,
                               decode: nil, shouldInterpolate: false, intent: .defaultIntent),
           let destination = CGImageDestinationCreateWithURL(url as CFURL, UTType.png.identifier as CFString, 1, nil) {
            CGImageDestinationAddImage(destination, image, nil)
            ok = CGImageDestinationFinalize(destination)
        }
        Self.log("flip \(flip) : \(width)x\(height) Metal -> \(name)\(ok ? "" : " (échec)")")
        return ok ? url : nil
    }
}
