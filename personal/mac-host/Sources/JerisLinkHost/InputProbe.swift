import CoreMedia
import CoreVideo
import Darwin
import Foundation
import notify

/// Input latency probe and capture-on-input for the Mac host. Both are off
/// by default and host only: nothing changes on the wire, and a viewer
/// cannot tell whether either one is on.
///
/// `--input-probe on` or JERISLINK_INPUT_PROBE=on (control and video
/// service): keys, clicks and scrolls arrive in the control service, frames
/// are captured in the video service.
/// The control service stamps the time an event left for the input helper
/// (uptime ns) into a Darwin notify state; the video service reads it on each
/// captured frame and on a 20 ms poll timer (a still screen gets no frames).
/// Both processes read the same clock (mach absolute time), so the video
/// service can log, per 10 s window and for the whole session:
/// - `cap_cb`: ScreenCaptureKit displayTime to the capture callback (every
///   frame), timed as the callback arrives, before any wait for the lock.
/// - `in_cap`: input sent to the helper, to the displayTime of the first frame
///   captured after it, if that came within 500 ms (helper post, app redraw,
///   compositing and capture cadence together). It counts even when a newer
///   frame replaces that one in the capture gate.
/// - `in_handoff`: input sent, to the frame that shows it (that first frame,
///   or the newer one that replaced it in the gate) being handed on to the
///   capture handoff (`in_cap` plus the callback delay and any hold in the
///   capture gate). This is the earlier `in_sub`, timed the same way, so it
///   is the field to compare with runs from before the split. With
///   `--capture-handoff latest` that frame is only parked there: it may wait
///   for the encoder, or a newer frame may replace it while the encoder is
///   busy.
/// - `in_enc`: input sent, to a frame that shows it really going into
///   VideoToolbox: the frame handed on, or a newer one handed on after it
///   (with `latest`, one that replaced it in the handoff; a newer frame shows
///   the input too). The encoder reports that time itself, after its own
///   setup (a pending ABR change, the frame context), right before the
///   VideoToolbox call, with either handoff; so even with `queue` it can be
///   later than `in_handoff`. Each frame is handed on with its own submit
///   tag, which goes with it through the handoff and comes back in the
///   encoder's report: frames are matched by that tag, in handoff order,
///   never by capture time (without a displayTime the capture time is the
///   callback time, which can be later than the next frame's, and two
///   frames can share one). An encoder that does not report submits leaves
///   `in_enc` empty. `in_enc_lost`: inputs handed on whose frame (or a newer
///   one) did not go into the encoder within 2 s of the input, judged by the
///   encoder's submit stamp (the capture session ended, or the handoff
///   dropped the frame when it stopped). A frame stamped within 2 s counts
///   even when VideoToolbox returns after that: the encoder reports the
///   call's start, and the wait is not ended while the call is under way.
///   Each input handed on is recorded once, when that wait ends: `in_cap`,
///   `in_handoff` and `in_enc` (or `in_enc_lost`) in one update, so they
///   land in the same window and, when the encoder reports submits,
///   `in_all_n` = `in_enc_all_n` + `in_enc_lost`.
/// - `in_noframe`: inputs that got no new frame within 500 ms, judged by
///   capture time: the first frame captured after the input came later than
///   that, or none came at all (counted 750 ms after the input, allowing
///   250 ms for a late capture callback). A frame captured in time counts as
///   an answer even when it reaches the encoder late; that delay is in
///   `in_handoff` and `in_enc`.
/// The encoder and sender fields already on the same line (`cap_enc`,
/// `callback`, `udp_send`, pacing) cover the rest of the host path. The
/// control service logs how long each MRI1 send to the helper took.
///
/// `--input-capture on` or JERISLINK_INPUT_CAPTURE=on (control and video
/// service): ScreenCaptureKit may deliver up to twice the stream rate;
/// `CapturePacer` keeps the long-run rate at or under fps and lets the first
/// frame after an input through early instead of at the next capture slot.
/// It only gains when the display refreshes faster than the stream rate.
/// The gate paces frames handed on to the capture handoff (the handoff
/// enqueue interval), not encoder submits: with `--capture-handoff latest` a
/// frame it lets through can still wait in the handoff for the encoder, or
/// be replaced there by the next one. The video service logs this once at
/// start (`input.capture gate_paces=handoff_enqueue ...`).
/// The control service stamps input when either flag is on, and while it
/// runs it refreshes a heartbeat (its uptime, every second) under a second
/// name; the video service treats a heartbeat older than 3 s as no control
/// service (one that died, whatever its pid became), checks once a second,
/// and turns early release off (and says so) while none stamps.
///
/// Mouse moves never stamp the state: they reach the video service directly
/// and would keep the gate open; only keys, buttons and scrolls do.
/// The names live under `user.uid.<uid>.`, which notifyd lets only that user
/// (and root) register, read, set or post: another local account can
/// neither learn when input happens nor feed stamps. The reader still checks
/// every stamp against its own clock before using it.
enum InputSignal {
    /// The stamp name for this user.
    static func name(uid: uid_t = getuid()) -> String {
        "user.uid.\(uid).com.jerislink.host.input-probe"
    }

    /// The control service's presence under `name`: a heartbeat, the uptime
    /// (ns) of its last beat while a Poster is alive, 0 after.
    static func presenceName(_ name: String) -> String { name + ".control" }

    /// How often a live Poster refreshes its heartbeat.
    static let heartbeatNs: UInt64 = 1_000_000_000
    /// A heartbeat older than this means no control service runs.
    static let presenceMaxAgeNs: UInt64 = 3_000_000_000

    /// A heartbeat stamped at `beatNs` is fresh at `nowNs`: set, not ahead of
    /// the clock (no real beat can be) and at most `maxAgeNs` old. A value left
    /// by a control service that died goes stale, so a pid reused by another
    /// process (or any old value) cannot keep it alive.
    static func beatIsFresh(_ beatNs: UInt64, nowNs: UInt64, maxAgeNs: UInt64) -> Bool {
        beatNs > 0 && beatNs <= nowNs && nowNs - beatNs <= maxAgeNs
    }

