import Foundation
#if canImport(ScreenCaptureKit)
import CoreMedia
import CoreVideo
@preconcurrency import ScreenCaptureKit
#endif

/// `JerisLinkHost --self-test` part for captureAutoRecovery: the real
/// CaptureRecovery, DisplayFollower and CapturedPicture with a made-up Mac
/// (`World`): fake captures, displays, viewers and a clock that only moves when
/// somebody sleeps. `World.loop` takes the steps of the capture loop in
/// JerisLinkHostMain in the same order.
///
/// A step that "never answers" really does not return. Its time limit runs out
/// only then, so no result here depends on how fast the machine is.
enum CaptureRecoverySelfTest {
    static func run() async -> Int32 {
        let check = Check()
        await stoppedByItself(check)
        await startFails(check)
        await startNeverReturns(check)
        await stopNeverReturns(check)
        await lookUpNeverReturns(check)
        await lateCallbacks(check)
        await newViewer(check)
        await viewerLeaves(check)
        await noDisplay(check)
        await triesRunOut(check)
        await displayModeChanges(check)
        await notAllowedOrStoppedByUser(check)
        await timeLimits(check)
        #if canImport(ScreenCaptureKit)
        settingIsOffByDefault(check)
        await hostCallbacks(check)
        #endif
        return check.failures == 0 ? 0 : 1
    }

    fileprivate final class Check {
        var failures = 0
        func callAsFunction(_ ok: Bool, _ name: String) {
            print("\(ok ? "PASS" : "FAIL") capture recovery: \(name)")
            if !ok { failures += 1 }
        }
    }

    private static let broken = CaptureFailure(.other, "the stream broke")

    // MARK: - Tests

    private static func stoppedByItself(_ check: Check) async {
        let w = World()
        w.whileRunning(1) { c in
            c.frame()
            w.pass(2)
            c.stopsByItself(broken)
        }
        let over = await w.run()
        check(over && w.startsAt == [0, 2500], "a capture that stopped by itself starts again after 0.5 s \(w.startsAt)")
        check(w.sent == ["1 1920x1080", "2 1920x1080"], "the next picture is a fresh frame of the new capture \(w.sent)")
        check(w.pictures == ["1920x1080 at 0,4 in 1920x1088", "none", "1920x1080 at 0,4 in 1920x1088", "none"],
              "the input side has no picture in between, and the new one from its first sent frame \(w.pictures)")
        check(w.logged == ["new_frame_captured", "new_frame_sent", "stopped", "will_retry", "retry",
                           "new_frame_captured", "new_frame_sent"],
              "the log has a line for each step \(w.logged)")
        check(!w.log.contains { $0.contains("shown") || $0.contains("received") },
              "the log does not claim what the viewer sees")

        // While the loop looks at the display again and again after a change.
        let settling = World()
        settling.whileRunning(1) { c in c.frame(); settling.displayChanges() }
        settling.at(1.5) { settling.capture(1).stopsByItself(broken) }
        let settled = await settling.run()
        check(settled && settling.startsAt == [0, 2000], "also while the loop waits for a display change to settle \(settling.startsAt)")
    }

    private static func startFails(_ check: Check) async {
        let w = World()
        w.answers[1] = .init(start: .fails(broken))
        w.answers[2] = .init(start: .fails(CaptureFailure(.noDisplay, "nothing to capture")))
        let over = await w.run()
        check(over && w.startsAt == [0, 500, 1500] && w.stops == [1, 2, 3], "a start that fails is tried again \(w.startsAt)")
        check(w.overlaps == 0, "each failed start is cleaned up before the next one")

        // The start ends after its limit, but before the recovery gives up.
        let slow = World()
        slow.answers[1] = .init(start: .late)
        let slowOver = await slow.run()
        check(slowOver && slow.startsAt == [0, 10_500] && slow.stops == [1, 2] && slow.overlaps == 0,
              "a start that comes back late is stopped first, then the next one starts \(slow.startsAt)")
        check(slow.sent == ["2 1920x1080"], "nothing of the late one is sent \(slow.sent)")
    }

    private static func startNeverReturns(_ check: Check) async {
        let w = World()
        w.answers[1] = .init(start: .never)
        w.at(60) { w.viewerConnects() }
        w.at(120) { w.viewer = .gone }
        w.at(150) { w.viewer = .ready; w.viewerConnects() }
        w.at(180) { w.displayChanges() }
        w.end(at: 600)
        let over = await w.run()
        check(over && w.startsAt == [0], "a start that never returns: no second capture, whatever happens \(w.startsAt)")
        check(w.log.contains { $0.contains("gave_up reason=old_capture_not_known_to_have_ended")
                  && $0.contains("the video agent is restarted by hand") }, "the log asks for a restart by hand")
        check(w.logged.filter { $0 == "gave_up" }.count == 3, "and says so again to each viewer that connects")

        // Much later it comes up after all.
        w.letGo()
        let stopped = await w.eventually { w.stops == [1] }
        check(stopped && w.startsAt == [0], "a stream that comes up after that is stopped at once")
    }

