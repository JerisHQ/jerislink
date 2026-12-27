import Foundation

// captureAutoRecovery (video-settings.plist, off unless set): starts the screen
// capture again after ScreenCaptureKit stopped it, did not start it, or did not
// answer in time, and waits for a display while there is none.
//
// Without it the capture loop is as it was: a capture that ScreenCaptureKit
// stopped stays off until the display changes or the viewer has been quiet for
// 15 s, and a look-up or a start that fails ends the process.
//
// Everything that starts or stops a capture runs in the capture loop
// (JerisLinkHostMain), one step after the other. The callbacks only leave a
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
    /// A start that ran out of time: how much longer it may take to end. Only
    /// then can its stream be stopped, and only after that comes a new one.
    var lateStart: Duration = .seconds(5)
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
    /// Heard a moment ago, but without a session: nothing would be sent.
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
    private var whenDone: (@Sendable (Result<Value, any Error>) -> Void)?
    private let timeLimit: @Sendable (Duration) async -> Void

    /// Starts at once. `timeLimit` sleeps for a limit.
    init(timeLimit: @escaping @Sendable (Duration) async -> Void,
         _ work: @escaping @Sendable () async throws -> Value) {
        self.timeLimit = timeLimit
        Task.detached(priority: .userInitiated) { [self] in
            do { ended(.success(try await work())) } catch { ended(.failure(error)) }
        }
    }

    /// The result, or nil when the work still runs after `limit`. One caller
    /// at a time.
    func result(within limit: Duration) async -> Result<Value, any Error>? {
        await withCheckedContinuation { (c: CheckedContinuation<Void, Never>) in
            lock.lock()
            if result != nil {
                lock.unlock()
                c.resume()
                return
            }
            waiter = c
            timer = Task.detached { [self] in
                await timeLimit(limit)
                if !Task.isCancelled { wakeWaiter() }
            }
            lock.unlock()
        }
        return current()
    }

    /// Runs `body` when the work ends; at once if it already has.
    func whenDone(_ body: @escaping @Sendable (Result<Value, any Error>) -> Void) {
        lock.lock()
        let done = result
        if done == nil { whenDone = body }
        lock.unlock()
        if let done { body(done) }
    }

    private func current() -> Result<Value, any Error>? {
        lock.lock(); defer { lock.unlock() }
        return result
    }

    private func ended(_ r: Result<Value, any Error>) {
        lock.lock()
        result = r
        let body = whenDone
        whenDone = nil
        lock.unlock()
        wakeWaiter()
        body?(r)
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
/// the newest one's counts, from `CaptureWatch.begin` until that capture
/// reports its end or the loop is done with it. Any thread.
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

    /// The capture ended by itself. False: a capture that no longer counts.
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
final class CaptureWatch: @unchecked Sendable {
    private let lock = NSLock()
    private let now: @Sendable () -> UInt64
    private let log: @Sendable (String) -> Void
    private let wake: @Sendable () -> Void

    private var generation: UInt64 = 0
    /// The newest capture's callbacks count.
    private var open = false
    private var firstFrameAt: UInt64?
    private var report: (failure: CaptureFailure, at: UInt64)?
    private var viewers: UInt64 = 0

    init(now: @escaping @Sendable () -> UInt64, log: @escaping @Sendable (String) -> Void,
         wake: @escaping @Sendable () -> Void) {
        self.now = now
        self.log = log
        self.wake = wake
    }

    /// Before a capture starts: from now on only its callbacks count.
    func begin() -> CaptureTicket {
        lock.lock(); defer { lock.unlock() }
        generation &+= 1
        open = true
        firstFrameAt = nil
        report = nil
        return CaptureTicket(generation, self)
    }

    /// The running capture ended by itself: the loop has something to do.
    var needsAttention: Bool {
        lock.lock(); defer { lock.unlock() }
        return report != nil
    }

    /// A viewer connected (a new session). A running capture stays as it is;
    /// only a recovery that has given up looks at this.
    func viewerConnected() {
        lock.lock(); viewers &+= 1; lock.unlock()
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
        lock.lock()
        guard open, number == generation else {
            lock.unlock()
            log("capture.late_stop_ignored capture=\(number) reason=\"\(failure.text)\"")
            return false
        }
        open = false
        report = (failure, now())
        lock.unlock()
        log("capture.stopped capture=\(number) reason=\"\(failure.text)\"")
        wake()
        return true
    }

    fileprivate func frameSent(_ number: UInt64) {
        lock.lock()
        let counts = number == generation && firstFrameAt != nil
        lock.unlock()
        // Handed to the network. Whether it arrived is not known here.
        if counts { log("capture.new_frame_sent capture=\(number)") }
    }

    /// The loop is done with the newest capture: its callbacks count no more.
    /// `ranFor`: from its first frame until now, or until it stopped by itself.
    fileprivate func close() -> (failure: CaptureFailure?, ranFor: UInt64) {
        lock.lock(); defer { lock.unlock() }
        open = false
        let end = report?.at ?? now()
        let ran = firstFrameAt.map { end > $0 ? end - $0 : 0 } ?? 0
        let failure = report?.failure
        report = nil
        return (failure, ran)
    }
}

/// The decisions of the capture loop when captureAutoRecovery is on. The loop
/// calls, over and over: `nextTarget`, `watch.begin`, `start`, `stop`.
///
/// Tries are counted in a series. A series has `retryDelays.count` tries and
/// `displayWait` of waiting for a display; after that it gives up. The count
/// starts again only after
/// - a capture ran for `healthy` from its first frame, or
/// - no viewer was left, and one came back, or
/// - after giving up: a viewer connected since the series began, or macOS
///   reported a display change since the last look-up. One series for each.
///
/// Two ends are final for longer: when somebody at the Mac stopped the capture,
/// only a viewer that comes back after nobody was left starts a new one; and
/// when a capture is not known to have ended, nothing does, because its stream
/// may still run. Then the video agent has to be restarted by hand.
actor CaptureRecovery<Target: Sendable> {
    struct Environment: Sendable {
        /// Looks up the display; throws CaptureFailure.
        var findTarget: @Sendable () async throws -> Target
        var viewer: @Sendable () -> CaptureViewer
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
        /// Nobody knows whether it ended. No capture starts any more.
        case notStopped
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
    private var viewersSeen: UInt64 = 0
    private var displayChangesSeen: UInt64 = 0
    /// A look-up that ran out of time and still runs.
    private var lateLookUp: BoundedWork<Target>?

    init(_ env: Environment, limits: CaptureRecoveryLimits = CaptureRecoveryLimits()) {
        self.env = env
        self.limits = limits
        watch = CaptureWatch(now: env.now, log: env.log, wake: env.wake)
    }

    private var recovering: Bool { failure != nil || noDisplaySince != nil }

    // MARK: - The capture loop's steps

    /// The display to capture next, once it is time for it. nil: nobody is left
    /// to capture for, or a timed run is over; the loop starts over.
    func nextTarget() async -> Target? {
        while await waitForTurn() {
            switch await lookUp() {
            case .display(let target):
                if recovering {
                    // Again: the look-up took its time.
                    guard env.viewer() == .ready else { continue }
                    displayIsBack()
                    if tries > 0 { env.log("capture.retry try=\(tries)/\(limits.retryDelays.count)") }
                }
                return target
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
        var why: CaptureFailure
        var report: CaptureFailure?
        switch await work.result(within: limits.start) {
        case .success:
            failure = nil
            return true
        case .failure(let error):
            why = Self.failure(error)
            report = watch.close().failure
            env.log("capture.start_failed capture=\(ticket.generation) reason=\"\(why.text)\"")
        case nil:
            // Not started in time is not the same as not started. Its stream
            // can still come up, so first wait for the start to end.
            report = watch.close().failure
            env.log("capture.start_timed_out capture=\(ticket.generation) after_s=\(limits.start.logSeconds)")
            guard await work.result(within: limits.lateStart) != nil else {
                let log = env.log
                work.whenDone { result in
                    guard case .success = result else { return }
                    // It came up after all, with nobody waiting for it.
                    Task.detached {
                        do {
                            try await stop()
                            log("capture.late_start_stopped capture=\(ticket.generation)")
                        } catch {
                            log("capture.late_start_not_stopped capture=\(ticket.generation) reason=\"\(Self.failure(error).text)\"")
                        }
                    }
                }
                giveUp(.notStopped)
                return false
            }
            why = CaptureFailure(.other, "the start took longer than \(limits.start.logSeconds) s")
        }
        // Its own report says more than the start's error.
        if let report { why = report }
        if await end(ticket.generation, stop) { noteFailure(why) }
        return false
    }

    /// Ends the running capture.
    func stop(_ ticket: CaptureTicket, _ stop: @escaping @Sendable () async throws -> Void) async -> StopResult {
        let capture = watch.close()
        if capture.ranFor >= limits.healthy.wholeNanoseconds { startNewCount() }
        guard await end(ticket.generation, stop) else { return .notStopped }
        guard let why = capture.failure else { return .clean }
        noteFailure(why)
        return .failed
    }

    /// The loop found that no viewer is left.
    func viewerLeft() {
        guard gaveUp != .notStopped else { return }
        if recovering { env.log("capture.recovery_over reason=viewer_left") }
        failure = nil
        noDisplaySince = nil
        gaveUp = nil
        startNewCount()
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
            let viewer = env.viewer()
            if viewer == .gone { return false }
            if let reason = gaveUp {
                if let why = newChance(after: reason) { countAgain(why); continue }
            } else if !recovering {
                return true
            } else if viewer == .ready, env.now() >= notBefore {
                if env.mayCapture() { return true }
                giveUp(.notAllowed)
            }
            await env.sleep(limits.poll)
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
            return nil
        case .triesUsed, .noDisplay, .notAllowed:
            if viewers != viewersSeen { return "viewer_connected" }
            return env.displayChanges() != displayChangesSeen ? "display_changed" : nil
        }
    }

    private func countAgain(_ why: String) {
        env.log("capture.counting_again reason=\(why)")
        gaveUp = nil
        startNewCount()
        viewersSeen = watch.viewersConnected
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

    private func displayIsBack() {
        guard let since = noDisplaySince else { return }
        let waited = env.now() - since
        waitedForDisplay += waited
        noDisplaySince = nil
        env.log("capture.display_back waited_s=\(Duration.nanoseconds(waited).logSeconds)")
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
        case .stoppedByUser: "the viewer leaves and one connects again"
        case .notStopped: "the video agent is restarted by hand"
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

    /// Runs `stop`. True only when the capture is known to have ended; without
    /// that no other one may start.
    private func end(_ generation: UInt64, _ stop: @escaping @Sendable () async throws -> Void) async -> Bool {
        let work = BoundedWork(timeLimit: env.timeLimit, stop)
        switch await work.result(within: limits.stop) {
        case .success:
            return true
        case .failure(let error):
            env.log("capture.stop_failed capture=\(generation) reason=\"\(Self.failure(error).text)\"")
        case nil:
            env.log("capture.stop_timed_out capture=\(generation) after_s=\(limits.stop.logSeconds)")
            let log = env.log
            work.whenDone { _ in log("capture.late_stop_ended capture=\(generation)") }
        }
        giveUp(.notStopped)
        return false
    }

    private static func failure(_ error: any Error) -> CaptureFailure {
        error as? CaptureFailure ?? CaptureFailure(.other, error.localizedDescription)
    }
}
