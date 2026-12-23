import AppKit

/// What the analysis looks for. Lengths in points, colours as red, green, blue.
enum Look {
    struct Patch: Encodable { var colour: [Int], x: Double, y: Double }

    static let mark = 40.0                      // side of the square in the drag window
    static let magenta = [255, 0, 255]
    static let backdrop = [50, 72, 108]         // plain: a gradient would make the files ten times larger
    static let caret = [0, 122, 255]
    static let caretWidth = 2.0

    /// The middles of four squares on a backdrop of this size. They show that
    /// the picture is the right one.
    static func patches(_ size: NSSize) -> [Patch] {
        [([255, 0, 0], 0.02, 0.1), ([0, 255, 0], 0.98, 0.1), ([0, 0, 255], 0.02, 0.95), ([255, 255, 0], 0.98, 0.95)].map {
            Patch(colour: $0.0, x: size.width * $0.1, y: size.height * $0.2)
        }
    }

    static func colour(_ c: [Int]) -> NSColor {
        NSColor(srgbRed: Double(c[0]) / 255, green: Double(c[1]) / 255, blue: Double(c[2]) / 255, alpha: 1)
    }
}

/// Covers the whole screen, so that nothing else is behind the test windows.
final class Backdrop: NSView {
    var label = "" { didSet { needsDisplay = true } }
    var labelAt = CGPoint.zero                  // its middle
    var target: (n: Int, box: CGRect)? { didSet { needsDisplay = true } }
    /// Where a small square moves up and down, one step in every screen
    /// refresh, so that there is always a new picture.
    var track: NSRect? {
        didSet {
            link?.invalidate()
            link = track == nil ? nil : displayLink(target: self, selector: #selector(step))
            link?.add(to: .main, forMode: .common)
            needsDisplay = true
        }
    }
    private var link: CADisplayLink?
    private var square = NSRect.zero { didSet { for box in [oldValue, square] { setNeedsDisplay(box) } } }

    override var isFlipped: Bool { true }

    @objc private func step(_ link: CADisplayLink) {
        guard let track else { return }
        let way = (track.height - track.width) * (1 + sin(link.timestamp * 6)) / 2
        square = NSRect(x: track.minX, y: track.minY + way, width: track.width, height: track.width)
    }

    override func draw(_ dirty: NSRect) {
        Look.colour(Look.backdrop).setFill()
        bounds.fill()
        Look.colour([95, 120, 155]).setFill()
        for x in stride(from: 63.0, to: bounds.width, by: 63) { NSRect(x: x, y: 0, width: 1, height: bounds.height).fill() }
        for y in stride(from: 63.0, to: bounds.height, by: 63) { NSRect(x: 0, y: y, width: bounds.width, height: 1).fill() }
        for patch in Look.patches(bounds.size) {
            Look.colour(patch.colour).setFill()
            NSRect(x: patch.x - 10, y: patch.y - 10, width: 20, height: 20).fill()
        }
        if track != nil {
            NSColor.white.setFill()
            square.fill()
        }
        if let target {
            Look.colour([80, 230, 120]).setStroke()
            let outline = NSBezierPath(rect: target.box.insetBy(dx: 2, dy: 2))
            outline.lineWidth = 4
            outline.stroke()
            write("\(target.n)", size: 60, middle: CGPoint(x: target.box.midX, y: target.box.midY))
        }
        write(label, size: 22, middle: CGPoint(x: labelAt.x, y: labelAt.y - 8))
        write("撳 Esc 就停。轉去第二個 app 都會停。", size: 12, middle: CGPoint(x: labelAt.x, y: labelAt.y + 15))
    }

    private func write(_ text: String, size: Double, middle: CGPoint) {
        let line = NSAttributedString(string: text, attributes: [
            .font: NSFont.systemFont(ofSize: size, weight: .semibold), .foregroundColor: NSColor.white,
        ])
        line.draw(at: CGPoint(x: middle.x - line.size().width / 2, y: middle.y - line.size().height / 2))
    }
}

/// What the drag window shows: the square, and some text.
final class DragContent: NSView {
    static let size = NSSize(width: 560, height: 360)
    static let mark = CGPoint(x: 40, y: 40)     // its corner, from the top left