    /// Control service side: times every MRI1 send and stamps input times.
    /// InputHelperClient calls `delivered` under its own lock, right after
    /// each send, so stamps are published in send order.
    final class Poster: @unchecked Sendable {
        private let token: Int32?
        private let presenceToken: Int32?
        private let name: String
        private let minGapNs: UInt64
        private let log: (String) -> Void
        private let observe: ((UInt64) -> Void)?
        /// Refreshes the heartbeat. Its handler holds only the presence
        /// token, never the Poster, so deinit never runs on `beatQueue`.
        private let beatQueue: DispatchQueue
        private let beat: DispatchSourceTimer?
        private let lock = NSLock()
        private var lastPostNs: UInt64 = 0
        private var posts: UInt64 = 0
        private var events: UInt64 = 0
        private var deliverWindow = LatencyHistogram()
        private var ticker = StatsTicker()

        /// Stamps at most once per `minGapNs`, so a burst of events costs a
        /// few notifyd calls, not one per event.
        /// `name`: the notify name (self-tests use their own).
        /// `heartbeatNs`, `observe`: self-test only (a faster heartbeat;
        /// every stamp as it is published).
        init(name: String = InputSignal.name(), minGapNs: UInt64 = 2_000_000,
             heartbeatNs: UInt64 = InputSignal.heartbeatNs, observe: ((UInt64) -> Void)? = nil,
             log: @escaping (String) -> Void = { line in print(line); fflush(stdout) }) {
            var t: Int32 = 0
            token = notify_register_check(name, &t) == 0 ? t : nil
            var p: Int32 = 0
            let presence = InputSignal.presenceName(name)
            let presenceToken: Int32? = notify_register_check(presence, &p) == 0 ? p : nil
            self.presenceToken = presenceToken
            let queue = DispatchQueue(label: "jerislink.input-probe.presence", qos: .utility)
            beatQueue = queue
            if let presenceToken {
                _ = notify_set_state(presenceToken, DispatchTime.now().uptimeNanoseconds)
                _ = notify_post(presence)
                let period = DispatchTimeInterval.nanoseconds(Int(clamping: max(heartbeatNs, 1_000_000)))
                let timer = DispatchSource.makeTimerSource(queue: queue)
                timer.schedule(deadline: .now() + period, repeating: period, leeway: .milliseconds(10))
                timer.setEventHandler {
                    _ = notify_set_state(presenceToken, DispatchTime.now().uptimeNanoseconds)
                }
                timer.resume()
                beat = timer
            } else {
                beat = nil
            }
            self.name = name
            self.minGapNs = minGapNs
            self.observe = observe
            self.log = log
            log("input.probe control=on signal=\(token != nil && presenceToken != nil ? "notify" : "unavailable")")
        }

        deinit {
            beat?.cancel()
            // A beat already running finishes before the state is cleared,
            // so it cannot set it again after.
            beatQueue.sync {}
            if let presenceToken {
                _ = notify_set_state(presenceToken, 0)
                _ = notify_cancel(presenceToken)
            }
            if let token { _ = notify_cancel(token) }
        }

        var available: Bool { token != nil && presenceToken != nil }

        /// One event reached the helper: `startNs` when the send was asked
        /// for, `endNs` when send() returned. `signal`: a key, button or
        /// scroll. Returns a stats line every 10 s; the caller logs it with
        /// `emit` after it lets go of its own lock.
        func delivered(startNs: UInt64, endNs: UInt64, signal: Bool) -> String? {
            lock.lock(); defer { lock.unlock() }
            events &+= 1
            deliverWindow.add(endNs > startNs ? Double(endNs - startNs) / 1_000_000.0 : 0)
            // Only a time after the last stamp, and at least minGapNs after
            // it, is published: stamps never go backwards.
            if signal, let token, endNs > lastPostNs, endNs - lastPostNs >= minGapNs {
                lastPostNs = endNs
                posts &+= 1
                _ = notify_set_state(token, endNs)
                _ = notify_post(name)
                observe?(endNs)
            }
            guard ticker.due(nowNs: endNs) else { return nil }
            let line = "input.probe mri1_events=\(events) signal_posts=\(posts) " + deliverWindow.fields("mri1_send")
            deliverWindow.reset()
            return line
        }

        func emit(_ line: String) { log(line) }

        /// Self-test only.
        var postCount: UInt64 {
            lock.lock(); defer { lock.unlock() }
            return posts
        }
    }

    /// Video service side: the newest stamped input time, and whether a
    /// control service that stamps is running.
    final class Reader: @unchecked Sendable {
        private let token: Int32?
        private let presenceToken: Int32?

        init(name: String = InputSignal.name()) {
            var t: Int32 = 0
            token = notify_register_check(name, &t) == 0 ? t : nil
            var p: Int32 = 0
            presenceToken = notify_register_check(InputSignal.presenceName(name), &p) == 0 ? p : nil
        }

        deinit {
            if let token { _ = notify_cancel(token) }
            if let presenceToken { _ = notify_cancel(presenceToken) }
        }

        var available: Bool { token != nil && presenceToken != nil }

        /// The stamped time when it may have changed since the last call, else
        /// nil. notify_check may report a change that is not one (and always
        /// does on the first call): InputFrameMatcher ignores times it has seen.
        func latest() -> UInt64? {
            guard let token else { return nil }
            var check: Int32 = 0
            guard notify_check(token, &check) == 0, check != 0 else { return nil }
            var state: UInt64 = 0
            guard notify_get_state(token, &state) == 0, state > 0 else { return nil }
            return state
        }

