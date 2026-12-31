import Foundation

// captureAutoRecovery (video-settings.plist, off unless set): starts the screen
// capture again after ScreenCaptureKit stopped it, did not start it, or did not
// answer in time, and waits for a display while there is none.
//
// Without it the capture loop is as it was: a capture that ScreenCaptureKit
// stopped stays off until the display changes or the viewer has been quiet for
// 15 s, and a look-up or a start that fails ends the process. Only the rule for
// "Stop Sharing" (CaptureWatch) is the same with and without it.
//
// Everything that starts or stops a capture runs in one loop
// (CaptureRecoveryLoop), one step after the other. The callbacks only leave a
// note (CaptureWatch) and wake that loop.
//
// This file needs nothing but Foundation; CaptureRecoveryLive.swift has the
// macOS side, CaptureRecoverySelfTest.swift the tests with fake captures.

/// Why there is no capture, as far as the recovery tells cases apart.
struct CaptureFailure: Error, Sendable, Equatable {
    enum Kind: Sendable {
        /// Nothing to capture right now.
        case noDisplay
        /// Screen Recording is not allowed.
        case notAllowed
        /// Somebody at the Mac ended the capture ("Stop Sharing").
        case stoppedByUser
        case other
    }
    var kind: Kind
    var text: String

    init(_ kind: Kind, _ text: String) {
        self.kind = kind
        self.text = text.replacingOccurrences(of: "\n", with: " ")
    }
}

/// Every time limit and count of the recovery.
struct CaptureRecoveryLimits: Sendable {
    /// One look-up of the display. It may start a helper process, which has 3 s.
    var lookUp: Duration = .seconds(5)
    var start: Duration = .seconds(10)
    /// Stop the stream, and get the last frames out of the encoder.
    var stop: Duration = .seconds(10)
    /// After a start ran out of time: until it has ended and its stream is
    /// stopped. Only after that comes a new one.
    var lateStart: Duration = .seconds(15)
    /// The wait before each try. As many tries as there are waits.
    var retryDelays: [Duration] = [.milliseconds(500), .seconds(1), .seconds(2), .seconds(4), .seconds(8)]
    /// How long to wait for a display, all waits of one series together. The
    /// viewer waits as long for its first picture.
    var displayWait: Duration = .seconds(180)
    var displayPoll: Duration = .seconds(1)
    /// A capture that ran this long after its first frame starts a new count.
    var healthy: Duration = .seconds(60)
    /// How often a wait looks whether it is over.
    var poll: Duration = .milliseconds(100)
}

/// Whether there is somebody to capture for.
enum CaptureViewer: Sendable {
    case ready
    /// Heard a moment ago, but without a session: nothing would be sent. Or
    /// just connecting.
    case noSession
    case gone
}

extension Duration {
    var wholeNanoseconds: UInt64 {
        let c = components
        return UInt64(max(0, c.seconds)) * 1_000_000_000 + UInt64(max(0, c.attoseconds) / 1_000_000_000)
    }
    var logSeconds: String { String(format: "%.1f", Double(wholeNanoseconds) / 1e9) }
}

/// Work that somebody waits for only so long. Out of time means just that: the
/// work goes on, and it can be waited for again.
final class BoundedWork<Value: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var result: Result<Value, any Error>?
    private var waiter: CheckedContinuation<Void, Never>?
    private var timer: Task<Void, Never>?
    private let timeLimit: @Sendable (Duration) async -> Void

    /// Starts at once. `timeLimit` sleeps for a limit.
    init(timeLimit: @escaping @Sendable (Duration) async -> Void,
         _ work: @escaping @Sendable () async throws -> Value) {
        self.timeLimit = timeLimit
        Task.detached(priority: .userInitiated) { [self] in
            do { ended(.success(try await work())) } catch { ended(.failure(error)) }
        }
    }

    /// The result, or nil when the work still runs after `limit` (nil: waits as
    /// long as it takes). One caller at a time.
    func result(within limit: Duration?) async -> Result<Value, any Error>? {
        await withCheckedContinuation { (c: CheckedContinuation<Void, Never>) in
            lock.lock()
            if result != nil {
                lock.unlock()
                c.resume()
                return
            }
            waiter = c
            if let limit {
                timer = Task.detached { [self] in
                    await timeLimit(limit)
                    if !Task.isCancelled { wakeWaiter() }
                }
            }
            lock.unlock()
        }
        return finished
    }

    /// The result if there is one, without waiting. It stays: whoever looks
    /// later does not miss it.
    var finished: Result<Value, any Error>? {
        lock.lock(); defer { lock.unlock() }
        return result
    }

    private func ended(_ r: Result<Value, any Error>) {
        lock.lock()
        result = r
        lock.unlock()
        wakeWaiter()
    }

    private func wakeWaiter() {
        lock.lock()
        let w = waiter
        let t = timer
        waiter = nil
        timer = nil
        lock.unlock()
        t?.cancel()
        w?.resume()
    }
}

