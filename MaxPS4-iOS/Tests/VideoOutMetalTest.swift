import Foundation
import Metal

@main struct VideoOutMetalTest {
    static func main() throws {
        let meter = MaxPS4PresentationMeter(now: 100)
        let token = meter.token()
        for k in 1...60 { meter.record(token: token, presentedAt: 100 + Double(k) / 60) }
        meter.record(token: token, presentedAt: 0)
        precondition(meter.sample(now: 100.5) == nil)
        let first = meter.sample(now: 101)!
        precondition(first.fps == 60 && abs(first.p95Milliseconds! - 1000 / 60) < 0.001)
        precondition(meter.sample(now: 102)!.fps == 0)
        meter.reset(now: 200)
        meter.record(token: token, presentedAt: 200.1)
        meter.record(token: meter.token(), presentedAt: 200.2)
        precondition(meter.sample(now: 201)!.fps == 1)
        print("PASS presentation meter counts only valid current-generation callbacks")

        var history = MaxPS4PresentationHistory()
        precondition(history.report(now: 100).contains("aucune mesure"))
        history.record(first, at: 101)
        let active = history.report(now: 101)
        precondition(active.contains("60.0 images/s · p95 16.67 ms") && !active.contains("fenêtre active"))
        history.record(MaxPS4PresentationMeter.Sample(fps: 0, p95Milliseconds: nil), at: 102)
        precondition(history.report(now: 102).contains("(dernière fenêtre active) : 60.0 images/s"))
        history.record(MaxPS4PresentationMeter.Sample(fps: 1, p95Milliseconds: nil), at: 103)
        let afterPause = history.report(now: 104)
        precondition(afterPause.contains("(dernière fenêtre) : 1.0 images/s · p95 n/d"))
        precondition(afterPause.contains("(dernière fenêtre active) : 60.0 images/s · p95 16.67 ms · mesure il y a 3.0 s"))
        history.record(MaxPS4PresentationMeter.Sample(fps: 30, p95Milliseconds: 33.33), at: 102)
        precondition(history.report(now: 104) == afterPause)
        history.record(MaxPS4PresentationMeter.Sample(fps: 45, p95Milliseconds: 25), at: 105)
        precondition(history.report(now: 105).contains("45.0 images/s · p95 25.00 ms"))
        history.record(MaxPS4PresentationMeter.Sample(fps: 0, p95Milliseconds: nil), at: 106)
        precondition(history.report(now: 106).contains("(dernière fenêtre active) : 45.0 images/s"))
        print("PASS session history retains active presentation across idle and ignores stale samples")

        let viewport = MaxPS4VideoOutMetal.viewport(width: 2, height: 1, output: CGSize(width: 4, height: 4))
        precondition(viewport.originX == 0 && viewport.originY == 1 && viewport.width == 4 && viewport.height == 2)
        let filled = MaxPS4VideoOutMetal.viewport(width: 2, height: 1, output: CGSize(width: 4, height: 4), fill: true)
        precondition(filled.originX == -2 && filled.originY == 0 && filled.width == 8 && filled.height == 4)
        let landscape = MaxPS4VideoOutMetal.viewport(width: 1, height: 2, output: CGSize(width: 4, height: 2), fill: true)
        precondition(landscape.originX == 0 && landscape.originY == -3 && landscape.width == 4 && landscape.height == 8)
        guard let device = MTLCreateSystemDefaultDevice() else {
            print("SKIP real VideoOut Metal readback: no Metal device; presentation gate and iPhone shader/typecheck remain required")
            return
        }
        let pipeline = try MaxPS4VideoOutMetal.make(device: device)
        let queue = device.makeCommandQueue()!
        // Two rows with one padding pixel per row. Distinct corners detect Y-flips
        // and channel swaps; padding must never leak into the displayed image.
        let rgba: [UInt8] = [200,32,64,255, 16,180,48,255, 255,0,255,255,
                            24,80,220,255, 210,160,96,255, 255,0,255,255]
        for format in [UInt32(0x80002200), UInt32(0x80000000)] {
          for (outputWidth, outputHeight, fill) in [(2, 2, false), (6, 2, true), (2, 6, true)] {
            var source = rgba
            if format == 0x80000000 {
                for i in stride(from: 0, to: source.count, by: 4) { source.swapAt(i, i + 2) }
            }
            let texture = try MaxPS4VideoOutMetal.texture(device: device, bytes: Data(source), width: 2, height: 2, pitch: 3, format: format)
            let descriptor = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm_srgb, width: outputWidth, height: outputHeight, mipmapped: false)
            descriptor.storageMode = .shared; descriptor.usage = .renderTarget
            let output = device.makeTexture(descriptor: descriptor)!
            let pass = MTLRenderPassDescriptor()
            pass.colorAttachments[0].texture = output; pass.colorAttachments[0].loadAction = .clear
            pass.colorAttachments[0].storeAction = .store
            let command = queue.makeCommandBuffer()!, encoder = command.makeRenderCommandEncoder(descriptor: pass)!
            MaxPS4VideoOutMetal.encode(encoder: encoder, pipeline: pipeline, texture: texture,
                output: CGSize(width: CGFloat(outputWidth), height: CGFloat(outputHeight)), fill: fill)
            encoder.endEncoding(); command.commit(); command.waitUntilCompleted()
            precondition(command.status == .completed && command.error == nil)
            var pixels = [UInt8](repeating: 0, count: outputWidth * outputHeight * 4)
            pixels.withUnsafeMutableBytes {
                output.getBytes($0.baseAddress!, bytesPerRow: outputWidth * 4,
                    from: MTLRegionMake2D(0, 0, outputWidth, outputHeight), mipmapLevel: 0)
            }
            for y in 0..<outputHeight { for x in 0..<outputWidth { for channel in 0..<4 {
                let sourceX = x * 2 / outputWidth, sourceY = y * 2 / outputHeight
                let input = (sourceY * 3 + sourceX) * 4 + (channel == 0 ? 2 : channel == 2 ? 0 : channel)
                let actual = pixels[(y * outputWidth + x) * 4 + channel]
                precondition(abs(Int(actual) - Int(rgba[input])) <= 1, "RGBA/BGRA, stride or orientation mismatch")
            } } }
          }
        }
        for (width, pitch, format, size) in [(0,3,UInt32(0x80002200),24), (2,1,0x80002200,24), (2,3,0,24), (2,3,0x80002200,23)] {
            do {
                _ = try MaxPS4VideoOutMetal.texture(device: device, bytes: Data(count: size), width: UInt32(width), height: 2, pitch: UInt32(pitch), format: format)
                preconditionFailure("Invalid frame accepted")
            } catch { }
        }
        print("PASS real offscreen Metal: linear RGBA/BGRA, row padding, sRGB, orientation and readback; no onscreen presentation claimed")
    }
}
