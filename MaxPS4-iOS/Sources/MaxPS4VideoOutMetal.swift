import Foundation
import Metal

// CPU-owned linear frame upload; no PS4 shader or tiled-surface decoding.
enum MaxPS4VideoOutMetal {
    static let shader = """
    #include <metal_stdlib>
    using namespace metal;
    struct VideoVertex { float4 position [[position]]; float2 uv; };
    vertex VideoVertex videoVertex(uint id [[vertex_id]]) {
        const float2 p[] = {float2(-1,-1), float2(3,-1), float2(-1,3)};
        const float2 uv[] = {float2(0,1), float2(2,1), float2(0,-1)};
        return {float4(p[id], 0, 1), uv[id]};
    }
    fragment float4 videoFragment(VideoVertex v [[stage_in]], texture2d<float> image [[texture(0)]]) {
        constexpr sampler s(filter::nearest, address::clamp_to_edge);
        return image.sample(s, v.uv);
    }
    """

    static func make(device: MTLDevice) throws -> MTLRenderPipelineState {
        let library = try device.makeLibrary(source: shader, options: nil)
        let descriptor = MTLRenderPipelineDescriptor()
        descriptor.vertexFunction = library.makeFunction(name: "videoVertex")
        descriptor.fragmentFunction = library.makeFunction(name: "videoFragment")
        descriptor.colorAttachments[0].pixelFormat = .bgra8Unorm_srgb
        return try device.makeRenderPipelineState(descriptor: descriptor)
    }

    static func texture(device: MTLDevice, bytes: Data, width: UInt32, height: UInt32,
                        pitch: UInt32, format: UInt32) throws -> MTLTexture {
        guard width > 0, width <= 1920, height > 0, height <= 1080,
              pitch >= width, pitch <= 2048,
              bytes.count == Int(pitch) * Int(height) * 4,
              format == 0x80002200 || format == 0x80000000 else {
            throw NSError(domain: "MaxPS4.VideoOut", code: -22)
        }
        let descriptor = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: format == 0x80002200 ? .rgba8Unorm_srgb : .bgra8Unorm_srgb,
            width: Int(width), height: Int(height), mipmapped: false)
        descriptor.storageMode = .shared
        descriptor.usage = .shaderRead
        guard let texture = device.makeTexture(descriptor: descriptor) else {
            throw NSError(domain: "MaxPS4.VideoOut", code: -12)
        }
        bytes.withUnsafeBytes {
            texture.replace(region: MTLRegionMake2D(0, 0, Int(width), Int(height)), mipmapLevel: 0,
                            withBytes: $0.baseAddress!, bytesPerRow: Int(pitch) * 4)
        }
        return texture
    }

    static func viewport(width: Int, height: Int, output: CGSize, fill: Bool = false, stretch: Bool = false) -> MTLViewport {
        if stretch {
            return MTLViewport(originX: 0, originY: 0, width: Double(output.width), height: Double(output.height), znear: 0, zfar: 1)
        }
        let x = output.width / CGFloat(max(width, 1)), y = output.height / CGFloat(max(height, 1))
        let scale = fill ? max(x, y) : min(x, y)
        let w = CGFloat(width) * scale, h = CGFloat(height) * scale
        return MTLViewport(originX: Double((output.width - w) / 2), originY: Double((output.height - h) / 2),
                           width: Double(w), height: Double(h), znear: 0, zfar: 1)
    }

    static func encode(encoder: MTLRenderCommandEncoder, pipeline: MTLRenderPipelineState,
                       texture: MTLTexture, output: CGSize, fill: Bool = false, stretch: Bool = false) {
        encoder.setRenderPipelineState(pipeline)
        encoder.setViewport(viewport(width: texture.width, height: texture.height, output: output, fill: fill, stretch: stretch))
        encoder.setFragmentTexture(texture, index: 0)
        encoder.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
    }
}

// Measures actual new drawable presentations, not copies or redraws.
// Metal callbacks may run off the main thread; all mutable state is locked.
final class MaxPS4PresentationMeter: @unchecked Sendable {
    struct Sample {
        let fps: Double
        let p95Milliseconds: Double?
    }
    private let lock = NSLock()
    private var generation: UInt64 = 0
    private var started: TimeInterval
    private var count = 0
    private var previous: TimeInterval?
    private var intervals: [Double] = []
    init(now: TimeInterval) {
        started = now
        intervals.reserveCapacity(240)
    }
    func reset(now: TimeInterval) {
        lock.lock(); defer { lock.unlock() }
        generation &+= 1
        started = now; count = 0; previous = nil
        intervals.removeAll(keepingCapacity: true)
    }
    func token() -> UInt64 {
        lock.lock(); defer { lock.unlock() }
        return generation
    }
    func record(token: UInt64, presentedAt: TimeInterval) {
        lock.lock(); defer { lock.unlock() }
        guard token == generation, presentedAt.isFinite, presentedAt > 0 else { return }
        count += 1
        if let previous, presentedAt > previous, intervals.count < 240 {
            intervals.append((presentedAt - previous) * 1000)
        }
        if previous == nil || presentedAt > previous! { previous = presentedAt }
    }
    func sample(now: TimeInterval) -> Sample? {
        lock.lock(); defer { lock.unlock() }
        let span = now - started
        guard span >= 1 else { return nil }
        let sorted = intervals.sorted()
        let p95 = sorted.isEmpty ? nil : sorted[Int(ceil(Double(sorted.count - 1) * 0.95))]
        let sample = Sample(fps: Double(count) / span, p95Milliseconds: p95)
        started = now; count = 0
        intervals.removeAll(keepingCapacity: true)
        return sample
    }
}

// Owned by the session, not the view: pausing/recreating the view or emitting
// a zero-FPS window must not erase the last measurable gameplay window.
struct MaxPS4PresentationHistory {
    private struct Window {
        let sample: MaxPS4PresentationMeter.Sample
        let time: TimeInterval
    }
    private var latest: Window?
    private var lastActive: Window?

    mutating func record(_ sample: MaxPS4PresentationMeter.Sample, at time: TimeInterval) {
        guard time.isFinite, latest.map({ time >= $0.time }) ?? true else { return }
        let window = Window(sample: sample, time: time)
        latest = window
        if sample.fps > 0, sample.p95Milliseconds != nil {
            lastActive = window
        }
    }

    func report(now: TimeInterval) -> String {
        guard let latest else { return "Présentation Metal réelle : aucune mesure disponible\n" }
        var text = line("Présentation Metal réelle (dernière fenêtre)", latest, now: now)
        if let lastActive, latest.time != lastActive.time {
            text += line("Présentation Metal réelle (dernière fenêtre active)", lastActive, now: now)
        }
        return text
    }

    private func line(_ label: String, _ window: Window, now: TimeInterval) -> String {
        let p95 = window.sample.p95Milliseconds.map { String(format: "%.2f ms", $0) } ?? "n/d"
        let age = max(0, now - window.time)
        return label + String(format: " : %.1f images/s · p95 %@ · mesure il y a %.1f s\n",
                              window.sample.fps, p95, age)
    }
}
