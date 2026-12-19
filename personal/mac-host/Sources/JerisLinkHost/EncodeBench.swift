import CoreMedia
import CoreVideo
import Foundation
import VideoToolbox

/// Bench: sits right in front of the encoder and times every frame captured
/// inside the measuring window: capture -> `encode` call (time spent in the
/// capture queue or the handoff), the `encode` call itself, and capture ->
/// frame out of the encoder. VideoToolbox returns frames in submit order (no
/// reordering), so the capture times are a FIFO.
final class EncoderProbe: FrameEncoder, @unchecked Sendable {
    private let inner: any FrameEncoder
    private let lock = NSLock()
    private var pendingCaptures: [UInt64] = []
    private var downstream: (@Sendable (Bool) -> Void)?
    private var windowStart = UInt64.max
    private var windowEnd = UInt64.max
    private var waitMS: [Double] = []
    private var callMS: [Double] = []
    private var outputMS: [Double] = []
    private var submitted = 0
    private var dropped = 0
    private(set) var tracksOutput = false

    init(inner: any FrameEncoder) {
        self.inner = inner
        tracksOutput = inner.setFrameDoneHandler { [weak self] delivered in self?.frameLeftEncoder(delivered) }
    }

    private func inWindow(_ captureNanos: UInt64) -> Bool {
        captureNanos >= windowStart && captureNanos < windowEnd
    }

    func startWindow(nowNs: UInt64) {
        lock.lock(); windowStart = nowNs; windowEnd = .max; lock.unlock()
    }

    func endWindow(nowNs: UInt64) {
        lock.lock(); windowEnd = nowNs; lock.unlock()
    }

    func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
        let entry = DispatchTime.now().uptimeNanoseconds
        lock.lock()
        let counted = inWindow(captureNanos)
        if counted {
            submitted += 1
            waitMS.append(CaptureClock.elapsedMS(since: captureNanos, now: entry))
        }
        if tracksOutput { pendingCaptures.append(captureNanos) }
        lock.unlock()
        inner.encode(pixelBuffer: pixelBuffer, presentationTimeStamp: presentationTimeStamp,
                     captureNanos: captureNanos)
        let exit = DispatchTime.now().uptimeNanoseconds
        if counted {
            lock.lock(); callMS.append(Double(exit &- entry) / 1_000_000.0); lock.unlock()
        }
    }

    private func frameLeftEncoder(_ delivered: Bool) {
        let now = DispatchTime.now().uptimeNanoseconds
        lock.lock()
        let capture = pendingCaptures.isEmpty ? 0 : pendingCaptures.removeFirst()
        if capture > 0, inWindow(capture) {
            if delivered { outputMS.append(CaptureClock.elapsedMS(since: capture, now: now)) } else { dropped += 1 }
        }
        let next = downstream
        lock.unlock()
        next?(delivered)
    }

    func setFrameDoneHandler(_ handler: @escaping @Sendable (Bool) -> Void) -> Bool {
        lock.lock(); downstream = handler; lock.unlock()
        return tracksOutput
    }

    func requestKeyframe() { inner.requestKeyframe() }
    func setRateTarget(bitrateBps: Int, idrCapFrames: Int) {
        inner.setRateTarget(bitrateBps: bitrateBps, idrCapFrames: idrCapFrames)
    }
    func noteAbrChange(_ change: AbrChange) { inner.noteAbrChange(change) }
    func statsLine() -> String { inner.statsLine() }
    func finish() { inner.finish() }

    struct Report {
        var submitted: Int
        var encoded: Int
        var dropped: Int
        var wait: [Double]
        var call: [Double]
        var output: [Double]
    }

    var report: Report {
        lock.lock(); defer { lock.unlock() }
        return Report(submitted: submitted, encoded: outputMS.count, dropped: dropped,
                      wait: waitMS.sorted(), call: callMS.sorted(), output: outputMS.sorted())
    }

    /// Same rank rule as LatencyHistogram, on exact samples.
    static func percentile(_ sorted: [Double], _ p: Double) -> Double {
        guard !sorted.isEmpty else { return 0 }
        let rank = max(1, Int((p * Double(sorted.count)).rounded(.up)))
        return sorted[min(sorted.count, rank) - 1]
    }
}

/// A frame on its way from the bench source to the capture queue.
private struct BenchFrame: @unchecked Sendable {
    let buffer: CVPixelBuffer
    let pts: CMTime
    let captureNanos: UInt64
}

