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
/// captured frame. Both processes read the same clock (mach absolute time),
/// so the video service can log, per 10 s window and for the whole session:
/// - `cap_cb`: ScreenCaptureKit displayTime to the capture callback (every frame).
/// - `in_cap`: input sent to the helper, to the displayTime of the first frame
///   handed to the encoder after it (helper post, app redraw, compositing and
///   capture cadence together).
/// - `in_sub`: input sent, to that frame handed to the encoder (`in_cap` plus
///   the callback delay and any hold in the capture gate).
/// The encoder and sender fields already on the same line (`cap_enc`,
/// `callback`, `udp_send`, pacing) cover the rest of the host path. The
/// control service logs how long each MRI1 send to the helper took.
///
/// `--input-capture on` or JERISLINK_INPUT_CAPTURE=on (video service):
/// ScreenCaptureKit may deliver up to twice the stream rate;
/// `CaptureGateRule` keeps the steady rate at fps and lets the first frame
/// after an input through early instead of at the next capture slot. It only
/// gains when the display refreshes faster than the stream rate.
///
/// Mouse moves never stamp the state: they reach the video service directly
/// and would keep the gate open; only keys, buttons and scrolls do. Any local
/// process can post the name. The worst it can do is let one frame through
/// early or skew the probe numbers, so the state carries no trust.
/// The other way round, while the probe is on any local process can register
/// for the name and learn when keys, clicks and scrolls happen (not which
/// ones): turn it on for measurement runs only.
enum InputSignal {
    static let name = "com.jerislink.host.input-probe"

    /// Control service side: times every MRI1 send and stamps input times.
    final class Poster: @unchecked Sendable {
        private let token: Int32?
        private let name: String
        private let minGapNs: UInt64
        private let log: (String) -> Void
        private let lock = NSLock()
        private var lastPostNs: UInt64 = 0
        private var posts: UInt64 = 0
        private var events: UInt64 = 0
        private var deliverWindow = LatencyHistogram()
        private var ticker = StatsTicker()

        /// Stamps at most once per `minGapNs`, so a burst of events costs a
        /// few notifyd calls, not one per event.
        /// `name`: the notify name (self-tests use their own).
        init(name: String = InputSignal.name, minGapNs: UInt64 = 2_000_000,
             log: @escaping (String) -> Void = { line in print(line); fflush(stdout) }) {
            var t: Int32 = 0
            token = notify_register_check(name, &t) == 0 ? t : nil
            self.name = name
            self.minGapNs = minGapNs
            self.log = log
            log("input.probe control=on signal=\(token != nil ? "notify" : "unavailable")")
        }

        deinit { if let token { _ = notify_cancel(token) } }

        var available: Bool { token != nil }

        /// One event reached the helper: `startNs` when the send was asked
        /// for, `endNs` when send() returned. `signal`: a key, button or scroll.
        func delivered(startNs: UInt64, endNs: UInt64, signal: Bool) {
            lock.lock()
            events &+= 1
            deliverWindow.add(endNs > startNs ? Double(endNs - startNs) / 1_000_000.0 : 0)
            if signal, let token, endNs &- lastPostNs >= minGapNs {
                lastPostNs = endNs
                posts &+= 1
                _ = notify_set_state(token, endNs)
                _ = notify_post(name)
            }
            var line: String?
            if ticker.due(nowNs: endNs) {
                line = "input.probe mri1_events=\(events) signal_posts=\(posts) " + deliverWindow.fields("mri1_send")
                deliverWindow.reset()
            }
            lock.unlock()
            if let line { log(line) }
        }

        /// Self-test only.
        var postCount: UInt64 {
            lock.lock(); defer { lock.unlock() }
            return posts
        }
    }

    /// Video service side: the newest stamped input time.
    final class Reader: @unchecked Sendable {
        private let token: Int32?

        init(name: String = InputSignal.name) {
            var t: Int32 = 0
            token = notify_register_check(name, &t) == 0 ? t : nil
        }

        deinit { if let token { _ = notify_cancel(token) } }

        var available: Bool { token != nil }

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
    }
}

/// When `--input-capture on` hands a frame to the encoder.
struct CaptureGateRule {
    let intervalNs: UInt64

    init(fps: Int32) {
        intervalNs = 1_000_000_000 / UInt64(max(1, fps))
    }