    private static func stopNeverReturns(_ check: Check) async {
        for (answer, name) in [(World.Answer.never, "never returns"), (.fails(broken), "fails")] {
            // After the capture broke, and for a new display mode.
            let w = World()
            w.answers[1] = .init(stop: answer)
            w.whileRunning(1) { c in c.frame(); c.stopsByItself(broken) }
            w.at(60) { w.viewerConnects() }
            w.at(61) { w.displayChanges() }
            w.end(at: 600)
            let over = await w.run()
            check(over && w.startsAt == [0] && w.logged.contains("gave_up"),
                  "a stop that \(name): no second capture \(w.startsAt)")
            w.letGo()

            let m = World()
            m.answers[1] = .init(stop: answer)
            m.whileRunning(1) { c in c.frame(); m.display = .big; m.displayChanges() }
            m.end(at: 600)
            let modeOver = await m.run()
            check(modeOver && m.startsAt == [0] && m.sent == ["1 1920x1080"],
                  "a stop that \(name) after a display change: no second capture")
            m.letGo()
        }
    }

    private static func lookUpNeverReturns(_ check: Check) async {
        let w = World()
        w.lookUpAnswers[1] = .never
        w.end(at: 600)
        let over = await w.run()
        check(over && w.startsAt.isEmpty && w.lookUps == 1, "a display look-up that never returns: no second one next to it")
        check(w.logged.filter { $0 == "will_retry" }.count == 5 && w.log.contains { $0.contains("gave_up reason=tries_used") },
              "and it counts as a failed try")
        w.letGo()

        let late = World()
        late.lookUpAnswers[1] = .late
        late.display = .big
        late.at(5) { late.display = .small }
        let lateOver = await late.run()
        check(lateOver && late.sent == ["1 1920x1080"] && late.lookUps == 2, "an answer that comes late is asked again \(late.sent)")

        let running = World()
        running.lookUpAnswers[2] = .never
        running.whileRunning(1) { c in
            c.frame()
            running.displayChanges()
            _ = await running.eventually { running.lookUps == 2 }
            c.stopsByItself(broken)
        }
        running.end(at: 60)
        let runningOver = await running.run()
        check(runningOver && running.log.contains { $0.contains("capture.stopped capture=1") } && running.stops == [1],
              "while a capture runs, a look-up without an answer does not hide that it stopped")
        running.letGo()
    }

    private static func lateCallbacks(_ check: Check) async {
        let w = World()
        w.whileRunning(1) { c in
            c.frame()
            c.stopsByItself(broken)
            c.frame()
            c.stopsByItself(broken)
        }
        let touched = Flag()
        w.whileRunning(2) { c in
            w.capture(1).frame()
            c.frame()
            w.capture(1).frame()
            w.capture(1).stopsByItself(broken)
            if w.needsAttention { touched.set() }
            w.pass(5)
            c.frame()
            w.finish()
        }
        let over = await w.run()
        check(over && !touched.isSet && w.startsAt == [0, 500], "a late stop report of the old capture does not stop the new one \(w.startsAt)")
        check(w.sent == ["1 1920x1080", "2 1920x1080", "2 1920x1080"],
              "frames of a capture that has stopped, and of an old one, are not sent \(w.sent)")
        check(w.logged.filter { $0 == "stopped" }.count == 1 && w.logged.filter { $0 == "late_stop_ignored" }.count == 2,
              "one stop is one failure")
    }

