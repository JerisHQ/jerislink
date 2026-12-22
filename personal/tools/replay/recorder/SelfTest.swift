import AppKit
import ScreenCaptureKit

/// Writes a recording without a screen: the same views, drawn off screen, on a
/// made-up clock, with delays the analysis has to find. It starts no capture,
/// asks for no permission and shows nothing.
@MainActor final class SelfTest {
    private let points = NSSize(width: 1008, height: 567)
    private let scale = 1920.0 / 1008
    private let menuBar = 24.0
    private let title = 28.0
    private let meta: Meta
    private let recording: Recording
    private let picture = CGContext(
        data: nil, width: 1920, height: 1080, bitsPerComponent: 8, bytesPerRow: 0, space: CGColorSpace(name: CGColorSpace.sRGB)!,
        bitmapInfo: CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue)!
    private let whole = CGRect(x: 0, y: 0, width: 1920, height: 1080)
    private var backdrop: CGImage!
    private var time = 0.0                      // seconds
    /// The drag window with its title bar.
    private var size: NSSize { NSSize(width: DragContent.size.width, height: DragContent.size.height + title) }

    init(folder: URL) throws {
        meta = Meta(kind: "selftest", stream: [1920, 1080], scale: scale, menuBar: menuBar, title: title,
                    patches: Look.patches(points), display: "none")
        recording = try Recording(folder: folder, meta: meta, start: 0)
        picture.interpolationQuality = .high
        picture.draw(image(of: Backdrop(frame: NSRect(origin: .zero, size: points))), in: whole)
        backdrop = picture.makeImage()!
    }

    func run() throws {
        try readBack()
        try drag()
        try takeBack()
        try scroll()
        for document in Typist.Document.allCases { try type(document) }
        try switchFilter()
        try recording.finish(complete: true)
        if let problem = recording.problem { throw Problem(problem) }
    }

    /// What ScreenCaptureKit attaches to a frame, put on one by hand.
    private func readBack() throws {
        var pixels: CVPixelBuffer?
        CVPixelBufferCreate(nil, 16, 16, kCVPixelFormatType_32BGRA, nil, &pixels)
        var format: CMVideoFormatDescription?
        CMVideoFormatDescriptionCreateForImageBuffer(allocator: nil, imageBuffer: pixels!, formatDescriptionOut: &format)
        var timing = CMSampleTimingInfo(duration: .invalid, presentationTimeStamp: .zero, decodeTimeStamp: .invalid)
        var buffer: CMSampleBuffer?
        CMSampleBufferCreateReadyWithImageBuffer(
            allocator: nil, imageBuffer: pixels!, formatDescription: format!, sampleTiming: &timing, sampleBufferOut: &buffer)
        let list = CMSampleBufferGetSampleAttachmentsArray(buffer!, createIfNecessary: true)! as NSArray
        let info = list[0] as! NSMutableDictionary
        let area = CGRect(x: 10, y: 20, width: 30, height: 40)
        info[SCStreamFrameInfo.displayTime.rawValue] = mach_absolute_time()
        info[SCStreamFrameInfo.dirtyRects.rawValue] = [NSValue(rect: area)]
        info[SCStreamFrameInfo.contentRect.rawValue] = area.dictionaryRepresentation
        info[SCStreamFrameInfo.contentScale.rawValue] = 0.5
        info[SCStreamFrameInfo.scaleFactor.rawValue] = 2.0
        info[SCStreamFrameInfo.status.rawValue] = SCFrameStatus.idle.rawValue
        guard FrameInfo(buffer!) == nil else { throw Problem("an idle frame counts as new") }
        info[SCStreamFrameInfo.status.rawValue] = SCFrameStatus.complete.rawValue
        guard let read = FrameInfo(buffer!), read.dirty == [area], read.content == [10, 20, 30, 40, 0.5, 2],
              now() - read.shown < 1_000_000_000 else { throw Problem("frame information read wrongly") }
    }