/// Stands in for ScreenCaptureKit: a frame every 1/fps s from a pool of
/// `depth` IOSurface buffers (SCStreamConfiguration.queueDepth). When all
/// buffers are still in use (queued or inside the encoder) the frame is
/// skipped, as ScreenCaptureKit does. Frames go to `target.encode` on one
/// serial queue, like ScreenCaptureHost's sample handler queue.
private final class BenchSource: @unchecked Sendable {
    private let pool: CVPixelBufferPool
    private let depth: Int
    private let fps: Int32
    private let pictures: [CVPixelBuffer]
    private let target: any FrameEncoder
    private let timerQueue = DispatchQueue(label: "jerislink.bench.source", qos: .userInteractive)
    private let captureQueue = DispatchQueue(label: "jerislink.bench.capture", qos: .userInteractive)
    private var timer: DispatchSourceTimer?
    private var index: Int64 = 0
    private var counting = false
    private var ticks = 0
    private var skipped = 0

    init?(width: Int, height: Int, depth: Int, fps: Int32, pictures: [CVPixelBuffer], target: any FrameEncoder) {
        let pixelAttrs: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
            kCVPixelBufferWidthKey: width,
            kCVPixelBufferHeightKey: height,
            kCVPixelBufferIOSurfacePropertiesKey: [CFString: Any]() as CFDictionary,
        ]
        let poolAttrs: [CFString: Any] = [kCVPixelBufferPoolMinimumBufferCountKey: depth]
        var created: CVPixelBufferPool?
        guard CVPixelBufferPoolCreate(kCFAllocatorDefault, poolAttrs as CFDictionary,
                                      pixelAttrs as CFDictionary, &created) == kCVReturnSuccess,
              let created, !pictures.isEmpty
        else { return nil }
        self.pool = created
        self.depth = depth
        self.fps = fps
        self.pictures = pictures
        self.target = target
    }

    func start() {
        timerQueue.sync {
            let t = DispatchSource.makeTimerSource(flags: .strict, queue: timerQueue)
            t.schedule(deadline: .now(), repeating: .nanoseconds(Int(1_000_000_000 / Int64(max(1, fps)))),
                       leeway: .nanoseconds(0))
            t.setEventHandler { [weak self] in self?.tick() }
            t.resume()
            timer = t
        }
    }

    func startCounting() {
        timerQueue.sync { ticks = 0; skipped = 0; counting = true }
    }

    func counts() -> (ticks: Int, skipped: Int) {
        timerQueue.sync {
            counting = false
            return (ticks, skipped)
        }
    }

    /// Stops the frames, then waits until every delivered frame went into `encode`.
    func stop() {
        timerQueue.sync { timer?.cancel(); timer = nil }
        captureQueue.sync {}
    }

    private func tick() {
        let captureNanos = DispatchTime.now().uptimeNanoseconds
        if counting { ticks += 1 }
        var buffer: CVPixelBuffer?
        let aux = [kCVPixelBufferPoolAllocationThresholdKey: depth] as CFDictionary
        let status = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(kCFAllocatorDefault, pool, aux, &buffer)
        guard status == kCVReturnSuccess, let buffer else {
            if counting { skipped += 1 }
            return
        }
        Self.copy(pictures[Int(index % Int64(pictures.count))], into: buffer)
        index += 1
        let frame = BenchFrame(buffer: buffer, pts: CMTime(value: index, timescale: fps), captureNanos: captureNanos)
        captureQueue.async { [self] in
            target.encode(pixelBuffer: frame.buffer, presentationTimeStamp: frame.pts, captureNanos: frame.captureNanos)
        }
    }

    private static func copy(_ src: CVPixelBuffer, into dst: CVPixelBuffer) {
        CVPixelBufferLockBaseAddress(src, .readOnly)
        CVPixelBufferLockBaseAddress(dst, [])
        defer {
            CVPixelBufferUnlockBaseAddress(dst, [])
            CVPixelBufferUnlockBaseAddress(src, .readOnly)
        }
        for plane in 0..<min(CVPixelBufferGetPlaneCount(src), CVPixelBufferGetPlaneCount(dst)) {
            guard let s = CVPixelBufferGetBaseAddressOfPlane(src, plane),
                  let d = CVPixelBufferGetBaseAddressOfPlane(dst, plane) else { continue }
            let sBpr = CVPixelBufferGetBytesPerRowOfPlane(src, plane)
            let dBpr = CVPixelBufferGetBytesPerRowOfPlane(dst, plane)
            let rows = min(CVPixelBufferGetHeightOfPlane(src, plane), CVPixelBufferGetHeightOfPlane(dst, plane))
            if sBpr == dBpr {
                memcpy(d, s, sBpr * rows)
            } else {
                let n = min(sBpr, dBpr)
                for r in 0..<rows { memcpy(d.advanced(by: r * dBpr), s.advanced(by: r * sBpr), n) }
            }
        }
    }
}

