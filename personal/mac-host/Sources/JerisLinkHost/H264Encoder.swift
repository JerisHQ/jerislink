import Foundation
import CoreMedia
import CoreVideo
import VideoToolbox
import Darwin

private final class FrameContext {
    let frameID: UInt64
    let captureNanos: UInt64
    let submitNanos: UInt64
    let forcedKeyframeRequested: Bool

    init(frameID: UInt64, captureNanos: UInt64, submitNanos: UInt64, forcedKeyframeRequested: Bool) {
        self.frameID = frameID
        self.captureNanos = captureNanos
        self.submitNanos = submitNanos
        self.forcedKeyframeRequested = forcedKeyframeRequested
    }
}

final class H264Encoder: FrameEncoder {
    private var session: VTCompressionSession?
    private let writer: H264AnnexBWriter
    private let fps: Int32
    private let rateTarget = EncoderRateTarget()
    private let udpSender: UDPFrameSender?
    // Pictures handed to VideoToolbox (the stats line prefix). The id on the
    // wire comes from wireNumbering, when a frame is sent.
    private var frameID: UInt64 = 0
    private var wireNumbering: WireFrameNumbering
    private var encodeErrors: UInt64 = 0
    private var encodedFrames: UInt64 = 0
    // Capture (SCStreamFrameInfo.displayTime) -> encoded frame out of VT:
    // window since the previous stats line, and the whole session.
    private var captureEncodeWindow = LatencyHistogram()
    private var captureEncodeSession = LatencyHistogram()
    private var callbackLatencySumMS: Double = 0
    private var callbackLatencyMaxMS: Double = 0
    private var prepLatencySumMS: Double = 0
    private var sendLatencySumMS: Double = 0
    private var sendLatencyMaxMS: Double = 0
    private var totalLatencySumMS: Double = 0
    private var totalLatencyMaxMS: Double = 0
    private let statsLock = NSLock()
    private let keyframeRequestLock = NSLock()
    private var forceKeyframePending = false
    private var forceKeyframeRequests: UInt64 = 0
    private var forceKeyframesEmitted: UInt64 = 0
    private var forceKeyframesMissed: UInt64 = 0
    private var statsTicker = StatsTicker()
    private let formatLog: EncodedFormatLog
    /// Per-frame slice/NAL lines; nil unless JERISLINK_DEBUG=1.
    private let sliceLog: H264SliceLog?
    /// FrameEncoder.setFrameDoneHandler (under statsLock).
    private var frameDoneHandler: (@Sendable (EncoderFrameDone) -> Void)?
    /// FrameEncoder.setSubmitHandler (under statsLock).
    private var submitHandler: (@Sendable (EncoderSubmit) -> Void)?
    /// What VideoToolbox did with prioritizeSpeed (set once in init).
    private(set) var speedPriority: SpeedPriority = .notRequested
    /// The session was created with RequireHardwareAcceleratedVideoEncoder.
    let hardwareRequired: Bool