/// What a capture's callbacks go through. Each capture has its own, and only
/// the newest one's counts: its frames until it reports its end or the loop
/// ends it, and why it ended until the next one begins. Any thread.
final class CaptureTicket: @unchecked Sendable {
    let generation: UInt64
    private let watch: CaptureWatch
    private let lock = NSLock()
    private var reported = false

    fileprivate init(_ generation: UInt64, _ watch: CaptureWatch) {
        self.generation = generation
        self.watch = watch
    }

    /// For every captured frame: false drops it.
    func frameArrived() -> Bool { watch.frameArrived(generation) }

    /// The capture ended by itself. False: the loop had already begun to end
    /// it, or another one has begun.
    func stopReported(_ failure: CaptureFailure) -> Bool {
        lock.lock(); reported = true; lock.unlock()
        return watch.stopReported(generation, failure)
    }

    /// The capture's first frame went out on the network.
    func frameSent() { watch.frameSent(generation) }

    /// The capture said that it ended, in time or late.
    var hasReportedStop: Bool {
        lock.lock(); defer { lock.unlock() }
        return reported
    }
}

/// The notes that the callbacks leave for the capture loop. Any thread.
///
/// Two of them outlive the capture they are about, and refuse the next one:
///
/// **Somebody at the Mac stopped it** ("Stop Sharing"). That ends the picture and
/// the sound, whichever of the two streams macOS says it of: macOS 26 ends the
/// one that its menu shows, and says nothing of the other. It holds for whoever
/// is connected at that moment: no capture starts until nobody is there. So the
/// viewer has to leave, and one that connects after that gets a capture. If
/// nobody is connected when it happens, that condition is met at once, and the
/// next viewer gets a capture. To the person at the Mac the two are the same: a
/// connection made after the stop. Refusing it would cost that viewer its
/// picture for a stop it cannot know of, and somebody far away from the Mac has
/// no other way in.
///
/// **Screen Recording was taken away.** No capture starts, for whichever viewer,
/// until macOS says that it is allowed again.
///
/// Both are noted, lifted and asked for under one lock, which also covers the
/// look for the viewer and the step from one capture to the next. So a report
/// comes before or after each of these, never in between.
final class CaptureWatch: @unchecked Sendable {
    private let lock = NSLock()
    private let now: @Sendable () -> UInt64
    let log: @Sendable (String) -> Void
    private let wake: @Sendable () -> Void
    private let viewer: @Sendable () -> CaptureViewer
    private let datagramsHeard: @Sendable () -> UInt64

    private var generation: UInt64 = 0
    /// The newest capture runs, as far as anybody has said.
    private var open = false
    private var firstFrameAt: UInt64?
    private var stoppedAt: UInt64?
    /// Why the newest capture ended, unless the loop ended it.
    private var reason: CaptureFailure?
    private var stoppedByUser: CaptureFailure?
    private var onStopSharing: [@Sendable () -> Void] = []
    private var stops: UInt64 = 0
    /// There while "Stop Sharing" holds (`keepStop`).
    private var stopFile: URL?
    /// Until then somebody may be connected who has not been heard since this
    /// process started.
    private var unheardUntil: UInt64 = 0
    private var permissionLost: CaptureFailure?
    private var timesPermissionLost: UInt64 = 0
    private var attention = false
    private var viewers: UInt64 = 0
    /// `datagramsHeard` when the newest viewer connected.
    private var heardBefore: UInt64?

    /// `now`, `viewer` and `datagramsHeard` run under the lock.
    init(now: @escaping @Sendable () -> UInt64, viewer: @escaping @Sendable () -> CaptureViewer = { .ready },
         datagramsHeard: @escaping @Sendable () -> UInt64 = { 0 },
         log: @escaping @Sendable (String) -> Void, wake: @escaping @Sendable () -> Void) {
        self.now = now
        self.viewer = viewer
        self.datagramsHeard = datagramsHeard
        self.log = log
        self.wake = wake
    }

    /// For each step that can begin or end "Stop Sharing": `unlock` says so.
    private func lockForStop() -> Bool { lock.lock(); return stoppedByUser != nil }
    private func unlock(_ held: Bool) {
        let holds = stoppedByUser != nil
        var failed: String?
        // All of it under the lock: nobody can find that a stop is over before
        // everything is closed, and the file never says what held before.
        if holds, !held {
            stops &+= 1
            onStopSharing.forEach { $0() }
            if let stopFile, !FileManager.default.createFile(atPath: stopFile.path, contents: nil) {
                failed = "made after_a_restart=\"picture and sound are allowed again at once\""
            }
        } else if held, !holds, let stopFile {
            do { try FileManager.default.removeItem(at: stopFile) } catch CocoaError.fileNoSuchFile {} catch {
                failed = "removed code=\((error as NSError).code) after_a_restart=\"it holds until \(Self.untilNobody)\""
            }
        }
        lock.unlock()
        if let failed { log("sharing.stop_file_not_\(failed)") }
        if held, !holds { log("sharing.allowed_again reason=no_viewer_left") }
    }

