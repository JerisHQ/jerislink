import Foundation
import CoreMedia
import CoreVideo
import VideoToolbox
import Darwin

private final class HEVCFrameContext {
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

final class HEVCEncoder: FrameEncoder {
    private var session: VTCompressionSession?
    private let writer: HEVCAnnexBWriter
    private let fps: Int32
    private let rateTarget = EncoderRateTarget()
    private let udpSender: UDPFrameSender?
    // Pictures handed to VideoToolbox (stats); the wire id comes from
    // wireNumbering when a frame is sent.
    private var frameID: UInt64 = 0
    private var wireNumbering: WireFrameNumbering
    private var encodedFrames: UInt64 = 0
    // Capture (SCStreamFrameInfo.displayTime) -> encoded frame out of VT:
    // window since the previous stats line, and the whole session.
    private var captureEncodeWindow = LatencyHistogram()
    private var captureEncodeSession = LatencyHistogram()
    private var latencySumMS: Double = 0
    private var latencyMaxMS: Double = 0
    private var callbackLatencySumMS: Double = 0
    private var callbackLatencyMaxMS: Double = 0
    private var sendLatencySumMS: Double = 0
    private var sendLatencyMaxMS: Double = 0
    // Encode time (submit -> VT callback) split by frame type.
    private var idrFrames: UInt64 = 0
    private var idrEncodeSumMS: Double = 0
    private var idrEncodeMaxMS: Double = 0
    private var pFrames: UInt64 = 0
    private var pEncodeSumMS: Double = 0
    private var pEncodeMaxMS: Double = 0
    // Frames VT rate control dropped (.frameDropped) and encode errors;
    // before these were returned without a trace.
    private var vtDroppedFrames: UInt64 = 0
    private var encodeErrors: UInt64 = 0
    // Delivered fps: frames sent over the time since the last stats line.
    private var fpsWindowStartNanos: UInt64 = DispatchTime.now().uptimeNanoseconds
    private var fpsWindowStartFrames: UInt64 = 0
    private let statsLock = NSLock()
    private let keyframeRequestLock = NSLock()
    private var forceKeyframePending = false
    private var forceKeyframeRequests: UInt64 = 0
    private var forceKeyframesEmitted: UInt64 = 0
    private var forceKeyframesMissed: UInt64 = 0
    private var statsTicker = StatsTicker()
    private let formatLog: EncodedFormatLog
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
         hardware: Bool = true,
         prioritizeSpeed: Bool = false,
         outputURL: URL, udpSender: UDPFrameSender? = nil, wireIDsAfter: UInt64 = 0) throws {
        wireNumbering = WireFrameNumbering(after: wireIDsAfter)
        self.fps = fps
        self.hardwareRequired = hardware
        self.udpSender = udpSender
        self.writer = try HEVCAnnexBWriter(url: outputURL)
        self.formatLog = EncodedFormatLog(codec: "hevc", sessionWidth: Int(width), sessionHeight: Int(height))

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
            codecType: kCMVideoCodecType_HEVC,
            encoderSpecification: encoderSpecification,
            imageBufferAttributes: nil,
            compressedDataAllocator: nil,
            outputCallback: { outputCallbackRefCon, sourceFrameRefCon, status, infoFlags, sampleBuffer in
                guard let outputCallbackRefCon else { return }
                let encoder = Unmanaged<HEVCEncoder>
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
                domain: "JerisLink.HEVCEncoder",
                code: Int(status),
                userInfo: [NSLocalizedDescriptionKey: "HEVC VTCompressionSessionCreate failed: \(status)"]
            )
        }

        self.session = createdSession

