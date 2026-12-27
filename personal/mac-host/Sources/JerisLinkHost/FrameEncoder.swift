import CoreMedia
import Darwin
import CoreVideo
import Foundation
import VideoToolbox

enum VideoCodec: String {
    case h264
    case hevc
}

protocol FrameEncoder: AnyObject {
    /// captureNanos: when the frame was captured, in DispatchTime uptime nanoseconds (0 = unknown).
    func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64)
    /// The same, with `submitTag` naming this hand-on: the submit handler
    /// reports it back with the frame (`EncoderSubmit.tag`), so a listener
    /// knows which frame went in without relying on capture times. 0: none.
    /// An encoder that reports no submits ignores it (the default calls
    /// `encode` without it); one that passes frames on passes the tag along
    /// with the frame.
    func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64, submitTag: UInt64)
    func requestKeyframe()
    func finish()
    func statsLine() -> String
    /// ABR: new average bitrate, applied on the encode thread before the next
    /// frame. idrCapFrames > 0 also sets DataRateLimits so one frame (an IDR)
    /// is at most that many times the average frame size.
    func setRateTarget(bitrateBps: Int, idrCapFrames: Int)
    /// Counts an ABR change for the stats line (no log line per change).
    func noteAbrChange(_ change: AbrChange)
    /// Called once for every frame that leaves the encoder, on the encoder's
    /// thread (or inside `encode` when VideoToolbox refuses the frame), with
    /// the frame's capture time and whether it was sent. Set it before the
    /// first encode. Returns false when the encoder cannot report this (then
    /// nothing is called).
    func setFrameDoneHandler(_ handler: @escaping @Sendable (EncoderFrameDone) -> Void) -> Bool
    /// Called twice for each frame that reaches the VideoToolbox call, on
    /// the thread that submits it (inside `encode`; with the `latest`
    /// capture handoff that is its encode thread): `.started` right before
    /// `VTCompressionSessionEncodeFrame`, then `.accepted` or `.refused` once
    /// it returns. Both carry the same `submitNanos`, the uptime the frame
    /// went in: stamped after the encoder's own setup (a pending ABR change,
    /// the frame context), right before the call; `cap_enc` starts from the
    /// same stamp. A frame that the `latest` handoff replaces before it
    /// reaches the encoder is never reported. Set it before the first
    /// encode. Returns false when the encoder cannot report this (then
    /// nothing is called).
    func setSubmitHandler(_ handler: @escaping @Sendable (EncoderSubmit) -> Void) -> Bool
}

/// A frame going into VideoToolbox (FrameEncoder.setSubmitHandler).
struct EncoderSubmit: Sendable, Equatable {
    enum Stage: Sendable, Equatable {
        /// The VideoToolbox call is about to start.
        case started
        /// It returned noErr: VideoToolbox took the frame.
        case accepted
        /// It returned an error: the frame did not go in.
        case refused
    }

    let stage: Stage
    /// The `submitTag` passed to `encode` with this frame (0: none).
    let tag: UInt64
    /// The `captureNanos` passed to `encode` with this frame.
    let captureNanos: UInt64
    /// When the frame went in (the same in every stage).
    let submitNanos: UInt64
}

/// One frame leaving the encoder (FrameEncoder.setFrameDoneHandler).
struct EncoderFrameDone: Sendable {
    /// The `captureNanos` passed to `encode` for this frame. It names the
    /// frame, so a listener pairs each report with its own frame even when a
    /// later frame fails inside `encode` before an earlier one comes out of
    /// VideoToolbox. 0 when the encoder lost the frame's context.
    let captureNanos: UInt64
    /// true when the frame was sent, false when it was dropped or failed.
    let delivered: Bool
}

extension FrameEncoder {
    func requestKeyframe() {}
    func setRateTarget(bitrateBps: Int, idrCapFrames: Int) {}
    func noteAbrChange(_ change: AbrChange) {}
    func setFrameDoneHandler(_ handler: @escaping @Sendable (EncoderFrameDone) -> Void) -> Bool { false }
    func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64, submitTag: UInt64) {
        encode(pixelBuffer: pixelBuffer, presentationTimeStamp: presentationTimeStamp, captureNanos: captureNanos)
    }
    func setSubmitHandler(_ handler: @escaping @Sendable (EncoderSubmit) -> Void) -> Bool { false }
}