    init(width: Int32, height: Int32, fps: Int32, bitrate: Int,
         keyframeInterval: Int32? = nil,
         requestedMaxEncoderLatency: Double? = nil,
         inputQueueMaxCount: Int? = nil,
         maxFrameDelayCount: Int? = nil,
         profile: String = "constrained-high",
         hardware: Bool = true,
         prioritizeSpeed: Bool = false,
         outputURL: URL, udpSender: UDPFrameSender? = nil, wireIDsAfter: UInt64 = 0) throws {
        wireNumbering = WireFrameNumbering(after: wireIDsAfter)
        self.fps = fps
        self.hardwareRequired = hardware
        self.udpSender = udpSender
        self.writer = try H264AnnexBWriter(url: outputURL)
        self.formatLog = EncodedFormatLog(codec: "h264", sessionWidth: Int(width), sessionHeight: Int(height))
        self.sliceLog = VideoDebug.enabled ? H264SliceLog() : nil

        var createdSession: VTCompressionSession?
        // hardware: false is only for the encode bench on machines without a
        // hardware encoder (CI): any encoder, as in the self-test round trip.
        // The host always uses the hardware, low-latency encoder.
        var spec: [CFString: Any] = [:]
        if hardware {
            spec[kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder] = true as CFBoolean
            spec[kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = true as CFBoolean
        }
        let encoderSpecification = spec as CFDictionary

        let status = VTCompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            width: width,
            height: height,
            codecType: kCMVideoCodecType_H264,
            encoderSpecification: encoderSpecification,
            imageBufferAttributes: nil,
            compressedDataAllocator: nil,
            outputCallback: { outputCallbackRefCon, sourceFrameRefCon, status, infoFlags, sampleBuffer in
                guard let outputCallbackRefCon else { return }
                let encoder = Unmanaged<H264Encoder>
                    .fromOpaque(outputCallbackRefCon)
                    .takeUnretainedValue()
                encoder.handleEncodedFrame(
                    sourceFrameRefCon: sourceFrameRefCon,
                    status: status,
                    infoFlags: infoFlags,
                    sampleBuffer: sampleBuffer
                )
            },
            refcon: Unmanaged.passUnretained(self).toOpaque(),
            compressionSessionOut: &createdSession
        )

        guard status == noErr, let createdSession else {
            throw NSError(
                domain: "JerisLink.H264Encoder",
                code: Int(status),
                userInfo: [NSLocalizedDescriptionKey: "VTCompressionSessionCreate failed: \(status)"]
            )
        }

        self.session = createdSession

        // Low-latency rate control already disables frame reordering and look-ahead.
        // MaxFrameDelayCount is not supported by every hardware encoder, so do not
        // make it a required property for this build.
        try setProperty(kVTCompressionPropertyKey_RealTime, kCFBooleanTrue)
        try setProperty(kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse)
        try setProperty(kVTCompressionPropertyKey_ExpectedFrameRate, fps as CFNumber)
        try setProperty(kVTCompressionPropertyKey_AverageBitRate, bitrate as CFNumber)
        if let requestedMaxEncoderLatency {
            // This key is advertised by VTSessionCopySupportedPropertyDictionary
            // on the Apple M4 hardware H.264 encoder used by this host.
            try setProperty("RequestedMaxEncoderLatency" as CFString,
                            NSNumber(value: requestedMaxEncoderLatency))
            print("encoder.requested_max_latency=\(requestedMaxEncoderLatency)")
        }
        if let inputQueueMaxCount {
            try setProperty("InputQueueMaxCount" as CFString,
                            NSNumber(value: inputQueueMaxCount))
            print("encoder.input_queue_max_count=\(inputQueueMaxCount)")
        }
        if let maxFrameDelayCount {
            let status = VTSessionSetProperty(createdSession,
                                              key: "MaxFrameDelayCount" as CFString,
                                              value: NSNumber(value: maxFrameDelayCount))
            print("encoder.max_frame_delay_count=\(maxFrameDelayCount) status=\(status)")
        }
        // Default remains one IDR about once per second. Tests may shorten the
        // interval without changing the production/default behavior.
        let effectiveKeyframeInterval = max(1, keyframeInterval ?? fps)
        try setProperty(kVTCompressionPropertyKey_MaxKeyFrameInterval,
                        effectiveKeyframeInterval as CFNumber)
        print("encoder.keyframe_interval=\(effectiveKeyframeInterval)")
        let profileLevel: CFString
        switch profile {
        case "constrained-baseline":
            profileLevel = kVTProfileLevel_H264_ConstrainedBaseline_AutoLevel
        case "main":
            profileLevel = kVTProfileLevel_H264_Main_AutoLevel
        case "high":
            profileLevel = kVTProfileLevel_H264_High_AutoLevel
        default:
            profileLevel = kVTProfileLevel_H264_ConstrainedHigh_AutoLevel
        }
        try setProperty(kVTCompressionPropertyKey_ProfileLevel, profileLevel)
        print("encoder.h264_profile=\(profile)")
        if prioritizeSpeed {
            // Not every encoder takes it (the low-latency one refuses it with
            // -12900): log the status, never fail, keep it for the bench.
            let status = VTSessionSetProperty(createdSession,
                                              key: kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality,
                                              value: kCFBooleanTrue)
            speedPriority = SpeedPriority(setStatus: status)
            print("encoder.prioritize_speed=1 status=\(status)")
        }

        let prepareStatus = VTCompressionSessionPrepareToEncodeFrames(createdSession)
        guard prepareStatus == noErr else {
            throw NSError(
                domain: "JerisLink.H264Encoder",
                code: Int(prepareStatus),
                userInfo: [NSLocalizedDescriptionKey: "VTCompressionSessionPrepareToEncodeFrames failed: \(prepareStatus)"]
            )
        }
    }