        /// True while a control service that stamps input runs: its heartbeat
        /// is at most `maxAgeNs` old on this process's clock, read after the
        /// state (`maxAgeNs`: self-tests pass a shorter one).
        func stamperRunning(maxAgeNs: UInt64 = InputSignal.presenceMaxAgeNs) -> Bool {
            guard token != nil, let presenceToken else { return false }
            var state: UInt64 = 0
            guard notify_get_state(presenceToken, &state) == 0 else { return false }
            return InputSignal.beatIsFresh(state, nowNs: DispatchTime.now().uptimeNanoseconds, maxAgeNs: maxAgeNs)
        }
    }
}

/// The video service's view of InputSignal.Reader (a fake in self-tests).
struct InputStampSource: Sendable {
    /// The newest stamp when it may have changed, else nil.
    let latest: @Sendable () -> UInt64?
    /// A control service that stamps input is running.
    let stamperRunning: @Sendable () -> Bool

    init(latest: @escaping @Sendable () -> UInt64?, stamperRunning: @escaping @Sendable () -> Bool) {
        self.latest = latest
        self.stamperRunning = stamperRunning
    }

    init(_ reader: InputSignal.Reader) {
        latest = { reader.latest() }
        stamperRunning = { reader.stamperRunning() }
    }
}

/// The thresholds `--input-capture on` paces frames with, in ns of credit
/// (one interval of credit = one frame). Every threshold applies to frames
/// handed on to the capture handoff, not to encoder submits.
struct CaptureGateRule {
    let intervalNs: UInt64

    init(fps: Int32) {
        intervalNs = 1_000_000_000 / UInt64(max(1, fps))
    }

    /// A new frame passes with this much credit. The 0.85 margin keeps
    /// capture jitter from holding a frame at the stream rate.
    var steadyNs: UInt64 { intervalNs * 85 / 100 }
    /// The first frame after an input passes with this much.
    var inputNs: UInt64 { intervalNs * 45 / 100 }
    /// A held frame goes out at this much, a little after a full interval,
    /// so a fresh frame that arrives on its slot wins over the held one.
    var flushNs: UInt64 { intervalNs * 115 / 100 }
    /// Credit stops building here. It must stay above `flushNs`; the room
    /// above `steadyNs` absorbs callback jitter of about +-0.3 interval.
    var capNs: UInt64 { intervalNs * 3 / 2 }
    /// No two frames are handed on to the capture handoff closer than this
    /// (the minimum handoff enqueue interval), so even an early frame keeps
    /// the rate under about twice fps. Encoder submits can be further apart:
    /// with the `latest` handoff a frame waits there while the encoder is
    /// busy, and a newer one replaces it.
    var minGapNs: UInt64 { intervalNs * 45 / 100 }

    /// The line the video service logs once at start with `--input-capture
    /// on`: what the gate's interval limits, for whoever reads the log.
    func handoffLine(handoff: CaptureHandoff) -> String {
        let ms = { (ns: UInt64) in String(format: "%.1f", Double(ns) / 1_000_000.0) }
        let what: String
        switch handoff {
        case .latest:
            what = "a frame handed on can still wait there for the encoder, or be replaced by a newer one;"
                + " the time to the encoder is in_enc, not in_handoff"
        case .queue:
            what = "with handoff=queue a frame handed on goes into the encoder in the same call, after the"
                + " encoder's own setup; the time to the encoder is in_enc, not in_handoff"
        }
        return "input.capture gate_paces=handoff_enqueue handoff=\(handoff.rawValue)"
            + " min_handoff_gap_ms=\(ms(minGapNs)) handoff_interval_ms=\(ms(intervalNs))"
            + " (the gate spaces frames handed on to the capture handoff, not encoder submits: \(what))"
    }
}

/// Long-run rate control for `--input-capture on`, on the monotonic clock
/// (uptime ns when a frame is handed on to the capture handoff, not its
/// capture time and not when the encoder takes it). Credit
/// builds at one interval per interval, up to `capNs`; every frame sent
/// spends one interval. A frame needs at least `inputNs` of credit, so
/// credit never ends below inputNs - interval: over any span T at most
/// T / interval + 2.05 frames go out, whatever the capture timing, and a
/// timer that fires late only spends credit later: it cannot make the
/// frames after it denser. No two frames go out closer than `minGapNs`.
struct CapturePacer {
    let rule: CaptureGateRule
    private var creditNs: Int64
    /// When `creditNs` was last brought up to date (the last frame sent);
    /// 0 = never.
    private var atNs: UInt64 = 0

    init(rule: CaptureGateRule) {
        self.rule = rule
        creditNs = Int64(rule.capNs)
    }

    func credit(at nowNs: UInt64) -> Int64 {
        guard atNs != 0, nowNs > atNs else { return creditNs }
        return min(Int64(rule.capNs), creditNs + Int64(nowNs - atNs))
    }

    /// The threshold for a new frame (`inputPending`: it can answer an input).
    func admits(at nowNs: UInt64, inputPending: Bool) -> Bool {
        gapPassed(at: nowNs) && credit(at: nowNs) >= Int64(inputPending ? rule.inputNs : rule.steadyNs)
    }

    private func gapPassed(at nowNs: UInt64) -> Bool {
        atNs == 0 || (nowNs >= atNs && nowNs - atNs >= rule.minGapNs)
    }

    /// When a frame held at `nowNs` may go out.
    func flushAt(_ nowNs: UInt64, inputPending: Bool) -> UInt64 {
        let need = Int64(inputPending ? rule.inputNs : rule.flushNs) - credit(at: nowNs)
        let byCredit = need <= 0 ? nowNs : nowNs + UInt64(need)
        return atNs == 0 ? byCredit : max(byCredit, atNs + rule.minGapNs)
    }

    func flushes(at nowNs: UInt64, inputPending: Bool) -> Bool {
        flushAt(nowNs, inputPending: inputPending) <= nowNs
    }

