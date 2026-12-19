import CoreMedia
import CoreVideo
import Foundation
import VideoToolbox

/// Bench: sits right in front of the encoder and times every frame captured
/// inside the measuring window: capture -> `encode` call (time spent in the
/// capture queue or the handoff), the `encode` call itself, and capture ->
/// frame out of the encoder. Each report names its frame (its capture
/// time), so a frame that fails inside `encode` while an earlier one is
/// still in VideoToolbox is counted against itself, not the earlier one.
final class EncoderProbe: FrameEncoder, @unchecked Sendable {
    private let inner: any FrameEncoder
    private let lock = NSLock()
    /// Capture time -> frames with that capture time inside the encoder.
    private var pendingCaptures: [UInt64: Int] = [:]
    /// Reports that named no frame inside the encoder (a bug: never paired).
    private var unmatched = 0
    private var downstream: (@Sendable (EncoderFrameDone) -> Void)?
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
        tracksOutput = inner.setFrameDoneHandler { [weak self] done in self?.frameLeftEncoder(done) }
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
        if tracksOutput { pendingCaptures[captureNanos, default: 0] += 1 }
        lock.unlock()
        inner.encode(pixelBuffer: pixelBuffer, presentationTimeStamp: presentationTimeStamp,
                     captureNanos: captureNanos)
        let exit = DispatchTime.now().uptimeNanoseconds
        if counted {
            lock.lock(); callMS.append(Double(exit &- entry) / 1_000_000.0); lock.unlock()
        }
    }

    private func frameLeftEncoder(_ done: EncoderFrameDone) {
        let now = DispatchTime.now().uptimeNanoseconds
        let capture = done.captureNanos
        lock.lock()
        if let n = pendingCaptures[capture] {
            if n > 1 { pendingCaptures[capture] = n - 1 } else { pendingCaptures.removeValue(forKey: capture) }
            if inWindow(capture) {
                if done.delivered { outputMS.append(CaptureClock.elapsedMS(since: capture, now: now)) } else { dropped += 1 }
            }
        } else {
            unmatched += 1
        }
        let next = downstream
        lock.unlock()
        next?(done)
    }

    func setFrameDoneHandler(_ handler: @escaping @Sendable (EncoderFrameDone) -> Void) -> Bool {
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
        var unmatched: Int
        var wait: [Double]
        var call: [Double]
        var output: [Double]
    }

    var report: Report {
        lock.lock(); defer { lock.unlock() }
        return Report(submitted: submitted, encoded: outputMS.count, dropped: dropped, unmatched: unmatched,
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
/// Exits 1 when any case could not run or measured no frame, or when a
/// size/codec/speed lacks either the queue5 or the latest5x1 sample.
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
            case .failed(let why, let line):
                if let line { print(line) }
                print("encode-bench FAIL size=\(c.width)x\(c.height) codec=\(c.codec.rawValue) speed=\(c.speed ? "on" : "off") plan=\(c.plan): \(why)")
                failed += 1
            }
            fflush(stdout)
        }
        for key in p50.keys.sorted() {
            guard let row = p50[key] else { continue }
            let plans = ["queue5", "queue3", "queue2", "latest5x1", "latest5x2"].filter { row[$0] != nil }
            let fields = plans.map { "\($0)=\(String(format: "%.1f", row[$0]!))ms" }.joined(separator: " ")
            print("encode-bench summary \(key) cap_out_p50 \(fields)")
        }
        let missing = missingComparisons(p50, cases: cases())
        for m in missing { print("encode-bench FAIL compare \(m)") }
        print("encode-bench done ran=\(ran) failed=\(failed) compare_missing=\(missing.count)")
        return exitCode(ran: ran, failed: failed, missingComparisons: missing.count)
    }

    /// The bench passes only when every case measured something and every
    /// size/codec/speed has both production queue depth 5 and latest.
    static func exitCode(ran: Int, failed: Int, missingComparisons: Int) -> Int32 {
        ran > 0 && failed == 0 && missingComparisons == 0 ? 0 : 1
    }

    /// Why a case that ran is not a measurement, or nil when it is one.
    static func caseProblem(_ r: EncoderProbe.Report) -> String? {
        if r.submitted == 0 { return "no frame was submitted in the window" }
        if r.encoded == 0 { return "no frame came out of the encoder in the window" }
        if r.unmatched > 0 { return "\(r.unmatched) encoder reports named no frame inside the encoder" }
        return nil
    }

    /// Size/codec/speed keys of `cases` without a sample for queue5 or
    /// latest5x1, the pair the bench compares.
    static func missingComparisons(_ p50: [String: [String: Double]], cases: [Case]) -> [String] {
        Set(cases.map(\.key)).sorted().compactMap { key in
            let row = p50[key] ?? [:]
            let lacking = ["queue5", "latest5x1"].filter { row[$0] == nil }
            return lacking.isEmpty ? nil : "\(key): no sample for \(lacking.joined(separator: ", "))"
        }
    }

    private enum Outcome {
        case ran(String, Double)
        /// Why, and the measurement line when the case ran.
        case failed(String, String?)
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
            return .failed("no hardware encoder", nil)
        } else {
            do { made = try makeEncoder(c, hardware: false) } catch {
                return .failed("no encoder: \(error.localizedDescription)", nil)
            }
        }
        let (encoder, usingHardware) = made
        if hardwareOnly && usingHardware == false {
            encoder.finish()
            return .failed("VideoToolbox reports a software encoder", nil)
        }
        let probe = EncoderProbe(inner: encoder)
        guard probe.tracksOutput else {
            probe.finish()
            return .failed("encoder does not report finished frames", nil)
        }
        let latest = c.handoff == .latest ? LatestFrameEncoder(inner: probe, maxInFlight: c.inFlight) : nil
        let top: any FrameEncoder
        if let latest { top = latest } else { top = probe }
        guard let source = BenchSource(width: c.width, height: c.height, depth: c.depth, fps: fps,
                                       pictures: pictures, target: top) else {
            top.finish()
            return .failed("could not make the capture buffer pool", nil)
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
        line += " superseded=\(superseded) submitted=\(r.submitted) encoded=\(r.encoded) dropped=\(r.dropped) unmatched=\(r.unmatched)"
        line += " out_fps=\(String(format: "%.1f", elapsed > 0 ? Double(r.encoded) / elapsed : 0))"
        line += " wait_p50=\(f(pct(r.wait, 0.5))) wait_p95=\(f(pct(r.wait, 0.95)))"
        line += " call_p50=\(f(pct(r.call, 0.5))) call_p95=\(f(pct(r.call, 0.95)))"
        line += " cap_out_p50=\(f(pct(r.output, 0.5))) cap_out_p95=\(f(pct(r.output, 0.95))) cap_out_max=\(f(r.output.last ?? 0))"
        if let after { line += " output_timeouts=\(after.outputTimeouts) tracks_output=\(after.tracksOutput ? 1 : 0)" }
        if let why = caseProblem(r) { return .failed(why, line) }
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