    /// `run` is called when "Stop Sharing" begins to hold, by whoever learned it
    /// and under the lock: it must not ask this object anything.
    func whenSharingStops(_ run: @escaping @Sendable () -> Void) { lock.lock(); onStopSharing.append(run); lock.unlock() }

    /// "Stop Sharing" outlives this process: a viewer that asks for another codec
    /// or bitrate restarts it, and must not get picture and sound back that way.
    func keepStop(in file: URL) {
        lock.lock()
        stopFile = file
        let held = FileManager.default.fileExists(atPath: file.path)
        if held {
            stoppedByUser = CaptureFailure(.stoppedByUser, "before this video service started")
            unheardUntil = now() + UInt64(ViewerPresence.idleSeconds * 1e9)
        }
        lock.unlock()
        if held { log("sharing.still_stopped no_picture_or_sound_until=\"\(Self.untilNobody)\"") }
    }

    enum Stream: String { case picture, sound }

    /// macOS says that somebody at the Mac stopped `stream`. A picture with a
    /// ticket says so there. What else runs has to end too.
    ///
    /// `counts` is asked in the same step, with `viewersConnected`: nobody can
    /// connect in between. False: the report is about the stream of a viewer
    /// before, and changes nothing. The way out is closed when this returns.
    func stoppedAtTheMac(_ stream: Stream, _ why: CaptureFailure, if counts: (UInt64) -> Bool = { _ in true }) {
        let held = lockForStop()
        guard counts(viewers) else {
            unlock(held)
            return log("sharing.late_stop_ignored stream=\(stream.rawValue)")
        }
        let holds = whoIsThere() != .gone
        if holds {
            stoppedByUser = why
            if open { open = false; stoppedAt = now(); attention = true; reason = why }
        }
        unlock(held)
        logStop(stream, why, holds)
        if holds { wake() }
    }

    private func logStop(_ stream: Stream, _ why: CaptureFailure, _ holds: Bool) {
        log("sharing.stopped_at_the_mac stream=\(stream.rawValue) reason=\"\(why.text)\" no_picture_or_sound_until=\"\(holds ? Self.untilNobody : "the next viewer connects")\"")
    }
    private static let untilNobody = "no viewer has been heard for \(Int(ViewerPresence.idleSeconds)) s and one connects after that"

    /// What became of a stream after "Stop Sharing": it has ended, or why not.
    func logEnd(_ stream: Stream, _ failure: CaptureFailure? = nil) {
        log(failure.map { "sharing.stop_failed stream=\(stream.rawValue) reason=\"\($0.text)\"" } ?? "sharing.ended stream=\(stream.rawValue)")
    }

    /// How often "Stop Sharing" has begun to hold. The capture loop without
    /// captureAutoRecovery goes by it: a stop can be over again before the loop
    /// looks, and the capture that it was for has to end all the same.
    var timesStopped: UInt64 {
        lock.lock(); defer { lock.unlock() }
        return stops
    }

    /// For the same loop: sleeps, but not on after a stop at the Mac.
    func sleep(_ duration: Duration, since stops: UInt64) async {
        let end = ContinuousClock.now + duration
        while timesStopped == stops, .now < end { try? await Task.sleep(until: min(end, .now + .milliseconds(100)), clock: .continuous) }
    }

    /// For the same loop: waits while "Stop Sharing" holds.
    func waitWhileStopped(deadline: Date?) async {
        while isStoppedByUser, deadline.map({ Date() < $0 }) ?? true {
            if lookForViewer() != .gone { try? await Task.sleep(for: .milliseconds(100)) }
        }
    }

    enum Start {
        case ticket(CaptureTicket)
        /// The newest capture was stopped for good.
        case refused(CaptureFailure)
        case noViewer
    }

    /// Before a capture starts: from now on only its callbacks count. Every
    /// start comes through here, and here is where it is decided.
    func begin() -> Start {
        let held = lockForStop(); defer { unlock(held) }
        guard whoIsThere() == .ready else { return .noViewer }
        if let why = stoppedByUser ?? permissionLost { return .refused(why) }
        generation &+= 1
        open = true
        firstFrameAt = nil
        stoppedAt = nil
        reason = nil
        attention = false
        return .ticket(CaptureTicket(generation, self))
    }

    /// Who is there. The loop asks only through this and `begin`: once nobody
    /// is there, a stop from before that is over.
    func lookForViewer() -> CaptureViewer {
        let held = lockForStop(); defer { unlock(held) }
        return whoIsThere()
    }

