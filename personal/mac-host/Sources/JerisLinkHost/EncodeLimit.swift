import Darwin
import Foundation

/// What decides the encoded size for a display, the same for the video service
/// (what it encodes) and the control service (remote_size in the ACK).
struct EncodeLimit: Equatable {
    /// The ceiling every host has; 0 = none.
    var maxPixels = DisplayModeResolver.defaultMaxEncodePixels
    /// video-settings.plist `maxEncodePixels`; nil = not set.
    var lowerCap: Int?

    func streamSize(width: Int, height: Int) -> (width: Int, height: Int) {
        loweredSize(width: width, height: height)
            ?? DisplayModeResolver.streamSize(width: width, height: height, maxPixels: maxPixels)
    }

    /// The largest size within `lowerCap` that is a multiple of 16 both ways
    /// and has exactly the display's aspect ratio. Any other size gets a border
    /// (ScreenCaptureKit keeps the aspect ratio), and the input helper maps the
    /// pointer over the whole picture, border included, so the pointer would be
    /// off at the edges: 14 display pixels for 1920x1072 on 3840x2160.
    ///
    /// nil = the size stays what it is without a lower cap: none set, the cap
    /// lowers nothing, or the aspect ratio has no such size (3456x2234).
    func loweredSize(width: Int, height: Int) -> (width: Int, height: Int)? {
        // Even, as CaptureTarget is: both services must reduce the same ratio.
        let w = width & ~1, h = height & ~1
        guard let lowerCap, lowerCap < DisplayModeResolver.defaultMaxEncodePixels,
              w > 0, h > 0, w * h > lowerCap else { return nil }
        var a = w, b = h
        while b != 0 { (a, b) = (b, a % b) }
        // With the ratio in lowest terms, every 16-aligned size that has it is
        // a whole multiple of this one.
        let unitW = w / a * 16, unitH = h / a * 16
        var steps = Int((Double(lowerCap) / Double(unitW * unitH)).squareRoot())
        while steps > 0, steps * unitW * steps * unitH > lowerCap { steps -= 1 }
        return steps > 0 ? (width: steps * unitW, height: steps * unitH) : nil
    }

    /// For the log: a lower cap that does not change this display's size.
    func unusedCapNote(width: Int, height: Int) -> String? {
        guard let lowerCap, loweredSize(width: width, height: height) == nil else { return nil }
        let fits = lowerCap >= DisplayModeResolver.defaultMaxEncodePixels || width * height <= lowerCap
        return "maxEncodePixels=\(lowerCap) not used for \(width)x\(height): "
            + (fits ? "it lowers nothing" : "no size without a border at this aspect ratio")
    }

    /// One line of the state file.
    var line: String { "v1 \(maxPixels) \(lowerCap.map(String.init) ?? "-")\n" }
}

extension EncodeLimit {
    init?(line: String) {
        guard line.hasSuffix("\n") else { return nil }
        let parts = line.dropLast().split(separator: " ", omittingEmptySubsequences: false)
        guard parts.count == 3, parts[0] == "v1", let maxPixels = Int(parts[1]), maxPixels >= 0 else { return nil }
        if parts[2] == "-" {
            self.init(maxPixels: maxPixels)
        } else {
            guard let cap = Int(parts[2]), PersistedVideoSettings.maxEncodePixelsRange.contains(cap) else { return nil }
            self.init(maxPixels: maxPixels, lowerCap: cap)
        }
    }
}

/// The limit the running video service adopted, for the control service.
///
/// The video service reads video-settings.plist once, at start; the control
/// service answers a viewer at any time after that. When the file changed in
/// between, the ACK must still carry the size that is being encoded, so the
/// video service writes what it adopted to `<video-settings.plist>.adopted`
/// and holds an exclusive flock on it for as long as it runs. The kernel drops
/// the lock when the process ends, however it ends: a file nobody holds is
/// what an earlier video service left behind and is ignored.
///
/// The file is locked and written under another name first, then renamed, so a
/// reader finds either the old file or the complete new one, already locked.
enum VideoEncodeState {
    /// Keeps the lock. Dropping it ends the lock, as the end of the process does.
    final class Holder {
        private let fd: Int32
        fileprivate init(fd: Int32) { self.fd = fd }
        deinit { close(fd) }
    }

    static func path(for settings: URL) -> String { settings.path + ".adopted" }

    static func publish(_ limit: EncodeLimit, for settings: URL) throws -> Holder {
        try FileManager.default.createDirectory(at: settings.deletingLastPathComponent(),
                                                withIntermediateDirectories: true)
        let target = path(for: settings)
        let temporary = "\(target).\(getpid()).tmp"
        unlink(temporary)
        let fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0o600)
        guard fd >= 0 else { throw posixError(errno) }
        let bytes = Array(limit.line.utf8)
        if flock(fd, LOCK_EX | LOCK_NB) == 0, write(fd, bytes, bytes.count) == bytes.count,
           rename(temporary, target) == 0 {
            return Holder(fd: fd)
        }
        let code = errno
        close(fd)
        unlink(temporary)
        throw posixError(code)
    }

    /// nil = no video service holds the file, or it cannot be read.
    static func adopted(for settings: URL) -> EncodeLimit? {
        let fd = open(path(for: settings), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
        guard fd >= 0 else { return nil }
        defer { close(fd) }
        // Getting the lock means nobody else has it; closing gives it back.
        guard flock(fd, LOCK_SH | LOCK_NB) != 0, errno == EWOULDBLOCK else { return nil }
        var buffer = [UInt8](repeating: 0, count: 64)
        let count = read(fd, &buffer, buffer.count)
        guard count > 0 else { return nil }
        return EncodeLimit(line: String(decoding: buffer[..<count], as: UTF8.self))
    }

    private static func posixError(_ code: Int32) -> NSError {
        NSError(domain: NSPOSIXErrorDomain, code: Int(code))
    }
}