    mutating func spend(at nowNs: UInt64) {
        creditNs = credit(at: nowNs) - Int64(rule.intervalNs)
        atNs = max(atNs, nowNs)
    }
}

/// Pairs an input with the first frame captured after it (in_cap) and the
/// frame that carries it to the capture handoff (in_handoff): that one, or a
/// newer one that replaced it in the gate. EncoderSubmitMatcher takes it on
/// from there to the encoder (in_enc).
/// Whether an input got a frame is judged by capture time, not by when the
/// frame reached the encoder: a frame captured within `maxWaitNs` answers
/// it even when its callback or a gate hold makes it late, or a newer
/// frame replaces it in the gate.
struct InputFrameMatcher {
    /// An input with no frame captured for this long changed nothing on screen.
    static let maxWaitNs: UInt64 = 500_000_000
    /// With no frame seen yet, the wait ends this long after `maxWaitNs`: a
    /// frame captured in time may still be on its way to the capture callback.
    static let callbackGraceNs: UInt64 = 250_000_000
    /// A frame captured in time that never reaches the encoder (the capture
    /// session ended) ends the wait after this long, uncounted.
    static let answerLimitNs: UInt64 = 2_000_000_000

    /// Stamp of the input waiting for a frame; 0 = none.
    private(set) var pendingNs: UInt64 = 0
    private(set) var lastSeenNs: UInt64 = 0
    /// Capture time of a frame captured within `maxWaitNs` after the waiting
    /// input, seen in a capture callback; 0 = none yet.
    private(set) var capturedNs: UInt64 = 0

    /// A stamp from `InputSignal.Reader`, checked against `nowNs`, the
    /// uptime right after it was read. True when it starts a wait.
    /// A stamp ahead of `nowNs` (no real send can be) or older than
    /// `maxWaitNs` (left over from before this process started) is dropped
    /// without being remembered, so it cannot hide the real stamps after it.
    /// A stamp already seen or older starts nothing; while an input waits, a
    /// newer one does not replace it (the first input counts).
    mutating func noteInput(_ ns: UInt64, nowNs: UInt64) -> Bool {
        guard ns <= nowNs, nowNs - ns < Self.maxWaitNs else { return false }
        guard ns > lastSeenNs else { return false }
        lastSeenNs = ns
        guard pendingNs == 0 else { return false }
        pendingNs = ns
        capturedNs = 0
        return true
    }

    /// A frame captured at `captureNs` can show the waiting input.
    func pending(at captureNs: UInt64) -> Bool {
        pendingNs != 0 && captureNs >= pendingNs
    }

    /// A capture callback (or a held frame) brought a frame captured at
    /// `captureNs`. The first one captured after the waiting input decides:
    /// within `maxWaitNs` of it, the input will be answered whenever that
    /// frame reaches the encoder; later than that, the input got no frame in
    /// time: the wait ends and this returns true (count it in in_noframe).
    mutating func frameCaptured(captureNs: UInt64) -> Bool {
        guard pending(at: captureNs), capturedNs == 0 else { return false }
        if captureNs - pendingNs <= Self.maxWaitNs {
            capturedNs = captureNs
            return false
        }
        pendingNs = 0
        return true
    }

    /// An input and the frame that showed it in time.
    struct Answer: Equatable {
        /// The input's stamp.
        let inputNs: UInt64
        /// Capture time of the first frame captured after it, within
        /// `maxWaitNs` (in_cap ends here).
        let captureNs: UInt64
    }

    /// The frame captured at `captureNs` went to the encoder. When it was
    /// captured after the waiting input and a frame captured in time was
    /// seen (`frameCaptured`), returns the answer and ends the wait; else nil.
    /// The answer's capture time is always that in-time frame's, never the
    /// submitted one's: a frame captured in time may be replaced in the gate
    /// by a newer one (captured past the deadline, say) that then carries the
    /// picture to the encoder; the input still got its frame in time, and
    /// in_cap is that frame's. Callers note every frame with
    /// `frameCaptured` before submitting it, so a late frame with no in-time
    /// one before it has already ended the wait (in_noframe).
    mutating func frameSubmitted(captureNs: UInt64) -> Answer? {
        guard pending(at: captureNs), capturedNs != 0 else { return nil }
        let answer = Answer(inputNs: pendingNs, captureNs: capturedNs)
        pendingNs = 0
        capturedNs = 0
        return answer
    }

    /// Ends a wait that can no longer be answered. True (count it in
    /// in_noframe) when no frame captured after the input has been seen
    /// `maxWaitNs + callbackGraceNs` after it. A wait whose frame was captured
    /// in time is left for that frame, however late it reaches the encoder,
    /// up to `answerLimitNs`.
    mutating func expire(nowNs: UInt64) -> Bool {
        guard pendingNs != 0, nowNs > pendingNs else { return false }
        let age = nowNs - pendingNs
        if capturedNs != 0 {
            if age > Self.answerLimitNs { pendingNs = 0; capturedNs = 0 }
            return false
        }
        guard age > Self.maxWaitNs + Self.callbackGraceNs else { return false }
        pendingNs = 0
        return true
    }
}