/// `JerisLinkHost --encode-bench [seconds] [hardware|any]`: capture -> encoded
/// latency of the real VideoToolbox encoders, fed like ScreenCaptureKit at
/// 60 fps, for the capture handoff, queue depth, encoder speed setting and
/// encoded size. No screen capture, no network, no settings change.
/// `hardware` fails a case without a hardware encoder; `any` (default, for
/// CI runners) falls back to the software encoder and says so on each line.
enum EncodeBench {
    struct Case {
        let width: Int
        let height: Int
        let codec: VideoCodec
        let speed: Bool
        let handoff: CaptureHandoff
        let depth: Int
        /// LatestFrameEncoder maxInFlight (latest only).
        let inFlight: Int

        var plan: String { handoff == .latest ? "latest\(depth)x\(inFlight)" : "queue\(depth)" }
        var key: String { "\(width)x\(height) \(codec.rawValue) speed=\(speed ? "on" : "off")" }
    }

    static let fps: Int32 = 60
    static let bitrateBps = 18_000_000
    static let warmupSeconds = 0.5
    static let pictureCount = 8

    static func cases() -> [Case] {
        var out: [Case] = []
        for (w, h) in [(3840, 2160), (2560, 1440), (1920, 1080)] {
            // Production at 60 fps is queue depth 5 (VideoSettingsController).
            let plans: [(CaptureHandoff, Int, Int)] = w == 3840
                ? [(.queue, 5, 0), (.queue, 3, 0), (.queue, 2, 0), (.latest, 5, 1), (.latest, 5, 2)]
                : [(.queue, 5, 0), (.latest, 5, 1)]
            for codec in [VideoCodec.h264, .hevc] {
                for speed in [false, true] {
                    for (handoff, depth, inFlight) in plans {
                        out.append(Case(width: w, height: h, codec: codec, speed: speed, handoff: handoff,
                                        depth: depth, inFlight: inFlight))
                    }
                }
            }
        }
        return out
    }

    static func run(arguments: [String]) -> Int32 {
        let seconds: Double = arguments.first.flatMap { Double($0) }.map { max(1, min(60, $0)) } ?? 3
        let hardwareOnly = arguments.dropFirst().first == "hardware"
        print("encode-bench seconds=\(seconds) mode=\(hardwareOnly ? "hardware" : "any") fps=\(fps) bitrate_mbps=\(bitrateBps / 1_000_000) pictures=detail")
        var ran = 0
        var failed = 0
        var p50: [String: [String: Double]] = [:]
        var picturesFor: (w: Int, h: Int, pictures: [CVPixelBuffer])?
        for c in cases() {
            if picturesFor?.w != c.width || picturesFor?.h != c.height {
                picturesFor = nil
                guard let made = makePictures(width: c.width, height: c.height) else {
                    print("encode-bench FAIL \(c.width)x\(c.height): could not make test pictures")
                    failed += 1
                    continue
                }
                picturesFor = (c.width, c.height, made)
            }
            guard let pictures = picturesFor?.pictures else { continue }
            switch runOne(c, pictures: pictures, seconds: seconds, hardwareOnly: hardwareOnly) {
            case .ran(let line, let outP50):
                print(line)
                ran += 1
                p50[c.key, default: [:]][c.plan] = outP50
            case .skipped(let why):
                print("encode-bench \(hardwareOnly ? "FAIL" : "SKIP") size=\(c.width)x\(c.height) codec=\(c.codec.rawValue) speed=\(c.speed ? "on" : "off") plan=\(c.plan): \(why)")
                if hardwareOnly { failed += 1 }
            }
            fflush(stdout)
        }
        for key in p50.keys.sorted() {
            guard let row = p50[key] else { continue }
            let plans = ["queue5", "queue3", "queue2", "latest5x1", "latest5x2"].filter { row[$0] != nil }
            let fields = plans.map { "\($0)=\(String(format: "%.1f", row[$0]!))ms" }.joined(separator: " ")
            print("encode-bench summary \(key) cap_out_p50 \(fields)")
        }
        print("encode-bench done ran=\(ran) failed=\(failed)")
        return ran > 0 && failed == 0 ? 0 : 1
    }

    private enum Outcome {
        case ran(String, Double)
        case skipped(String)
    }

