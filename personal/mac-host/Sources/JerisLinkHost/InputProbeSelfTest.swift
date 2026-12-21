import CoreMedia
import CoreVideo
import Foundation

/// `JerisLinkHost --self-test` part for `--input-probe` / `--input-capture`:
/// the capture pacer, the input-to-frame matcher and InputProbeEncoder with a
/// fake encoder, a fake clock and fake timers. No screen capture, no
/// VideoToolbox, no waiting on the real clock. The control side (MRI1 send
/// timing, which events stamp, stamp order, notify names, presence) is in
/// ControlServiceSelfTest.
enum InputProbeSelfTest {
    static func run() -> Int32 {
        var failures = 0
        func expect(_ ok: Bool, _ name: String) {
            print("\(ok ? "PASS" : "FAIL") \(name)")
            if !ok { failures += 1 }
        }
        pacerChecks(expect)
        matcherChecks(expect)
        submitMatcherChecks(expect)
        handoffLineChecks(expect)
        encoderChecks(expect)
        busyEncoderChecks(expect)
        return failures == 0 ? 0 : 1
    }

    private static let ms: UInt64 = 1_000_000
    private static let second: UInt64 = 1_000_000_000
    /// Uptime at the start of each fake-clock test (any non-zero time).
    private static let t0: UInt64 = 10_000 * ms

    /// The most sends inside any window of `span` that starts at a send.
    private static func maxInWindow(_ sends: [UInt64], span: UInt64) -> Int {
        var best = 0
        var j = 0
        for i in sends.indices {
            if j < i { j = i }
            while j < sends.count && sends[j] < sends[i] + span { j += 1 }
            best = max(best, j - i)
        }
        return best
    }

    /// The smallest gap between two sends (`sends` in time order).
    private static func minGap(_ sends: [UInt64]) -> UInt64 {
        zip(sends.dropFirst(), sends).map { $0 - $1 }.min() ?? UInt64.max
    }

    // MARK: - CapturePacer

    private static func pacerChecks(_ expect: (Bool, String) -> Void) {
        let rule = CaptureGateRule(fps: 60)
        expect(rule.intervalNs == 16_666_666, "input pacer: 60 fps interval is 16.67 ms")
        expect(rule.inputNs < rule.steadyNs && rule.steadyNs < rule.flushNs && rule.flushNs < rule.capNs,
               "input pacer: input < steady < flush < cap")

        var p = CapturePacer(rule: rule)
        expect(p.admits(at: t0, inputPending: false), "input pacer: the first frame passes")
        p.spend(at: t0)
        expect(!p.admits(at: t0 + 5 * ms, inputPending: true),
               "input pacer: a frame 5 ms after the last waits even with input (minimum gap)")
        expect(p.flushAt(t0 + 5 * ms, inputPending: true) == t0 + rule.minGapNs,
               "input pacer: a held frame with input goes out at the minimum gap")

        // Frames offered every 1 ms, sent whenever the pacer admits them.
        func offerEveryMS(seconds: UInt64, input: Bool) -> [UInt64] {
            var pacer = CapturePacer(rule: rule)
            var sends: [UInt64] = []
            var t = t0
            while t < t0 + seconds * second {
                if pacer.admits(at: t, inputPending: input) {
                    pacer.spend(at: t)
                    sends.append(t)
                }
                t += 1 * ms
            }
            return sends
        }
        let steady = offerEveryMS(seconds: 10, input: false)
        let steadyWindow = maxInWindow(steady, span: second)
        expect((595...602).contains(steady.count) && steadyWindow <= 62,
               "input pacer: frames offered every 1 ms go out at 60 fps (\(steady.count) in 10 s, at most \(steadyWindow) in any 1 s)")
        let input = offerEveryMS(seconds: 10, input: true)
        let inputWindow = maxInWindow(input, span: second)
        expect(input.count <= 602 && inputWindow <= 62 && minGap(input) >= rule.minGapNs,
               "input pacer: input on every frame does not raise the long-run rate (\(input.count) in 10 s, at most \(inputWindow) in any 1 s, min gap \(minGap(input)) ns)")
    }

    // MARK: - InputFrameMatcher

    private static func matcherChecks(_ expect: (Bool, String) -> Void) {
        let now: UInt64 = t0
        var m = InputFrameMatcher()
        let first = now - 1 * ms
        expect(m.noteInput(first, nowNs: now), "input match: a fresh stamp starts a wait")
        expect(!m.noteInput(first + 1 * ms, nowNs: now) && m.pendingNs == first,
               "input match: a newer stamp while one waits keeps the first input")
        expect(!m.noteInput(first, nowNs: now), "input match: a stamp already seen starts nothing")
        expect(!m.pending(at: first - 1) && m.pending(at: first + 2 * ms),
               "input match: only a frame captured after the input can answer it")
        expect(m.frameSubmitted(captureNs: first - 1) == nil, "input match: an earlier frame does not answer")
        expect(m.frameSubmitted(captureNs: first + 2 * ms) == nil && m.pendingNs == first,
               "input match: a frame not noted as captured does not answer")
        _ = m.frameCaptured(captureNs: first + 2 * ms)
        expect(m.frameSubmitted(captureNs: first + 2 * ms) == InputFrameMatcher.Answer(inputNs: first, captureNs: first + 2 * ms)
                && m.pendingNs == 0,
               "input match: the first later frame answers and ends the wait")

        var stale = InputFrameMatcher()
        expect(!stale.noteInput(now - 600 * ms, nowNs: now) && stale.pendingNs == 0,
               "input match: a stamp older than 500 ms (from before this process) starts nothing")

        var expiring = InputFrameMatcher()
        _ = expiring.noteInput(now, nowNs: now)
        expect(!expiring.expire(nowNs: now + 400 * ms), "input match: a wait under 500 ms does not expire")
        expect(!expiring.expire(nowNs: now + 700 * ms) && expiring.pendingNs == now,
               "input match: with no frame seen yet, a wait allows 250 ms past 500 ms for a late capture callback")
        expect(expiring.expire(nowNs: now + 800 * ms) && expiring.pendingNs == 0,
               "input match: a wait with no frame 750 ms after the input expires (no frame changed)")
        expect(!expiring.noteInput(now - 1, nowNs: now + 800 * ms), "input match: an older stamp starts nothing")

        // Judged by capture time: a frame captured within 500 ms answers the
        // input however late it reaches the encoder.
        var late = InputFrameMatcher()
        _ = late.noteInput(now, nowNs: now)
        expect(!late.frameCaptured(captureNs: now - 1) && late.capturedNs == 0,
               "input match: a frame captured before the input is not noted")
        expect(!late.frameCaptured(captureNs: now + 495 * ms) && late.capturedNs == now + 495 * ms,
               "input match: a frame captured within 500 ms is noted")
        expect(!late.expire(nowNs: now + 900 * ms) && late.pendingNs == now,
               "input match: a wait whose frame was captured in time is not in_noframe, however late the frame is handed on")
        expect(late.frameSubmitted(captureNs: now + 495 * ms) == InputFrameMatcher.Answer(inputNs: now, captureNs: now + 495 * ms)
                && late.pendingNs == 0 && late.capturedNs == 0,
               "input match: that frame answers the input when it reaches the encoder")

        var tooLate = InputFrameMatcher()
        _ = tooLate.noteInput(now, nowNs: now)
        expect(tooLate.frameCaptured(captureNs: now + 600 * ms) && tooLate.pendingNs == 0,
               "input match: a first frame captured more than 500 ms after the input ends the wait as in_noframe")
        expect(tooLate.frameSubmitted(captureNs: now + 600 * ms) == nil, "input match: that frame does not answer")

        // Replaced in the gate: a frame captured in time is held and a newer
        // one captured past 500 ms replaces it and goes to the encoder. The
        // input still got a frame in time; the answer keeps that capture.
        var replaced = InputFrameMatcher()
        _ = replaced.noteInput(now, nowNs: now)
        _ = replaced.frameCaptured(captureNs: now + 497 * ms)
        expect(!replaced.frameCaptured(captureNs: now + 505 * ms) && replaced.capturedNs == now + 497 * ms
                && replaced.pendingNs == now,
               "input match: a newer frame after the one captured in time changes nothing")
        expect(replaced.frameSubmitted(captureNs: now + 505 * ms) == InputFrameMatcher.Answer(inputNs: now, captureNs: now + 497 * ms)
                && replaced.pendingNs == 0,
               "input match: the newer frame that replaced it answers with the in-time capture (497 ms, not 505)")

        var lost = InputFrameMatcher()
        _ = lost.noteInput(now, nowNs: now)
        _ = lost.frameCaptured(captureNs: now + 10 * ms)
        expect(!lost.expire(nowNs: now + 1_900 * ms) && lost.pendingNs == now
                && !lost.expire(nowNs: now + 2_100 * ms) && lost.pendingNs == 0 && lost.capturedNs == 0,
               "input match: a frame captured in time that never reaches the encoder ends the wait uncounted after 2 s")

        // A stamp from the future (no real send can be) is dropped and not
        // remembered: the real stamps after it still count.
        var future = InputFrameMatcher()
        expect(!future.noteInput(now + 1 * ms, nowNs: now) && !future.noteInput(UInt64.max, nowNs: now)
                && future.lastSeenNs == 0 && future.pendingNs == 0,
               "input match: a stamp ahead of the clock is ignored and not remembered")
        expect(future.noteInput(now - 1 * ms, nowNs: now) && future.pendingNs == now - 1 * ms,
               "input match: a real stamp after a future one still starts a wait")
    }

    // MARK: - EncoderSubmitMatcher

