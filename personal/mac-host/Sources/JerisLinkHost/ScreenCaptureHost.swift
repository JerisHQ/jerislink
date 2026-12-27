import Foundation
import CoreGraphics
import CoreMedia
import CoreVideo
@preconcurrency import ScreenCaptureKit

/// Sendable: the capture loop uses it one step after the other, and the
/// callbacks run on `queue` once `start` has set everything they use.
final class ScreenCaptureHost: NSObject, SCStreamOutput, SCStreamDelegate, @unchecked Sendable {
    private let encoder: any FrameEncoder
    private let queue = DispatchQueue(label: "jerislink.capture", qos: .userInteractive)
    private var stream: SCStream?
    private var receivedFrames: UInt64 = 0
    private var geometryLog: CaptureGeometryLog?
    private let onError: @Sendable () -> Void
    /// With captureAutoRecovery: whether this capture's callbacks still count.
    private let ticket: CaptureTicket?
    private var started = false

    /// `onError`: ScreenCaptureKit ended the stream by itself.
    init(encoder: any FrameEncoder, ticket: CaptureTicket? = nil, onError: @escaping @Sendable () -> Void) {
        self.encoder = encoder
        self.ticket = ticket
        self.onError = onError
    }

    /// `display` comes from `DisplayModeResolver.captureTarget`, so the capture
    /// size and the captured display always come from the same lookup.
    /// `picture`: where the display goes in the target size.
    func start(display: SCDisplay,
               targetWidth: Int, targetHeight: Int, picture: PictureArea, fps: Int32,
               fullRange: Bool, showsCursor: Bool = true, queueDepth: Int = 3,
               inputCapture: Bool = false) async throws {
        let filter = SCContentFilter(
            display: display,
            excludingApplications: [],
            exceptingWindows: []
        )

        let config = SCStreamConfiguration()
        config.width = targetWidth
        config.height = targetHeight
        config.minimumFrameInterval = CMTime(value: 1, timescale: fps)
        config.queueDepth = queueDepth
        // The encoded size is 16-aligned and may differ from the display's
        // aspect ratio by a few pixels: add a border, never stretch.
        config.preservesAspectRatio = true
        Self.place(picture, in: config)
        config.pixelFormat = fullRange
            ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
            : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        config.showsCursor = showsCursor
        config.capturesAudio = false
        if inputCapture {
            // --input-capture: ScreenCaptureKit may deliver up to twice the
            // stream rate; InputProbeEncoder paces frames to at most fps and
            // lets the first frame after an input through early. One more
            // surface for the frame its gate may hold.
            config.minimumFrameInterval = CMTime(value: 1, timescale: fps * 2)
            config.queueDepth = min(8, queueDepth + 1)
        }

        // A new display mode shows in the frames: another scale, and another
        // place when the shape changes. CoreGraphics may not report it to this
        // process, so the frames wake the look-up as well. The first frame
        // does too: the mode can change between the look-up this capture was
        // set up with and that frame, and later frames then show no change.
        geometryLog = CaptureGeometryLog(targetWidth: targetWidth, targetHeight: targetHeight) {
            DisplayChangeMonitor.shared.signal()
        }
        print("Display source: id=\(display.displayID) logical=\(display.width)x\(display.height)")
        print("Capture output: \(targetWidth)x\(targetHeight) @ \(fps) fps, \(fullRange ? "420f" : "420v"), cursor=\(showsCursor ? "on" : "off"), queueDepth=\(queueDepth)")
        if inputCapture {
            print("Input capture: on (ScreenCaptureKit up to \(fps * 2) fps, gate at \(fps) fps, queueDepth=\(config.queueDepth))")
        }

        let stream = SCStream(filter: filter, configuration: config, delegate: self)
        try stream.addStreamOutput(self, type: .screen, sampleHandlerQueue: queue)
        self.stream = stream
        try await stream.startCapture()
        started = true
    }

    /// With a border, say where the picture goes: the pointer is mapped with
    /// the same numbers. Without one the configuration stays as it was.
    static func place(_ picture: PictureArea, in config: SCStreamConfiguration) {
        if picture.hasBorder { config.destinationRect = picture.rect }
    }

    func stop() async {
        guard let stream else { return }
        try? await stream.stopCapture()
        self.stream = nil
        encoder.finish()
    }

    /// `stop` for captureAutoRecovery: returns once this capture has ended, and
    /// throws when ScreenCaptureKit does not say that it has. Its ticket is
    /// closed by then.
    func stopConfirmed() async throws {
        if let stream {
            do {
                try await stream.stopCapture()
            } catch {
                // It never ran, it reported its end itself, or ScreenCaptureKit
                // knows no such running stream: nothing is left to stop.
                guard !started || ticket?.hasReportedStop == true || CaptureFailure.meansAlreadyStopped(error)
                else { throw CaptureFailure(error) }
            }
            self.stream = nil
        }
        // A callback that comes now does nothing. After the one that may be
        // running, the encoder gets no more frames.
        queue.sync {}
    }

    func stream(
        _ stream: SCStream,
        didOutputSampleBuffer sampleBuffer: CMSampleBuffer,
        of outputType: SCStreamOutputType
    ) {
        guard outputType == .screen,
              CMSampleBufferIsValid(sampleBuffer),
              let imageBuffer = CMSampleBufferGetImageBuffer(sampleBuffer)
        else {
            return
        }

        guard
            let attachmentsArray = CMSampleBufferGetSampleAttachmentsArray(
                sampleBuffer,
                createIfNecessary: false
            ) as? [[SCStreamFrameInfo: Any]],
            let attachments = attachmentsArray.first,
            let statusRawValue = attachments[.status] as? Int,
            SCFrameStatus(rawValue: statusRawValue) == .complete
        else {
            return
        }
        if let ticket, !ticket.frameArrived() { return }

        receivedFrames &+= 1
        if let geometryLog {
            let rect = (attachments[.contentRect] as? NSDictionary).flatMap { CGRect(dictionaryRepresentation: $0 as CFDictionary) }
            let info = CaptureFrameInfo(
                contentRect: rect,
                contentScale: (attachments[.contentScale] as? NSNumber)?.doubleValue,
                scaleFactor: (attachments[.scaleFactor] as? NSNumber)?.doubleValue)
            if let line = geometryLog.note(PixelBufferGeometry(imageBuffer), info: info) {
                print(line)
                fflush(stdout)
            }
        }
        let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
        // displayTime (mach ticks) is when the frame was captured; it makes the
        // encoder latency include the capture-to-callback delay.
        let captureNanos = (attachments[.displayTime] as? UInt64).map(CaptureClock.nanos(fromMachTicks:))
            ?? DispatchTime.now().uptimeNanoseconds
        encoder.encode(pixelBuffer: imageBuffer, presentationTimeStamp: pts, captureNanos: captureNanos)
    }

    func stream(_ stream: SCStream, didStopWithError error: any Error) {
        fputs("ScreenCaptureKit stopped: \(error.localizedDescription)\n", stderr)
        stopped(error)
    }

    /// Without a ticket every report counts.
    func stopped(_ error: any Error) {
        if ticket == nil, started { return }
        started = true
        _ = ticket?.stopReported(CaptureFailure(error))
        onError()
    }
}
