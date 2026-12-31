import CoreAudio
import CoreMedia
import CoreVideo
import Foundation
@preconcurrency import ScreenCaptureKit

/// `JerisLinkHost --self-test` part for "Stop Sharing": it ends the picture and
/// the sound, whichever of the two macOS says it of. The AudioStreamer, the
/// CaptureWatch, the CaptureRecoveryLoop and the UDPFrameSender with its sockets
/// are the real ones. The streams, the viewers and the picture's clock are made
/// up, and so is macOS's report: nobody clicks anything here.
enum StopSharingSelfTest {
    static func run() async -> Int32 {
        let check = Check()
        await whoeverSaysSo(check)
        await nextViewerTooSoon(check)
        await otherReasons(check)
        await whileItStarts(check)
        await saysSoLate(check)
        await atOnce(check)
        await sessionChanges(check)
        await overAtOnce(check)
        await nobodyConnected(check)
        await stopFails(check)
        onItsWay(check)
        await afterARestart(check)
        await fileFails(check)
        await withoutRecovery(check)
        return check.failures == 0 ? 0 : 1
    }

    private final class Check {
        var failures = 0
        func callAsFunction(_ ok: Bool, _ name: String) {
            print("\(ok ? "PASS" : "FAIL") stop sharing: \(name)")
            if !ok { failures += 1 }
        }
    }

    private static let byUser = SCStreamError(.userStopped)
    private static let broken = SCStreamError(.failedApplicationConnectionInterrupted)

    /// What happens while the first capture runs. The World's time stands still
    /// until all of it has: the loop would be minutes ahead by then.
    private static func whileFirstRuns(_ w: World, _ script: @escaping @Sendable (World.Capture) async -> Void) {
        let done = Flag()
        w.whileRunning(1) { c in
            await script(c)
            done.set()
        }
        w.at(0.01) { for _ in 0..<10_000 where !done.isSet { usleep(1000) } }
    }

    private static func soundEnded(_ w: World) async { _ = await Sound.eventually { w.log.contains("sharing.ended stream=sound") } }

    // MARK: - Tests

    /// The rule itself, for each order of the two reports.
    private static func whoeverSaysSo(_ check: Check) async {
        typealias S = CaptureWatch.Stream
        for (order, name) in [([S.picture], "only the picture's stream says so"), ([.sound], "only the sound's stream says so"),
                              ([.picture, .sound], "the picture's, then the sound's"), ([.sound, .picture], "the sound's, then the picture's")] {
            let w = World(), sound = Sound(w), inVain = Counter(), frames = Counter()
            whileFirstRuns(w) { c in
                c.frame()
                await sound.plays(1, for: 1)
                for stream in order {
                    if stream == .picture { c.stopsByItself(CaptureFailure(byUser)) } else { sound.stream(1).stopsByItself(byUser) }
                }
                // Still on their way when that was said.
                if c.frame() { frames.add() }
                sound.stream(1).hands()
                if order.first == .picture { await soundEnded(w) }
            }
            for t in 1...8 { w.at(Double(t)) { if !sound.asks(1) { inVain.add() } } }
            w.at(3) { w.displayChanges() }
            w.at(23) { w.viewer = .gone }
            w.at(60) { w.viewerConnects(); w.viewer = .ready; sound.asks(2) }
            w.whileRunning(2) { c in
                c.frame()
                await sound.plays(2, for: 2)
                w.finish()
            }
            let over = await w.run()
            sound.over()
            check(over && w.stops == [1, 2] && frames.value == 0 && w.startsAt == [0, 60_000],
                  "\(name): the picture ends, and only a viewer that comes later gets one, whatever the display does \(w.startsAt)")
            check(sound.streams == 2 && sound.stream(1).stops == 1 && inVain.value == 8,
                  "\(name): the sound ends, and asking for it once a second does not bring it back (\(inVain.value) of 8 in vain)")
            check(sound.sent == [1, 1, 1, 1, 2, 2, 2, 2], "\(name): no packet leaves after that, and the later viewer hears again \(sound.sent)")
            let lines = w.log.filter { $0.hasPrefix("sharing.") }.map { $0.split(separator: " ").prefix(2).joined(separator: " ") }
            let said = order.map { "sharing.stopped_at_the_mac stream=\($0.rawValue)" }
            check(lines.filter { $0.contains("stopped_at") } == said && lines.last == "sharing.allowed_again reason=no_viewer_left"
                      && lines.filter { $0.contains("allowed") }.count == 1 && lines.contains("sharing.ended stream=picture")
                      && lines.contains("sharing.ended stream=sound")
                      && w.log.contains { $0.contains("-3817)") && $0.contains("no_picture_or_sound_until=\"no viewer has been heard for 15 s") },
                  "\(name): the log says which stream, that it was stopped at the Mac, when both had ended and when it is over \(lines)")
        }
    }

    /// Another viewer connects within 15 s: no picture for it, so no sound either.
    private static func nextViewerTooSoon(_ check: Check) async {
        for first in [CaptureWatch.Stream.picture, .sound] {
            let w = World(), sound = Sound(w), inVain = Counter()
            whileFirstRuns(w) { c in
                c.frame()
                await sound.plays(1, for: 1)
                if first == .picture { c.stopsByItself(CaptureFailure(byUser)) } else { sound.stream(1).stopsByItself(byUser) }
            }
            w.at(10) { sound.leaves(for: 2); w.viewerConnects() }
            for t in 10...18 { w.at(Double(t)) { if !sound.asks(2) { inVain.add() } } }
            w.at(33) { w.viewer = .gone }
            w.at(40) { w.viewerConnects(); w.viewer = .ready; sound.asks(3) }
            w.whileRunning(2) { c in
                c.frame()
                await sound.plays(2, for: 3)
                w.finish()
            }
            let over = await w.run()
            sound.over()
            check(over && w.startsAt == [0, 40_000] && inVain.value == 9 && sound.sent == [1, 1, 1, 1, 3, 3, 3, 3],
                  "a viewer that connects too soon gets neither picture nor sound, the one after it both (\(first.rawValue) said so) \(w.startsAt) \(sound.sent)")
        }
    }

