import CoreMedia
import CoreVideo
import Foundation

/// `JerisLinkHost --self-test` part for the capture handoff: the queue model
/// (why queue depth 5 adds about four encodes of latency once an encode is
/// slower than the frame interval) and LatestFrameEncoder with fake encoders.
/// No screen capture, no VideoToolbox.
enum CaptureHandoffSelfTest {
    static func run() -> Int32 {
        var failures = 0
        func expect(_ ok: Bool, _ name: String) {
            print("\(ok ? "PASS" : "FAIL") \(name)")
            if !ok { failures += 1 }
        }
        modelChecks(expect)
        latestChecks(expect)
        surfaceChecks(expect)
        benchChecks(expect)
        return failures == 0 ? 0 : 1
    }

    // MARK: - Model

    private static func modelChecks(_ expect: (Bool, String) -> Void) {
        let period = 1000.0 / 60.0
        let frames = 600
        func show(_ name: String, _ r: CaptureHandoffModel.Result) {
            print(String(format: "handoff-model %@ p50=%.2f p95=%.2f encoded=%d skipped=%d superseded=%d",
                         name, r.p50, r.p95, r.encoded, r.skipped, r.superseded))
        }

        // Encoder keeps up (12 ms < 16.7 ms): every mode is one encode, nothing lost.
        let plans: [(CaptureHandoff, Int)] = [(.queue, 5), (.queue, 3), (.queue, 2), (.latest, 5)]
        for (handoff, depth) in plans {
            let r = CaptureHandoffModel.run(handoff, depth: depth, periodMS: period, encodeMS: 12, frames: frames)
            show("encode=12 \(handoff.rawValue)\(depth)", r)
            let flat: Bool = abs(r.p50 - 12) < 0.001 && abs(r.p95 - 12) < 0.001
            let lost: Int = r.skipped + r.superseded + (frames - r.encoded)
            expect(flat && lost == 0,
                   "handoff model: encode 12 ms, \(handoff.rawValue) depth \(depth): latency 12 ms, no frame lost")
        }

        // Encoder a little slower than the frame interval (17.5 ms).
        let slow = 17.5
        let q5 = CaptureHandoffModel.run(.queue, depth: 5, periodMS: period, encodeMS: slow, frames: frames)
        let q3 = CaptureHandoffModel.run(.queue, depth: 3, periodMS: period, encodeMS: slow, frames: frames)
        let q2 = CaptureHandoffModel.run(.queue, depth: 2, periodMS: period, encodeMS: slow, frames: frames)
        let l5 = CaptureHandoffModel.run(.latest, depth: 5, periodMS: period, encodeMS: slow, frames: frames)
        let l3 = CaptureHandoffModel.run(.latest, depth: 3, periodMS: period, encodeMS: slow, frames: frames)
        show("encode=17.5 queue5", q5)
        show("encode=17.5 queue3", q3)
        show("encode=17.5 queue2", q2)
        show("encode=17.5 latest5", l5)
        show("encode=17.5 latest3", l3)
        expect(q5.p50 > 75 && q5.p50 < 85 && q5.skipped > 0,
               "handoff model: encode 17.5 ms, queue depth 5: p50 about 4 encodes (75-85 ms), frames skipped")
        expect(q3.p50 > 40 && q3.p50 < 48, "handoff model: queue depth 3: p50 about 2 encodes (40-48 ms)")
        expect(q2.p50 > 24 && q2.p50 < 30, "handoff model: queue depth 2: p50 about 1.5 encodes (24-30 ms)")
        let oneEncode: Double = slow + period + 0.001
        let twoFrames: Double = slow + 2 * period + 0.001
        expect(l5.p50 <= oneEncode && l5.p95 <= twoFrames,
               "handoff model: latest, depth 5: p50 at most one encode + one frame interval")
        expect(l5.skipped == 0 && l5.superseded > 0,
               "handoff model: latest drops the older parked frame, ScreenCaptureKit never runs out")
        expect(abs(l5.p50 - l3.p50) < 0.001, "handoff model: latest does not depend on the queue depth")
        expect(l5.encoded >= q5.encoded - 10 && l5.encoded <= frames,
               "handoff model: latest encodes as many frames as queue depth 5")
    }