    /// Under the lock.
    ///
    /// A viewer that has just connected is there, though `viewer` does not know
    /// it before its first datagram has been counted. One thread does both, so
    /// the next one counted is that one, however long it takes; from then on
    /// only `viewer` says who is there. The count is read first: if it has moved
    /// on, `viewer` knows.
    private func whoIsThere() -> CaptureViewer {
        let connecting = heardBefore == datagramsHeard()
        let there = viewer()
        guard there == .gone else { return there }
        if connecting || (stoppedByUser != nil && now() < unheardUntil) { return .noSession }
        stoppedByUser = nil
        return .gone
    }

    /// Counts how often the permission was lost; nil while it is not. With it,
    /// `permissionIsBack` knows whether it was lost again since.
    var permissionLoss: UInt64? {
        lock.lock(); defer { lock.unlock() }
        return permissionLost == nil ? nil : timesPermissionLost
    }

    /// macOS said that it is allowed, asked after `loss` was read.
    func permissionIsBack(_ loss: UInt64) {
        lock.lock(); defer { lock.unlock() }
        if loss == timesPermissionLost { permissionLost = nil }
    }

    /// "Stop Sharing" still holds.
    var isStoppedByUser: Bool {
        lock.lock(); defer { lock.unlock() }
        return stoppedByUser != nil
    }

    /// The running capture ended by itself: the loop has something to do.
    var needsAttention: Bool {
        lock.lock(); defer { lock.unlock() }
        return attention
    }

    /// Why the newest capture ended; nil when the loop ended it.
    var ending: CaptureFailure? {
        lock.lock(); defer { lock.unlock() }
        return stoppedByUser ?? permissionLost ?? reason
    }

    /// A viewer connected (a new session). A running capture stays as it is;
    /// only a recovery that has given up looks at the count.
    ///
    /// MouseMoveUDPServer says so before it counts the viewer as heard. So this
    /// still sees that nobody was there, however short that was and whatever the
    /// loop was waiting for. In the same step the new viewer is there: a stop
    /// that comes next is meant for it.
    func viewerConnected() {
        let held = lockForStop(); defer { unlock(held) }
        viewers &+= 1
        _ = whoIsThere()
        heardBefore = datagramsHeard()
    }

    var viewersConnected: UInt64 {
        lock.lock(); defer { lock.unlock() }
        return viewers
    }

    fileprivate func frameArrived(_ number: UInt64) -> Bool {
        lock.lock()
        guard open, number == generation else { lock.unlock(); return false }
        let first = firstFrameAt == nil
        if first { firstFrameAt = now() }
        lock.unlock()
        if first { log("capture.new_frame_captured capture=\(number)") }
        return true
    }

    fileprivate func stopReported(_ number: UInt64, _ failure: CaptureFailure) -> Bool {
        let held = lockForStop()
        let newest = number == generation
        let first = open && newest
        if first {
            open = false
            stoppedAt = now()
            attention = true
            reason = failure
        }
        // Once the loop is ending it, a report changes nothing any more, unless
        // it says that there must be no other one.
        var holds = false
        if newest {
            switch failure.kind {
            case .stoppedByUser:
                holds = whoIsThere() != .gone
                if holds { stoppedByUser = failure }
            case .notAllowed:
                holds = true
                permissionLost = failure
                timesPermissionLost &+= 1
            case .noDisplay, .other:
                break
            }
        }
        unlock(held)
        let line = first || holds ? "capture.stopped" : "capture.late_stop_ignored"
        log("\(line) capture=\(number) reason=\"\(failure.text)\"")
        if failure.kind == .stoppedByUser, newest { logStop(.picture, failure, holds) }
        if first { wake() }
        return first
    }

    fileprivate func frameSent(_ number: UInt64) {
        lock.lock()
        let counts = number == generation && firstFrameAt != nil
        lock.unlock()
        // Handed to the network. Whether it arrived is not known here.
        if counts { log("capture.new_frame_sent capture=\(number)") }
    }

    /// The loop begins to end the newest capture: no frame counts any more.
    /// Returns how long it ran, from its first frame until now, or until it
    /// stopped by itself.
    fileprivate func close() -> UInt64 {
        lock.lock(); defer { lock.unlock() }
        open = false
        attention = false
        let end = stoppedAt ?? now()
        return firstFrameAt.map { end > $0 ? end - $0 : 0 } ?? 0
    }
}