    /// A scene that is given up leaves the finished ones as they are. When
    /// there are none, the folder goes too.
    private func takeBack() throws {
        func there(_ url: URL) -> Bool { FileManager.default.fileExists(atPath: url.path) }
        try recording.begin("given-up")
        try recording.discard()
        guard !there(recording.folder.appendingPathComponent("given-up.pixels")), there(recording.folder.appendingPathComponent("drag.pixels")) else {
            throw Problem("giving up a scene removed too little or too much")
        }
        let empty = try Recording(folder: recording.folder.appendingPathComponent("empty"), meta: meta)
        try empty.begin("given-up")
        try empty.discard()
        if there(empty.folder) { throw Problem("the folder of an empty recording is still there") }
    }

    // MARK: scenes

    /// 20 drags. The window follows the pointer 33 ms later, stops under the
    /// menu bar, and once moves by itself after the release.
    private func drag() throws {
        let content = image(of: DragContent(frame: NSRect(origin: .zero, size: DragContent.size)))
        var place = CGPoint(x: 224, y: 100)
        var shown: CGPoint?
        func show(_ t: Double) {
            if shown == place { return }
            let old = shown ?? place
            shown = place
            frame(at: t, dirty: [CGRect(origin: old, size: size), CGRect(origin: place, size: size)]) { box, fill in
                window(content, at: place, box, fill)
            }
        }
        func note(_ mouse: CGPoint, _ down: Bool) { recording.event(Event(e: "mouse", x: mouse.x, y: mouse.y, down: down), at: nanos(time)) }
        try recording.begin("drag")
        show(time)
        noteWindow(at: place)
        for (n, target) in Show.targets.enumerated() {
            let up = n % 5 == 2                 // the pointer goes on into the menu bar
            let to = CGPoint(x: (target.x * (points.width - size.width)).rounded(),
                             y: (menuBar + (up ? 0 : target.y) * (points.height - menuBar - size.height)).rounded())
            recording.event(Event(e: "target", n: n + 1, box: [to.x, to.y, size.width, size.height]), at: nanos(time))
            time += 0.4
            let from = place
            let grab = CGPoint(x: from.x + 200.25, y: from.y + 9.5)
            let lift = up ? 20.0 : 0
            let long = 500 + 20 * n             // ms
            func mouse(_ t: Double) -> CGPoint {
                let u = min(1, max(0, t * 1000 / Double(long)))
                let part = u * u * (3 - 2 * u)
                return CGPoint(x: grab.x + part * (to.x - from.x), y: grab.y + part * (to.y - lift - from.y))
            }
            let start = time
            note(grab, true)
            var next = (start * 60).rounded(.up) / 60
            for ms in 1 ... long + 100 {
                time = start + Double(ms) / 1000
                if ms <= long { note(mouse(Double(ms) / 1000), ms < long) }
                if time >= next {
                    let at = mouse(next - start - 0.033)
                    place = CGPoint(x: ((from.x + at.x - grab.x) * 2).rounded() / 2,
                                    y: max(menuBar, ((from.y + at.y - grab.y) * 2).rounded() / 2))
                    show(next)
                    next += 1.0 / 60
                }
            }
            if n == 6 {
                for _ in 1 ... 3 {
                    place.x += 4
                    time += 0.017
                    show(time)
                }
            }
            noteWindow(at: place)
            time += 0.5
        }
        try end()
    }

    /// 3 seconds at a steady 900 points a second.
    private func scroll() throws {
        let reader = Reader(size: NSSize(width: 800, height: 440))
        try recording.begin("scroll", storeEvery: 4)
        let area = CGRect(x: 104, y: 60, width: 800, height: 440)
        for n in 0 ..< 180 {
            if n > 0 {
                reader.contentView.scroll(to: NSPoint(x: 0, y: 15 * n))
                recording.event(Event(e: "scroll", y: reader.contentView.bounds.minY, view: 440), at: nanos(time))
            }
            time += 1.0 / 60
            let image = image(of: reader)
            frame(at: time, dirty: [area]) { box, _ in box(image, area) }
        }
        try end()
    }