    private static func newViewer(_ check: Check) async {
        // While a capture runs well.
        let well = World()
        let touched = Flag()
        well.whileRunning(1) { c in
            c.frame()
            for _ in 1...5 {
                well.pass(1)
                well.viewerConnects()
                if well.needsAttention || !c.frame() { touched.set() }
            }
            well.finish()
        }
        let wellOver = await well.run()
        check(wellOver && !touched.isSet && well.startsAt == [0] && well.stops == [1] && well.sent.count == 6,
              "a new viewer does not restart a capture that runs")

        // Between two tries: the schedule stays, and there is one capture.
        let retry = World()
        for n in 2...4 { retry.answers[n] = .init(start: .fails(broken)) }
        retry.whileRunning(1) { c in c.frame(); c.stopsByItself(broken) }
        retry.at(2) { retry.viewerConnects() }
        let retryOver = await retry.run()
        check(retryOver && retry.startsAt == [0, 500, 1500, 3500, 7500] && retry.overlaps == 0,
              "a viewer that connects between two tries gets the next one \(retry.startsAt)")

        // It connects while the last tries fail, or long after: one more series.
        for connects in [10.0, 300] {
            let w = World()
            w.answersAfter = .init(start: .fails(broken))
            w.at(connects) { w.viewerConnects() }
            w.end(at: 3600)
            let over = await w.run()
            let first = [0, 500, 1500, 3500, 7500, 15_500]
            let again = Int(max(connects * 1000, 15_500))
            check(over && w.startsAt == first + first.dropFirst().map { again + $0 },
                  "a viewer that connects after \(Int(connects)) s gets one more series after the first \(w.startsAt)")
        }
    }

    private static func viewerLeaves(_ check: Check) async {
        let w = World()
        w.answers[2] = .init(start: .fails(broken))
        w.whileRunning(1) { c in c.frame(); c.stopsByItself(broken) }
        w.at(1) { w.viewer = .gone }
        w.at(100) { w.viewer = .ready }
        let over = await w.run()
        check(over && w.startsAt == [0, 500, 100_000], "no try after the viewer left, a new capture when one is back \(w.startsAt)")
        check(w.logged.contains("recovery_over") && w.stops == [1, 2, 3], "what was left of the old one is over by then")

        let session = World()
        session.whileRunning(1) { c in c.frame(); session.viewer = .noSession; c.stopsByItself(broken) }
        session.at(8) { session.viewer = .ready }
        let sessionOver = await session.run()
        check(sessionOver && session.startsAt == [0, 8000], "no try while the viewer has no session \(session.startsAt)")

        // It leaves during the look-up of a try.
        let during = World()
        during.whileRunning(1) { c in c.frame(); c.stopsByItself(broken) }
        during.whenLookingUp(2) { during.viewer = .gone }
        during.end(at: 60)
        let duringOver = await during.run()
        check(duringOver && during.startsAt == [0], "a viewer that leaves during the look-up gets no capture")

        let waiting = World()
        waiting.display = nil
        waiting.at(20) { waiting.viewer = .gone }
        waiting.at(30) { waiting.display = .small }
        waiting.end(at: 600)
        let waitingOver = await waiting.run()
        check(waitingOver && waiting.startsAt.isEmpty && waiting.lookUps <= 21 && waiting.logged == ["no_display", "recovery_over"],
              "waiting for a display ends when the viewer leaves")
    }

    private static func noDisplay(_ check: Check) async {
        // From the start.
        let w = World()
        w.display = nil
        w.at(30) { w.display = .small }
        let over = await w.run()
        check(over && w.startsAt == [30_000] && w.sent == ["1 1920x1080"],
              "without a display at the first look-up it waits, and starts when there is one \(w.startsAt)")
        check(w.logged == ["no_display", "display_back", "new_frame_captured", "new_frame_sent"], "with a line for both \(w.logged)")

        // The display goes away and the capture stops, as macOS reports it.
        let gone = World()
        gone.whileRunning(1) { c in
            c.frame()
            gone.pass(6)
            gone.display = nil
            c.stopsByItself(CaptureFailure(.noDisplay, "nothing to capture"))
        }
        gone.at(20) { gone.display = .big }
        let goneOver = await gone.run()
        check(goneOver && gone.startsAt == [0, 20_500] && gone.sent == ["1 1920x1080", "2 3840x2160"],
              "a capture that lost its display comes back with it, in its new size \(gone.startsAt) \(gone.sent)")
        check(gone.logged.filter { $0 == "will_retry" }.count == 1, "waiting for a display uses no tries")

        // It never comes back in time; macOS reports one later.
        let never = World()
        never.display = nil
        never.at(400) { never.display = .small }
        never.at(500) { never.displayChanges() }
        let neverOver = await never.run()
        check(neverOver && never.log.contains { $0.contains("gave_up reason=no_display") } && never.startsAt == [500_000],
              "after 180 s it gives up until the display changes \(never.startsAt)")
        check((180...182).contains(never.lookUpsAt.filter { $0 < 400_000 }.count), "with one look-up a second until then")

        let forever = World()
        forever.display = nil
        forever.end(at: 7200)
        let foreverOver = await forever.run()
        check(foreverOver && forever.lookUps <= 182, "and none after it gave up (\(forever.lookUps))")
    }

