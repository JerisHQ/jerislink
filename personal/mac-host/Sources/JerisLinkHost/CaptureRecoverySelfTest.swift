import Foundation
#if canImport(ScreenCaptureKit)
import CoreMedia
import CoreVideo
@preconcurrency import ScreenCaptureKit
#endif

/// `JerisLinkHost --self-test` part for captureAutoRecovery: the real
/// CaptureRecoveryLoop, DisplayFollower and CapturedPicture with a made-up Mac
/// (`World`): fake captures, displays, viewers and a clock that only moves when
/// somebody sleeps.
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
        await endsLate(check)
        await stoppedByUserMeanwhile(check)
        await betweenTwoViewers(check)
        await justBeforeTheStart(check)
        await lookUpNeverReturns(check)
        await lateCallbacks(check)
        await newViewer(check)
        await viewerLeaves(check)
        await noDisplay(check)
        await triesRunOut(check)
        await displayModeChanges(check)
        await notAllowedOrStoppedByUser(check)
        await needsAReadyViewer(check)
        frameIDs(check)
        await timeLimits(check)
        #if canImport(ScreenCaptureKit)
        settingIsOffByDefault(check)
        await hostCallbacks(check)
        await hostTeardown(check)
        await teardownThatHangs(check)
        await realStreamAnswers(check)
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
    private static let byUser = CaptureFailure(.stoppedByUser, "stopped at the Mac")
    private static let noPermission = CaptureFailure(.notAllowed, "not allowed")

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
                  && $0.contains("the video agent is restarted by hand") }, "the log says what can help")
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

    /// The old capture ends after the recovery has given up on it.
    private static func endsLate(_ check: Check) async {
        for (answers, name) in [(World.Answers(stop: .never), "stop"), (.init(start: .never), "start"),
                                (.init(start: .neverThenFails(broken)), "start that fails in the end")] {
            let w = World()
            w.answers[1] = answers
            w.whileRunning(1) { c in if c.frame() { c.stopsByItself(broken) } }
            w.at(60) { w.letGo() }
            let over = await w.run()
            check(over && w.startsAt.count == 2 && w.startsAt[1] >= 60_500 && w.stops == [1, 2] && w.overlaps == 0,
                  "a \(name) that ends after a minute: one new capture, after its wait \(w.startsAt)")
            check(w.log.contains { $0.contains("late_stop_ended capture=1 result=stopped") }, "and the log says that the old one ended")
        }

        for (answers, name) in [(World.Answers(stop: .neverThenFails(broken)), "stop"),
                                (.init(start: .never, stop: .fails(broken)), "stop after a late start")] {
            let w = World()
            w.answers[1] = answers
            w.whileRunning(1) { c in if c.frame() { c.stopsByItself(broken) } }
            w.at(60) { w.letGo() }
            w.whenLogged("late_stop_ended capture=1 result=failed") {
                w.viewerConnects()
                w.displayChanges()
                w.end(in: 600)
            }
            let over = await w.run()
            check(over && w.startsAt == [0] && w.logged.filter { $0 == "late_stop_ended" }.count == 1,
                  "a \(name) that fails in the end: no second capture \(w.startsAt)")
        }

        // It ends between the time limit and the moment the loop notes it.
        let between = World()
        between.answers[1] = .init(stop: .never)
        between.whileRunning(1) { c in c.frame(); c.stopsByItself(broken) }
        between.whenLogged("stop_timed_out") {
            between.letGo()
            between.blockUntilNobodyWaits()
        }
        let betweenOver = await between.run()
        check(betweenOver && between.startsAt.count == 2, "one that ends just when its limit runs out is not missed \(between.startsAt)")

        // What a new capture needs is asked again.
        let refused = World()
        refused.answers[1] = .init(stop: .never)
        refused.whileRunning(1) { c in c.frame(); refused.allowed = false; c.stopsByItself(broken) }
        refused.at(60) { refused.letGo() }
        refused.whenLogged("screen_recording_not_allowed") { refused.end(in: 600) }
        let refusedOver = await refused.run()
        check(refusedOver && refused.startsAt == [0], "after a late end there still is no capture without the permission")
        let session = World()
        session.answers[1] = .init(stop: .never)
        session.whileRunning(1) { c in c.frame(); session.viewer = .noSession; c.stopsByItself(broken) }
        session.at(60) { session.letGo() }
        session.whenLogged("result=stopped") {
            let ready = session.now + 100
            session.at(ready) { session.viewer = .ready; session.readyAt = ready }
        }
        let sessionOver = await session.run()
        check(sessionOver && session.startsAt.count == 2 && session.startsAt[1] >= Int(session.readyAt * 1000),
              "nor without a viewer's session")

        // The viewer leaves meanwhile, and another one comes.
        let left = World()
        left.answers[1] = .init(stop: .never)
        left.whileRunning(1) { c in c.frame(); left.viewer = .gone }
        left.at(60) { left.letGo() }
        left.at(5000) { left.viewer = .ready }
        let leftOver = await left.run()
        check(leftOver && left.startsAt.count == 2 && left.startsAt[1] >= 5_000_000 && !left.logged.contains("will_retry"),
              "a capture that ended late does not count for the next viewer")
    }

    /// Somebody at the Mac stops the capture while the loop is ending it.
    private static func stoppedByUserMeanwhile(_ check: Check) async {
        for (first, late, name) in [(nil, false, "for a display change"), (broken, false, "after a failure"),
                                    (broken, true, "and it ends late")] as [(CaptureFailure?, Bool, String)] {
            let w = World()
            if late { w.answers[1] = .init(stop: .never) }
            w.whileRunning(1) { c in
                c.frame()
                if let first { c.stopsByItself(first) } else { w.display = .big; w.displayChanges() }
            }
            w.whenStopping(1) { c in c.stopsByItself(byUser) }
            w.at(60) { w.letGo() }
            w.whenLogged("gave_up reason=stopped_at_the_mac") {
                w.viewerConnects()
                w.displayChanges()
                w.anotherViewer()
            }
            let over = await w.run()
            check(over && w.startsAt.count == 2 && w.readyAt > 0 && w.startsAt[1] >= Int(w.readyAt * 1000) && !w.logged.contains("will_retry"),
                  "stopped at the Mac while it is being ended, \(name): only a later viewer gets a new capture \(w.startsAt)")
        }

        // Between the end of the old capture and the start of the next.
        let next = World()
        next.whileRunning(1) { c in c.frame(); next.display = .big; next.displayChanges() }
        next.whenLookingUp(3) { next.capture(1).stopsByItself(byUser) }
        next.end(at: 600)
        let nextOver = await next.run()
        check(nextOver && next.startsAt == [0], "stopped at the Mac just before the next start: no start \(next.startsAt)")

        // An older capture says so too late, and another reason changes nothing.
        let old = World()
        old.whileRunning(1) { c in c.frame(); old.display = .big; old.displayChanges() }
        old.whenStopping(1) { c in c.stopsByItself(broken) }
        old.whileRunning(2) { c in
            c.frame()
            old.capture(1).stopsByItself(byUser)
            old.pass(5)
            if c.frame() { old.finish() }
        }
        let oldOver = await old.run()
        check(oldOver && old.sent == ["1 1920x1080", "2 3840x2160", "2 3840x2160"]
                  && !old.logged.contains("will_retry") && !old.logged.contains("gave_up"),
              "a report of the capture before does not count, nor why the stream broke while it was being ended \(old.sent)")
    }

    /// The viewer has left, the old capture takes its time to end, and another
    /// viewer comes. Meanwhile somebody stops the capture at the Mac or takes the
    /// permission away.
    private static func betweenTwoViewers(_ check: Check) async {
        func world() -> World {
            let w = World()
            w.answers[1] = .init(stop: .never)
            w.whileRunning(1) { c in c.frame(); w.viewer = .gone }
            return w
        }
        // The next viewer is there, and the loop has not looked yet.
        let w = world()
        w.at(60) { w.viewer = .ready; w.capture(1).stopsByItself(byUser) }
        w.at(61) { w.letGo() }
        w.whenLogged("gave_up reason=stopped_at_the_mac") { w.anotherViewer() }
        let over = await w.run()
        check(over && w.startsAt.count == 2 && w.readyAt > 0 && w.startsAt[1] >= Int(w.readyAt * 1000),
              "stopped at the Mac when the next viewer has just come: only the one after it gets a capture \(w.startsAt)")

        // MouseMoveUDPServer has told the recovery of the next viewer, and has
        // not counted it as heard yet, for however long. At 1 s the loop is
        // still ending the old capture, and then it keeps looking for a viewer;
        // at 60 s it is waiting for one.
        for (connects, wait) in [(60.0, 0.1), (1, 0.1), (1, 20), (1, 5000)] {
            let half = world()
            half.at(connects) { half.viewerConnects(heard: false); half.capture(1).stopsByItself(byUser) }
            half.at(61) { half.letGo() }
            half.at(connects + wait) { half.viewer = .ready }
            half.at(6000) { half.viewer = .gone }
            half.at(6030) { half.viewer = .ready }
            let halfOver = await half.run()
            check(halfOver && half.startsAt.count == 2 && half.startsAt[1] >= 6_030_000 && half.log.contains { $0.contains("gave_up reason=stopped_at_the_mac") },
                  "stopped at the Mac while the next viewer is connecting, from \(connects) s on for \(wait) s: only the one after it gets a capture \(half.startsAt)")
        }
        // It is counted just after somebody has asked who is there.
        let left = Flag(), asked = Flag(), counted = Flag()
        let watch = CaptureWatch(now: { 0 }, viewer: {
            if !left.isSet || counted.isSet { return .ready }
            if asked.isSet { counted.set() }
            return .gone
        }, datagramsHeard: { counted.isSet ? 2 : 1 }, log: { _ in }, wake: {})
        if case .ticket(let old) = watch.begin() {
            left.set()
            watch.viewerConnected()
            _ = old.stopReported(byUser)
            asked.set()
        }
        _ = watch.lookForViewer()
        check(counted.isSet && watch.isStoppedByUser, "the next viewer is counted while somebody looks who is there: the stop holds")
        // It does not count as being there for longer than it is.
        let short = world()
        short.at(60) { short.viewerConnects(); short.viewer = .ready }
        short.at(90) { short.viewer = .gone }
        short.at(91) { short.capture(1).stopsByItself(byUser); short.letGo() }
        short.at(5000) { short.viewerConnects(); short.viewer = .ready }
        let shortOver = await short.run()
        check(shortOver && short.startsAt.count == 2 && short.startsAt[1] >= 5_000_000,
              "stopped at the Mac after that viewer has left as well: the next one gets a capture \(short.startsAt)")
        // Nor when it came and left while the loop waited for the old capture.
        let unseen = World()
        unseen.whileRunning(1) { c in c.frame(); unseen.viewer = .gone }
        unseen.whenStopping(1) { c in
            unseen.viewerConnects()
            unseen.viewer = .ready
            c.stopsByItself(byUser)
            unseen.pass(20)
            unseen.viewer = .gone
            unseen.viewerConnects()
            unseen.viewer = .ready
        }
        let unseenOver = await unseen.run()
        check(unseenOver && unseen.startsAt.count == 2 && !unseen.logged.contains("gave_up"),
              "stopped at the Mac for a viewer that came and left unseen: the next one gets a capture \(unseen.startsAt)")

        // Nobody is there: the next viewer connects after the stop.
        let nobody = world()
        nobody.at(60) { nobody.capture(1).stopsByItself(byUser); nobody.letGo() }
        nobody.at(5000) { nobody.viewer = .ready }
        let nobodyOver = await nobody.run()
        check(nobodyOver && nobody.startsAt.count == 2 && nobody.startsAt[1] >= 5_000_000,
              "stopped at the Mac while nobody is there: the next viewer gets a capture \(nobody.startsAt)")

        // The permission is asked for, however many viewers came and went.
        let refused = world()
        refused.at(60) { refused.allowed = false; refused.capture(1).stopsByItself(noPermission); refused.letGo() }
        refused.at(5000) { refused.viewer = .ready }
        refused.whenLogged("gave_up reason=screen_recording_not_allowed") {
            refused.anotherViewer()
            refused.whenLogged("gave_up reason=screen_recording_not_allowed") {
                refused.allowed = true
                refused.anotherViewer()
            }
        }
        let refusedOver = await refused.run()
        check(refusedOver && refused.startsAt.count == 2 && refused.startsAt[1] >= Int(refused.readyAt * 1000)
                  && refused.logged.filter { $0 == "gave_up" }.count == 3,
              "the permission is taken away while nobody is there: no capture until it is back \(refused.startsAt)")
        let back = world()
        back.at(60) { back.allowed = false; back.capture(1).stopsByItself(noPermission); back.letGo() }
        back.at(4000) { back.allowed = true }
        back.at(5000) { back.viewer = .ready }
        let backOver = await back.run()
        check(backOver && back.startsAt.count == 2 && !back.log.contains { $0.contains("screen_recording_not_allowed") },
              "taken away and given back: the next viewer gets a capture \(back.startsAt)")

        // The loop must not miss that nobody was there, or nobody ever gets in.
        // Seen once by the loop, or only when the next one connects.
        for seen in [true, false] {
            let blink = World()
            blink.whileRunning(1) { c in c.frame(); c.stopsByItself(byUser) }
            blink.at(50) {
                if seen { return blink.viewerBlinks() }
                blink.viewer = .gone
                blink.viewerConnects()
                blink.viewer = .ready
            }
            let blinkOver = await blink.run()
            check(blinkOver && blink.startsAt.count == 2 && blink.startsAt[1] >= 50_000,
                  "one viewer goes and the next one is there at once, \(seen ? "seen" : "not seen") by the loop: it gets a capture \(blink.startsAt)")
        }
        let again = World()
        again.answersAfter = .init(start: .fails(broken))
        again.at(50) { again.viewerBlinks() }
        again.end(at: 3600)
        let againOver = await again.run()
        check(againOver && again.startsAt.count == 12, "after giving up, a viewer that was gone for a moment starts a new count (\(again.startsAt.count))")
        let fast = World()
        fast.whileRunning(1) { c in
            c.frame()
            fast.viewer = .gone
            c.stopsByItself(byUser)
            fast.viewer = .ready
        }
        let fastOver = await fast.run()
        check(fastOver && fast.startsAt.count == 2, "stopped at the Mac between two viewers: the second one gets a capture \(fast.startsAt)")
        // The whole change happens while the loop waits for the old capture.
        let busy = World()
        busy.whileRunning(1) { c in c.frame(); busy.display = .big; busy.displayChanges() }
        busy.whenStopping(1) { c in
            c.stopsByItself(byUser)
            busy.viewer = .gone
            busy.viewerConnects()
            busy.viewer = .ready
        }
        let busyOver = await busy.run()
        check(busyOver && busy.startsAt.count == 2, "the viewer changes while the loop is busy: the second one gets a capture \(busy.startsAt)")
    }

    /// Between the look-up for the next capture and its start.
    private static func justBeforeTheStart(_ check: Check) async {
        for (why, name) in [(byUser, "stopped at the Mac"), (noPermission, "the permission is taken away")] {
            let w = World()
            w.whileRunning(1) { c in c.frame(); c.stopsByItself(broken) }
            w.whenLookedUp(2) {
                if why == noPermission { w.allowed = false }
                w.capture(1).stopsByItself(why)
            }
            w.whenLogged("gave_up") { w.allowed = true; w.anotherViewer() }
            let over = await w.run()
            check(over && w.startsAt.count == 2 && w.readyAt > 0 && w.startsAt[1] >= Int(w.readyAt * 1000),
                  "\(name) after the look-up and before the start: no start \(w.startsAt)")
        }

        // The viewer's session ends at the last moment. The line for a retry is
        // written when the next capture has begun, not on the way there.
        for (gone, name) in [(CaptureViewer.noSession, "the session ends"), (.gone, "the viewer leaves")] {
            let w = World()
            let early = Flag()
            w.whileRunning(1) { c in c.frame(); c.stopsByItself(broken) }
            w.whenLogged("capture.retry") {
                // Only the newest capture's frames are told as sent.
                let told = w.logged.filter { $0 == "new_frame_sent" }.count
                w.capture(1).ticket.frameSent()
                if w.logged.filter({ $0 == "new_frame_sent" }).count > told { early.set() }
                w.viewer = gone
            }
            w.at(100) { w.viewer = .ready }
            let over = await w.run()
            check(over && !early.isSet, "\(name) as the retry is logged: the next capture has begun by then \(w.startsAt)")

            let waits = World()
            waits.whileRunning(1) { c in c.frame(); c.stopsByItself(broken) }
            waits.whenLookedUp(2) { waits.viewer = gone }
            waits.at(100) { waits.viewer = .ready }
            let waitsOver = await waits.run()
            check(waitsOver && waits.startsAt.count == 2 && waits.startsAt[1] >= 100_000 && waits.logged.filter { $0 == "will_retry" }.count == 1
                      && waits.logged.filter { $0 == "retry" }.count == (gone == .gone ? 0 : 1),
                  "\(name) after the look-up: it waits, and that is no try \(waits.startsAt)")
        }

        // Allowed, says macOS, and right after that it is not any more.
        let again = World()
        again.whileRunning(1) { c in c.frame(); c.stopsByItself(noPermission) }
        again.whenLogged("gave_up") { again.anotherViewer() }
        again.whenLookedUp(2) {
            again.whenAsked { again.allowed = false; again.capture(1).stopsByItself(noPermission) }
            again.whenLogged("gave_up") { again.allowed = true; again.anotherViewer() }
        }
        let againOver = await again.run()
        check(againOver && again.startsAt.count == 2 && again.startsAt[1] >= Int(again.readyAt * 1000) && again.lookUps == 3,
              "the permission is taken away again right after the question: no start \(again.startsAt)")

        let late = World()
        late.whenLookingUp(1) { late.finish() }
        let lateOver = await late.run()
        check(lateOver && late.startsAt.isEmpty, "a timed run that ends during the look-up starts no capture")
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
        check(w.logged.first == "no_display" && w.logged.contains("display_back") && w.logged.count == 4, "with a line for both \(w.logged)")

        // The list has a display, but ScreenCaptureKit finds nothing to capture.
        let nothing = CaptureFailure(.noDisplay, "nothing to capture")
        let empty = World()
        for n in 1...8 { empty.answers[n] = .init(start: .fails(nothing)) }
        let emptyOver = await empty.run()
        check(emptyOver && empty.startsAt == (0...8).map { $0 * 1000 } && !empty.logged.contains("will_retry"),
              "a start that finds no display waits for one too, and uses no tries \(empty.startsAt)")
        let always = World()
        always.answersAfter = .init(start: .fails(nothing))
        always.end(at: 7200)
        let alwaysOver = await always.run()
        check(alwaysOver && (180...181).contains(always.startsAt.count) && always.log.contains { $0.contains("gave_up reason=no_display") },
              "for 180 s at most (\(always.startsAt.count) starts)")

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

        // One display change is one series, with or without the permission.
        let change = World()
        change.whileRunning(1) { c in c.frame(); change.allowed = false; c.stopsByItself(broken) }
        change.at(100) { change.displayChanges() }
        change.end(at: 600)
        let changeOver = await change.run()
        check(changeOver && change.startsAt == [0] && change.logged.filter { $0 == "counting_again" }.count == 1,
              "a display change counts once while the permission is missing")

        let user = World()
        user.whileRunning(1) { c in c.frame(); c.stopsByItself(CaptureFailure(.stoppedByUser, "stopped at the Mac")) }
        user.at(10) { user.viewerConnects(); user.displayChanges() }
        user.at(100) { user.viewer = .gone }
        user.at(130) { user.viewer = .ready }
        let userOver = await user.run()
        check(userOver && user.startsAt == [0, 130_000],
              "a capture that somebody at the Mac stopped starts only for a viewer that comes back later \(user.startsAt)")
    }

    private static func needsAReadyViewer(_ check: Check) async {
        let w = World()
        w.viewer = .noSession
        w.at(5) { w.viewer = .ready }
        let over = await w.run()
        check(over && w.startsAt == [5000], "the first capture waits for a viewer with a session too \(w.startsAt)")
    }

    private static func frameIDs(_ check: Check) {
        var ids = StreamFrameIDs()
        let first = ids.next(width: 1920, height: 1088, lastSent: 0)
        let same = ids.next(width: 1920, height: 1088, lastSent: 3)
        let bigger = ids.next(width: 3840, height: 2160, lastSent: 40)
        check([first, same, bigger] == [0, 3, 41], "frame ids go on, and a new size leaves one out \([first, same, bigger])")
        // The bigger one never sent a frame.
        let again = ids.next(width: 3840, height: 2160, lastSent: 40)
        let back = ids.next(width: 1920, height: 1088, lastSent: 40)
        check([again, back] == [41, 40], "it is the size that the viewer saw last that counts \([again, back])")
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
        check(d.lookUp == .seconds(5) && d.start == .seconds(10) && d.stop == .seconds(10) && d.lateStart == .seconds(15)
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

    private static func ticket(_ watch: CaptureWatch) -> CaptureTicket {
        guard case .ticket(let ticket) = watch.begin() else { fatalError("no ticket") }
        return ticket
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
        let old = ticket(watch)
        let encoder = CountingEncoder()
        let first = ScreenCaptureHost(encoder: encoder, ticket: old, onError: { ends.add() })
        first.stopped(gone)
        first.stopped(gone)
        check(ends.value == 3 && wakes.value == 1 && watch.needsAttention && !old.frameArrived(),
              "on: the first stop report wakes the capture loop, and then the capture counts no more")
        let new = ticket(watch)
        first.stopped(gone)
        check(ends.value == 3 && wakes.value == 1 && !watch.needsAttention && !old.frameArrived() && new.frameArrived(),
              "on: a late one does not touch the next capture")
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

    private struct FakeStream: CaptureStream {
        var startFails: SCStreamError.Code?
        var stopFails: SCStreamError.Code?
        let stops = Count()
        func start() async throws { if let startFails { throw SCStreamError(startFails) } }
        func stop() async throws {
            stops.add()
            if let stopFails { throw SCStreamError(stopFails) }
        }
    }

    /// What counts as the end of a stream, by the real ScreenCaptureHost.
    private static func hostTeardown(_ check: Check) async {
        func ends(_ stream: FakeStream?, reports: Bool = false) async -> (known: Bool, encoders: Int) {
            let watch = CaptureWatch(now: { 1 }, log: { _ in }, wake: {})
            let encoder = CountingEncoder()
            let host = ScreenCaptureHost(encoder: encoder, ticket: ticket(watch), onError: {})
            if let stream { try? await host.start(stream) }
            if reports { host.stopped(SCStreamError(.internalError)) }
            do { try await host.stopConfirmed() } catch { return (false, encoder.finished) }
            return (true, encoder.finished)
        }
        let never = await ends(nil)
        check(never == (true, 1), "a stream that nobody asked to start has ended")
        // ScreenCaptureKit says that it had been started already: it may run.
        let running = FakeStream(startFails: .attemptToStartStreamState, stopFails: .internalError)
        let unknown = await ends(running)
        check(unknown == (false, 0) && running.stops.value == 1, "after a start that failed, a stop that fails proves nothing")
        let stopped = await ends(FakeStream(startFails: .attemptToStartStreamState))
        check(stopped == (true, 1), "a stop that works does")
        let already = await ends(FakeStream(startFails: .failedToStart, stopFails: .attemptToStopStreamState))
        check(already == (true, 1), "so does the answer that the stream had already stopped")
        let reported = await ends(FakeStream(startFails: .failedToStart, stopFails: .internalError), reports: true)
        check(reported == (true, 1), "and the stream's own report")
        let ran = await ends(FakeStream(stopFails: .internalError))
        check(ran == (false, 0), "a stream that ran needs the same proof")

        // Off: whatever ScreenCaptureKit answers, as before.
        let encoder = CountingEncoder()
        let plain = ScreenCaptureHost(encoder: encoder, onError: {})
        let stream = FakeStream(stopFails: .internalError)
        try? await plain.start(stream)
        await plain.stop()
        check(encoder.finished == 1 && stream.stops.value == 1, "off: a stop that fails is the end, as before")
    }

    /// Finishes when it is told to.
    private final class StuckEncoder: FrameEncoder, @unchecked Sendable {
        let go = DispatchSemaphore(value: 0)
        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {}
        func finish() { go.wait() }
        func statsLine() -> String { "" }
    }

    /// Teardowns that block their thread for good: more of them than Swift has
    /// threads for tasks. The loop's time limit still runs out for each.
    private static func teardownThatHangs(_ check: Check) async {
        let count = ProcessInfo.processInfo.activeProcessorCount + 2
        let stuck = (0..<count).map { _ in StuckEncoder() }
        let callback = DispatchSemaphore(value: 0)
        let freed = Flag()
        let free: @Sendable () -> Void = {
            freed.set()
            for e in stuck { e.go.signal() }
            callback.signal()
        }
        // So that a loop that does hang fails the check, not the whole run.
        let rescue = DispatchSource.makeTimerSource(queue: DispatchQueue(label: "rescue"))
        rescue.schedule(deadline: .now() + 20)
        rescue.setEventHandler(handler: free)
        rescue.resume()
        let sleep: @Sendable (Duration) async -> Void = { try? await Task.sleep(for: $0, clock: .suspending) }
        var limits = CaptureRecoveryLimits()
        limits.stop = .milliseconds(100)
        limits.poll = .milliseconds(10)
        limits.retryDelays = [.milliseconds(10)]
        let recoveries = (0..<count).map { _ in
            CaptureRecovery<Int>(.init(
                findTarget: { 1 }, viewer: { .ready }, datagramsHeard: { 0 }, mayCapture: { true }, displayChanges: { 0 }, ended: { false },
                now: { DispatchTime.now().uptimeNanoseconds }, sleep: sleep, timeLimit: sleep, log: { _ in }, wake: {}), limits: limits)
        }
        let given = await withTaskGroup(of: Bool.self) { group in
            for (n, recovery) in recoveries.enumerated() {
                group.addTask {
                    let ticket = ticket(recovery.watch)
                    let host = ScreenCaptureHost(encoder: stuck[n], ticket: ticket, onError: {})
                    // One of them hangs in a callback instead.
                    if n == 0 { host.queue.async { callback.wait() } }
                    guard await recovery.start(ticket, { try await host.start(FakeStream()) }, stop: { try await host.stopConfirmed() })
                    else { return false }
                    return await recovery.stop(ticket, { try await host.stopConfirmed() }) == .notStopped
                }
            }
            return await group.reduce(into: 0) { $0 += $1 ? 1 : 0 }
        }
        check(given == count && !freed.isSet, "\(count) teardowns that hang: the loop goes on after its time limit (\(given))")
        free()
        let next = await recoveries[0].nextTarget()
        check(next?.target == 1, "once such a teardown has ended there can be a new capture")
        rescue.cancel()
    }

    /// What the real ScreenCaptureKit answers. Only where a capture needs no
    /// permission dialog: the CI job says so.
    private static func realStreamAnswers(_ check: Check) async {
        guard ProcessInfo.processInfo.environment["JERISLINK_SELFTEST_CAPTURE"] == "1" else { return }
        guard let target = try? await DisplayModeResolver.captureTarget() else {
            check(false, "ScreenCaptureKit: a display to capture")
            return
        }
        func stream() -> SCStream {
            SCStream(filter: SCContentFilter(display: target.display, excludingWindows: []), configuration: SCStreamConfiguration(), delegate: nil)
        }
        func code(_ work: () async throws -> Void) async -> String {
            do { try await work() } catch { return "\((error as NSError).code)" }
            return "ok"
        }
        let idle = stream(), twice = stream()
        let neverStarted = await code { try await idle.stopCapture() }
        let answers = [await code { try await twice.startCapture() }, await code { try await twice.startCapture() },
                       await code { try await twice.stopCapture() }, await code { try await twice.stopCapture() }]
        check(neverStarted == "-3808", "ScreenCaptureKit: stopping a stream that never ran: \(neverStarted)")
        check(answers == ["ok", "-3807", "ok", "-3808"], "ScreenCaptureKit: a second start fails while the stream runs: \(answers)")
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

/// StopSharingSelfTest adds the sound to it.
final class World: @unchecked Sendable {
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
        case neverThenFails(CaptureFailure)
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
    private var lookedUpScripts: [Int: @Sendable () -> Void] = [:]
    private var askedScript: (@Sendable () -> Void)?
    private var stopScripts: [Int: @Sendable (Capture) -> Void] = [:]
    private var logScripts: [(text: String, run: @Sendable () -> Void)] = []
    private var _readyAt = 0.0
    private var blinks = false
    private var _answers: [Int: Answers] = [:]
    private var _answersAfter = Answers()
    private var _lookUpAnswers: [Int: Answer] = [:]
    private var _display: Display? = .small
    private var _viewer = CaptureViewer.ready
    private var _heard: UInt64 = 0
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
    /// Calls without an answer: "start 1".
    private var waiting: Set<String> = []
    private var released: Set<String> = []
    private var waited: Set<String> = []
    private var notice: (@Sendable () -> Void)?
    private var watch: CaptureWatch?
    private var readyScript: (@Sendable (CaptureWatch) -> Void)?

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
        set {
            locked { _viewer = newValue; if newValue != .gone { _heard += 1 } }
            if newValue == .gone { monitor.signal() }
        }
    }
    /// What happens while capture `n` runs. A capture without a script sends a
    /// frame, and the test ends with that.
    func whileRunning(_ n: Int, _ script: @escaping @Sendable (Capture) async -> Void) { locked { scripts[n] = script } }
    func whileRunningAny(_ script: @escaping @Sendable (Capture) async -> Void) { locked { anyScript = script } }
    func whenLookingUp(_ n: Int, _ script: @escaping @Sendable () -> Void) { locked { lookUpScripts[n] = script } }
    /// After look-up `n`, before anything else is asked.
    func whenLookedUp(_ n: Int, _ script: @escaping @Sendable () -> Void) { locked { lookedUpScripts[n] = script } }
    /// Once, right after macOS has said whether capturing is allowed.
    func whenAsked(_ script: @escaping @Sendable () -> Void) { locked { askedScript = script } }
    /// Before the capture loop begins.
    func whenReady(_ script: @escaping @Sendable (CaptureWatch) -> Void) { locked { readyScript = script } }
    /// While capture `n` is being ended.
    func whenStopping(_ n: Int, _ script: @escaping @Sendable (Capture) -> Void) { locked { stopScripts[n] = script } }
    /// Once, right after the first line with `text`.
    func whenLogged(_ text: String, _ run: @escaping @Sendable () -> Void) { locked { logScripts.append((text, run)) } }
    func at(_ seconds: Double, _ run: @escaping @Sendable () -> Void) {
        locked { timed.append((UInt64(seconds * 1e9), run)); timed.sort { $0.at < $1.at } }
    }
    func end(at seconds: Double) { locked { endAt = UInt64(seconds * 1e9) } }
    func end(in seconds: Double) { locked { endAt = clockNs + UInt64(seconds * 1e9) } }
    var now: Double { locked { Double(clockNs) / 1e9 } }
    /// For a test that learns only while it runs when a viewer is back.
    var readyAt: Double { get { locked { _readyAt } } set { locked { _readyAt = newValue } } }

    // What a test does.
    func finish() { locked { endAt = clockNs }; monitor.signal() }
    func displayChanges() { locked { changes += 1 }; monitor.signal() }
    /// Its first datagram counts right after that, or once `viewer` is set.
    func viewerConnects(heard: Bool = true) {
        locked { watch }?.viewerConnected()
        if heard { locked { _heard += 1 } }
    }
    var needsAttention: Bool { locked { watch }?.needsAttention ?? false }
    func capture(_ n: Int) -> Capture { locked { captures[n - 1] } }
    /// Everything that never answered does now.
    func letGo() { locked { released.formUnion(waiting) } }
    func blockUntilNobodyWaits() {
        while !locked({ waiting.isEmpty }) { usleep(1000) }
        // And a moment for whoever waits for that answer.
        usleep(20_000)
    }
    /// The viewer leaves in 100 s, and 30 s later another one is there.
    func anotherViewer() {
        let gone = now + 100
        at(gone) { [self] in viewer = .gone }
        at(gone + 30) { [self] in viewer = .ready; readyAt = gone + 30 }
    }
    /// Another viewer takes its place: whoever asks next sees nobody, once.
    func viewerBlinks() { locked { blinks = true } }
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
        case .never, .neverThenFails, .late:
            locked { _ = waiting.insert(what) }
            while !locked({ released.contains(what) }) { try? await Task.sleep(for: .milliseconds(1)) }
            locked { _ = waiting.remove(what) }
            if case .neverThenFails(let why) = answer { throw why }
        }
    }

    /// A time limit runs out only when the call it is for does not answer.
    private func timeLimit(_ limit: Duration) async {
        let l = Self.limits
        let kinds = limit == l.lookUp ? ["look-up"] : limit == l.start ? ["start"] : limit == l.stop ? ["stop"] : ["start", "stop"]
        while !Task.isCancelled {
            let over: Bool = locked {
                guard let what = waiting.first(where: { what in kinds.contains { what.hasPrefix($0) } }), !released.contains(what)
                else { return false }
                // The second wait for a late answer gets it.
                if late.contains(what), waited.contains(what) {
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
    /// The calls that `Answer.late` is for.
    private var late: Set<String> {
        var all = Set(_lookUpAnswers.compactMap { n, a in if case .late = a { "look-up \(n)" } else { nil } })
        all.formUnion(_answers.compactMap { n, a in if case .late = a.start { "start \(n)" } else { nil } })
        return all
    }

    private func lookUp() async throws -> Display {
        let (n, script) = locked {
            lookUpTimes.append(clockNs)
            return (lookUpTimes.count, lookUpScripts[lookUpTimes.count])
        }
        let found = display
        script?()
        try await answer(lookUpAnswers[n] ?? .ok, "look-up \(n)")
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
        try await answer(answers.start, "start \(c.number)")
        let script = locked { scripts[c.number] ?? anyScript }
        Task.detached { [self] in
            if let script { return await script(c) }
            if c.frame() { finish() }
        }
    }

    private func stop(_ c: Capture) async throws {
        let (answers, script) = locked {
            stopCalls.append(c.number)
            return (_answers[c.number] ?? _answersAfter, stopScripts[c.number])
        }
        script?(c)
        try await answer(answers.stop, "stop \(c.number)")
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
            viewer: { [self] in
                locked {
                    defer { blinks = false }
                    return blinks ? .gone : _viewer
                }
            },
            datagramsHeard: { [self] in locked { _heard } },
            mayCapture: { [self] in
                let answer = allowed
                locked { defer { askedScript = nil }; return askedScript }?()
                return answer
            },
            displayChanges: { [self] in locked { changes } },
            ended: { [self] in
                locked { lookedUpScripts.removeValue(forKey: lookUpTimes.count) }?()
                return ended
            },
            now: { [self] in locked { clockNs } },
            sleep: { [self] in
                advance($0.wholeNanoseconds)
                await Task.yield()
            },
            timeLimit: { [self] in await timeLimit($0) },
            log: { [self] line in
                let runs: [@Sendable () -> Void] = locked {
                    _log.append(line)
                    let now = logScripts.filter { line.contains($0.text) }
                    logScripts.removeAll { line.contains($0.text) }
                    return now.map(\.run)
                }
                runs.forEach { $0() }
            },
            wake: { [self] in monitor.signal() }), limits: Self.limits)
        locked { watch = recovery.watch; return readyScript }?(recovery.watch)
        let picture = CapturedPicture { [self] area in locked { _pictures.append(area?.text ?? "none") } }
        try? await CaptureRecoveryLoop.run(
            recovery, picture: picture, monitor: monitor,
            waitForViewer: { while viewer == .gone, !ended { pass(0.25); await Task.yield() } },
            make: { target, ticket in
                let number = picture.begin(target.picture)
                let capture: Capture = locked {
                    notice = { picture.firstFrameSent(number); ticket.frameSent() }
                    let c = Capture(self, captures.count + 1, target, ticket, onError: { picture.end(number) })
                    captures.append(c)
                    return c
                }
                return RecoverableCapture(number: number, start: { [self] in try await start(capture) },
                                          stop: { [self] in try await stop(capture) }, isChange: { $0 != target }, ended: { _ in })
            })
    }
}
