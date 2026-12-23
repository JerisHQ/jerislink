import Darwin
import Foundation
@preconcurrency import ScreenCaptureKit

/// `JerisLinkHost --self-test` part for PictureArea: where the picture is in
/// the encoded frame, that a position on its edge is on the display's edge by
/// the time the input helper gets it, and that this holds for the host the
/// viewer is on, for as long as its capture runs.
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
        frameChecks(expect)
        lifecycleChecks(expect)
        senderChecks(expect)
        let dir = FileManager.default.temporaryDirectory.appendingPathComponent("jlpa-\(getpid())", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: dir) }
        listenerChecks(dir, expect)
        hostChecks(dir, expect)
        linkChecks(dir, expect)
        productChecks(dir, expect)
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
        expect(bordered.allSatisfy { c in
            let sent = inside(c), once = c.area.onDisplay(sent)
            return once != sent && c.area.onDisplay(once) != once
                && bordered.allSatisfy { $0.name == c.name || $0.area.onDisplay(sent) != once }
        }, "inside the picture, another host's area or a second conversion gives another position")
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

    // MARK: which capture the area belongs to

    private final class Box<T>: @unchecked Sendable {
        private let lock = NSLock()
        private var stored: T
        init(_ value: T) { stored = value }
        var value: T { lock.lock(); defer { lock.unlock() }; return stored }
        func update(_ change: (inout T) -> Void) { lock.lock(); change(&stored); lock.unlock() }
    }

    private static func lifecycleChecks(_ expect: (Bool, String) -> Void) {
        let a = bordered[0].area, b = bordered[2].area
        let published = Box<[PictureArea?]>([])
        let picture = CapturedPicture { area in published.update { $0.append(area) } }
        let first = picture.begin(a)
        expect(published.value.isEmpty, "a capture that starts: no area before its first frame")
        picture.firstFrameSent(first)
        expect(published.value == [a], "its first frame is sent: the area is in use")
        let second = picture.begin(b)
        expect(published.value == [a], "a restart for a new display mode: the old area until the first new frame")
        picture.end(first)
        expect(published.value == [a], "the old capture stops late: nothing changes for the new one")
        picture.firstFrameSent(first)
        expect(published.value == [a], "the old capture's first frame is reported late: nothing changes either")
        picture.firstFrameSent(second)
        expect(published.value == [a, b], "the first new frame is sent: the new area")
        picture.end(second)
        picture.end(second)
        picture.firstFrameSent(second)
        expect(published.value == [a, b, nil], "the capture ends: no area, and a late frame does not bring it back")
        picture.firstFrameSent(picture.begin(a))
        let failed = picture.begin(b)
        picture.end(failed)
        picture.firstFrameSent(failed)
        expect(published.value == [a, b, nil, a, nil], "a restart that fails: the old area is gone as well")
    }

    /// `whenNextFrameIsSent` on the real sender: the moment the area above
    /// comes into use.
    private static func senderChecks(_ expect: (Bool, String) -> Void) {
        guard let rx = UDPAuthSelfTest.udpSocket() else { return expect(false, "sender: socket") }
        defer { Darwin.close(rx.fd) }
        guard let sender = try? UDPFrameSender(bindIP: loopback, clientIP: loopback, clientPort: rx.port, packetBytes: 1200,
                                               pacing: UDPPacing(mbps: 10, burstBytes: 2400)) else { return expect(false, "sender: starts") }
        let gate = Box(false), asked = Box(false), notices = Box<[String]>([])
        sender.setStreamGate {
            let open = gate.value
            asked.update { $0 = true }
            return open
        }
        /// Sends a frame of 1180 bytes a packet and counts the packets until
        /// none comes for 300 ms; a slow machine has 5 s for the `wanted`.
        func packets(_ id: UInt64, _ wanted: Int, bytes: Int = 3000, meanwhile: () -> Void = {}) -> Int {
            sender.send(frameID: id, data: Data(repeating: UInt8(id), count: bytes), keyFrame: id == 1)
            meanwhile()
            let deadline = Date().addingTimeInterval(5)
            var n = 0
            while true {
                if UDPAuthSelfTest.receiveUDP(rx.fd) != nil { n += 1 } else if n >= wanted || Date() > deadline { return n }
            }
        }
        /// The notice comes after the last packet, from the sending thread.
        func told(_ want: [String]) -> Bool { waitFor { notices.value == want } }
        sender.whenNextFrameIsSent { notices.update { $0.append("a") } }
        // The gate opens for the next frame, so this one has to have asked it.
        let held = packets(1, 0) == 0 && waitFor { asked.value }
        expect(held && notices.value.isEmpty, "sender: a frame the viewer may not have does not count as sent")
        gate.update { $0 = true }
        expect(packets(2, 3) == 3 && told(["a"]), "sender: the next one that goes out does")
        expect(packets(3, 3) == 3 && notices.value == ["a"], "sender: only the first one")
        // 100 kB take 80 ms at this pace, so this frame is still on its way.
        let old = packets(4, 85, bytes: 100_000) { sender.whenNextFrameIsSent { notices.update { $0.append("b") } } }
        expect(old == 85 && notices.value == ["a"], "sender: a frame from before does not count for the new capture (\(old) packets)")
        expect(packets(5, 3) == 3 && told(["a", "b"]), "sender: the new capture's first frame does")

        // Every packet fails while the session has no viewer.
        let session = UDPSessionState(requireTags: false)
        func failed(_ n: Int) -> Bool {
            sender.statsLine().split(separator: " ").contains { $0.hasPrefix("session_drops=") && Int($0.dropFirst(14)) ?? 0 >= n }
        }
        sender.setSession(session)
        sender.whenNextFrameIsSent { notices.update { $0.append("c") } }
        let nothing = packets(6, 0) == 0 && waitFor { failed(3) }
        // On a still display no frame may follow the one that lost packets.
        // The gate is asked before the frame and then at most once a packet,
        // so the first packet has failed when the viewer is back.
        let asks = Box(0), before = Box<[String]>([])
        sender.setStreamGate {
            asks.update { $0 += 1 }
            // The sending thread is done with frame 6 here.
            if asks.value == 1 { before.update { $0 = notices.value } }
            if asks.value == 3 { session.set(UDPPeerSession(generation: 1, peerIP: loopback, sessionKey: nil)) }
            return true
        }
        let rest = packets(7, 1, bytes: 100_000)
        expect(nothing && before.value == ["a", "b"], "sender: a frame of which no packet left does not count")
        expect((1..<85).contains(rest) && told(["a", "b", "c"]),
               "sender: a frame that lost packets to a send error does, no other may come (\(rest) of 85 packets)")
    }

    // MARK: from the capturing process to the one that sends input

    private static func frameChecks(_ expect: (Bool, String) -> Void) {
        func received(_ area: PictureArea?) -> (bindIP: String, area: PictureArea?)? {
            guard let f = SessionLinkWire.encodePicture(area, bindIP: loopback), f.count >= 7, Array(f[0..<4]) == SessionLinkWire.magic,
                  f[4] == SessionLinkWire.typePicture, Int(f[5]) << 8 | Int(f[6]) == f.count - 7,
                  f.count - 7 <= SessionLinkWire.maxBody else { return nil }
            return SessionLinkWire.decodePicture(Array(f[7...]))
        }
        expect((bordered + borderless).allSatisfy { c in received(c.area).map { $0.bindIP == loopback && $0.area == c.area } == true },
               "session link: every area arrives as it was, with the address")
        expect(received(nil).map { $0.bindIP == loopback && $0.area == nil } == true, "session link: so does \"no capture\"")
        let ip = [UInt8(loopback.utf8.count)] + Array(loopback.utf8), size: [UInt8] = [7, 128, 4, 64, 0, 0, 0, 4]
        func body(_ numbers: [UInt8]) -> [UInt8] { ip + numbers }
        let noAddress: [[UInt8]] = [[], [9], Array(ip.dropLast()), [9] + Array("127-0-0-1".utf8)]
        let noArea: [[UInt8]] = [Array(size.dropLast()), size + [0], [0, 8, 0, 8, 0, 0, 0, 4], [0, 0, 0, 0, 0, 0, 0, 0]]
        let malformed = noAddress + noArea.map(body)
        expect(SessionLinkWire.decodePicture(body(size))?.area == bordered[0].area
               && malformed.allSatisfy { SessionLinkWire.decodePicture($0) == nil }, "session link: \(malformed.count) malformed frames are refused")
        expect(SessionLinkWire.encodePicture(tooLarge, bindIP: loopback) == nil, "session link: an area that does not fit is not sent")
    }
    private static let tooLarge = PictureArea(displayWidth: 1920, displayHeight: 1080, width: 70_000, height: 40_000)

    /// The input the helper got: all events but the start and end of a session.
    private static func input(_ helper: FakeInputHelper) -> [Event] {
        helper.snapshot().filter { $0.type != InputHelperClient.sessionStartType && $0.type != InputHelperClient.sessionEndType }
    }

    /// The viewer moves to `at`, presses and scrolls there, and with `udp`
    /// moves there over UDP as well. True when all of it reaches a helper at
    /// `want`.
    private static func arrives(_ at: Point, as want: Point, _ helper: FakeInputHelper, _ viewer: MRC1Client,
                                udp: UDPMoves? = nil) -> Bool {
        func bytes(_ p: Point) -> [UInt8] { [UInt8(p.nx >> 8), UInt8(p.nx & 0xff), UInt8(p.ny >> 8), UInt8(p.ny & 0xff)] }
        let move = Event(type: 0x24, payload: bytes(want)), pinned = Event(type: InputHelperClient.pointerAtType, payload: bytes(want))
        let press = Event(type: 0x25, payload: [0, 1, 1]), scroll = Event(type: 0x22, payload: [0, 0, 0, 120])
        let expected = [move, pinned, press, move, pinned, scroll]
        let before = input(helper).count
        for event in [press, scroll] {
            guard viewer.send(type: 0x24, payload: bytes(at)), viewer.send(type: event.type, payload: event.payload) else { return false }
        }
        _ = waitFor { input(helper).count >= before + expected.count }
        let got = Array(input(helper).dropFirst(before))
        func hex(_ events: [Event]) -> String {
            events.map { ([$0.type] + $0.payload).map { String(format: "%02x", $0) }.joined() }.joined(separator: " ")
        }
        if got != expected { print("picture area: helper got \(hex(got)), not \(hex(expected))") }
        guard got == expected, let udp else { return got == expected }
        let earlier = input(udp.helper).count
        udp.send(at)
        _ = waitFor { input(udp.helper).count > earlier }
        let moved = Array(input(udp.helper).dropFirst(earlier))
        if moved != [move] { print("picture area: over UDP the helper got \(hex(moved)), not \(hex([move]))") }
        return moved == [move]
    }

    /// The UDP listener of a host that captures, and a viewer's socket for it.
    /// It passes moves on to a control service's relay.
    private final class UDPMoves {
        /// The one behind that control service.
        let helper: FakeInputHelper
        private let server: MouseMoveUDPServer, socket: Int32, port: UInt16
        private var sequence: UInt8 = 0

        init?(_ area: PictureAreaInUse, relayPort: UInt16, helper: FakeInputHelper) {
            let socket = Darwin.socket(AF_INET, SOCK_DGRAM, 0)
            guard socket >= 0 else { return nil }
            guard let (server, port) = UDPMoves.listen(area, relayPort) else { Darwin.close(socket); return nil }
            self.helper = helper
            self.server = server
            self.socket = socket
            self.port = port
        }

        /// A port that is free for TCP can be in use for UDP: tries a few.
        private static func listen(_ area: PictureAreaInUse, _ relayPort: UInt16) -> (MouseMoveUDPServer, UInt16)? {
            for _ in 0..<5 {
                guard let port = ControlServiceSelfTest.freeLoopbackPort() else { return nil }
                let server = MouseMoveUDPServer(bindIP: loopback, allowedClientIP: loopback, port: port, relayPort: relayPort, pictureArea: area)
                if (try? server.start()) != nil { return (server, port) }
            }
            return nil
        }

        func send(_ at: Point) {
            sequence += 1
            let bytes: [UInt8] = [0x4d, 0x52, 0x4d, 0x31, 1, 0x24, 0, 0, 0, sequence,
                                  UInt8(at.nx >> 8), UInt8(at.nx & 0xff), UInt8(at.ny >> 8), UInt8(at.ny & 0xff)]
            var to = ControlServiceSelfTest.loopbackAddress(port: port)
            _ = withUnsafePointer(to: &to) {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    Darwin.sendto(socket, bytes, bytes.count, 0, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }
        }

        func stop() { server.stop(); Darwin.close(socket) }
    }

    /// The viewer's positions for the first and the last pixel of the picture.
    private static func corners(_ c: Case) -> (first: Point, last: Point) {
        (Point(nx: viewer(c.border.x, of: c.frame.x), ny: viewer(c.border.y, of: c.frame.y)),
         Point(nx: viewer(c.frame.x - 1 - c.border.x, of: c.frame.x), ny: viewer(c.frame.y - 1 - c.border.y, of: c.frame.y)))
    }

    /// A quarter in from the left and the top. An area with a thicker border
    /// puts the first and the last pixel at the display's edges as well, but
    /// not this one.
    private static func inside(_ c: Case) -> Point {
        Point(nx: viewer(c.frame.x / 4, of: c.frame.x), ny: viewer(c.frame.y / 4, of: c.frame.y))
    }

    /// The control side of a host with an input helper of its own, and a
    /// viewer connected to it.
    private final class Host {
        let helper: FakeInputHelper, viewer: MRC1Client, relayPort: UInt16
        private let servers: [ControlServer]
        private var udp: UDPMoves?

        /// A control service, and the UDP listener of its video service.
        init?(_ area: PictureAreaInUse, video: PictureAreaInUse) {
            guard let helper = FakeInputHelper.start() else { return nil }
            guard let port = ControlServiceSelfTest.freeLoopbackPort(), let relayPort = ControlServiceSelfTest.freeLoopbackPort(), port != relayPort,
                  let servers = try? ControlService.startServers(bindIP: loopback, clientIP: loopback, port: port, relayPort: relayPort,
                                                                 inject: true, helper: InputHelperClient(port: helper.port, pictureArea: area))
            else { helper.stop(); return nil }
            guard let viewer = MRC1Client(port: port), let udp = UDPMoves(video, relayPort: relayPort, helper: helper) else {
                helper.stop(); servers.forEach { $0.stop() }; return nil
            }
            self.helper = helper
            self.viewer = viewer
            self.servers = servers
            self.relayPort = relayPort
            self.udp = udp
        }

        /// The listeners of a host that captures in the same process. Its
        /// moves over UDP go to the relay of `installed`, as they do on a Mac
        /// where launchd runs the services.
        init?(singleProcess area: PictureAreaInUse, installed: Host) {
            guard let helper = FakeInputHelper.start() else { return nil }
            setenv("JERISLINK_INPUT_HELPER_PORT", "\(helper.port)", 1)
            defer { unsetenv("JERISLINK_INPUT_HELPER_PORT") }
            guard let port = ControlServiceSelfTest.freeLoopbackPort() else { helper.stop(); return nil }
            let listener = ControlServer.legacyListener(bindIP: loopback, allowedClientIP: loopback, port: port, inject: true,
                                                        clipboard: FakeClipboard(text: nil), pictureArea: area)
            guard (try? listener.start()) != nil else { helper.stop(); return nil }
            guard let viewer = MRC1Client(port: port),
                  let udp = UDPMoves(area, relayPort: installed.relayPort, helper: installed.helper) else {
                helper.stop(); listener.stop(); return nil
            }
            self.helper = helper
            self.viewer = viewer
            self.udp = udp
            servers = [listener]
            relayPort = installed.relayPort
        }

        /// The video service ends, its UDP listener with it.
        func stopUDP() { udp?.stop(); udp = nil }

        func stop() { viewer.close(); stopUDP(); servers.forEach { $0.stop() }; helper.stop() }

        /// The picture's first and last pixel reach the helper as the display's,
        /// and one inside it converted once with this picture's area.
        func maps(_ c: Case) -> Bool {
            let at = corners(c), within = inside(c)
            return arrives(at.first, as: Point(nx: 0, ny: 0), helper, viewer, udp: udp)
                && arrives(at.last, as: Point(nx: 65535, ny: 65535), helper, viewer, udp: udp)
                && arrives(within, as: c.area.onDisplay(within), helper, viewer, udp: udp)
        }

        /// The same positions reach it as the viewer sent them.
        func passes(_ c: Case) -> Bool {
            let at = corners(c)
            return [at.first, at.last, inside(c)].allSatisfy { arrives($0, as: $0, helper, viewer, udp: udp) }
        }
    }

    private static func linkServer(_ path: URL, _ area: PictureAreaInUse,
                                   peerCheck: @escaping SessionLinkServer.PeerCheck = { SessionLinkServer.isSameProgram($0) }) -> SessionLinkServer? {
        let server = SessionLinkServer(path: path.path, broker: SessionBroker(passwordMode: false) { _ in }, bindIP: loopback,
                                       pictureArea: area, peerCheck: peerCheck)
        return (try? server.start()) == nil ? nil : server
    }

    private static func videoLink(_ path: URL, serverCheck: @escaping @Sendable (Int32) -> Bool = { SessionLinkServer.isSameProgram($0) }) -> SessionLinkClient {
        let client = SessionLinkClient(path: path.path, state: UDPSessionState(requireTags: false), retry: 0.05, serverCheck: serverCheck)
        client.start()
        return client
    }

    /// One control service and one video service, joined by the real session
    /// link: direct listener, UDP listener, loopback relay, ControlServer and
    /// InputHelperClient, all on one connection while captures come and go.
    private static func listenerChecks(_ dir: URL, _ expect: (Bool, String) -> Void) {
        let area = PictureAreaInUse(), own = PictureAreaInUse(), path = dir.appendingPathComponent("a")
        guard let server = linkServer(path, area), let host = Host(area, video: own) else {
            return expect(false, "listeners: they start and a viewer connects")
        }
        let video = videoLink(path)
        defer { video.stop(); host.stop(); server.stop() }
        let picture = CapturedPicture { own.set($0); video.announce($0, bindIP: loopback) }

        expect(bordered.allSatisfy(host.passes), "listeners, nothing announced: positions reach the helper as sent")
        var shown: Case?
        for c in bordered {
            let capture = picture.begin(c.area)
            let before = shown.map(host.maps) ?? host.passes(c)
            picture.firstFrameSent(capture)
            expect(before && waitFor { area.latest() == c.area } && host.maps(c),
                   "listeners, \(c.name): the picture's first and last pixel reach the helper as the display's, from the first frame on")
            shown = c
        }
        let plain = borderless[0]
        picture.firstFrameSent(picture.begin(plain.area))
        expect(waitFor { area.latest() == plain.area } && bordered.allSatisfy(host.passes),
               "listeners, \(plain.name) after that: positions reach the helper as sent")

        func start(_ c: Case) -> UInt64? {
            let capture = picture.begin(c.area)
            picture.firstFrameSent(capture)
            return waitFor { area.latest() == c.area } && host.maps(c) ? capture : nil
        }
        let c = bordered[0]
        var running = start(c)
        if let running { picture.end(running) }
        expect(running != nil && waitFor { area.latest() == nil } && host.passes(c), "listeners, the capture stops: positions reach the helper as sent")
        running = start(c)
        picture.end(picture.begin(bordered[1].area))
        expect(running != nil && waitFor { area.latest() == nil } && host.passes(c),
               "listeners, the capture fails to start again: positions reach the helper as sent")
    }

    /// Hosts on one address with different ports and encoded sizes: each one
    /// places the pointer by its own picture, whichever captures last. The
    /// moves that the hosts in one process get over UDP go through the first
    /// control service, which has another picture.
    private static func hostChecks(_ dir: URL, _ expect: (Bool, String) -> Void) {
        let areas = (0..<4).map { _ in PictureAreaInUse() }, own = (0..<2).map { _ in PictureAreaInUse() }
        let paths = ["b", "c"].map { dir.appendingPathComponent($0) }
        let links = zip(paths, areas).compactMap { linkServer($0, $1) }
        var hosts = zip(areas, own).compactMap { Host($0, video: $1) }
        if let installed = hosts.first { hosts += areas[2...].compactMap { Host(singleProcess: $0, installed: installed) } }
        defer { hosts.forEach { $0.stop() }; links.forEach { $0.stop() } }
        guard links.count == 2, hosts.count == 4 else { return expect(false, "hosts on one address: they start and viewers connect") }
        let videos = paths.map { videoLink($0) }
        defer { videos.forEach { $0.stop() } }
        var captures = zip(videos, own).map { video, own in CapturedPicture { own.set($0); video.announce($0, bindIP: loopback) } }
        captures += areas[2...].map { area in CapturedPicture { area.set($0) } }
        // Two pairs of services, then two hosts in one process each.
        let cases = [bordered[0], bordered[2], bordered[1], bordered[3]]
        let numbers = zip(captures, cases).map { $0.begin($1.area) }
        captures[0].firstFrameSent(numbers[0])
        expect(waitFor { areas[0].latest() == cases[0].area } && hosts[0].maps(cases[0]) && zip(hosts, cases).dropFirst().allSatisfy { $0.passes($1) },
               "hosts on one address: one captures, the others' positions stay as sent")
        zip(captures, numbers).dropFirst().forEach { $0.firstFrameSent($1) }
        expect(waitFor { zip(areas, cases).allSatisfy { $0.latest() == $1.area } } && zip(hosts, cases).allSatisfy { $0.maps($1) },
               "hosts on one address, all capture: moves, clicks and scrolls go by each host's own picture")
        captures[0].firstFrameSent(captures[0].begin(cases[1].area))
        expect(waitFor { areas[0].latest() == cases[1].area } && hosts[0].maps(cases[1]) && zip(hosts, cases).dropFirst().allSatisfy { $0.maps($1) },
               "hosts on one address, one restarts at another size: only its own positions change")
        captures[3].end(numbers[3])
        videos[1].stop()
        hosts[1].stopUDP()
        expect(waitFor { areas[1].latest() == nil && areas[3].latest() == nil } && hosts[1].passes(cases[1]) && hosts[3].passes(cases[3])
               && hosts[0].maps(cases[1]) && hosts[2].maps(cases[2]),
               "hosts on one address, two stop: only their positions are as sent again")
    }

    /// The area ends with the video service that announced it, however that ends.
    private static func linkChecks(_ dir: URL, _ expect: (Bool, String) -> Void) {
        let c = bordered[0], path = dir.appendingPathComponent("d")
        var area = PictureAreaInUse()
        // Any program: nc stands in for the video service below.
        guard var server = linkServer(path, area, peerCheck: { _ in true }) else { return expect(false, "session link: it listens") }
        defer { server.stop() }
        func holds(_ want: PictureArea?) -> Bool { waitFor { area.latest() == want } }
        /// Still so after a while, for what must not happen.
        func stays(_ want: PictureArea?) -> Bool { usleep(300_000); return area.latest() == want }
        func connect() -> Int32? {
            let s = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
            guard s >= 0, var addr = SendWire.address(path.path) else { return nil }
            SendWire.setTimeouts(s, seconds: 10)
            let rc = withUnsafePointer(to: &addr) {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(s, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) }
            }
            guard rc == 0 else { Darwin.close(s); return nil }
            return s
        }
        guard let frame = SessionLinkWire.encodePicture(c.area, bindIP: loopback) else { return expect(false, "session link: a frame") }
        var fds: [Int32] = []

        var video = videoLink(path)
        video.announce(c.area, bindIP: loopback)
        expect(holds(c.area), "session link: the control service has the area")
        video.announce(tooLarge, bindIP: loopback)
        expect(holds(nil), "session link: an area that cannot be sent takes the one before away")
        video.announce(c.area, bindIP: "127.0.0.2")
        expect(stays(nil), "session link: a video service on another address is not listened to")
        video.announce(c.area, bindIP: loopback)
        let again = holds(c.area)
        server.stop()
        let gone = area.latest() == nil
        area = PictureAreaInUse()
        guard let restarted = linkServer(path, area, peerCheck: { _ in true }) else { return expect(false, "session link: it listens again") }
        server = restarted
        expect(again && gone && holds(c.area), "session link: a restarted control service gets the area without a new capture")
        video.stop()
        expect(holds(nil), "session link: the video service ends: no area")

        // Killed: it cannot say anything any more.
        let nc = Process(), input = Pipe()
        nc.executableURL = URL(fileURLWithPath: "/usr/bin/nc")
        nc.arguments = ["-U", path.path]
        nc.standardInput = input
        nc.standardOutput = FileHandle.nullDevice
        nc.standardError = FileHandle.nullDevice
        if (try? nc.run()) != nil {
            input.fileHandleForWriting.write(Data(frame))
            let announced = holds(c.area)
            kill(nc.processIdentifier, SIGKILL)
            nc.waitUntilExit()
            expect(announced && nc.terminationReason == .uncaughtSignal && holds(nil), "session link: a process that announced an area is killed: no area")
        } else { expect(false, "session link: nc runs") }

        // A video service from before picture frames takes over from a new one.
        video = videoLink(path)
        video.announce(c.area, bindIP: loopback)
        let new = holds(c.area)
        video.stop()
        // The session frame it gets shows that it is connected.
        let old = connect(), served = old.map { SendWire.receive($0, 7, fds: &fds) != nil } ?? false
        expect(new && served && holds(nil) && stays(nil), "session link: a video service that announces nothing after one that did: no area")
        if let old { Darwin.close(old) }

        // The newest announcement counts, and only its own end takes it away.
        if let first = connect(), let second = connect(), let other = SessionLinkWire.encodePicture(bordered[2].area, bindIP: loopback),
           let none = SessionLinkWire.encodePicture(nil, bindIP: loopback) {
            var ok = SendWire.send(first, frame) && holds(c.area)
            ok = ok && SendWire.send(second, Array(other[0..<9])) && stays(c.area)
            ok = ok && SendWire.send(second, Array(other[9...])) && holds(bordered[2].area)
            expect(ok, "session link: an area counts once its frame is whole, and the newest one counts")
            // As when frames sent before a reconnect are read after it.
            ok = SendWire.send(first, frame + none) && stays(bordered[2].area)
            Darwin.close(first)
            expect(ok && stays(bordered[2].area), "session link: the older connection does not replace the newer one's area or take it away")
            let refused = SendWire.send(second, Array("nonsense".utf8)) && holds(nil)
            // It ends after the session frame that every connection gets first.
            // (0 is the end; the time limit gives -1.)
            var byte: UInt8 = 0, got = 1, bytes = 0
            while got == 1, bytes < 64 { got = Darwin.recv(second, &byte, 1, 0); bytes += 1 }
            expect(refused && got == 0, "session link: a malformed frame ends the connection and its area")
            Darwin.close(second)
        } else { expect(false, "session link: two connections") }

        // A control service that does not read, such as one from before
        // picture frames: the capture goes on at once.
        let reads = Box(false), connections = Box(0), accepted = Box<Int32>(-1)
        let busy = PictureAreaInUse(), busyPath = dir.appendingPathComponent("e")
        guard let slow = linkServer(busyPath, busy, peerCheck: { peer in
            accepted.update { $0 = peer }
            connections.update { $0 += 1 }
            while !reads.value { usleep(10_000) }
            return true
        }) else { return expect(false, "session link: a second one listens") }
        defer { slow.stop() }
        let last = videoLink(busyPath) { _ in true }
        defer { last.stop() }
        // It sends what it is told once an announcement gets to the service.
        let connected = waitFor {
            guard accepted.value >= 0 else { return false }
            last.announce(nil, bindIP: loopback)
            var peer = pollfd(fd: accepted.value, events: Int16(POLLIN), revents: 0)
            return Darwin.poll(&peer, 1, 0) == 1 && peer.revents & Int16(POLLIN) != 0
        }
        // On a thread of its own: one that waits for the reader fails this
        // check, and does not hold up the whole self-test.
        let wanted = c.area, took = Box<Double?>(nil)
        Thread.detachNewThread {
            let t0 = Date()
            for _ in 0..<500 { last.announce(nil, bindIP: loopback) }
            last.announce(wanted, bindIP: loopback)
            let s = Date().timeIntervalSince(t0)
            took.update { $0 = s }
        }
        let returned = waitFor(5) { took.value != nil }
        reads.update { $0 = true }
        // More bytes than a socket holds: the last one comes over a new connection.
        let arrived = connected && waitFor(10) { busy.latest() == wanted }
        let time = returned ? String(format: "take %.3f s", took.value ?? -1) : "wait for the reader"
        expect(returned && (took.value ?? 5) < 2 && arrived && connections.value > 1,
               "session link: 501 announcements that nobody reads \(time), and the last one arrives in the end (\(connections.value) connections)")
    }

    /// The control service that launchd starts, as a process of its own, takes
    /// the area from the video service on its session link. It also takes the
    /// send socket's real path, which an installed host uses, so this runs only
    /// with JERISLINK_SELFTEST_LAUNCHD=1, and never when launchd has such a host.
    private static func productChecks(_ dir: URL, _ expect: (Bool, String) -> Void) {
        guard ProcessInfo.processInfo.environment["JERISLINK_SELFTEST_LAUNCHD"] == "1" else {
            print("SKIP picture area: --service control as its own process (JERISLINK_SELFTEST_LAUNCHD not 1)")
            return
        }
        guard !EncodeLimitSelfTest.agentsInLaunchd() else {
            return expect(false, "--service control: needs no JerisLink agents in launchd")
        }
        let c = bordered[0], at = inside(c)
        guard let helper = FakeInputHelper.start(), let port = ControlServiceSelfTest.freeLoopbackPort() else {
            return expect(false, "--service control: fake input helper listens")
        }
        defer { helper.stop() }
        setenv("JERISLINK_INPUT_HELPER_PORT", "\(helper.port)", 1)
        defer { unsetenv("JERISLINK_INPUT_HELPER_PORT") }
        let home = dir.appendingPathComponent("p", isDirectory: true), plist = home.appendingPathComponent("video-settings.plist")
        do {
            try FileManager.default.createDirectory(at: home, withIntermediateDirectories: true)
            let service = try EncodeLimitSelfTest.Agent(plist, ["--control-inject", "--control-port", "\(port)", "--relay-port", "0"], service: "control")
            defer { service.stop() }
            var client: MRC1Client?
            guard waitFor(15, { client = MRC1Client(port: port); return client != nil }), let client else {
                return expect(false, "--service control: a viewer connects")
            }
            defer { client.close() }
            guard let socket = EncodeLimitSelfTest.Agent.environment(plist, "control", on: loopback)["JERISLINK_SESSION_SOCKET"] else {
                return expect(false, "--service control: its session link has a path")
            }
            let video = videoLink(URL(fileURLWithPath: socket))
            defer { video.stop() }
            func logged(_ text: String) -> Bool { waitFor(15) { service.log.contains("Picture area: \(text)") } }
            video.announce(c.area, bindIP: loopback)
            expect(logged(c.area.text) && arrives(at, as: c.area.onDisplay(at), helper, client),
                   "--service control: a pixel of the picture reaches the helper as the display's")
            video.stop()
            expect(logged("none") && arrives(at, as: at, helper, client),
                   "--service control: the video service ends, the position reaches the helper as sent")
        } catch { expect(false, "--service control: starts (\(error))") }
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
