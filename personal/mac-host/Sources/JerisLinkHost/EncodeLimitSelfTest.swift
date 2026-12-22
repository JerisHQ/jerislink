import Darwin
import Foundation

/// `JerisLinkHost --self-test` part for video-settings.plist `maxEncodePixels`:
/// which values count, which sizes they give, and that the ACK carries what the
/// running video service adopted.
enum EncodeLimitSelfTest {
    static func run() -> Int32 {
        var failures = 0
        func expect(_ ok: Bool, _ name: String) {
            print("\(ok ? "PASS" : "FAIL") encode limit: \(name)")
            if !ok { failures += 1 }
        }
        valueChecks(expect)
        sizeChecks(expect)
        let dir = FileManager.default.temporaryDirectory
            .appendingPathComponent("jerislink-encode-limit-\(getpid())", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: dir) }
        do {
            try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
            let plist = dir.appendingPathComponent("video-settings.plist")
            try fileValueChecks(plist, expect)
            try stateChecks(plist, expect)
            try ackChecks(plist, expect)
        } catch {
            expect(false, "test files (\(error))")
        }
        print("encode limit self-test: \(failures == 0 ? "ok" : "\(failures) failed")")
        return failures == 0 ? 0 : 1
    }

    private static let standard = DisplayModeResolver.defaultMaxEncodePixels

    private static func cap(_ value: Any) -> Int? {
        PersistedVideoSettings(dictionary: ["maxEncodePixels": value]).maxEncodePixels
    }

    private static func write(_ plist: URL, cap: Any?, bitrate: Int = 25) throws {
        var dict: [String: Any] = ["codec": "h264", "bitrateMbps": bitrate]
        if let cap { dict["maxEncodePixels"] = cap }
        try PropertyListSerialization.data(fromPropertyList: dict, format: .xml, options: 0)
            .write(to: plist, options: .atomic)
    }

    // MARK: values

    private static func valueChecks(_ expect: (Bool, String) -> Void) {
        let unset = PersistedVideoSettings(dictionary: [:])
        expect(unset.maxEncodePixels == nil && unset.encodeLimit == EncodeLimit()
               && !unset.summary.contains("maxEncodePixels"), "missing key keeps the default")
        for (value, name) in [(2_359_296, "number"), ("2359296", "string"), (2_359_296.0, "whole real")] as [(Any, String)] {
            let set = PersistedVideoSettings(dictionary: ["maxEncodePixels": value])
            expect(set.encodeLimit == EncodeLimit(lowerCap: 2_359_296)
                   && set.summary.hasSuffix(" maxEncodePixels=2359296"), "\(name) is read")
        }
        expect(cap(1280 * 720) == 1280 * 720 && cap(standard) == standard, "both ends of the range are allowed")
        let refused: [Any] = [0, -1, 1280 * 720 - 1, standard + 1, true, "abc", ""]
        expect(refused.allSatisfy { cap($0) == nil }, "out of range or not a number keeps the default")
        // The first, third and fourth would be in the range with the fraction cut off.
        let fractions: [Any] = [Double(standard) + 0.5, Double(1280 * 720) - 0.5, 1280.0 * 720.0 + 0.5, 2_359_296.5,
                                "8294400.5", Double.nan, Double.infinity, 1e300]
        expect(fractions.allSatisfy { cap($0) == nil }, "a number that is not whole is refused, not cut")
        expect(cap(UInt64.max) == nil && cap(Double(UInt64.max) + 1) == nil, "a number beyond Int is refused")
    }

    private static func fileValueChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        func load(_ element: String) throws -> Int? {
            let text = """
            <?xml version="1.0" encoding="UTF-8"?>
            <plist version="1.0"><dict><key>maxEncodePixels</key>\(element)</dict></plist>
            """
            try Data(text.utf8).write(to: plist, options: .atomic)
            return PersistedVideoSettings.load(from: plist).maxEncodePixels
        }
        for (element, want) in [("<integer>8294400</integer>", standard), ("<real>8294400.5</real>", nil),
                                ("<real>2359296.5</real>", nil), ("<integer>8294401</integer>", nil),
                                // 2^64 + 2359296: the low 64 bits are in the range.
                                ("<integer>18446744073711910912</integer>", nil)] as [(String, Int?)] {
            let got = try load(element)
            expect(got == want, "file \(element) -> \(got.map(String.init) ?? "refused")")
        }
    }

    // MARK: sizes

    private static func sizeChecks(_ expect: (Bool, String) -> Void) {
        func plain(_ w: Int, _ h: Int) -> (Int, Int) {
            let s = DisplayModeResolver.streamSize(width: w, height: h, maxPixels: standard)
            return (s.width, s.height)
        }
        // nil: the size without a lower cap.
        let sizes: [(w: Int, h: Int, cap: Int, want: (Int, Int)?)] = [
            (3840, 2160, 2_359_296, (2048, 1152)), (3840, 2160, 3_686_400, (2560, 1440)),
            (3840, 2160, 5_308_416, (3072, 1728)), (3840, 2160, 2_073_600, (1792, 1008)),
            (3840, 2160, 921_600, (1280, 720)), (3840, 2160, standard, nil), (3840, 2160, standard - 1, (3584, 2016)),
            (4352, 2448, 2_359_296, (2048, 1152)), (4032, 2268, 5_308_416, (3072, 1728)),
            (2880, 1800, 2_359_296, (1920, 1200)), (3440, 1440, 3_686_400, (2752, 1152)),
            (1920, 1200, 5_308_416, nil), (1920, 1080, 2_073_600, nil), (3456, 2234, 3_686_400, nil)
        ]
        for s in sizes {
            let limit = EncodeLimit(lowerCap: s.cap)
            let video = limit.streamSize(width: s.w, height: s.h)
            let ack = VideoSettingsController.streamSizeForNegotiation(pixelWidth: s.w, pixelHeight: s.h, limit: limit)
            let want: (Int, Int) = s.want ?? plain(s.w, s.h)
            let videoOk = video.width == want.0 && video.height == want.1
            let ackOk = Int(ack.width) == want.0 && Int(ack.height) == want.1
            let noted = limit.unusedCapNote(width: s.w, height: s.h) != nil
            expect(videoOk && ackOk && noted == (s.want == nil),
                   "\(s.w)x\(s.h) under \(s.cap) px -> \(video.width)x\(video.height), want \(want.0)x\(want.1)")
        }

        // The input helper maps the pointer over the whole picture, so a lower
        // cap must never add a border. Every cap: no border, or the size as it
        // is without the cap.
        var lowered = 0, bad = ""
        for (w, h) in [(3840, 2160), (4352, 2448), (5120, 2880), (5120, 2160), (3440, 1440), (2880, 1800),
                       (3456, 2234), (3024, 1964), (2560, 1440), (1920, 1080), (1366, 768)] {
            for cap in stride(from: 1280 * 720, through: standard, by: 4_999) {
                let got = EncodeLimit(lowerCap: cap).streamSize(width: w, height: h)
                let old = plain(w, h)
                if got.width == old.0 && got.height == old.1 { continue }
                lowered += 1
                let fits = got.width * got.height <= cap && got.width % 16 == 0 && got.height % 16 == 0
                if !fits || got.width * h != got.height * w { bad = " \(w)x\(h) under \(cap) -> \(got)" }
            }
        }
        expect(lowered > 5_000 && bad.isEmpty, "a lower cap never adds a border (\(lowered) sizes)\(bad)")

        var same = true
        for (w, h) in [(3840, 2160), (4352, 2448), (2880, 1800), (1920, 1080), (3456, 2234)] {
            let got = EncodeLimit().streamSize(width: w, height: h), old = plain(w, h)
            same = same && got.width == old.0 && got.height == old.1
        }
        expect(same && EncodeLimit().unusedCapNote(width: 3840, height: 2160) == nil,
               "without the key the size is what it was")
    }

    // MARK: the adopted limit

    private static func stateChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        let limits = [EncodeLimit(), EncodeLimit(lowerCap: 2_359_296), EncodeLimit(maxPixels: 0)]
        expect(limits.allSatisfy { EncodeLimit(line: $0.line) == $0 }, "state line round trip")
        let malformed = ["", "\n", "v1 8294400", "v1 8294400 -", "v2 8294400 -\n", "v1 x -\n", "v1 -1 -\n",
                         "v1 8294400 1\n", "v1 8294400 2359296.5\n", "v1 8294400 -\n\n"]
        expect(malformed.allSatisfy { EncodeLimit(line: $0) == nil }, "malformed state lines are refused")

        let path = VideoEncodeState.path(for: plist)
        expect(VideoEncodeState.adopted(for: plist) == nil, "no state file: nothing adopted")
        var first: VideoEncodeState.Holder? = try VideoEncodeState.publish(limits[1], for: plist)
        let mode = try FileManager.default.attributesOfItem(atPath: path)[.posixPermissions] as? Int
        let names = try FileManager.default.contentsOfDirectory(atPath: plist.deletingLastPathComponent().path)
        expect(VideoEncodeState.adopted(for: plist) == limits[1] && VideoEncodeState.adopted(for: plist) == limits[1],
               "a running service's limit is read, and reading leaves it alone")
        expect(mode == 0o600 && !names.contains { $0.hasSuffix(".tmp") }, "state file is private, no temporary file left")

        // A child (the display mode probe) must not keep the lock.
        let child = Process()
        child.executableURL = URL(fileURLWithPath: "/bin/sleep")
        child.arguments = ["30"]
        try child.run()
        withExtendedLifetime(first) {}
        first = nil
        expect(child.isRunning && VideoEncodeState.adopted(for: plist) == nil && FileManager.default.fileExists(atPath: path),
               "the file an ended service left is ignored, also while a child of it runs")
        child.terminate()
        child.waitUntilExit()

        var older: VideoEncodeState.Holder? = try VideoEncodeState.publish(limits[1], for: plist)
        var newer: VideoEncodeState.Holder? = try VideoEncodeState.publish(limits[0], for: plist)
        withExtendedLifetime(older) {}
        older = nil
        expect(VideoEncodeState.adopted(for: plist) == limits[0], "the newest service counts when an older one ends late")
        withExtendedLifetime(newer) {}
        newer = nil
        expect(VideoEncodeState.adopted(for: plist) == nil, "nothing adopted once both ended")
    }

    /// The video service as the ACK sees it: reads the file when it starts,
    /// keeps that, and lets go when it ends.
    private final class RunningService {
        let limit: EncodeLimit
        private let state: VideoEncodeState.Holder
        init(_ plist: URL) throws {
            limit = PersistedVideoSettings.load(from: plist).encodeLimit
            state = try VideoEncodeState.publish(limit, for: plist)
        }
        var size: String {
            let s = limit.streamSize(width: 3840, height: 2160)
            return "\(s.width)x\(s.height)"
        }
    }

    private static func ackChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        var restarts = 0
        var restartWorks = true
        let controller = VideoSettingsController(fileURL: plist, restart: { restarts += 1; return restartWorks },
                                                 mainDisplay: { (width: 3840, height: 2160) })
        func size(_ ack: VideoSettingsAck) -> String {
            ack.status == 0 && ack.flags & 0x08 != 0 ? "\(ack.framebufferWidth)x\(ack.framebufferHeight)" : "none"
        }
        /// The viewer connects with the codec and bitrate already in the file:
        /// remote_size, "" when the two kinds of ACK differ.
        func connect() -> String {
            let applied = size(controller.apply(request: [1, 1, 0x03, 0, 0, 25]))
            return applied == size(controller.currentAck(ignored: true)) ? applied : ""
        }

        let edits: [(name: String, from: Any?, to: Any?, before: String, after: String)] = [
            ("cap changed", 3_686_400, 2_359_296, "2560x1440", "2048x1152"),
            ("cap removed", 3_686_400, nil, "2560x1440", "3840x2160"),
            ("cap made invalid", 3_686_400, 8_294_400.5, "2560x1440", "3840x2160"),
            ("cap added", nil, 3_686_400, "3840x2160", "2560x1440")
        ]
        for e in edits {
            try write(plist, cap: e.from)
            var service: RunningService? = try RunningService(plist)
            let started = connect()
            try write(plist, cap: e.to)
            let edited = connect()
            expect(started == e.before && edited == e.before && service?.size == e.before && restarts == 0,
                   "\(e.name), viewer reconnects first: ACK \(edited), video \(service?.size ?? "-"), want \(e.before)")
            service = nil
            let between = connect()
            service = try RunningService(plist)
            let after = connect()
            expect(between == e.after && after == e.after && service?.size == e.after && restarts == 0,
                   "\(e.name), video service restarted: ACK \(between) while it starts, then \(after), "
                   + "video \(service?.size ?? "-"), want \(e.after)")
            service = nil
        }

        // The viewer changes the bitrate after an edit: the restart makes the
        // file count, even if the old service has not let go yet.
        try write(plist, cap: 3_686_400)
        var service: RunningService? = try RunningService(plist)
        try write(plist, cap: 2_359_296)
        let restarted = size(controller.apply(request: [1, 1, 0x03, 0, 0, 20]))
        let kept = PersistedVideoSettings.load(from: plist)
        expect(restarted == "2048x1152" && restarts == 1 && service?.size == "2560x1440",
               "bitrate changed: the ACK has the size of the service that starts next (\(restarted))")
        expect(kept.bitrateMbps == 20 && kept.maxEncodePixels == 2_359_296, "the cap is kept when the viewer changes the bitrate")
        restartWorks = false
        let notRestarted = size(controller.apply(request: [1, 1, 0x03, 0, 0, 21]))
        expect(notRestarted == "2560x1440" && restarts == 2,
               "bitrate changed but no restart: the ACK keeps the running service's size (\(notRestarted))")
        withExtendedLifetime(service) {}
        service = nil

        // The main display of the test Mac, when it has one.
        if let display = VideoSettingsController.currentMainDisplaySize() {
            let real = VideoSettingsController(fileURL: plist, restart: { false })
            let want = EncodeLimit(lowerCap: 2_359_296).streamSize(width: display.width, height: display.height)
            let got = size(real.currentAck(ignored: false))
            expect(got == "\(want.width)x\(want.height)",
                   "ACK on this Mac's \(display.width)x\(display.height) display is \(got), want \(want.width)x\(want.height)")
        } else {
            print("SKIP encode limit: no main display for the ACK check")
        }
    }
}
