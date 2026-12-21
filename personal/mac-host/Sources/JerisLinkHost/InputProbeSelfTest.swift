import CoreMedia
import CoreVideo
import Foundation

/// `JerisLinkHost --self-test` part for `--input-probe` / `--input-capture`:
/// the capture gate rule, the input-to-frame matcher and InputProbeEncoder
/// with a fake encoder. No screen capture, no VideoToolbox. The control
/// side (MRI1 send timing, which events stamp) is in ControlServiceSelfTest.
enum InputProbeSelfTest {
    static func run() -> Int32 {
        var failures = 0
        func expect(_ ok: Bool, _ name: String) {
            print("\(ok ? "PASS" : "FAIL") \(name)")
            if !ok { failures += 1 }
        }
        ruleChecks(expect)
        matcherChecks(expect)
        encoderChecks(expect)
        return failures == 0 ? 0 : 1
    }

    private static let ms: UInt64 = 1_000_000

    // MARK: - CaptureGateRule

    private static func ruleChecks(_ expect: (Bool, String) -> Void) {
        let rule = CaptureGateRule(fps: 60)
        expect(rule.intervalNs == 16_666_666, "input gate: 60 fps interval is 16.67 ms")
        expect(rule.admits(gapNs: UInt64.max, inputPending: false), "input gate: the first frame passes")
        expect(rule.admits(gapNs: 15 * ms, inputPending: false), "input gate: a frame 15 ms after the last passes (steady rate with jitter)")
        expect(!rule.admits(gapNs: 8 * ms, inputPending: false), "input gate: a frame 8 ms after the last waits without input")
        expect(rule.admits(gapNs: 8 * ms, inputPending: true), "input gate: a frame 8 ms after the last passes with an input waiting")
        expect(!rule.admits(gapNs: 5 * ms, inputPending: true), "input gate: a frame 5 ms after the last waits even with input (rate stays under 2x fps)")
    }

    // MARK: - InputFrameMatcher

    private static func matcherChecks(_ expect: (Bool, String) -> Void) {
        let now: UInt64 = 10_000 * ms
        var m = InputFrameMatcher()
        let first = now - 1 * ms
        expect(m.noteInput(first, nowNs: now), "input match: a fresh stamp starts a wait")
        expect(!m.noteInput(first + 1 * ms, nowNs: now) && m.pendingNs == first,
               "input match: a newer stamp while one waits keeps the first input")
        expect(!m.noteInput(first, nowNs: now), "input match: a stamp already seen starts nothing")
        expect(!m.pending(at: first - 1) && m.pending(at: first + 2 * ms),
               "input match: only a frame captured after the input can answer it")
        expect(m.frameSubmitted(captureNs: first - 1) == nil, "input match: an earlier frame does not answer")
        expect(m.frameSubmitted(captureNs: first + 2 * ms) == first && m.pendingNs == 0,
               "input match: the first later frame answers and ends the wait")

        var stale = InputFrameMatcher()
        expect(!stale.noteInput(now - 600 * ms, nowNs: now) && stale.pendingNs == 0,
               "input match: a stamp older than 500 ms (from before this process) starts nothing")

        var expiring = InputFrameMatcher()
        _ = expiring.noteInput(now, nowNs: now)
        expect(!expiring.expire(nowNs: now + 400 * ms), "input match: a wait under 500 ms does not expire")
        expect(expiring.expire(nowNs: now + 600 * ms) && expiring.pendingNs == 0,
               "input match: a wait over 500 ms expires (no frame changed)")
        expect(!expiring.noteInput(now - 1, nowNs: now + 600 * ms), "input match: an older stamp starts nothing")
    }

    // MARK: - InputProbeEncoder

    private final class FakeEncoder: FrameEncoder, @unchecked Sendable {
        private let lock = NSLock()
        private var captures: [UInt64] = []
        private var finished = false

        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
            lock.lock(); captures.append(captureNanos); lock.unlock()
        }