    deinit {
        finish()
    }

    func requestKeyframe() {
        keyframeRequestLock.lock()
        forceKeyframePending = true
        forceKeyframeRequests &+= 1
        keyframeRequestLock.unlock()
    }

    func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64) {
        encode(pixelBuffer: pixelBuffer, presentationTimeStamp: presentationTimeStamp, captureNanos: captureNanos,
               submitTag: 0)
    }

    func encode(pixelBuffer: CVPixelBuffer, presentationTimeStamp: CMTime, captureNanos: UInt64, submitTag: UInt64) {
        guard let session else { return }

        keyframeRequestLock.lock()
        let forceKeyframe = forceKeyframePending
        if forceKeyframe { forceKeyframePending = false }
        keyframeRequestLock.unlock()
        rateTarget.applyPending(to: session, fps: fps)

        statsLock.lock()
        frameID &+= 1
        let submittedID = frameID
        let submitted = submitHandler
        statsLock.unlock()
        let frameProperties: CFDictionary? = forceKeyframe
            ? [kVTEncodeFrameOptionKey_ForceKeyFrame: kCFBooleanTrue] as CFDictionary
            : nil
        var infoFlags = VTEncodeInfoFlags()
        let duration = CMTime(value: 1, timescale: fps)
        // The frame goes into VideoToolbox now, after the setup above (ABR,
        // keyframe request, frame properties): cap_enc starts here, and the
        // submit handler (the input probe's in_enc) gets this same time.
        let submitNanos = DispatchTime.now().uptimeNanoseconds
        let context = FrameContext(
            frameID: submittedID,
            captureNanos: captureNanos,
            submitNanos: submitNanos,
            forcedKeyframeRequested: forceKeyframe
        )
        let contextPointer = Unmanaged.passRetained(context).toOpaque()
        // Reported before the call, so a listener knows the frame is on its
        // way in however long VideoToolbox takes to return.
        submitted?(EncoderSubmit(stage: .started, tag: submitTag, captureNanos: captureNanos,
                                 submitNanos: submitNanos))
        let status = VTCompressionSessionEncodeFrame(
            session,
            imageBuffer: pixelBuffer,
            presentationTimeStamp: presentationTimeStamp,
            duration: duration,
            frameProperties: frameProperties,
            sourceFrameRefcon: contextPointer,
            infoFlagsOut: &infoFlags
        )

        if status != noErr {
            _ = Unmanaged<FrameContext>.fromOpaque(contextPointer).takeRetainedValue()
            if forceKeyframe {
                keyframeRequestLock.lock()
                forceKeyframePending = true
                keyframeRequestLock.unlock()
            }
            fputs("encode failed: \(status)\n", stderr)
            statsLock.lock()
            let frameDone = frameDoneHandler
            statsLock.unlock()
            submitted?(EncoderSubmit(stage: .refused, tag: submitTag, captureNanos: captureNanos,
                                     submitNanos: submitNanos))
            frameDone?(EncoderFrameDone(captureNanos: captureNanos, delivered: false))
        } else {
            submitted?(EncoderSubmit(stage: .accepted, tag: submitTag, captureNanos: captureNanos,
                                     submitNanos: submitNanos))
        }
    }

    func setFrameDoneHandler(_ handler: @escaping @Sendable (EncoderFrameDone) -> Void) -> Bool {
        statsLock.lock()
        frameDoneHandler = handler
        statsLock.unlock()
        return true
    }

    func setSubmitHandler(_ handler: @escaping @Sendable (EncoderSubmit) -> Void) -> Bool {
        statsLock.lock()
        submitHandler = handler
        statsLock.unlock()
        return true
    }

    /// kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder; nil when unknown.
    var usingHardware: Bool? {
        session.flatMap { EncoderSessionInfo.usingHardware($0) }
    }

    /// kVTCompressionPropertyKey_EncoderID; nil when unknown.
    var encoderID: String? {
        session.flatMap { EncoderSessionInfo.encoderID($0) }
    }

    func finish() {
        guard let session else { return }
        VTCompressionSessionCompleteFrames(session, untilPresentationTimeStamp: .invalid)
        writer.synchronize()
        VTCompressionSessionInvalidate(session)
        self.session = nil
    }

    func noteAbrChange(_ change: AbrChange) {
        rateTarget.noteAbr(change)
    }

    private var keyframeFields: String {
        keyframeRequestLock.lock(); defer { keyframeRequestLock.unlock() }
        return "kf_forced=\(forceKeyframeRequests) kf_emitted=\(forceKeyframesEmitted) kf_missed=\(forceKeyframesMissed)"
    }

    func statsLine() -> String {
        // Read before statsLock: the two locks are never held together.
        let keyframes = " " + keyframeFields
        statsLock.lock()
        defer { statsLock.unlock() }
        guard encodedFrames > 0 else { return "encoded=0" }
        let n = Double(encodedFrames)
        let base = String(
            format: "encoded=%llu callback_avg=%.2fms callback_max=%.2fms prep_avg=%.2fms udp_send_avg=%.2fms udp_send_max=%.2fms total_avg=%.2fms total_max=%.2fms",
            encodedFrames,
            callbackLatencySumMS / n,
            callbackLatencyMaxMS,
            prepLatencySumMS / n,
            sendLatencySumMS / n,
            sendLatencyMaxMS,
            totalLatencySumMS / n,
            totalLatencyMaxMS
        )
        // submitted: pictures handed to VT; wire: frames sent; vt_dropped:
        // frames rate control dropped (kf_dropped of them forced keyframes).
        let drops = " submitted=\(frameID) " + wireNumbering.fields + " encode_errors=\(encodeErrors)"
        let capture = " " + captureEncodeWindow.fields("cap_enc") + " " + captureEncodeSession.fields("cap_enc_all")
        captureEncodeWindow.reset()
        if let udpSender { return base + drops + capture + keyframes + " " + rateTarget.statsFields + " " + udpSender.statsLine() }
        return base + drops + capture + keyframes
    }

    func setRateTarget(bitrateBps: Int, idrCapFrames: Int) {
        rateTarget.request(bitrateBps: bitrateBps, idrCapFrames: idrCapFrames)
    }

    private func setProperty(_ key: CFString, _ value: CFTypeRef) throws {
        guard let session else { return }
        let status = VTSessionSetProperty(session, key: key, value: value)
        guard status == noErr else {
            throw NSError(
                domain: "JerisLink.H264Encoder",
                code: Int(status),
                userInfo: [NSLocalizedDescriptionKey: "VTSessionSetProperty failed for \(key): \(status)"]
            )
        }
    }

    private func copyNumberProperty(_ key: CFString) -> Int? {
        guard let session else { return nil }
        var value: CFTypeRef?
        let status = VTSessionCopyProperty(session,
                                           key: key,
                                           allocator: kCFAllocatorDefault,
                                           valueOut: &value)
        guard status == noErr, let number = value as? NSNumber else { return nil }
        return number.intValue
    }

    private func handleEncodedFrame(
        sourceFrameRefCon: UnsafeMutableRawPointer?,
        status: OSStatus,
        infoFlags: VTEncodeInfoFlags,
        sampleBuffer: CMSampleBuffer?
    ) {
        let context: FrameContext? = sourceFrameRefCon.map {
            Unmanaged<FrameContext>.fromOpaque($0).takeRetainedValue()
        }
        statsLock.lock()
        let frameDone = frameDoneHandler
        statsLock.unlock()
        var delivered = false
        defer { frameDone?(EncoderFrameDone(captureNanos: context?.captureNanos ?? 0, delivered: delivered)) }

        guard status == noErr,
              !infoFlags.contains(.frameDropped),
              let sampleBuffer,
              CMSampleBufferDataIsReady(sampleBuffer)
        else {
            // Nothing is sent, so no wire id is used. A dropped forced
            // keyframe is only counted: VT has put the keyframe on a later
            // frame (kf_forced rose with every request while kf_emitted
            // stayed put and keyframes still went out).
            statsLock.lock()
            if status != noErr {
                encodeErrors &+= 1
            } else {
                wireNumbering.noteDropped(forcedKeyframe: context?.forcedKeyframeRequested ?? false)
            }
            statsLock.unlock()
            return
        }

        guard let context else { return }
        let callbackNanos = DispatchTime.now().uptimeNanoseconds
        let callbackLatencyMS = Double(callbackNanos - context.submitNanos) / 1_000_000.0

        guard let encoded = writer.annexBFrame(sampleBuffer: sampleBuffer) else { return }
        statsLock.lock()
        let wireID = wireNumbering.next()
        statsLock.unlock()
        if encoded.keyFrame { formatLog.noteKeyframe(sampleBuffer) }
        sliceLog?.note(sampleBuffer, frameID: wireID, keyFrame: encoded.keyFrame)
        if context.forcedKeyframeRequested {
            if encoded.keyFrame {
                keyframeRequestLock.lock()
                forceKeyframesEmitted &+= 1
                keyframeRequestLock.unlock()
            } else {
                keyframeRequestLock.lock()
                forceKeyframesMissed &+= 1
                keyframeRequestLock.unlock()
            }
        }
        writer.write(data: encoded.data)
        let sendStartNanos = DispatchTime.now().uptimeNanoseconds
        let prepLatencyMS = Double(sendStartNanos - callbackNanos) / 1_000_000.0

        udpSender?.send(frameID: wireID, data: encoded.data, keyFrame: encoded.keyFrame)
        delivered = true
        let sendEndNanos = DispatchTime.now().uptimeNanoseconds
        let sendLatencyMS = Double(sendEndNanos - sendStartNanos) / 1_000_000.0
        let totalLatencyMS = Double(sendEndNanos - context.submitNanos) / 1_000_000.0

        let captureEncodeMS = CaptureClock.elapsedMS(since: context.captureNanos, now: callbackNanos)
        statsLock.lock()
        encodedFrames &+= 1
        captureEncodeWindow.add(captureEncodeMS)
        captureEncodeSession.add(captureEncodeMS)
        callbackLatencySumMS += callbackLatencyMS
        callbackLatencyMaxMS = max(callbackLatencyMaxMS, callbackLatencyMS)
        prepLatencySumMS += prepLatencyMS
        sendLatencySumMS += sendLatencyMS
        sendLatencyMaxMS = max(sendLatencyMaxMS, sendLatencyMS)
        totalLatencySumMS += totalLatencyMS
        totalLatencyMaxMS = max(totalLatencyMaxMS, totalLatencyMS)
        let shouldPrint = statsTicker.due(nowNs: sendEndNanos)
        statsLock.unlock()

        if shouldPrint {
            let pending = copyNumberProperty("NumberOfPendingFrames" as CFString)
            let pendingText = pending.map(String.init) ?? "unknown"
            print("[frame \(context.frameID)] \(statsLine()) pending_frames=\(pendingText)")
            fflush(stdout)
        }
    }
}
