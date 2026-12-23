import CoreGraphics
import Darwin
import Foundation
import notify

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

    /// The four numbers in one notify state; nil when one does not fit.
    var packed: UInt64? {
        guard let w = UInt16(exactly: width), let h = UInt16(exactly: height),
              let x = UInt16(exactly: borderX), let y = UInt16(exactly: borderY) else { return nil }
        return UInt64(w) << 48 | UInt64(h) << 32 | UInt64(x) << 16 | UInt64(y)
    }

    /// nil when `packed` is not an area (0: nothing was announced).
    init?(packed: UInt64) {
        func part(_ shift: UInt64) -> Int { Int(packed >> shift & 0xffff) }
        guard part(48) > 2 * part(16), part(32) > 2 * part(0) else { return nil }
        width = part(48)
        height = part(32)
        borderX = part(16)
        borderY = part(0)
    }
}

/// Carries the PictureArea from the process that captures to the one that
/// sends input: a Darwin notify state, like InputSignal, so nothing changes on
/// the wire. The name is per user, which notifyd enforces, and per address the
/// host listens on, which its control and its video service share. So do two
/// hosts on one address (JerisLink Support's and one that listens on
/// 127.0.0.1): the capture that started last counts for both. That is right as
/// long as they encode the display at the same size.
final class PictureAreaSignal: @unchecked Sendable {
    static func name(bindIP: String, uid: uid_t = getuid()) -> String {
        "user.uid.\(uid).com.jerislink.host.picture-area.\(bindIP)"
    }

    private let name: String
    private let token: Int32?
    private let lock = NSLock()
    private var area: PictureArea?

    /// `name`: self-tests use their own.
    init(name: String) {
        var t: Int32 = 0
        token = notify_register_check(name, &t) == 0 ? t : nil
        self.name = name
    }

    convenience init(bindIP: String) { self.init(name: Self.name(bindIP: bindIP)) }

    deinit { if let token { _ = notify_cancel(token) } }

    /// Capture side, at every capture start. The state is set before the post,
    /// so who sees the post reads this area or a newer one.
    func announce(_ area: PictureArea) -> Bool {
        guard let token, let packed = area.packed else { return false }
        return notify_set_state(token, packed) == 0 && notify_post(name) == 0
    }

    /// Input side, for every position: a look at shared memory, and a call to
    /// notifyd only after an announcement. nil: nothing was announced (a video
    /// service from before this), positions go on as they came.
    func latest() -> PictureArea? {
        guard let token else { return nil }
        lock.lock(); defer { lock.unlock() }
        var changed: Int32 = 0
        var state: UInt64 = 0
        if notify_check(token, &changed) == 0, changed != 0, notify_get_state(token, &state) == 0 {
            area = PictureArea(packed: state)
        }
        return area
    }
}