    private static func triesRunOut(_ check: Check) async {
        let w = World()
        w.answersAfter = .init(start: .fails(broken))
        w.end(at: 7200)
        let over = await w.run()
        check(over && w.startsAt == [0, 500, 1500, 3500, 7500, 15_500],
              "five more tries, after 0.5, 1, 2, 4 and 8 s, then none for two hours \(w.startsAt)")
        check(w.log.contains { $0.contains("gave_up reason=tries_used") }, "the log says that it gave up")

        // Each one starts, shows something and stops: still five.
        let flaky = World()
        flaky.whileRunningAny { c in c.frame(); flaky.pass(1); c.stopsByItself(broken) }
        flaky.end(at: 7200)
        let flakyOver = await flaky.run()
        check(flakyOver && flaky.startsAt.count == 6, "a capture that starts and stops again uses up its tries too \(flaky.startsAt)")

        // The count starts again after 60 s of a running capture, not before.
        for (seconds, starts) in [(59.0, 6), (60, 20)] {
            let long = World()
            long.whileRunningAny { c in
                c.frame()
                long.pass(seconds)
                if c.number == 20 { long.finish() } else { c.stopsByItself(broken) }
            }
            long.end(at: 7200)
            let longOver = await long.run()
            check(longOver && long.startsAt.count == starts, "captures that stop after \(Int(seconds)) s: \(starts) starts (\(long.startsAt.count))")
        }

        // Without a frame it did not run well, however long it took.
        let silent = World()
        silent.whileRunningAny { c in silent.pass(300); c.stopsByItself(broken) }
        silent.end(at: 7200)
        let silentOver = await silent.run()
        check(silentOver && silent.startsAt.count == 6, "a capture without a frame does not start a new count")

        // A display that comes and goes after it gave up: one series each.
        let display = World()
        display.answersAfter = .init(start: .fails(broken))
        display.at(100) { display.displayChanges() }
        display.end(at: 7200)
        let displayOver = await display.run()
        check(displayOver && display.startsAt.count == 11, "a display change after it gave up is worth one more series")
    }

    private static func displayModeChanges(_ check: Check) async {
        // Between two tries.
        let w = World()
        w.answers[2] = .init(start: .fails(broken))
        w.whileRunning(1) { c in c.frame(); c.stopsByItself(broken) }
        w.at(1) { w.display = .big; w.displayChanges() }
        w.whileRunning(3) { c in
            w.capture(1).frame()
            c.frame()
            w.capture(1).frame()
            c.frame()
            w.finish()
        }
        let over = await w.run()
        check(over && w.startsAt == [0, 500, 1500], "a display change does not add a try \(w.startsAt)")
        check(w.sent == ["1 1920x1080", "3 3840x2160", "3 3840x2160"], "the new capture has the new size, and no old frame is sent \(w.sent)")
        check(w.pictures.suffix(2) == ["3840x2160 at 0,0 in 3840x2160", "none"], "the input side gets the new size with it")

        // While a capture runs, as without the recovery.
        let running = World()
        running.whileRunning(1) { c in c.frame(); running.display = .big; running.displayChanges() }
        let runningOver = await running.run()
        check(runningOver && running.sent == ["1 1920x1080", "2 3840x2160"] && running.stops == [1, 2] && running.overlaps == 0,
              "a display change restarts a running capture once, in the new size \(running.sent)")
        check(!running.logged.contains("will_retry"), "and is no failure")
    }

    private static func notAllowedOrStoppedByUser(_ check: Check) async {
        let w = World()
        w.whileRunning(1) { c in c.frame(); w.allowed = false; c.stopsByItself(broken) }
        w.at(100) { w.allowed = true }
        w.at(200) { w.viewerConnects() }
        let over = await w.run()
        check(over && w.startsAt == [0, 200_500] && w.log.contains { $0.contains("gave_up reason=screen_recording_not_allowed") },
              "without the Screen Recording permission it does not try \(w.startsAt)")

        let user = World()
        user.whileRunning(1) { c in c.frame(); c.stopsByItself(CaptureFailure(.stoppedByUser, "stopped at the Mac")) }
        user.at(10) { user.viewerConnects(); user.displayChanges() }
        user.at(100) { user.viewer = .gone }
        user.at(130) { user.viewer = .ready }
        let userOver = await user.run()
        check(userOver && user.startsAt == [0, 130_000],
              "a capture that somebody at the Mac stopped starts only for a viewer that comes back later \(user.startsAt)")
    }