    private static func submitMatcherChecks(_ expect: (Bool, String) -> Void) {
        typealias M = EncoderSubmitMatcher
        func answer(_ inputNs: UInt64, _ captureNs: UInt64) -> InputFrameMatcher.Answer {
            InputFrameMatcher.Answer(inputNs: inputNs, captureNs: captureNs)
        }
        func wait(_ inputNs: UInt64, _ captureNs: UInt64, _ handoffNs: UInt64, _ tag: UInt64) -> M.Waiting {
            M.Waiting(inputNs: inputNs, captureNs: captureNs, handoffNs: handoffNs, tag: tag)
        }
        /// The frame tagged `tag`, stamped `submitNs`, goes into VideoToolbox
        /// and is accepted.
        func goesIn(_ m: inout M, _ tag: UInt64, _ submitNs: UInt64) -> [M.Settled] {
            m.submitStarted(tag: tag)
            return m.submitEnded(tag: tag, submitNs: submitNs, accepted: true)
        }

        var idle = M()
        expect(idle.handedOn(tag: 1, handoffNs: t0, answer: nil).isEmpty && idle.waiting.isEmpty
                && goesIn(&idle, 1, t0 + 1 * ms).isEmpty && idle.started.isEmpty,
               "encoder submit match: a frame handed on while no input waits answers nothing")

        var m = M()
        let w0 = wait(t0, t0 + 5 * ms, t0 + 6 * ms, 2)
        _ = m.handedOn(tag: 1, handoffNs: t0 + 1 * ms, answer: nil)
        expect(m.handedOn(tag: 2, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms)).isEmpty && m.waiting == [w0],
               "encoder submit match: an input handed on waits for the encoder")
        expect(goesIn(&m, 1, t0 + 7 * ms).isEmpty && m.waiting == [w0] && m.started.isEmpty,
               "encoder submit match: a frame handed on before the input's does not answer it")
        _ = m.handedOn(tag: 3, handoffNs: t0 + 10 * ms, answer: nil)
        expect(goesIn(&m, 3, t0 + 12 * ms) == [M.Settled(wait: w0, outcome: .submitted(t0 + 12 * ms))]
                && m.waiting.isEmpty && m.started.isEmpty,
               "encoder submit match: a newer frame that replaced it in the handoff answers it, at the encoder's submit time")

