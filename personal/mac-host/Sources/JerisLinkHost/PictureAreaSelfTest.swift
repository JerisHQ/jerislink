import Darwin
import Foundation
@preconcurrency import ScreenCaptureKit

/// `JerisLinkHost --self-test` part for PictureArea: where the picture is in
/// the encoded frame, and that a position on its edge is on the display's edge
/// by the time the input helper gets it.
enum PictureAreaSelfTest {
    private typealias Point = InputHelperClient.NormalizedPoint
    private typealias Event = FakeInputHelper.Event
    private static let loopback = ListenConfig.loopbackIP

    static func run() -> Int32 {
        var failures = 0
        func expect(_ ok: Bool, _ name: String) {
            print("\(ok ? "PASS" : "FAIL") picture area: \(name)")
            if !ok { failures += 1 }
        }
        sizeChecks(expect)
        borderChecks(expect)
        noBorderChecks(expect)
        captureChecks(expect)
        signalChecks(expect)
        listenerChecks(expect)
        productChecks(expect)
        print("picture area self-test: \(failures == 0 ? "ok" : "\(failures) failed")")
        return failures == 0 ? 0 : 1
    }

    /// A display, the size it is encoded at, and the border on each side.
    private struct Case {
        let display, frame, border: (x: Int, y: Int)
        var area: PictureArea {
            PictureArea(displayWidth: display.x, displayHeight: display.y, width: frame.x, height: frame.y)
        }
        var name: String { "\(display.x)x\(display.y) in \(frame.x)x\(frame.y)" }
    }

    private static let bordered = [
        Case(display: (1920, 1080), frame: (1920, 1088), border: (0, 4)),
        Case(display: (2880, 1800), frame: (2880, 1808), border: (0, 4)),
        Case(display: (5120, 2160), frame: (4432, 1856), border: (16, 0)),
        Case(display: (3456, 2234), frame: (3456, 2240), border: (0, 3)),
    ]
    private static let borderless = [
        Case(display: (3840, 2160), frame: (3840, 2160), border: (0, 0)),
        Case(display: (2560, 1440), frame: (2560, 1440), border: (0, 0)),
        Case(display: (5120, 2880), frame: (3840, 2160), border: (0, 0)),
    ]

    // MARK: numbers

    private static func sizeChecks(_ expect: (Bool, String) -> Void) {
        for c in bordered + borderless {
            let encoded = EncodeLimit().streamSize(width: c.display.x, height: c.display.y)
            let a = c.area
            let rect = CGRect(x: c.border.x, y: c.border.y, width: c.frame.x - 2 * c.border.x, height: c.frame.y - 2 * c.border.y)
            expect(encoded == c.frame && (a.borderX, a.borderY) == c.border && a.rect == rect,
                   "\(c.name): border \(a.borderX),\(a.borderY)")
        }
        // A fixed size while the display changes: from borders at the sides to
        // none, to another size of the same shape, to borders above and below.
        let fixed = PictureArea(displayWidth: 2560, displayHeight: 1600, width: 1920, height: 1080)
        let whole = PictureArea(displayWidth: 2560, displayHeight: 1440, width: 1920, height: 1080)
        expect(fixed.rect == CGRect(x: 96, y: 0, width: 1728, height: 1080) && fixed.holds(displayWidth: 2560, displayHeight: 1600)
               && !fixed.holds(displayWidth: 2560, displayHeight: 1440) && !whole.hasBorder
               && whole.holds(displayWidth: 3840, displayHeight: 2160) && !whole.holds(displayWidth: 5120, displayHeight: 2160),
               "1920x1080 whatever the display: a new place only for a display of another shape")
    }

    /// Pixel `i` of `size` as the viewer sends it.
    private static func viewer(_ i: Int, of size: Int) -> UInt16 { UInt16((Double(i) / Double(size - 1) * 65535).rounded()) }
    /// The display pixel the input helper puts the pointer on.
    private static func helper(_ n: UInt16, of size: Int) -> Double { Double(n) / 65535 * Double(size - 1) }