/// Takes an input answered at the capture handoff (in_handoff) on to the
/// encoder (in_enc). The frame handed on shows the input, and so does every
/// frame handed on after it: with the `latest` handoff the frame handed on
/// may wait while the encoder is busy and be replaced there by a newer one,
/// which then carries the picture into the encoder. Frames reach the encoder
/// in the order they were handed on (some are replaced, none overtake), so
/// the first frame the encoder takes that was handed on with or after the
/// one for the input answers it.
///
/// Every frame handed on gets the next submit tag, which goes with it
/// through the handoff into the encoder and comes back in the encoder's
/// reports (`EncoderSubmit.tag`): a wait ends on the first frame in with a
/// tag at or past its own. Capture times never pick the frame: without a
/// displayTime a frame's capture time is its callback time, which can be
/// later than the next frame's, and two frames can share one.
///
/// A frame counts from its submit stamp, taken right before the
/// VideoToolbox call, and is settled when the call returns. Accepted: the
/// inputs it shows are in_enc when that stamp is within 2 s of the input,
/// else lost. Refused: they wait on for a later frame. While the call is
/// under way (`.started` reported, no result yet) the poll leaves those
/// inputs alone, however long VideoToolbox takes to return, and a full wait
/// list makes room from the other waits instead.
struct EncoderSubmitMatcher {
    /// At most this many inputs wait for the encoder. To make room the
    /// oldest wait that no call under way answers is dropped (counted lost);
    /// a wait a call under way answers stays for that call's result. The
    /// wait just added is never held (its frame has not gone on yet), so
    /// there is always one to drop and the count never passes this.
    static let limit = 16
    /// An input whose frame goes into the encoder more than this long after
    /// it is lost. The encoder's submit stamp decides, not when its report
    /// is read.
    static let limitNs = InputFrameMatcher.answerLimitNs
    /// The poll ends a wait only this long after `limitNs`: the encoder
    /// reports `.started` a moment after its stamp, so a frame stamped just
    /// within the limit is still judged by that stamp.
    static let reportGraceNs: UInt64 = 250_000_000
    /// At most this many VideoToolbox calls are remembered as under way (an
    /// encoder makes one at a time).
    static let startedLimit = 4

    struct Waiting: Equatable {
        /// The input's stamp.
        let inputNs: UInt64
        /// Capture time of the first frame captured after it (in_cap ends
        /// here).
        let captureNs: UInt64
        /// When the frame for it was handed on (in_handoff ends here).
        let handoffNs: UInt64
        /// Submit tag of that frame.
        let tag: UInt64
    }

    enum Outcome: Equatable {
        /// A frame showing the input went into the encoder at this uptime.
        case submitted(UInt64)
        /// None did within `limitNs` of the input.
        case lost
    }

    struct Settled: Equatable {
        let wait: Waiting
        let outcome: Outcome
    }

    /// In handoff order (by tag).
    private(set) var waiting: [Waiting] = []
    /// Tags of the frames whose VideoToolbox call is under way.
    private(set) var started: [UInt64] = []

    /// The frame with submit tag `tag` (frames handed on get rising tags)
    /// was handed on at `handoffNs`; `answer`: the input it answers, if any.
    /// Called before the frame goes on, so its reports cannot come first.
    /// Returns the waits dropped to make room (lost): the oldest ones no
    /// call under way answers, the one just added if every other is held.
    mutating func handedOn(tag: UInt64, handoffNs: UInt64, answer: InputFrameMatcher.Answer?) -> [Settled] {
        guard let answer else { return [] }
        waiting.append(Waiting(inputNs: answer.inputNs, captureNs: answer.captureNs, handoffNs: handoffNs, tag: tag))
        var over = waiting.count - Self.limit
        guard over > 0 else { return [] }
        // A wait at or below the newest tag under way is that call's: its
        // result (`submitEnded`) settles it, in_enc when stamped in time.
        let underWay = started.max() ?? 0
        var kept: [Waiting] = []
        var dropped: [Settled] = []
        kept.reserveCapacity(Self.limit)
        for w in waiting {
            if over > 0, w.tag > underWay {
                over -= 1
                dropped.append(Settled(wait: w, outcome: .lost))
            } else {
                kept.append(w)
            }
        }
        waiting = kept
        return dropped
    }

    /// The encoder is about to hand the frame tagged `tag` to VideoToolbox:
    /// until the call returns, the poll does not end the waits it answers.
    mutating func submitStarted(tag: UInt64) {
        guard tag != 0, let oldest = waiting.first, oldest.tag <= tag else { return }
        started.append(tag)
        if started.count > Self.startedLimit { started.removeFirst(started.count - Self.startedLimit) }
    }

    /// The VideoToolbox call for the frame tagged `tag`, stamped `submitNs`,
    /// returned. Accepted: ends the waits for inputs handed on with it or
    /// before it, in_enc when `submitNs` is within `limitNs` of the input,
    /// else lost. Refused: they wait on for a later frame. Tag 0 (a frame
    /// not handed on by the probe) answers nothing.
    mutating func submitEnded(tag: UInt64, submitNs: UInt64, accepted: Bool) -> [Settled] {
        guard tag != 0 else { return [] }
        started.removeAll { $0 == tag }
        guard accepted else { return [] }
        var settled: [Settled] = []
        waiting.removeAll { w in
            guard w.tag <= tag else { return false }
            let inTime = submitNs <= w.inputNs || submitNs - w.inputNs <= Self.limitNs
            settled.append(Settled(wait: w, outcome: inTime ? .submitted(submitNs) : .lost))
            return true
        }
        return settled
    }

    /// Ends the waits whose input is more than `limitNs + reportGraceNs` old
    /// at `nowNs` and whose frame (or a newer one) is not in a VideoToolbox
    /// call: none went into the encoder in time. Returns them (lost).
    mutating func expire(nowNs: UInt64) -> [Settled] {
        let limit = Self.limitNs + Self.reportGraceNs
        let underWay = started.max() ?? 0
        var settled: [Settled] = []
        waiting.removeAll { w in
            guard w.tag > underWay, nowNs > w.inputNs, nowNs - w.inputNs > limit else { return false }
            settled.append(Settled(wait: w, outcome: .lost))
            return true
        }
        return settled
    }

    /// The handoff has stopped and its last encode has returned: nothing
    /// more goes into the encoder. Ends every wait (lost).
    mutating func endAll() -> [Settled] {
        let settled = waiting.map { Settled(wait: $0, outcome: .lost) }
        waiting.removeAll()
        started.removeAll()
        return settled
    }
}

