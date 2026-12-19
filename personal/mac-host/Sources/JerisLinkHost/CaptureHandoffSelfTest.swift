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
        private let reports: Bool
        private let deferDone: Bool
        private var handler: (@Sendable (Bool) -> Void)?
        private var gate: DispatchSemaphore?
        private var pending = 0
        private var captures: [UInt64] = []
        private var finished = false
        let entered = DispatchSemaphore(value: 0)

        /// reports: answers setFrameDoneHandler; deferDone: a frame is only
        /// reported when `releaseDone` is called.
        init(reports: Bool, deferDone: Bool) {
            self.reports = reports
            self.deferDone = deferDone
        }

        /// The next encode blocks until the returned semaphore is signalled.
        func blockNext() -> DispatchSemaphore {
            let g = DispatchSemaphore(value: 0)
            lock.lock(); gate = g; lock.unlock()
            return g
        }

        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
            lock.lock()
            captures.append(captureNanos)
            let g = gate
            gate = nil
            let done = reports && !deferDone ? handler : nil
            if reports && deferDone { pending += 1 }
            lock.unlock()
            entered.signal()
            g?.wait()
            done?(true)
        }

        func releaseDone() {
            lock.lock()
            let h = pending > 0 ? handler : nil
            if pending > 0 { pending -= 1 }
            lock.unlock()
            h?(true)
        }

        func setFrameDoneHandler(_ handler: @escaping @Sendable (Bool) -> Void) -> Bool {
            guard reports else { return false }
            lock.lock(); self.handler = handler; lock.unlock()
            return true
        }

        var encoded: [UInt64] { lock.lock(); defer { lock.unlock() }; return captures }
        var isFinished: Bool { lock.lock(); defer { lock.unlock() }; return finished }
        func finish() { lock.lock(); finished = true; lock.unlock() }
        func statsLine() -> String { "fake" }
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
        func entered(_ f: FakeEncoder) -> Bool { f.entered.wait(timeout: .now() + 2) == .success }

        // 1. Encoder without frame reports, one slow encode: frames that come
        //    meanwhile replace each other; only the newest is encoded next.
        let a = FakeEncoder(reports: false, deferDone: false)
        let la = LatestFrameEncoder(inner: a)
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
        let b = FakeEncoder(reports: true, deferDone: true)
        let lb = LatestFrameEncoder(inner: b, maxInFlight: 1, outputTimeout: 2)
        send(lb, 10)
        let tenIn = entered(b)
        send(lb, 11); send(lb, 12)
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
        b.releaseDone()
        lb.finish()

        // 3. A frame that is never reported: after the timeout the handoff
        //    stops waiting for reports, and the stream goes on.
        let c = FakeEncoder(reports: true, deferDone: true)
        let lc = LatestFrameEncoder(inner: c, maxInFlight: 1, outputTimeout: 0.05)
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
    }
}