        try setProperty(kVTCompressionPropertyKey_RealTime, kCFBooleanTrue)
        try setProperty(kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse)
        try setProperty(kVTCompressionPropertyKey_ExpectedFrameRate, fps as CFNumber)
        try setProperty(kVTCompressionPropertyKey_AverageBitRate, bitrate as CFNumber)
        let effectiveKeyframeInterval = max(1, keyframeInterval ?? fps)
        try setProperty(kVTCompressionPropertyKey_MaxKeyFrameInterval,
                        effectiveKeyframeInterval as CFNumber)
        print("encoder.keyframe_interval=\(effectiveKeyframeInterval)")
        try setProperty(kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_HEVC_Main_AutoLevel)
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
                domain: "JerisLink.HEVCEncoder",
                code: Int(prepareStatus),
                userInfo: [NSLocalizedDescriptionKey: "HEVC VTCompressionSessionPrepareToEncodeFrames failed: \(prepareStatus)"]
            )
        }

        print("encoder.codec=hevc")
        print(hardware ? "encoder.hardware=required" : "encoder.hardware=any")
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
        let context = HEVCFrameContext(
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
            _ = Unmanaged<HEVCFrameContext>.fromOpaque(contextPointer).takeRetainedValue()
            if forceKeyframe {
                keyframeRequestLock.lock()
                forceKeyframePending = true
                keyframeRequestLock.unlock()
            }
            fputs("HEVC encode failed: \(status)\n", stderr)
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
        guard encodedFrames > 0 else {
            return "codec=hevc encoded=0 vt_dropped=\(vtDroppedFrames) encode_errors=\(encodeErrors)"
        }
        // avg_encode runs from submit to the end of the UDP send (as before);
        // callback_avg is the hardware encoder alone, udp_send_avg the send.
        // fps is frames actually sent per second since the previous stats line;
        // vt_dropped counts frames VT rate control dropped (cumulative);
        // idr_*/p_* split the hardware encode time by frame type (cumulative).
        let n = Double(encodedFrames)
        let now = DispatchTime.now().uptimeNanoseconds
        let windowSeconds = Double(now &- fpsWindowStartNanos) / 1_000_000_000.0
        let fps = windowSeconds > 0 ? Double(encodedFrames &- fpsWindowStartFrames) / windowSeconds : 0
        fpsWindowStartNanos = now
        fpsWindowStartFrames = encodedFrames
        let base = String(format: "codec=hevc encoded=%llu avg_encode=%.2fms max_encode=%.2fms callback_avg=%.2fms callback_max=%.2fms udp_send_avg=%.2fms udp_send_max=%.2fms",
                          encodedFrames, latencySumMS / n, latencyMaxMS,
                          callbackLatencySumMS / n, callbackLatencyMaxMS,
                          sendLatencySumMS / n, sendLatencyMaxMS)
        let metrics = String(format: " fps=%.1f submitted=%llu vt_dropped=%llu encode_errors=%llu idr=%llu idr_avg=%.2fms idr_max=%.2fms p=%llu p_avg=%.2fms p_max=%.2fms",
                             fps, frameID, vtDroppedFrames, encodeErrors,
                             idrFrames, idrFrames > 0 ? idrEncodeSumMS / Double(idrFrames) : 0, idrEncodeMaxMS,
                             pFrames, pFrames > 0 ? pEncodeSumMS / Double(pFrames) : 0, pEncodeMaxMS)
        // cap_enc_*: capture -> encoded, since the previous stats line;
        // cap_enc_all_*: the same over the whole session.
        let capture = " wire=\(wireNumbering.lastID) kf_dropped=\(wireNumbering.droppedForcedKeyframes) "
            + captureEncodeWindow.fields("cap_enc") + " " + captureEncodeSession.fields("cap_enc_all")
        captureEncodeWindow.reset()
        if let udpSender { return base + metrics + capture + keyframes + " " + rateTarget.statsFields + " " + udpSender.statsLine() }
        return base + metrics + capture + keyframes
    }

    func setRateTarget(bitrateBps: Int, idrCapFrames: Int) {
        rateTarget.request(bitrateBps: bitrateBps, idrCapFrames: idrCapFrames)
    }

    private func setProperty(_ key: CFString, _ value: CFTypeRef) throws {
        guard let session else { return }
        let status = VTSessionSetProperty(session, key: key, value: value)
        guard status == noErr else {
            throw NSError(
                domain: "JerisLink.HEVCEncoder",
                code: Int(status),
                userInfo: [NSLocalizedDescriptionKey: "HEVC VTSessionSetProperty failed for \(key): \(status)"]
            )
        }
    }

    private func handleEncodedFrame(
        sourceFrameRefCon: UnsafeMutableRawPointer?,
        status: OSStatus,
        infoFlags: VTEncodeInfoFlags,
        sampleBuffer: CMSampleBuffer?
    ) {
        let callbackNanos = DispatchTime.now().uptimeNanoseconds
        let context: HEVCFrameContext? = sourceFrameRefCon.map {
            Unmanaged<HEVCFrameContext>.fromOpaque($0).takeRetainedValue()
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
            statsLock.lock()
            if status != noErr {
                encodeErrors &+= 1
            } else {
                vtDroppedFrames &+= 1
                wireNumbering.noteDropped(forcedKeyframe: context?.forcedKeyframeRequested ?? false)
            }
            statsLock.unlock()
            // A forced keyframe that VT dropped must not be lost: ask again.
            if let context, context.forcedKeyframeRequested {
                keyframeRequestLock.lock()
                forceKeyframePending = true
                keyframeRequestLock.unlock()
            }
            return
        }

        guard let encoded = writer.annexBFrame(sampleBuffer: sampleBuffer) else { return }
        if encoded.keyFrame { formatLog.noteKeyframe(sampleBuffer) }
        if let context, context.forcedKeyframeRequested {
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
        if let context {
            statsLock.lock()
            let wireID = wireNumbering.next()
            statsLock.unlock()
            let sendStartNanos = DispatchTime.now().uptimeNanoseconds
            udpSender?.send(frameID: wireID, data: encoded.data, keyFrame: encoded.keyFrame)
            delivered = true
            let now = DispatchTime.now().uptimeNanoseconds
            let latencyMS = Double(now - context.submitNanos) / 1_000_000.0
            let callbackLatencyMS = Double(callbackNanos &- context.submitNanos) / 1_000_000.0
            let sendLatencyMS = Double(now - sendStartNanos) / 1_000_000.0

            let captureEncodeMS = CaptureClock.elapsedMS(since: context.captureNanos, now: callbackNanos)
            statsLock.lock()
            encodedFrames &+= 1
            captureEncodeWindow.add(captureEncodeMS)
            captureEncodeSession.add(captureEncodeMS)
            latencySumMS += latencyMS
            latencyMaxMS = max(latencyMaxMS, latencyMS)
            callbackLatencySumMS += callbackLatencyMS
            callbackLatencyMaxMS = max(callbackLatencyMaxMS, callbackLatencyMS)
            sendLatencySumMS += sendLatencyMS
            sendLatencyMaxMS = max(sendLatencyMaxMS, sendLatencyMS)
            if encoded.keyFrame {
                idrFrames &+= 1
                idrEncodeSumMS += callbackLatencyMS
                idrEncodeMaxMS = max(idrEncodeMaxMS, callbackLatencyMS)
            } else {
                pFrames &+= 1
                pEncodeSumMS += callbackLatencyMS
                pEncodeMaxMS = max(pEncodeMaxMS, callbackLatencyMS)
            }
            let shouldPrint = statsTicker.due(nowNs: now)
            statsLock.unlock()

            if shouldPrint {
                print("[frame \(context.frameID)] \(statsLine())")
            }
        }
    }
}
