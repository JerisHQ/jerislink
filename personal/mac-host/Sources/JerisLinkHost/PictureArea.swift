import CoreGraphics
import Foundation

/// Where the display's picture is inside the encoded frame.
///
/// The encoded size is a multiple of 16 both ways, so its shape can differ a
/// little from the display's. The picture keeps its shape and a border fills
/// the rest: 1920x1080 in 1920x1088 has 4 rows above it and 4 below. A viewer
/// sends pointer positions over the whole frame, border included, and the
/// input helper spreads what it gets over the whole display. `onDisplay`
/// converts one into the other; without it the pointer is off by the border at
/// the edges.
///
/// Apple does not document where ScreenCaptureKit puts a picture that does not
/// fill the frame. ScreenCaptureHost therefore asks for this place whenever
/// there is a border, so the picture and the pointer use the same numbers.
struct PictureArea: Equatable, Sendable {
    /// The encoded frame, in pixels.
    let width: Int
    let height: Int
    /// Pixels left and right of the picture, and above and below it.
    let borderX: Int
    let borderY: Int

    /// The largest area with the display's shape, in the middle of the frame,
    /// to the nearest whole pixel.
    init(displayWidth: Int, displayHeight: Int, width: Int, height: Int) {
        func border(_ size: Int, picture: Double) -> Int {
            max(0, min((size - 1) / 2, Int(((Double(size) - picture) / 2).rounded())))
        }
        self.width = width
        self.height = height
        guard displayWidth > 0, displayHeight > 0, width > 0, height > 0 else {
            borderX = 0
            borderY = 0
            return
        }
        let shape = Double(displayWidth) / Double(displayHeight)
        borderX = border(width, picture: Double(height) * shape)
        borderY = border(height, picture: Double(width) / shape)
    }

    /// An area as another process announced it (SessionLinkWire); nil when no
    /// picture is left between the borders.
    init?(width: Int, height: Int, borderX: Int, borderY: Int) {
        guard borderX >= 0, borderY >= 0, width > 2 * borderX, height > 2 * borderY else { return nil }
        self.width = width
        self.height = height
        self.borderX = borderX
        self.borderY = borderY
    }

    var hasBorder: Bool { borderX > 0 || borderY > 0 }

    /// Whether the picture of a display of this size goes to the same place.
    func holds(displayWidth: Int, displayHeight: Int) -> Bool {
        self == PictureArea(displayWidth: displayWidth, displayHeight: displayHeight, width: width, height: height)
    }

    /// The picture, in pixels of the frame.
    var rect: CGRect {
        CGRect(x: borderX, y: borderY, width: width - 2 * borderX, height: height - 2 * borderY)
    }

    /// A viewer's position (0...65535 from the first to the last pixel of the
    /// frame) as one on the display. In the border it is the nearest edge of
    /// the picture. Along an axis without a border it stays as it is.
    func onDisplay(_ at: InputHelperClient.NormalizedPoint) -> InputHelperClient.NormalizedPoint {
        func along(_ n: UInt16, size: Int, border: Int) -> UInt16 {
            guard border > 0 else { return n }
            let pixel = Double(n) / 65535 * Double(size - 1) - Double(border)
            let last = Double(max(1, size - 2 * border - 1))
            return UInt16((max(0, min(1, pixel / last)) * 65535).rounded())
        }
        return .init(nx: along(at.nx, size: width, border: borderX), ny: along(at.ny, size: height, border: borderY))
    }

    /// For the logs: "1920x1080 at 0,4 in 1920x1088".
    var text: String {
        "\(width - 2 * borderX)x\(height - 2 * borderY) at \(borderX),\(borderY) in \(width)x\(height)"
    }
}

/// The area this process converts pointer positions with. A process that
/// captures sets its own; a control service, which gets clicks, scrolls and
/// moves over TCP, has the one its video service announces over the session
/// link. So hosts on one address do not see each other's. nil: no capture is
/// known to have sent a frame, positions go on as they came.
final class PictureAreaInUse: @unchecked Sendable {
    private let lock = NSLock()
    private var area: PictureArea?

    func set(_ new: PictureArea?) {
        lock.lock()
        let changed = new != area
        area = new
        lock.unlock()
        guard changed else { return }
        print("Picture area: \(new?.text ?? "none, pointer positions go on as they came")")
        fflush(stdout)
    }

    /// Input side, for every position.
    func latest() -> PictureArea? {
        lock.lock(); defer { lock.unlock() }
        return area
    }
}

/// Ties the area to the capture it belongs to. It counts from the moment the
/// capture's first frame is on its way to the viewer until the capture ends;
/// before that the viewer still shows the picture of the capture before.
///
/// A restart for a new display mode calls `begin` without `end`, so that the
/// old area holds until the first new frame. Every other end (the start
/// failed, the viewer left, ScreenCaptureKit stopped) withdraws it.
final class CapturedPicture: @unchecked Sendable {
    private let lock = NSLock()
    private let publish: @Sendable (PictureArea?) -> Void
    private var capture: UInt64 = 0
    /// The current capture's; nil once it ended.
    private var area: PictureArea?

    /// `publish` runs under the lock, so its calls keep their order.
    init(publish: @escaping @Sendable (PictureArea?) -> Void) { self.publish = publish }

    /// Before a capture starts. The number names it below; calls with an
    /// older capture's number do nothing.
    func begin(_ area: PictureArea) -> UInt64 {
        lock.lock(); defer { lock.unlock() }
        capture &+= 1
        self.area = area
        return capture
    }

    func firstFrameSent(_ capture: UInt64) {
        lock.lock(); defer { lock.unlock() }
        guard capture == self.capture, let area else { return }
        publish(area)
    }

    func end(_ capture: UInt64) {
        lock.lock(); defer { lock.unlock() }
        guard capture == self.capture, area != nil else { return }
        area = nil
        publish(nil)
    }
}