    /// The one part with real time: a limit ends the wait, not the work.
    private static func timeLimits(_ check: Check) async {
        let sleep: @Sendable (Duration) async -> Void = { try? await Task.sleep(for: $0, clock: .suspending) }
        let open = Flag()
        let slow = BoundedWork<Int>(timeLimit: sleep) {
            while !open.isSet { try? await Task.sleep(for: .milliseconds(1)) }
            return 7
        }
        let early = await slow.result(within: .milliseconds(50))
        open.set()
        let late = await slow.result(within: .seconds(20))
        check(early == nil && (try? late?.get()) == 7, "work that runs out of time goes on, and can be waited for again")
        let failing = await BoundedWork<Int>(timeLimit: sleep) { throw broken }.result(within: .seconds(20))
        check({ if case .failure(let e)? = failing { return e as? CaptureFailure == broken }; return false }(), "an error comes back as one")
        let d = CaptureRecoveryLimits()
        check(d.lookUp == .seconds(5) && d.start == .seconds(10) && d.stop == .seconds(10) && d.lateStart == .seconds(5)
                  && d.retryDelays == [.milliseconds(500), .seconds(1), .seconds(2), .seconds(4), .seconds(8)]
                  && d.displayWait == .seconds(180) && d.healthy == .seconds(60), "the limits are the documented ones")
    }

    #if canImport(ScreenCaptureKit)
    /// video-settings.plist without the key, or with one that is not true,
    /// gives the settings, the options and the log line it gave before.
    private static func settingIsOffByDefault(_ check: Check) {
        func settings(_ value: Any?) -> PersistedVideoSettings {
            var dict: [String: Any] = ["codec": "hevc", "bitrateMbps": 18]
            dict["captureAutoRecovery"] = value
            return PersistedVideoSettings(dictionary: dict)
        }
        let without = settings(nil)
        let line = "codec=hevc bitrate=18 Mbps fps=60 captureQueueDepth=5 keepDisplayAwake=false \(without.pacing.summary) nack=on abr=on audio=on"
        check(!without.captureAutoRecovery && without.summary == line && !Options().captureAutoRecovery,
              "the setting is off when it is missing, and the start line is the old one")
        let off: [Any] = [false, 0, 2, "false", "yes", "", [String](), Data()]
        check(off.allSatisfy { settings($0) == without && settings($0).summary == line }, "anything that is not true leaves it off")
        let on: [Any] = [true, 1, "true", "1"]
        check(on.allSatisfy { settings($0).captureAutoRecovery && settings($0).summary == line + " captureAutoRecovery=on" },
              "true turns it on, and the start line says so")
        var rest = settings(true)
        rest.captureAutoRecovery = false
        check(rest == without, "it changes no other setting")
    }

    private final class CountingEncoder: FrameEncoder, @unchecked Sendable {
        private let lock = NSLock()
        private var count = 0
        var finished: Int { lock.lock(); defer { lock.unlock() }; return count }
        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {}
        func finish() { lock.lock(); count += 1; lock.unlock() }
        func statsLine() -> String { "" }
    }

    private final class Count: @unchecked Sendable {
        private let lock = NSLock()
        private var n = 0
        func add() { lock.lock(); n += 1; lock.unlock() }
        var value: Int { lock.lock(); defer { lock.unlock() }; return n }
    }

    /// The real ScreenCaptureHost, without a stream.
    private static func hostCallbacks(_ check: Check) async {
        let gone = SCStreamError(.noCaptureSource)
        let ends = Count()
        let plain = ScreenCaptureHost(encoder: CountingEncoder(), onError: { ends.add() })
        plain.stopped(gone)
        plain.stopped(gone)
        check(ends.value == 2, "off: every stop report goes on, as before")

        let wakes = Count()
        let watch = CaptureWatch(now: { 1 }, log: { _ in }, wake: { wakes.add() })
        let old = watch.begin()
        let encoder = CountingEncoder()
        let first = ScreenCaptureHost(encoder: encoder, ticket: old, onError: { ends.add() })
        first.stopped(gone)
        first.stopped(gone)
        check(ends.value == 3 && wakes.value == 1 && watch.needsAttention && !old.frameArrived(),
              "on: the first stop report wakes the capture loop, and then the capture counts no more")
        let new = watch.begin()
        first.stopped(gone)
        check(ends.value == 3 && wakes.value == 1 && !watch.needsAttention && !old.frameArrived() && new.frameArrived(),
              "on: a late one does not touch the next capture")
        let stopped: Bool
        do { try await first.stopConfirmed(); stopped = true } catch { stopped = false }
        check(stopped && encoder.finished == 1, "on: a capture without a stream has ended, with its encoder")

        let kinds: [(any Error, CaptureFailure.Kind)] = [
            (SCStreamError(.noCaptureSource), .noDisplay), (SCStreamError(.noDisplayList), .noDisplay),
            (SCStreamError(.userDeclined), .notAllowed), (SCStreamError(.userStopped), .stoppedByUser),
            (SCStreamError(.failedToStart), .other), (SCStreamError(.failedApplicationConnectionInterrupted), .other),
            (NSError(domain: DisplayModeResolver.noDisplayDomain, code: 1), .noDisplay),
            (NSError(domain: DisplayModeResolver.noSizeDomain, code: 2), .noDisplay),
            (CaptureFailure(.stoppedByUser, "x"), .stoppedByUser), (CocoaError(.fileNoSuchFile), .other),
        ]
        check(kinds.allSatisfy { CaptureFailure($0.0).kind == $0.1 }, "ScreenCaptureKit's errors are told apart")
        check(CaptureFailure.meansAlreadyStopped(SCStreamError(.attemptToStopStreamState))
                  && !CaptureFailure.meansAlreadyStopped(SCStreamError(.internalError)) && !CaptureFailure.meansAlreadyStopped(broken),
              "only one answer means that a stream had already stopped")
    }
    #endif
}