/// The decisions of CaptureRecoveryLoop.
///
/// Tries are counted in a series. A series has `retryDelays.count` tries and
/// `displayWait` of waiting for a display; after that it gives up. The count
/// starts again only after
/// - a capture ran for `healthy` from its first frame, or
/// - no viewer was left, and one came back, or
/// - after giving up: a viewer connected since the series began, or macOS
///   reported a display change since the last look-up. One series for each.
///
/// When somebody at the Mac stopped the capture, nobody must be left before
/// there is a new one (CaptureWatch has the exact rule).
///
/// While a capture is not known to have ended, none starts: its stream may
/// still run. If it does end later, stream, callbacks and encoder, that is one
/// failure like any other. If ending it fails, the video agent has to be
/// restarted by hand.
actor CaptureRecovery<Target: Sendable> {
    struct Environment: Sendable {
        /// Looks up the display; throws CaptureFailure.
        var findTarget: @Sendable () async throws -> Target
        var viewer: @Sendable () -> CaptureViewer
        /// How many datagrams `viewer` goes by. It moves on with the first one
        /// of a new viewer, right after `viewerConnected`.
        var datagramsHeard: @Sendable () -> UInt64
        /// Screen Recording is allowed.
        var mayCapture: @Sendable () -> Bool
        /// How many display changes macOS has reported.
        var displayChanges: @Sendable () -> UInt64
        /// The end of a timed run.
        var ended: @Sendable () -> Bool
        /// Both clocks stand still while the Mac sleeps: a stop that sleep
        /// interrupted has not run out of time.
        var now: @Sendable () -> UInt64
        var sleep: @Sendable (Duration) async -> Void
        var timeLimit: @Sendable (Duration) async -> Void
        var log: @Sendable (String) -> Void
        /// Wakes the loop while it waits for a display change.
        var wake: @Sendable () -> Void
    }

    enum StopResult: Sendable {
        /// It ended, and nothing was wrong with it.
        case clean
        /// It ended after a failure; `nextTarget` sees to it.
        case failed
        /// Nobody knows whether it ended. No capture starts until it has.
        case notStopped
    }

    /// The end of a capture that took too long or failed.
    private struct Teardown {
        let generation: UInt64
        let began: UInt64
        /// Gives the time when all of the capture had ended.
        let work: BoundedWork<UInt64>
        /// What the loop knew it ended for. The capture's own report wins.
        let why: CaptureFailure
        let started: Bool
        var viewerLeft = false
        var logged = false
    }

    private enum GaveUp: String {
        case triesUsed = "tries_used"
        case noDisplay = "no_display"
        case notAllowed = "screen_recording_not_allowed"
        case stoppedByUser = "stopped_at_the_mac"
        case notStopped = "old_capture_not_known_to_have_ended"
    }

    private enum Found {
        case display(Target)
        case none(CaptureFailure)
        case failed(CaptureFailure)
    }

    /// For the callbacks, and for what the loop asks without waiting.
    nonisolated let watch: CaptureWatch
    private let env: Environment
    private let limits: CaptureRecoveryLimits

    /// The failure that no started capture has followed yet.
    private var failure: CaptureFailure?
    private var tries = 0
    private var notBefore: UInt64 = 0
    private var noDisplaySince: UInt64?
    private var waitedForDisplay: UInt64 = 0
    private var gaveUp: GaveUp?
    /// With `gaveUp == .notStopped`, and only then.
    private var teardown: Teardown?
    private var viewersSeen: UInt64 = 0
    private var displayChangesSeen: UInt64 = 0
    /// A look-up that ran out of time and still runs.
    private var lateLookUp: BoundedWork<Target>?

    init(_ env: Environment, limits: CaptureRecoveryLimits = CaptureRecoveryLimits()) {
        self.env = env
        self.limits = limits
        watch = CaptureWatch(now: env.now, viewer: env.viewer, datagramsHeard: env.datagramsHeard, log: env.log, wake: env.wake)
    }

    private var recovering: Bool { failure != nil || noDisplaySince != nil }

    /// A timed run is over.
    nonisolated var isOver: Bool { env.ended() }
    nonisolated var viewerIsGone: Bool { watch.lookForViewer() == .gone }

    // MARK: - The capture loop's steps

    /// The display to capture next, once it is time for it, and the ticket for
    /// that capture. nil: nobody is left to capture for, or a timed run is over;
    /// the loop starts over.
    func nextTarget() async -> (target: Target, ticket: CaptureTicket)? {
        while await waitForTurn() {
            switch await lookUp() {
            case .display(let target):
                // Again: the look-up took its time.
                guard !env.ended() else { continue }
                if let loss = watch.permissionLoss, env.mayCapture() { watch.permissionIsBack(loss) }
                switch watch.begin() {
                case .ticket(let ticket):
                    if failure != nil, tries > 0 { env.log("capture.retry try=\(tries)/\(limits.retryDelays.count)") }
                    return (target, ticket)
                case .refused(let why): noteFailure(why)
                case .noViewer: continue
                }
            case .none(let why):
                noteNoDisplay(why)
            case .failed(let why):
                noteFailure(why)
            }
        }
        return nil
    }

    /// The display as it is now, for the loop while a capture runs. A look-up
    /// that fails or runs out of time says nothing about that capture.
    func currentTarget() async -> Target? {
        if case .display(let target) = await lookUp() { return target }
        return nil
    }

    /// Starts a capture. False: it does not run, and what there was of it has
    /// ended, or the recovery has given up.
    func start(_ ticket: CaptureTicket, _ begin: @escaping @Sendable () async throws -> Void,
               stop: @escaping @Sendable () async throws -> Void) async -> Bool {
        let work = BoundedWork(timeLimit: env.timeLimit, begin)
        let why: CaptureFailure
        let ended: Bool
        switch await work.result(within: limits.start) {
        case .success:
            failure = nil
            displayIsBack()
            return true
        case .failure(let error):
            _ = watch.close()
            why = Self.failure(error)
            env.log("capture.start_failed capture=\(ticket.generation) reason=\"\(why.text)\"")
            ended = await end(ticket.generation, why, started: false, within: limits.stop, stop)
        case nil:
            // Not started in time is not the same as not started. Its stream
            // can still come up, so the start has to end before the stop.
            _ = watch.close()
            why = CaptureFailure(.other, "the start took longer than \(limits.start.logSeconds) s")
            env.log("capture.start_timed_out capture=\(ticket.generation) after_s=\(limits.start.logSeconds)")
            ended = await end(ticket.generation, why, started: false, within: limits.lateStart) {
                _ = await work.result(within: nil)
                try await stop()
            }
        }
        if ended { noteEnd(why, started: false) }
        return false
    }

    /// Ends the running capture.
    func stop(_ ticket: CaptureTicket, _ stop: @escaping @Sendable () async throws -> Void) async -> StopResult {
        if watch.close() >= limits.healthy.wholeNanoseconds { startNewCount() }
        let late = CaptureFailure(.other, "the stop took longer than \(limits.stop.logSeconds) s")
        guard await end(ticket.generation, late, started: true, within: limits.stop, stop) else { return .notStopped }
        // Asked only now: somebody at the Mac may have stopped it meanwhile.
        guard let why = watch.ending else { return .clean }
        noteFailure(why)
        return .failed
    }

    /// The loop found that no viewer is left.
    func viewerLeft() {
        if recovering, teardown == nil { env.log("capture.recovery_over reason=viewer_left") }
        failure = nil
        noDisplaySince = nil
        startNewCount()
        teardown?.viewerLeft = true
        if teardown == nil { gaveUp = nil }
    }

    /// Sleeps while a capture runs, but not on after it stopped by itself.
    nonisolated func sleep(_ duration: Duration) async {
        let end = env.now() + duration.wholeNanoseconds
        while !watch.needsAttention {
            let now = env.now()
            guard now < end else { return }
            await env.sleep(min(limits.poll, .nanoseconds(end - now)))
        }
    }

    // MARK: - Waiting

    /// Returns true when it is time to look for a display and start a capture.
    private func waitForTurn() async -> Bool {
        while true {
            if env.ended() { return false }
            let viewer = watch.lookForViewer()
            if viewer == .gone {
                // Here, not only in the loop: another one may be there by then.
                viewerLeft()
                return false
            }
            lookAtTeardown()
            if let reason = gaveUp {
                if let why = newChance(after: reason) { countAgain(why); continue }
            } else if viewer == .ready, env.now() >= notBefore {
                if !recovering || env.mayCapture() { return true }
                giveUp(.notAllowed)
            }
            await env.sleep(limits.poll)
        }
    }

    /// Whether the capture that took too long to end has ended by now.
    private func lookAtTeardown() {
        guard let late = teardown, let result = late.work.finished else { return }
        switch result {
        case .failure(let error):
            guard !late.logged else { return }
            teardown?.logged = true
            env.log("capture.late_stop_ended capture=\(late.generation) result=failed reason=\"\(Self.failure(error).text)\"")
        case .success(let at):
            env.log("capture.late_stop_ended capture=\(late.generation) result=stopped after_s=\(Duration.nanoseconds(at - late.began).logSeconds)")
            if watch.ending?.kind == .stoppedByUser { watch.logEnd(.picture) }
            teardown = nil
            gaveUp = nil
            // The one after it has to wait its turn, unless it is for a viewer
            // that came later. What refuses it stays with `watch`.
            if !late.viewerLeft { noteEnd(late.why, started: late.started) }
        }
    }

    /// What allows one more series after giving up.
    private func newChance(after reason: GaveUp) -> String? {
        let viewers = watch.viewersConnected
        switch reason {
        case .notStopped:
            if viewers != viewersSeen {
                viewersSeen = viewers
                logGaveUp(reason)
            }
            return nil
        case .stoppedByUser:
            // Nobody was there when it happened, or since.
            return watch.isStoppedByUser ? nil : "viewer_came_later"
        case .triesUsed, .noDisplay, .notAllowed:
            if viewers != viewersSeen { return "viewer_connected" }
            return env.displayChanges() != displayChangesSeen ? "display_changed" : nil
        }
    }

    private func countAgain(_ why: String) {
        env.log("capture.counting_again reason=\(why)")
        gaveUp = nil
        startNewCount()
        // Used up here, whatever comes of it.
        viewersSeen = watch.viewersConnected
        displayChangesSeen = env.displayChanges()
        notBefore = env.now()
        if noDisplaySince != nil { noDisplaySince = notBefore }
        if failure != nil {
            tries = 1
            notBefore += limits.retryDelays[0].wholeNanoseconds
        }
    }

    private func startNewCount() {
        tries = 0
        waitedForDisplay = 0
        notBefore = 0
    }

    /// The first thing that went wrong since the last count: from here on,
    /// connecting viewers are new to this series.
    private func beginSeriesIfNew() {
        if tries == 0 && !recovering { viewersSeen = watch.viewersConnected }
    }

    private func noteNoDisplay(_ why: CaptureFailure) {
        beginSeriesIfNew()
        let now = env.now()
        if noDisplaySince == nil {
            noDisplaySince = now
            env.log("capture.no_display reason=\"\(why.text)\" waiting_up_to_s=\(limits.displayWait.logSeconds)")
        }
        if waitedForDisplay + (now - (noDisplaySince ?? now)) >= limits.displayWait.wholeNanoseconds {
            giveUp(.noDisplay)
        } else {
            notBefore = now + limits.displayPoll.wholeNanoseconds
        }
    }

    /// A capture started: that settles it, a display in the list does not.
    private func displayIsBack() {
        guard let since = noDisplaySince else { return }
        let waited = env.now() - since
        waitedForDisplay += waited
        noDisplaySince = nil
        env.log("capture.display_back waited_s=\(Duration.nanoseconds(waited).logSeconds)")
    }

    /// A capture has ended, all of it. `why` is what the loop knew.
    private func noteEnd(_ why: CaptureFailure, started: Bool) {
        let why = watch.ending ?? why
        if !started, why.kind == .noDisplay { noteNoDisplay(why) } else { noteFailure(why) }
    }

    private func noteFailure(_ why: CaptureFailure) {
        beginSeriesIfNew()
        failure = why
        switch why.kind {
        case .stoppedByUser:
            giveUp(.stoppedByUser)
        case .notAllowed:
            giveUp(.notAllowed)
        case .noDisplay, .other:
            tries += 1
            if tries > limits.retryDelays.count {
                giveUp(.triesUsed)
            } else {
                let delay = limits.retryDelays[tries - 1]
                notBefore = env.now() + delay.wholeNanoseconds
                env.log("capture.will_retry try=\(tries)/\(limits.retryDelays.count) in_s=\(delay.logSeconds) reason=\"\(why.text)\"")
            }
        }
    }

    private func giveUp(_ reason: GaveUp) {
        gaveUp = reason
        logGaveUp(reason)
    }

    private func logGaveUp(_ reason: GaveUp) {
        let next = switch reason {
        case .triesUsed, .noDisplay: "a viewer connects or the display changes"
        case .notAllowed: "Screen Recording is allowed for the host and a viewer connects; if it is allowed, restart the video agent"
        case .stoppedByUser: "no viewer has been heard for \(Int(ViewerPresence.idleSeconds)) s and one connects after that"
        case .notStopped: "the old capture has ended or the video agent is restarted by hand"
        }
        env.log("capture.gave_up reason=\(reason.rawValue) no_capture_until=\"\(next)\"")
    }

    // MARK: - Bounded steps

    private func lookUp() async -> Found {
        let limit = "the display look-up took longer than \(limits.lookUp.logSeconds) s"
        if let late = lateLookUp {
            // One at a time: look-ups that never end would pile up. What the
            // late one says is old by now.
            guard await late.result(within: limits.lookUp) != nil else { return .failed(CaptureFailure(.other, limit)) }
            lateLookUp = nil
        }
        displayChangesSeen = env.displayChanges()
        let work = BoundedWork(timeLimit: env.timeLimit, env.findTarget)
        switch await work.result(within: limits.lookUp) {
        case .success(let target):
            return .display(target)
        case .failure(let error):
            let why = Self.failure(error)
            return why.kind == .noDisplay ? .none(why) : .failed(why)
        case nil:
            lateLookUp = work
            env.log("capture.look_up_timed_out after_s=\(limits.lookUp.logSeconds)")
            return .failed(CaptureFailure(.other, limit))
        }
    }

    /// Runs `stop`. True only when the capture is known to have ended; until
    /// then no other one may start.
    private func end(_ generation: UInt64, _ why: CaptureFailure, started: Bool, within limit: Duration,
                     _ stop: @escaping @Sendable () async throws -> Void) async -> Bool {
        let now = env.now
        let began = now()
        let work = BoundedWork<UInt64>(timeLimit: env.timeLimit) {
            try await stop()
            return now()
        }
        var late = Teardown(generation: generation, began: began, work: work, why: why, started: started)
        let notEnded: CaptureFailure
        switch await work.result(within: limit) {
        case .success:
            if watch.ending?.kind == .stoppedByUser { watch.logEnd(.picture) }
            return true
        case .failure(let error):
            notEnded = Self.failure(error)
            env.log("capture.stop_failed capture=\(generation) reason=\"\(notEnded.text)\"")
            late.logged = true
        case nil:
            notEnded = CaptureFailure(.other, "it takes longer than \(limit.logSeconds) s")
            env.log("capture.stop_timed_out capture=\(generation) after_s=\(limit.logSeconds)")
        }
        if watch.ending?.kind == .stoppedByUser { watch.logEnd(.picture, notEnded) }
        teardown = late
        giveUp(.notStopped)
        return false
    }

    private static func failure(_ error: any Error) -> CaptureFailure {
        error as? CaptureFailure ?? CaptureFailure(.other, error.localizedDescription)
    }
}