    private static func makeEncoder(_ c: Case, hardware: Bool) throws -> (any FrameEncoder, Bool?) {
        let url = URL(fileURLWithPath: "/dev/null")
        switch c.codec {
        case .h264:
            let e = try H264Encoder(width: Int32(c.width), height: Int32(c.height), fps: fps, bitrate: bitrateBps,
                                    keyframeInterval: 600, hardware: hardware, prioritizeSpeed: c.speed,
                                    outputURL: url)
            return (e, e.usingHardware)
        case .hevc:
            let e = try HEVCEncoder(width: Int32(c.width), height: Int32(c.height), fps: fps, bitrate: bitrateBps,
                                    keyframeInterval: 600, hardware: hardware, prioritizeSpeed: c.speed,
                                    outputURL: url)
            return (e, e.usingHardware)
        }
    }

    private static func runOne(_ c: Case, pictures: [CVPixelBuffer], seconds: Double, hardwareOnly: Bool) -> Outcome {
        let made: (any FrameEncoder, Bool?)
        if let hw = try? makeEncoder(c, hardware: true) {
            made = hw
        } else if hardwareOnly {
            return .skipped("no hardware encoder")
        } else {
            do { made = try makeEncoder(c, hardware: false) } catch { return .skipped("no encoder: \(error.localizedDescription)") }
        }
        let (encoder, usingHardware) = made
        let probe = EncoderProbe(inner: encoder)
        let latest = c.handoff == .latest ? LatestFrameEncoder(inner: probe, maxInFlight: c.inFlight) : nil
        let top: any FrameEncoder
        if let latest { top = latest } else { top = probe }
        guard let source = BenchSource(width: c.width, height: c.height, depth: c.depth, fps: fps,
                                       pictures: pictures, target: top) else {
            top.finish()
            return .skipped("could not make the capture buffer pool")
        }
        source.start()
        Thread.sleep(forTimeInterval: warmupSeconds)
        let before = latest?.counters
        let start = DispatchTime.now().uptimeNanoseconds
        probe.startWindow(nowNs: start)
        source.startCounting()
        Thread.sleep(forTimeInterval: seconds)
        let end = DispatchTime.now().uptimeNanoseconds
        probe.endWindow(nowNs: end)
        let counts = source.counts()
        let after = latest?.counters
        source.stop()
        top.finish()

        let r = probe.report
        let elapsed = Double(end &- start) / 1_000_000_000.0
        let superseded = (after?.superseded ?? 0) &- (before?.superseded ?? 0)
        let f = { (v: Double) in String(format: "%.1fms", v) }
        let pct = EncoderProbe.percentile
        let encoderName = usingHardware.map { $0 ? "hardware" : "software" } ?? "unknown"
        var line = "encode-bench size=\(c.width)x\(c.height) codec=\(c.codec.rawValue) encoder=\(encoderName)"
        line += " speed=\(c.speed ? "on" : "off") plan=\(c.plan) handoff=\(c.handoff.rawValue) depth=\(c.depth)"
        line += " seconds=\(String(format: "%.2f", elapsed)) source_frames=\(counts.ticks) skipped=\(counts.skipped)"
        line += " superseded=\(superseded) submitted=\(r.submitted) encoded=\(r.encoded) dropped=\(r.dropped)"
        line += " out_fps=\(String(format: "%.1f", elapsed > 0 ? Double(r.encoded) / elapsed : 0))"
        line += " wait_p50=\(f(pct(r.wait, 0.5))) wait_p95=\(f(pct(r.wait, 0.95)))"
        line += " call_p50=\(f(pct(r.call, 0.5))) call_p95=\(f(pct(r.call, 0.95)))"
        line += " cap_out_p50=\(f(pct(r.output, 0.5))) cap_out_p95=\(f(pct(r.output, 0.95))) cap_out_max=\(f(r.output.last ?? 0))"
        if let after { line += " output_timeouts=\(after.outputTimeouts) tracks_output=\(after.tracksOutput ? 1 : 0)" }
        guard probe.tracksOutput else { return .skipped("encoder does not report finished frames") }
        return .ran(line, pct(r.output, 0.5))
    }

    /// `pictureCount` frames of the self-test "detail" picture (text-like
    /// glyphs and a noise band), each moved a little, as IOSurface buffers.
    private static func makePictures(width: Int, height: Int) -> [CVPixelBuffer]? {
        var out: [CVPixelBuffer] = []
        let attrs: [CFString: Any] = [kCVPixelBufferIOSurfacePropertiesKey: [CFString: Any]() as CFDictionary]
        for k in 0..<pictureCount {
            var buffer: CVPixelBuffer?
            guard CVPixelBufferCreate(kCFAllocatorDefault, width, height,
                                      kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                      attrs as CFDictionary, &buffer) == kCVReturnSuccess,
                  let buffer, VideoDiagSelfTest.fill(buffer, pattern: .detail, frame: k)
            else { return nil }
            out.append(buffer)
        }
        return out
    }
}