    private static func otherReasons(_ check: Check) async {
        let w = World(), sound = Sound(w)
        whileFirstRuns(w) { c in
            c.frame()
            await sound.plays(1, for: 1)
            sound.stream(1).stopsByItself(broken)
            await sound.plays(2, for: 1)
            c.frame()
            w.finish()
        }
        let over = await w.run()
        sound.over()
        check(over && sound.sent.count == 8 && w.sent.count == 2 && w.startsAt == [0] && !w.log.contains { $0.contains("sharing.") },
              "sound that broke for another reason starts again when the viewer asks, and the picture goes on")
    }

    /// Stopped at the Mac while the sound is just starting.
    private static func whileItStarts(_ check: Check) async {
        for (answers, name) in [(Sound.Answers(make: .late), "while it looks for a display"), (.init(start: .late), "while ScreenCaptureKit starts it")] {
            for nextIsThere in [false, true] {
                let w = World(), sound = Sound(w)
                sound.answers[1] = answers
                // Without sessions nothing else tells the next viewer's sound from this one.
                sound.sessions = !nextIsThere
                whileFirstRuns(w) { c in
                    c.frame()
                    sound.asks(1)
                    await sound.waits()
                    c.stopsByItself(CaptureFailure(byUser))
                    // ScreenCaptureKit may hand over sound before the start is over.
                    if sound.streams == 1 { sound.stream(1).hands() }
                    if !nextIsThere { sound.letGo(); await soundEnded(w); sound.stream(1).hands() }
                }
                for t in 1...8 { w.at(Double(t)) { sound.asks(1) } }
                w.at(23) { w.viewer = .gone }
                // Over, and nobody has asked for anything yet.
                w.at(50) { sound.stream(1).hands() }
                w.at(60) { w.viewerConnects(); w.viewer = .ready; sound.asks(2) }
                w.whileRunning(2) { c in
                    c.frame()
                    if nextIsThere { sound.letGo(); await soundEnded(w); sound.stream(1).hands() }
                    await sound.plays(2, for: 2)
                    sound.stream(1).hands()
                    w.finish()
                }
                let over = await w.run()
                sound.over()
                let one = sound.stream(1)
                check(over && one.starts == (answers.make == .late ? 0 : 1) && one.stops == 1 && sound.sent == [2, 2, 2, 2]
                          && w.log.contains("sharing.ended stream=sound"),
                      "stopped at the Mac \(name)\(nextIsThere ? ", and that takes until the next viewer is there" : ""): it is ended at once and no packet of it leaves \(sound.sent)")
            }
        }
        // ScreenCaptureKit says so by not starting it.
        let w = World(), sound = Sound(w), inVain = Counter()
        sound.answers[1] = .init(start: .fails)
        whileFirstRuns(w) { c in
            c.frame()
            sound.asks(1)
            await sound.isOff()
        }
        for t in 1...8 { w.at(Double(t)) { if !sound.asks(1) { inVain.add() } } }
        w.end(at: 20)
        let over = await w.run()
        sound.over()
        check(over && w.startsAt == [0] && w.stops == [1] && inVain.value == 8 && sound.streams == 1,
              "a start of the sound that fails because it was stopped at the Mac ends the picture too, and is not tried again")
        // Between two packets of one buffer.
        let between = World(), half = Sound(between)
        whileFirstRuns(between) { c in
            c.frame()
            half.whenSent { c.stopsByItself(CaptureFailure(byUser)) }
            await half.plays(1, for: 1)
            between.end(in: 5)
        }
        let betweenOver = await between.run()
        half.over()
        check(betweenOver && half.sent == [1], "not even the rest of a buffer leaves \(half.sent)")
    }

    /// The sound's stream says so when it has long been ended.
    private static func saysSoLate(_ check: Check) async {
        // The next viewer already hears, or has only connected, or has not.
        for (asksBefore, name) in [(true, "when the next viewer hears its own"), (false, "when the next viewer has just connected")] {
            for error in [byUser, broken] {
                let w = World(), sound = Sound(w)
                whileFirstRuns(w) { c in
                    c.frame()
                    await sound.plays(1, for: 1)
                    c.stopsByItself(CaptureFailure(byUser))
                }
                w.at(23) { w.viewer = .gone }
                w.at(60) { w.viewerConnects(); w.viewer = .ready }
                w.whileRunning(2) { c in
                    c.frame()
                    if asksBefore { await sound.plays(2, for: 2) }
                    sound.stream(1).stopsByItself(error)
                    await sound.plays(2, for: 2)
                    c.frame()
                    w.finish()
                }
                let over = await w.run()
                defer { sound.over() }
                check(over && w.sent.count == 3 && w.startsAt == [0, 60_000] && sound.streams == 2 && sound.stream(2).stops == 0
                          && sound.sent.filter { $0 == 2 }.count == (asksBefore ? 8 : 4)
                          && w.log.contains("sharing.late_stop_ignored stream=sound") == (error.code == .userStopped),
                      "a capture of the viewer before says that it ended \(name) (\(error.code == .userStopped ? "stopped at the Mac" : "it broke")): nothing changes")
            }
        }
        // Another viewer has taken over, and nobody was gone in between.
        let taken = World(), other = Sound(taken)
        whileFirstRuns(taken) { c in
            c.frame()
            await other.plays(1, for: 1)
            other.leaves(for: 2)
            taken.viewerConnects()
            other.stream(1).stopsByItself(byUser)
            await other.plays(2, for: 2)
            other.stream(1).hands()
            taken.finish()
        }
        let takenOver = await taken.run()
        other.over()
        check(takenOver && taken.startsAt == [0] && other.sent == [1, 1, 1, 1, 2, 2, 2, 2] && !taken.log.contains { $0.contains("sharing.stopped") },
              "nor when the next viewer has taken over from one that was still there \(other.sent)")
        // The same viewer wants no more sound, and then the stream says so. It
        // had begun for this viewer, or this one went on with it: without
        // sessions a viewer can.
        for (viewer, name) in [(1, ""), (2, ", also when it had begun for the viewer before")] {
            let same = World(), quiet = Sound(same)
            quiet.sessions = false
            whileFirstRuns(same) { c in
                c.frame()
                await quiet.plays(1, for: 1)
                if viewer == 2 { same.viewerConnects(); quiet.asks(2) }
                quiet.wantsNone(viewer)
                quiet.stream(1).hands()
                quiet.stream(1).stopsByItself(byUser)
            }
            same.at(1) { quiet.asks(viewer) }
            same.end(at: 10)
            let sameOver = await same.run()
            quiet.over()
            check(sameOver && same.stops == [1] && same.startsAt == [0] && quiet.streams == 1 && quiet.sent.count == 4,
                  "one of the viewer that is still there counts, though it had been ended before\(name)")
        }
    }