/// The video service's probe fields, appended to the `[frame]` stats line.
/// Window histograms restart at every read; the `_all` ones run for the
/// whole process. `input_signal=1`: a control service that stamps input runs.
final class InputProbeStats: @unchecked Sendable {
    let gate: Bool
    private let lock = NSLock()
    private var signal: Bool
    private var capCb = LatencyHistogram()
    private var inCap = LatencyHistogram()
    private var inHandoff = LatencyHistogram()
    private var inEnc = LatencyHistogram()
    private var inCapAll = LatencyHistogram()
    private var inHandoffAll = LatencyHistogram()
    private var inEncAll = LatencyHistogram()
    private var inputs: UInt64 = 0
    private var noFrame: UInt64 = 0
    private var encLost: UInt64 = 0
    private var held: UInt64 = 0
    private var flushed: UInt64 = 0
    private var superseded: UInt64 = 0

    init(gate: Bool, signal: Bool = false) {
        self.gate = gate
        self.signal = signal
    }

    func setSignal(_ on: Bool) { lock.lock(); signal = on; lock.unlock() }
    func noteCallback(ms: Double) { lock.lock(); capCb.add(ms); lock.unlock() }
    func noteInput() { lock.lock(); inputs &+= 1; lock.unlock() }
    func noteNoFrame() { lock.lock(); noFrame &+= 1; lock.unlock() }
    func noteHeld() { lock.lock(); held &+= 1; lock.unlock() }
    func noteFlushed() { lock.lock(); flushed &+= 1; lock.unlock() }
    func noteSuperseded() { lock.lock(); superseded &+= 1; lock.unlock() }

    /// What became of an input's frame after the capture handoff.
    enum EncoderOutcome: Equatable {
        /// It (or a newer frame) went into the encoder this long after the
        /// input.
        case submitted(ms: Double)
        /// None went in within 2 s of the input.
        case lost
        /// The encoder does not report submits: in_enc stays empty.
        case untracked
    }

    /// One input handed on, recorded once its encoder wait has ended:
    /// in_cap, in_handoff and in_enc (or in_enc_lost) in one update, so a
    /// read never puts them in different windows.
    func noteAnswered(captureMS: Double, handoffMS: Double, encoder: EncoderOutcome) {
        lock.lock()
        inCap.add(captureMS); inCapAll.add(captureMS)
        inHandoff.add(handoffMS); inHandoffAll.add(handoffMS)
        switch encoder {
        case .submitted(let ms): inEnc.add(ms); inEncAll.add(ms)
        case .lost: encLost &+= 1
        case .untracked: break
        }
        lock.unlock()
    }

    func fields() -> String {
        lock.lock(); defer { lock.unlock() }
        let head = "input_probe=1 input_capture=\(gate ? 1 : 0) input_signal=\(signal ? 1 : 0)"
            + " inputs=\(inputs) in_noframe=\(noFrame) in_n=\(inCap.samples) in_all_n=\(inCapAll.samples)"
            + " gate_held=\(held) gate_flushed=\(flushed) gate_superseded=\(superseded)"
            + " in_enc_n=\(inEnc.samples) in_enc_all_n=\(inEncAll.samples) in_enc_lost=\(encLost)"
        let line = head + " " + capCb.fields("cap_cb") + " " + inCap.fields("in_cap")
            + " " + inHandoff.fields("in_handoff") + " " + inEnc.fields("in_enc")
            + " " + inCapAll.fields("in_cap_all") + " " + inHandoffAll.fields("in_handoff_all")
            + " " + inEncAll.fields("in_enc_all")
        capCb.reset(); inCap.reset(); inHandoff.reset(); inEnc.reset()
        return line
    }
}

/// Sits between ScreenCaptureHost and the encoder (or the capture handoff)
/// while `--input-probe` or `--input-capture` is on. Records the probe
/// fields and, with a gate rule, holds a frame that comes before the pacer
/// has credit for it. A held frame is handed on once the credit is there
/// unless a newer frame replaces it first, so the last picture on screen is
/// always sent. Every call into `inner.encode` happens under `lock`, so the
/// capture callback and the timers never hand on frames at the same time. A
/// poll timer reads the stamp and ends waits that got no frame even while
/// ScreenCaptureKit delivers nothing (a still screen). The encoder below
/// reports when a frame really goes into VideoToolbox (`setSubmitHandler`):
/// that is `in_enc`. Each frame is handed on with its own submit tag, which
/// the encoder reports back, so the probe knows which frame went in. With
/// the `latest` handoff the reports come from its encode thread, without
/// `lock`; with `queue`, from inside `inner.encode`.
final class InputProbeEncoder: FrameEncoder, @unchecked Sendable {
    private struct Held {
        let buffer: CVPixelBuffer
        let pts: CMTime
        let captureNanos: UInt64
    }

    /// How often the stamp is read when no frame comes.
    static let pollNs: UInt64 = 20_000_000
    /// How often the encoder checks that a control service stamps input.
    static let presenceCheckNs: UInt64 = 1_000_000_000
    /// Not private: the default `schedule` argument uses it.
    static let timerQueue = DispatchQueue(label: "jerislink.input-capture", qos: .userInteractive)

    typealias Schedule = @Sendable (_ deadlineNs: UInt64, _ work: @escaping @Sendable () -> Void) -> Void

