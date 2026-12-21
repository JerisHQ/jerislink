import CoreMedia
import CoreVideo
import Foundation

/// How a captured frame reaches the encoder.
///
/// `latest` (default): the callback parks the frame and returns at once; one
/// encode thread takes the newest parked frame. A frame that a newer one
/// replaces before it is encoded is released at once (counted as
/// superseded), so a frame waits at most for the encode in progress, whatever
/// the queue depth.
///
/// `queue` (the default before; `--capture-handoff queue`): the
/// ScreenCaptureKit callback calls `encode` itself. When one encode takes
/// longer than the frame interval (4K at 60 fps on some encoders), frames
/// wait in the capture queue until ScreenCaptureKit runs out of surfaces: the
/// wait is about (queueDepth - 1) encodes, before the encoder even starts.
enum CaptureHandoff: String {
    case queue
    case latest
}

/// The `latest` handoff around any encoder. With an encoder that reports
/// finished frames (`setFrameDoneHandler`), at most `maxInFlight` frames are
/// inside the encoder, so the backlog cannot move into VideoToolbox either.
/// If a frame is not reported within `outputTimeout` (an encoder that holds a
/// frame until the next one arrives), it stops waiting for reports for the
/// rest of the session and only waits for `encode` to return. From then on
/// frames can wait inside the encoder again, as with `queue`. That switch is
/// logged once (`capture.handoff=latest in_flight_limit=off`), and so is an
/// encoder that never reports finished frames.
final class LatestFrameEncoder: FrameEncoder, @unchecked Sendable {
    private struct Parked {
        let buffer: CVPixelBuffer
        let pts: CMTime
        let captureNanos: UInt64
        /// The submit tag handed on with it, passed on to the encoder.
        let tag: UInt64
    }

    private let inner: any FrameEncoder
    private let queue = DispatchQueue(label: "jerislink.encode-handoff", qos: .userInteractive)
    private let cond = NSCondition()
    private let maxInFlight: Int
    private let outputTimeout: TimeInterval
    private var tracksOutput = false
    private var parked: Parked?
    private var draining = false
    private var stopped = false
    private var inFlight = 0
    private var handedOff: UInt64 = 0
    private var superseded: UInt64 = 0
    private var outputTimeouts: UInt64 = 0
    private let log: (String) -> Void

    /// Writes one line to the host log (stdout) at once.
    static func printLine(_ line: String) {
        print(line)
        fflush(stdout)
    }

    /// `outputTimeout`: a frame the encoder never reports stops counting as in
    /// flight after this long, so a lost callback cannot stop the stream.
    /// `log` gets the one-time lines about the in-flight limit.
    init(inner: any FrameEncoder, maxInFlight: Int = 1, outputTimeout: TimeInterval = 0.25,
         log: @escaping (String) -> Void = LatestFrameEncoder.printLine) {
        self.inner = inner
        self.maxInFlight = max(1, maxInFlight)
        self.outputTimeout = outputTimeout
        self.log = log
        tracksOutput = inner.setFrameDoneHandler { [weak self] _ in self?.frameLeftEncoder() }
        if !tracksOutput {
            log("capture.handoff=latest in_flight_limit=off reason=encoder_reports_no_frames"
                + " (frames can wait inside the encoder, as with queue)")
        }
    }