/// Frame ids that go on from one capture to the next.
///
/// A viewer (v0.4.1) takes ids that start again at 1 for the old stream as long
/// as that had no more than three frames: it drops the new keyframe, and then
/// gives its decoder the frames after it. An id that goes on is never old.
///
/// A new size leaves one id out. The viewer then marks the keyframe for its
/// decoder as the start of something else, as it does after a restart.
struct StreamFrameIDs {
    private var made: (width: Int32, height: Int32, after: UInt64)?
    private var sentSize: (width: Int32, height: Int32)?

    /// For a new capture: the id that its first frame comes after. `lastSent`:
    /// the last one of the captures before, 0 for none.
    mutating func next(width: Int32, height: Int32, lastSent: UInt64) -> UInt64 {
        // A capture that never sent a frame has shown the viewer no size.
        if let made, lastSent > made.after { sentSize = (made.width, made.height) }
        let after = sentSize.map { $0 != (width, height) } ?? false ? lastSent + 1 : lastSent
        made = (width, height, after)
        return after
    }
}

/// One capture, made for a display and not started yet.
struct RecoverableCapture<Target: Sendable> {
    enum Ending {
        case displayChanged(Target), failed, viewerLeft, over
    }
    /// Its number in CapturedPicture.
    let number: UInt64
    let start: @Sendable () async throws -> Void
    /// Returns once all of it has ended; throws when nobody knows.
    let stop: @Sendable () async throws -> Void
    /// Whether the display is another one, or changed.
    let isChange: (Target) -> Bool
    /// It ran, and has ended.
    let ended: (Ending) -> Void
}