    /// The one who reports it closes the way out: whatever the sound's own queue
    /// is busy with, nothing leaves in the meantime.
    private static func atOnce(_ check: Check) async {
        for starts in [false, true] {
            let gone = Flag(), watch = CaptureWatch(now: { 0 }, viewer: { gone.isSet ? .gone : .ready }, log: { _ in }, wake: {}), sound = Sound(watch)
            if starts { sound.answers[1] = .init(start: .lateThenFails) }
            if starts { sound.asks(1); await sound.waits() } else { await sound.plays(1, for: 1) }
            sound.streamer.state.suspend()
            if starts { sound.letGo() } else { sound.stream(1).reports(byUser) }
            let told = await Sound.eventually { watch.isStoppedByUser }
            sound.stream(1).hands()
            gone.set()
            let over = watch.lookForViewer() == .gone && !watch.isStoppedByUser
            sound.stream(1).hands()
            let sent = sound.sent.count
            sound.streamer.state.resume()
            sound.over()
            check(told && over && sent == (starts ? 0 : 4),
                  "\(starts ? "a start that fails because of it" : "a report") counts at once: not one packet leaves after it, also when it is over before the sound's queue has got to it (\(sent))")
        }
    }

    /// Another session takes over while the sound for the one before is still
    /// starting. The next viewer does not go on with that one, does not wait for
    /// it, and is not stopped by what it reports later.
    private static func sessionChanges(_ check: Check) async {
        enum Order: CaseIterable { case reportsAfterItConnected, reportsBefore, asksBeforeItIsAnnounced }
        for order in Order.allCases {
            let log = Lines(), watch = CaptureWatch(now: { 0 }, log: { log.add($0) }, wake: {}), sound = Sound(watch)
            sound.answers = [1: .init(start: .late), 2: .init(start: .late)]
            watch.viewerConnected()
            sound.asks(1)
            await sound.waits(1)
            if order == .reportsBefore {
                // As soon as it is announced, whatever the sound's queue is busy with.
                sound.streamer.state.suspend()
                sound.leaves(for: 2)
                sound.stream(1).reports(byUser)
                sound.streamer.state.resume()
            }
            if order == .reportsAfterItConnected { sound.leaves(for: 2) }
            watch.viewerConnected()
            sound.asks(2)
            await sound.waits(2)
            let atOnce = sound.streams == 2
            if order == .asksBeforeItIsAnnounced { sound.leaves(for: 2) }
            if order != .reportsBefore { sound.stream(1).stopsByItself(byUser) }
            // The first one ends while the second one is still starting.
            sound.letGo(1)
            let ended = await Sound.eventually { sound.stream(1).stops == 1 }
            // Longer than from one try to the next.
            if order == .reportsAfterItConnected { try? await Task.sleep(for: .milliseconds(2100)) }
            sound.asks(2)
            sound.letGo(2)
            await sound.plays(2, for: 2)
            sound.stream(1).hands()
            if sound.streams == 2 { sound.stream(2).hands() }
            sound.over()
            check(atOnce && ended && !watch.isStoppedByUser && sound.sent == Array(repeating: 2, count: 8) && sound.streams == 2
                      && log.all == ["sharing.late_stop_ignored stream=sound"],
                  "another session while the sound is starting (\(order)): that sound is ended, and the next viewer has its own \(sound.sent) \(log.all)")
        }
        // A request is from whoever was there when it came, not when its turn comes.
        let late = CaptureWatch(now: { 0 }, log: { _ in }, wake: {}), quiet = Sound(late)
        quiet.sessions = false
        late.viewerConnected()
        quiet.streamer.state.suspend()
        quiet.streamer.noteRequest(enable: true, port: 1)
        late.viewerConnected()
        quiet.streamer.state.resume()
        _ = await Sound.eventually { quiet.streamer.phase == .running }
        quiet.wantsNone(1)
        quiet.stream(1).stopsByItself(byUser)
        quiet.over()
        check(!late.isStoppedByUser, "nor does a sound that has ended and was asked for by the viewer before")
        // Whether it is about the viewer that is there now, and that it holds, is one step.
        let watch = CaptureWatch(now: { 0 }, log: { _ in }, wake: {}), connected = Flag(), told = Counter()
        for _ in 0..<3 { watch.whenSharingStops { told.add() } }
        watch.viewerConnected()
        watch.stoppedAtTheMac(.sound, CaptureFailure(byUser)) { viewer in
            Thread.detachNewThread { watch.viewerConnected(); connected.set() }
            usleep(50_000)
            return viewer == 1 && !connected.isSet
        }
        check(watch.isStoppedByUser, "nobody can connect between the question whose sound it was and the answer")
        watch.stoppedAtTheMac(.picture, CaptureFailure(byUser))
        check(told.value == 3, "whoever wants to know that it begins to hold is told once (\(told.value))")
    }