    func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
        encode(pixelBuffer: pixelBuffer, presentationTimeStamp: presentationTimeStamp, captureNanos: captureNanos,
               submitTag: 0)
    }

    func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64, submitTag: UInt64) {
        cond.lock()
        guard !stopped else { cond.unlock(); return }
        if parked != nil { superseded &+= 1 }
        parked = Parked(buffer: pixelBuffer, pts: presentationTimeStamp, captureNanos: captureNanos, tag: submitTag)
        let schedule = !draining
        if schedule { draining = true }
        cond.broadcast()
        cond.unlock()
        if schedule { queue.async { [self] in drain() } }
    }

    /// Frames parked here reach `inner` later, or not at all when a newer
    /// one replaces them. Each goes on with the submit tag it was handed on
    /// with, and the encoder below reports it (on this handoff's encode
    /// thread); a frame replaced here never reaches it, so its tag is never
    /// reported.
    func setSubmitHandler(_ handler: @escaping @Sendable (EncoderSubmit) -> Void) -> Bool {
        inner.setSubmitHandler(handler)
    }

    private func frameLeftEncoder() {
        cond.lock()
        if inFlight > 0 { inFlight -= 1 }
        cond.broadcast()
        cond.unlock()
    }

    /// Runs on `queue` while frames are parked; returns when none is left.
    /// It waits for the encoder only while a frame is parked, so an idle
    /// screen (no new frames) never trips the output timeout.
    ///
    /// The parked frame is taken only once the encoder has room for it.
    /// While it waits, drain holds no frame: a parked frame that a newer one
    /// replaces is released at once, so its capture surface goes back to
    /// ScreenCaptureKit instead of staying in use until the wait ends.
    private func drain() {
        cond.lock()
        while !stopped, parked != nil {
            if tracksOutput && inFlight >= maxInFlight {
                let deadline = Date().addingTimeInterval(outputTimeout)
                var timedOut = false
                while tracksOutput && inFlight >= maxInFlight && !stopped {
                    if !cond.wait(until: deadline) && inFlight >= maxInFlight {
                        inFlight = 0
                        outputTimeouts &+= 1
                        tracksOutput = false
                        timedOut = true
                    }
                }
                if timedOut {
                    // Logged outside the lock; tracksOutput stays false, so
                    // this runs at most once per session.
                    let line = "capture.handoff=latest in_flight_limit=off reason=output_timeout"
                        + " timeout_ms=\(Int((outputTimeout * 1000).rounded())) handed_off=\(handedOff)"
                        + " (no frame report in time; for the rest of this session frames can wait"
                        + " inside the encoder, as with queue)"
                    cond.unlock()
                    log(line)
                    cond.lock()
                }
                continue // a newer frame may have been parked meanwhile
            }
            guard let frame = parked else { break }
            parked = nil
            if tracksOutput { inFlight += 1 }
            handedOff &+= 1
            cond.unlock()
            inner.encode(pixelBuffer: frame.buffer, presentationTimeStamp: frame.pts,
                         captureNanos: frame.captureNanos, submitTag: frame.tag)
            cond.lock()
        }
        draining = false
        cond.unlock()
    }

    func requestKeyframe() { inner.requestKeyframe() }

    func setRateTarget(bitrateBps: Int, idrCapFrames: Int) {
        inner.setRateTarget(bitrateBps: bitrateBps, idrCapFrames: idrCapFrames)
    }

    func noteAbrChange(_ change: AbrChange) { inner.noteAbrChange(change) }

    struct Counters {
        var handedOff: UInt64
        var superseded: UInt64
        var outputTimeouts: UInt64
        var tracksOutput: Bool
    }

    var counters: Counters {
        cond.lock(); defer { cond.unlock() }
        return Counters(handedOff: handedOff, superseded: superseded,
                        outputTimeouts: outputTimeouts, tracksOutput: tracksOutput)
    }

    var handoffFields: String {
        let c = counters
        return "handoff=latest handed_off=\(c.handedOff) superseded=\(c.superseded) output_timeouts=\(c.outputTimeouts)"
            + " tracks_output=\(c.tracksOutput ? 1 : 0)"
    }

    func statsLine() -> String { inner.statsLine() + " " + handoffFields }

    /// Drops a parked frame, waits for the encode in progress, then finishes
    /// the encoder. Frames that arrive later are ignored.
    func finish() {
        cond.lock()
        stopped = true
        parked = nil
        cond.broadcast()
        cond.unlock()
        queue.sync {}
        inner.finish()
    }
}

/// Discrete model of the two handoffs, used by the self-test. Frames arrive
/// every `periodMS`; ScreenCaptureKit has `depth` surfaces and skips a frame
/// when all are in use; `encode` blocks for `encodeMS` and keeps its surface
/// until it returns. Latency is capture -> encoded.
enum CaptureHandoffModel {
    struct Result {
        var p50: Double
        var p95: Double
        var encoded: Int
        /// Frames ScreenCaptureKit could not deliver (no free surface).
        var skipped: Int
        /// Frames replaced in the `latest` slot before they were encoded.
        var superseded: Int
    }

    static func run(_ handoff: CaptureHandoff, depth: Int, periodMS: Double, encodeMS: Double,
                    frames: Int, warmup: Int = 30) -> Result {
        var free = depth
        var fifo: [Double] = []
        var slot: Double?
        var current: (capture: Double, done: Double)?
        var encoderFreeAt = 0.0
        var latencies: [Double] = []
        var skipped = 0
        var superseded = 0

        func take() -> Double? {
            switch handoff {
            case .latest:
                defer { slot = nil }
                return slot
            case .queue:
                return fifo.isEmpty ? nil : fifo.removeFirst()
            }
        }
        func advance(to now: Double) {
            while true {
                if let c = current, c.done <= now {
                    latencies.append(c.done - c.capture)
                    free += 1
                    encoderFreeAt = c.done
                    current = nil
                }
                if current == nil, let next = take() {
                    current = (capture: next, done: max(encoderFreeAt, next) + encodeMS)
                    continue
                }
                return
            }
        }

        for k in 0..<frames {
            let t = Double(k) * periodMS
            advance(to: t)
            guard free > 0 else { skipped += 1; continue }
            free -= 1
            switch handoff {
            case .latest:
                if slot != nil { superseded += 1; free += 1 }
                slot = t
            case .queue:
                fifo.append(t)
            }
            advance(to: t)
        }
        advance(to: .infinity)
        let measured = Array(latencies.dropFirst(min(warmup, latencies.count))).sorted()
        func pct(_ p: Double) -> Double {
            guard !measured.isEmpty else { return 0 }
            let rank = max(1, Int((p * Double(measured.count)).rounded(.up)))
            return measured[rank - 1]
        }
        return Result(p50: pct(0.50), p95: pct(0.95), encoded: latencies.count,
                      skipped: skipped, superseded: superseded)
    }
}