    /// A frame this long after the last one passes. The 0.85 margin keeps
    /// capture jitter from dropping a frame at the stream rate.
    var steadyNs: UInt64 { intervalNs * 85 / 100 }
    /// With an input waiting, a frame this long after the last one passes,
    /// so the rate stays under about twice fps while input keeps coming.
    var inputNs: UInt64 { intervalNs * 45 / 100 }

    func admits(gapNs: UInt64, inputPending: Bool) -> Bool {
        gapNs >= steadyNs || (inputPending && gapNs >= inputNs)
    }
}

/// Pairs an input with the first frame handed to the encoder after it.
struct InputFrameMatcher {
    /// An input with no frame for this long changed nothing on screen.
    static let maxWaitNs: UInt64 = 500_000_000

    /// Stamp of the input waiting for a frame; 0 = none.
    private(set) var pendingNs: UInt64 = 0
    private var lastSeenNs: UInt64 = 0

    /// A stamp from `InputSignal.Reader`. True when it starts a wait. A stamp
    /// already seen, an older one, or one from before `maxWaitNs` (left over
    /// from before this process started) starts nothing; while an input
    /// waits, a newer one does not replace it (the first input counts).
    mutating func noteInput(_ ns: UInt64, nowNs: UInt64) -> Bool {
        guard ns > lastSeenNs else { return false }
        lastSeenNs = ns
        guard nowNs <= ns || nowNs - ns < Self.maxWaitNs else { return false }
        guard pendingNs == 0 else { return false }
        pendingNs = ns
        return true
    }

    /// A frame captured at `captureNs` can show the waiting input.
    func pending(at captureNs: UInt64) -> Bool {
        pendingNs != 0 && captureNs >= pendingNs
    }

    /// The frame captured at `captureNs` went to the encoder: returns the
    /// stamp of the input it answers and ends the wait, or nil.
    mutating func frameSubmitted(captureNs: UInt64) -> UInt64? {
        guard pending(at: captureNs) else { return nil }
        let ns = pendingNs
        pendingNs = 0
        return ns
    }

    /// True (and the wait ends) when the waiting input is older than `maxWaitNs`.
    mutating func expire(nowNs: UInt64) -> Bool {
        guard pendingNs != 0, nowNs > pendingNs, nowNs - pendingNs > Self.maxWaitNs else { return false }
        pendingNs = 0
        return true
    }
}

/// The video service's probe fields, appended to the `[frame]` stats line.
/// Window histograms restart at every read; the `_all` ones run for the
/// whole process.
final class InputProbeStats: @unchecked Sendable {
    let gate: Bool
    let signal: Bool
    private let lock = NSLock()
    private var capCb = LatencyHistogram()
    private var inCap = LatencyHistogram()
    private var inSub = LatencyHistogram()
    private var inCapAll = LatencyHistogram()
    private var inSubAll = LatencyHistogram()
    private var inputs: UInt64 = 0
    private var noFrame: UInt64 = 0
    private var held: UInt64 = 0
    private var flushed: UInt64 = 0
    private var superseded: UInt64 = 0

    init(gate: Bool, signal: Bool) {
        self.gate = gate
        self.signal = signal
    }

    func noteCallback(ms: Double) { lock.lock(); capCb.add(ms); lock.unlock() }
    func noteInput() { lock.lock(); inputs &+= 1; lock.unlock() }
    func noteNoFrame() { lock.lock(); noFrame &+= 1; lock.unlock() }
    func noteHeld() { lock.lock(); held &+= 1; lock.unlock() }
    func noteFlushed() { lock.lock(); flushed &+= 1; lock.unlock() }
    func noteSuperseded() { lock.lock(); superseded &+= 1; lock.unlock() }

    func noteAnswered(captureMS: Double, submitMS: Double) {
        lock.lock()
        inCap.add(captureMS); inCapAll.add(captureMS)
        inSub.add(submitMS); inSubAll.add(submitMS)
        lock.unlock()
    }

    func fields() -> String {
        lock.lock(); defer { lock.unlock() }
        let head = "input_probe=1 input_capture=\(gate ? 1 : 0) input_signal=\(signal ? 1 : 0)"
            + " inputs=\(inputs) in_noframe=\(noFrame) in_n=\(inCap.samples) in_all_n=\(inCapAll.samples)"
            + " gate_held=\(held) gate_flushed=\(flushed) gate_superseded=\(superseded)"
        let line = head + " " + capCb.fields("cap_cb") + " " + inCap.fields("in_cap") + " " + inSub.fields("in_sub")
            + " " + inCapAll.fields("in_cap_all") + " " + inSubAll.fields("in_sub_all")
        capCb.reset(); inCap.reset(); inSub.reset()
        return line
    }
}