    /// The viewer had just been quiet for long enough when the stop came. Another
    /// thread finds that it is over, and the next viewer gets its capture and its
    /// sound, before everybody has been told of the stop.
    private static func overAtOnce(_ check: Check) async {
        let viewer = Counter(), heard = Counter(), over = Flag(), begun = Flag(), holder = Holder()
        let watch = CaptureWatch(now: { 0 }, viewer: { viewer.value == 1 ? .gone : .ready }, datagramsHeard: { UInt64(heard.value) }, log: { _ in }, wake: {})
        guard let socket = TestUDPSocket(),
              let sender = try? UDPFrameSender(bindIP: "127.0.0.1", clientIP: "127.0.0.1", clientPort: socket.port, packetBytes: 1200)
        else { return check(false, "over at once: sockets") }
        defer { socket.close() }
        // Told first, it gives the other thread all the time that it needs.
        watch.whenSharingStops {
            Thread.detachNewThread {
                viewer.add()
                if watch.lookForViewer() == .gone, !watch.isStoppedByUser { over.set() }
                sender.captureBegins()
                viewer.add()
                watch.viewerConnected()
                heard.add()
                for _ in 0..<2000 where holder.sound?.streamer.phase != .running { holder.sound?.asks(2); usleep(1000) }
                begun.set()
            }
            for _ in 0..<150 where !begun.isSet { usleep(1000) }
        }
        sender.follow(watch)
        let sound = Sound(watch)
        holder.sound = sound
        watch.viewerConnected()
        heard.add()
        await sound.plays(1, for: 1)
        watch.stoppedAtTheMac(.picture, CaptureFailure(byUser))
        let there = await Sound.eventually { begun.isSet }
        // The sound's queue has nothing left to do.
        let runs = sound.streamer.phase == .running
        sender.send(frameID: 1, data: Data(repeating: 1, count: 1180 * 3), keyFrame: true)
        if sound.streams == 2 { sound.stream(2).hands() }
        let sent = sender.sentPacketCount(), stops = sound.streams == 2 ? sound.stream(2).stops : -1
        sound.over()
        check(there && over.isSet && watch.timesStopped == 1, "a stop that is over at once: another thread finds that it is")
        check(sent == 3, "and it closes nothing after that: the next viewer gets its picture (\(sent) of 3 packets)")
        check(runs && stops == 0 && sound.sent.suffix(4) == [2, 2, 2, 2], "nor does it end the next viewer's sound (\(sound.sent))")
    }

    private final class Holder: @unchecked Sendable {
        private let lock = NSLock()
        private var value: Sound?
        var sound: Sound? { get { lock.lock(); defer { lock.unlock() }; return value } set { lock.lock(); value = newValue; lock.unlock() } }
    }

    /// The file that says that it holds cannot be made or removed.
    private static func fileFails(_ check: Check) async {
        let files = FileManager.default, folder = files.temporaryDirectory.appendingPathComponent("jl-stop-folder-\(getpid())"), file = folder.appendingPathComponent("stopped")
        func may(_ write: Bool) { try? files.setAttributes([.posixPermissions: write ? 0o700 : 0o500], ofItemAtPath: folder.path) }
        try? files.createDirectory(at: folder, withIntermediateDirectories: true)
        defer { may(true); try? files.removeItem(at: folder) }
        guard getuid() != 0 else { return print("stop sharing: the file is not tested as root") }
        let viewer = Counter(), log = Lines()
        func service() -> CaptureWatch {
            let watch = CaptureWatch(now: { 0 }, viewer: { viewer.value % 2 == 0 ? .ready : .gone }, log: { log.add($0) }, wake: {})
            watch.keepStop(in: file)
            return watch
        }
        func stopsAndIsOver(_ meanwhile: () -> Void = {}) -> [String] {
            let watch = service(), before = log.all.count
            watch.stoppedAtTheMac(.sound, CaptureFailure(byUser))
            let held = watch.isStoppedByUser
            meanwhile()
            viewer.add()
            _ = watch.lookForViewer()
            viewer.add()
            return held && !watch.isStoppedByUser ? log.all.dropFirst(before).filter { $0.contains("file") } : ["it did not hold, or was not over"]
        }
        let fine = stopsAndIsOver(), gone = stopsAndIsOver { try? files.removeItem(at: file) }
        may(false)
        let notMade = stopsAndIsOver()
        may(true)
        let notRemoved = stopsAndIsOver { may(false) }
        check(fine.isEmpty && gone.isEmpty && notMade == ["sharing.stop_file_not_made after_a_restart=\"picture and sound are allowed again at once\""]
                  && notRemoved.count == 1 && notRemoved[0].hasPrefix("sharing.stop_file_not_removed code=") && notRemoved[0].contains("after_a_restart=\"it holds until no viewer has been heard for 15 s"),
              "the log says when the file could not be made or removed, and what that means \(notMade + notRemoved)")
        // It is still there, and the video service starts again. Nobody is connected.
        let w = World(), sound = Sound(w, keeps: file), held = Counter()
        w.viewer = .gone
        for t in [1, 14.5, 16] { w.at(t) { if holderHolds(w) { held.add(t < 15 ? 1 : 100) } } }
        w.at(20) { w.viewerConnects(); w.viewer = .ready; sound.asks(1) }
        w.whileRunning(1) { c in
            c.frame()
            await sound.plays(1, for: 1)
            w.finish()
        }
        let over = await w.run()
        sound.over()
        check(over && files.fileExists(atPath: file.path) && held.value == 2 && w.startsAt == [20_000] && w.sent.count == 1 && sound.sent == [1, 1, 1, 1],
              "a file that stays costs the next start 15 s without a viewer, and then the next one gets picture and sound \(w.startsAt) \(sound.sent)")
    }
    private static func holderHolds(_ w: World) -> Bool { w.log.last { $0.hasPrefix("sharing.") }?.hasPrefix("sharing.still_stopped") == true }