private final class Flag: @unchecked Sendable {
    private let lock = NSLock()
    private var value = false
    func set() { lock.lock(); value = true; lock.unlock() }
    var isSet: Bool { lock.lock(); defer { lock.unlock() }; return value }
}

// MARK: - The made-up Mac

private final class World: @unchecked Sendable {
    struct Display: Sendable, Equatable {
        var width: Int
        var height: Int
        static let small = Display(width: 1920, height: 1080)
        static let big = Display(width: 3840, height: 2160)
        var text: String { "\(width)x\(height)" }
        var picture: PictureArea {
            PictureArea(displayWidth: width, displayHeight: height, width: (width + 15) / 16 * 16, height: (height + 15) / 16 * 16)
        }
    }

    /// How ScreenCaptureKit answers a call.
    enum Answer: Sendable {
        case ok
        case fails(CaptureFailure)
        /// Not before `letGo`.
        case never
        /// After its time limit, but before the recovery gives up on it.
        case late
    }
    struct Answers: Sendable {
        var start = Answer.ok
        var stop = Answer.ok
    }

    /// Limits that differ, so that a limit also says what it is for.
    static let limits: CaptureRecoveryLimits = {
        var l = CaptureRecoveryLimits()
        l.start = .seconds(10)
        l.stop = .seconds(11)
        l.lateStart = .seconds(3)
        return l
    }()

    private let lock = NSLock()
    private let monitor = DisplayChangeMonitor()
    private var clockNs: UInt64 = 0
    private var timed: [(at: UInt64, run: @Sendable () -> Void)] = []
    private var endAt: UInt64?
    private var scripts: [Int: @Sendable (Capture) async -> Void] = [:]
    private var anyScript: (@Sendable (Capture) async -> Void)?
    private var lookUpScripts: [Int: @Sendable () -> Void] = [:]
    private var _answers: [Int: Answers] = [:]
    private var _answersAfter = Answers()
    private var _lookUpAnswers: [Int: Answer] = [:]
    private var _display: Display? = .small
    private var _viewer = CaptureViewer.ready
    private var _allowed = true
    private var changes: UInt64 = 0
    private var captures: [Capture] = []
    private var starts: [UInt64] = []
    private var lookUpTimes: [UInt64] = []
    private var stopCalls: [Int] = []
    private var mayRun: Set<Int> = []
    private var _overlaps = 0
    private var _sent: [String] = []
    private var _pictures: [String] = []
    private var _log: [String] = []
    private var waiting: Set<String> = []
    private var released: Set<String> = []
    private var notice: (@Sendable () -> Void)?
    private var watch: CaptureWatch?

    private func locked<T>(_ body: () -> T) -> T { lock.lock(); defer { lock.unlock() }; return body() }