    private let inner: any FrameEncoder
    private let stats: InputProbeStats
    private let source: InputStampSource?
    private let gate: Bool
    private let now: @Sendable () -> UInt64
    private let schedule: Schedule
    private let log: (String) -> Void
    private let lock = NSLock()
    private var matcher = InputFrameMatcher()
    /// Inputs handed on, waiting for their frame (or a newer one) to go into
    /// the encoder, and the VideoToolbox calls under way. Its own lock: the
    /// `latest` handoff's encode thread reports submits without `lock` (lock
    /// order: `lock`, then `submitLock`; the stats lock is taken alone).
    private let submitLock = NSLock()
    private var submitMatcher = EncoderSubmitMatcher()
    /// The encoder below reports when a frame goes into VideoToolbox (H.264
    /// and HEVC do, directly or through the `latest` handoff). False: in_enc
    /// stays empty.
    private var tracksSubmit = false
    /// Submit tag of the last frame handed on (under `lock`); the next one
    /// gets the next tag.
    private var lastTag: UInt64 = 0
    private var pacer: CapturePacer?
    private var held: Held?
    private var heldGeneration: UInt64 = 0
    private var finished = false
    /// A control service stamps input; nil before the first check.
    private var stamper: Bool?
    private var nextPresenceNs: UInt64 = 0

    /// `rule` nil: probe only, every frame goes straight to `inner`.
    /// `now`, `schedule`: the monotonic clock and timers (self-tests pass
    /// their own); `log`: the early-release on/off lines.
    init(inner: any FrameEncoder, stats: InputProbeStats, signal: InputStampSource?, rule: CaptureGateRule?,
         now: @escaping @Sendable () -> UInt64 = { DispatchTime.now().uptimeNanoseconds },
         schedule: @escaping Schedule = { deadlineNs, work in
             InputProbeEncoder.timerQueue.asyncAfter(deadline: DispatchTime(uptimeNanoseconds: deadlineNs), execute: work)
         },
         log: @escaping (String) -> Void = { line in print(line); fflush(stdout) }) {
        self.inner = inner
        self.stats = stats
        self.source = signal
        self.gate = rule != nil
        self.pacer = rule.map(CapturePacer.init(rule:))
        self.now = now
        self.schedule = schedule
        self.log = log
        tracksSubmit = inner.setSubmitHandler { [weak self] submit in self?.frameReachedEncoder(submit) }
        lock.lock()
        let nowNs = now()
        let line = pollLocked(nowNs: nowNs)
        lock.unlock()
        if let line { log(line) }
        scheduleTick(after: nowNs)
    }

    /// Early release needs a control service that stamps input.
    private var earlyRelease: Bool { stamper == true }