    /// What had left the capture but not the Mac: the rest of a frame, frames in
    /// the queue, resends, and what the encoder hands over only later.
    private static func onItsWay(_ check: Check) {
        for paced in [true, false] {
            // The viewer had just left: the stop is over again at once.
            for overAtOnce in [false, true] {
                let name = "\(paced ? "paced" : "unpaced")\(overAtOnce ? ", over at once" : "")"
                let viewer = Counter(), left = Counter(), packets = paced ? 40 : 4000
                let watch = CaptureWatch(now: { 0 }, viewer: { viewer.value == 0 ? .ready : .gone }, log: { _ in }, wake: {})
                guard let socket = TestUDPSocket(),
                      let sender = try? UDPFrameSender(bindIP: "127.0.0.1", clientIP: "127.0.0.1", clientPort: socket.port, packetBytes: 1200,
                                                       pacing: paced ? UDPPacing(mbps: 2, burstBytes: 1200) : .off, retransmit: true, videoBitrateMbps: 200)
                else { check(false, "\(name): sockets"); continue }
                defer { socket.close() }
                sender.follow(watch)
                let stop: @Sendable () -> Void = {
                    watch.stoppedAtTheMac(.sound, CaptureFailure(byUser))
                    if overAtOnce { viewer.add(); _ = watch.lookForViewer() }
                }
                // Asked while a frame leaves, every 2 ms. In the middle of the first one the stop comes.
                sender.setStreamGate { [weak sender] in
                    if left.value == 0, let sender, sender.sentPacketCount() > 0 { left.add(Int(sender.sentPacketCount())); stop() }
                    return true
                }
                let frame = Data(repeating: 1, count: 1180 * packets)
                for id in UInt64(1)...3 { sender.send(frameID: id, data: frame, keyFrame: id == 1) }
                // It waits for its turn, before the rest of the frame.
                if paced { _ = sender.retransmit(frameID: 2, ranges: [.wholeFrame]) }
                for _ in 0..<5000 where left.value == 0 { usleep(1000) }
                sender.send(frameID: 4, data: frame, keyFrame: true)
                let resend = sender.retransmit(frameID: 1, ranges: [.wholeFrame])
                let sound = sender.sendAudio(Data([1, 2, 3, 4]), port: 9)
                if !overAtOnce { viewer.add(); _ = watch.lookForViewer() }
                // The encoder of the capture before has not ended yet.
                sender.send(frameID: 5, data: frame, keyFrame: true)
                let later = (1...5).map { sender.retransmit(frameID: $0, ranges: [.wholeFrame]) }
                usleep(100_000)
                check(left.value > 0 && left.value < packets && sender.sentPacketCount() == UInt64(left.value) && !watch.isStoppedByUser
                          && resend == (overAtOnce ? .miss : .held) && sound == overAtOnce && later.allSatisfy { $0 == .miss },
                      "\(name): after packet \(left.value) of a frame of \(packets) no other one leaves, then or later (\(sender.sentPacketCount()))")
                _ = socket.receiveAll(expect: .max)
                sender.captureBegins()
                sender.send(frameID: 6, data: Data(repeating: 6, count: 1180 * 3), keyFrame: true)
                func wait(for packets: Int) { for _ in 0..<2000 where sender.sentPacketCount() < UInt64(left.value + packets) { usleep(1000) } }
                wait(for: 3)
                let again = sender.retransmit(frameID: 6, ranges: [.wholeFrame])
                wait(for: 6)
                let got = socket.receiveAll(expect: 7)
                check(got.count == 6 && got.allSatisfy { $0[13] == 6 } && again == .sent(packets: 3) && sender.sendAudio(Data([1, 2, 3, 4]), port: 9),
                      "\(name): the next capture's first frame goes out whole, also once more, and its sound (\(got.count), \(again))")
            }
        }
        // It comes just before a packet of the sound leaves, or of a resend.
        let watch = CaptureWatch(now: { 0 }, log: { _ in }, wake: {}), asked = Counter()
        guard let sender = try? UDPFrameSender(bindIP: "127.0.0.1", clientIP: "127.0.0.1", clientPort: 9, packetBytes: 1200) else { return check(false, "a sender") }
        sender.follow(watch)
        sender.setStreamGate {
            asked.add()
            if asked.value == 2 { watch.stoppedAtTheMac(.picture, CaptureFailure(byUser)) }
            return true
        }
        let sound = (0..<3).map { _ in sender.sendAudio(Data([1, 2, 3, 4]), port: 9) }
        check(sound == [true, false, false] && asked.value == 2, "the sender asks again right before a packet leaves \(sound)")
    }

    /// A viewer that asks for another codec or bitrate restarts the video service.
    private static func afterARestart(_ check: Check) async {
        let file = FileManager.default.temporaryDirectory.appendingPathComponent("jl-stop-\(getpid())")
        try? FileManager.default.removeItem(at: file)
        defer { try? FileManager.default.removeItem(at: file) }
        let clock = Counter(), log = Lines()
        /// The video service as it starts: nobody has been heard yet.
        func service() -> (CaptureWatch, ViewerPresence) {
            let presence = ViewerPresence(), ns: @Sendable () -> UInt64 = { UInt64(clock.value + 1000) * 1_000_000_000 }
            let watch = CaptureWatch(now: ns, viewer: { presence.isActive(nowNs: ns()) ? .ready : .gone },
                                     datagramsHeard: { presence.datagramsHeard }, log: { log.add($0) }, wake: {})
            watch.keepStop(in: file)
            return (watch, presence)
        }
        func heard(_ s: (CaptureWatch, ViewerPresence), new: Bool = false) {
            if new { s.0.viewerConnected() }
            s.1.heard(type: 0x43, newSession: new, nowNs: UInt64(clock.value + 1000) * 1_000_000_000)
        }
        let first = service()
        heard(first, new: true)
        let free = !first.0.isStoppedByUser && !FileManager.default.fileExists(atPath: file.path)
        first.0.stoppedAtTheMac(.sound, CaptureFailure(byUser))
        // The same viewer, 3 s after the restart, and it stays for a minute.
        let second = service(), sound = Sound(second.0)
        clock.add(3)
        var held = second.0.lookForViewer() != .gone && second.0.isStoppedByUser
        for t in 0..<60 { heard(second, new: t == 0); sound.asks(1); clock.add(); if second.0.lookForViewer() != .ready || !second.0.isStoppedByUser { held = false } }
        if case .refused = second.0.begin() {} else { held = false }
        check(free && held && sound.streams == 0 && log.all.contains { $0.hasPrefix("sharing.still_stopped no_picture_or_sound_until=") },
              "it holds on when the video service restarts, for a viewer that stays")
        // And once more, but now nobody is there any more.
        let third = service()
        clock.add(14)
        let early = third.0.lookForViewer() != .gone && third.0.isStoppedByUser
        clock.add(1)
        let over = third.0.lookForViewer() == .gone && !third.0.isStoppedByUser && log.all.last == "sharing.allowed_again reason=no_viewer_left"
        heard(third, new: true)
        if case .ticket = third.0.begin(), early, over { check(true, "nobody comes back within 15 s after a restart: it is over") } else { check(false, "nobody comes back within 15 s after a restart: it is over") }
        let fourth = service()
        check(!fourth.0.isStoppedByUser && fourth.0.lookForViewer() == .gone && !FileManager.default.fileExists(atPath: file.path), "and a restart after that knows nothing of it")
        sound.over()
    }