    // MARK: - LatestFrameEncoder

    private final class FakeEncoder: FrameEncoder, @unchecked Sendable {
        private let lock = NSLock()
        /// What the fake reports as its own submit time: the capture time
        /// plus this (a real encoder stamps it after its own setup).
        static let setupNs: UInt64 = 1_000
        private let reports: Bool
        private let deferDone: Bool
        private let submits: Bool
        private var handler: (@Sendable (EncoderFrameDone) -> Void)?
        private var submitHandler: (@Sendable (EncoderSubmit) -> Void)?
        private var gate: DispatchSemaphore?
        /// Frames inside the encoder (deferDone). Like VideoToolbox, it keeps
        /// each frame's buffer until the frame comes out.
        private var pending: [(captureNanos: UInt64, buffer: CVPixelBuffer)] = []
        private var captures: [UInt64] = []
        private var finished = false
        let entered = DispatchSemaphore(value: 0)

        /// reports: answers setFrameDoneHandler; deferDone: a frame is only
        /// reported when `releaseDone` is called; submits: answers
        /// setSubmitHandler, reporting each frame inside `encode` (started,
        /// then accepted).
        init(reports: Bool, deferDone: Bool, submits: Bool = false) {
            self.reports = reports
            self.deferDone = deferDone
            self.submits = submits
        }