    private static func borderChecks(_ expect: (Bool, String) -> Void) {
        for c in bordered {
            let a = c.area, w = c.frame.x, h = c.frame.y
            func at(_ x: Int, _ y: Int) -> Point { a.onDisplay(Point(nx: viewer(x, of: w), ny: viewer(y, of: h))) }

            let left = c.border.x, right = w - 1 - left, top = c.border.y, bottom = h - 1 - top
            expect(at(left, top) == Point(nx: 0, ny: 0) && at(right, top) == Point(nx: 65535, ny: 0)
                   && at(left, bottom) == Point(nx: 0, ny: 65535) && at(right, bottom) == Point(nx: 65535, ny: 65535),
                   "\(c.name): the picture's corners are the display's corners")

            let outside = (0...left).allSatisfy { at($0, h / 2).nx == 0 && at(w - 1 - $0, h / 2).nx == 65535 }
                && (0...top).allSatisfy { at(w / 2, $0).ny == 0 && at(w / 2, h - 1 - $0).ny == 65535 }
            expect(outside, "\(c.name): the border is the display's nearest edge")

            // Every pixel of the picture against the display pixel it shows.
            var off = 0.0, asSent = 0.0
            func check(_ i: Int, _ first: Int, _ last: Int, _ size: Int, _ display: Int, _ mapped: UInt16) {
                let shows = Double(i - first) / Double(last - first) * Double(display - 1)
                off = max(off, abs(helper(mapped, of: display) - shows))
                asSent = max(asSent, abs(helper(viewer(i, of: size), of: display) - shows))
            }
            for x in left...right { check(x, left, right, w, c.display.x, at(x, 0).nx) }
            for y in top...bottom { check(y, top, bottom, h, c.display.y, at(0, y).ny) }
            expect(off < 0.1 && asSent > 2.9,
                   String(format: "\(c.name): every pixel hits the display pixel it shows (off by %.2f, as sent by %.2f)", off, asSent))
        }
        let wide = bordered[2].area, high = bordered[0].area
        expect((0...UInt16.max).allSatisfy { wide.onDisplay(Point(nx: 0, ny: $0)).ny == $0 && high.onDisplay(Point(nx: $0, ny: 0)).nx == $0 },
               "along the axis without a border every position stays as it is")
    }

    private static func noBorderChecks(_ expect: (Bool, String) -> Void) {
        for c in borderless {
            let a = c.area
            expect(!a.hasBorder && (0...UInt16.max).allSatisfy { a.onDisplay(Point(nx: $0, ny: ~$0)) == Point(nx: $0, ny: ~$0) },
                   "\(c.name): no border, every position stays as it is")
        }
    }

    private static func captureChecks(_ expect: (Bool, String) -> Void) {
        let untouched = SCStreamConfiguration().destinationRect
        for c in bordered + borderless {
            let config = SCStreamConfiguration()
            ScreenCaptureHost.place(c.area, in: config)
            expect(config.destinationRect == (c.area.hasBorder ? c.area.rect : untouched),
                   "\(c.name): ScreenCaptureKit is \(c.area.hasBorder ? "told where the picture goes" : "configured as before")")
        }
    }

    // MARK: from the capturing process to the one that sends input

    private static func signalChecks(_ expect: (Bool, String) -> Void) {
        let name = PictureAreaSignal.name(bindIP: "selftest-signal.\(getpid())")
        let video = PictureAreaSignal(name: name), control = PictureAreaSignal(name: name)
        let another = PictureAreaSignal(name: name + ".another")
        expect(control.latest() == nil, "nothing announced: no area")
        for c in bordered + borderless {
            expect(c.area.packed.flatMap(PictureArea.init(packed:)) == c.area && video.announce(c.area)
                   && waitFor { control.latest() == c.area }, "\(c.name): the area arrives")
        }
        let late = PictureAreaSignal(name: name)
        expect(late.latest() == borderless.last?.area && control.latest() == late.latest(),
               "a control service that starts later has it too")
        expect(another.latest() == nil, "a host on another address does not")
        let large = PictureArea(displayWidth: 1920, displayHeight: 1080, width: 70_000, height: 40_000)
        expect(!video.announce(large) && control.latest() == borderless.last?.area, "an area that does not fit is not announced")
    }