    private static func nobodyConnected(_ check: Check) async {
        let w = World(), sound = Sound(w)
        whileFirstRuns(w) { c in
            c.frame()
            await sound.plays(1, for: 1)
            w.viewer = .gone
            sound.stream(1).stopsByItself(byUser)
        }
        w.at(60) { w.viewerConnects(); w.viewer = .ready; sound.asks(2) }
        w.whileRunning(2) { c in c.frame(); await sound.plays(2, for: 2); w.finish() }
        let over = await w.run()
        sound.over()
        check(over && w.startsAt == [0, 60_000] && sound.sent == [1, 1, 1, 1, 2, 2, 2, 2]
                  && w.log.contains { $0.contains("stopped_at_the_mac stream=sound") && $0.contains("until=\"the next viewer connects\"") },
              "stopped at the Mac when nobody is connected: the next viewer gets picture and sound")
    }

    /// ScreenCaptureKit does not end the sound's stream.
    private static func stopFails(_ check: Check) async {
        let w = World(), sound = Sound(w)
        sound.answers[1] = .init(stop: .fails)
        whileFirstRuns(w) { c in
            c.frame()
            await sound.plays(1, for: 1)
            c.stopsByItself(CaptureFailure(byUser))
            _ = await w.eventually { w.log.contains { $0.contains("sharing.stop_failed stream=sound") } }
            sound.stream(1).hands()
        }
        w.at(23) { w.viewer = .gone }
        w.at(60) { w.viewerConnects(); w.viewer = .ready; sound.asks(2) }
        w.whileRunning(2) { c in
            await sound.plays(2, for: 2)
            sound.stream(1).hands()
            w.finish()
        }
        let over = await w.run()
        sound.over()
        check(over && sound.sent == [1, 1, 1, 1, 2, 2, 2, 2] && !w.log.contains("sharing.ended stream=sound"),
              "sound that ScreenCaptureKit does not end goes to nobody, and the log says that it did not end \(sound.sent)")
        // One that has said that it ended needs no proof.
        let lines = Lines(), ownWord = CaptureWatch(now: { 0 }, log: { lines.add($0) }, wake: {}), said = Sound(ownWord)
        said.answers[1] = .init(stop: .fails)
        await said.plays(1, for: 1)
        said.stream(1).stopsByItself(byUser)
        let proved = await Sound.eventually { lines.all.contains("sharing.ended stream=sound") }
        check(proved, "sound whose stream has said that it ended has ended, whatever ScreenCaptureKit answers then")
        said.over()
        // Nor the picture's.
        for (answer, why, endsLate) in [(World.Answer.fails(CaptureFailure(.other, "no idea")), "no idea", false), (.never, "it takes longer than 11.0 s", true)] {
            let w = World(), sound = Sound(w), frames = Counter()
            w.answers[1] = .init(stop: answer)
            whileFirstRuns(w) { c in
                c.frame()
                await sound.plays(1, for: 1)
                sound.stream(1).stopsByItself(byUser)
                _ = await w.eventually { w.log.contains { $0.contains("sharing.stop_failed stream=picture") } }
                if w.log.contains("sharing.ended stream=picture") || c.frame() { frames.add() }
                w.letGo()
                if endsLate { _ = await w.eventually { w.log.contains("sharing.ended stream=picture") } }
                w.finish()
            }
            let over = await w.run()
            sound.over()
            check(over && frames.value == 0 && w.log.contains("sharing.stop_failed stream=picture reason=\"\(why)\"") && w.log.contains("sharing.ended stream=picture") == endsLate,
                  "a picture that ScreenCaptureKit does not end goes to nobody either, and the log says so (\(why))\(endsLate ? ", and that it ended later" : "")")
        }
        for (error, reports, ended) in [(nil, false, true), (SCStreamError.Code.attemptToStopStreamState, false, true), (.internalError, false, false), (.internalError, true, true)] {
            let picture = ScreenCaptureHost(encoder: Encoder(), onError: {})
            try? await picture.start(Failing(stop: error))
            if reports { picture.stopped(byUser) }
            let notEnded = await picture.stop()
            check((notEnded == nil) == ended, "off: a stop answered with \(error.map { "\($0.rawValue)" } ?? "ok")\(reports ? ", after the stream had said that it ended" : ""): \(ended ? "it has ended" : "it may still run")")
        }
    }