/// Pending ABR rate change for a VT session (set from any thread, applied on
/// the encode thread). A failed VTSessionSetProperty is logged and counted,
/// never fatal: the stream keeps the previous rate.
final class EncoderRateTarget: @unchecked Sendable {
    private let lock = NSLock()
    private var pending: (bps: Int, cap: Int)?
    private var applied: UInt64 = 0
    private var errors: UInt64 = 0
    private var currentBps = 0
    private var abrUp: UInt64 = 0
    private var abrDown: UInt64 = 0
    private var abrReasons: [String: UInt64] = [:]

    func noteAbr(_ change: AbrChange) {
        lock.lock(); defer { lock.unlock() }
        if change.toKbps < change.fromKbps { abrDown &+= 1 } else { abrUp &+= 1 }
        abrReasons[change.reason, default: 0] &+= 1
    }

    func request(bitrateBps: Int, idrCapFrames: Int) {
        lock.lock(); pending = (bitrateBps, idrCapFrames); lock.unlock()
    }

    func applyPending(to session: VTCompressionSession, fps: Int32) {
        lock.lock()
        let p = pending
        pending = nil
        lock.unlock()
        guard let p else { return }
        let rateStatus = VTSessionSetProperty(session, key: kVTCompressionPropertyKey_AverageBitRate,
                                              value: p.bps as CFNumber)
        var limitStatus: OSStatus = noErr
        var capBytes = 0
        if p.cap > 0 {
            let frameSeconds = 1.0 / Double(max(1, fps))
            capBytes = max(1, p.bps / 8 / Int(max(1, fps))) * p.cap
            let limits = [NSNumber(value: capBytes), NSNumber(value: frameSeconds)] as CFArray
            limitStatus = VTSessionSetProperty(session, key: kVTCompressionPropertyKey_DataRateLimits, value: limits)
        }
        let ok = rateStatus == noErr && limitStatus == noErr
        lock.lock()
        if ok { applied &+= 1; currentBps = p.bps } else { errors &+= 1 }
        lock.unlock()
        // Applied changes go to the stats line; only a failure gets a line.
        if !ok {
            print("encoder.rate_failed bitrate=\(p.bps) frame_cap_bytes=\(capBytes) status=\(rateStatus) limit_status=\(limitStatus)")
            fflush(stdout)
        }
    }

    var statsFields: String {
        lock.lock(); defer { lock.unlock() }
        let reasons = abrReasons.keys.sorted().map { "\($0):\(abrReasons[$0]!)" }.joined(separator: ",")
        return "rate_set=\(applied) rate_set_errors=\(errors) rate_kbps=\(currentBps / 1000) abr_up=\(abrUp) abr_down=\(abrDown) abr_reasons=\(reasons.isEmpty ? "-" : reasons)"
    }
}

/// Capture-to-encoded latency in 0.1 ms buckets up to 200 ms (one overflow
/// bucket above). Fixed memory, so it can run for a whole session; the
/// percentile is the upper edge of the bucket that holds the rank.
struct LatencyHistogram {
    static let bucketMS = 0.1
    static let bucketCount = 2000
    private(set) var counts = [UInt32](repeating: 0, count: LatencyHistogram.bucketCount + 1)
    private(set) var samples: UInt64 = 0
    private(set) var maxMS: Double = 0

    mutating func add(_ ms: Double) {
        let v = ms.isFinite ? max(0, ms) : 0
        let i = min(Int(v / Self.bucketMS), Self.bucketCount)
        counts[i] &+= 1
        samples &+= 1
        maxMS = max(maxMS, v)
    }

    func percentile(_ p: Double) -> Double {
        guard samples > 0 else { return 0 }
        let rank = max(1, UInt64((p * Double(samples)).rounded(.up)))
        var seen: UInt64 = 0
        for (i, c) in counts.enumerated() {
            seen += UInt64(c)
            if seen >= rank {
                return i == Self.bucketCount ? maxMS : min(maxMS, Double(i + 1) * Self.bucketMS)
            }
        }
        return maxMS
    }

    mutating func reset() { self = LatencyHistogram() }

    func fields(_ name: String) -> String {
        let f = { (v: Double) in String(format: "%.1fms", v) }
        return "\(name)_p50=\(f(percentile(0.50))) \(name)_p95=\(f(percentile(0.95))) \(name)_max=\(f(maxMS))"
    }
}