/// Sits between ScreenCaptureHost and the encoder (or the capture handoff)
/// while `--input-probe` or `--input-capture` is on. Records the probe
/// fields and, with a gate rule, holds frames that come before the next
/// capture slot. A held frame goes to the encoder at that slot unless a newer
/// frame replaces it first, so the last picture on screen is always sent.
/// Every call into `inner.encode` happens under `lock`, so the capture
/// callback and the slot timer never encode at the same time.
final class InputProbeEncoder: FrameEncoder, @unchecked Sendable {
    private struct Held {
        let buffer: CVPixelBuffer
        let pts: CMTime
        let captureNanos: UInt64
    }

    private let inner: any FrameEncoder
    private let stats: InputProbeStats
    /// The newest input stamp, or nil (InputSignal.Reader.latest in the host).
    private let signal: (@Sendable () -> UInt64?)?
    private let rule: CaptureGateRule?
    private let timerQueue = DispatchQueue(label: "jerislink.input-capture", qos: .userInteractive)
    private let lock = NSLock()
    private var matcher = InputFrameMatcher()
    private var lastSlotNs: UInt64 = 0
    private var held: Held?
    private var heldGeneration: UInt64 = 0
    private var finished = false

    /// `rule` nil: probe only, every frame goes straight to `inner`.
    init(inner: any FrameEncoder, stats: InputProbeStats, signal: (@Sendable () -> UInt64?)?, rule: CaptureGateRule?) {
        self.inner = inner
        self.stats = stats
        self.signal = signal
        self.rule = rule
    }

    func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
        let nowNs = DispatchTime.now().uptimeNanoseconds
        lock.lock(); defer { lock.unlock() }
        guard !finished else { return }
        stats.noteCallback(ms: CaptureClock.elapsedMS(since: captureNanos, now: nowNs))
        if matcher.expire(nowNs: nowNs) { stats.noteNoFrame() }
        if let stamp = signal?(), matcher.noteInput(stamp, nowNs: nowNs) { stats.noteInput() }

        guard let rule else {
            submitLocked(pixelBuffer, presentationTimeStamp, captureNanos, nowNs: nowNs)
            return
        }
        let gap = lastSlotNs == 0 ? UInt64.max : (captureNanos > lastSlotNs ? captureNanos - lastSlotNs : 0)
        if rule.admits(gapNs: gap, inputPending: matcher.pending(at: captureNanos)) {
            if held != nil { held = nil; stats.noteSuperseded() }
            heldGeneration &+= 1
            lastSlotNs = captureNanos
            submitLocked(pixelBuffer, presentationTimeStamp, captureNanos, nowNs: nowNs)
            return
        }
        if held != nil { stats.noteSuperseded() }
        held = Held(buffer: pixelBuffer, pts: presentationTimeStamp, captureNanos: captureNanos)
        heldGeneration &+= 1
        stats.noteHeld()
        let generation = heldGeneration
        let slot = lastSlotNs &+ rule.intervalNs
        timerQueue.asyncAfter(deadline: DispatchTime(uptimeNanoseconds: max(slot, nowNs &+ 1))) { [self] in
            flush(generation: generation, slotNs: slot)
        }
    }

    /// The capture slot came and no newer frame replaced the held one.
    private func flush(generation: UInt64, slotNs: UInt64) {
        lock.lock(); defer { lock.unlock() }
        guard !finished, generation == heldGeneration, let frame = held else { return }
        held = nil
        lastSlotNs = slotNs
        stats.noteFlushed()
        submitLocked(frame.buffer, frame.pts, frame.captureNanos, nowNs: DispatchTime.now().uptimeNanoseconds)
    }

    private func submitLocked(_ buffer: CVPixelBuffer, _ pts: CMTime, _ captureNanos: UInt64, nowNs: UInt64) {
        if let input = matcher.frameSubmitted(captureNs: captureNanos) {
            stats.noteAnswered(captureMS: Double(captureNanos - input) / 1_000_000.0,
                               submitMS: CaptureClock.elapsedMS(since: input, now: nowNs))
        }
        inner.encode(pixelBuffer: buffer, presentationTimeStamp: pts, captureNanos: captureNanos)
    }

    func requestKeyframe() { inner.requestKeyframe() }

    func finish() {
        lock.lock()
        finished = true
        held = nil
        heldGeneration &+= 1
        lock.unlock()
        inner.finish()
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