    /// The parts that JerisLinkHostMain puts together without
    /// captureAutoRecovery, with a real ViewerPresence. Its loop itself runs in
    /// stop-sharing-ci.js.
    private static func withoutRecovery(_ check: Check) async {
        final class Clock: @unchecked Sendable {
            private let lock = NSLock()
            private var ns = ViewerPresence.nowNs()
            var now: UInt64 { get { lock.lock(); defer { lock.unlock() }; return ns } set { lock.lock(); ns = newValue; lock.unlock() } }
            func pass(_ seconds: Double) { now += UInt64(seconds * 1e9) }
        }
        for first in [CaptureWatch.Stream.picture, .sound] {
            let clock = Clock(), presence = ViewerPresence(), monitor = DisplayChangeMonitor(), log = Lines(), ends = Counter()
            let watch = CaptureWatch(now: { clock.now }, viewer: { presence.isActive(nowNs: clock.now) ? .ready : .gone },
                                     datagramsHeard: { presence.datagramsHeard }, log: { log.add($0) }, wake: { monitor.signal() })
            let sound = Sound(watch)
            func connects(_ viewer: Int) {
                watch.viewerConnected()
                presence.heard(type: 0x43, newSession: true, nowNs: clock.now)
            }
            let picture = ScreenCaptureHost(encoder: Encoder(), sharing: watch, onError: { ends.add() })
            connects(1)
            await sound.plays(1, for: 1)
            picture.stopped(broken)
            check(!watch.isStoppedByUser && ends.value == 1 && log.all.isEmpty && picture.frameCounts(), "off, \(first.rawValue): another reason is no stop at the Mac")
            // The loop is just waiting for a display change to settle.
            let since = monitor.currentGeneration, stops = watch.timesStopped, began = Date()
            monitor.note(flags: .setModeFlag)
            await watch.sleep(.milliseconds(20), since: stops)
            let short = Date().timeIntervalSince(began)
            let report = Task { try? await Task.sleep(for: .milliseconds(400)); if first == .picture { picture.stopped(byUser) } else { sound.stream(1).stopsByItself(byUser) } }
            let looks = Counter()
            let nothing: Int? = await DisplayFollower.waitForChangeOrViewerIdle(
                monitor: monitor, since: since, deadline: Date().addingTimeInterval(30), presence: presence, settleDelays: [.seconds(20)],
                sleep: { await watch.sleep($0, since: stops) }, query: { looks.add(); return nil }, isChange: { _ in true }, alsoStop: { watch.timesStopped != stops })
            let told = Date().timeIntervalSince(began)
            await report.value
            check(looks.value == 0, "off, \(first.rawValue): then it does not look for a display any more")
            check(nothing == nil && short >= 0.02 && told < 10 && watch.isStoppedByUser && !picture.frameCounts() && ends.value == (first == .picture ? 2 : 1),
                  "off, \(first.rawValue): the capture loop is told at once, also just after a display change, and no frame goes out any more")
            await sound.isOff()
            let waiting = Flag()
            let wait = Task { await watch.waitWhileStopped(deadline: nil); waiting.set() }
            var inVain = 0
            for _ in 1...14 { clock.pass(1); if !sound.asks(1) { inVain += 1 } }
            // One second before the first has been quiet for long enough.
            connects(2)
            for _ in 1...14 { clock.pass(1); presence.heard(type: 0x45, newSession: false, nowNs: clock.now); if !sound.asks(2) { inVain += 1 } }
            clock.pass(14.9)
            try? await Task.sleep(for: .milliseconds(300))
            check(!waiting.isSet && watch.isStoppedByUser && inVain == 28,
                  "off, \(first.rawValue): no picture and no sound for whoever connects before 15 s are over")
            clock.pass(0.2)
            let over = await Sound.eventually { waiting.isSet }
            wait.cancel()
            // Longer than the sound takes to look what it was asked for.
            try? await Task.sleep(for: .milliseconds(1200))
            let quiet = sound.streamer.phase == .off && sound.streams == 1
            connects(3)
            await sound.plays(2, for: 3)
            check(over && quiet && !watch.isStoppedByUser && sound.sent == [1, 1, 1, 1, 3, 3, 3, 3] && log.all.last == "sharing.allowed_again reason=no_viewer_left",
                  "off, \(first.rawValue): then it is over without anybody connecting, what was asked before starts nothing, and the next one gets both \(sound.sent)")
        }
        // Nobody looks who is there until the next viewer connects.
        let quiet = Clock(), presence = ViewerPresence()
        let watch = CaptureWatch(now: { quiet.now }, viewer: { presence.isActive(nowNs: quiet.now) ? .ready : .gone },
                                 datagramsHeard: { presence.datagramsHeard }, log: { _ in }, wake: {})
        presence.heard(type: 0x43, newSession: true, nowNs: quiet.now)
        let picture = ScreenCaptureHost(encoder: Encoder(), sharing: watch, onError: {})
        try? await picture.start(Failing(start: .userStopped))
        let held = watch.isStoppedByUser
        quiet.pass(16)
        watch.viewerConnected()
        presence.heard(type: 0x43, newSession: true, nowNs: quiet.now)
        check(held && !watch.isStoppedByUser && watch.timesStopped == 1, "off: a picture that does not start because of it counts, and the next viewer ends it by connecting")
    }

    private struct Failing: CaptureStream {
        var start: SCStreamError.Code?
        var stop: SCStreamError.Code?
        func start() async throws { if let start { throw SCStreamError(start) } }
        func stop() async throws { if let stop { throw SCStreamError(stop) } }
    }

    private final class Encoder: FrameEncoder {
        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {}
        func finish() {}
        func statsLine() -> String { "" }
    }

    private final class Counter: @unchecked Sendable {
        private let lock = NSLock()
        private var n = 0
        func add(_ more: Int = 1) { lock.lock(); n += more; lock.unlock() }
        var value: Int { lock.lock(); defer { lock.unlock() }; return n }
    }

    private final class Lines: @unchecked Sendable {
        private let lock = NSLock()
        private var lines: [String] = []
        func add(_ line: String) { lock.lock(); lines.append(line); lock.unlock() }
        var all: [String] { lock.lock(); defer { lock.unlock() }; return lines }
    }

    private final class Flag: @unchecked Sendable {
        private let lock = NSLock()
        private var value = false
        func set() { lock.lock(); value = true; lock.unlock() }
        var isSet: Bool { lock.lock(); defer { lock.unlock() }; return value }
    }
}

/// The real AudioStreamer, with made-up streams and viewers.
private final class Sound: @unchecked Sendable {
    /// How ScreenCaptureKit answers.
    enum Answer { case ok, fails, late, lateThenFails }
    struct Answers {
        var make = Answer.ok
        var start = Answer.ok
        var stop = Answer.ok
    }

