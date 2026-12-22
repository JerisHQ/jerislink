import AppKit
import os
@preconcurrency import ScreenCaptureKit

/// What ScreenCaptureKit says about one new picture.
struct FrameInfo {
    var shown: UInt64                           // ns, the clock of now()
    var dirty: [CGRect]                         // px
    var content: [Double]                       // contentRect in points, contentScale, scaleFactor

    private static let ticks: (UInt64, UInt64) = {
        var info = mach_timebase_info_data_t()
        mach_timebase_info(&info)
        return (UInt64(info.numer), UInt64(info.denom))
    }()
}

extension FrameInfo {
    init?(_ buffer: CMSampleBuffer) {
        guard let list = CMSampleBufferGetSampleAttachmentsArray(buffer, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]],
              let info = list.first,
              let status = info[.status] as? Int, SCFrameStatus(rawValue: status) == .complete,
              let time = info[.displayTime] as? UInt64 else { return nil }
        func rect(_ item: Any?) -> CGRect? {
            if let value = item as? NSValue { return value.rectValue }
            if let value = item as? NSDictionary { return CGRect(dictionaryRepresentation: value) }
            return nil
        }
        shown = time * Self.ticks.0 / Self.ticks.1
        dirty = (info[.dirtyRects] as? [Any] ?? []).compactMap(rect)
        let area = rect(info[.contentRect]) ?? .zero
        content = [area.minX, area.minY, area.width, area.height,
                   info[.contentScale] as? Double ?? 0, info[.scaleFactor] as? Double ?? 0]
    }
}

/// Records this app's own windows on the main screen, and nothing else.
@MainActor final class Capture {
    typealias Handler = @Sendable (FrameInfo, _ callback: UInt64, _ pixels: UnsafeRawPointer, _ rowBytes: Int) -> Void

    private final class Output: NSObject, SCStreamOutput, SCStreamDelegate, Sendable {
        let handler: Handler
        let ended = OSAllocatedUnfairLock<String?>(initialState: nil)

        init(_ handler: @escaping Handler) { self.handler = handler }

        func stream(_ stream: SCStream, didOutputSampleBuffer buffer: CMSampleBuffer, of type: SCStreamOutputType) {
            let callback = now()
            guard type == .screen, let info = FrameInfo(buffer), let image = buffer.imageBuffer else { return }
            CVPixelBufferLockBaseAddress(image, .readOnly)
            defer { CVPixelBufferUnlockBaseAddress(image, .readOnly) }
            guard let pixels = CVPixelBufferGetBaseAddress(image) else { return }
            handler(info, callback, pixels, CVPixelBufferGetBytesPerRow(image))
        }

        func stream(_ stream: SCStream, didStopWithError error: any Error) {
            ended.withLock { $0 = error.localizedDescription }
        }
    }

    private let output: Output
    private let stream: SCStream

    /// Why macOS ended the capture, when it did.
    var problem: String? { output.ended.withLock { $0 } }

    init(size: [Int], queue: DispatchQueue, handler: @escaping Handler) async throws {
        let configuration = SCStreamConfiguration()
        configuration.width = size[0]
        configuration.height = size[1]
        configuration.preservesAspectRatio = true
        configuration.minimumFrameInterval = CMTime(value: 1, timescale: 120)
        configuration.queueDepth = 8
        configuration.pixelFormat = kCVPixelFormatType_32BGRA
        configuration.colorSpaceName = CGColorSpace.sRGB
        configuration.showsCursor = false
        configuration.capturesAudio = false
        output = Output(handler)
        stream = SCStream(filter: try await Self.filter(), configuration: configuration, delegate: output)
        try stream.addStreamOutput(output, type: .screen, sampleHandlerQueue: queue)
        try await stream.startCapture()
    }

    /// This app's windows, without the one named.
    static func filter(without window: CGWindowID? = nil) async throws -> SCContentFilter {
        let content = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true)
        guard let display = content.displays.first(where: { $0.displayID == CGMainDisplayID() }),
              let app = content.applications.first(where: { $0.processID == getpid() }) else {
            throw Problem("macOS 冇列出呢個 app 嘅視窗。")
        }
        let without = content.windows.filter { $0.windowID == window }
        if window != nil, without.isEmpty { throw Problem("macOS 冇列出測試視窗。") }
        return SCContentFilter(display: display, including: [app], exceptingWindows: without)
    }

    func use(_ filter: SCContentFilter) async throws { try await stream.updateContentFilter(filter) }

    func stop() async { try? await stream.stopCapture() }
}