    // What a test sets.
    var answers: [Int: Answers] { get { locked { _answers } } set { locked { _answers = newValue } } }
    /// For every capture that `answers` does not name.
    var answersAfter: Answers { get { locked { _answersAfter } } set { locked { _answersAfter = newValue } } }
    var lookUpAnswers: [Int: Answer] { get { locked { _lookUpAnswers } } set { locked { _lookUpAnswers = newValue } } }
    var display: Display? { get { locked { _display } } set { locked { _display = newValue } } }
    var allowed: Bool { get { locked { _allowed } } set { locked { _allowed = newValue } } }
    var viewer: CaptureViewer {
        get { locked { _viewer } }
        // As ViewerPresence does it: only a viewer that is gone wakes the loop.
        set { locked { _viewer = newValue }; if newValue == .gone { monitor.signal() } }
    }
    /// What happens while capture `n` runs. A capture without a script sends a
    /// frame, and the test ends with that.
    func whileRunning(_ n: Int, _ script: @escaping @Sendable (Capture) async -> Void) { locked { scripts[n] = script } }
    func whileRunningAny(_ script: @escaping @Sendable (Capture) async -> Void) { locked { anyScript = script } }
    func whenLookingUp(_ n: Int, _ script: @escaping @Sendable () -> Void) { locked { lookUpScripts[n] = script } }
    func at(_ seconds: Double, _ run: @escaping @Sendable () -> Void) {
        locked { timed.append((UInt64(seconds * 1e9), run)); timed.sort { $0.at < $1.at } }
    }
    func end(at seconds: Double) { locked { endAt = UInt64(seconds * 1e9) } }

    // What a test does.
    func finish() { locked { endAt = clockNs }; monitor.signal() }
    func displayChanges() { locked { changes += 1 }; monitor.signal() }
    func viewerConnects() { locked { watch }?.viewerConnected() }
    var needsAttention: Bool { locked { watch }?.needsAttention ?? false }
    func capture(_ n: Int) -> Capture { locked { captures[n - 1] } }
    /// Everything that never answered does now.
    func letGo() { locked { released.formUnion(waiting) } }
    /// Moves the clock, with everything that happens on the way.
    func pass(_ seconds: Double) { advance(UInt64(seconds * 1e9)) }

    private func advance(_ ns: UInt64) {
        let target = locked { clockNs + ns }
        while true {
            let next: (@Sendable () -> Void)? = locked {
                guard let first = timed.first, first.at <= target else {
                    clockNs = max(clockNs, target)
                    return nil
                }
                timed.removeFirst()
                clockNs = max(clockNs, first.at)
                return first.run
            }
            guard let next else { break }
            next()
        }
        if ended { monitor.signal() }
    }

    // What a test looks at.
    var startsAt: [Int] { locked { starts.map { Int($0 / 1_000_000) } } }
    var lookUpsAt: [Int] { locked { lookUpTimes.map { Int($0 / 1_000_000) } } }
    var lookUps: Int { locked { lookUpTimes.count } }
    var stops: [Int] { locked { stopCalls } }
    /// Captures that started while another one might still run.
    var overlaps: Int { locked { _overlaps } }
    var sent: [String] { locked { _sent } }
    var pictures: [String] { locked { _pictures } }
    var log: [String] { locked { _log } }
    /// The log's events, without "capture." and the fields.
    var logged: [String] { log.map { String($0.split(separator: " ")[0].dropFirst("capture.".count)) } }

    func eventually(_ holds: @Sendable () -> Bool) async -> Bool {
        for _ in 0..<20_000 {
            if holds() { return true }
            try? await Task.sleep(for: .milliseconds(1))
        }
        return holds()
    }

    // MARK: ScreenCaptureKit

    final class Capture: @unchecked Sendable {
        let number: Int
        let display: Display
        let ticket: CaptureTicket
        private let world: World
        private let onError: @Sendable () -> Void

        init(_ world: World, _ number: Int, _ display: Display, _ ticket: CaptureTicket, onError: @escaping @Sendable () -> Void) {
            self.world = world
            self.number = number
            self.display = display
            self.ticket = ticket
            self.onError = onError
        }

        /// ScreenCaptureKit hands over a frame, and it goes out if it counts.
        @discardableResult func frame() -> Bool {
            guard ticket.frameArrived() else { return false }
            world.sends("\(number) \(display.text)")
            return true
        }

        /// ScreenCaptureKit reports that the stream ended.
        func stopsByItself(_ why: CaptureFailure) {
            guard ticket.stopReported(why) else { return }
            onError()
        }
    }

    private func sends(_ frame: String) {
        let run: (@Sendable () -> Void)? = locked {
            _sent.append(frame)
            defer { notice = nil }
            return notice
        }
        run?()
    }

    private var ended: Bool { locked { endAt.map { clockNs >= $0 } ?? false } }

    /// Answers a call to `what`, or keeps its caller waiting.
    private func answer(_ answer: Answer, _ what: String) async throws {
        switch answer {
        case .ok: return
        case .fails(let why): throw why
        case .never, .late:
            locked { _ = waiting.insert(what) }
            while !locked({ released.contains(what) }) { try? await Task.sleep(for: .milliseconds(1)) }
            locked { _ = waiting.remove(what) }
        }
    }