    func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
        // cap_cb is ScreenCaptureKit's own delay: timed as the callback
        // arrives, before the lock, so time spent waiting for a flush or a
        // timer that holds the lock is not counted in it.
        let callbackNs = now()
        lock.lock()
        let line = encodeLocked(pixelBuffer, presentationTimeStamp, captureNanos, callbackNs: callbackNs)
        lock.unlock()
        if let line { log(line) }
    }

    private func encodeLocked(_ buffer: CVPixelBuffer, _ pts: CMTime, _ captureNanos: UInt64,
                              callbackNs: UInt64) -> String? {
        guard !finished else { return nil }
        stats.noteCallback(ms: CaptureClock.elapsedMS(since: captureNanos, now: callbackNs))
        let line = pollLocked(nowNs: now(), captureNs: captureNanos)
        // The poll reads notifyd and may block: the pacer decides on the time
        // the frame actually goes out, read after it, so a slow read cannot
        // let the next frame out closer than minGapNs or above the rate.
        let sendNs = now()
        guard pacer != nil else {
            submitLocked(buffer, pts, captureNanos, nowNs: sendNs)
            return line
        }
        if pacer!.admits(at: sendNs, inputPending: earlyRelease && matcher.pending(at: captureNanos)) {
            if held != nil { held = nil; stats.noteSuperseded() }
            heldGeneration &+= 1
            pacer!.spend(at: sendNs)
            submitLocked(buffer, pts, captureNanos, nowNs: sendNs)
            return line
        }
        if held != nil { stats.noteSuperseded() }
        held = Held(buffer: buffer, pts: pts, captureNanos: captureNanos)
        heldGeneration &+= 1
        stats.noteHeld()
        scheduleFlushLocked(nowNs: sendNs)
        return line
    }

    /// Reads the newest stamp (checked against the clock right after the
    /// read), ends a wait that can no longer be answered, and once a second
    /// checks that a control service stamps input. Runs on every frame
    /// (`captureNs`: that frame's capture time) and on the poll timer.
    /// Returns a line to log when early release turns on or off.
    private func pollLocked(nowNs: UInt64, captureNs: UInt64? = nil) -> String? {
        var line: String?
        if let source, nowNs >= nextPresenceNs {
            nextPresenceNs = nowNs &+ Self.presenceCheckNs
            let running = source.stamperRunning()
            if running != stamper {
                stamper = running
                stats.setSignal(running)
                line = presenceLine(running)
            }
        }
        // This frame was captured: an input it can answer gets no in_noframe
        // however late the frame reaches the encoder.
        if let captureNs { noteCapturedLocked(captureNs) }
        if matcher.expire(nowNs: nowNs) { stats.noteNoFrame() }
        if tracksSubmit { expireSubmitsLocked(nowNs: nowNs) }
        if let stamp = source?.latest() {
            let readNs = now()
            if matcher.noteInput(stamp, nowNs: readNs) {
                stats.noteInput()
                // Frames already captured after this input answer it.
                if let frame = held { noteCapturedLocked(frame.captureNanos) }
                if let captureNs { noteCapturedLocked(captureNs) }
                // A held frame captured after this input now answers it: it
                // may go out at the input threshold instead of the full one.
                if let frame = held, earlyRelease, matcher.pending(at: frame.captureNanos) {
                    scheduleFlushLocked(nowNs: readNs)
                }
            }
        }
        return line
    }

    private func noteCapturedLocked(_ captureNs: UInt64) {
        if matcher.frameCaptured(captureNs: captureNs) { stats.noteNoFrame() }
    }

    private func presenceLine(_ running: Bool) -> String {
        switch (gate, running) {
        case (true, true):
            return "Input capture: early release on (the control service stamps input)"
        case (true, false):
            return "Input capture: early release off (no control service stamps input;"
                + " run it with --input-capture on or --input-probe on); frames keep the steady rate"
        case (false, true):
            return "Input probe: the control service stamps input"
        case (false, false):
            return "Input probe: no control service stamps input (inputs and in_cap stay empty;"
                + " run it with --input-probe on)"
        }
    }

    private func scheduleFlushLocked(nowNs: UInt64) {
        guard let pacer, let frame = held else { return }
        let deadline = pacer.flushAt(nowNs, inputPending: earlyRelease && matcher.pending(at: frame.captureNanos))
        let generation = heldGeneration
        schedule(max(deadline, nowNs &+ 1)) { [weak self] in self?.flush(generation: generation) }
    }

    /// The pacer had credit for the held frame and no newer frame replaced it.
    private func flush(generation: UInt64) {
        lock.lock(); defer { lock.unlock() }
        guard !finished, generation == heldGeneration, let frame = held, pacer != nil else { return }
        let nowNs = now()
        guard pacer!.flushes(at: nowNs, inputPending: earlyRelease && matcher.pending(at: frame.captureNanos)) else {
            scheduleFlushLocked(nowNs: nowNs)
            return
        }
        held = nil
        pacer!.spend(at: nowNs)
        stats.noteFlushed()
        submitLocked(frame.buffer, frame.pts, frame.captureNanos, nowNs: nowNs)
    }

    private func scheduleTick(after nowNs: UInt64) {
        schedule(nowNs &+ Self.pollNs) { [weak self] in self?.tick() }
    }

    private func tick() {
        lock.lock()
        guard !finished else { lock.unlock(); return }
        let nowNs = now()
        let line = pollLocked(nowNs: nowNs)
        lock.unlock()
        if let line { log(line) }
        scheduleTick(after: nowNs)
    }

    private func submitLocked(_ buffer: CVPixelBuffer, _ pts: CMTime, _ captureNanos: UInt64, nowNs: UInt64) {
        // Every frame is noted before it goes out (a no-op when it already
        // was): a late first frame ends the wait here as in_noframe instead
        // of answering it.
        noteCapturedLocked(captureNanos)
        let answer = matcher.frameSubmitted(captureNs: captureNanos)
        guard tracksSubmit else {
            if let answer {
                stats.noteAnswered(captureMS: Double(answer.captureNs - answer.inputNs) / 1_000_000.0,
                                   handoffMS: CaptureClock.elapsedMS(since: answer.inputNs, now: nowNs),
                                   encoder: .untracked)
            }
            inner.encode(pixelBuffer: buffer, presentationTimeStamp: pts, captureNanos: captureNanos)
            return
        }
        // Every frame handed on gets the next tag and goes on with it; the
        // wait it answers is noted before it goes on, so the encoder cannot
        // report it first.
        lastTag &+= 1
        let tag = lastTag
        submitLock.lock()
        let dropped = submitMatcher.handedOn(tag: tag, handoffNs: nowNs, answer: answer)
        submitLock.unlock()
        settle(dropped)
        inner.encode(pixelBuffer: buffer, presentationTimeStamp: pts, captureNanos: captureNanos, submitTag: tag)
    }

    /// The encoder's report on a frame going into VideoToolbox (its own
    /// stamp, right before the call; the tag it was handed on with). Runs on
    /// the thread that submits it: the `latest` handoff's encode thread
    /// (without `lock`), or inside `inner.encode` (under `lock`) with
    /// `queue`.
    private func frameReachedEncoder(_ submit: EncoderSubmit) {
        submitLock.lock()
        var settled: [EncoderSubmitMatcher.Settled] = []
        switch submit.stage {
        case .started:
            submitMatcher.submitStarted(tag: submit.tag)
        case .accepted, .refused:
            settled = submitMatcher.submitEnded(tag: submit.tag, submitNs: submit.submitNanos,
                                                accepted: submit.stage == .accepted)
        }
        submitLock.unlock()
        settle(settled)
    }

    private func expireSubmitsLocked(nowNs: UInt64) {
        submitLock.lock()
        let lost = submitMatcher.expire(nowNs: nowNs)
        submitLock.unlock()
        settle(lost)
    }

    /// Records each ended wait: one stats update per input, with all its
    /// fields. Called without `submitLock`.
    private func settle(_ settled: [EncoderSubmitMatcher.Settled]) {
        for s in settled {
            let w = s.wait
            let encoder: InputProbeStats.EncoderOutcome
            switch s.outcome {
            case .submitted(let ns): encoder = .submitted(ms: CaptureClock.elapsedMS(since: w.inputNs, now: ns))
            case .lost: encoder = .lost
            }
            stats.noteAnswered(captureMS: Double(w.captureNs - w.inputNs) / 1_000_000.0,
                               handoffMS: CaptureClock.elapsedMS(since: w.inputNs, now: w.handoffNs),
                               encoder: encoder)
        }
    }

    func requestKeyframe() { inner.requestKeyframe() }

    func finish() {
        lock.lock()
        finished = true
        held = nil
        heldGeneration &+= 1
        lock.unlock()
        inner.finish()
        // The handoff has stopped (a parked frame was dropped) and its last
        // encode has returned: an input still waiting never got a frame into
        // the encoder.
        submitLock.lock()
        let left = submitMatcher.endAll()
        submitLock.unlock()
        settle(left)
    }

    func statsLine() -> String { inner.statsLine() }

    func setRateTarget(bitrateBps: Int, idrCapFrames: Int) {
        inner.setRateTarget(bitrateBps: bitrateBps, idrCapFrames: idrCapFrames)
    }

    func noteAbrChange(_ change: AbrChange) { inner.noteAbrChange(change) }

    func setFrameDoneHandler(_ handler: @escaping @Sendable (EncoderFrameDone) -> Void) -> Bool {
        inner.setFrameDoneHandler(handler)
    }
}