    /// The input the helper got: all events but the start and end of a session.
    private static func input(_ helper: FakeInputHelper) -> [Event] {
        helper.snapshot().filter { $0.type != InputHelperClient.sessionStartType && $0.type != InputHelperClient.sessionEndType }
    }

    /// The viewer moves to `at`, presses and scrolls there; with `relay` the
    /// video service passes on a move from UDP as well. True when all of it
    /// reaches the helper at `want`.
    private static func arrives(_ at: Point, as want: Point, _ helper: FakeInputHelper, _ viewer: MRC1Client,
                                relay: LocalControlMouseClient? = nil) -> Bool {
        func bytes(_ p: Point) -> [UInt8] { [UInt8(p.nx >> 8), UInt8(p.nx & 0xff), UInt8(p.ny >> 8), UInt8(p.ny & 0xff)] }
        let move = Event(type: 0x24, payload: bytes(want)), pinned = Event(type: InputHelperClient.pointerAtType, payload: bytes(want))
        let press = Event(type: 0x25, payload: [0, 1, 1]), scroll = Event(type: 0x22, payload: [0, 0, 0, 120])
        let before = input(helper).count
        var expected = [move, pinned, press, move, pinned, scroll]
        for event in [press, scroll] {
            guard viewer.send(type: 0x24, payload: bytes(at)), viewer.send(type: event.type, payload: event.payload) else { return false }
        }
        _ = waitFor { input(helper).count >= before + expected.count }
        if let relay {
            expected.append(move)
            _ = relay.sendMouseMoveNormalized(nx: at.nx, ny: at.ny)
            _ = waitFor { input(helper).count >= before + expected.count }
        }
        let got = Array(input(helper).dropFirst(before))
        func hex(_ events: [Event]) -> String {
            events.map { ([$0.type] + $0.payload).map { String(format: "%02x", $0) }.joined() }.joined(separator: " ")
        }
        if got != expected { print("picture area: helper got \(hex(got)), not \(hex(expected))") }
        return got == expected
    }

    /// Through the real direct listener, loopback relay, ControlServer and
    /// InputHelperClient, all on one connection while the area changes.
    private static func listenerChecks(_ expect: (Bool, String) -> Void) {
        let name = PictureAreaSignal.name(bindIP: "selftest-listener.\(getpid())")
        let video = PictureAreaSignal(name: name), control = PictureAreaSignal(name: name)
        guard let helper = FakeInputHelper.start() else { return expect(false, "listeners: fake input helper listens") }
        defer { helper.stop() }
        guard let port = ControlServiceSelfTest.freeLoopbackPort(), let relayPort = ControlServiceSelfTest.freeLoopbackPort(),
              port != relayPort,
              let servers = try? ControlService.startServers(bindIP: loopback, clientIP: loopback, port: port, relayPort: relayPort,
                                                             inject: true, helper: InputHelperClient(port: helper.port, pictureArea: control)),
              let client = MRC1Client(port: port) else { return expect(false, "listeners: they start and a viewer connects") }
        defer { client.close(); servers.forEach { $0.stop() } }
        let relay = LocalControlMouseClient(port: relayPort)

        let positions = bordered.map { c in
            (first: Point(nx: viewer(c.border.x, of: c.frame.x), ny: viewer(c.border.y, of: c.frame.y)),
             last: Point(nx: viewer(c.frame.x - 1 - c.border.x, of: c.frame.x), ny: viewer(c.frame.y - 1 - c.border.y, of: c.frame.y)))
        }
        func unchanged() -> Bool {
            positions.allSatisfy { arrives($0.first, as: $0.first, helper, client, relay: relay) && arrives($0.last, as: $0.last, helper, client, relay: relay) }
        }
        expect(unchanged(), "listeners, nothing announced: positions reach the helper as sent")
        for (c, at) in zip(bordered, positions) {
            let known = video.announce(c.area) && waitFor { control.latest() == c.area }
            expect(known && arrives(at.first, as: Point(nx: 0, ny: 0), helper, client, relay: relay)
                   && arrives(at.last, as: Point(nx: 65535, ny: 65535), helper, client, relay: relay),
                   "listeners, \(c.name): the picture's first and last pixel reach the helper as the display's")
        }
        let plain = borderless[0]
        expect(video.announce(plain.area) && waitFor { control.latest() == plain.area } && unchanged(),
               "listeners, \(plain.name) after that: positions reach the helper as sent")
    }

