import CoreAudio
import CoreMedia
import CoreVideo
import Foundation
@preconcurrency import ScreenCaptureKit

/// `JerisLinkHost --self-test` part for "Stop Sharing": it ends the picture and
/// the sound, whichever of the two macOS says it of. The AudioStreamer, the
/// CaptureWatch and the CaptureRecoveryLoop are the real ones. The streams, the
/// viewers and the picture's clock are made up, and so is macOS's report: nobody
/// clicks anything here.
enum StopSharingSelfTest {
    static func run() async -> Int32 {
        let check = Check()
        await whoeverSaysSo(check)
        await nextViewerTooSoon(check)
        await otherReasons(check)
        await whileItStarts(check)
        await saysSoLate(check)
        await nobodyConnected(check)
        await stopFails(check)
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
            check(sound.streams == 2 && sound.stream(1).stops == (order.first == .sound ? 0 : 1) && inVain.value == 8,
                  "\(name): the sound ends, and asking for it once a second does not bring it back (\(inVain.value) of 8 in vain)")
            check(sound.sent == [1, 1, 1, 1, 2, 2, 2, 2], "\(name): no packet leaves after that, and the later viewer hears again \(sound.sent)")
            let lines = w.log.filter { $0.hasPrefix("sharing.") }.map { $0.split(separator: " ").prefix(2).joined(separator: " ") }
            let said = order.map { "sharing.stopped_at_the_mac stream=\($0.rawValue)" }
            check(lines.filter { $0.contains("stopped_at") } == said && lines.last == "sharing.allowed_again reason=no_viewer_left"
                      && lines.filter { $0.contains("allowed") }.count == 1 && lines.contains("sharing.ended stream=picture")
                      && lines.contains("sharing.ended stream=sound") == (order.first == .picture)
                      && w.log.contains { $0.contains("-3817)") && $0.contains("no_picture_or_sound_until=\"no viewer has been heard for 15 s") },
                  "\(name): the log says which stream, that it was stopped at the Mac, when the other one ended and when it is over \(lines)")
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
        // had begun for this viewer, or this one went on with it.
        for (viewer, name) in [(1, ""), (2, ", also when it had begun for the viewer before")] {
            let same = World(), quiet = Sound(same)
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
            let since = monitor.currentGeneration, began = Date()
            monitor.note(flags: .setModeFlag)
            await watch.sleep(.milliseconds(20))
            let short = Date().timeIntervalSince(began)
            let report = Task { try? await Task.sleep(for: .milliseconds(400)); if first == .picture { picture.stopped(byUser) } else { sound.stream(1).stopsByItself(byUser) } }
            let nothing: Int? = await DisplayFollower.waitForChangeOrViewerIdle(
                monitor: monitor, since: since, deadline: Date().addingTimeInterval(30), presence: presence, settleDelays: [.seconds(20)],
                sleep: { await watch.sleep($0) }, query: { nil }, isChange: { _ in true }, alsoStop: { watch.isStoppedByUser })
            let told = Date().timeIntervalSince(began)
            await report.value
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
        try? await picture.start(Failing(error: byUser))
        let held = watch.isStoppedByUser
        quiet.pass(16)
        watch.viewerConnected()
        presence.heard(type: 0x43, newSession: true, nowNs: quiet.now)
        check(held && !watch.isStoppedByUser, "off: a picture that does not start because of it counts, and the next viewer ends it by connecting")
    }

    private struct Failing: CaptureStream {
        let error: SCStreamError
        func start() async throws { throw error }
        func stop() async throws {}
    }

    private final class Encoder: FrameEncoder {
        func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {}
        func finish() {}
        func statsLine() -> String { "" }
    }

    private final class Counter: @unchecked Sendable {
        private let lock = NSLock()
        private var n = 0
        func add() { lock.lock(); n += 1; lock.unlock() }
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
    enum Answer { case ok, fails, late }
    struct Answers {
        var make = Answer.ok
        var start = Answer.ok
        var stop = Answer.ok
    }

    final class Stream: CaptureStream, @unchecked Sendable {
        private let sound: Sound
        private let capture: AudioCapture
        let answers: Answers
        fileprivate var startCalls = 0, stopCalls = 0
        var starts: Int { sound.locked { startCalls } }
        var stops: Int { sound.locked { stopCalls } }

        init(_ sound: Sound, _ capture: AudioCapture, _ answers: Answers) {
            self.sound = sound
            self.capture = capture
            self.answers = answers
        }
        func start() async throws {
            sound.locked { startCalls += 1 }
            if answers.start == .late { await sound.waitForLetGo() }
            if answers.start == .fails { throw SCStreamError(.userStopped) }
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
        /// ScreenCaptureKit reports that it ended. Returns once that was dealt with.
        func stopsByItself(_ error: any Error) {
            sound.streamer.stopped(capture, error)
            _ = sound.streamer.phase
        }
    }

    private let lock = NSLock()
    private var made: [Stream] = []
    private var _answers: [Int: Answers] = [:]
    private var _sent: [Int] = []
    private var sentScript: (@Sendable () -> Void)?
    private var waiting = 0
    private var released = false
    private var _streamer: AudioStreamer?
    fileprivate var streamer: AudioStreamer { locked { _streamer! } }

    fileprivate func locked<T>(_ body: () -> T) -> T { lock.lock(); defer { lock.unlock() }; return body() }

    init(_ watch: CaptureWatch) { begin(watch) }
    /// With a World's capture loop.
    init(_ world: World) { world.whenReady { [self] in begin($0) } }

    private func begin(_ watch: CaptureWatch) {
        let streamer = AudioStreamer(watch: watch, makeStream: { [self] capture in
            let stream: Stream = locked {
                let s = Stream(self, capture, _answers[made.count + 1] ?? Answers())
                made.append(s)
                return s
            }
            if stream.answers.make == .late { await waitForLetGo() }
            return stream
        }, send: { [self] _, port, _ in
            let script = locked { _sent.append(Int(port)); defer { sentScript = nil }; return sentScript }
            script?()
            return true
        })
        locked { _streamer = streamer }
    }

    var answers: [Int: Answers] { get { locked { _answers } } set { locked { _answers = newValue } } }
    /// Who each packet went to.
    var sent: [Int] { locked { _sent } }
    /// How many streams were made.
    var streams: Int { locked { made.count } }
    func stream(_ n: Int) -> Stream { locked { made[n - 1] } }
    /// Once, while the next packet leaves.
    func whenSent(_ script: @escaping @Sendable () -> Void) { locked { sentScript = script } }

    private func id(_ viewer: Int) -> UDPPeerSession.ID { .init(boot: 1, generation: UInt64(viewer)) }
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

    fileprivate func waitForLetGo() async {
        locked { waiting += 1 }
        _ = await Self.eventually { [self] in locked { released } }
    }
    /// Until ScreenCaptureKit keeps somebody waiting.
    func waits() async { _ = await Self.eventually { [self] in locked { waiting > 0 } } }
    func letGo() { locked { released = true } }
}
