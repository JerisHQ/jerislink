import Darwin
import Foundation

/// `JerisLinkHost --self-test` part for video-settings.plist `maxEncodePixels`:
/// which values count, which sizes they give, and that the ACK carries what the
/// serving video service adopted, checked with real `--service video` processes.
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
            try unusedKeyChecks("no key", plist, cap: nil, bindIP: loopback, expect)
            try unusedKeyChecks("key set, no video service behind this listener", plist, cap: 2_359_296, bindIP: nil, expect)
            try serverChecks(plist, expect)
            try queueChecks(plist, expect)
            try announcementChecks(plist, expect)
            try announceChecks(dir.appendingPathComponent("announce/video-settings.plist"), expect)
            try restartTargetChecks(plist, expect)
            try twoAnnouncementChecks(plist, expect)
            try handoverChecks(plist, expect)
            try twoServiceChecks(plist, expect)
            try launchdChecks(dir.appendingPathComponent("launchd/video-settings.plist"), expect)
            try waitChecks(expect)
        } catch {
            expect(false, "test files (\(error))")
        }
        print("encode limit self-test: \(failures == 0 ? "ok" : "\(failures) failed")")
        return failures == 0 ? 0 : 1
    }

    private static let standard = DisplayModeResolver.defaultMaxEncodePixels
    private static let loopback = ListenConfig.loopbackIP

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
        expect(unset.maxEncodePixels == nil && !unset.summary.contains("maxEncodePixels"), "missing key keeps the default")
        for (value, name) in [(2_359_296, "number"), ("2359296", "string"), (2_359_296.0, "whole real")] as [(Any, String)] {
            let set = PersistedVideoSettings(dictionary: ["maxEncodePixels": value])
            expect(set.maxEncodePixels == 2_359_296 && set.summary.hasSuffix(" maxEncodePixels=2359296"), "\(name) is read")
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

        // --max-encode-pixels and the key together: the smaller one decides.
        let both: [(maxPixels: Int, cap: Int, want: (Int, Int))] = [
            (921_600, 2_359_296, (1280, 720)), (2_359_296, 921_600, (1280, 720)),
            (2_359_296, 3_686_400, (2048, 1152)), (3_686_400, 2_359_296, (2048, 1152)),
            (2_359_296, 2_359_296, (2048, 1152)), (0, 2_359_296, (2048, 1152)), (14_745_600, 2_359_296, (2048, 1152))
        ]
        for b in both {
            let got = EncodeLimit(maxPixels: b.maxPixels, lowerCap: b.cap).streamSize(width: 3840, height: 2160)
            expect(got.width == b.want.0 && got.height == b.want.1,
                   "3840x2160 with --max-encode-pixels \(b.maxPixels) and the key at \(b.cap) -> "
                   + "\(got.width)x\(got.height), want \(b.want.0)x\(b.want.1)")
        }
        // The key can only make the picture smaller, whatever the ceiling is.
        var pairs = 0, larger = ""
        for (w, h) in [(3840, 2160), (4352, 2448), (5120, 2160), (2880, 1800), (3456, 2234), (1920, 1080)] {
            for maxPixels in stride(from: 300_000, through: 9_000_000, by: 290_000) {
                let old = EncodeLimit(maxPixels: maxPixels).streamSize(width: w, height: h)
                for cap in stride(from: 1280 * 720, through: standard, by: 210_000) {
                    pairs += 1
                    let limit = EncodeLimit(maxPixels: maxPixels, lowerCap: cap)
                    let got = limit.streamSize(width: w, height: h)
                    let notLowered = got.width == old.width && got.height == old.height
                    if !notLowered && got.width * got.height > min(cap, maxPixels) {
                        larger = " \(w)x\(h) under \(maxPixels) and \(cap) -> \(got)"
                    }
                }
            }
        }
        expect(pairs > 5_000 && larger.isEmpty, "the key never lifts --max-encode-pixels (\(pairs) pairs)\(larger)")

        var same = true
        for (w, h, wantW, wantH) in [(3840, 2160, 3840, 2160), (4352, 2448, 3840, 2160), (2880, 1800, 2880, 1808),
                                     (1920, 1080, 1920, 1088), (3456, 2234, 3456, 2240), (5120, 2160, 4432, 1856)] {
            let got = EncodeLimit().streamSize(width: w, height: h)
            same = same && got.width == wantW && got.height == wantH
        }
        expect(same && EncodeLimit().unusedCapNote(width: 3840, height: 2160) == nil,
               "without the key the size is what it was")
    }

    // MARK: the state file

    private static func stateChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        func adopted(_ limit: EncodeLimit, codec: String = "h264", readAt: UInt64 = 7,
                     byLaunchd: Bool = false) -> AdoptedVideoSettings {
            AdoptedVideoSettings(limit: limit, codec: codec, bitrateMbps: 25, readAt: readAt, byLaunchd: byLaunchd)
        }
        let states = [adopted(EncodeLimit()), adopted(EncodeLimit(lowerCap: 2_359_296), codec: "hevc", byLaunchd: true),
                      adopted(EncodeLimit(maxPixels: 0), readAt: .max)]
        expect(states.allSatisfy { AdoptedVideoSettings(line: $0.line) == $0 }, "state line round trip")
        let malformed = ["", "\n", "v1 8294400 - h264 25 7 -", "v1 8294400 -\n", "v2 8294400 - h264 25 7 -\n",
                         "v1 x - h264 25 7 -\n", "v1 -1 - h264 25 7 -\n", "v1 8294400 1 h264 25 7 -\n",
                         "v1 8294400 2359296.5 h264 25 7 -\n", "v1 8294400 - av1 25 7 -\n", "v1 8294400 - h264 0 7 -\n",
                         "v1 8294400 - h264 25 -7 -\n", "v1 8294400 - h264 25 7\n", "v1 8294400 - h264 25 7 yes\n",
                         "v1 8294400 - h264 25 7 - 8\n", "v1 8294400 - h264 25 7 -\n\n"]
        expect(malformed.allSatisfy { AdoptedVideoSettings(line: $0) == nil }, "malformed state lines are refused")

        let path = VideoEncodeState.path(for: plist, on: loopback)
        expect(VideoEncodeState.adopted(for: plist, on: loopback) == nil, "no state file: nothing adopted")
        var first: VideoEncodeState.Holder? = try VideoEncodeState.publish(states[1], for: plist, on: loopback)
        let mode = try FileManager.default.attributesOfItem(atPath: path)[.posixPermissions] as? Int
        let names = try FileManager.default.contentsOfDirectory(atPath: plist.deletingLastPathComponent().path)
        expect(VideoEncodeState.adopted(for: plist, on: loopback) == states[1]
               && VideoEncodeState.adopted(for: plist, on: loopback) == states[1],
               "a running service's settings are read, and reading leaves them alone")
        expect(mode == 0o600 && !names.contains { $0.hasSuffix(".tmp") }, "state file is private, no temporary file left")

        // A child (the display mode probe) must not keep the lock.
        let child = Process()
        child.executableURL = URL(fileURLWithPath: "/bin/sleep")
        child.arguments = ["30"]
        try child.run()
        withExtendedLifetime(first) {}
        first = nil
        expect(child.isRunning && VideoEncodeState.adopted(for: plist, on: loopback) == nil
               && FileManager.default.fileExists(atPath: path),
               "the file an ended service left is ignored, also while a child of it runs")
        child.terminate()
        child.waitUntilExit()
    }

    // MARK: ACKs

    /// remote_size, or the status when there is none.
    private static func size(_ ack: VideoSettingsAck) -> String {
        guard ack.status == 0 else { return "status \(ack.status)" }
        return ack.flags & 0x08 != 0 ? "\(ack.framebufferWidth)x\(ack.framebufferHeight)" : "no size"
    }

    private static func refused(_ ack: VideoSettingsAck) -> Bool { ack.payload == [1, 2, 1, 0x02, 0, 25, 0, 0, 0, 0] }

    private static func request(_ bitrate: UInt8, codec: UInt8 = 1) -> [UInt8] { [1, codec, 0x03, 0, 0, bitrate] }

    private static func timed(_ body: () -> VideoSettingsAck) -> (ack: VideoSettingsAck, ms: Int) {
        let start = VideoEncodeState.now()
        let ack = body()
        return (ack, Int((VideoEncodeState.now() - start) / 1_000_000))
    }

    /// Without the key, or without a video service that could use it, an ACK is
    /// what it was before there was one: these bytes, at once, whether or not a
    /// video service runs or restarts.
    private static func unusedKeyChecks(_ name: String, _ plist: URL, cap: Int?, bindIP: String?,
                                        _ expect: (Bool, String) -> Void) throws {
        var restarts = 0
        var restartWorks = true
        let controller = VideoSettingsController(fileURL: plist, bindIP: bindIP, restart: { restarts += 1; return restartWorks },
                                                 answerWithin: 10_000_000_000, mainDisplay: { (width: 3840, height: 2160) })
        try write(plist, cap: cap)
        // status, codec, flags, bitrate, 3840, 2160
        let cases: [(name: String, restartWorks: Bool, ask: () -> VideoSettingsAck, want: [UInt8], restarts: Int)] = [
            ("nothing changed", true, { controller.apply(request: request(25)) }, [1, 0, 1, 0xEA, 0, 25, 15, 0, 8, 112], 0),
            ("bitrate changed", true, { controller.apply(request: request(20)) }, [1, 0, 1, 0xEB, 0, 20, 15, 0, 8, 112], 1),
            ("restart failed", false, { controller.apply(request: request(21)) }, [1, 0, 1, 0xEB, 0, 21, 15, 0, 8, 112], 2),
            ("same again after that", false, { controller.apply(request: request(21)) }, [1, 0, 1, 0xEA, 0, 21, 15, 0, 8, 112], 2),
            ("HEVC, automatic bitrate", true, { controller.apply(request: request(0, codec: 2)) },
             [1, 0, 2, 0xEB, 0, 18, 15, 0, 8, 112], 3),
            ("viewer not allowed to change it", true, { controller.currentAck(ignored: true) },
             [1, 0, 2, 0xFA, 0, 18, 15, 0, 8, 112], 3)
        ]
        for c in cases {
            restartWorks = c.restartWorks
            let got = timed(c.ask)
            expect(got.ack.payload == c.want && restarts == c.restarts && got.ms < 5_000,
                   "\(name), \(c.name): ACK \(got.ack.payload) after \(got.ms) ms, restarts \(restarts)")
        }

        // The same with a video service that announced other settings and has
        // its own --max-encode-pixels: the file is what counts, as before.
        let running = try VideoEncodeState.publish(
            AdoptedVideoSettings(limit: EncodeLimit(maxPixels: 921_600, lowerCap: cap), codec: "h264", bitrateMbps: 30,
                                 readAt: VideoEncodeState.now()),
            for: plist, on: loopback)
        let same = timed { controller.apply(request: request(0, codec: 2)) }
        let ignored = timed { controller.currentAck(ignored: true) }
        let runs = VideoEncodeState.adopted(for: plist, on: loopback)?.bitrateMbps == 30
        withExtendedLifetime(running) {}
        expect(runs && restarts == 3 && same.ack.payload == [1, 0, 2, 0xEA, 0, 18, 15, 0, 8, 112] && same.ms < 5_000,
               "\(name), the agent has other settings: ACK \(same.ack.payload) after \(same.ms) ms, restarts \(restarts)")
        expect(runs && ignored.ack.payload == [1, 0, 2, 0xFA, 0, 18, 15, 0, 8, 112] && ignored.ms < 5_000,
               "\(name), the agent has other settings, viewer not allowed to change it: "
               + "ACK \(ignored.ack.payload) after \(ignored.ms) ms, restarts \(restarts)")
    }

    /// Asked over a connection, as a viewer does. Only a control server that
    /// announces its viewers to the video service (it has a session broker)
    /// answers for the one on its address. The one inside a host that encodes
    /// itself does not, also when a video service runs on that address.
    private static func serverChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        func ask(_ broker: SessionBroker?) -> String {
            guard let port = ControlServiceSelfTest.freeLoopbackPort() else { return "no port" }
            let server = ControlServer(bindIP: loopback, allowedClientIP: loopback, port: port, inject: false,
                                       settingsClientIP: { loopback }, acceptProxy: false, videoSettingsURL: plist,
                                       clipboard: FakeClipboard(text: nil), sessionBroker: broker)
            guard (try? server.start()) != nil else { return "no server" }
            defer { server.stop() }
            guard let viewer = MRC1Client(port: port) else { return "no connection" }
            defer { viewer.close() }
            guard viewer.send(type: 0x40, payload: request(25)), let ack = viewer.receive(timeout: 5),
                  ack.type == 0x41, ack.payload.count == 10 else { return "no ACK" }
            let b = ack.payload, w = b.map { UInt16($0) }
            return size(VideoSettingsAck(status: b[1], codec: b[2], flags: b[3], bitrateMbps: w[4] << 8 | w[5],
                                         framebufferWidth: w[6] << 8 | w[7], framebufferHeight: w[8] << 8 | w[9]))
        }
        func answers() -> [String] { [ask(SessionBroker(passwordMode: false, log: { _ in })), ask(nil)] }
        /// For the display this runs on.
        func expected(_ limit: EncodeLimit) -> String {
            guard let d = VideoSettingsController.currentMainDisplaySize() else { return "no size" }
            let s = VideoSettingsController.streamSizeForNegotiation(pixelWidth: d.width, pixelHeight: d.height, limit: limit)
            return "\(s.width)x\(s.height)"
        }
        try write(plist, cap: 921_600)
        let unserved = answers()
        let limit = EncodeLimit(maxPixels: 230_400, lowerCap: 921_600)
        let running = try VideoEncodeState.publish(
            AdoptedVideoSettings(limit: limit, codec: "h264", bitrateMbps: 25, readAt: VideoEncodeState.now()),
            for: plist, on: loopback)
        let served = answers()
        withExtendedLifetime(running) {}
        let own = expected(limit), plain = expected(EncodeLimit())
        expect(unserved[0] == "status 2" && served[0] == own,
               "control server with a session broker: \(unserved[0]) while no video service runs, then \(served[0]), want \(own)")
        expect(unserved[1] == plain && served[1] == plain,
               "control server without one: \(unserved[1]) while no video service runs, then \(served[1]), want \(plain)")
    }

    // MARK: requests behind one another

    /// A request whose restart takes as long as the test wants, and the
    /// requests that come meanwhile.
    private static func queueChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        let entered = DispatchSemaphore(value: 0), goOn = DispatchSemaphore(value: 0)
        var restarts = 0
        let controller = VideoSettingsController(fileURL: plist, bindIP: loopback, restart: {
            restarts += 1
            entered.signal()
            _ = goOn.wait(timeout: .now() + 30) // that long only when a check fails
            return true
        }, answerWithin: 500_000_000, mainDisplay: { (width: 3840, height: 2160) }, isLaunchdControl: true)
        func ask(_ body: @escaping @Sendable () -> VideoSettingsAck) -> Answer {
            let answer = Answer(), started = DispatchSemaphore(value: 0)
            DispatchQueue.global().async {
                started.signal()
                answer.set(body())
            }
            _ = started.wait(timeout: .now() + 10) // the sleeps below do not count a slow start
            return answer
        }
        func restarting() -> Bool { entered.wait(timeout: .now() + 10) == .success }

        // Without the key each waits for the one before it, without a limit, as
        // before there was a key.
        try write(plist, cap: nil)
        let first = ask { controller.apply(request: request(20)) }
        let firstRestarts = restarting()
        let second = ask { controller.apply(request: request(21)) }
        let third = ask { controller.currentAck(ignored: true) }
        usleep(1_500_000)
        let allWait = first.ack == nil && second.ack == nil && third.ack == nil
        goOn.signal()
        let secondRestarts = restarting()
        goOn.signal()
        _ = waitFor(10) { first.ack != nil && second.ack != nil && third.ack != nil }
        let got = [first, second].map { $0.ack?.payload ?? [] }
        let want: [[UInt8]] = [[1, 0, 1, 0xEB, 0, 20, 15, 0, 8, 112], [1, 0, 1, 0xEB, 0, 21, 15, 0, 8, 112]]
        let last = third.ack.map(size) ?? "none"
        let answered = got == want && last == "3840x2160"
        expect(firstRestarts && allWait && secondRestarts && restarts == 2 && answered,
               "no key, behind a slow restart: all wait for it, then ACK \(got) and \(last)")

        // The key is set while a request from before it is in its restart, which
        // has no limit then. The requests behind it are answered in time.
        let old = ask { controller.apply(request: request(22)) }
        let oldRestarts = restarting()
        let waiting = ask { controller.apply(request: request(24)) }
        usleep(1_000_000) // it waits without a limit too by then
        try write(plist, cap: 2_359_296, bitrate: 22)
        let behind: [(name: String, ask: () -> VideoSettingsAck)] = [
            ("other settings", { controller.apply(request: request(23)) }),
            ("the same settings", { controller.apply(request: request(22)) }),
            ("viewer not allowed to change them", { controller.currentAck(ignored: true) })
        ]
        for b in behind {
            let got = timed(b.ask)
            let stillRestarts = oldRestarts && old.ack == nil && restarts == 3
            let file = PersistedVideoSettings.load(from: plist)
            let untouched = file.bitrateMbps == 22 && file.maxEncodePixels == 2_359_296
            expect(stillRestarts && untouched && refused(got.ack) && (500..<5_000).contains(got.ms),
                   "key set, behind a slow restart from before it, \(b.name): \(size(got.ack)) after \(got.ms) ms")
        }
        let stillWaits = waiting.ack == nil
        goOn.signal()
        expect(waitFor(10) { old.ack != nil } && restarts == 3, "that restart ends later, no other one was made (\(restarts))")
        // Its turn comes with the key set and its time over.
        _ = waitFor(5) { waiting.ack != nil }
        let stored = PersistedVideoSettings.load(from: plist).bitrateMbps
        expect(stillWaits && waiting.ack.map(refused) == true && stored == 22 && restarts == 3,
               "a request that waited behind it since before the key: \(waiting.ack.map(size) ?? "no ACK"), "
               + "nothing stored, no restart")
    }

    // MARK: which announcement counts

    /// After a restart only an announcement with the requested codec and
    /// bitrate, read from the file after that restart, is an answer. Published
    /// from this process, so that each part can be wrong on its own.
    private static func announcementChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        let limit = EncodeLimit(lowerCap: 2_359_296)
        var holder: VideoEncodeState.Holder?
        func announce(_ codec: String, _ bitrate: Int) -> Bool {
            holder = try? VideoEncodeState.publish(
                AdoptedVideoSettings(limit: limit, codec: codec, bitrateMbps: bitrate, readAt: VideoEncodeState.now(),
                                     byLaunchd: true),
                for: plist, on: loopback)
            return holder != nil
        }
        // before, after: what is announced before the request and by the
        // restart; nil = the restart announces nothing. Requested: H.264, 20.
        let cases: [(name: String, before: Int, after: (codec: String, bitrate: Int)?, want: String)] = [
            ("read before the restart", 20, nil, "status 2"),
            ("another bitrate", 24, (codec: "h264", bitrate: 31), "status 2"),
            ("another codec", 24, (codec: "hevc", bitrate: 20), "status 2"),
            ("the requested settings, read after the restart", 24, (codec: "h264", bitrate: 20), "2048x1152")
        ]
        for c in cases {
            try write(plist, cap: 2_359_296, bitrate: 24)
            let ready = announce("h264", c.before)
            var restarts = 0
            let controller = VideoSettingsController(fileURL: plist, bindIP: loopback, restart: {
                restarts += 1
                return c.after.map { announce($0.codec, $0.bitrate) } ?? true
            }, answerWithin: c.want == "status 2" ? 1_000_000_000 : 15_000_000_000, mainDisplay: { (width: 3840, height: 2160) })
            let got = size(controller.apply(request: request(20)))
            expect(ready && holder != nil && restarts == 1 && got == c.want, "announced: \(c.name): \(got), want \(c.want)")
        }
        holder = nil
    }

    /// The video service encodes under the key only when it could announce it.
    private static func announceChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        var o = Options()
        o.lowerEncodeCap = 2_359_296
        o.settingsReadAt = 7
        let path = VideoEncodeState.path(for: plist, on: loopback)
        try FileManager.default.createDirectory(atPath: path, withIntermediateDirectories: true)
        let silent = VideoService.announce(o, on: loopback, for: plist)
        try FileManager.default.removeItem(atPath: path)
        let announced = VideoService.announce(o, on: loopback, for: plist)
        expect(silent == nil && announced == 2_359_296 && VideoEncodeState.adopted(for: plist, on: loopback)?.limit == o.encodeLimit,
               "cap to encode under: \(silent.map(String.init) ?? "none") when it cannot be announced, "
               + "\(announced.map(String.init) ?? "none") when it can")
    }

    // MARK: whose restart it is

    /// With the key, settings are only changed for viewers of the video agent
    /// that the restart reaches: launchd's. The serving video service has
    /// announced whether it is that one; while none serves, launchd's control
    /// agent knows. Every request comes twice, as from a viewer that connects
    /// again.
    private static func restartTargetChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        let label = JerisLinkAgents.videoLabel
        let others: [String?] = [nil, "", "0", "application.org.jeris.jerislink.host", JerisLinkAgents.controlLabel,
                                 label + ".2"]
        let itself = JerisLinkAgents.isAgent(label, environment: ["XPC_SERVICE_NAME": label])
        let mistaken = others.filter { other in
            JerisLinkAgents.isAgent(label, environment: other.map { ["XPC_SERVICE_NAME": $0] } ?? [:])
        }
        expect(itself && mistaken.isEmpty, "only the process launchd gave the video agent's label is that agent")

        var holder: VideoEncodeState.Holder?
        /// A video service starts: it announces what the file has by then.
        func serve(byLaunchd: Bool) -> Bool {
            let file = PersistedVideoSettings.load(from: plist)
            holder = try? VideoEncodeState.publish(
                AdoptedVideoSettings(limit: EncodeLimit(lowerCap: file.maxEncodePixels), codec: file.codec,
                                     bitrateMbps: file.bitrateMbps, readAt: VideoEncodeState.now(), byLaunchd: byLaunchd),
                for: plist, on: loopback)
            return holder != nil
        }
        // launchdVideo: whether the serving video service is launchd's; nil = none serves.
        let pairs: [(name: String, cap: Int?, launchdControl: Bool, launchdVideo: Bool?, changes: Bool)] = [
            ("launchd's control and video agent", 2_359_296, true, true, true),
            ("launchd's control agent, no video service yet", 2_359_296, true, nil, true),
            ("launchd's control agent, video service by hand", 2_359_296, true, false, false),
            ("control service by hand, launchd's video agent", 2_359_296, false, true, true),
            ("control service by hand, no video service yet", 2_359_296, false, nil, false),
            ("both by hand", 2_359_296, false, false, false),
            ("both by hand, no key", nil, false, false, true)
        ]
        let requests: [(name: String, codec: UInt8, bitrate: UInt8)] = [("another bitrate", 1, 20), ("HEVC", 2, 25)]
        for p in pairs {
            for r in requests {
                holder = nil
                try write(plist, cap: p.cap)
                let before = try Data(contentsOf: plist)
                let ready = p.launchdVideo.map { serve(byLaunchd: $0) } ?? true
                var restarts = 0
                let controller = VideoSettingsController(
                    fileURL: plist, bindIP: loopback, restart: { restarts += 1; return serve(byLaunchd: true) },
                    answerWithin: p.changes ? 15_000_000_000 : 1_000_000_000,
                    mainDisplay: { (width: 3840, height: 2160) }, isLaunchdControl: p.launchdControl)
                let acks = [controller.apply(request: request(r.bitrate, codec: r.codec)),
                            controller.apply(request: request(r.bitrate, codec: r.codec))]
                let file = PersistedVideoSettings.load(from: plist)
                let sameFile = try Data(contentsOf: plist) == before
                let ok: Bool
                if p.changes {
                    let pixels: [UInt8] = p.cap == nil ? [15, 0, 8, 112] : [8, 0, 4, 128] // 3840x2160, 2048x1152
                    func ack(flags: UInt8) -> [UInt8] { [1, 0, r.codec, flags, 0, r.bitrate] + pixels }
                    let answered = acks.map(\.payload) == [ack(flags: 0xEB), ack(flags: 0xEA)]
                    let stored = file.codec == (r.codec == 2 ? "hevc" : "h264") && file.bitrateMbps == Int(r.bitrate)
                    ok = answered && restarts == 1 && stored && file.maxEncodePixels == p.cap
                } else {
                    ok = acks.allSatisfy(refused) && restarts == 0 && sameFile
                }
                expect(ready && ok, "\(p.name), \(r.name): \(acks.map(size)), \(restarts) restarts, "
                       + "file \(sameFile ? "unchanged" : "written")")
            }
        }
        holder = nil
    }

    // MARK: two addresses

    /// Two video services at once, the second one started later, with other
    /// caps. Each control service answers with what the one on its own address
    /// encodes, also after the other one has ended. `serve` starts one and
    /// returns what ends it.
    private static func addressChecks(_ name: String, _ plist: URL, _ addresses: [String], _ expect: (Bool, String) -> Void,
                                      serve: (_ cap: Int, _ bindIP: String) throws -> () -> Void) throws {
        let controllers = addresses.map {
            VideoSettingsController(fileURL: plist, bindIP: $0, restart: { false }, answerWithin: 500_000_000,
                                    mainDisplay: { (width: 3840, height: 2160) })
        }
        func answers() -> [String] {
            controllers.map { size($0.apply(request: request(25))) + ", " + size($0.currentAck(ignored: true)) }
        }
        let own = ["2560x1440, 2560x1440", "2048x1152, 2048x1152"]
        for ended in [1, 0] {
            let end = try [serve(3_686_400, addresses[0]), serve(2_359_296, addresses[1])]
            let both = answers()
            end[ended]()
            let after = answers()
            end[1 - ended]()
            expect(both == own, "\(name), an ACK for each address: \(both)")
            expect(after[ended] == "status 2, status 2" && after[1 - ended] == own[1 - ended],
                   "\(name), the \(ended == 1 ? "later" : "earlier") one has ended: \(after)")
        }
    }

    private static func twoAnnouncementChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        var holders: [String: VideoEncodeState.Holder] = [:]
        try addressChecks("two announcements", plist, [loopback, "100.64.0.10"], expect) { cap, bindIP in
            try write(plist, cap: cap)
            holders[bindIP] = try VideoEncodeState.publish(
                AdoptedVideoSettings(limit: EncodeLimit(lowerCap: cap), codec: "h264", bitrateMbps: 25, readAt: VideoEncodeState.now()),
                for: plist, on: bindIP)
            return { holders[bindIP] = nil }
        }
    }

    /// The same with two real video services. They are asked right after the
    /// lines in their log that Deploy/README.md says to wait for.
    private static func twoServiceChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        let others = ListenConfig.localAddresses().map(\.ip).filter { $0 != loopback && inputPortIsFree(on: $0) }
        guard let other = others.first, inputPortIsFree() else {
            print("SKIP encode limit: UDP port \(inputPort) is not free on two addresses, no checks with two video services")
            return
        }
        var agents: [Agent] = []
        defer { agents.forEach { $0.stop() } }
        try addressChecks("two video services", plist, [loopback, other], expect) { cap, bindIP in
            try write(plist, cap: cap)
            let agent = try Agent(plist, on: bindIP)
            agents.append(agent)
            let lines = " video-service: starting video .* maxEncodePixels=\(cap)\n[\\s\\S]*\nvideo\\.viewer_wait capture=off\n"
            let ready = waitFor(15) { agent.log.range(of: lines, options: .regularExpression) != nil }
            let announced = VideoEncodeState.adopted(for: plist, on: bindIP)?.limit.lowerCap == cap
            expect(ready && announced && !inputPortIsFree(on: bindIP), "its log says ready: it serves and has announced \(cap)")
            return { agent.stop() }
        }
        try secondSetChecks(plist, [loopback, other], expect)
    }

    /// A second control and video service, started by hand on another address
    /// next to the pair launchd runs, with the same settings file. The restart
    /// only ever reaches launchd's agent, so a viewer of the second pair must
    /// not change the file or have that agent restarted.
    private static func secondSetChecks(_ plist: URL, _ addresses: [String], _ expect: (Bool, String) -> Void) throws {
        try write(plist, cap: 2_359_296)
        let launchdLabel = JerisLinkAgents.videoLabel
        var agent = try Agent(plist, on: addresses[0], label: launchdLabel)
        let byHand = try Agent(plist, on: addresses[1])
        defer { agent.stop(); byHand.stop() }
        func states() -> [AdoptedVideoSettings?] { addresses.map { VideoEncodeState.adopted(for: plist, on: $0) } }
        let serve = waitFor(15) { !states().contains(nil) }

        // What launchctl kickstart -k does, whichever control service asks.
        var restarts = 0
        let restart: () -> Bool = {
            restarts += 1
            agent.stop()
            guard let next = try? Agent(plist, on: addresses[0], label: launchdLabel) else { return false }
            agent = next
            return true
        }
        let display: () -> (width: Int, height: Int)? = { (width: 3840, height: 2160) }
        let launchds = VideoSettingsController(fileURL: plist, bindIP: addresses[0], restart: restart,
                                               answerWithin: 15_000_000_000, mainDisplay: display, isLaunchdControl: true)
        let second = VideoSettingsController(fileURL: plist, bindIP: addresses[1], restart: restart,
                                             answerWithin: 1_000_000_000, mainDisplay: display)

        /// The second pair's viewer asks. Nothing may change for either pair.
        func ask(_ name: String, _ payload: [UInt8], want: String) throws {
            let file = try Data(contentsOf: plist), before = states(), pid = agent.pid, restartsBefore = restarts
            let ack = second.apply(request: payload)
            let sameFile = try Data(contentsOf: plist) == file
            let sameAgents = agent.pid == pid && agent.isRunning && byHand.isRunning && states() == before
            let answered = want == "status 2" ? refused(ack) : size(ack) == want && ack.flags & 0x01 == 0
            expect(answered && sameFile && restarts == restartsBefore && sameAgents,
                   "second pair by hand, \(name): \(size(ack)), file \(sameFile ? "unchanged" : "written"), "
                   + "\(restarts - restartsBefore) restarts, both video services \(sameAgents ? "as before" : "not as before")")
        }
        let announced = states().map { $0?.byLaunchd }
        expect(serve && announced == [true, false], "second pair by hand: both video services serve, one of them is launchd's")
        for name in ["asks for another bitrate", "asks for it again"] { try ask(name, request(20), want: "status 2") }
        for name in ["asks for HEVC", "asks for it again"] { try ask(name, request(25, codec: 2), want: "status 2") }

        // launchd's pair changes its own bitrate all the same.
        let other = states()[1], pid = agent.pid, restartsBefore = restarts
        let own = launchds.apply(request: request(20))
        let file = PersistedVideoSettings.load(from: plist)
        let changed = own.bitrateMbps == 20 && own.flags & 0x01 != 0 && file.bitrateMbps == 20
        let replaced = restarts == restartsBefore + 1 && agent.pid != pid && agent.isRunning && states()[0]?.bitrateMbps == 20
        expect(size(own) == "2048x1152" && changed && file.maxEncodePixels == 2_359_296 && replaced
               && byHand.isRunning && states()[1] == other,
               "launchd's pair next to it changes its bitrate: \(size(own)) at \(own.bitrateMbps) Mbps, "
               + "\(restarts - restartsBefore) restart")
        // The file has 20 Mbps now, the second pair still serves 25.
        for name in ["asks for launchd's new bitrate", "asks for it again"] { try ask(name, request(20), want: "status 2") }
        try ask("asks for what its video service has", request(25), want: "2048x1152")
    }

    // MARK: with launchd

    /// The second pair next to agents that launchd really runs: from the job files
    /// in the app, restarted by the control service itself, asked over TCP. The
    /// jobs have the labels of an installed JerisLink, so this runs only with
    /// JERISLINK_SELFTEST_LAUNCHD=1, and never when launchd already has one of them.
    private static func launchdChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        guard ProcessInfo.processInfo.environment["JERISLINK_SELFTEST_LAUNCHD"] == "1" else {
            print("SKIP encode limit: agents that launchd runs (JERISLINK_SELFTEST_LAUNCHD not 1)")
            return
        }
        try FileManager.default.createDirectory(at: plist.deletingLastPathComponent(), withIntermediateDirectories: true)
        let control = try Job("control", JerisLinkAgents.controlLabel, plist)
        let video = try Job("video", JerisLinkAgents.videoLabel, plist)
        let others = ListenConfig.localAddresses().map(\.ip).filter { $0 != loopback && inputPortIsFree(on: $0) }
        guard let other = others.first, inputPortIsFree(), control.state == nil, video.state == nil else {
            expect(false, "launchd: needs UDP port \(inputPort) free on two addresses and no JerisLink agents in launchd")
            return
        }
        var byHand: [Agent] = []
        var failed = false
        func check(_ ok: Bool, _ name: String) {
            failed = failed || !ok
            expect(ok, "launchd: \(name)")
        }
        defer {
            byHand.forEach { $0.stop() }
            video.unload()
            control.unload()
            check(video.state == nil && control.state == nil, "its agents are out of launchd again")
            if failed {
                for (name, log) in [("its control", control.log), ("its video", video.log)] + byHand.map({ ("by hand", $0.log) }) {
                    print("--- log, \(name):\n\(log.suffix(3_000))\n---")
                }
            }
        }
        func states() -> [AdoptedVideoSettings?] { [loopback, other].map { VideoEncodeState.adopted(for: plist, on: $0) } }
        func file() -> PersistedVideoSettings { PersistedVideoSettings.load(from: plist) }
        func restarts(since before: Job.State?) -> Int { (video.state?.runs ?? 0) - (before?.runs ?? 0) }
        func text(_ answer: Reply?) -> String { answer.map { "status \($0.ack.status) after \($0.ms) ms" } ?? "no answer" }
        func text(of change: Change) -> String {
            "\(text(change.first)), \(change.stored ? "stored" : "not stored"), \(change.served ? "then served" : "never served")"
        }
        /// launchd lets a job run this long before it starts it again at once
        /// (ThrottleInterval of the video agent: 2 s).
        func settle() { usleep(3_000_000) }
        /// Started a moment ago and serving: the next start has to wait.
        func startedAnew() -> Bool {
            settle()
            return video.restart() && waitFor(15) { states()[0] != nil }
        }

        try write(plist, cap: 2_359_296)
        let loaded = control.load() && video.load()
        byHand.append(try Agent(plist, ["--relay-port", "0"], service: "control", on: other, label: nil))
        byHand.append(try Agent(plist, on: other, label: nil))
        let listening = " control-service: listening: "
        let serve = waitFor(30) {
            !states().contains(nil) && control.log.contains(listening) && byHand[0].log.contains(listening)
        }
        let announced = states().map { $0?.byLaunchd }
        check(loaded && serve && announced == [true, false], "both pairs serve, only its own video agent is announced as that")
        guard serve else { return }

        /// The second pair's viewer asks. Nothing may change for either pair.
        func ask(_ name: String, _ payload: [UInt8], status: UInt8) throws {
            let bytes = try Data(contentsOf: plist), before = states(), job = video.state
            let answer = viewerAsks(payload, on: other)
            let sameFile = try Data(contentsOf: plist) == bytes
            let same = states() == before && video.state == job && byHand.allSatisfy { $0.isRunning }
            let answered = answer.map { status == 2 ? refused($0.ack) : $0.ack.status == 0 && $0.ack.flags & 0x01 == 0 } ?? false
            check(answered && sameFile && same, "second pair by hand, \(name): \(text(answer)), "
                  + "file \(sameFile ? "unchanged" : "written"), \(restarts(since: job)) restarts, "
                  + "both video services \(same ? "as before" : "not as before")")
        }
        for name in ["asks for another bitrate", "asks for it again"] { try ask(name, request(20), status: 2) }
        for name in ["asks for HEVC", "asks for it again"] { try ask(name, request(25, codec: 2), status: 2) }

        /// The viewer of launchd's pair asks, and connects again until it is served.
        func change(to bitrate: UInt8) -> Change {
            let first = viewerAsks(request(bitrate), on: loopback)
            let stored = file().bitrateMbps == Int(bitrate) && file().maxEncodePixels == 2_359_296
            let runs = video.state?.runs
            var last = first
            let served = waitFor(15) {
                if last?.ack.status != 0 { last = viewerAsks(request(bitrate), on: loopback) }
                return last?.ack.status == 0
            }
            let announced = waitFor(5) { states()[0].map { $0.bitrateMbps == Int(bitrate) && $0.byLaunchd } ?? false }
            return (first, stored, runs, served && announced)
        }
        settle()
        let second = states()[1]
        var job = video.state
        let own = change(to: 20)
        check(own.stored && own.served && restarts(since: job) == 1 && states()[1] == second,
              "its own pair changes the bitrate: \(text(of: own)), \(restarts(since: job)) restart")
        for name in ["asks for launchd's new bitrate", "asks for it again"] { try ask(name, request(20), status: 2) }
        try ask("asks for what its video service has", request(25), status: 0)

        // Changed before the video agent has run for as long as launchd wants. The
        // settings are stored, not refused, and served once launchd has started it.
        job = video.state
        let fresh = startedAnew()
        let again = change(to: 21)
        check(fresh && again.stored && again.served && states()[1] == second,
              "its own pair changes it right after a restart: \(text(of: again)), \(restarts(since: job)) restarts in all")

        // Asked while such a start waits. The old video agent is gone and the new
        // one not there yet, so nothing is announced.
        job = video.state
        let started = startedAnew()
        let next = video.beginRestart()
        let nothing = waitFor(15) { states()[0] == nil }
        let waiting = video.state
        let early = change(to: 22)
        next?.waitUntilExit()
        check(started && next != nil && nothing && early.stored && early.served && states()[1] == second,
              "its own pair asks in the middle of a restart, \(nothing ? "nothing" : "still") announced: \(text(of: early)); "
              + "\((early.runs ?? 0) - (waiting?.runs ?? 0)) starts before the answer, \(restarts(since: job)) in all")

        // The same with no video agent at all.
        video.unload()
        let gone = states()[0] == nil && video.state == nil
        let nobody = viewerAsks(request(24), on: loopback)
        let kept = file().bitrateMbps == 24 && file().maxEncodePixels == 2_359_296
        let back = video.load() && waitFor(15) { states()[0] != nil }
        let later = change(to: 24)
        check(gone && nobody.map { refused($0.ack) } == true && kept && back && later.served,
              "its own pair asks without a video agent: \(text(nobody)), \(kept ? "stored" : "not stored"); "
              + "\(text(later.first)) once there is one")

        // Without the key nothing is checked, as before there was one: the second
        // pair's viewer has launchd's agent restarted.
        try write(plist, cap: nil)
        byHand.removeLast().stop()
        byHand.append(try Agent(plist, on: other, label: nil))
        settle()
        let plain = video.restart() && waitFor(15) { states().allSatisfy { $0 != nil && $0?.limit.lowerCap == nil } }
        settle()
        job = video.state
        let unchecked = viewerAsks(request(22), on: other)
        let once = waitFor(15) { restarts(since: job) == 1 && states()[0]?.bitrateMbps == 22 }
        check(plain && unchecked?.ack.status == 0 && file().bitrateMbps == 22 && once && states()[1]?.bitrateMbps == 25,
              "no key, second pair by hand asks for another bitrate: \(text(unchecked)), \(restarts(since: job)) restart of launchd's")
    }

    private typealias Reply = (ack: VideoSettingsAck, ms: Int)
    /// `stored`: the file had the bitrate when the first answer came. `runs`: how
    /// often launchd had started its video agent by then.
    private typealias Change = (first: Reply?, stored: Bool, runs: Int?, served: Bool)

    /// A viewer connects to the control service on `bindIP`, asks and leaves.
    private static func viewerAsks(_ payload: [UInt8], on bindIP: String) -> Reply? {
        let start = VideoEncodeState.now()
        guard let viewer = MRC1Client(port: Options().controlPort, on: bindIP) else { return nil }
        defer { viewer.close() }
        guard viewer.send(type: 0x40, payload: payload) else { return nil }
        while let (type, p) = viewer.receive(timeout: 10) {
            guard type == 0x41, p.count == 10 else { continue }
            func word(_ i: Int) -> UInt16 { UInt16(p[i]) << 8 | UInt16(p[i + 1]) }
            let ack = VideoSettingsAck(status: p[1], codec: p[2], flags: p[3], bitrateMbps: word(4),
                                       framebufferWidth: word(6), framebufferHeight: word(8))
            return (ack, Int((VideoEncodeState.now() - start) / 1_000_000))
        }
        return nil
    }

    /// Whether launchd has one of the app's agents: an installed host, which
    /// self-tests stay away from.
    static func agentsInLaunchd() -> Bool {
        JerisLinkAgents.labels.contains { launchctl("print", "gui/\(getuid())/\($0)").status == 0 }
    }

    private static func launchctl(_ arguments: String...) -> (status: Int32, output: String) {
        let process = Process(), pipe = Pipe()
        process.executableURL = URL(fileURLWithPath: "/bin/launchctl")
        process.arguments = arguments
        process.standardOutput = pipe
        process.standardError = pipe
        guard (try? process.run()) != nil else { return (-1, "launchctl did not start") }
        let output = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return (process.terminationStatus, String(decoding: output, as: UTF8.self))
    }

    /// One of the app's agents in launchd, from a copy of its job file: the same,
    /// except for the full path of the program and the test's environment and log.
    private final class Job {
        struct State: Equatable { let pid, runs: Int? }

        private let label: String
        private let file: URL
        private let logFile: URL
        private let domain = "gui/\(getuid())"
        private var target: String { "\(domain)/\(label)" }

        init(_ service: String, _ label: String, _ settings: URL) throws {
            self.label = label
            let dir = settings.deletingLastPathComponent()
            file = dir.appendingPathComponent("\(label).plist")
            logFile = dir.appendingPathComponent("\(service).log")
            let app = JerisLinkBundle.appURL
            let shipped = try Data(contentsOf: app.appendingPathComponent("Contents/Library/LaunchAgents/\(label).plist"))
            guard var job = try PropertyListSerialization.propertyList(from: shipped, options: [], format: nil) as? [String: Any],
                  let program = job.removeValue(forKey: "BundleProgram") as? String else {
                throw CocoaError(.propertyListReadCorrupt)
            }
            job["Program"] = app.appendingPathComponent(program).path
            job["EnvironmentVariables"] = Agent.environment(settings, service, on: ListenConfig.loopbackIP)
            job["StandardOutPath"] = logFile.path
            job["StandardErrorPath"] = logFile.path
            try PropertyListSerialization.data(fromPropertyList: job, format: .xml, options: 0).write(to: file)
        }

        var log: String { (try? String(contentsOf: logFile, encoding: .utf8)) ?? "" }

        /// nil = launchd does not have the job. `runs`: how often it has started
        /// it. launchctl promises no format for this; if it changes, checks fail.
        var state: State? {
            let printed = EncodeLimitSelfTest.launchctl("print", target)
            guard printed.status == 0 else { return nil }
            let lines = printed.output.split(separator: "\n").map { $0.trimmingCharacters(in: .whitespaces) }
            func number(_ key: String) -> Int? {
                lines.first { $0.hasPrefix("\(key) = ") }.flatMap { Int($0.dropFirst(key.count + 3)) }
            }
            return State(pid: number("pid"), runs: number("runs"))
        }

        func load() -> Bool { run("bootstrap", domain, file.path) }
        func restart() -> Bool { run("kickstart", "-k", target) }

        /// The same, without the wait until launchd has started it again.
        func beginRestart() -> Process? {
            let process = Process()
            process.executableURL = URL(fileURLWithPath: "/bin/launchctl")
            process.arguments = ["kickstart", "-k", target]
            return (try? process.run()) == nil ? nil : process
        }

        func unload() {
            guard state != nil else { return }
            _ = run("bootout", target)
            _ = EncodeLimitSelfTest.waitFor(15) { state == nil }
        }

        private func run(_ command: String, _ first: String, _ second: String? = nil) -> Bool {
            let result = second.map { EncodeLimitSelfTest.launchctl(command, first, $0) }
                ?? EncodeLimitSelfTest.launchctl(command, first)
            if result.status != 0 { print("launchctl \(command) \(label): \(result.status) \(result.output)") }
            return result.status == 0
        }
    }

    // MARK: handover between real video services

    private static let inputPort: UInt16 = 38412

    /// A `--service` process of this program with all its files in the test
    /// directory. A video service takes a viewer only from a control service on
    /// its session socket, and nobody listens there, so it captures nothing and
    /// needs no permission.
    final class Agent {
        private let process = Process()
        private let logFile: URL

        static func environment(_ plist: URL, _ service: String, on bindIP: String) -> [String: String] {
            let dir = plist.deletingLastPathComponent()
            // Each control service listens on its own socket, never on the video services'.
            let session = service == "video" ? "s" : bindIP == ListenConfig.loopbackIP ? "c" : "d"
            return [
                "JERISLINK_VIDEO_SETTINGS": plist.path,
                // Neither file is there: the two addresses below count.
                "JERISLINK_LISTEN_PLIST": dir.appendingPathComponent("listen.plist").path,
                "JERISLINK_NETWORK_CONF": dir.appendingPathComponent("network.conf").path,
                "JERISLINK_BIND_IP": bindIP,
                "JERISLINK_CLIENT_IP": bindIP,
                "JERISLINK_AUTH_PENDING": dir.appendingPathComponent("pending").path,
                "JERISLINK_SESSION_SOCKET": dir.appendingPathComponent(session).path
            ]
        }

        /// `label`: launchd gives a process it starts for a job the job's label
        /// in XPC_SERVICE_NAME. In a shell it is another value, such as 0. nil:
        /// what this process has.
        init(_ plist: URL, _ arguments: [String] = [], service: String = "video",
             on bindIP: String = ListenConfig.loopbackIP, label: String? = "0") throws {
            logFile = plist.deletingLastPathComponent().appendingPathComponent("agent-\(UUID().uuidString).log")
            guard let executable = Bundle.main.executableURL,
                  FileManager.default.createFile(atPath: logFile.path, contents: nil) else { throw CocoaError(.fileNoSuchFile) }
            let output = try FileHandle(forWritingTo: logFile)
            var environment = Self.environment(plist, service, on: bindIP)
            environment["XPC_SERVICE_NAME"] = label
            process.executableURL = executable
            process.arguments = ["--service", service] + arguments
            process.environment = ProcessInfo.processInfo.environment.merging(environment) { $1 }
            process.standardInput = FileHandle.nullDevice
            process.standardOutput = output
            process.standardError = output
            try process.run()
        }

        var pid: Int32 { process.processIdentifier }
        var isRunning: Bool { process.isRunning }
        /// nil while it runs.
        var exitStatus: Int32? { process.isRunning ? nil : process.terminationStatus }
        var log: String { (try? String(contentsOf: logFile, encoding: .utf8)) ?? "" }

        func stop() {
            guard process.isRunning else { return }
            process.terminate()
            if !EncodeLimitSelfTest.waitFor(5, { !process.isRunning }) { kill(process.processIdentifier, SIGKILL) }
            process.waitUntilExit()
        }
    }

    private static func waitFor(_ seconds: UInt64, _ condition: () -> Bool) -> Bool {
        let deadline = VideoEncodeState.now() + seconds * 1_000_000_000
        while !condition() {
            guard VideoEncodeState.now() < deadline else { return false }
            usleep(10_000)
        }
        return true
    }

    private static func inputPortIsFree(on bindIP: String = ListenConfig.loopbackIP) -> Bool {
        let s = socket(AF_INET, SOCK_DGRAM, 0)
        guard s >= 0 else { return false }
        defer { close(s) }
        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = inputPort.bigEndian
        addr.sin_addr.s_addr = inet_addr(bindIP)
        return withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) == 0
            }
        }
    }

    /// Result of an ACK asked for on another thread.
    private final class Answer: @unchecked Sendable {
        private let lock = NSLock()
        private var value: VideoSettingsAck?
        func set(_ ack: VideoSettingsAck) { lock.lock(); value = ack; lock.unlock() }
        var ack: VideoSettingsAck? { lock.lock(); defer { lock.unlock() }; return value }
    }

    private static func handoverChecks(_ plist: URL, _ expect: (Bool, String) -> Void) throws {
        guard inputPortIsFree() else {
            print("SKIP encode limit: 127.0.0.1:\(inputPort) is in use, no handover checks with real video services")
            return
        }
        var agents: [Agent] = []
        defer { agents.forEach { $0.stop() } }
        func start(_ arguments: [String] = []) -> Agent? {
            guard let agent = try? Agent(plist, arguments, label: JerisLinkAgents.videoLabel) else { return nil }
            agents.append(agent)
            return agent
        }
        func stopAll() { agents.forEach { $0.stop() }; agents = [] }
        /// What launchctl kickstart -k does: the old one ends, a new one starts.
        func replace() -> Bool { stopAll(); return start() != nil }

        var restarts = 0
        var restart: () -> Bool = { false }
        let hook: () -> Bool = { restarts += 1; return restart() }
        let display: () -> (width: Int, height: Int)? = { (width: 3840, height: 2160) }
        // `patient` where the ACK must come, `brief` where it must not.
        let patient = VideoSettingsController(fileURL: plist, bindIP: loopback, restart: hook,
                                              answerWithin: 15_000_000_000, mainDisplay: display, isLaunchdControl: true)
        let brief = VideoSettingsController(fileURL: plist, bindIP: loopback, restart: hook,
                                            answerWithin: 1_000_000_000, mainDisplay: display, isLaunchdControl: true)

        // Edits by hand. The ACK follows the agent that serves, not the file,
        // until that agent is started again; asked while it starts, it waits.
        let edits: [(name: String, from: Any?, to: Any?, before: String, after: String)] = [
            ("cap changed", 3_686_400, 2_359_296, "2560x1440", "2048x1152"),
            ("cap removed", 3_686_400, nil, "2560x1440", "3840x2160"),
            ("cap made invalid", 3_686_400, 8_294_400.5, "2560x1440", "3840x2160"),
            ("cap added", nil, 3_686_400, "3840x2160", "2560x1440")
        ]
        for e in edits {
            stopAll()
            try write(plist, cap: e.from)
            _ = start()
            _ = waitFor(15) { VideoEncodeState.adopted(for: plist, on: loopback) != nil }
            let first = size(patient.apply(request: request(25)))
            let holdsPort = !inputPortIsFree()
            try write(plist, cap: e.to)
            let edited = size(patient.apply(request: request(25))), other = size(patient.currentAck(ignored: true))
            expect(first == e.before && holdsPort && edited == e.before && other == e.before,
                   "\(e.name), agent still runs: ACK \(first), then \(edited) and \(other), want \(e.before)")
            _ = replace()
            let after = timed { patient.apply(request: request(25)) }
            let serves = waitFor(15) { VideoEncodeState.adopted(for: plist, on: loopback) != nil } && !inputPortIsFree()
            expect(size(after.ack) == e.after && restarts == 0 && serves,
                   "\(e.name), agent started again: ACK \(size(after.ack)) after \(after.ms) ms, want \(e.after)")
        }

        // The viewer changes the bitrate after an edit: A ends, B takes over.
        stopAll()
        try write(plist, cap: 3_686_400)
        let a = start()
        let fromA = size(patient.apply(request: request(25)))
        try write(plist, cap: 2_359_296)
        restart = replace
        let fromB = timed { patient.apply(request: request(20)) }
        let file = PersistedVideoSettings.load(from: plist)
        let handedOver = a?.isRunning == false && agents.count == 1 && agents[0].isRunning && !inputPortIsFree()
        let changed = fromB.ack.bitrateMbps == 20 && fromB.ack.flags & 0x01 != 0
        expect(fromA == "2560x1440" && size(fromB.ack) == "2048x1152" && changed && restarts == 1 && handedOver,
               "handover: ACK \(fromA) from the first agent, \(size(fromB.ack)) from the next one after \(fromB.ms) ms")
        expect(file.bitrateMbps == 20 && file.maxEncodePixels == 2_359_296, "the cap is kept when the viewer changes the bitrate")
        try write(plist, cap: 5_308_416, bitrate: 20)
        let later = size(patient.apply(request: request(20)))
        expect(later == "2048x1152" && restarts == 1, "file edited after the ACK: the next ACK is still \(later)")

        // An agent that ends before it serves leaves the serving one's state alone.
        let serving = VideoEncodeState.adopted(for: plist, on: loopback)
        let extra = start()
        let ended = waitFor(15) { extra?.isRunning == false }
        let unchanged = size(patient.apply(request: request(20)))
        let exitStatus = extra?.exitStatus ?? 0
        let noPort = extra?.log.contains("mouse UDP bind failed") ?? false
        let sameState = serving != nil && VideoEncodeState.adopted(for: plist, on: loopback) == serving
        expect(ended && exitStatus != 0 && noPort && sameState && unchanged == "2048x1152",
               "a second agent cannot serve (exit \(exitStatus)), ACK still \(unchanged)")

        // The same as the outcome of a restart: no success, and no new size.
        restart = { start() != nil }
        let neverServed = timed { brief.apply(request: request(21)) }
        let still = patient.currentAck(ignored: true)
        let oldServes = size(still) == "2048x1152" && still.bitrateMbps == 20
        let loser = agents.last
        let lost = waitFor(15) { loser?.isRunning == false } && loser?.log.contains("mouse UDP bind failed") == true
        expect(refused(neverServed.ack) && (1_000..<5_000).contains(neverServed.ms) && restarts == 2 && oldServes && lost,
               "restarted agent ends before it serves: \(size(neverServed.ack)) after \(neverServed.ms) ms, "
               + "the old one still serves \(size(still)) at \(still.bitrateMbps) Mbps")
        restart = replace
        let again = patient.apply(request: request(21))
        expect(size(again) == "3072x1728" && again.bitrateMbps == 21 && restarts == 3,
               "the next connect restarts again: \(size(again)) at \(again.bitrateMbps) Mbps")

        // The restart itself fails.
        restart = { false }
        let failed = timed { patient.apply(request: request(22)) }
        let kept = patient.currentAck(ignored: true)
        let oldKept = size(kept) == "3072x1728" && kept.bitrateMbps == 21
        expect(refused(failed.ack) && failed.ms < 5_000 && restarts == 4 && oldKept,
               "restart failed: \(size(failed.ack)) after \(failed.ms) ms, not success with the old size")
        restart = replace
        let recovered = patient.apply(request: request(22))
        expect(size(recovered) == "3072x1728" && recovered.bitrateMbps == 22 && restarts == 5,
               "and the next connect restarts again: \(size(recovered)) at \(recovered.bitrateMbps) Mbps")

        // Nothing serves in time. Other requests are answered meanwhile.
        restart = { stopAll(); return true }
        let answer = Answer()
        let shared = VideoSettingsController(fileURL: plist, bindIP: loopback, restart: hook,
                                             answerWithin: 4_000_000_000, mainDisplay: display, isLaunchdControl: true)
        let asked = VideoEncodeState.now()
        DispatchQueue.global().async { answer.set(shared.apply(request: request(23))) }
        _ = waitFor(3) { VideoEncodeState.adopted(for: plist, on: loopback) == nil }
        let meanwhile = timed { shared.currentAck(ignored: true) }
        let notYet = answer.ack == nil
        _ = waitFor(10) { answer.ack != nil }
        let waited = Int((VideoEncodeState.now() - asked) / 1_000_000)
        expect(answer.ack.map(refused) == true && (4_000..<9_000).contains(waited),
               "no agent in time: \(answer.ack.map(size) ?? "no ACK") after \(waited) ms")
        expect(notYet && refused(meanwhile.ack) && meanwhile.ms < 2_000,
               "another request during that wait is answered after \(meanwhile.ms) ms")
        _ = start()
        let late = size(patient.apply(request: request(23)))
        expect(late == "3072x1728" && restarts == 6, "the agent came later: the next connect gets \(late), no second restart")

        // The file changes during the restart: the ACK has what the agent read.
        restart = { stopAll(); try? write(plist, cap: 2_073_600, bitrate: 24); return start() != nil }
        let editedBefore = size(patient.apply(request: request(24)))
        expect(editedBefore == "1792x1008", "file edited before the new agent reads it: ACK \(editedBefore)")
        restart = {
            guard replace(), waitFor(15, { VideoEncodeState.adopted(for: plist, on: loopback) != nil }) else { return false }
            return (try? write(plist, cap: 3_686_400, bitrate: 26)) != nil
        }
        let editedAfter = size(patient.apply(request: request(26)))
        expect(editedAfter == "1792x1008", "file edited after the new agent read it, before the ACK: ACK \(editedAfter)")

        // There was no key when the request came; the new agent reads one.
        stopAll()
        try write(plist, cap: nil)
        _ = start()
        _ = waitFor(15) { VideoEncodeState.adopted(for: plist, on: loopback) != nil }
        restart = { stopAll(); try? write(plist, cap: 2_359_296, bitrate: 27); return start() != nil }
        let added = size(patient.apply(request: request(27)))
        expect(added == "2048x1152", "key added during the restart: ACK \(added)")

        // The new agent serves with a key that is gone from the file again.
        stopAll()
        try write(plist, cap: nil, bitrate: 27)
        restart = {
            stopAll()
            try? write(plist, cap: 2_359_296, bitrate: 28)
            guard start() != nil, waitFor(15, { VideoEncodeState.adopted(for: plist, on: loopback) != nil }) else { return false }
            return (try? write(plist, cap: nil, bitrate: 28)) != nil
        }
        let gone = size(patient.apply(request: request(28)))
        expect(gone == "2048x1152", "key added and removed during the restart, the new agent has it: ACK \(gone)")
        try write(plist, cap: 2_359_296, bitrate: 28)

        // Two requests, and the restart of the first takes longer than the
        // second may wait.
        let before = restarts
        let ahead = Answer()
        restart = { usleep(4_000_000); return false }
        DispatchQueue.global().async { ahead.set(brief.apply(request: request(29))) }
        _ = waitFor(5) { PersistedVideoSettings.load(from: plist).bitrateMbps == 29 }
        let behind = brief.apply(request: request(30))
        _ = waitFor(10) { ahead.ack != nil }
        let storedBitrate = PersistedVideoSettings.load(from: plist).bitrateMbps
        expect(refused(behind) && ahead.ack.map(refused) == true && restarts == before + 1 && storedBitrate == 29,
               "a request that waited too long behind another: \(size(behind)), nothing stored, no second restart")

        // --max-encode-pixels on the agent and the key in the file.
        for (ceiling, cap, want) in [("921600", 2_359_296, "1280x720"), ("5308416", 2_359_296, "2048x1152")] {
            stopAll()
            try write(plist, cap: cap)
            _ = start(["--max-encode-pixels", ceiling])
            let got = size(patient.apply(request: request(25)))
            expect(got == want, "agent with --max-encode-pixels \(ceiling), key \(cap): ACK \(got), want \(want)")
        }

        // The agent cannot announce: it goes on without the cap, and the control
        // service does not guess.
        stopAll()
        let path = VideoEncodeState.path(for: plist, on: loopback)
        try FileManager.default.removeItem(atPath: path)
        try FileManager.default.createDirectory(atPath: path, withIntermediateDirectories: false)
        let silent = start()
        let logged = waitFor(15) { silent?.log.contains("maxEncodePixels=2359296 not used") == true }
        let unannounced = timed { brief.apply(request: request(25)) }
        let serves = silent?.isRunning == true && !inputPortIsFree()
        let noAnswer = refused(unannounced.ack) && refused(brief.currentAck(ignored: true))
        expect(logged && serves && noAnswer && (1_000..<5_000).contains(unannounced.ms),
               "state file cannot be written: agent goes on and logs that it does not use the cap, "
               + "\(size(unannounced.ack)) after \(unannounced.ms) ms")
        try FileManager.default.removeItem(atPath: path)
        let left = try FileManager.default.contentsOfDirectory(atPath: plist.deletingLastPathComponent().path)
        expect(!left.contains { $0.hasSuffix(".tmp") }, "no temporary state file left")
    }

    // MARK: the bound on the wait

    private static func waitChecks(_ expect: (Bool, String) -> Void) throws {
        expect(VideoSettingsController.defaultAnswerWithin < 1_500_000_000, "the wait ends before the viewer's 1500 ms do")
        let slow = Process()
        slow.executableURL = URL(fileURLWithPath: "/bin/sleep")
        slow.arguments = ["30"]
        try slow.run()
        let start = VideoEncodeState.now()
        let gaveUp = !VideoSettingsController.finished(slow, by: start + 200_000_000)
        let ms = Int((VideoEncodeState.now() - start) / 1_000_000)
        slow.terminate()
        let noticed = VideoSettingsController.finished(slow, by: VideoEncodeState.now() + 5_000_000_000)
        expect(gaveUp && (200..<5_000).contains(ms) && noticed, "a launchctl that does not end is given up after \(ms) ms")
        slow.waitUntilExit()
    }
}