    /// The input clients the product makes itself read the area announced for
    /// their address: the control service that launchd starts, and the listener
    /// of a host that captures in the same process. The announcement goes out
    /// under the real name and the service takes the send socket's real path,
    /// both of which an installed host uses, so this runs only with
    /// JERISLINK_SELFTEST_LAUNCHD=1, and never when launchd has such a host.
    private static func productChecks(_ expect: (Bool, String) -> Void) {
        guard ProcessInfo.processInfo.environment["JERISLINK_SELFTEST_LAUNCHD"] == "1" else {
            print("SKIP picture area: the product's own input clients (JERISLINK_SELFTEST_LAUNCHD not 1)")
            return
        }
        guard !EncodeLimitSelfTest.agentsInLaunchd() else {
            return expect(false, "the product's own input clients: needs no JerisLink agents in launchd")
        }
        let c = bordered[0], video = PictureAreaSignal(bindIP: loopback)
        let last = Point(nx: 65535, ny: viewer(c.frame.y - 1 - c.border.y, of: c.frame.y))
        // Afterwards the address has the area it had, or one that leaves positions as sent.
        let before = video.latest() ?? borderless[0].area
        defer { unsetenv("JERISLINK_INPUT_HELPER_PORT"); _ = video.announce(before) }
        /// `start`: a host on `port`, whose input client finds the fake helper. Returns how to stop it.
        func check(_ name: String, _ start: (_ port: UInt16) throws -> () -> Void) {
            guard let helper = FakeInputHelper.start(), let port = ControlServiceSelfTest.freeLoopbackPort() else {
                return expect(false, "\(name): fake input helper listens")
            }
            defer { helper.stop() }
            setenv("JERISLINK_INPUT_HELPER_PORT", "\(helper.port)", 1)
            do {
                let stop = try start(port)
                defer { stop() }
                var client: MRC1Client?
                guard waitFor(15, { client = MRC1Client(port: port); return client != nil }), let client else {
                    return expect(false, "\(name): a viewer connects")
                }
                defer { client.close() }
                expect(arrives(last, as: Point(nx: 65535, ny: 65535), helper, client),
                       "\(name): the picture's last pixel reaches the helper as the display's")
            } catch { expect(false, "\(name): starts (\(error))") }
        }
        expect(video.announce(c.area), "announced for \(loopback)")
        check("host in one process") { port in
            let listener = ControlServer.legacyListener(bindIP: loopback, allowedClientIP: loopback, port: port, inject: true)
            try listener.start()
            return { listener.stop() }
        }
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("jerislink-picture-area-\(getpid())", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: dir) }
        check("--service control") { port in
            try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
            let service = try EncodeLimitSelfTest.Agent(dir.appendingPathComponent("video-settings.plist"),
                                                        ["--control-inject", "--control-port", "\(port)", "--relay-port", "0"],
                                                        service: "control")
            return { service.stop() }
        }
    }

    private static func waitFor(_ seconds: Double = 5, _ condition: () -> Bool) -> Bool {
        let deadline = Date().addingTimeInterval(seconds)
        while !condition() {
            guard Date() < deadline else { return false }
            usleep(5_000)
        }
        return true
    }
}