    override var isFlipped: Bool { true }

    override func draw(_ dirty: NSRect) {
        NSColor.white.setFill()
        bounds.fill()
        Look.colour(Look.magenta).setFill()
        NSRect(x: Self.mark.x, y: Self.mark.y, width: Look.mark, height: Look.mark).fill()
        let text = (1 ... 5).map { "Line \($0): the quick brown fox jumps over the lazy dog." }.joined(separator: "\n")
        text.draw(at: CGPoint(x: 110, y: 36), withAttributes: [.font: NSFont.systemFont(ofSize: 15), .foregroundColor: NSColor.black])
    }
}

/// A long document to scroll by hand.
final class Reader: NSScrollView {
    /// Told how far down the view is, in points, after every move.
    var scrolled: (Double) -> Void = { _ in }

    init(size: NSSize) {
        super.init(frame: NSRect(origin: .zero, size: size))
        let text = NSTextView(usingTextLayoutManager: false)
        text.frame = NSRect(origin: .zero, size: size)
        text.isVerticallyResizable = true
        text.maxSize = NSSize(width: size.width, height: .greatestFiniteMagnitude)
        text.textContainerInset = NSSize(width: 20, height: 20)
        text.string = (1 ... 400).map {
            "\($0). The quick brown fox jumps over the lazy dog, again and again. " + String(repeating: "Lorem ipsum. ", count: $0 % 7)
        }.joined(separator: "\n")
        text.font = .systemFont(ofSize: 15)
        text.isEditable = false
        text.isSelectable = false
        hasVerticalScroller = true
        documentView = text
        contentView.postsBoundsChangedNotifications = true
        NotificationCenter.default.addObserver(self, selector: #selector(moved), name: NSView.boundsDidChangeNotification, object: contentView)
    }

    required init?(coder: NSCoder) { nil }

    @objc private func moved() { scrolled(contentView.bounds.minY) }
}

/// A test window.
final class StageWindow: NSWindow {
    convenience init(_ content: NSView, title: String) {
        self.init(contentRect: NSRect(origin: .zero, size: content.frame.size), styleMask: [.titled], backing: .buffered, defer: false)
        self.title = title
        contentView = content
        level = .floating                       // stays in front when the backdrop is clicked
        isReleasedWhenClosed = false
        animationBehavior = .none
    }

    override func keyDown(with event: NSEvent) {}   // without a beep

    var titleHeight: Double { frame.height - contentRect(forFrameRect: frame).height }
}

/// Ends a recording when Esc is pressed in any window of this app, and when the
/// keyboard goes somewhere else, where Esc would not arrive.
@MainActor final class Brake: NSObject {
    private let stop: (_ why: String) -> Void
    private var monitor: Any?

    init(_ stop: @escaping (_ why: String) -> Void) {
        self.stop = stop
        super.init()
        monitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard event.keyCode == 53 else { return event }
            self?.pull("撳咗 Esc")
            return nil
        }
        let center = NotificationCenter.default
        center.addObserver(self, selector: #selector(appLeft), name: NSApplication.didResignActiveNotification, object: nil)
        center.addObserver(self, selector: #selector(keysLeft(_:)), name: NSWindow.didResignKeyNotification, object: nil)
    }

    func disarm() {
        if let monitor { NSEvent.removeMonitor(monitor) }
        monitor = nil
        NotificationCenter.default.removeObserver(self)
    }

    private func pull(_ why: String) {
        disarm()
        stop(why)
    }

    @objc private func appLeft() { pull("第二個 app 去咗前面") }

    /// Between two test windows there is a moment when none has the keyboard.
    @objc private func keysLeft(_ note: Notification) {
        guard note.object is StageWindow else { return }
        DispatchQueue.main.async { [self] in
            if monitor != nil, NSApp.keyWindow == nil { pull("測試視窗收唔到鍵盤") }
        }
    }
}
