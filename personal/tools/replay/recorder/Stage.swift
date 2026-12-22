import AppKit

/// What the analysis looks for. Lengths in points, colours as red, green, blue.
enum Look {
    struct Patch: Encodable { var colour: [Int], x: Double, y: Double }

    static let mark = 40.0                      // side of the square in the drag window
    static let magenta = [255, 0, 255]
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
    /// Keeps a small square moving, one step in every screen refresh.
    var moving = false {
        didSet {
            link?.invalidate()
            link = moving ? displayLink(target: self, selector: #selector(step)) : nil
            link?.add(to: .main, forMode: .common)
        }
    }
    private var link: CADisplayLink?
    private var square = 0.0 { didSet { for x in [oldValue, square] { setNeedsDisplay(box(x)) } } }

    override var isFlipped: Bool { true }

    @objc private func step(_ link: CADisplayLink) { square = 200 * (1 + sin(link.timestamp * 3)) }

    private func box(_ x: Double) -> NSRect { NSRect(x: 100 + x, y: 100, width: 20, height: 20) }

    override func draw(_ dirty: NSRect) {
        Look.colour([50, 72, 108]).setFill()    // plain: a gradient would make the files ten times larger
        bounds.fill()
        Look.colour([95, 120, 155]).setFill()
        for x in stride(from: 63.0, to: bounds.width, by: 63) { NSRect(x: x, y: 0, width: 1, height: bounds.height).fill() }
        for y in stride(from: 63.0, to: bounds.height, by: 63) { NSRect(x: 0, y: y, width: bounds.width, height: 1).fill() }
        for patch in Look.patches(bounds.size) {
            Look.colour(patch.colour).setFill()
            NSRect(x: patch.x - 10, y: patch.y - 10, width: 20, height: 20).fill()
        }
        if moving {
            NSColor.white.setFill()
            box(square).fill()
        }
        if let target {
            Look.colour([80, 230, 120]).setStroke()
            let outline = NSBezierPath(rect: target.box.insetBy(dx: 2, dy: 2))
            outline.lineWidth = 4
            outline.stroke()
            write("\(target.n)", size: 60, middle: CGPoint(x: target.box.midX, y: target.box.midY))
        }
        write(label, size: 22, middle: labelAt)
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

/// A test window. Esc stops the recording; only this window's own keys arrive here.
final class StageWindow: NSWindow {
    var stop: () -> Void = {}

    convenience init(_ content: NSView, title: String) {
        self.init(contentRect: NSRect(origin: .zero, size: content.frame.size), styleMask: [.titled], backing: .buffered, defer: false)
        self.title = title
        contentView = content
        level = .floating                       // stays in front when the backdrop is clicked
        isReleasedWhenClosed = false
        animationBehavior = .none
    }

    override func keyDown(with event: NSEvent) { if event.keyCode == 53 { stop() } }

    var titleHeight: Double { frame.height - contentRect(forFrameRect: frame).height }
}