    /// A time limit runs out only when the call it is for does not answer.
    private func timeLimit(_ limit: Duration) async {
        let l = Self.limits
        while !Task.isCancelled {
            let over: Bool = locked {
                let what = limit == l.lookUp ? "look-up" : limit == l.stop ? "stop" : "start"
                guard waiting.contains(what), !released.contains(what) else { return false }
                let late = what == "look-up" ? _lookUpAnswers[lookUpTimes.count] : _answers[starts.count]?.start
                // The second wait for a late answer gets it.
                if case .late? = late, limit == l.lateStart || (what == "look-up" && waited.contains(what)) {
                    released.insert(what)
                    return false
                }
                waited.insert(what)
                return true
            }
            if over {
                advance(limit.wholeNanoseconds)
                return
            }
            try? await Task.sleep(for: .milliseconds(1))
        }
    }
    private var waited: Set<String> = []

    private func lookUp() async throws -> Display {
        let (n, script) = locked {
            lookUpTimes.append(clockNs)
            return (lookUpTimes.count, lookUpScripts[lookUpTimes.count])
        }
        let found = display
        script?()
        try await answer(lookUpAnswers[n] ?? .ok, "look-up")
        guard let found else { throw CaptureFailure(.noDisplay, "no display") }
        return found
    }

    private func start(_ c: Capture) async throws {
        let answers: Answers = locked {
            starts.append(clockNs)
            if !mayRun.isEmpty { _overlaps += 1 }
            mayRun.insert(c.number)
            return _answers[c.number] ?? _answersAfter
        }
        try await answer(answers.start, "start")
        let script = locked { scripts[c.number] ?? anyScript }
        Task.detached { [self] in
            if let script { return await script(c) }
            if c.frame() { finish() }
        }
    }

    private func stop(_ c: Capture) async throws {
        let answers: Answers = locked {
            stopCalls.append(c.number)
            return _answers[c.number] ?? _answersAfter
        }
        try await answer(answers.stop, "stop")
        locked { _ = mayRun.remove(c.number) }
    }

    // MARK: The capture loop

    /// False: the loop did not end by itself.
    func run() async -> Bool {
        let loop = Task.detached { [self] in
            await self.loop()
            locked { loopOver = true }
        }
        let over = await eventually { [self] in locked { loopOver } }
        if !over {
            finish()
            letGo()
            loop.cancel()
        }
        return over
    }
    private var loopOver = false

    private func loop() async {
        let recovery = CaptureRecovery<Display>(.init(
            findTarget: { [self] in try await lookUp() },
            viewer: { [self] in viewer },
            mayCapture: { [self] in allowed },
            displayChanges: { [self] in locked { changes } },
            ended: { [self] in ended },
            now: { [self] in locked { clockNs } },
            sleep: { [self] in
                advance($0.wholeNanoseconds)
                await Task.yield()
            },
            timeLimit: { [self] in await timeLimit($0) },
            log: { [self] line in locked { _log.append(line) } },
            wake: { [self] in monitor.signal() }), limits: Self.limits)
        locked { watch = recovery.watch }
        let picture = CapturedPicture { [self] area in locked { _pictures.append(area?.text ?? "none") } }
        var last: UInt64?

        while !ended {
            if viewer == .gone {
                if let last { picture.end(last) }
                await recovery.viewerLeft()
                while viewer == .gone, !ended { pass(0.25); await Task.yield() }
                if ended { break }
            }
            let generation = monitor.currentGeneration
            guard let target = await recovery.nextTarget() else { continue }
            let number = picture.begin(target.picture)
            last = number
            let ticket = recovery.watch.begin()
            locked { notice = { picture.firstFrameSent(number); ticket.frameSent() } }
            let capture: Capture = locked {
                let c = Capture(self, captures.count + 1, target, ticket, onError: { picture.end(number) })
                captures.append(c)
                return c
            }
            guard await recovery.start(ticket, { [self] in try await start(capture) },
                                       stop: { [self] in try await stop(capture) }) else {
                picture.end(number)
                continue
            }
            let changed: Display? = await DisplayFollower.waitForChangeOrViewerIdle(
                monitor: monitor, since: generation, deadline: nil, presence: nil,
                sleep: { await recovery.sleep($0) },
                query: { await recovery.currentTarget() },
                isChange: { $0 != target },
                alsoStop: { recovery.watch.needsAttention || viewer == .gone || ended })
            let result = await recovery.stop(ticket) { [self] in try await stop(capture) }
            if result == .notStopped {
                picture.end(number)
                continue
            }
            if result == .failed {
                picture.end(number)
                continue
            }
            if changed != nil { continue }
            picture.end(number)
        }
    }
}