        var encoded: [UInt64] { lock.lock(); defer { lock.unlock() }; return captures }
        var isFinished: Bool { lock.lock(); defer { lock.unlock() }; return finished }
        func finish() { lock.lock(); finished = true; lock.unlock() }
        func statsLine() -> String { "fake" }
    }

    /// The next stamp the encoder reads (once), like InputSignal.Reader.latest.
    private final class StampBox: @unchecked Sendable {
        private let lock = NSLock()
        private var next: UInt64?
        func set(_ ns: UInt64) { lock.lock(); next = ns; lock.unlock() }
        func take() -> UInt64? { lock.lock(); defer { lock.unlock() }; let v = next; next = nil; return v }
    }

    private static func waitUntil(_ cond: () -> Bool, seconds: Double = 2) -> Bool {
        let deadline = Date().addingTimeInterval(seconds)
        while Date() < deadline {
            if cond() { return true }
            usleep(1_000)
        }
        return cond()
    }

    private static func encoderChecks(_ expect: (Bool, String) -> Void) {
        var created: CVPixelBuffer?
        CVPixelBufferCreate(kCFAllocatorDefault, 16, 16, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, nil, &created)
        guard let buffer = created else {
            expect(false, "input encoder: test pixel buffer")
            return
        }
        func send(_ e: any FrameEncoder, _ captureNs: UInt64) {
            e.encode(pixelBuffer: buffer, presentationTimeStamp: CMTime(value: Int64(captureNs / ms), timescale: 1000),
                     captureNanos: captureNs)
        }
        // Capture times start 300 ms ahead of the clock, so every hold's slot
        // timer fires well after the test has sent the frames that race it.
        func base() -> UInt64 { DispatchTime.now().uptimeNanoseconds + 300 * ms }
        func pastSlot(_ t: UInt64) -> Bool { waitUntil({ DispatchTime.now().uptimeNanoseconds > t }, seconds: 2) }

        // Probe only: every frame goes straight through.
        do {
            let fake = FakeEncoder()
            let stats = InputProbeStats(gate: false, signal: true)
            let e = InputProbeEncoder(inner: fake, stats: stats, signal: nil, rule: nil)
            let t = base()
            for i in 0..<3 { send(e, t + UInt64(i) * 3 * ms) }
            expect(fake.encoded == [t, t + 3 * ms, t + 6 * ms], "input encoder: probe only passes every frame at once")
            let line = stats.fields()
            expect(line.contains("input_probe=1 input_capture=0 input_signal=1") && line.contains("gate_held=0"),
                   "input encoder: probe fields name the mode")
            e.finish()
            expect(fake.isFinished, "input encoder: finish reaches the encoder")
        }

        // Gate: a frame before the next slot is held; a newer one replaces it;
        // the held frame goes out at the slot.
        do {
            let fake = FakeEncoder()
            let stats = InputProbeStats(gate: true, signal: true)
            let rule = CaptureGateRule(fps: 60)
            let e = InputProbeEncoder(inner: fake, stats: stats, signal: nil, rule: rule)
            let t = base()
            send(e, t)
            send(e, t + 3 * ms)
            send(e, t + 9 * ms)
            expect(fake.encoded == [t], "input encoder: frames before the next slot are held")
            expect(waitUntil({ fake.encoded.count >= 2 }), "input encoder: the held frame goes out at the slot")
            expect(fake.encoded == [t, t + 9 * ms], "input encoder: the newest held frame is the one sent")
            let line = stats.fields()
            expect(line.contains("gate_held=2") && line.contains("gate_flushed=1") && line.contains("gate_superseded=1"),
                   "input encoder: held, flushed and superseded are counted (\(line))")
            e.finish()
        }

        // A frame at the steady rate replaces a held one; the old slot timer
        // then sends nothing.
        do {
            let fake = FakeEncoder()
            let stats = InputProbeStats(gate: true, signal: true)
            let e = InputProbeEncoder(inner: fake, stats: stats, signal: nil, rule: CaptureGateRule(fps: 60))
            let t = base()
            send(e, t)
            send(e, t + 5 * ms)
            send(e, t + 15 * ms)
            expect(fake.encoded == [t, t + 15 * ms], "input encoder: a frame at the steady rate passes and replaces the held one")
            _ = pastSlot(t + 40 * ms)
            usleep(5_000)
            expect(fake.encoded == [t, t + 15 * ms], "input encoder: the replaced frame is never sent")
            e.finish()
        }

        // Input: the first frame after an input passes early, and its time
        // from the input is recorded. finish() drops a held frame.
        do {
            let fake = FakeEncoder()
            let stats = InputProbeStats(gate: true, signal: true)
            let stamps = StampBox()
            let e = InputProbeEncoder(inner: fake, stats: stats, signal: { @Sendable in stamps.take() },
                                      rule: CaptureGateRule(fps: 60))
            let t = base()
            send(e, t)
            stamps.set(t + 2 * ms)
            send(e, t + 1 * ms)
            send(e, t + 8 * ms)
            expect(fake.encoded == [t, t + 8 * ms],
                   "input encoder: a frame captured before the input waits, the first one after it passes early")
            let line = stats.fields()
            expect(line.contains("inputs=1 ") && line.contains("in_n=1 ") && line.contains("in_cap_p50=6.0ms"),
                   "input encoder: input-to-capture time is recorded (\(line))")
            expect(stats.fields().contains("in_n=0 in_all_n=1"), "input encoder: the window restarts, the session total stays")
            send(e, t + 10 * ms)
            e.finish()
            _ = pastSlot(t + 40 * ms)
            usleep(5_000)
            expect(fake.encoded == [t, t + 8 * ms] && fake.isFinished, "input encoder: finish drops the held frame")
            send(e, t + 50 * ms)
            expect(fake.encoded.count == 2, "input encoder: nothing is encoded after finish")
        }

        // Probe only with input: the input is matched without changing which
        // frames go out.
        do {
            let fake = FakeEncoder()
            let stats = InputProbeStats(gate: false, signal: true)
            let stamps = StampBox()
            let e = InputProbeEncoder(inner: fake, stats: stats, signal: { @Sendable in stamps.take() }, rule: nil)
            let t = base()
            stamps.set(t + 4 * ms)
            send(e, t)
            send(e, t + 5 * ms)
            send(e, t + 6 * ms)
            let line = stats.fields()
            expect(fake.encoded.count == 3 && line.contains("in_n=1 ") && line.contains("in_cap_p50=1.0ms"),
                   "input encoder: probe only pairs the input with the first frame after it (\(line))")
            e.finish()
        }
    }
}