/// Follows one window, and the pointer while that window is dragged. Outside a
/// drag it only asks whether the left button is down. After a press on the
/// window it looks at the pointer until the release, and writes that down once
/// the window has moved with it.
struct Follower {
    let isDown: () -> Bool
    let pointer: () -> CGPoint
    let place: () -> CGRect?                    // the window's
    let write: (Event, _ time: UInt64) -> Void

    private(set) var presses = 0                // on the window
    private var ticks = 0
    private var down = true                     // a press from before the start is not on the window
    private var last: CGRect?                   // the window's place
    private var grabbed: CGRect?                // its place at the press, until the release
    private var at: CGPoint?                    // the pointer, during a press on the window
    private var moved = false                   // the window, since the press
    private var waiting: [(Event, UInt64)] = [] // to be written when it moves

    init(isDown: @escaping () -> Bool, pointer: @escaping () -> CGPoint, place: @escaping () -> CGRect?,
         write: @escaping (Event, UInt64) -> Void) {
        self.isDown = isDown
        self.pointer = pointer
        self.place = place
        self.write = write
    }

    /// Returns how far the window went, in points, when a drag of it ends.
    mutating func step(at time: UInt64) -> Double? {
        let before = down
        down = isDown()
        if ticks % 4 == 0 || down != before, let box = place(), box != last {
            last = box
            write(Event(e: "window", x: box.minX, y: box.minY, w: box.width, h: box.height), time)
            if grabbed != nil {
                moved = true
                for (event, time) in waiting { write(event, time) }
                waiting = []
            }
        }
        ticks += 1
        let pressed = down && !before
        guard pressed || grabbed != nil, let last else { return nil }
        let point = pointer()
        if pressed {
            guard last.contains(point) else { return nil }
            grabbed = last
            presses += 1
        }
        if point != at || !down {
            at = point
            let event = Event(e: "mouse", x: point.x, y: point.y, down: down)
            if moved { write(event, time) } else { waiting.append((event, time)) }
        }
        guard !down, let from = grabbed else { return nil }
        defer { (grabbed, at, moved, waiting) = (nil, nil, false, []) }
        return moved ? Double(hypot(last.minX - from.minX, last.minY - from.minY)) : nil
    }
}

/// Follows one of this app's windows a thousand times a second.
final class Sampler: Sendable {
    /// How far the window went, in points, each time it was dragged. Ends when
    /// nobody has taken hold of it for two minutes.
    let releases: AsyncStream<Double>
    private let state = OSAllocatedUnfairLock(initialState: (presses: 0, stopped: false))

    var presses: Int { state.withLock { $0.presses } }

    init(window: CGWindowID, recording: Recording) {
        let (stream, continuation) = AsyncStream.makeStream(of: Double.self)
        releases = stream
        let thread = Thread { [state] in
            var follower = Follower(
                isDown: { CGEventSource.buttonState(.combinedSessionState, button: .left) },
                pointer: { CGEvent(source: nil)?.location ?? .zero },
                place: { Self.bounds(of: window) },
                write: { recording.event($0, at: $1) })
            var next = now()
            var used = next
            while !state.withLock({ $0.stopped }), next < used + 120_000_000_000 {
                let presses = follower.presses
                if let distance = follower.step(at: now()) { continuation.yield(distance) }
                if follower.presses != presses {
                    used = next
                    state.withLock { [presses = follower.presses] in $0.presses = presses }
                }
                next += 1_000_000
                let ahead = Int64(next) - Int64(now())
                if ahead > 0 { usleep(UInt32(ahead / 1000)) }
            }
            continuation.finish()
        }
        thread.qualityOfService = .userInteractive
        thread.start()
    }

    func stop() { state.withLock { $0.stopped = true } }

    private static func bounds(of window: CGWindowID) -> CGRect? {
        let list = CGWindowListCopyWindowInfo([.optionIncludingWindow], window) as? [[String: Any]]
        guard let bounds = list?.first?[kCGWindowBounds as String] as? NSDictionary else { return nil }
        return CGRect(dictionaryRepresentation: bounds)
    }
}