    final class Stream: CaptureStream, @unchecked Sendable {
        private let sound: Sound
        fileprivate let number: Int
        private let capture: AudioCapture
        let answers: Answers
        fileprivate var startCalls = 0, stopCalls = 0
        var starts: Int { sound.locked { startCalls } }
        var stops: Int { sound.locked { stopCalls } }

        init(_ sound: Sound, _ number: Int, _ capture: AudioCapture, _ answers: Answers) {
            self.sound = sound
            self.number = number
            self.capture = capture
            self.answers = answers
        }
        func start() async throws {
            sound.locked { startCalls += 1 }
            if answers.start == .late || answers.start == .lateThenFails { await sound.waitForLetGo(number) }
            if answers.start == .fails || answers.start == .lateThenFails { throw SCStreamError(.userStopped) }
        }
        func stop() async throws {
            sound.locked { stopCalls += 1 }
            if answers.stop == .fails { throw SCStreamError(.internalError) }
        }
        /// ScreenCaptureKit hands over 20 ms: four packets.
        func hands() {
            let asbd = AudioStreamBasicDescription(mSampleRate: 48000, mFormatID: kAudioFormatLinearPCM, mFormatFlags: kAudioFormatFlagIsFloat,
                                                   mBytesPerPacket: 8, mFramesPerPacket: 1, mBytesPerFrame: 8, mChannelsPerFrame: 2,
                                                   mBitsPerChannel: 32, mReserved: 0)
            sound.streamer.received([Int16](repeating: 1000, count: 1920), CaptureFormat(asbd), micros: 1, from: capture)
        }
        /// ScreenCaptureKit reports that it ended.
        func reports(_ error: any Error) { sound.streamer.stopped(capture, error) }
        /// The same. Returns once that was dealt with.
        func stopsByItself(_ error: any Error) {
            reports(error)
            _ = sound.streamer.phase
        }
    }

    private let lock = NSLock()
    private var made: [Stream] = []
    private var _answers: [Int: Answers] = [:]
    private var _sent: [Int] = []
    private var sentScript: (@Sendable () -> Void)?
    private var waiting: Set<Int> = []
    private var released: Set<Int> = []
    private var _streamer: AudioStreamer?
    private var _sessions = true
    fileprivate var streamer: AudioStreamer { locked { _streamer! } }

    fileprivate func locked<T>(_ body: () -> T) -> T { lock.lock(); defer { lock.unlock() }; return body() }

    init(_ watch: CaptureWatch) { begin(watch) }
    /// With a World's capture loop. `keeps`: the file that says that a stop holds.
    init(_ world: World, keeps file: URL? = nil) {
        world.whenReady { [self] in
            if let file { $0.keepStop(in: file) }
            begin($0)
        }
    }

    private func begin(_ watch: CaptureWatch) {
        let streamer = AudioStreamer(watch: watch, makeStream: { [self] capture in
            let stream: Stream = locked {
                let s = Stream(self, made.count + 1, capture, _answers[made.count + 1] ?? Answers())
                made.append(s)
                return s
            }
            if stream.answers.make == .late { await waitForLetGo(stream.number) }
            return stream
        }, send: { [self] _, port, _ in
            let script = locked { _sent.append(Int(port)); defer { sentScript = nil }; return sentScript }
            script?()
            return true
        })
        locked { _streamer = streamer }
    }

    var answers: [Int: Answers] { get { locked { _answers } } set { locked { _answers = newValue } } }
    /// Each viewer has a session of its own, or nobody has one.
    var sessions: Bool { get { locked { _sessions } } set { locked { _sessions = newValue } } }
    /// Who each packet went to.
    var sent: [Int] { locked { _sent } }
    /// How many streams were made.
    var streams: Int { locked { made.count } }
    func stream(_ n: Int) -> Stream { locked { made[n - 1] } }
    /// Once, while the next packet leaves.
    func whenSent(_ script: @escaping @Sendable () -> Void) { locked { sentScript = script } }

    private func id(_ viewer: Int) -> UDPPeerSession.ID? { sessions ? .init(boot: 1, generation: UInt64(viewer)) : nil }
    /// A viewer asks for sound, as it does every second. False: in vain.
    @discardableResult func asks(_ viewer: Int) -> Bool {
        streamer.noteRequest(enable: true, port: UInt16(viewer), generation: id(viewer))
        return streamer.phase != .off
    }
    func wantsNone(_ viewer: Int) {
        streamer.noteRequest(enable: false, port: UInt16(viewer), generation: id(viewer))
        _ = streamer.phase
    }
    /// The session goes over to `viewer`.
    func leaves(for viewer: Int) { streamer.sessionChanged(to: id(viewer)) }
    /// Stream `n` runs and hands over 20 ms, for a viewer that keeps asking.
    func plays(_ n: Int, for viewer: Int) async {
        if await Self.eventually({ [self] in
            if streams == n, streamer.phase == .running { return true }
            asks(viewer)
            return false
        }) { stream(n).hands() }
    }
    func isOff() async { _ = await Self.eventually { [self] in streamer.phase == .off } }
    /// The test is over.
    func over() { streamer.shutdown() }

    /// So that something that does not come fails a check, not the whole run.
    static func eventually(_ holds: @Sendable () -> Bool) async -> Bool {
        for _ in 0..<10_000 {
            if holds() { return true }
            try? await Task.sleep(for: .milliseconds(1))
        }
        return holds()
    }

    fileprivate func waitForLetGo(_ n: Int) async {
        locked { _ = waiting.insert(n) }
        _ = await Self.eventually { [self] in locked { released.contains(n) } }
    }
    /// Until ScreenCaptureKit keeps whoever starts stream `n` waiting.
    func waits(_ n: Int = 1) async { _ = await Self.eventually { [self] in locked { waiting.contains(n) } } }
    func letGo(_ n: Int = 1) { locked { _ = released.insert(n) } }
}