/// The capture loop with captureAutoRecovery: one capture after the other until
/// a timed run ends. The host and the self-test both run this one.
enum CaptureRecoveryLoop {
    /// Runs in the caller's isolation, so the closures are not sent anywhere.
    static func run<Target>(isolation: isolated (any Actor)? = #isolation,
                            _ recovery: CaptureRecovery<Target>, picture: CapturedPicture,
                            monitor: DisplayChangeMonitor, deadline: Date? = nil, presence: ViewerPresence? = nil,
                            waitForViewer: () async -> Void,
                            make: (Target, CaptureTicket) throws -> RecoverableCapture<Target>) async throws {
        /// The capture last made; its area can still be in use.
        var last: UInt64?
        while !recovery.isOver {
            if recovery.viewerIsGone {
                if let last { picture.end(last) }
                await recovery.viewerLeft()
                await waitForViewer()
                continue
            }
            let generation = monitor.currentGeneration
            guard let (target, ticket) = await recovery.nextTarget() else { continue }
            let capture = try make(target, ticket)
            last = capture.number
            guard await recovery.start(ticket, capture.start, stop: capture.stop) else {
                picture.end(capture.number)
                continue
            }
            let changed: Target? = await DisplayFollower.waitForChangeOrViewerIdle(
                isolation: isolation, monitor: monitor, since: generation, deadline: deadline, presence: presence,
                sleep: { await recovery.sleep($0) },
                query: { await recovery.currentTarget() },
                isChange: capture.isChange,
                alsoStop: { recovery.watch.needsAttention || recovery.viewerIsGone || recovery.isOver })
            let result = await recovery.stop(ticket, capture.stop)
            if result == .clean, let changed {
                // Its area holds until the next one's first frame.
                capture.ended(.displayChanged(changed))
                continue
            }
            picture.end(capture.number)
            switch result {
            // Its encoder may hang: nobody asks it anything.
            case .notStopped: break
            case .failed: capture.ended(.failed)
            case .clean: capture.ended(recovery.isOver ? .over : .viewerLeft)
            }
        }
    }
}