    /// Every change is on the screen in the refresh after the next.
    private func type(_ document: Typist.Document) throws {
        let typist = try Typist(document, size: NSSize(width: 800, height: 440))
        let area = CGRect(x: 104, y: 60, width: 800, height: 440)
        let onScreen = { (box: [Double]) in [box[0] + area.minX, box[1] + area.minY] + box[2...] }
        func show() {
            let image = image(of: typist.view)
            frame(at: ((time * 60).rounded(.up) + 1) / 60, dirty: [area]) { box, _ in box(image, area) }
        }
        try recording.begin("typing-\(document.rawValue)")
        show()
        time += 0.5
        for (i, key) in typist.keys.enumerated() {
            let due = time + key.gap
            while time + 0.5 < due {
                time += 0.5
                typist.blink()
                show()
            }
            time = due
            let (before, after) = typist.press(key)
            recording.event(Event(e: "key", n: i + 1, key: key.name, before: onScreen(before), after: onScreen(after),
                                  field: onScreen(typist.field)), at: nanos(time))
            show()
        }
        time += 1
        try end()
    }

    /// Gone 20 ms after it was asked for, back after 35 ms.
    private func switchFilter() throws {
        let content = image(of: DragContent(frame: NSRect(origin: .zero, size: DragContent.size)))
        let place = CGPoint(x: 224, y: 92)
        let area = CGRect(origin: place, size: size)
        try recording.begin("filter")
        frame(at: time, dirty: [area]) { box, fill in window(content, at: place, box, fill) }
        for n in 1 ... 40 {
            let there = n % 2 == 0
            time += 0.35
            noteWindow(at: place)
            recording.event(Event(e: "filter", n: n, window: there), at: nanos(time))
            frame(at: time + (there ? 0.034 : 0.019), dirty: [area]) { box, fill in
                if there { window(content, at: place, box, fill) }
            }
        }
        time += 0.35
        try end()
    }

    // MARK: pictures

    private func window(_ content: CGImage, at place: CGPoint, _ box: (CGImage, CGRect) -> Void, _ fill: ([Int], CGRect) -> Void) {
        fill([225, 225, 225], CGRect(x: place.x, y: place.y, width: size.width, height: title))
        box(content, CGRect(x: place.x, y: place.y + title, width: DragContent.size.width, height: DragContent.size.height))
    }

    private func noteWindow(at place: CGPoint) {
        recording.event(Event(e: "window", x: place.x, y: place.y, w: size.width, h: size.height), at: nanos(time))
    }

    private func nanos(_ seconds: Double) -> UInt64 { UInt64(seconds * 1e9) }

    private func end() throws {
        try recording.end(complete: true, at: nanos(time))
        time += 1
    }

    /// One frame: the backdrop, and what `draw` puts on it. Areas in points
    /// from the top left. The callback comes 1 ms after the frame is shown.
    private func frame(at time: Double, dirty: [CGRect], _ draw: ((CGImage, CGRect) -> Void, ([Int], CGRect) -> Void) -> Void) {
        func box(_ area: CGRect) -> CGRect {
            CGRect(x: area.minX * scale, y: 1080 - area.maxY * scale, width: area.width * scale, height: area.height * scale)
        }
        picture.draw(backdrop, in: whole)
        draw({ picture.draw($0, in: box($1)) }, {
            picture.setFillColor(Look.colour($0).cgColor)
            picture.fill(box($1))
        })
        let info = FrameInfo(shown: nanos(time), dirty: dirty.map {
            CGRect(x: $0.minX * scale, y: $0.minY * scale, width: $0.width * scale, height: $0.height * scale)
        }, content: [])
        recording.queue.sync {
            recording.frame(info, callback: nanos(time + 0.001), pixels: picture.data!, rowBytes: picture.bytesPerRow)
        }
    }

    /// A view as a Retina screen would draw it.
    private func image(of view: NSView) -> CGImage {
        let size = view.bounds.size
        let bitmap = NSBitmapImageRep(
            bitmapDataPlanes: nil, pixelsWide: Int(size.width * 2), pixelsHigh: Int(size.height * 2), bitsPerSample: 8, samplesPerPixel: 4,
            hasAlpha: true, isPlanar: false, colorSpaceName: .calibratedRGB, bytesPerRow: 0, bitsPerPixel: 0)!.retagging(with: .sRGB)!
        bitmap.size = size
        view.cacheDisplay(in: view.bounds, to: bitmap)
        return bitmap.cgImage!
    }
}