        // A and C share a capture time and B answers an input; only C goes in
        // (A and B were replaced in the handoff). The tag, not the capture
        // time, picks the waits C answers.
        var alone = M()
        let wB = wait(t0 + 7 * ms, t0 + 9 * ms, t0 + 10 * ms, 2)
        _ = alone.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: nil)
        _ = alone.handedOn(tag: 2, handoffNs: t0 + 10 * ms, answer: answer(t0 + 7 * ms, t0 + 9 * ms))
        _ = alone.handedOn(tag: 3, handoffNs: t0 + 11 * ms, answer: nil)
        expect(goesIn(&alone, 3, t0 + 20 * ms) == [M.Settled(wait: wB, outcome: .submitted(t0 + 20 * ms))]
                && alone.waiting.isEmpty,
               "encoder submit match: only the replacing frame C goes in (same capture time as A) and still answers B's input")
        var allThree = M()
        let wA = wait(t0 + 1 * ms, t0 + 5 * ms, t0 + 6 * ms, 1)
        _ = allThree.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0 + 1 * ms, t0 + 5 * ms))
        _ = allThree.handedOn(tag: 2, handoffNs: t0 + 10 * ms, answer: answer(t0 + 7 * ms, t0 + 9 * ms))
        _ = allThree.handedOn(tag: 3, handoffNs: t0 + 11 * ms, answer: nil)
        expect(goesIn(&allThree, 3, t0 + 20 * ms)
                == [M.Settled(wait: wA, outcome: .submitted(t0 + 20 * ms)), M.Settled(wait: wB, outcome: .submitted(t0 + 20 * ms))]
                && allThree.waiting.isEmpty,
               "encoder submit match: one frame into the encoder answers every input it shows")
        var inOrder = M()
        _ = inOrder.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0 + 1 * ms, t0 + 5 * ms))
        _ = inOrder.handedOn(tag: 2, handoffNs: t0 + 10 * ms, answer: answer(t0 + 7 * ms, t0 + 9 * ms))
        expect(goesIn(&inOrder, 1, t0 + 15 * ms).map(\.wait) == [wA] && inOrder.waiting == [wB]
                && goesIn(&inOrder, 2, t0 + 25 * ms).map(\.wait) == [wB] && inOrder.waiting.isEmpty,
               "encoder submit match: a frame answers only the inputs handed on with it or before it")

        var zero = M()
        _ = zero.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms))
        zero.submitStarted(tag: 0)
        expect(zero.started.isEmpty && zero.submitEnded(tag: 0, submitNs: t0 + 7 * ms, accepted: true).isEmpty
                && zero.waiting.count == 1,
               "encoder submit match: a frame without a tag (not handed on by the probe) answers nothing")

        // The 2 s limit is judged by the encoder's submit stamp.
        var lateSubmit = M()
        let wL = wait(t0, t0 + 5 * ms, t0 + 6 * ms, 1)
        _ = lateSubmit.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms))
        expect(goesIn(&lateSubmit, 1, t0 + 2 * second + 1) == [M.Settled(wait: wL, outcome: .lost)]
                && lateSubmit.waiting.isEmpty,
               "encoder submit match: a frame that goes in more than 2 s after the input is lost, not in_enc")
        var edge = M()
        _ = edge.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms))
        expect(goesIn(&edge, 1, t0 + 2 * second) == [M.Settled(wait: wL, outcome: .submitted(t0 + 2 * second))],
               "encoder submit match: a frame that goes in exactly 2 s after the input still counts")

        // A VideoToolbox call stamped within 2 s that returns after the
        // poll's grace: the poll leaves its inputs to the call's result.
        var slow = M()
        _ = slow.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms))
        slow.submitStarted(tag: 1)
        expect(slow.started == [1] && slow.expire(nowNs: t0 + 2_260 * ms).isEmpty
                && slow.expire(nowNs: t0 + 5 * second).isEmpty && slow.waiting == [wL]
                && slow.submitEnded(tag: 1, submitNs: t0 + 1_990 * ms, accepted: true)
                    == [M.Settled(wait: wL, outcome: .submitted(t0 + 1_990 * ms))]
                && slow.waiting.isEmpty && slow.started.isEmpty,
               "encoder submit match: a submit stamped at 1.99 s whose call returns after 2.26 s is in_enc; the poll leaves it")
        var newer = M()
        _ = newer.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms))
        _ = newer.handedOn(tag: 2, handoffNs: t0 + 9 * ms, answer: nil)
        newer.submitStarted(tag: 2)
        expect(newer.expire(nowNs: t0 + 3 * second).isEmpty && newer.waiting == [wL]
                && newer.submitEnded(tag: 2, submitNs: t0 + 1_995 * ms, accepted: true)
                    == [M.Settled(wait: wL, outcome: .submitted(t0 + 1_995 * ms))],
               "encoder submit match: a newer frame under way in VideoToolbox also holds the older input's wait")
        var refused = M()
        _ = refused.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms))
        refused.submitStarted(tag: 1)
        expect(refused.submitEnded(tag: 1, submitNs: t0 + 1_990 * ms, accepted: false).isEmpty
                && refused.waiting == [wL] && refused.started.isEmpty
                && refused.expire(nowNs: t0 + 2_260 * ms) == [M.Settled(wait: wL, outcome: .lost)],
               "encoder submit match: after a refused frame the input waits on and the poll ends it as lost")
        var stale = M()
        _ = stale.handedOn(tag: 2, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms))
        stale.submitStarted(tag: 1)
        expect(stale.started.isEmpty && stale.expire(nowNs: t0 + 2_260 * ms).count == 1,
               "encoder submit match: a call under way for a frame older than every wait holds none")

        // With no call under way the poll gives the report a grace period.
        var expired = M()
        _ = expired.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms))
        let graceEnd = t0 + M.limitNs + M.reportGraceNs
        expect(expired.expire(nowNs: graceEnd).isEmpty
                && expired.expire(nowNs: graceEnd + 1) == [M.Settled(wait: wL, outcome: .lost)]
                && expired.waiting.isEmpty,
               "encoder submit match: with no frame going in the wait ends as lost 2.25 s after the input")

        var ended = M()
        _ = ended.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms))
        _ = ended.handedOn(tag: 2, handoffNs: t0 + 10 * ms, answer: answer(t0 + 7 * ms, t0 + 9 * ms))
        ended.submitStarted(tag: 2)
        let left = ended.endAll()
        expect(left.count == 2 && left.allSatisfy { $0.outcome == .lost } && ended.waiting.isEmpty && ended.started.isEmpty,
               "encoder submit match: when the handoff stops every input still waiting is lost")

        var full = M()
        var dropped: [M.Settled] = []
        for i in 0..<(M.limit + 3) {
            let c = t0 + UInt64(i) * ms + 1
            dropped += full.handedOn(tag: UInt64(i + 1), handoffNs: c, answer: answer(t0 + UInt64(i) * ms, c))
        }
        expect(dropped.count == 3 && dropped.allSatisfy { $0.outcome == .lost }
                && dropped.map(\.wait.inputNs) == [t0, t0 + 1 * ms, t0 + 2 * ms]
                && full.waiting.count == M.limit && full.waiting.first?.inputNs == t0 + 3 * ms,
               "encoder submit match: past the limit the oldest waits are dropped as lost")
        // Inputs keep coming while the call for frame 1 is under way, more
        // than the waits hold: frame 1's wait stays, the oldest of the newer
        // ones make room, and frame 1's input is in_enc when its call returns.
        var heldFull = M()
        let wHeld = wait(t0, t0 + 5 * ms, t0 + 6 * ms, 1)
        _ = heldFull.handedOn(tag: 1, handoffNs: t0 + 6 * ms, answer: answer(t0, t0 + 5 * ms))
        heldFull.submitStarted(tag: 1)
        var heldDropped: [M.Settled] = []
        for i in 0..<(M.limit + 2) {
            let input = t0 + 10 * ms + UInt64(i) * ms
            heldDropped += heldFull.handedOn(tag: UInt64(i + 2), handoffNs: input + 2, answer: answer(input, input + 1))
        }
        expect(heldDropped.count == 3 && heldDropped.allSatisfy { $0.outcome == .lost }
                && heldDropped.map(\.wait.tag) == [2, 3, 4]
                && heldFull.waiting.count == M.limit && heldFull.waiting.first == wHeld
                && heldFull.submitEnded(tag: 1, submitNs: t0 + 1_990 * ms, accepted: true)
                    == [M.Settled(wait: wHeld, outcome: .submitted(t0 + 1_990 * ms))]
                && heldFull.waiting.count == M.limit - 1 && heldFull.started.isEmpty,
               "encoder submit match: waits filling up during a call under way drop the newer waits, not the call's; its input is in_enc when it returns")
        // Every wait is held by the call under way: the input just handed on
        // is the one dropped, so the waits never pass the limit.
        var allHeld = M()
        for i in 0..<M.limit {
            let input = t0 + UInt64(i) * ms
            _ = allHeld.handedOn(tag: UInt64(i + 1), handoffNs: input + 2, answer: answer(input, input + 1))
        }
        allHeld.submitStarted(tag: UInt64(M.limit))
        let newest = t0 + 100 * ms
        let extraDropped = allHeld.handedOn(tag: UInt64(M.limit + 1), handoffNs: newest + 2,
                                            answer: answer(newest, newest + 1))
        expect(extraDropped == [M.Settled(wait: wait(newest, newest + 1, newest + 2, UInt64(M.limit + 1)), outcome: .lost)]
                && allHeld.waiting.count == M.limit && allHeld.waiting.map(\.tag) == Array(1...UInt64(M.limit))
                && allHeld.submitEnded(tag: UInt64(M.limit), submitNs: t0 + 120 * ms, accepted: true).count == M.limit
                && allHeld.waiting.isEmpty,
               "encoder submit match: when the call under way holds every wait the input just handed on is dropped; the waits never pass the limit")
        var calls = M()
        _ = calls.handedOn(tag: 1, handoffNs: t0 + 1, answer: answer(t0, t0 + 1))
        for tag in 1...UInt64(M.startedLimit + 2) { calls.submitStarted(tag: tag) }
        expect(calls.started == Array(3...UInt64(M.startedLimit + 2)),
               "encoder submit match: at most a few calls under way are remembered, the newest")
    }

    // MARK: - Capture gate log line

    private static func handoffLineChecks(_ expect: (Bool, String) -> Void) {
        let rule = CaptureGateRule(fps: 60)
        let latest = rule.handoffLine(handoff: .latest)
        expect(latest.hasPrefix("input.capture gate_paces=handoff_enqueue handoff=latest min_handoff_gap_ms=7.5"
                                + " handoff_interval_ms=16.7 ")
                && latest.contains("not encoder submits") && latest.contains("in_enc, not in_handoff"),
               "capture gate line: the minimum interval is labelled as the handoff enqueue interval (\(latest))")
        let queue = rule.handoffLine(handoff: .queue)
        expect(queue.hasPrefix("input.capture gate_paces=handoff_enqueue handoff=queue ")
                && queue.contains("not encoder submits") && queue.contains("in_enc, not in_handoff"),
               "capture gate line: with the queue handoff too, the encoder time is in_enc (\(queue))")
    }

    // MARK: - InputProbeEncoder

    /// A clock and timers the test moves by hand. Every timer fires `late`
    /// after its deadline (a busy timer queue).
    private final class FakeTime: @unchecked Sendable {
        private struct Pending {
            let at: UInt64
            let seq: UInt64
            let work: @Sendable () -> Void
        }

        private let lock = NSLock()
        private var nowNs: UInt64
        private var lateNs: UInt64 = 0
        private var seq: UInt64 = 0
        private var timers: [Pending] = []
        private var readCount = 0

        init(_ startNs: UInt64) { nowNs = startNs }

        var now: UInt64 { lock.lock(); defer { lock.unlock() }; readCount += 1; return nowNs }
        /// How many times `now` was read.
        var reads: Int { lock.lock(); defer { lock.unlock() }; return readCount }
        var pendingTimers: Int { lock.lock(); defer { lock.unlock() }; return timers.count }
        func setLate(_ ns: UInt64) { lock.lock(); lateNs = ns; lock.unlock() }

        /// The clock moves on by `ns` without running timers: time spent
        /// inside a call (it runs under the encoder's lock, so it must not
        /// fire timers that take that lock).
        func skip(_ ns: UInt64) { lock.lock(); nowNs &+= ns; lock.unlock() }

        func schedule(_ deadlineNs: UInt64, _ work: @escaping @Sendable () -> Void) {
            lock.lock()
            seq &+= 1
            timers.append(Pending(at: deadlineNs &+ lateNs, seq: seq, work: work))
            lock.unlock()
        }

        /// Runs every timer due by `t` in firing order, with the clock at
        /// each one's firing time, then leaves the clock at `t`.
        func advance(to t: UInt64) {
            while true {
                lock.lock()
                guard let i = timers.indices.min(by: { (timers[$0].at, timers[$0].seq) < (timers[$1].at, timers[$1].seq) }),
                      timers[i].at <= t else {
                    nowNs = max(nowNs, t)
                    lock.unlock()
                    return
                }
                let timer = timers.remove(at: i)
                nowNs = max(nowNs, timer.at)
                lock.unlock()
                timer.work()
            }
        }
    }

    /// Encodes nothing. Like H264Encoder/HEVCEncoder it reports each frame
    /// going into "VideoToolbox" (setSubmitHandler) inside `encode`, at its
    /// own stamp, taken after its setup time: `.started`, then `.accepted`
    /// (`.refused` after refuseNext).
    private final class FakeEncoder: FrameEncoder, @unchecked Sendable {
        private let time: FakeTime
        private let reports: Bool
        private let lock = NSLock()
        private var captures: [UInt64] = []
        private var times: [UInt64] = []
        private var tagsIn: [UInt64] = []
        private var finished = false
        private var hook: (@Sendable () -> Void)?
        private var beforeSubmit: (@Sendable () -> Void)?
        private var handler: (@Sendable (EncoderSubmit) -> Void)?
        private var setupNs: UInt64 = 0
        private var refuse = 0

        /// `reports`: false, an encoder that cannot report submits.
        init(_ time: FakeTime, reports: Bool = true) {
            self.time = time
            self.reports = reports
        }

        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
            encode(pixelBuffer: pixelBuffer, presentationTimeStamp: presentationTimeStamp, captureNanos: captureNanos,
                   submitTag: 0)
        }

        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64, submitTag: UInt64) {
            lock.lock()
            let setup = setupNs
            let before = beforeSubmit
            beforeSubmit = nil
            let refused = refuse > 0
            if refused { refuse -= 1 }
            lock.unlock()
            // ABR change, frame context: the clock moves on before the call.
            if setup > 0 { time.skip(setup) }
            let at = time.now
            before?()
            lock.lock()
            captures.append(captureNanos); times.append(at); tagsIn.append(submitTag)
            let report = handler
            let run = hook
            hook = nil
            lock.unlock()
            report?(EncoderSubmit(stage: .started, tag: submitTag, captureNanos: captureNanos, submitNanos: at))
            report?(EncoderSubmit(stage: refused ? .refused : .accepted, tag: submitTag, captureNanos: captureNanos,
                                  submitNanos: at))
            run?()
        }

        func setSubmitHandler(_ handler: @escaping @Sendable (EncoderSubmit) -> Void) -> Bool {
            guard reports else { return false }
            lock.lock(); self.handler = handler; lock.unlock()
            return true
        }

        /// `work` runs once, at the end of the next encode (inside the
        /// caller, so under InputProbeEncoder's lock).
        func onNextEncode(_ work: @escaping @Sendable () -> Void) { lock.lock(); hook = work; lock.unlock() }
        /// `work` runs once in the next encode, after its setup and before
        /// it reports the frame.
        func beforeNextSubmit(_ work: @escaping @Sendable () -> Void) { lock.lock(); beforeSubmit = work; lock.unlock() }
        /// Every encode spends `ns` on setup before the frame goes in.
        func setSetup(_ ns: UInt64) { lock.lock(); setupNs = ns; lock.unlock() }
        /// The next encode fails (VideoToolbox refused it): reported refused.
        func refuseNext() { lock.lock(); refuse += 1; lock.unlock() }

        /// Capture times of the frames encoded, in order.
        var encoded: [UInt64] { lock.lock(); defer { lock.unlock() }; return captures }
        /// Clock times the frames were encoded at.
        var sentAt: [UInt64] { lock.lock(); defer { lock.unlock() }; return times }
        /// Submit tags the frames came with.
        var tags: [UInt64] { lock.lock(); defer { lock.unlock() }; return tagsIn }
        var isFinished: Bool { lock.lock(); defer { lock.unlock() }; return finished }
        func finish() { lock.lock(); finished = true; lock.unlock() }
        func statsLine() -> String { "fake" }
    }

    /// Stands in for InputSignal.Reader: the next stamp is read once, like
    /// notify_check reporting one change; `running` is the presence check.
    /// A read can take time on the fake clock, like a notifyd call that blocks.
    private final class FakeStamps: @unchecked Sendable {
        private let lock = NSLock()
        private let time: FakeTime
        private var next: UInt64?
        private var stamper: Bool
        private var nextDelay: UInt64 = 0
        private var pattern: [UInt64] = []
        private var reads = 0

        init(running: Bool, time: FakeTime) {
            stamper = running
            self.time = time
        }

        func set(_ ns: UInt64) { lock.lock(); next = ns; lock.unlock() }
        func setRunning(_ on: Bool) { lock.lock(); stamper = on; lock.unlock() }
        /// The next read takes `ns`.
        func delayNextRead(_ ns: UInt64) { lock.lock(); nextDelay = ns; lock.unlock() }
        /// Every read takes the next time in `delays`, round and round.
        func delayReads(_ delays: [UInt64]) { lock.lock(); pattern = delays; reads = 0; lock.unlock() }

        func take() -> UInt64? {
            lock.lock()
            let v = next
            next = nil
            var delay = nextDelay
            nextDelay = 0
            if delay == 0, !pattern.isEmpty { delay = pattern[reads % pattern.count] }
            reads += 1
            lock.unlock()
            if delay > 0 { time.skip(delay) }
            return v
        }
        var running: Bool { lock.lock(); defer { lock.unlock() }; return stamper }

        var source: InputStampSource {
            InputStampSource(latest: { self.take() }, stamperRunning: { self.running })
        }
    }

    /// Hands the test pixel buffer to another thread.
    private final class BufferBox: @unchecked Sendable {
        let buffer: CVPixelBuffer
        init(_ buffer: CVPixelBuffer) { self.buffer = buffer }
    }

    private final class Lines: @unchecked Sendable {
        private let lock = NSLock()
        private var lines: [String] = []
        func add(_ line: String) { lock.lock(); lines.append(line); lock.unlock() }
        var all: [String] { lock.lock(); defer { lock.unlock() }; return lines }
        func has(prefix: String) -> Bool {
            lock.lock(); defer { lock.unlock() }
            return lines.contains(where: { $0.hasPrefix(prefix) })
        }
    }

    private struct Rig {
        let time: FakeTime
        let fake: FakeEncoder
        let stats: InputProbeStats
        let stamps: FakeStamps?
        let lines: Lines
        let encoder: InputProbeEncoder
    }

    /// `stamper`: nil = no stamp source (neither flag reads stamps), else
    /// whether a control service that stamps input runs.
    private static func rig(gate: Bool, stamper: Bool?, late: UInt64 = 0, reports: Bool = true) -> Rig {
        let time = FakeTime(t0)
        time.setLate(late)
        let fake = FakeEncoder(time, reports: reports)
        let stats = InputProbeStats(gate: gate)
        let stamps = stamper.map { FakeStamps(running: $0, time: time) }
        let lines = Lines()
        let encoder = InputProbeEncoder(
            inner: fake, stats: stats, signal: stamps?.source, rule: gate ? CaptureGateRule(fps: 60) : nil,
            now: { time.now }, schedule: { deadline, work in time.schedule(deadline, work) },
            log: { lines.add($0) })
        return Rig(time: time, fake: fake, stats: stats, stamps: stamps, lines: lines, encoder: encoder)
    }

    private static func encoderChecks(_ expect: (Bool, String) -> Void) {
        var created: CVPixelBuffer?
        CVPixelBufferCreate(kCFAllocatorDefault, 16, 16, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, nil, &created)
        guard let buffer = created else {
            expect(false, "input encoder: test pixel buffer")
            return
        }
        /// The capture callback runs at `t` for a frame captured `delay` before;
        /// its stamp read takes `readDelay`.
        func frame(_ r: Rig, at t: UInt64, delay: UInt64 = 1 * ms, readDelay: UInt64 = 0) {
            r.time.advance(to: t)
            if readDelay > 0 { r.stamps?.delayNextRead(readDelay) }
            r.encoder.encode(pixelBuffer: buffer, presentationTimeStamp: CMTime(value: Int64(t / ms), timescale: 1000),
                             captureNanos: t - delay)
        }
        /// Frames every `period` for `span`, then 100 ms for a held frame to
        /// go out. Returns the clock times frames were encoded at and the
        /// capture time of the last frame offered.
        func stream(_ r: Rig, period: UInt64, span: UInt64) -> (sends: [UInt64], lastCapture: UInt64) {
            var t = t0
            var last: UInt64 = 0
            while t <= t0 + span {
                frame(r, at: t)
                last = t - 1 * ms
                t += period
            }
            r.time.advance(to: t0 + span + 100 * ms)
            return (r.fake.sentAt, last)
        }

        // Probe only: every frame goes straight through.
        do {
            let r = rig(gate: false, stamper: nil)
            for i in 0..<3 { frame(r, at: t0 + UInt64(i) * 3 * ms) }
            expect(r.fake.encoded == [t0 - 1 * ms, t0 + 2 * ms, t0 + 5 * ms], "input encoder: probe only passes every frame at once")
            let line = r.stats.fields()
            expect(line.contains("input_probe=1 input_capture=0 input_signal=0") && line.contains("gate_held=0"),
                   "input encoder: probe fields name the mode")
            r.encoder.finish()
            expect(r.fake.isFinished, "input encoder: finish reaches the encoder")
        }

        // Sustained frames faster than fps keep the stream at fps. At 60 fps
        // a gate on the gap since the last frame let one through every 15 ms
        // (66.7 fps).
        do {
            let r = rig(gate: true, stamper: nil)
            let (sends, last) = stream(r, period: 15 * ms, span: 10 * second)
            let window = maxInWindow(sends, span: second)
            expect((590...602).contains(sends.count) && window <= 62,
                   "input encoder: frames every 15 ms go out at 60 fps, not 66.7 (\(sends.count) in 10 s, at most \(window) in any 1 s)")
            expect(r.fake.encoded.last == last, "input encoder: the last frame offered is always sent")
            r.encoder.finish()
        }
        do {
            let r = rig(gate: true, stamper: nil)
            let (sends, _) = stream(r, period: 1_000_000_000 / 120, span: 10 * second)
            let window = maxInWindow(sends, span: second)
            expect((590...602).contains(sends.count) && window <= 62 && minGap(sends) >= CaptureGateRule(fps: 60).minGapNs,
                   "input encoder: a 120 Hz source goes out at 60 fps (\(sends.count) in 10 s, at most \(window) in any 1 s)")
            r.encoder.finish()
        }

        // Timers that fire late do not make the frames after them denser.
        let lateCases: [(period: UInt64, late: UInt64)] = [(15 * ms, 6 * ms), (12 * ms, 6 * ms), (1_000_000_000 / 120, 7 * ms)]
        for c in lateCases {
            let r = rig(gate: true, stamper: nil, late: c.late)
            let (sends, last) = stream(r, period: c.period, span: 10 * second)
            let window = maxInWindow(sends, span: second)
            expect((590...602).contains(sends.count) && window <= 62 && r.fake.encoded.last == last,
                   "input encoder: frames every \(Double(c.period) / 1e6) ms with timers \(c.late / ms) ms late stay at 60 fps (\(sends.count) in 10 s, at most \(window) in any 1 s)")
            r.encoder.finish()
        }

        // A capture callback that comes while a flush holds the lock: cap_cb
        // is timed as the callback arrives, so the 6 ms it then waits for
        // the lock is not in it (2.0 ms, not 8.0 ms).
        do {
            let r = rig(gate: true, stamper: true)
            frame(r, at: t0)
            frame(r, at: t0 + 3 * ms)
            _ = r.stats.fields()
            let box = BufferBox(buffer)
            let done = DispatchSemaphore(value: 0)
            let time = r.time
            let encoder = r.encoder
            let callbackDelay: UInt64 = 2 * ms
            let lockWait: UInt64 = 6 * ms
            r.fake.onNextEncode {
                // Inside the flush, under InputProbeEncoder's lock.
                let at = time.now
                let before = time.reads
                Thread.detachNewThread {
                    encoder.encode(pixelBuffer: box.buffer, presentationTimeStamp: CMTime(value: 1, timescale: 1000),
                                   captureNanos: at - callbackDelay)
                    done.signal()
                }
                // Hold the lock until that callback has read the clock (or
                // 2 s, when it only reads it after taking the lock).
                let limit = Date().addingTimeInterval(2)
                while time.reads == before && Date() < limit { usleep(1_000) }
                time.skip(lockWait)
            }
            r.time.advance(to: t0 + 30 * ms)
            let returned = done.wait(timeout: .now() + 5) == .success
            let line = r.stats.fields()
            expect(returned && r.fake.encoded.count >= 2 && line.contains("cap_cb_p50=2.0ms") && line.contains("cap_cb_max=2.0ms"),
                   "input encoder: a callback that waits for a flush holding the lock does not count the wait in cap_cb (\(line))")
            r.encoder.finish()
        }

        // A slow notifyd read inside the capture callback: the pacer decides
        // on the time the frame goes out, after the read. The frame whose
        // read took 7 ms goes out at t0 + 7 ms; the callback at t0 + 8 ms is
        // 1 ms after that and is held, not sent at once.
        do {
            let r = rig(gate: true, stamper: true)
            frame(r, at: t0, readDelay: 7 * ms)
            frame(r, at: t0 + 8 * ms)
            r.time.advance(to: t0 + 60 * ms)
            let sends = r.fake.sentAt
            expect(sends.count == 2 && sends.first == t0 + 7 * ms && minGap(sends) >= CaptureGateRule(fps: 60).minGapNs,
                   "input encoder: after a slow stamp read the next frame keeps the minimum gap from when that frame went out (sent at \(sends.map { Double($0 - t0) / 1e6 }) ms)")
            r.encoder.finish()
        }
        // The same over a 120 Hz source with every other read 7 ms slow.
        do {
            let r = rig(gate: true, stamper: true)
            r.stamps?.delayReads([7 * ms, 0])
            let (sends, _) = stream(r, period: 1_000_000_000 / 120, span: 10 * second)
            let window = maxInWindow(sends, span: second)
            expect((560...604).contains(sends.count) && window <= 62 && minGap(sends) >= CaptureGateRule(fps: 60).minGapNs,
                   "input encoder: a 120 Hz source with slow stamp reads stays at 60 fps and the minimum gap (\(sends.count) in 10 s, at most \(window) in any 1 s, min gap \(minGap(sends)) ns)")
            r.encoder.finish()
        }

        // Frames inside the minimum gap are held; a newer one replaces the
        // held one; the held frame goes out once the pacer has credit.
        do {
            let r = rig(gate: true, stamper: nil)
            frame(r, at: t0)
            frame(r, at: t0 + 3 * ms)
            frame(r, at: t0 + 5 * ms)
            expect(r.fake.encoded == [t0 - 1 * ms], "input encoder: frames inside the minimum gap are held")
            r.time.advance(to: t0 + 30 * ms)
            expect(r.fake.encoded == [t0 - 1 * ms, t0 + 4 * ms], "input encoder: the newest held frame goes out once there is credit")
            let line = r.stats.fields()
            expect(line.contains("gate_held=2") && line.contains("gate_flushed=1") && line.contains("gate_superseded=1"),
                   "input encoder: held, flushed and superseded are counted (\(line))")
            r.encoder.finish()
        }

        // A frame that has credit replaces a held one; the held frame's
        // timer then sends nothing.
        do {
            let r = rig(gate: true, stamper: nil)
            frame(r, at: t0)
            frame(r, at: t0 + 5 * ms)
            frame(r, at: t0 + 8 * ms)
            expect(r.fake.encoded == [t0 - 1 * ms, t0 + 7 * ms], "input encoder: a frame with credit passes and replaces the held one")
            r.time.advance(to: t0 + 60 * ms)
            expect(r.fake.encoded == [t0 - 1 * ms, t0 + 7 * ms], "input encoder: the replaced frame is never sent")
            r.encoder.finish()
        }

        // Input with a control service that stamps: the first frame after
        // the input passes at the input threshold, and its time is recorded.
        do {
            let r = rig(gate: true, stamper: true)
            expect(r.lines.has(prefix: "Input capture: early release on") && r.stats.fields().contains("input_signal=1"),
                   "input encoder: early release is on while a control service stamps input")
            frame(r, at: t0)
            frame(r, at: t0 + 8 * ms)
            r.time.advance(to: t0 + 12 * ms)
            r.stamps?.set(t0 + 12 * ms)
            frame(r, at: t0 + 16 * ms)
            expect(r.fake.encoded == [t0 - 1 * ms, t0 + 7 * ms, t0 + 15 * ms],
                   "input encoder: the first frame after an input passes early")
            expect(r.fake.tags == [1, 2, 3],
                   "input encoder: every frame handed on goes to the encoder with the next submit tag (got \(r.fake.tags))")
            let line = r.stats.fields()
            expect(line.contains("inputs=1 ") && line.contains("in_n=1 ") && line.contains("in_cap_p50=3.0ms")
                    && line.contains("in_handoff_p50=4.0ms")
                    && line.contains("in_enc_p50=4.0ms") && line.contains("in_enc_n=1 in_enc_all_n=1 in_enc_lost=0 "),
                   "input encoder: input-to-capture, -handoff and -encoder times are recorded; with no encoder setup in_enc equals in_handoff (\(line))")
            expect(r.stats.fields().contains("in_n=0 in_all_n=1"), "input encoder: the window restarts, the session total stays")
            r.encoder.finish()
        }

        // The encoder stamps the submit itself, after its setup (ABR change,
        // frame context): even with queue, where the frame goes in within the
        // same call, in_enc is that stamp, later than in_handoff.
        do {
            let r = rig(gate: true, stamper: true)
            frame(r, at: t0)
            frame(r, at: t0 + 8 * ms)
            r.time.advance(to: t0 + 12 * ms)
            r.stamps?.set(t0 + 12 * ms)
            r.fake.setSetup(3 * ms)
            frame(r, at: t0 + 16 * ms)
            let line = r.stats.fields()
            expect(line.contains("in_n=1 ") && line.contains("in_handoff_p50=4.0ms") && line.contains("in_enc_p50=7.0ms")
                    && line.contains("in_enc_n=1 in_enc_all_n=1 in_enc_lost=0 "),
                   "input encoder, queue: in_enc is the encoder's own submit stamp after its setup, 3 ms after in_handoff (\(line))")
            r.encoder.finish()
        }

        // An encoder that cannot report submits: in_cap and in_handoff are
        // still recorded, in_enc stays empty and nothing is counted lost.
        do {
            let r = rig(gate: true, stamper: true, reports: false)
            frame(r, at: t0)
            frame(r, at: t0 + 8 * ms)
            r.time.advance(to: t0 + 12 * ms)
            r.stamps?.set(t0 + 12 * ms)
            frame(r, at: t0 + 16 * ms)
            r.time.advance(to: t0 + 3 * second)
            expect(!r.fake.tags.isEmpty && r.fake.tags.allSatisfy { $0 == 0 },
                   "input encoder: frames to an encoder that cannot report submits go without a tag (got \(r.fake.tags))")
            let line = r.stats.fields()
            expect(line.contains("in_n=1 ") && line.contains("in_handoff_p50=4.0ms")
                    && line.contains("in_enc_n=0 in_enc_all_n=0 in_enc_lost=0 "),
                   "input encoder: with an encoder that does not report submits in_enc stays empty (\(line))")
            r.encoder.finish()
        }

        // One input's fields go into the stats in one update: a read between
        // the handoff and the encoder's report sees none of them, the next
        // read sees in_cap, in_handoff and in_enc together.
        do {
            let r = rig(gate: true, stamper: true)
            frame(r, at: t0)
            frame(r, at: t0 + 8 * ms)
            r.time.advance(to: t0 + 12 * ms)
            r.stamps?.set(t0 + 12 * ms)
            _ = r.stats.fields()
            let stats = r.stats
            let mid = Lines()
            r.fake.beforeNextSubmit { mid.add(stats.fields()) }
            frame(r, at: t0 + 16 * ms)
            let during = mid.all.first ?? "none"
            let line = r.stats.fields()
            expect(during.contains("in_n=0 in_all_n=0 ") && during.contains("in_enc_n=0 in_enc_all_n=0 in_enc_lost=0 "),
                   "input encoder, queue: a read while the frame is on its way in sees none of the input's fields (\(during))")
            expect(line.contains("in_n=1 in_all_n=1 ") && line.contains("in_enc_n=1 in_enc_all_n=1 in_enc_lost=0 ")
                    && line.contains("in_cap_p50=3.0ms") && line.contains("in_handoff_p50=4.0ms") && line.contains("in_enc_p50=4.0ms"),
                   "input encoder, queue: the next read has in_cap, in_handoff and in_enc in the same window (\(line))")
            r.encoder.finish()
        }

        // A frame the encoder refuses is reported refused and answers
        // nothing; the next frame that goes in shows the input too and
        // answers it.
        do {
            let r = rig(gate: false, stamper: true)
            r.time.advance(to: t0 + 5 * ms)
            r.stamps?.set(t0 + 5 * ms)
            r.fake.refuseNext()
            frame(r, at: t0 + 10 * ms)
            let refused = r.stats.fields()
            frame(r, at: t0 + 26 * ms)
            let line = r.stats.fields()
            expect(refused.contains("in_n=0 ") && refused.contains("in_enc_n=0 in_enc_all_n=0 in_enc_lost=0 ")
                    && line.contains("in_n=1 ") && line.contains("in_handoff_p50=5.0ms") && line.contains("in_enc_p50=21.0ms")
                    && line.contains("in_enc_n=1 in_enc_all_n=1 in_enc_lost=0 "),
                   "input encoder: a refused frame answers nothing, the next frame into the encoder does (\(refused) / \(line))")
            r.encoder.finish()
        }

        // The 2 s limit is judged by the encoder's submit time, not by when
        // the probe hears of it: a frame captured in time that only goes in
        // after 2 s (a long setup) is in_enc_lost.
        do {
            let r = rig(gate: false, stamper: true)
            r.time.advance(to: t0 + 5 * ms)
            r.stamps?.set(t0 + 5 * ms)
            r.fake.setSetup(1_500 * ms)
            frame(r, at: t0 + 565 * ms, delay: 70 * ms)
            let line = r.stats.fields()
            expect(line.contains("in_n=1 ") && line.contains("in_handoff_p50=560.0ms")
                    && line.contains("in_enc_n=0 in_enc_all_n=0 in_enc_lost=1 "),
                   "input encoder, queue: a frame that goes in more than 2 s after the input is in_enc_lost (\(line))")
            r.encoder.finish()
        }

        // Capture on, but no control service stamps input: early release
        // stays off and says so; it turns on once one does.
        do {
            let r = rig(gate: true, stamper: false)
            expect(r.lines.has(prefix: "Input capture: early release off") && r.stats.fields().contains("input_signal=0"),
                   "input encoder: no control service stamping: early release off, said in the log, input_signal=0")
            frame(r, at: t0)
            frame(r, at: t0 + 8 * ms)
            r.time.advance(to: t0 + 12 * ms)
            r.stamps?.set(t0 + 12 * ms)
            frame(r, at: t0 + 16 * ms)
            expect(r.fake.encoded == [t0 - 1 * ms, t0 + 7 * ms],
                   "input encoder: without a stamping control service a frame after an input waits for the steady rate")
            r.stamps?.setRunning(true)
            let t1 = t0 + 1_100 * ms
            r.time.advance(to: t1)
            expect(r.lines.has(prefix: "Input capture: early release on") && r.stats.fields().contains("input_signal=1"),
                   "input encoder: early release turns on within 1 s of a control service stamping")
            let before = r.fake.encoded.count
            frame(r, at: t1)
            frame(r, at: t1 + 8 * ms)
            r.time.advance(to: t1 + 12 * ms)
            r.stamps?.set(t1 + 12 * ms)
            frame(r, at: t1 + 16 * ms)
            expect(r.fake.encoded.count == before + 3 && r.fake.encoded.last == t1 + 15 * ms,
                   "input encoder: after that the first frame after an input passes early")
            r.encoder.finish()
        }

        // The control service goes away (its heartbeat goes stale): early
        // release turns off within the next presence check and says so.
        do {
            let r = rig(gate: true, stamper: true)
            expect(r.lines.has(prefix: "Input capture: early release on"), "input encoder: early release on at start")
            r.stamps?.setRunning(false)
            r.time.advance(to: t0 + 1_100 * ms)
            expect(r.lines.has(prefix: "Input capture: early release off") && r.stats.fields().contains("input_signal=0"),
                   "input encoder: early release turns off within 1 s of the control service going away")
            r.encoder.finish()
        }

        // A still screen: ScreenCaptureKit delivers no new frame at all
        // (SCFrameStatus.idle never reaches the encoder). The poll timer
        // still reads the stamp and counts the input as in_noframe.
        do {
            let r = rig(gate: false, stamper: true)
            r.time.advance(to: t0 + 5 * ms)
            r.stamps?.set(t0 + 5 * ms)
            r.time.advance(to: t0 + 700 * ms)
            expect(r.stats.fields().contains("inputs=1 in_noframe=0 in_n=0"),
                   "input encoder: a still screen is not counted before 750 ms (a capture callback may still come)")
            r.time.advance(to: t0 + 800 * ms)
            let line = r.stats.fields()
            expect(r.fake.encoded.isEmpty && line.contains("inputs=1 in_noframe=1 in_n=0"),
                   "input encoder: an input with no frame at all is counted in in_noframe (\(line))")
            r.encoder.finish()
        }
        do {
            let r = rig(gate: true, stamper: true)
            frame(r, at: t0)
            r.time.advance(to: t0 + 20 * ms)
            r.stamps?.set(t0 + 20 * ms)
            r.time.advance(to: t0 + 800 * ms)
            let line = r.stats.fields()
            expect(r.fake.encoded.count == 1 && line.contains("inputs=1 in_noframe=1 in_n=0"),
                   "input encoder: capture on, an input on a still screen is counted in in_noframe (\(line))")
            r.encoder.finish()
        }

        // In time by capture time: the frame was captured 490 ms after the
        // input but its capture callback came 70 ms later, past 500 ms. It
        // answers the input (in_cap is its capture time); not in_noframe.
        do {
            let r = rig(gate: false, stamper: true)
            r.time.advance(to: t0 + 5 * ms)
            r.stamps?.set(t0 + 5 * ms)
            frame(r, at: t0 + 565 * ms, delay: 70 * ms)
            r.time.advance(to: t0 + 1_000 * ms)
            let line = r.stats.fields()
            expect(r.fake.encoded == [t0 + 495 * ms] && line.contains("inputs=1 in_noframe=0 in_n=1 ")
                    && line.contains("in_cap_p50=490.0ms") && line.contains("in_handoff_p50=560.0ms")
                    && line.contains("in_enc_p50=560.0ms"),
                   "input encoder: a frame captured in time with a late callback answers the input (\(line))")
            r.encoder.finish()
        }
        // A first frame captured after 500 ms is in_noframe, even when its
        // callback comes before the poll would have ended the wait.
        do {
            let r = rig(gate: false, stamper: true)
            r.time.advance(to: t0 + 5 * ms)
            r.stamps?.set(t0 + 5 * ms)
            frame(r, at: t0 + 610 * ms, delay: 1 * ms)
            let line = r.stats.fields()
            expect(r.fake.encoded == [t0 + 609 * ms] && line.contains("inputs=1 in_noframe=1 in_n=0 "),
                   "input encoder: a first frame captured more than 500 ms after the input is in_noframe (\(line))")
            r.encoder.finish()
        }
        // Held across the deadline: the frame captured 497 ms after the input
        // is held by the minimum gap (the frame before the input came in a
        // late callback just before it), and the flush timer fires 60 ms late,
        // after the poll timer passed the 500 ms mark. It answers the input.
        do {
            let r = rig(gate: true, stamper: true, late: 60 * ms)
            let s = t0 + 10 * ms
            r.time.advance(to: s)
            r.stamps?.set(s)
            frame(r, at: s + 493 * ms, delay: 495 * ms)
            frame(r, at: s + 498 * ms, delay: 1 * ms)
            expect(r.fake.encoded == [s - 2 * ms], "input encoder: the frame captured in time is held by the minimum gap")
            r.time.advance(to: s + 555 * ms)
            expect(r.fake.encoded == [s - 2 * ms] && r.stats.fields().contains("in_noframe=0 "),
                   "input encoder: a poll past 500 ms with the frame still held does not count in_noframe")
            r.time.advance(to: s + 1_000 * ms)
            let line = r.stats.fields()
            expect(r.fake.encoded == [s - 2 * ms, s + 497 * ms] && line.contains("inputs=1 in_noframe=0 in_n=1 in_all_n=1 ")
                    && line.contains("in_cap_p50=497.0ms") && line.contains("gate_flushed=1 "),
                   "input encoder: the held frame flushed after the deadline answers the input (\(line))")
            r.encoder.finish()
        }

        // Replaced in the gate: the frame captured 497 ms after the input is
        // held by the minimum gap and a newer frame captured at 505 ms
        // replaces it (held too, then flushed). The input still got a frame
        // in time: in_cap is the 497 ms capture, not the 505 ms one handed
        // on; in_handoff is when that newer frame was handed on (with no
        // handoff behind the gate it goes into the encoder in the same call,
        // so in_enc is the same).
        do {
            let r = rig(gate: true, stamper: true)
            let s = t0 + 10 * ms
            r.time.advance(to: s)
            r.stamps?.set(s)
            frame(r, at: s + 500 * ms, delay: 502 * ms)
            frame(r, at: s + 502 * ms, delay: 5 * ms)
            frame(r, at: s + 506 * ms, delay: 1 * ms)
            expect(r.fake.encoded == [s - 2 * ms],
                   "input encoder: the frames captured at 497 and 505 ms are held, the newer replacing the older")
            r.time.advance(to: s + 1_000 * ms)
            let line = r.stats.fields()
            expect(r.fake.encoded == [s - 2 * ms, s + 505 * ms] && line.contains("inputs=1 in_noframe=0 in_n=1 ")
                    && line.contains("in_cap_p50=497.0ms") && line.contains("in_handoff_p50=507.5ms")
                    && line.contains("in_enc_p50=507.5ms")
                    && line.contains("gate_held=2 gate_flushed=1 gate_superseded=1 "),
                   "input encoder: a held in-time frame replaced by a later held one keeps in_cap at the in-time capture (\(line))")
            r.encoder.finish()
        }
        // The same, but the newer frame has credit and goes out at once.
        do {
            let r = rig(gate: true, stamper: true, late: 60 * ms)
            let s = t0 + 10 * ms
            r.time.advance(to: s)
            r.stamps?.set(s)
            frame(r, at: s + 493 * ms, delay: 495 * ms)
            frame(r, at: s + 498 * ms, delay: 1 * ms)
            frame(r, at: s + 506 * ms, delay: 1 * ms)
            let line = r.stats.fields()
            expect(r.fake.encoded == [s - 2 * ms, s + 505 * ms] && line.contains("inputs=1 in_noframe=0 in_n=1 ")
                    && line.contains("in_cap_p50=497.0ms") && line.contains("in_handoff_p50=506.0ms")
                    && line.contains("in_enc_p50=506.0ms")
                    && line.contains("gate_held=1 gate_flushed=0 gate_superseded=1 "),
                   "input encoder: a held in-time frame replaced by a later one sent at once keeps in_cap at the in-time capture (\(line))")
            r.encoder.finish()
        }

        // A stamp from the future does not block the real inputs after it.
        do {
            let r = rig(gate: false, stamper: true)
            r.time.advance(to: t0 + 10 * ms)
            r.stamps?.set(t0 + 10 * second)
            r.time.advance(to: t0 + 60 * ms)
            r.stamps?.set(t0 + 60 * ms)
            frame(r, at: t0 + 70 * ms, delay: 5 * ms)
            let line = r.stats.fields()
            expect(line.contains("inputs=1 ") && line.contains("in_n=1 ") && line.contains("in_cap_p50=5.0ms"),
                   "input encoder: a future stamp is ignored and the next real input is measured (\(line))")
            r.encoder.finish()
        }

        // Probe only with input: the input is matched without changing which
        // frames go out.
        do {
            let r = rig(gate: false, stamper: true)
            r.time.advance(to: t0 + 4 * ms)
            r.stamps?.set(t0 + 4 * ms)
            frame(r, at: t0 + 5 * ms, delay: 2 * ms)
            frame(r, at: t0 + 7 * ms, delay: 2 * ms)
            frame(r, at: t0 + 9 * ms, delay: 1 * ms)
            let line = r.stats.fields()
            expect(r.fake.encoded.count == 3 && line.contains("in_n=1 ") && line.contains("in_cap_p50=1.0ms"),
                   "input encoder: probe only pairs the input with the first frame after it (\(line))")
            r.encoder.finish()
        }

        // finish() drops a held frame and stops the timers.
        do {
            let r = rig(gate: true, stamper: true)
            frame(r, at: t0)
            frame(r, at: t0 + 3 * ms)
            r.encoder.finish()
            r.time.advance(to: t0 + 100 * ms)
            expect(r.fake.encoded == [t0 - 1 * ms] && r.fake.isFinished, "input encoder: finish drops the held frame")
            frame(r, at: t0 + 110 * ms)
            expect(r.fake.encoded.count == 1, "input encoder: nothing is encoded after finish")
            r.time.advance(to: t0 + 200 * ms)
            expect(r.time.pendingTimers == 0, "input encoder: finish stops the poll timer")
        }
    }

    // MARK: - InputProbeEncoder over a busy encoder (latest handoff)

    /// VideoToolbox while busy, behind the real `latest` handoff: each frame
    /// stays inside until `releaseDone`. Records the fake-clock time each
    /// frame went in and, like H264Encoder/HEVCEncoder, reports it
    /// (setSubmitHandler) inside `encode`: `.started`, then `.accepted`.
    /// After holdNextReturn the next call does not return until
    /// `letReturn`: `.started` is reported, `accepted` only then.
    private final class BusyEncoder: FrameEncoder, @unchecked Sendable {
        private let time: FakeTime
        private let lock = NSLock()
        private var handler: (@Sendable (EncoderFrameDone) -> Void)?
        private var submitted: (@Sendable (EncoderSubmit) -> Void)?
        private var inside: [UInt64] = []
        private var captures: [UInt64] = []
        private var times: [UInt64] = []
        private var tagsIn: [UInt64] = []
        private var holdNext = false
        private let held = DispatchSemaphore(value: 0)
        let entered = DispatchSemaphore(value: 0)
        let returned = DispatchSemaphore(value: 0)

        init(_ time: FakeTime) { self.time = time }

        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
            encode(pixelBuffer: pixelBuffer, presentationTimeStamp: presentationTimeStamp, captureNanos: captureNanos,
                   submitTag: 0)
        }

        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64, submitTag: UInt64) {
            let at = time.now
            lock.lock()
            captures.append(captureNanos); times.append(at); tagsIn.append(submitTag); inside.append(captureNanos)
            let report = submitted
            let hold = holdNext
            holdNext = false
            lock.unlock()
            report?(EncoderSubmit(stage: .started, tag: submitTag, captureNanos: captureNanos, submitNanos: at))
            if hold {
                entered.signal()
                held.wait()
                report?(EncoderSubmit(stage: .accepted, tag: submitTag, captureNanos: captureNanos, submitNanos: at))
                returned.signal()
            } else {
                report?(EncoderSubmit(stage: .accepted, tag: submitTag, captureNanos: captureNanos, submitNanos: at))
                entered.signal()
            }
        }

        /// The oldest frame inside comes out.
        func releaseDone() {
            lock.lock()
            let h = handler
            let out = inside.isEmpty ? nil : inside.removeFirst()
            lock.unlock()
            if let out { h?(EncoderFrameDone(captureNanos: out, delivered: true)) }
        }

        /// The next VideoToolbox call stays under way until `letReturn`.
        func holdNextReturn() { lock.lock(); holdNext = true; lock.unlock() }
        /// The held call returns (accepted).
        func letReturn() { held.signal() }

        func setFrameDoneHandler(_ handler: @escaping @Sendable (EncoderFrameDone) -> Void) -> Bool {
            lock.lock(); self.handler = handler; lock.unlock()
            return true
        }

        func setSubmitHandler(_ handler: @escaping @Sendable (EncoderSubmit) -> Void) -> Bool {
            lock.lock(); submitted = handler; lock.unlock()
            return true
        }

        /// Capture times of the frames that went in, in order.
        var encoded: [UInt64] { lock.lock(); defer { lock.unlock() }; return captures }
        /// Clock times they went in at.
        var sentAt: [UInt64] { lock.lock(); defer { lock.unlock() }; return times }
        /// Submit tags they came with.
        var tags: [UInt64] { lock.lock(); defer { lock.unlock() }; return tagsIn }
        func finish() {}
        func statsLine() -> String { "busy" }
    }

    private struct BusyRig {
        let time: FakeTime
        let busy: BusyEncoder
        let latest: LatestFrameEncoder
        let stats: InputProbeStats
        let stamps: FakeStamps
        let encoder: InputProbeEncoder
    }

    /// InputProbeEncoder -> LatestFrameEncoder (one frame in flight) ->
    /// BusyEncoder, with a control service that stamps input.
    private static func busyRig(gate: Bool) -> BusyRig {
        let time = FakeTime(t0)
        let busy = BusyEncoder(time)
        let latest = LatestFrameEncoder(inner: busy, maxInFlight: 1, outputTimeout: 5, log: { _ in })
        let stats = InputProbeStats(gate: gate)
        let stamps = FakeStamps(running: true, time: time)
        let encoder = InputProbeEncoder(
            inner: latest, stats: stats, signal: stamps.source, rule: gate ? CaptureGateRule(fps: 60) : nil,
            now: { time.now }, schedule: { deadline, work in time.schedule(deadline, work) }, log: { _ in })
        return BusyRig(time: time, busy: busy, latest: latest, stats: stats, stamps: stamps, encoder: encoder)
    }

    /// The frame that answers an input is handed on while the encoder is
    /// busy (one frame in flight, the limit), a newer frame replaces it in
    /// the `latest` handoff, and only then does the encoder take a frame:
    /// in_handoff is the hand-on time, in_enc the time the newer frame goes
    /// into the encoder. With the gate on, the gate's spacing is the handoff
    /// enqueue interval, not the encoder submit interval.
    private static func busyEncoderChecks(_ expect: (Bool, String) -> Void) {
        var created: CVPixelBuffer?
        CVPixelBufferCreate(kCFAllocatorDefault, 16, 16, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, nil, &created)
        guard let buffer = created else {
            expect(false, "input encoder, busy: test pixel buffer")
            return
        }
        func frame(_ r: BusyRig, at t: UInt64, delay: UInt64 = 1 * ms) {
            r.time.advance(to: t)
            r.encoder.encode(pixelBuffer: buffer, presentationTimeStamp: CMTime(value: Int64(t / ms), timescale: 1000),
                             captureNanos: t - delay)
        }
        func entered(_ r: BusyRig) -> Bool { r.busy.entered.wait(timeout: .now() + 2) == .success }

        // Probe only.
        do {
            let r = busyRig(gate: false)
            frame(r, at: t0)
            let firstIn = entered(r)
            r.time.advance(to: t0 + 4 * ms)
            r.stamps.set(t0 + 4 * ms)
            frame(r, at: t0 + 10 * ms)
            let parked = r.stats.fields()
            expect(firstIn && r.busy.encoded == [t0 - 1 * ms] && parked.contains("inputs=1 ") && parked.contains("in_n=0 ")
                    && parked.contains("in_enc_n=0 in_enc_all_n=0 in_enc_lost=0 "),
                   "input encoder, busy: the answering frame is handed on but not yet in the encoder: nothing recorded yet (\(parked))")
            frame(r, at: t0 + 20 * ms)
            r.time.advance(to: t0 + 30 * ms)
            r.busy.releaseDone()
            let newerIn = entered(r)
            let line = r.stats.fields()
            let c = r.latest.counters
            expect(newerIn && r.busy.encoded == [t0 - 1 * ms, t0 + 19 * ms] && r.busy.sentAt == [t0, t0 + 30 * ms]
                    && c.superseded == 1 && c.handedOff == 2,
                   "input encoder, busy: the newer frame replaced the answering one in the handoff and went in at 30 ms"
                    + " (got \(r.busy.encoded.map { Int64($0 / ms) - Int64(t0 / ms) }))")
            expect(line.contains("in_n=1 in_all_n=1 ") && line.contains("in_cap_p50=5.0ms") && line.contains("in_handoff_p50=6.0ms")
                    && line.contains("in_enc_n=1 in_enc_all_n=1 in_enc_lost=0 ") && line.contains("in_enc_p50=26.0ms")
                    && line.contains("in_cap_all_p50=5.0ms") && line.contains("in_handoff_all_p50=6.0ms")
                    && line.contains("in_enc_all_p50=26.0ms"),
                   "input encoder, busy: in_enc is the replacing frame going into the encoder, after in_handoff, in the same window (\(line))")
            r.busy.releaseDone()
            r.encoder.finish()
        }

        // Without a displayTime the capture time is the callback time: the
        // frame handed on next can carry an earlier one. It replaces the
        // answering frame in the handoff and goes in; it still answers the
        // input (frames are matched in handoff order).
        do {
            let r = busyRig(gate: false)
            frame(r, at: t0)
            let firstIn = entered(r)
            r.time.advance(to: t0 + 4 * ms)
            r.stamps.set(t0 + 4 * ms)
            frame(r, at: t0 + 10 * ms, delay: 0)
            frame(r, at: t0 + 12 * ms, delay: 4 * ms)
            r.time.advance(to: t0 + 30 * ms)
            r.busy.releaseDone()
            let newerIn = entered(r)
            let line = r.stats.fields()
            let c = r.latest.counters
            expect(firstIn && newerIn && r.busy.encoded == [t0 - 1 * ms, t0 + 8 * ms] && c.superseded == 1
                    && line.contains("in_n=1 ") && line.contains("in_cap_p50=6.0ms") && line.contains("in_handoff_p50=6.0ms")
                    && line.contains("in_enc_n=1 in_enc_all_n=1 in_enc_lost=0 ") && line.contains("in_enc_p50=26.0ms"),
                   "input encoder, busy: a replacing frame with an earlier capture time (8 ms < 10 ms) still answers the input (\(line))")
            r.busy.releaseDone()
            r.encoder.finish()
        }

        // A and C share a capture time (C has no displayTime) and B answers
        // a second input; A and B are replaced in the handoff and only C goes
        // in. The submit tag C carries ends both waits: neither input is lost.
        do {
            let r = busyRig(gate: false)
            frame(r, at: t0)
            let firstIn = entered(r)
            r.time.advance(to: t0 + 4 * ms)
            r.stamps.set(t0 + 4 * ms)
            frame(r, at: t0 + 10 * ms)
            r.time.advance(to: t0 + 12 * ms)
            r.stamps.set(t0 + 12 * ms)
            frame(r, at: t0 + 16 * ms)
            frame(r, at: t0 + 20 * ms, delay: 11 * ms)
            r.time.advance(to: t0 + 30 * ms)
            r.busy.releaseDone()
            let cIn = entered(r)
            let line = r.stats.fields()
            let c = r.latest.counters
            expect(firstIn && cIn && r.busy.encoded == [t0 - 1 * ms, t0 + 9 * ms] && r.busy.tags == [1, 4]
                    && c.superseded == 2 && c.handedOff == 2
                    && line.contains("inputs=2 ") && line.contains("in_n=2 in_all_n=2 ")
                    && line.contains("in_enc_n=2 in_enc_all_n=2 in_enc_lost=0 "),
                   "input encoder, busy: only the replacing frame C goes in (same capture time as A) and answers B's input too (\(line))")
            r.busy.releaseDone()
            r.encoder.finish()
        }

        // The answering frame's VideoToolbox call is stamped 1.99 s after the
        // input and returns only after 2.26 s, past the poll's grace: the
        // poll leaves the input to the call, which counts it in_enc at its
        // stamp.
        do {
            let r = busyRig(gate: false)
            frame(r, at: t0)
            let firstIn = entered(r)
            r.time.advance(to: t0 + 4 * ms)
            r.stamps.set(t0 + 4 * ms)
            frame(r, at: t0 + 10 * ms)
            r.time.advance(to: t0 + 1_994 * ms)
            r.busy.holdNextReturn()
            r.busy.releaseDone()
            let started = entered(r)
            r.time.advance(to: t0 + 2_264 * ms)
            let during = r.stats.fields()
            r.time.advance(to: t0 + 3 * second)
            let later = r.stats.fields()
            r.busy.letReturn()
            let back = r.busy.returned.wait(timeout: .now() + 2) == .success
            let line = r.stats.fields()
            expect(firstIn && started && back && r.busy.sentAt == [t0, t0 + 1_994 * ms]
                    && during.contains("in_n=0 ") && during.contains("in_enc_lost=0 ")
                    && later.contains("in_n=0 ") && later.contains("in_enc_lost=0 ")
                    && line.contains("in_n=1 ") && line.contains("in_handoff_p50=6.0ms")
                    && line.contains("in_enc_n=1 in_enc_all_n=1 in_enc_lost=0 ") && line.contains("in_enc_p50=1990.0ms"),
                   "input encoder, busy: a submit stamped 1.99 s after the input whose call returns after 2.26 s is in_enc, not lost"
                    + " (\(during) / \(later) / \(line))")
            r.busy.releaseDone()
            r.encoder.finish()
        }

        // Inputs keep coming while the answering frame's VideoToolbox call is
        // under way, more than the waits hold: the newer frames are handed on
        // (and replace each other in `latest`), the oldest newer waits make
        // room as lost, and the call's own input is in_enc when it returns.
        do {
            let r = busyRig(gate: false)
            frame(r, at: t0)
            let firstIn = entered(r)
            r.time.advance(to: t0 + 4 * ms)
            r.stamps.set(t0 + 4 * ms)
            frame(r, at: t0 + 10 * ms)
            r.time.advance(to: t0 + 20 * ms)
            r.busy.holdNextReturn()
            r.busy.releaseDone()
            let started = entered(r)
            let extra = EncoderSubmitMatcher.limit + 2
            for i in 0..<extra {
                let input = t0 + 30 * ms + UInt64(i) * 10 * ms
                r.time.advance(to: input)
                r.stamps.set(input)
                frame(r, at: input + 6 * ms)
            }
            let during = r.stats.fields()
            r.busy.letReturn()
            let back = r.busy.returned.wait(timeout: .now() + 2) == .success
            let returned = r.stats.fields()
            r.time.advance(to: t0 + 400 * ms)
            r.busy.releaseDone()
            let lastIn = entered(r)
            let line = r.stats.fields()
            let c = r.latest.counters
            expect(firstIn && started && back && lastIn && r.busy.tags == [1, 2, UInt64(extra + 2)]
                    && c.superseded == UInt64(extra - 1) && c.handedOff == 3
                    && during.contains("inputs=\(extra + 1) ") && during.contains("in_n=3 in_all_n=3 ")
                    && during.contains("in_enc_n=0 in_enc_all_n=0 in_enc_lost=3 ")
                    && returned.contains("in_n=1 in_all_n=4 ")
                    && returned.contains("in_enc_n=1 in_enc_all_n=1 in_enc_lost=3 ") && returned.contains("in_enc_p50=16.0ms")
                    && line.contains("in_n=15 in_all_n=19 ")
                    && line.contains("in_enc_n=15 in_enc_all_n=16 in_enc_lost=3 "),
                   "input encoder, busy: waits filling up while the answering frame's call is under way drop newer waits as lost, not that call's; its input is in_enc when it returns"
                    + " (\(during) / \(returned) / \(line))")
            r.busy.releaseDone()
            r.encoder.finish()
        }

        // Gate on: frames are handed on 8 ms apart (at least the minimum
        // handoff gap) while the encoder takes them 40 ms apart.
        do {
            let r = busyRig(gate: true)
            frame(r, at: t0)
            let firstIn = entered(r)
            frame(r, at: t0 + 8 * ms)
            r.time.advance(to: t0 + 12 * ms)
            r.stamps.set(t0 + 12 * ms)
            frame(r, at: t0 + 16 * ms)
            let parked = r.stats.fields()
            expect(firstIn && r.busy.encoded == [t0 - 1 * ms] && parked.contains("gate_held=0 ")
                    && parked.contains("in_n=0 ") && parked.contains("in_enc_n=0 "),
                   "input encoder, busy, gate: the gate hands on three frames 8 ms apart, the encoder has taken one (\(parked))")
            r.time.advance(to: t0 + 40 * ms)
            r.busy.releaseDone()
            let newerIn = entered(r)
            let line = r.stats.fields()
            let c = r.latest.counters
            expect(newerIn && r.busy.encoded == [t0 - 1 * ms, t0 + 15 * ms] && r.busy.sentAt == [t0, t0 + 40 * ms]
                    && c.superseded == 1 && c.handedOff == 2,
                   "input encoder, busy, gate: the frame handed on at 8 ms is replaced; the encoder takes the 16 ms one at 40 ms"
                    + " (got \(r.busy.encoded.map { Int64($0 / ms) - Int64(t0 / ms) }))")
            expect(line.contains("in_n=1 ") && line.contains("in_cap_p50=3.0ms") && line.contains("in_handoff_p50=4.0ms")
                    && line.contains("in_enc_n=1 ") && line.contains("in_enc_p50=28.0ms")
                    && line.contains("in_handoff_all_p50=4.0ms"),
                   "input encoder, busy, gate: in_handoff stays at the hand-on time, in_enc is when the encoder took it (\(line))")
            r.busy.releaseDone()
            r.encoder.finish()
        }

        // The frame goes in after the 2 s limit, before the poll would end
        // the wait: the encoder's submit time decides, so it is lost.
        do {
            let r = busyRig(gate: false)
            frame(r, at: t0)
            let firstIn = entered(r)
            r.time.advance(to: t0 + 4 * ms)
            r.stamps.set(t0 + 4 * ms)
            frame(r, at: t0 + 10 * ms)
            r.time.advance(to: t0 + 2_200 * ms)
            let waiting = r.stats.fields()
            r.busy.releaseDone()
            let lateIn = entered(r)
            let line = r.stats.fields()
            expect(firstIn && lateIn && waiting.contains("in_n=0 ") && waiting.contains("in_enc_lost=0 ")
                    && r.busy.sentAt == [t0, t0 + 2_200 * ms]
                    && line.contains("in_n=1 ") && line.contains("in_handoff_p50=6.0ms")
                    && line.contains("in_enc_n=0 in_enc_all_n=0 in_enc_lost=1 "),
                   "input encoder, busy: a frame that goes in 2.2 s after the input is in_enc_lost, not in_enc (\(waiting) / \(line))")
            r.busy.releaseDone()
            r.encoder.finish()
        }

        // The encoder never takes a frame again (the session ends): the
        // input handed on is counted lost once the poll's grace has passed
        // (2.25 s after it), not as in_enc.
        do {
            let r = busyRig(gate: false)
            frame(r, at: t0)
            let firstIn = entered(r)
            r.time.advance(to: t0 + 4 * ms)
            r.stamps.set(t0 + 4 * ms)
            frame(r, at: t0 + 10 * ms)
            r.time.advance(to: t0 + 2_300 * ms)
            let line = r.stats.fields()
            expect(firstIn && line.contains("in_all_n=1 ") && line.contains("in_enc_n=0 in_enc_all_n=0 in_enc_lost=1 "),
                   "input encoder, busy: an input whose frame never reaches the encoder is in_enc_lost (\(line))")
            r.busy.releaseDone()
            let lateIn = entered(r)
            expect(lateIn && r.stats.fields().contains("in_enc_all_n=0 in_enc_lost=1 "),
                   "input encoder, busy: a frame going in after that does not count it again")
            r.busy.releaseDone()
            r.encoder.finish()
        }

        // The session stops while the answering frame is parked: the handoff
        // drops it, and once it has stopped the input is counted lost.
        do {
            let r = busyRig(gate: false)
            frame(r, at: t0)
            let firstIn = entered(r)
            r.time.advance(to: t0 + 4 * ms)
            r.stamps.set(t0 + 4 * ms)
            frame(r, at: t0 + 10 * ms)
            let before = r.stats.fields()
            r.encoder.finish()
            let line = r.stats.fields()
            expect(firstIn && before.contains("in_n=0 ") && before.contains("in_enc_lost=0 ")
                    && r.busy.encoded == [t0 - 1 * ms]
                    && line.contains("in_n=1 ") && line.contains("in_enc_n=0 in_enc_all_n=0 in_enc_lost=1 "),
                   "input encoder, busy: an input whose frame the handoff dropped at stop is in_enc_lost (\(before) / \(line))")
            r.busy.releaseDone()
        }
    }
}