/// SCStreamFrameInfo.displayTime is mach_absolute_time ticks; DispatchTime
/// uptimeNanoseconds is the same clock in nanoseconds.
enum CaptureClock {
    private static let timebase: mach_timebase_info_data_t = {
        var info = mach_timebase_info_data_t()
        mach_timebase_info(&info)
        return info
    }()

    static func nanos(fromMachTicks ticks: UInt64) -> UInt64 {
        let tb = timebase
        guard tb.denom != 0 else { return ticks }
        return UInt64((Double(ticks) * Double(tb.numer) / Double(tb.denom)).rounded())
    }

    /// Milliseconds from capture to `now`; 0 when the capture time is missing
    /// or later than `now`.
    static func elapsedMS(since captureNanos: UInt64, now: UInt64) -> Double {
        guard captureNanos > 0, now > captureNanos else { return 0 }
        return Double(now - captureNanos) / 1_000_000.0
    }
}

/// Wire frame ids (the MR02 frame id), numbered when a frame comes out of the
/// encoder. They used to be taken when a picture went into VideoToolbox, so a
/// frame that rate control dropped (.frameDropped) left a hole in the ids.
/// The viewer reads a hole as a lost frame: it NACKs the whole frame, the
/// host has nothing to resend (nack_miss) and asks for a keyframe, and the
/// viewer's hold runs out first, so it resets and waits for that keyframe.
/// At the bitrate floor with a 4K picture rate control dropped most frames,
/// every keyframe was followed by such a hole, and only keyframes reached
/// the screen. Only frames that are sent get an id, so a dropped frame
/// leaves no hole. Not thread safe: the encoder holds its stats lock.
struct WireFrameNumbering {
    private(set) var lastID: UInt64
    /// Frames rate control dropped, and of those, frames that carried a
    /// forced keyframe request.
    private(set) var dropped: UInt64 = 0
    private(set) var droppedForcedKeyframes: UInt64 = 0

    /// `last`: the first frame gets the id after it.
    init(after last: UInt64 = 0) { lastID = last }

    /// The id of a frame that is about to be sent.
    mutating func next() -> UInt64 {
        lastID &+= 1
        return lastID
    }

    mutating func noteDropped(forcedKeyframe: Bool) {
        dropped &+= 1
        if forcedKeyframe { droppedForcedKeyframes &+= 1 }
    }

    /// Stats fields: wire = last id sent, vt_dropped, kf_dropped.
    var fields: String {
        "wire=\(lastID) vt_dropped=\(dropped) kf_dropped=\(droppedForcedKeyframes)"
    }
}

/// What VideoToolbox did with PrioritizeEncodingSpeedOverQuality on one
/// compression session. Not every encoder takes the key: the low-latency
/// encoder (EnableLowLatencyRateControl) refuses it with
/// kVTPropertyNotSupportedErr (-12900), so asking is no proof it applies.
enum SpeedPriority: Equatable, CustomStringConvertible {
    /// Not asked for.
    case notRequested
    /// Asked for, and VideoToolbox took it.
    case applied
    /// Asked for, and VideoToolbox refused it with this status.
    case refused(OSStatus)

    /// From the VTSessionSetProperty status of the request.
    init(setStatus: OSStatus) {
        self = setStatus == noErr ? .applied : .refused(setStatus)
    }

    var description: String {
        switch self {
        case .notRequested: return "not-requested"
        case .applied: return "applied"
        case .refused(let status): return "refused(status=\(status))"
        }
    }
}

/// Read-only facts VideoToolbox gives about a compression session.
enum EncoderSessionInfo {
    /// kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder; nil
    /// when the encoder does not answer (the low-latency encoder does not
    /// support the key).
    static func usingHardware(_ session: VTCompressionSession) -> Bool? {
        var value: CFTypeRef?
        let status = VTSessionCopyProperty(session,
                                           key: kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                           allocator: kCFAllocatorDefault, valueOut: &value)
        guard status == noErr, let flag = value as? Bool else { return nil }
        return flag
    }

    /// kVTCompressionPropertyKey_EncoderID, the encoder VideoToolbox picked
    /// (as listed by VTCopyVideoEncoderList); nil when it does not say.
    static func encoderID(_ session: VTCompressionSession) -> String? {
        var value: CFTypeRef?
        let status = VTSessionCopyProperty(session, key: kVTCompressionPropertyKey_EncoderID,
                                           allocator: kCFAllocatorDefault, valueOut: &value)
        guard status == noErr, let id = value as? String, !id.isEmpty else { return nil }
        return id
    }
}