        /// The next encode blocks until the returned semaphore is signalled.
        func blockNext() -> DispatchSemaphore {
            let g = DispatchSemaphore(value: 0)
            lock.lock(); gate = g; lock.unlock()
            return g
        }

        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
            encode(pixelBuffer: pixelBuffer, presentationTimeStamp: presentationTimeStamp, captureNanos: captureNanos,
                   submitTag: 0)
        }

        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64, submitTag: UInt64) {
            lock.lock()
            captures.append(captureNanos)
            let g = gate
            gate = nil
            let done = reports && !deferDone ? handler : nil
            if reports && deferDone { pending.append((captureNanos, pixelBuffer)) }
            let submitted = submitHandler
            lock.unlock()
            let at = captureNanos + Self.setupNs
            submitted?(EncoderSubmit(stage: .started, tag: submitTag, captureNanos: captureNanos, submitNanos: at))
            submitted?(EncoderSubmit(stage: .accepted, tag: submitTag, captureNanos: captureNanos, submitNanos: at))
            entered.signal()
            g?.wait()
            done?(EncoderFrameDone(captureNanos: captureNanos, delivered: true))
        }

        func setSubmitHandler(_ handler: @escaping @Sendable (EncoderSubmit) -> Void) -> Bool {
            guard submits else { return false }
            lock.lock(); submitHandler = handler; lock.unlock()
            return true
        }

        /// The oldest frame inside the encoder comes out (and its buffer is released).
        func releaseDone() {
            lock.lock()
            let h = handler
            let out = pending.isEmpty ? nil : pending.removeFirst().captureNanos
            lock.unlock()
            if let out { h?(EncoderFrameDone(captureNanos: out, delivered: true)) }
        }

        func setFrameDoneHandler(_ handler: @escaping @Sendable (EncoderFrameDone) -> Void) -> Bool {
            guard reports else { return false }
            lock.lock(); self.handler = handler; lock.unlock()
            return true
        }

        var encoded: [UInt64] { lock.lock(); defer { lock.unlock() }; return captures }
        var isFinished: Bool { lock.lock(); defer { lock.unlock() }; return finished }
        func finish() { lock.lock(); finished = true; lock.unlock() }
        func statsLine() -> String { "fake" }
    }

    /// Reports of frames going into the encoder (setSubmitHandler).
    private final class Submits: @unchecked Sendable {
        private let lock = NSLock()
        private var stored: [EncoderSubmit] = []
        func add(_ s: EncoderSubmit) { lock.lock(); stored.append(s); lock.unlock() }
        var all: [EncoderSubmit] { lock.lock(); defer { lock.unlock() }; return stored }
    }

    /// Collects the handoff's one-time log lines.
    private final class LogLines: @unchecked Sendable {
        private let lock = NSLock()
        private var stored: [String] = []
        func add(_ line: String) { lock.lock(); stored.append(line); lock.unlock() }
        var lines: [String] { lock.lock(); defer { lock.unlock() }; return stored }
    }

    private static func latestChecks(_ expect: (Bool, String) -> Void) {
        var created: CVPixelBuffer?
        CVPixelBufferCreate(kCFAllocatorDefault, 16, 16, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, nil, &created)
        guard let buffer = created else {
            expect(false, "handoff latest: test pixel buffer")
            return
        }
        func send(_ e: any FrameEncoder, _ id: UInt64) {
            e.encode(pixelBuffer: buffer, presentationTimeStamp: CMTime(value: Int64(id), timescale: 60), captureNanos: id)
        }
        /// Frame `id` handed on with submit tag `id + 100`.
        func sendTagged(_ e: any FrameEncoder, _ id: UInt64) {
            e.encode(pixelBuffer: buffer, presentationTimeStamp: CMTime(value: Int64(id), timescale: 60), captureNanos: id,
                     submitTag: id + 100)
        }
        func entered(_ f: FakeEncoder) -> Bool { f.entered.wait(timeout: .now() + 2) == .success }

        // 1. Encoder without frame reports, one slow encode: frames that come
        //    meanwhile replace each other; only the newest is encoded next.
        let a = FakeEncoder(reports: false, deferDone: false)
        let logA = LogLines()
        let la = LatestFrameEncoder(inner: a, log: logA.add)
        let linesA = logA.lines
        expect(linesA.count == 1 && linesA[0].contains("in_flight_limit=off reason=encoder_reports_no_frames"),
               "handoff latest: an encoder without frame reports is logged once at start (got \(linesA))")
        let gate = a.blockNext()
        send(la, 1)
        let firstIn = entered(a)
        send(la, 2); send(la, 3); send(la, 4)
        gate.signal()
        let secondIn = entered(a)
        let ca = la.counters
        let wantA: [UInt64] = [1, 4]
        let countsA: Bool = ca.superseded == 2 && ca.handedOff == 2 && !ca.tracksOutput
        expect(firstIn && secondIn && a.encoded == wantA && countsA,
               "handoff latest: frames 2 and 3 replaced while frame 1 encodes, frame 4 next (got \(a.encoded))")
        la.finish()
        expect(a.isFinished, "handoff latest: finish reaches the encoder")
        send(la, 5)
        Thread.sleep(forTimeInterval: 0.05)
        expect(a.encoded == wantA, "handoff latest: nothing is encoded after finish")

        // 2. Encoder with frame reports: the next frame waits until the frame
        //    in the encoder comes out, so no backlog builds inside it either.
        let b = FakeEncoder(reports: true, deferDone: true, submits: true)
        let logB = LogLines()
        let lb = LatestFrameEncoder(inner: b, maxInFlight: 1, outputTimeout: 2, log: logB.add)
        let submitsB = Submits()
        let reportsSubmits = lb.setSubmitHandler { submitsB.add($0) }
        sendTagged(lb, 10)
        let tenIn = entered(b)
        sendTagged(lb, 11); sendTagged(lb, 12)
        Thread.sleep(forTimeInterval: 0.05)
        let wantHeld: [UInt64] = [10]
        let heldBack = b.encoded == wantHeld
        b.releaseDone()
        let twelveIn = entered(b)
        let cb = lb.counters
        let wantB: [UInt64] = [10, 12]
        let countsB: Bool = cb.superseded == 1 && cb.outputTimeouts == 0 && cb.tracksOutput
        expect(tenIn && heldBack && twelveIn && b.encoded == wantB && countsB,
               "handoff latest: waits for frame 10 to leave the encoder, then encodes 12 (got \(b.encoded))")
        let wantSubmits: [EncoderSubmit] = wantB.flatMap { id in
            [EncoderSubmit.Stage.started, .accepted].map {
                EncoderSubmit(stage: $0, tag: id + 100, captureNanos: id, submitNanos: id + FakeEncoder.setupNs)
            }
        }
        expect(reportsSubmits && submitsB.all == wantSubmits,
               "handoff latest: frames 10 and 12 reach the encoder with the tags they were handed on with, reported with its"
                + " own submit time; the replaced 11 and its tag never (got \(submitsB.all.map { ($0.stage, $0.tag) }))")
        let quiet = FakeEncoder(reports: true, deferDone: false)
        let lq = LatestFrameEncoder(inner: quiet, log: { _ in })
        expect(!lq.setSubmitHandler({ _ in }),
               "handoff latest: over an encoder that reports no submits the handoff reports none (it stamps no time of its own)")
        lq.finish()
        b.releaseDone()
        lb.finish()
        expect(logB.lines.isEmpty, "handoff latest: nothing is logged while the encoder reports in time (got \(logB.lines))")

        // 3. A frame that is never reported: after the timeout the handoff
        //    stops waiting for reports, and the stream goes on.
        let c = FakeEncoder(reports: true, deferDone: true)
        let logC = LogLines()
        let lc = LatestFrameEncoder(inner: c, maxInFlight: 1, outputTimeout: 0.05, log: logC.add)
        send(lc, 20)
        let twentyIn = entered(c)
        send(lc, 21)
        let twentyOneIn = entered(c)
        send(lc, 22)
        let twentyTwoIn = entered(c)
        let cc = lc.counters
        let wantC: [UInt64] = [20, 21, 22]
        let countsC: Bool = cc.outputTimeouts == 1 && !cc.tracksOutput
        expect(twentyIn && twentyOneIn && twentyTwoIn && c.encoded == wantC && countsC,
               "handoff latest: a lost frame report times out once, then frames go straight in (got \(c.encoded))")
        lc.finish()
        let stats = lc.statsLine()
        expect(stats.contains("handoff=latest") && stats.contains("output_timeouts=1"),
               "handoff latest: stats line shows the handoff counters")
        // The fallback (frames may wait inside the encoder again, as with
        // queue) is logged once, when it happens, not only in the counters.
        let linesC = logC.lines
        expect(linesC.count == 1 && linesC[0].contains("in_flight_limit=off reason=output_timeout")
               && linesC[0].contains("timeout_ms=50") && linesC[0].contains("handed_off=1"),
               "handoff latest: the output timeout is logged once (got \(linesC))")
    }

    // MARK: - Capture surfaces

    /// A pool of 16x16 IOSurface buffers, like ScreenCaptureKit's queue.
    private static func makePool(count: Int) -> CVPixelBufferPool? {
        let pixelAttrs: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
            kCVPixelBufferWidthKey: 16,
            kCVPixelBufferHeightKey: 16,
            kCVPixelBufferIOSurfacePropertiesKey: [CFString: Any]() as CFDictionary,
        ]
        let poolAttrs: [CFString: Any] = [kCVPixelBufferPoolMinimumBufferCountKey: count]
        var pool: CVPixelBufferPool?
        guard CVPixelBufferPoolCreate(kCFAllocatorDefault, poolAttrs as CFDictionary,
                                      pixelAttrs as CFDictionary, &pool) == kCVReturnSuccess
        else { return nil }
        return pool
    }

    /// Each frame in its own buffer from a pool of three, as ScreenCaptureKit
    /// hands them out: 30 is inside the encoder, 31 is parked while the
    /// handoff waits for 30 to come out, then 32 replaces 31. 31's buffer must
    /// go back to the pool at once (a third free buffer can be taken while 30
    /// and 32 are still held), not only when the encoder has room again.
    private static func surfaceChecks(_ expect: (Bool, String) -> Void) {
        let surfaces = 3
        guard let pool = makePool(count: surfaces) else {
            expect(false, "handoff latest: test buffer pool")
            return
        }
        func take() -> CVPixelBuffer? {
            var b: CVPixelBuffer?
            let aux = [kCVPixelBufferPoolAllocationThresholdKey: surfaces] as CFDictionary
            guard CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(kCFAllocatorDefault, pool, aux, &b)
                    == kCVReturnSuccess else { return nil }
            return b
        }
        func takeWithin(_ seconds: Double) -> CVPixelBuffer? {
            let end = Date().addingTimeInterval(seconds)
            repeat {
                if let b = take() { return b }
                Thread.sleep(forTimeInterval: 0.005)
            } while Date() < end
            return nil
        }
        /// Takes a buffer and hands it over, keeping no reference to it.
        func sendNew(_ e: any FrameEncoder, _ id: UInt64) -> Bool {
            guard let b = take() else { return false }
            e.encode(pixelBuffer: b, presentationTimeStamp: CMTime(value: Int64(id), timescale: 60), captureNanos: id)
            return true
        }

        let d = FakeEncoder(reports: true, deferDone: true)
        let ld = LatestFrameEncoder(inner: d, maxInFlight: 1, outputTimeout: 2)
        let sent30 = sendNew(ld, 30)
        let thirtyIn = d.entered.wait(timeout: .now() + 2) == .success
        let sent31 = sendNew(ld, 31)
        Thread.sleep(forTimeInterval: 0.05) // the handoff now waits for 30 to come out
        let sent32 = sendNew(ld, 32)
        var spare = takeWithin(0.2) // 31's buffer, back in the pool
        let reclaimed = spare != nil
        let limitHolds = take() == nil // 30, 32 and the spare are in use
        spare = nil
        d.releaseDone()
        let thirtyTwoIn = d.entered.wait(timeout: .now() + 2) == .success
        let cd = ld.counters
        let wantD: [UInt64] = [30, 32]
        let countsD: Bool = cd.superseded == 1 && cd.outputTimeouts == 0 && cd.tracksOutput
        expect(sent30 && thirtyIn && sent31 && sent32 && reclaimed && limitHolds && thirtyTwoIn
               && d.encoded == wantD && countsD,
               "handoff latest: a replaced parked frame gives its buffer back while the encoder is busy"
               + " (got \(d.encoded), reclaimed=\(reclaimed), pool_limit=\(limitHolds))")
        d.releaseDone()
        ld.finish()
    }

    // MARK: - Encode bench

    /// Encoder for the probe check: a frame stays inside until
    /// `releaseOldest`, or fails inside `encode` when `failNext` is set (as
    /// when VTCompressionSessionEncodeFrame returns an error).
    private final class PairingFake: FrameEncoder, @unchecked Sendable {
        private var handler: (@Sendable (EncoderFrameDone) -> Void)?
        private var inside: [UInt64] = []
        var failNext = false

        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
            if failNext {
                failNext = false
                handler?(EncoderFrameDone(captureNanos: captureNanos, delivered: false))
                return
            }
            inside.append(captureNanos)
        }

        func releaseOldest() {
            guard !inside.isEmpty else { return }
            handler?(EncoderFrameDone(captureNanos: inside.removeFirst(), delivered: true))
        }

        func reportUnknown() { handler?(EncoderFrameDone(captureNanos: 0, delivered: true)) }

        func setFrameDoneHandler(_ handler: @escaping @Sendable (EncoderFrameDone) -> Void) -> Bool {
            self.handler = handler
            return true
        }

        func finish() {}
        func statsLine() -> String { "pairing-fake" }
    }

    private static func benchChecks(_ expect: (Bool, String) -> Void) {
        var created: CVPixelBuffer?
        CVPixelBufferCreate(kCFAllocatorDefault, 16, 16, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, nil, &created)
        let now = DispatchTime.now().uptimeNanoseconds
        guard let buffer = created, now > 2_000_000_000 else {
            expect(false, "encode bench: test pixel buffer and clock")
            return
        }

        // A is submitted first and is still inside the encoder when B fails
        // inside `encode`; then A comes out. B's failure counts against B,
        // and A's latency is A's (about 1 s), not B's (10 ms).
        let a = now - 1_000_000_000
        let b = now - 10_000_000
        let fake = PairingFake()
        let probe = EncoderProbe(inner: fake)
        probe.startWindow(nowNs: a)
        probe.encode(pixelBuffer: buffer, presentationTimeStamp: CMTime(value: 1, timescale: 60), captureNanos: a)
        fake.failNext = true
        probe.encode(pixelBuffer: buffer, presentationTimeStamp: CMTime(value: 2, timescale: 60), captureNanos: b)
        fake.releaseOldest()
        let r = probe.report
        let outA = r.output.first ?? 0
        let pairedA: Bool = r.submitted == 2 && r.encoded == 1 && r.dropped == 1 && r.unmatched == 0 && outA >= 1000
        expect(probe.tracksOutput && pairedA,
               "encode bench: A in the encoder, B fails first: B is the drop, A keeps its own latency"
               + " (got encoded=\(r.encoded) dropped=\(r.dropped) out=\(String(format: "%.1f", outA))ms)")
        fake.reportUnknown()
        let afterUnknown = probe.report
        expect(afterUnknown.unmatched == 1 && EncodeBench.caseProblem(afterUnknown) != nil,
               "encode bench: a report that names no frame in the encoder is counted and fails the case")
        probe.finish()

        // No frame out of the encoder (or none in) is a failure, not 0.0 ms.
        let none = EncoderProbe.Report(submitted: 180, encoded: 0, dropped: 180, unmatched: 0,
                                       wait: [1], call: [1], output: [])
        let idle = EncoderProbe.Report(submitted: 0, encoded: 0, dropped: 0, unmatched: 0,
                                       wait: [], call: [], output: [])
        let good = EncoderProbe.Report(submitted: 180, encoded: 179, dropped: 1, unmatched: 0,
                                       wait: [1], call: [1], output: [20])
        let problems: Bool = EncodeBench.caseProblem(none) != nil && EncodeBench.caseProblem(idle) != nil
            && EncodeBench.caseProblem(good) == nil
        expect(problems, "encode bench: a case with no frame submitted or none out of the encoder fails")

        // queue5 and latest5x1 need a sample for every size/codec/speed.
        let all = EncodeBench.cases()
        var full = EncodeBench.Tally()
        for c in all { full.add(c, .ran("", 20)) }
        var lacking = full
        lacking.p50[all[0].key]?["latest5x1"] = nil
        let missingNone = EncodeBench.missingComparisons(full, cases: all)
        let missingOne = EncodeBench.missingComparisons(lacking, cases: all)
        expect(missingNone.isEmpty && missingOne.count == 1 && (missingOne.first ?? "").contains("latest5x1"),
               "encode bench: a size/codec/speed without the latest5x1 sample is reported (got \(missingOne))")
        let exits: [Int32] = [
            EncodeBench.exitCode(ran: 36, failed: 0, missingComparisons: 0, missingSpeedComparisons: 0),
            EncodeBench.exitCode(ran: 35, failed: 1, missingComparisons: 0, missingSpeedComparisons: 0),
            EncodeBench.exitCode(ran: 36, failed: 0, missingComparisons: 1, missingSpeedComparisons: 0),
            EncodeBench.exitCode(ran: 0, failed: 0, missingComparisons: 0, missingSpeedComparisons: 0),
            EncodeBench.exitCode(ran: 18, failed: 0, missingComparisons: 0, missingSpeedComparisons: 18),
        ]
        expect(exits == [0, 1, 1, 1, 1],
               "encode bench: exits 1 on a failed case, a missing comparison, a missing speed comparison or nothing run (got \(exits))")

        speedChecks(expect, all: all, full: full)
    }

    /// The speed setting: what VideoToolbox did with
    /// PrioritizeEncodingSpeedOverQuality decides whether a speed=on case is
    /// measured; refused cases are marked and left out of the comparisons,
    /// and a speed comparison without a valid sample fails the bench.
    private static func speedChecks(_ expect: (Bool, String) -> Void, all: [EncodeBench.Case],
                                    full: EncodeBench.Tally) {
        let notSupported: OSStatus = -12900  // kVTPropertyNotSupportedErr
        let checks = [
            EncodeBench.speedCheck(requested: false, .notRequested),
            EncodeBench.speedCheck(requested: true, SpeedPriority(setStatus: noErr)),
            EncodeBench.speedCheck(requested: true, SpeedPriority(setStatus: notSupported)),
        ]
        expect(checks == [.measure, .measure, .unsupported(notSupported)]
               && SpeedPriority(setStatus: noErr) == .applied
               && SpeedPriority(setStatus: notSupported) == .refused(notSupported),
               "encode bench: speed=on is measured only when VideoToolbox took the setting; -12900 is unsupported (got \(checks))")
        var mismatches = 0
        for check in [EncodeBench.speedCheck(requested: true, .notRequested),
                      EncodeBench.speedCheck(requested: false, .applied),
                      EncodeBench.speedCheck(requested: false, .refused(notSupported))] {
            if case .mismatch = check { mismatches += 1 }
        }
        expect(mismatches == 3, "encode bench: an encoder that did not do what the case asked fails the case (got \(mismatches) of 3)")

        // Every speed=on case refused, as the low-latency encoder does.
        let speedOn = all.filter(\.speed).count
        var refused = EncodeBench.Tally()
        for c in all { refused.add(c, c.speed ? .unsupported(notSupported, "") : .ran("", 20)) }
        let summary = refused.summaryLines()
        let onSummary = summary.filter { $0.contains("speed=on") }
        let pair = EncodeBench.missingComparisons(refused, cases: all)
        let speed = EncodeBench.missingSpeedComparisons(refused, cases: all)
        expect(refused.ran == all.count - speedOn && refused.unsupportedCount == speedOn && refused.failed == 0
               && refused.p50.keys.allSatisfy { !$0.contains("speed=on") }
               && !onSummary.isEmpty
               && onSummary.allSatisfy { $0.contains("cap_out_p50 - unsupported=") && !$0.contains("=20.0ms") }
               && pair.isEmpty && EncodeBench.speedLines(refused, cases: all).isEmpty,
               "encode bench: refused speed=on cases are marked unsupported, have no sample and stay out of the queue5/latest5x1 pair (got \(onSummary.first ?? "no speed=on summary"))")
        let refusedExit = EncodeBench.exitCode(ran: refused.ran, failed: refused.failed,
                                               missingComparisons: pair.count, missingSpeedComparisons: speed.count)
        expect(speed.count == speedOn && speed.allSatisfy { $0.contains("no valid speed=on sample") && $0.contains("status=-12900") }
               && refusedExit == 1,
               "encode bench: a speed comparison without a valid speed=on sample fails the bench (got \(speed.count) of \(speedOn), exit \(refusedExit))")

        // One speed=on case refused: only that size/codec/plan fails.
        guard let victim = all.first(where: { $0.speed && $0.plan == "latest5x2" }) else {
            expect(false, "encode bench: a 4K speed=on latest5x2 case")
            return
        }
        var one = EncodeBench.Tally()
        for c in all {
            let hit = c.key == victim.key && c.plan == victim.plan
            one.add(c, hit ? .unsupported(notSupported, "") : .ran("", 20))
        }
        let oneSpeed = EncodeBench.missingSpeedComparisons(one, cases: all)
        expect(oneSpeed.count == 1 && (oneSpeed.first ?? "").contains("plan=latest5x2")
               && EncodeBench.missingComparisons(one, cases: all).isEmpty
               && EncodeBench.speedLines(one, cases: all).count == speedOn - 1,
               "encode bench: one refused speed=on case fails only its own speed comparison (got \(oneSpeed))")

        // A failed speed=off case also leaves its speed comparison without a sample.
        var offFailed = EncodeBench.Tally()
        for c in all {
            let hit = !c.speed && c.key == victim.speedOff.key && c.plan == victim.plan
            offFailed.add(c, hit ? .failed("test", nil) : .ran("", 20))
        }
        let offSpeed = EncodeBench.missingSpeedComparisons(offFailed, cases: all)
        expect(offSpeed.count == 1 && (offSpeed.first ?? "").contains("no speed=off sample"),
               "encode bench: a speed comparison without the speed=off sample is reported (got \(offSpeed))")

        // Valid samples on both sides pass; no-speed runs only speed=off and compares no speed.
        let fullSpeed = EncodeBench.missingSpeedComparisons(full, cases: all)
        let offOnly = EncodeBench.cases(speed: false)
        var offTally = EncodeBench.Tally()
        for c in offOnly { offTally.add(c, .ran("", 20)) }
        expect(fullSpeed.isEmpty && EncodeBench.speedLines(full, cases: all).count == speedOn
               && offOnly.count == all.count - speedOn && offOnly.allSatisfy { !$0.speed }
               && EncodeBench.missingSpeedComparisons(offTally, cases: offOnly).isEmpty
               && EncodeBench.missingComparisons(offTally, cases: offOnly).isEmpty,
               "encode bench: valid speed=off and speed=on samples pass; no-speed runs only speed=off cases")
    }
}
