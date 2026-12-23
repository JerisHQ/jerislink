import Foundation
import Darwin
import notify

/// `JerisLinkHost --self-test` part for `--service control`, end to end.
///
/// Starts the same listeners as `ControlService` (direct + loopback relay) on
/// free loopback ports, with a fake input helper that behaves like the real
/// one: it serves one MRI1 connection at a time. Then it sends a key and a
/// mouse move through the direct listener (as the viewer does on 38400) and
/// through the relay listener (as the video service does on 38411), and checks
/// that all four arrive at the helper. Nothing is injected into the real Mac.
enum ControlServiceSelfTest {
    static func run() -> Int32 {
        var failures = 0
        func expect(_ ok: Bool, _ name: String) {
            print("\(ok ? "PASS" : "FAIL") \(name)")
            if !ok { failures += 1 }
        }

        guard let helper = FakeInputHelper.start() else {
            expect(false, "control e2e: fake input helper listens")
            return 1
        }
        defer { helper.stop() }

        // Root cause of the first P1 install: the helper serves one
        // connection at a time, so a second client never gets an answer.
        let first = InputHelperClient(port: helper.port)
        let second = InputHelperClient(port: helper.port)
        expect(first.ping(), "control e2e: first helper connection answers ping")
        expect(first.socketNoDelay == true, "control e2e: MRI1 socket sets TCP_NODELAY (one small send per event)")
        expect(!second.ping(), "control e2e: helper ignores a second concurrent connection (needs one shared client)")
        first.closeConnection()
        second.closeConnection()
        helper.waitIdle()

        guard let directPort = freeLoopbackPort(), let relayPort = freeLoopbackPort(), directPort != relayPort else {
            expect(false, "control e2e: free loopback ports")
            return 1
        }

        // Start on a background thread with a deadline, so a start-up that
        // blocks (as the first P1 build did) fails the test instead of hanging CI.
        let started = DispatchSemaphore(value: 0)
        let result = StartResult()
        Thread.detachNewThread {
            do {
                result.servers = try ControlService.startServers(bindIP: ListenConfig.loopbackIP, clientIP: ListenConfig.loopbackIP,
                                                          port: directPort, relayPort: relayPort, inject: true,
                                                          helper: InputHelperClient(port: helper.port))
            } catch {
                result.error = error
            }
            started.signal()
        }
        let startedInTime = started.wait(timeout: .now() + 10) == .success
        let servers = result.servers
        let startError = result.error
        expect(startedInTime && startError == nil && servers.count == 2,
               "control e2e: direct :\(directPort) and relay :\(relayPort) listeners start within 10 s")
        guard startedInTime, startError == nil, servers.count == 2 else { return Int32(failures) }
        defer { servers.forEach { $0.stop() } }

        // Direct path (viewer -> bindIP:38400): key A and a normalised move.
        let direct = MRC1Client(port: directPort)
        expect(direct != nil, "control e2e: viewer connects to direct listener")
        _ = direct?.send(type: 0x10, payload: [1, 0, 65])            // KEY down, semantic 'A' -> macCG 0
        _ = direct?.send(type: 0x24, payload: [0x0d, 0x05, 0x11, 0x5c]) // MOUSE_MOVE_ABS_NORM 3333,4444

        // Relay path (video service -> 127.0.0.1:38411): the real relay
        // client's mouse move (MOUSE_MOVE_ABS_NORM, the one message it sends).
        let relayMouse = LocalControlMouseClient(port: relayPort)
        expect(relayMouse.sendMouseMoveNormalized(nx: 1111, ny: 2222), "control e2e: relay client sends mouse move")

        let want: [(String, FakeInputHelper.Event)] = [
            ("direct key A (macCG 0)", .init(type: 0x10, payload: [1, 0, 0])),
            ("direct mouse 3333,4444", .init(type: 0x24, payload: [0x0d, 0x05, 0x11, 0x5c])),
            ("relay mouse 1111,2222", .init(type: 0x24, payload: [0x04, 0x57, 0x08, 0xae])),
        ]
        let deadline = Date().addingTimeInterval(5)
        while Date() < deadline, !want.allSatisfy({ helper.received($0.1) }) {
            usleep(20_000)
        }
        for (name, event) in want {
            expect(helper.received(event), "control e2e: helper received \(name)")
        }
        expect(helper.maxConcurrentConnections == 1, "control e2e: one helper connection for both listeners")

        // #58 r2: the relay takes MOUSE_MOVE_ABS_NORM (0x24) only. A key,
        // button or scroll sent there never reaches the helper.
        let eventsBefore = helper.snapshot().count
        let relayKey = MRC1Client(port: relayPort)
        expect(relayKey != nil, "control e2e: second client connects to relay listener")
        _ = relayKey?.send(type: 0x10, payload: [1, 0, 66])          // KEY down, semantic 'B' -> macCG 11
        _ = relayKey?.send(type: 0x21, payload: [0, 1])              // MOUSE_BUTTON left down
        _ = relayKey?.send(type: 0x22, payload: [0, 0, 0, 5])        // MOUSE_SCROLL
        usleep(700_000)
        expect(!helper.received(.init(type: 0x10, payload: [1, 0, 11])),
               "control e2e: relay KEY never reaches the helper (relay takes 0x24 only)")
        expect(helper.snapshot().count == eventsBefore,
               "control e2e: relay MOUSE_BUTTON and MOUSE_SCROLL never reach the helper")

        // Only the video service may use the relay. Another local process
        // (an old `tailscale serve` forward, any program) gets nothing
        // through it, not even a mouse move. /usr/bin/nc stands in for it.
        let foreignMove = FakeInputHelper.Event(type: 0x24, payload: [0x01, 0x02, 0x03, 0x04])
        let nc = Process()
        nc.executableURL = URL(fileURLWithPath: "/usr/bin/nc")
        nc.arguments = [ListenConfig.loopbackIP, String(relayPort)]
        let ncInput = Pipe()
        nc.standardInput = ncInput
        nc.standardOutput = FileHandle.nullDevice
        nc.standardError = FileHandle.nullDevice
        var ncStarted = false
        do { try nc.run(); ncStarted = true } catch {}
        if ncStarted {
            ncInput.fileHandleForWriting.write(Data([0x4d, 0x52, 0x43, 0x31, 1, 0x24, 0, 4] + foreignMove.payload))
            usleep(1_000_000)
            nc.terminate()
            nc.waitUntilExit()
        }
        expect(ncStarted && !helper.received(foreignMove),
               "control e2e: relay refuses a mouse move from another process (video service only)")
        expect(relayMouse.sendMouseMoveNormalized(nx: 2222, ny: 1111), "control e2e: relay client sends a second mouse move")
        wait(until: { helper.received(.init(type: 0x24, payload: [0x08, 0xae, 0x04, 0x57])) })
        expect(helper.received(.init(type: 0x24, payload: [0x08, 0xae, 0x04, 0x57])),
               "control e2e: the video service's relay mouse still reaches the helper")

        // #58: FORCE_QUIT_OPEN and CLIPBOARD_HELLO are for the configured
        // viewer only. The relay (127.0.0.1:38411, also where an old
        // `tailscale serve` forward lands) cannot prove who is behind it, so
        // it refuses both; the direct listener still serves them.
        let forceQuit = FakeInputHelper.Event(type: InputHelperClient.forceQuitOpenType, payload: [])
        let relayQuit = MRC1Client(port: relayPort)
        _ = relayQuit?.send(type: 0x60, payload: [])
        _ = relayQuit?.send(type: 0x01, payload: [7, 7, 7, 7])     // PING: the relay has read the 0x60
        _ = relayQuit?.receive(timeout: 2)
        usleep(300_000)
        expect(relayQuit != nil && helper.count(type: InputHelperClient.forceQuitOpenType) == 0,
               "control e2e: relay FORCE_QUIT_OPEN never reaches the helper")
        _ = direct?.send(type: 0x60, payload: [])
        let quitDeadline = Date().addingTimeInterval(5)
        while Date() < quitDeadline, !helper.received(forceQuit) { usleep(20_000) }
        expect(helper.count(type: InputHelperClient.forceQuitOpenType) == 1,
               "control e2e: direct FORCE_QUIT_OPEN reaches the helper once")
        relayQuit?.close()
        // A refused CLIPBOARD_HELLO closes the connection at once; an
        // accepted one keeps a clipboard session open with nothing to send.
        func clipboardClosedAtOnce(_ port: UInt16) -> Bool {
            guard let c = MRC1Client(port: port) else { return false }
            defer { c.close() }
            _ = c.send(type: 0x30, payload: [])
            let t0 = Date()
            let got = c.receive(timeout: 1.5)
            return got == nil && Date().timeIntervalSince(t0) < 1.0
        }
        expect(clipboardClosedAtOnce(relayPort), "control e2e: relay CLIPBOARD_HELLO is refused (connection closed at once)")
        expect(!clipboardClosedAtOnce(directPort), "control e2e: direct CLIPBOARD_HELLO keeps a clipboard session open")

        // F3 session lifecycle: one SESSION_START before a viewer connection's
        // first key or mouse message, one SESSION_END when it closes. Nothing
        // per event; nothing for relay, clipboard or ping-only connections.
        let start = InputHelperClient.sessionStartType
        let end = InputHelperClient.sessionEndType
        expect(helper.count(type: start) == 1, "control e2e: one SESSION_START for the viewer, none for the relay clients")
        if let s = helper.firstIndex(type: start),
           let k = helper.firstIndex(of: .init(type: 0x10, payload: [1, 0, 0])) {
            expect(s < k, "control e2e: SESSION_START reaches the helper before the viewer's first event")
        } else {
            expect(false, "control e2e: SESSION_START reaches the helper before the viewer's first event")
        }
        let marker = FakeInputHelper.Event(type: 0x24, payload: [0x00, 0x07, 0x00, 0x09])
        for _ in 0..<50 { _ = direct?.send(type: 0x24, payload: marker.payload) }
        let markerDeadline = Date().addingTimeInterval(5)
        while Date() < markerDeadline, !helper.received(marker) { usleep(20_000) }
        expect(helper.received(marker) && helper.count(type: start) == 1 && helper.count(type: end) == 0,
               "control e2e: no lifecycle message per event (50 events)")

        let clipboard = MRC1Client(port: directPort)
        _ = clipboard?.send(type: 0x30, payload: [])                 // CLIPBOARD_HELLO
        let pingOnly = MRC1Client(port: directPort)
        _ = pingOnly?.send(type: 0x01, payload: [1, 2, 3, 4])        // PING
        usleep(300_000)
        clipboard?.close()
        pingOnly?.close()
        relayKey?.close()
        relayMouse.closeConnection()
        usleep(500_000)
        expect(clipboard != nil && pingOnly != nil && helper.count(type: start) == 1 && helper.count(type: end) == 0,
               "control e2e: clipboard, ping-only and relay connections send no SESSION_START/END")

        direct?.close()
        let endDeadline = Date().addingTimeInterval(5)
        while Date() < endDeadline, helper.count(type: end) < 1 { usleep(20_000) }
        usleep(200_000)
        expect(helper.count(type: end) == 1 && helper.count(type: start) == 1,
               "control e2e: viewer disconnect sends exactly one SESSION_END")
        expect(helper.maxConcurrentConnections == 1, "control e2e: still one helper connection (no reconnect per session)")
        let ev = helper.snapshot()
        let startIDs = ev.filter { $0.type == start }.map(\.payload)
        let endIDs = ev.filter { $0.type == end }.map(\.payload)
        expect(startIDs.count == 1 && startIDs[0].count == 4 && startIDs == endIDs,
               "control e2e: SESSION_START and SESSION_END carry the same 4-byte session id")

        failures += interleavedReconnect(expect)
        failures += relayRefusalCounted(expect)
        failures += relayRefusalNotForwarded(expect)
        failures += relayDisconnectNotRefusal(expect)
        failures += relaySendFailureNotRefusal(expect)
        failures += relayDisconnectStaysForwarded(expect)
        failures += relayLogOffReceiveQueue(expect)
        failures += relayAcceptedConfirms(expect)
        failures += relayMoveBench(expect)
        failures += helperRecovers(expect)
        failures += eofMonitor(expect)
        failures += recoveryWindow(expect)
        failures += clipboardPollReadsOnlyChangeCount(expect)
        failures += fileUploadEndToEnd(expect)
        failures += fileSendEndToEnd(expect)
        failures += fileAnnounceEndToEnd(expect)
        failures += filePushEndToEnd(expect)
        pushBrokerRouting(expect)
        failures += capsUsesInputSourceCache(expect)
        failures += mainThreadHopCounter(expect)
        failures += probeStampsOnlyKeysButtonsScrolls(expect)
        failures += fileSessions(expect)
        failures += finderPasteRefused(expect)
        failures += legacyListenerUsesItsClientIP(expect)
        failures += relayCallerDecisions(expect)
        failures += clickPathBench(expect)
        failures += pointerAtEndToEnd(expect)
        return failures == 0 ? 0 : 1
    }

    /// The viewer's position (P) and a stale relayed move (Q) in the
    /// pointer-at test, in the 0x24 scale. The input helper's self-test
    /// replays the streams below with the same two points.
    static let pointerP: [UInt8] = [0x40, 0x00, 0x80, 0x00]
    static let pointerQ: [UInt8] = [0xc0, 0x00, 0x20, 0x00]

    /// A button or scroll lands where the viewer made it, through the real
    /// direct listener, loopback relay, ControlServer and InputHelperClient.
    /// (a) The relay refuses its caller: no relayed move reaches the helper;
    /// the 0x24 in front of each button does, and the button carries it.
    /// (b) A late relayed move reaches the helper between the viewer's 0x24
    /// and its button (or scroll): the button still carries P, as a
    /// POINTER_AT (0x26) in the same helper write, never Q. Two wheel
    /// notches, each behind its own 0x24, with a late move between them:
    /// both carry P. A button with no 0x24 right before it carries nothing. With JERISLINK_SELFTEST_MRI1_DIR
    /// set, both helper streams are written there; the input helper's
    /// self-test replays them through the real InputHelper and checks where
    /// the button and scroll are posted.
    private static func pointerAtEndToEnd(_ expect: (Bool, String) -> Void) -> Int {
        let p = pointerP, q = pointerQ
        let qx = UInt16(q[0]) << 8 | UInt16(q[1]), qy = UInt16(q[2]) << 8 | UInt16(q[3])
        typealias Event = FakeInputHelper.Event
        func frame(_ type: UInt8, _ payload: [UInt8]) -> [UInt8] {
            [0x4d, 0x52, 0x43, 0x31, 1, type, 0, UInt8(payload.count)] + payload
        }
        func input(_ helper: FakeInputHelper) -> [Event] {
            helper.snapshot().filter { $0.type != InputHelperClient.sessionStartType && $0.type != InputHelperClient.sessionEndType }
        }
        func times(_ helper: FakeInputHelper, _ e: Event) -> Int { input(helper).filter { $0 == e }.count }
        func show(_ ev: [Event]) -> String { ev.map { "\(String($0.type, radix: 16)):\($0.payload)" }.joined(separator: " ") }
        func dump(_ name: String, _ helper: FakeInputHelper) {
            guard let dir = ProcessInfo.processInfo.environment["JERISLINK_SELFTEST_MRI1_DIR"], !dir.isEmpty else { return }
            var bytes: [UInt8] = []
            for e in helper.snapshot() {
                bytes += [0x4d, 0x52, 0x49, 0x31, 1, e.type, UInt8(e.payload.count >> 8), UInt8(e.payload.count & 0xff)] + e.payload
            }
            try? FileManager.default.createDirectory(atPath: dir, withIntermediateDirectories: true)
            expect(FileManager.default.createFile(atPath: dir + "/" + name + ".mri1", contents: Data(bytes)),
                   "pointer at: \(name) helper stream written for the input helper replay")
        }
        func start(_ helper: FakeInputHelper, relayCaller: @escaping (UInt16, UInt16) -> RelayCaller.Decision)
            -> (servers: [ControlServer], direct: UInt16, relay: UInt16)? {
            guard let d = freeLoopbackPort(), let r = freeLoopbackPort(), d != r,
                  let servers = try? ControlService.startServers(bindIP: ListenConfig.loopbackIP, clientIP: ListenConfig.loopbackIP,
                                                                  port: d, relayPort: r, inject: true,
                                                                  helper: InputHelperClient(port: helper.port),
                                                                  relayCaller: relayCaller) else { return nil }
            guard servers.count == 2 else { servers.forEach { $0.stop() }; return nil }
            return (servers, d, r)
        }
        let atP = Event(type: InputHelperClient.pointerAtType, payload: p)
        let moveP = Event(type: 0x24, payload: p), moveQ = Event(type: 0x24, payload: q)

        // (a) Relay refused.
        guard let helperA = FakeInputHelper.start() else { expect(false, "pointer at: fake input helper listens"); return 0 }
        defer { helperA.stop() }
        guard let a = start(helperA, relayCaller: { _, _ in .reject("self-test refuses the relay caller") }),
              let viewerA = MRC1Client(port: a.direct) else {
            expect(false, "pointer at (relay refused): listeners and viewer start")
            return 0
        }
        defer { viewerA.close(); a.servers.forEach { $0.stop() } }
        let relayA = LocalControlMouseClient(port: a.relay)
        _ = relayA.sendMouseMoveNormalized(nx: qx, ny: qy)
        _ = viewerA.sendRaw(frame(0x24, p) + frame(0x25, [0, 1, 1]))
        _ = relayA.sendMouseMoveNormalized(nx: qx, ny: qy)
        _ = viewerA.sendRaw(frame(0x24, p) + frame(0x25, [0, 0, 1]))
        wait(until: { helperA.count(type: 0x25) >= 2 && a.servers[1].relayRejected >= 1 })
        usleep(200_000)  // a relayed move that got through would be in by now
        let wantA = [moveP, atP, Event(type: 0x25, payload: [0, 1, 1]), moveP, atP, Event(type: 0x25, payload: [0, 0, 1])]
        expect(a.servers[1].relayRejected >= 1, "pointer at (relay refused): the relay refused its caller")
        expect(input(helperA) == wantA,
               "pointer at (relay refused): helper gets 0x24 P, then POINTER_AT P with each button, never Q (got \(show(input(helperA))))")
        dump("relay-refused", helperA)

        // (b) A late relayed move between the viewer's 0x24 and its button.
        // The viewer's 0x24 and button go in one TCP write; the host reads
        // them as two messages and hands each to the helper on its own. The
        // test sends them as two writes so the relayed move lands between
        // them every time: the same message order on the connection.
        guard let helperB = FakeInputHelper.start() else { expect(false, "pointer at: second fake input helper listens"); return 0 }
        defer { helperB.stop() }
        guard let b = start(helperB, relayCaller: RelayCaller.check), let viewerB = MRC1Client(port: b.direct) else {
            expect(false, "pointer at (late relay move): listeners and viewer start")
            return 0
        }
        defer { viewerB.close(); b.servers.forEach { $0.stop() } }
        let relayB = LocalControlMouseClient(port: b.relay)
        let late: [(String, [UInt8], Event)] = [
            ("press", frame(0x25, [0, 1, 1]), Event(type: 0x25, payload: [0, 1, 1])),
            ("release", frame(0x25, [0, 0, 1]), Event(type: 0x25, payload: [0, 0, 1])),
            ("scroll", frame(0x22, [0, 0, 0xff, 0xf6]), Event(type: 0x22, payload: [0, 0, 0xff, 0xf6])),
        ]
        var wantB: [Event] = []
        for (i, step) in late.enumerated() {
            _ = viewerB.sendRaw(frame(0x24, p))
            wait(until: { times(helperB, moveP) > i })
            _ = relayB.sendMouseMoveNormalized(nx: qx, ny: qy)
            wait(until: { times(helperB, moveQ) > i })
            _ = viewerB.sendRaw(step.1)
            wait(until: { times(helperB, step.2) >= 1 })
            wantB += [moveP, moveQ, atP, step.2]
        }
        // #115 review r2, item 1: two wheel notches, each behind its own
        // 0x24 P in one write (the viewer sends every notch to a Mac host
        // that way), with a late relayed move Q in between. Both notches
        // carry POINTER_AT P; the second one's 0x24 also moves the cursor
        // back from Q before it.
        let notch = Event(type: 0x22, payload: [0, 0, 0, 120])
        for n in 0..<2 {
            if n == 1 {
                _ = relayB.sendMouseMoveNormalized(nx: qx, ny: qy)
                wait(until: { times(helperB, moveQ) > late.count })
                wantB += [moveQ]
            }
            _ = viewerB.sendRaw(frame(0x24, p) + frame(0x22, notch.payload))
            wait(until: { times(helperB, notch) > n })
            wantB += [moveP, atP, notch]
        }
        // A button with no 0x24 right before it: nothing pinned.
        _ = viewerB.sendRaw(frame(0x21, [1, 1]) + frame(0x21, [1, 0]))
        wait(until: { helperB.count(type: 0x21) >= 2 })
        wantB += [Event(type: 0x21, payload: [1, 1]), Event(type: 0x21, payload: [1, 0])]
        expect(input(helperB) == wantB,
               "pointer at (late relay move): press, release and scroll carry POINTER_AT P behind the late Q; two notches with Q between both carry P; a bare button carries none (got \(show(input(helperB))))")
        dump("late-relay-move", helperB)
        return 0
    }

    /// A live click from a viewer that puts the pointer position in front of
    /// each button (MRC1 0x24, then the button, in one send), against the
    /// button alone: timed from the viewer's send to the helper reading the
    /// button event, through the real direct listener, ControlServer and
    /// InputHelperClient. Clicks alternate between the two forms, one at a
    /// time. The 0x24 costs the host one more helper packet (one send(),
    /// the move) per button; its POINTER_AT (0x26) rides in the button's
    /// own send(). Nothing on the video side. A wheel notch (MRC1 0x22) is
    /// timed the same way, with and without its 0x24. Numbers are printed
    /// for the record; the checks only fail on a gap far beyond loopback
    /// noise.
    private static func clickPathBench(_ expect: (Bool, String) -> Void) -> Int {
        guard let helper = FakeInputHelper.start() else { expect(false, "click bench: fake input helper listens"); return 0 }
        defer { helper.stop() }
        let cache = InputSourceCache(backend: FakeInputSource(id: "com.apple.keylayout.US"),
                                     notification: "io.jerislink.selftest.clickbench.\(getpid())")
        guard let (server, port) = startServer(inject: true, helperPort: helper.port, clipboard: FakeClipboard(text: nil),
                                               inputSources: cache),
              let viewer = MRC1Client(port: port) else {
            expect(false, "click bench: server and viewer start")
            return 0
        }
        defer { viewer.close(); server.stop() }
        func frame(_ type: UInt8, _ payload: [UInt8]) -> [UInt8] {
            [0x4d, 0x52, 0x43, 0x31, 1, type, 0, UInt8(payload.count)] + payload
        }
        spinMain(until: { cache.refreshes >= 1 })
        // A key first, so the input session is announced to the helper
        // (SESSION_START) before any timed click.
        _ = viewer.send(type: 0x10, payload: [1, 0, 65])
        _ = viewer.send(type: 0x10, payload: [0, 0, 65])
        wait(until: { helper.received(FakeInputHelper.Event(type: 0x10, payload: [0, 0, 0])) })
        usleep(100_000)
        let warm = 200, runs = 2000
        func pct(_ v: [Double], _ p: Double) -> Double {
            guard !v.isEmpty else { return 0 }
            let s = v.sorted()
            return s[min(s.count - 1, Int(p * Double(s.count)))]
        }
        // One timed pass of `type` messages: alone against 0x24 + the
        // message, alternating order, so neither form always follows the
        // other. `positions` counts the 0x24s that reached the helper as
        // their own move first, then as POINTER_AT with the message.
        func measure(_ type: UInt8, _ payload: (Int) -> [UInt8])
            -> (alone: [Double], withPos: [Double], complete: Bool, positions: Int) {
            var alone: [Double] = [], withPos: [Double] = []
            var complete = true
            var positions = 0
            for i in 0..<(warm + runs) {
                let body = payload(i)
                for positioned in (i % 2 == 0 ? [false, true] : [true, false]) {
                    let bytes = (positioned ? frame(0x24, [0x40, 0x00, 0x80, 0x00]) : []) + frame(type, body)
                    let before = helper.eventCount()
                    let want = before + (positioned ? 3 : 1)
                    let t0 = DispatchTime.now().uptimeNanoseconds
                    guard viewer.sendRaw(bytes) else { complete = false; break }
                    let deadline = t0 + 2_000_000_000
                    while helper.eventCount() < want, DispatchTime.now().uptimeNanoseconds < deadline { sched_yield() }
                    guard let (event, at) = helper.timedEvent(want - 1), event.type == type, event.payload == body else {
                        complete = false
                        break
                    }
                    if positioned, let (move, _) = helper.timedEvent(want - 3), move.type == 0x24,
                       let (pin, _) = helper.timedEvent(want - 2), pin.type == InputHelperClient.pointerAtType, pin.payload == move.payload {
                        positions += 1
                    }
                    if i < warm { continue }
                    let us = Double(at &- t0) / 1000
                    if positioned { withPos.append(us) } else { alone.append(us) }
                }
                if !complete { break }
            }
            return (alone: alone, withPos: withPos, complete: complete, positions: positions)
        }
        let click = measure(0x21) { i in [0, i % 2 == 0 ? 1 : 0] }
        let a = (pct(click.alone, 0.5), pct(click.alone, 0.95), pct(click.alone, 0.99))
        let w = (pct(click.withPos, 0.5), pct(click.withPos, 0.95), pct(click.withPos, 0.99))
        print(String(format: "BENCH host click path: button alone: viewer send to helper read p50 %.1f us, p95 %.1f us, p99 %.1f us",
                     a.0, a.1, a.2))
        print(String(format: "BENCH host click path: 0x24 + button: viewer send to helper read p50 %.1f us, p95 %.1f us, p99 %.1f us",
                     w.0, w.1, w.2))
        print(String(format: "BENCH host click path: difference p50 %+.1f us, p95 %+.1f us, p99 %+.1f us (%ld clicks each, interleaved)",
                     w.0 - a.0, w.1 - a.1, w.2 - a.2, runs))
        expect(click.complete && click.alone.count == runs && click.withPos.count == runs && click.positions == warm + runs,
               "click bench: \(runs) timed clicks of each form reached the helper, each 0x24 as its own move first, then POINTER_AT with the button (\(click.positions))")
        expect(click.complete && w.0 - a.0 < 200,
               "click bench: the 0x24 in front adds well under 200 us at the median (\(String(format: "%.1f", w.0 - a.0)) us)")
        // #115 review r2, item 1: a viewer now puts the 0x24 in front of
        // every wheel notch to a Mac host. The same host path as a click;
        // notches alternate up and down.
        let scroll = measure(0x22) { i in i % 2 == 0 ? [0, 0, 0, 120] : [0, 0, 0xff, 0x88] }
        let sa = (pct(scroll.alone, 0.5), pct(scroll.alone, 0.95), pct(scroll.alone, 0.99))
        let sw = (pct(scroll.withPos, 0.5), pct(scroll.withPos, 0.95), pct(scroll.withPos, 0.99))
        print(String(format: "BENCH host scroll path: notch alone: viewer send to helper read p50 %.1f us, p95 %.1f us, p99 %.1f us",
                     sa.0, sa.1, sa.2))
        print(String(format: "BENCH host scroll path: 0x24 + notch: viewer send to helper read p50 %.1f us, p95 %.1f us, p99 %.1f us",
                     sw.0, sw.1, sw.2))
        print(String(format: "BENCH host scroll path: difference p50 %+.1f us, p95 %+.1f us, p99 %+.1f us (%ld notches each, interleaved)",
                     sw.0 - sa.0, sw.1 - sa.1, sw.2 - sa.2, runs))
        expect(scroll.complete && scroll.alone.count == runs && scroll.withPos.count == runs && scroll.positions == warm + runs,
               "scroll bench: \(runs) timed notches of each form reached the helper, each 0x24 as its own move first, then POINTER_AT with the notch (\(scroll.positions))")
        expect(scroll.complete && sw.0 - sa.0 < 200,
               "scroll bench: the 0x24 in front adds well under 200 us at the median (\(String(format: "%.1f", sw.0 - sa.0)) us)")
        return 0
    }

    /// #60 r3: who may use the relay, decided on a played process table.
    /// The relay is TCP on 127.0.0.1, so the caller is found by the socket's
    /// ports; every process holding that socket must be ours, and the pid
    /// must be the same process before and after its path is read.
    private static func relayCallerDecisions(_ expect: (Bool, String) -> Void) -> Int {
        let me = "/Applications/JerisLink Host.app/Contents/MacOS/JerisLinkHost"
        let ours: pid_t = 4100
        let other: pid_t = 4200
        func lookup(holders: @escaping () -> [pid_t], start: @escaping (pid_t) -> UInt64? = { _ in 77 })
            -> RelayCaller.Lookup {
            RelayCaller.Lookup(holders: { _, _ in holders() }, startTime: start,
                               path: { $0 == ours ? me : "/usr/bin/nc" }, selfPath: { me })
        }
        expect(RelayCaller.decide(clientPort: 50000, serverPort: 38411, lookup: lookup(holders: { [ours] }))
                   == .allow(pid: ours),
               "relay caller: our own executable alone on the socket is allowed")
        expect(RelayCaller.decide(clientPort: 50000, serverPort: 38411, lookup: lookup(holders: { [other] }))
                   == .reject("other-executable"),
               "relay caller: another executable is refused")
        expect(RelayCaller.decide(clientPort: 50000, serverPort: 38411, lookup: lookup(holders: { [] }))
                   == .reject("no-owner"),
               "relay caller: a socket nobody visible holds is refused")
        // A socket shared with another process (passed on, or inherited):
        // that process can write to the relay too. Refused (#60 r3).
        if case .allow = RelayCaller.decide(clientPort: 50000, serverPort: 38411,
                                            lookup: lookup(holders: { [ours, other] })) {
            expect(false, "relay caller: a socket also held by another executable is refused (#60 r3)")
        } else {
            expect(true, "relay caller: a socket also held by another executable is refused (#60 r3)")
        }
        // The pid is reused between finding it and reading its path: its
        // start time changes. Refused (#60 r3).
        var starts: [UInt64] = [77, 78, 78, 78]
        let reused = lookup(holders: { [ours] }, start: { _ in starts.isEmpty ? 78 : starts.removeFirst() })
        if case .allow = RelayCaller.decide(clientPort: 50000, serverPort: 38411, lookup: reused) {
            expect(false, "relay caller: a pid whose process changed while it was checked is refused (#60 r3)")
        } else {
            expect(true, "relay caller: a pid whose process changed while it was checked is refused (#60 r3)")
        }
        // The process lets go of the socket after its path was read (it
        // exited, and its pid may be someone else's next). Refused (#60 r3).
        var lists: [[pid_t]] = [[ours], []]
        let gone = lookup(holders: { lists.isEmpty ? [] : lists.removeFirst() })
        if case .allow = RelayCaller.decide(clientPort: 50000, serverPort: 38411, lookup: gone) {
            expect(false, "relay caller: a pid that no longer holds the socket after the check is refused (#60 r3)")
        } else {
            expect(true, "relay caller: a pid that no longer holds the socket after the check is refused (#60 r3)")
        }
        // The live lookup on a real loopback connection made by this process.
        var live = false
        if let port = freeLoopbackPort() {
            let ls = Darwin.socket(AF_INET, SOCK_STREAM, 0)
            var addr = loopbackAddress(port: port)
            var one: Int32 = 1
            setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
            let bound = withUnsafePointer(to: &addr) {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.bind(ls, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
            }
            if bound == 0, Darwin.listen(ls, 1) == 0 {
                let cs = Darwin.socket(AF_INET, SOCK_STREAM, 0)
                let connected = withUnsafePointer(to: &addr) {
                    $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(cs, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
                }
                var local = sockaddr_in()
                var len = socklen_t(MemoryLayout<sockaddr_in>.size)
                let named = withUnsafeMutablePointer(to: &local) {
                    $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { getsockname(cs, $0, &len) }
                }
                if connected == 0, named == 0 {
                    let clientPort = UInt16(bigEndian: local.sin_port)
                    live = RelayCaller.check(clientPort: clientPort, serverPort: port) == .allow(pid: getpid())
                }
                Darwin.close(cs)
            }
            Darwin.close(ls)
        }
        expect(live, "relay caller: the live lookup allows this process on a real loopback connection")
        return 0
    }

    /// #58 r2: a legacy listener started with an explicit
    /// --control-client-ip decides CLIPBOARD/FORCE_QUIT (and VIDEO_CONFIG)
    /// by that address, not by the network.conf viewer, which may name
    /// another machine. Without the flag it still follows network.conf.
    private static func legacyListenerUsesItsClientIP(_ expect: (Bool, String) -> Void) -> Int {
        func clipboardKept(allowedClientIP: String?) -> Bool? {
            guard let port = freeLoopbackPort() else { return nil }
            let server = ControlServer.legacyListener(bindIP: ListenConfig.loopbackIP, allowedClientIP: allowedClientIP,
                                                      port: port, inject: false,
                                                      globalClientIP: { "100.64.0.99" },
                                                      clipboard: FakeClipboard(text: "legacy"))
            do { try server.start() } catch { return nil }
            defer { server.stop() }
            guard let c = MRC1Client(port: port) else { return nil }
            defer { c.close() }
            _ = c.send(type: 0x30, payload: [])                      // CLIPBOARD_HELLO
            let t0 = Date()
            let got = c.receive(timeout: 1.5)
            return !(got == nil && Date().timeIntervalSince(t0) < 1.0)
        }
        expect(clipboardKept(allowedClientIP: ListenConfig.loopbackIP) == true,
               "legacy listener: the --control-client-ip viewer keeps clipboard when network.conf names another viewer")
        expect(clipboardKept(allowedClientIP: nil) == false,
               "legacy listener: without --control-client-ip, network.conf still decides (clipboard refused)")
        return 0
    }

    private static func wait(until cond: () -> Bool, seconds: Double = 5) {
        let deadline = Date().addingTimeInterval(seconds)
        while Date() < deadline, !cond() { usleep(20_000) }
    }

    /// Round 4 (a): A START, MRI1 drop, B START + Shift + drag, A END. After
    /// the reconnect the client re-announces A before B's START, and A's END
    /// carries A's id, so the helper (id set) keeps B's state. Once A has
    /// ended, the next reconnect re-announces only B. Returns 0: failures are
    /// counted by `expect`.
    private static func interleavedReconnect(_ expect: (Bool, String) -> Void) -> Int {
        guard let fake = FakeInputHelper.start() else {
            expect(false, "reconnect: fake input helper listens"); return 0
        }
        defer { fake.stop() }
        let start = InputHelperClient.sessionStartType
        let end = InputHelperClient.sessionEndType
        let idA = InputHelperClient.sessionIDBytes(101)
        let idB = InputHelperClient.sessionIDBytes(102)
        let client = InputHelperClient(port: fake.port)
        expect(client.sendSessionStart(id: 101), "reconnect: A SESSION_START delivered")
        wait { fake.snapshot().count == 1 }
        fake.dropCurrentConnection()
        fake.waitIdle()
        wait { !client.isConnected }
        expect(client.sendSessionStart(id: 102), "reconnect: B SESSION_START delivered after the MRI1 drop")
        _ = client.sendKey(cgCode: 56, down: true)
        _ = client.sendMouseButton(button: 0, down: true)
        expect(client.sendSessionEnd(id: 101), "reconnect: A SESSION_END delivered")
        wait { fake.snapshot().count >= 6 }
        let want: [FakeInputHelper.Event] = [
            .init(type: start, payload: idA),                 // before the drop
            .init(type: start, payload: idA),                 // re-announced on reconnect
            .init(type: start, payload: idB),
            .init(type: 0x10, payload: [1, 0, 56]),
            .init(type: 0x21, payload: [0, 1]),
            .init(type: end, payload: idA),
        ]
        let got = fake.snapshot()
        expect(got == want, "reconnect: helper sees A, re-announced A, B, B's Shift and drag, then A's END (got \(got.map { "\($0.type):\($0.payload)" }))")
        expect(fake.connections == 2, "reconnect: exactly one reconnect after the drop (got \(fake.connections))")

        fake.dropCurrentConnection()
        fake.waitIdle()
        wait { !client.isConnected }
        _ = client.sendKey(cgCode: 56, down: false)
        wait { fake.snapshot().count >= 8 }
        let tail = Array(fake.snapshot().dropFirst(6))
        expect(tail == [.init(type: start, payload: idB), .init(type: 0x10, payload: [0, 0, 56])],
               "reconnect: after A ended, a reconnect re-announces only B, before the next event")
        _ = client.sendSessionEnd(id: 102)
        client.closeConnection()
        return 0
    }

    /// Round 4 (b): the helper is not running at the viewer's first input and
    /// comes up later. START is retried on the next input message, reaches
    /// the helper once before that event, and END follows at close.
    private static func helperRecovers(_ expect: (Bool, String) -> Void) -> Int {
        guard let helperPort = freeLoopbackPort(), let directPort = freeLoopbackPort(),
              let relayPort = freeLoopbackPort(), Set([helperPort, directPort, relayPort]).count == 3 else {
            expect(false, "recovery: free loopback ports"); return 0
        }
        let started = DispatchSemaphore(value: 0)
        let result = StartResult()
        Thread.detachNewThread {
            do {
                result.servers = try ControlService.startServers(bindIP: ListenConfig.loopbackIP, clientIP: ListenConfig.loopbackIP,
                                                                 port: directPort, relayPort: relayPort, inject: true,
                                                                 helper: InputHelperClient(port: helperPort))
            } catch {
                result.error = error
            }
            started.signal()
        }
        guard started.wait(timeout: .now() + 10) == .success, result.error == nil, result.servers.count == 2 else {
            expect(false, "recovery: listeners start with the helper down"); return 0
        }
        let servers = result.servers
        defer { servers.forEach { $0.stop() } }

        let viewer = MRC1Client(port: directPort)
        expect(viewer != nil, "recovery: viewer connects while the helper is down")
        _ = viewer?.send(type: 0x10, payload: [1, 0, 65])            // first input: helper down
        usleep(300_000)
        guard let fake = FakeInputHelper.start(port: helperPort) else {
            expect(false, "recovery: helper comes up on its port"); return 0
        }
        defer { fake.stop() }
        _ = viewer?.send(type: 0x10, payload: [0, 0, 65])            // next input: START retried
        let marker = FakeInputHelper.Event(type: 0x24, payload: [0x00, 0x05, 0x00, 0x06])
        for _ in 0..<10 { _ = viewer?.send(type: 0x24, payload: marker.payload) }
        wait { fake.received(marker) }
        viewer?.close()
        wait { fake.count(type: InputHelperClient.sessionEndType) >= 1 }
        usleep(200_000)
        let ev = fake.snapshot()
        let starts = ev.filter { $0.type == InputHelperClient.sessionStartType }
        let ends = ev.filter { $0.type == InputHelperClient.sessionEndType }
        expect(ev.first?.type == InputHelperClient.sessionStartType && starts.count == 1,
               "recovery: START retried once the helper is up, first on the wire, sent once (got \(starts.count))")
        expect(ev.contains(.init(type: 0x10, payload: [0, 0, 0])) && fake.received(marker),
               "recovery: events after the helper came up are delivered")
        expect(ends.count == 1 && ends.map(\.payload) == starts.map(\.payload),
               "recovery: one SESSION_END with the started id at close")
        return 0
    }

    /// Round 5: helper EOF is found by the socket monitor, not by a check per
    /// event. 50 events do not wake the monitor; killing the helper does, and
    /// the next event reconnects, re-announces the live session and arrives.
    private static func eofMonitor(_ expect: (Bool, String) -> Void) -> Int {
        guard let port = freeLoopbackPort(), let fake = FakeInputHelper.start(port: port) else {
            expect(false, "eof monitor: fake input helper listens"); return 0
        }
        let start = InputHelperClient.sessionStartType
        let id = InputHelperClient.sessionIDBytes(201)
        let client = InputHelperClient(port: port)
        _ = client.sendSessionStart(id: 201)
        _ = client.sendKey(cgCode: 0, down: true)
        wait { fake.snapshot().count == 2 }
        let wakeupsBefore = client.eofMonitorWakeups
        for _ in 0..<50 { _ = client.sendMouseMoveNormalized(nx: 7, ny: 9) }
        wait { fake.snapshot().count == 52 }
        usleep(100_000)
        expect(fake.snapshot().count == 52 && client.eofMonitorWakeups == wakeupsBefore,
               "eof monitor: 50 events delivered, monitor not woken by events (wakeups \(wakeupsBefore) -> \(client.eofMonitorWakeups))")

        fake.dropCurrentConnection()     // helper dies
        fake.waitIdle()
        fake.stop()
        wait { !client.isConnected }
        expect(!client.isConnected, "eof monitor: helper EOF detected without sending anything")
        guard let restarted = FakeInputHelper.start(port: port) else {
            expect(false, "eof monitor: helper restarts on its port"); return 0
        }
        defer { restarted.stop() }
        _ = client.sendKey(cgCode: 0, down: false)
        wait { restarted.snapshot().count >= 2 }
        let got = restarted.snapshot()
        expect(got == [.init(type: start, payload: id), .init(type: 0x10, payload: [0, 0, 0])],
               "eof monitor: first event after the helper restart re-sends START and is delivered (got \(got.map { "\($0.type):\($0.payload)" }))")
        _ = client.sendSessionEnd(id: 201)
        client.closeConnection()
        return 0
    }

    /// Round 5: the helper comes up between a failed SESSION_START and the
    /// send of that input message. The message must be dropped (no input
    /// outside a session the helper knows), the next one starts the session.
    private static func recoveryWindow(_ expect: (Bool, String) -> Void) -> Int {
        guard let helperPort = freeLoopbackPort(), let directPort = freeLoopbackPort(),
              let relayPort = freeLoopbackPort(), Set([helperPort, directPort, relayPort]).count == 3 else {
            expect(false, "window: free loopback ports"); return 0
        }
        let box = FakeBox()
        let client = InputHelperClient(port: helperPort)
        client.afterFailedSessionStart = {
            if box.fake == nil { box.fake = FakeInputHelper.start(port: helperPort) }
        }
        let started = DispatchSemaphore(value: 0)
        let result = StartResult()
        Thread.detachNewThread {
            do {
                result.servers = try ControlService.startServers(bindIP: ListenConfig.loopbackIP, clientIP: ListenConfig.loopbackIP,
                                                                 port: directPort, relayPort: relayPort, inject: true,
                                                                 helper: client)
            } catch {
                result.error = error
            }
            started.signal()
        }
        guard started.wait(timeout: .now() + 10) == .success, result.error == nil, result.servers.count == 2 else {
            expect(false, "window: listeners start with the helper down"); return 0
        }
        let servers = result.servers
        defer { servers.forEach { $0.stop() }; box.fake?.stop() }

        let viewer = MRC1Client(port: directPort)
        _ = viewer?.send(type: 0x10, payload: [1, 0, 65])            // START fails, helper comes up
        wait { box.fake != nil }
        usleep(300_000)
        guard let fake = box.fake else {
            expect(false, "window: helper came up after the failed START"); return 0
        }
        expect(fake.snapshot().isEmpty, "window: input whose START failed is not delivered (got \(fake.snapshot().map { "\($0.type):\($0.payload)" }))")
        _ = viewer?.send(type: 0x10, payload: [0, 0, 65])            // next input: START, then key
        wait { fake.snapshot().count >= 2 }
        viewer?.close()
        wait { fake.count(type: InputHelperClient.sessionEndType) >= 1 }
        usleep(200_000)
        let ev = fake.snapshot()
        let ok = ev.count == 3 && ev[0].type == InputHelperClient.sessionStartType
            && ev[1] == .init(type: 0x10, payload: [0, 0, 0])
            && ev[2].type == InputHelperClient.sessionEndType && ev[2].payload == ev[0].payload
        expect(ok, "window: helper sees START, then the key, then END with the same id (got \(ev.map { "\($0.type):\($0.payload)" }))")
        client.closeConnection()
        return 0
    }

    // MARK: PR-E: main-thread hops

    /// Run the main run loop briefly while waiting: the self-test runs on the
    /// main thread, and distributed notifications and main-queue work are
    /// delivered there.
    private static func spinMain(until cond: () -> Bool, seconds: Double = 5) {
        let deadline = Date().addingTimeInterval(seconds)
        while Date() < deadline, !cond() {
            _ = CFRunLoopRunInMode(CFRunLoopMode.defaultMode, 0.02, false)
        }
    }

    private static func startServer(inject: Bool, helperPort: UInt16?, clipboard: ClipboardBackend,
                                    inputSources: InputSourceCache,
                                    fileStagingRoot: URL? = nil,
                                    fileSendFolder: FileSendFolder = .shared,
                                    frontmostApp: @escaping () -> String? = { nil }) -> (ControlServer, UInt16)? {
        guard let port = freeLoopbackPort() else { return nil }
        let server = ControlServer(bindIP: ListenConfig.loopbackIP, allowedClientIP: ListenConfig.loopbackIP,
                                   port: port, inject: inject,
                                   settingsClientIP: { ListenConfig.loopbackIP }, acceptProxy: false,
                                   inputHelper: helperPort.map { InputHelperClient(port: $0) },
                                   allowFileSessions: fileStagingRoot != nil,
                                   fileStagingRoot: fileStagingRoot ?? FileUploadReceiver.defaultRoot,
                                   fileSendFolder: fileSendFolder,
                                   clipboard: clipboard, inputSources: inputSources,
                                   frontmostApp: frontmostApp)
        do { try server.start() } catch { return nil }
        return (server, port)
    }

    /// Clipboard poll: every 100 ms only the change count is read; contents
    /// are read only when it moved. Both directions behave as before: a local
    /// copy is sent to the viewer, a viewer copy is applied and not echoed.
    private static func clipboardPollReadsOnlyChangeCount(_ expect: (Bool, String) -> Void) -> Int {
        let board = FakeClipboard(text: "before-session")
        let cache = InputSourceCache(backend: FakeInputSource(id: "com.apple.keylayout.US"),
                                     notification: "io.jerislink.selftest.clipboard.\(getpid())")
        guard let (server, port) = startServer(inject: false, helperPort: nil, clipboard: board, inputSources: cache),
              let viewer = MRC1Client(port: port) else {
            expect(false, "clipboard poll: server and viewer start")
            return 0
        }
        defer { viewer.close(); server.stop() }
        _ = viewer.send(type: 0x30, payload: [])                     // CLIPBOARD_HELLO
        wait(until: { board.counts.changeCountReads >= 2 })
        let startReads = board.counts.textReads
        let polls0 = board.counts.changeCountReads
        usleep(1_000_000)
        let idle = board.counts
        let idlePolls = idle.changeCountReads - polls0
        print("clipboard poll: idle 1.0 s -> \(idlePolls) change-count polls, \(idle.textReads - startReads) content reads")
        expect(idlePolls >= 5 && idle.textReads == startReads,
               "clipboard poll: idle polls read only the change count (\(idlePolls) polls, \(idle.textReads - startReads) content reads)")

        board.localCopy("local-1")
        let tx1 = viewer.receive(timeout: 2)
        expect(tx1?.type == 0x31 && tx1.map { String(decoding: $0.payload, as: UTF8.self) } == "local-1",
               "clipboard poll: local copy is sent to the viewer")
        expect(board.counts.textReads == startReads + 1, "clipboard poll: one content read for one local change")

        _ = viewer.send(type: 0x31, payload: Array("remote-1".utf8))
        wait(until: { board.writes.contains("remote-1") })
        expect(board.writes == ["remote-1"], "clipboard poll: viewer copy is applied to the pasteboard")
        let echo = viewer.receive(timeout: 0.6)
        expect(echo == nil, "clipboard poll: applied viewer copy is not echoed back")
        let afterRX = board.counts.textReads
        usleep(500_000)
        expect(board.counts.textReads == afterRX, "clipboard poll: no content reads after the viewer copy while idle")

        _ = viewer.send(type: 0x31, payload: Array("remote-1".utf8))  // same text again: no rewrite
        usleep(300_000)
        expect(board.writes == ["remote-1"], "clipboard poll: unchanged viewer copy is not written again")

        board.localCopy("local-2")
        let tx2 = viewer.receive(timeout: 2)
        expect(tx2.map { String(decoding: $0.payload, as: UTF8.self) } == "local-2",
               "clipboard poll: a later local copy is still sent")
        return 0
    }

    /// Caps Lock alpha mode: the per-key input-source check reads the cache;
    /// the cache follows the change notification. TIS (and the main thread)
    /// is asked once per Caps press, never per key.
    private static func capsUsesInputSourceCache(_ expect: (Bool, String) -> Void) -> Int {
        guard let helper = FakeInputHelper.start() else {
            expect(false, "caps cache: fake input helper listens")
            return 0
        }
        defer { helper.stop() }
        let us = "com.apple.keylayout.US"
        let cangjie = "com.apple.inputmethod.TCIM.Cangjie"
        let source = FakeInputSource(id: us)
        let note = "io.jerislink.selftest.inputsource.\(getpid())"
        let cache = InputSourceCache(backend: source, notification: note)
        guard let (server, port) = startServer(inject: true, helperPort: helper.port,
                                               clipboard: FakeClipboard(text: nil), inputSources: cache),
              let viewer = MRC1Client(port: port) else {
            expect(false, "caps cache: server and viewer start")
            return 0
        }
        defer { viewer.close(); server.stop() }
        spinMain(until: { cache.refreshes >= 1 })
        expect(cache.current == us, "caps cache: first value read on the main thread at start")

        func key(_ semantic: UInt8, _ down: Bool) { _ = viewer.send(type: 0x10, payload: [down ? 1 : 0, 0, semantic]) }
        let shiftDown = FakeInputHelper.Event(type: 0x10, payload: [1, 0, 56])
        let readsBefore = source.counts.current

        key(20, true); key(20, false)                                 // Caps Lock: alpha mode on
        for _ in 0..<10 { key(65, true); key(65, false) }             // 10 x 'A'
        let aUp = FakeInputHelper.Event(type: 0x10, payload: [0, 0, 0])
        wait(until: { helper.snapshot().filter { $0 == aUp }.count >= 10 })
        let wrapped = helper.snapshot().filter { $0 == shiftDown }.count
        expect(wrapped == 20, "caps cache: alpha mode wraps each 'A' down/up in synthetic Shift (\(wrapped)/20)")
        let perKeyReads = source.counts.current - readsBefore
        expect(perKeyReads == 1, "caps cache: one TIS read for the Caps press, none for 20 key events (got \(perKeyReads))")

        source.set(cangjie)                                           // user switches input source on the Mac
        let refreshed = cache.refreshes
        CFNotificationCenterPostNotification(CFNotificationCenterGetDistributedCenter(),
                                             CFNotificationName(note as CFString), nil, nil, true)
        spinMain(until: { cache.refreshes > refreshed && cache.current == cangjie })
        expect(cache.current == cangjie, "caps cache: input-source notification updates the cache")

        key(66, true); key(66, false)                                 // 'B' after the switch
        let bUp = FakeInputHelper.Event(type: 0x10, payload: [0, 0, 11])
        wait(until: { helper.received(bUp) })
        usleep(100_000)
        expect(helper.received(bUp) && helper.snapshot().filter { $0 == shiftDown }.count == 20,
               "caps cache: after the switch no synthetic Shift reaches the input method")

        source.set(us)                                                // back to U.S.: alpha mode stays off
        let refreshed2 = cache.refreshes
        CFNotificationCenterPostNotification(CFNotificationCenterGetDistributedCenter(),
                                             CFNotificationName(note as CFString), nil, nil, true)
        spinMain(until: { cache.refreshes > refreshed2 })
        key(67, true); key(67, false)                                 // 'C'
        let cUp = FakeInputHelper.Event(type: 0x10, payload: [0, 0, 8])
        wait(until: { helper.received(cUp) })
        usleep(100_000)
        expect(helper.received(cUp) && helper.snapshot().filter { $0 == shiftDown }.count == 20,
               "caps cache: alpha mode was reset by the switch, as before")
        expect(source.counts.current - readsBefore == 1 && source.counts.selects == 0,
               "caps cache: still one TIS read in total, no input-source selects")
        return 0
    }

    /// The hop counter behind `main_hops=`: SystemClipboard.changeCount() from
    /// a socket thread does not hop; a content read does (read-only, the
    /// test never writes the real pasteboard).
    private static func mainThreadHopCounter(_ expect: (Bool, String) -> Void) -> Int {
        let before = MainThreadHops.total
        let done = DispatchSemaphore(value: 0)
        let box = HopBox()
        Thread.detachNewThread {
            for _ in 0..<100 { _ = SystemClipboard.shared.changeCount() }
            box.afterCounts = MainThreadHops.total
            _ = SystemClipboard.shared.readText()
            box.afterRead = MainThreadHops.total
            done.signal()
        }
        spinMain(until: { done.wait(timeout: .now()) == .success }, seconds: 5)
        expect(box.afterCounts == before, "main hops: 100 change-count reads off the main thread make 0 hops")
        expect(box.afterRead == before + 1, "main hops: one content read off the main thread makes 1 hop")
        return 0
    }

    /// --input-probe / --input-capture: keys, buttons and scrolls stamp the
    /// input time for the video service, moves never do, and the MRI1 send is
    /// timed. The stamp reaches a reader through Darwin notify (a name of this
    /// test's own, under this user's `user.uid.<uid>.` space).
    private static func probeStampsOnlyKeysButtonsScrolls(_ expect: (Bool, String) -> Void) -> Int {
        guard let fake = FakeInputHelper.start() else { expect(false, "input probe: fake input helper listens"); return 0 }
        defer { fake.stop() }
        expect(InputSignal.name().hasPrefix("user.uid.\(getuid()).") && InputSignal.presenceName(InputSignal.name()).hasSuffix(".control"),
               "input probe: the notify names live in this user's user.uid space")
        let name = InputSignal.name() + ".selftest.\(getpid())"
        let reader = InputSignal.Reader(name: name)
        _ = reader.latest() // the first check always reports a change
        let poster = InputSignal.Poster(name: name, minGapNs: 0, log: { _ in })
        expect(poster.available && reader.available, "input probe: notify name registers")
        let client = InputHelperClient(port: fake.port, probe: poster)
        defer { client.closeConnection() }

        let before = DispatchTime.now().uptimeNanoseconds
        expect(client.sendKey(cgCode: 0, down: true), "input probe: key reaches the helper")
        let afterKey = DispatchTime.now().uptimeNanoseconds
        expect(poster.postCount == 1, "input probe: a key stamps the input time")
        var stamp: UInt64?
        wait(until: { stamp = reader.latest(); return stamp != nil }, seconds: 2)
        expect(stamp.map { $0 >= before && $0 <= afterKey } == true, "input probe: the reader gets the key's send time")

        expect(client.sendMouseMove(dx: 1, dy: 1), "input probe: relative move reaches the helper")
        expect(client.sendMouseMoveNormalized(nx: 100, ny: 100), "input probe: normalized move reaches the helper")
        expect(poster.postCount == 1, "input probe: moves do not stamp")
        expect(client.sendMouseButton(button: 0, down: true), "input probe: button reaches the helper")
        expect(client.sendScroll(dx: 0, dy: -1), "input probe: scroll reaches the helper")
        expect(client.sendKey(cgCode: 0, down: false), "input probe: key up reaches the helper")
        expect(poster.postCount == 4, "input probe: button, scroll and key up stamp")
        wait(until: { fake.snapshot().count == 6 }, seconds: 2)
        expect(fake.snapshot().count == 6, "input probe: all six events reach the helper")

        // A burst inside minGapNs stamps once; a stamp never goes backwards
        // (synthetic times).
        let gapped = InputSignal.Poster(name: name, minGapNs: 2_000_000, log: { _ in })
        let t0: UInt64 = 1_000_000_000
        _ = gapped.delivered(startNs: t0, endNs: t0, signal: true)
        _ = gapped.delivered(startNs: t0 + 1_000_000, endNs: t0 + 1_000_000, signal: true)
        _ = gapped.delivered(startNs: t0 + 1_500_000, endNs: t0 + 1_500_000, signal: false)
        expect(gapped.postCount == 1, "input probe: a burst inside 2 ms stamps once")
        _ = gapped.delivered(startNs: t0 + 2_100_000, endNs: t0 + 2_100_000, signal: true)
        expect(gapped.postCount == 2, "input probe: the next key after 2 ms stamps again")
        _ = gapped.delivered(startNs: t0 + 10_000_000, endNs: t0 + 10_000_000, signal: true)
        _ = gapped.delivered(startNs: t0 + 5_000_000, endNs: t0 + 5_000_000, signal: true)
        expect(gapped.postCount == 3, "input probe: a send that ends before the last stamp never stamps")

        probeNotifyAccess(expect)
        probePresence(expect)
        probeConcurrentSends(expect)
        return 0
    }

    /// notifyd refuses another user's `user.uid.<uid>.` names: a process of
    /// this user can neither read another user's stamps nor post into them.
    private static func probeNotifyAccess(_ expect: (Bool, String) -> Void) {
        guard getuid() != 0 else {
            print("SKIP input probe: notify access (root may use any user's names)")
            return
        }
        let other = InputSignal.name(uid: getuid() + 1) + ".selftest.\(getpid())"
        let reader = InputSignal.Reader(name: other)
        let poster = InputSignal.Poster(name: other, log: { _ in })
        expect(!reader.available && reader.latest() == nil && !reader.stamperRunning(),
               "input probe: another user's stamp name cannot be read")
        expect(!poster.available, "input probe: another user's stamp name cannot be posted to")
    }

    /// The video service sees a control service that stamps only while one
    /// runs: the presence state holds a heartbeat the Poster refreshes, and a
    /// beat that is old, ahead of the clock or not one at all (a pid left by
    /// an older build, now used by another process) is not seen.
    private static func probePresence(_ expect: (Bool, String) -> Void) {
        let name = InputSignal.name() + ".presence.\(getpid())"
        let reader = InputSignal.Reader(name: name)
        expect(reader.available && !reader.stamperRunning(), "input presence: no control service yet")
        var poster: InputSignal.Poster? = InputSignal.Poster(name: name, log: { _ in })
        wait(until: { reader.stamperRunning() }, seconds: 2)
        expect(poster?.available == true && reader.stamperRunning(), "input presence: a live control service is seen")
        poster = nil
        wait(until: { !reader.stamperRunning() }, seconds: 2)
        expect(!reader.stamperRunning(), "input presence: a control service that stopped is not seen")

        // The heartbeat keeps a live control service fresh: beating every
        // 20 ms, it is seen by every check over at least 1 s against a
        // 500 ms limit (its first beat alone would go stale after 500 ms).
        // The span is what counts, not the number of checks: a busy machine
        // may sleep longer between them.
        let beatName = InputSignal.name() + ".presence-beat.\(getpid())"
        let beatReader = InputSignal.Reader(name: beatName)
        let beating = InputSignal.Poster(name: beatName, heartbeatNs: 20_000_000, log: { _ in })
        var checks = 0
        var seen = 0
        var late = 0
        let start = DispatchTime.now().uptimeNanoseconds
        var last = start
        while last - start < 1_000_000_000 || checks < 5 {
            last = DispatchTime.now().uptimeNanoseconds
            if last - start > 600_000_000 { late += 1 }
            checks += 1
            if beatReader.stamperRunning(maxAgeNs: 500_000_000) { seen += 1 }
            usleep(50_000)
        }
        expect(beating.available && late >= 1 && seen == checks,
               "input presence: the heartbeat keeps a live control service seen (\(seen) of \(checks) checks over \((last - start) / 1_000_000) ms, \(late) after 600 ms, 500 ms limit)")
        withExtendedLifetime(beating) {}

        // A control service that died without clearing the state leaves its
        // last beat, which goes stale; an older build left its pid, which
        // another process may now have (this one, or pid 1, where kill()
        // answers EPERM). None of these is seen.
        let deadName = InputSignal.name() + ".presence-dead.\(getpid())"
        let deadReader = InputSignal.Reader(name: deadName)
        var raw: Int32 = 0
        let registered = notify_register_check(InputSignal.presenceName(deadName), &raw) == 0
        func leave(_ value: UInt64) -> Bool { registered && notify_set_state(raw, value) == 0 }
        let now = DispatchTime.now().uptimeNanoseconds
        expect(leave(now) && deadReader.stamperRunning(), "input presence: a fresh beat is seen")
        expect(now > 4_000_000_000 && leave(now - 4_000_000_000) && !deadReader.stamperRunning(),
               "input presence: a beat 4 s old (a control service that died) is not seen")
        expect(leave(UInt64(getpid())) && !deadReader.stamperRunning(),
               "input presence: a pid left in the state is not seen, though a live process has that pid")
        expect(leave(1) && !deadReader.stamperRunning(),
               "input presence: a pid kill() answers EPERM for is not seen")
        expect(leave(DispatchTime.now().uptimeNanoseconds + 10_000_000_000) && !deadReader.stamperRunning(),
               "input presence: a beat ahead of the clock is not seen")
        if registered { _ = notify_cancel(raw) }

        let s: UInt64 = 10_000_000_000
        let limit = InputSignal.presenceMaxAgeNs
        expect(InputSignal.beatIsFresh(s, nowNs: s + limit, maxAgeNs: limit)
                && !InputSignal.beatIsFresh(s, nowNs: s + limit + 1, maxAgeNs: limit)
                && !InputSignal.beatIsFresh(0, nowNs: s, maxAgeNs: limit)
                && !InputSignal.beatIsFresh(s + 1, nowNs: s, maxAgeNs: limit)
                && limit == 3 * InputSignal.heartbeatNs,
               "input presence: a beat is fresh up to 3 s (three beats) old, never 0 or ahead of the clock")
    }

    /// Concurrent sends: the time is taken and the stamp published under the
    /// client's lock, so stamps go out in send order and never closer than
    /// minGapNs, and every event still reaches the helper.
    private static func probeConcurrentSends(_ expect: (Bool, String) -> Void) {
        guard let fake = FakeInputHelper.start() else { expect(false, "input probe: fake input helper listens (concurrent)"); return }
        defer { fake.stop() }
        final class Stamps: @unchecked Sendable {
            private let lock = NSLock()
            private var values: [UInt64] = []
            private var oks = 0
            func add(_ v: UInt64) { lock.lock(); values.append(v); lock.unlock() }
            func ok() { lock.lock(); oks += 1; lock.unlock() }
            var all: [UInt64] { lock.lock(); defer { lock.unlock() }; return values }
            var okCount: Int { lock.lock(); defer { lock.unlock() }; return oks }
        }
        let stamps = Stamps()
        let name = InputSignal.name() + ".concurrent.\(getpid())"
        let poster = InputSignal.Poster(name: name, minGapNs: 2_000_000, observe: { stamps.add($0) }, log: { _ in })
        let client = InputHelperClient(port: fake.port, probe: poster)
        defer { client.closeConnection() }
        let threads = 8, perThread = 40
        let done = DispatchGroup()
        for _ in 0..<threads {
            done.enter()
            Thread.detachNewThread {
                for i in 0..<perThread {
                    let ok = i % 3 == 0 ? client.sendScroll(dx: 0, dy: 1)
                        : client.sendKey(cgCode: 0, down: i % 2 == 0)
                    if ok { stamps.ok() }
                    if i % 8 == 0 { usleep(1_000) }
                }
                done.leave()
            }
        }
        let finished = done.wait(timeout: .now() + 20) == .success
        let all = stamps.all
        let inOrder = zip(all.dropFirst(), all).allSatisfy { $0 > $1 && $0 - $1 >= 2_000_000 }
        expect(finished && stamps.okCount == threads * perThread, "input probe: \(threads * perThread) concurrent sends succeed")
        expect(!all.isEmpty && inOrder && UInt64(all.count) == poster.postCount,
               "input probe: concurrent stamps rise in send order, at least 2 ms apart (\(all.count) stamps)")
        wait(until: { fake.snapshot().count == threads * perThread }, seconds: 5)
        expect(fake.snapshot().count == threads * perThread, "input probe: every concurrent event reaches the helper")
    }

    /// F1 file sessions on the real listeners: the direct listener answers
    /// FILE_HELLO, echoes PING and refuses requests; malformed input, a late
    /// HELLO and the loopback relay get no answer. No file session is an
    /// input session.
    private static func fileSessions(_ expect: (Bool, String) -> Void) -> Int {
        guard let fake = FakeInputHelper.start() else { expect(false, "file e2e: fake input helper listens"); return 0 }
        defer { fake.stop() }
        guard let directPort = freeLoopbackPort(), let relayPort = freeLoopbackPort(), directPort != relayPort else {
            expect(false, "file e2e: free loopback ports"); return 0
        }
        let started = DispatchSemaphore(value: 0)
        let result = StartResult()
        Thread.detachNewThread {
            do {
                result.servers = try ControlService.startServers(bindIP: ListenConfig.loopbackIP, clientIP: ListenConfig.loopbackIP,
                                                                 port: directPort, relayPort: relayPort, inject: true,
                                                                 helper: InputHelperClient(port: fake.port))
            } catch {
                result.error = error
            }
            started.signal()
        }
        guard started.wait(timeout: .now() + 10) == .success, result.error == nil, result.servers.count == 2 else {
            expect(false, "file e2e: listeners start"); return 0
        }
        let servers = result.servers
        defer { servers.forEach { $0.stop() } }

        guard let file = MRC1Client(port: directPort) else { expect(false, "file e2e: viewer connects"); return 0 }
        _ = file.send(type: 0x50, payload: [1, 0, 0])                // FILE_HELLO proto 1, caps 0
        if let ack = file.receive(timeout: 3), ack.type == 0x51,
           case let .helloAck(proto, caps, maxChunk, maxTotal)? = FileProto.decode(type: ack.type, payload: ack.payload) {
            expect(proto == 1 && caps == FileProto.Caps.host && maxChunk == 32 * 1024 && maxTotal == 20 * 1024 * 1024 * 1024,
                   "file e2e: direct listener answers HELLO_ACK proto=1 caps=upload+reveal+announce chunk=32K total=20G")
        } else {
            expect(false, "file e2e: direct listener answers HELLO_ACK proto=1 caps=upload+reveal+announce chunk=32K total=20G")
        }
        _ = file.send(type: 0x5B, payload: [9, 8, 7, 6])
        let pong = file.receive(timeout: 3)
        expect(pong?.type == 0x5B && pong?.payload == [9, 8, 7, 6], "file e2e: PING echoed with its token")
        _ = file.send(type: 0x52, payload: FileProto.Message.offer(transfer: 42, purpose: FileProto.Purpose.push,
                                                                    entries: 1, total: 10).encode()!)
        let rej = file.receive(timeout: 3)
        expect(rej?.type == 0x54 && rej?.payload == [0, 0, 0, 42, FileProto.Status.denied], "file e2e: OFFER push refused with REJECT denied (F5)")
        // REVEAL is covered by fileSendEndToEnd with a temp folder: here it
        // would open the real ~/Downloads/JerisLink in Finder.
        _ = file.send(type: 0x10, payload: [1, 0, 65])               // a KEY inside a file session
        expect(file.receive(timeout: 3) == nil, "file e2e: non-file message closes the file session")
        file.close()

        let badHello = MRC1Client(port: directPort)
        _ = badHello?.send(type: 0x50, payload: [1, 0])              // 2 bytes: malformed
        expect(badHello != nil && badHello?.receive(timeout: 2) == nil, "file e2e: malformed HELLO gets no ACK and is closed")
        badHello?.close()

        let late = MRC1Client(port: directPort)
        _ = late?.send(type: 0x01, payload: [1, 2, 3, 4])            // PING first, then HELLO
        _ = late?.send(type: 0x50, payload: [1, 0, 0])
        let latePong = late?.receive(timeout: 2)
        expect(latePong?.type == 0x02 && late?.receive(timeout: 2) == nil, "file e2e: HELLO after another message is refused")
        late?.close()

        let relay = MRC1Client(port: relayPort)
        _ = relay?.send(type: 0x50, payload: [1, 0, 0])
        expect(relay != nil && relay?.receive(timeout: 2) == nil, "file e2e: loopback relay refuses FILE_HELLO")
        relay?.close()

        usleep(300_000)
        expect(fake.count(type: InputHelperClient.sessionStartType) == 0 && fake.snapshot().isEmpty,
               "file e2e: file sessions start no input session and inject nothing")
        let stats = servers[0].statsLine()
        expect(stats.contains("file_sessions=1 file_refused=2"), "file e2e: direct stats count 1 session, 2 refused (\(stats))")
        expect(servers[1].statsLine().contains("file_sessions=0 file_refused=1"), "file e2e: relay stats count 1 refused")
        return 0
    }

    /// r3: Cmd+V from the viewer while an upload runs and Finder is frontmost
    /// never reaches the helper (Finder would save the text clipboard as a
    /// .textClipping); the viewer's notice session gets NOTICE paste_busy.
    /// Another frontmost app, no upload running, or no viewer that shows
    /// NOTICE: Cmd+V passes as before.
    private static func finderPasteRefused(_ expect: (Bool, String) -> Void) -> Int {
        guard let helper = FakeInputHelper.start() else { expect(false, "finder paste: fake input helper listens"); return 0 }
        defer { helper.stop() }
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("jl-finder-paste-\(getpid())", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: root) }
        let front = FrontBox(FinderPasteGate.finderBundleID)
        let cache = InputSourceCache(backend: FakeInputSource(id: "com.apple.keylayout.US"),
                                     notification: "io.jerislink.selftest.finderpaste.\(getpid())")
        guard let (server, port) = startServer(inject: true, helperPort: helper.port, clipboard: FakeClipboard(text: nil),
                                               inputSources: cache, fileStagingRoot: root, frontmostApp: { front.get() }),
              let keys = MRC1Client(port: port), let upload = MRC1Client(port: port), let notice = MRC1Client(port: port) else {
            expect(false, "finder paste: server and sessions start")
            return 0
        }
        defer { keys.close(); upload.close(); notice.close(); server.stop() }
        typealias M = FileProto.Message
        func decoded(_ c: MRC1Client, _ timeout: Double) -> M? {
            c.receive(timeout: timeout).flatMap { FileProto.decode(type: $0.type, payload: $0.payload) }
        }
        func send(_ c: MRC1Client, _ m: M) { _ = c.send(type: m.type, payload: m.encode()!) }
        func key(_ semantic: UInt8, _ down: Bool) { _ = keys.send(type: 0x10, payload: [down ? 1 : 0, 0, semantic]) }
        func cmdV() { key(3, true); key(86, true); key(86, true); key(86, false); key(3, false) }
        let vDown = FakeInputHelper.Event(type: 0x10, payload: [1, 0, 9])
        let vUp = FakeInputHelper.Event(type: 0x10, payload: [0, 0, 9])
        var marker: UInt8 = 65
        /// Type a letter after the keys under test, so "nothing arrived" is
        /// checked once the helper has seen everything sent before it.
        @discardableResult func flush() -> Bool {
            let up = FakeInputHelper.Event(type: 0x10, payload: [0, 0, UInt8(Self.letterCode(marker))])
            let before = helper.snapshot().filter { $0 == up }.count
            key(marker, true); key(marker, false)
            wait(until: { helper.snapshot().filter { $0 == up }.count > before })
            marker += 1
            return helper.snapshot().filter { $0 == up }.count > before
        }
        func vCount() -> Int { helper.snapshot().filter { $0 == vDown || $0 == vUp }.count }
        /// What the helper and the server saw, printed only with a failure.
        func diag() -> String {
            let types = helper.snapshot().map { String($0.type, radix: 16) }.joined(separator: ",")
            return " [helper connections=\(helper.connections) max_concurrent=\(helper.maxConcurrentConnections)"
                + " events=\(types) \(server.statsLine())]"
        }
        func vMessage(_ want: Int, _ what: String) -> String {
            let got = vCount()
            return "finder paste: \(what) (\(got) V events)" + (got == want ? "" : diag())
        }

        send(notice, .hello(proto: 1, caps: FileProto.Caps.notice))
        expect(notice.receive(timeout: 3)?.type == 0x51, "finder paste: notice session HELLO_ACK")
        send(upload, .hello(proto: 1, caps: 0))
        expect(upload.receive(timeout: 3)?.type == 0x51, "finder paste: upload session HELLO_ACK")

        // The helper gets keys from this viewer before anything is tested:
        // the first key opens the input session (SESSION_START).
        let warm = flush()
        expect(warm, "finder paste: helper receives keys from the viewer" + (warm ? "" : diag()))

        // No upload yet: Cmd+V in Finder passes (a normal file paste).
        cmdV(); flush()
        expect(vCount() == 3, vMessage(3, "idle Cmd+V in Finder reaches the Mac (V down, repeat, up)"))

        // A Send to is running.
        let body = [UInt8](repeating: 7, count: 70_000)
        send(upload, .offer(transfer: 11, purpose: FileProto.Purpose.send, entries: 1, total: UInt64(body.count)))
        send(upload, FileUploadSelfTest.entry(11, 0, "big.bin", size: body.count))
        expect(decoded(upload, 3) == .reply(transfer: 11, status: FileProto.Status.ok), "finder paste: send offer accepted")
        send(upload, FileUploadSelfTest.chunks(11, 0, body)[0])

        cmdV(); flush()
        expect(vCount() == 3, vMessage(3, "Cmd+V in Finder mid-transfer never reaches the Mac"))
        let cmdPassed = helper.received(.init(type: 0x10, payload: [1, 0, 55])) && helper.received(.init(type: 0x10, payload: [0, 0, 55]))
        expect(cmdPassed, "finder paste: Command down and up still pass" + (cmdPassed ? "" : diag()))
        expect(decoded(notice, 2) == .notice(code: FileProto.Notice.pasteBusy), "finder paste: viewer gets NOTICE paste_busy")
        expect(notice.receive(timeout: 0.4) == nil, "finder paste: one NOTICE for one refused Cmd+V")
        expect(server.statsLine().contains("finder_paste_refused=1"), "finder paste: stats count the refusal")

        // Another app frontmost: text paste works mid-transfer.
        front.set("com.apple.TextEdit")
        cmdV(); flush()
        expect(vCount() == 6, vMessage(6, "Cmd+V in another app mid-transfer passes"))
        expect(notice.receive(timeout: 0.4) == nil, "finder paste: no NOTICE for another app")

        // No viewer that shows NOTICE: never eaten silently.
        front.set(FinderPasteGate.finderBundleID)
        notice.close()
        usleep(300_000)
        cmdV(); flush()
        expect(vCount() == 9, vMessage(9, "without a notice session Cmd+V passes"))

        // Upload finished (cancelled): Cmd+V in Finder passes again.
        send(upload, .cancel(transfer: 11, reason: FileProto.Status.cancelled))
        guard let again = MRC1Client(port: port) else { expect(false, "finder paste: second notice session"); return 0 }
        defer { again.close() }
        send(again, .hello(proto: 1, caps: FileProto.Caps.notice))
        expect(again.receive(timeout: 3)?.type == 0x51, "finder paste: second notice session HELLO_ACK")
        _ = upload.receive(timeout: 1)                                // RESULT cancelled, if any
        cmdV(); flush()
        expect(vCount() == 12, vMessage(12, "after the transfer Cmd+V in Finder passes"))
        expect(again.receive(timeout: 0.4) == nil, "finder paste: no NOTICE once idle")
        return 0
    }

    /// CGKeyCode the host injects for semantic A-Z (macKeyCode), for flush markers.
    private static func letterCode(_ semantic: UInt8) -> Int {
        let codes: [UInt8: Int] = [65: 0, 66: 11, 67: 8, 68: 2, 69: 14, 70: 3, 71: 5, 72: 4]
        return codes[semantic] ?? 0
    }

    /// F2 over a real socket: a paste upload lands in staging, the pasteboard
    /// gets the file URLs, the clipboard text session does not echo that
    /// change, and a dropped session removes its partial upload.
    private static func fileUploadEndToEnd(_ expect: (Bool, String) -> Void) -> Int {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("jl-upload-e2e-\(getpid())", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: root) }
        let board = FakeClipboard(text: "before-upload")
        let cache = InputSourceCache(backend: FakeInputSource(id: "com.apple.keylayout.US"),
                                     notification: "io.jerislink.selftest.upload.\(getpid())")
        guard let (server, port) = startServer(inject: false, helperPort: nil, clipboard: board, inputSources: cache,
                                               fileStagingRoot: root),
              let text = MRC1Client(port: port), let file = MRC1Client(port: port) else {
            expect(false, "upload e2e: server and sessions start")
            return 0
        }
        defer { text.close(); file.close(); server.stop() }
        _ = text.send(type: 0x30, payload: [])                       // CLIPBOARD_HELLO
        wait(until: { board.counts.changeCountReads >= 2 })
        _ = file.send(type: 0x50, payload: [1, 0, 0])
        expect(file.receive(timeout: 3)?.type == 0x51, "upload e2e: HELLO_ACK")

        typealias M = FileProto.Message
        let body = (0..<100_000).map { UInt8(($0 * 7) & 0xff) }
        var msgs: [M] = [.offer(transfer: 9, purpose: FileProto.Purpose.paste, entries: 1, total: UInt64(body.count)),
                         FileUploadSelfTest.entry(9, 0, "report.bin", size: body.count)]
        msgs += FileUploadSelfTest.chunks(9, 0, body)
        msgs.append(.fileEnd(transfer: 9, index: 0, sha256: FileUploadSelfTest.sha(body)))
        for m in msgs { _ = file.send(type: m.type, payload: m.encode()!) }
        var got: [M] = []
        while let p = file.receive(timeout: 5), let m = FileProto.decode(type: p.type, payload: p.payload) {
            got.append(m)
            if case .result = m { break }
        }
        expect(got.first == .reply(transfer: 9, status: FileProto.Status.ok), "upload e2e: REPLY ok")
        expect(got.last == .result(transfer: 9, status: FileProto.Status.ok, filesOK: 1), "upload e2e: RESULT ok files=1")
        let url = board.fileURLs.first
        expect(board.fileURLs.count == 1 && url.flatMap { try? Data(contentsOf: $0) }.map(Array.init) == body,
               "upload e2e: pasteboard file URL points at the staged bytes")
        expect(text.receive(timeout: 0.8) == nil, "upload e2e: clipboard session does not echo the file-URL change")
        expect(server.statsLine().contains("file_uploads=0"), "upload e2e: session stats fold in at session end")

        // A second upload dropped halfway removes its partial file.
        let half: [M] = [.offer(transfer: 10, purpose: FileProto.Purpose.paste, entries: 1, total: UInt64(body.count)),
                         FileUploadSelfTest.entry(10, 0, "half.bin", size: body.count)] + Array(FileUploadSelfTest.chunks(10, 0, body).prefix(1))
        for m in half { _ = file.send(type: m.type, payload: m.encode()!) }
        expect(file.receive(timeout: 3).flatMap { FileProto.decode(type: $0.type, payload: $0.payload) }
               == .reply(transfer: 10, status: FileProto.Status.ok), "upload e2e: second offer accepted")
        wait(until: { FileUploadSelfTest.jlparts(root) == 1 })
        file.close()
        wait(until: { FileUploadSelfTest.jlparts(root) == 0 && FileUploadSelfTest.transferDirs(root).count == 1 })
        expect(FileUploadSelfTest.jlparts(root) == 0 && FileUploadSelfTest.transferDirs(root).count == 1,
               "upload e2e: drop removes the partial upload, the finished paste stays for Finder")
        wait(until: { server.statsLine().contains("file_uploads=1 file_upload_failed=1") })
        expect(server.statsLine().contains("file_uploads=1 file_upload_failed=1 file_rx_bytes=\(body.count + 32768)"),
               "upload e2e: stats file_uploads=1 failed=1 rx bytes (\(server.statsLine()))")
        return 0
    }

    /// F4 over a real socket: a drop (purpose=send) lands in the send folder,
    /// a second drop of the same name becomes "name 2.ext", the folder opens
    /// after each, REVEAL opens it again with no reply, and staging is gone.
    private static func fileSendEndToEnd(_ expect: (Bool, String) -> Void) -> Int {
        let fm = FileManager.default
        let base = fm.temporaryDirectory.appendingPathComponent("jl-send-e2e-\(getpid())", isDirectory: true)
        defer { try? fm.removeItem(at: base) }
        try? fm.createDirectory(at: base.appendingPathComponent("Downloads"), withIntermediateDirectories: true)
        let opened = OpenedFolders()
        let folder = FileSendFolder(primary: base.appendingPathComponent("Downloads/JerisLink", isDirectory: true),
                                    fallback: base.appendingPathComponent("JerisLink Received", isDirectory: true),
                                    onMain: FileSendFolder.inline, openFolder: { opened.add($0) })
        let staging = base.appendingPathComponent("staging", isDirectory: true)
        let board = FakeClipboard(text: "before-send")
        let cache = InputSourceCache(backend: FakeInputSource(id: "com.apple.keylayout.US"),
                                     notification: "io.jerislink.selftest.send.\(getpid())")
        guard let (server, port) = startServer(inject: false, helperPort: nil, clipboard: board, inputSources: cache,
                                               fileStagingRoot: staging, fileSendFolder: folder),
              let file = MRC1Client(port: port) else {
            expect(false, "send e2e: server and session start")
            return 0
        }
        defer { file.close(); server.stop() }
        _ = file.send(type: 0x50, payload: [1, 0, 0])
        expect(file.receive(timeout: 3)?.type == 0x51, "send e2e: HELLO_ACK")

        typealias M = FileProto.Message
        let body = (0..<70_000).map { UInt8(($0 * 13) & 0xff) }
        func drop(_ t: UInt32) -> [M] {
            var msgs: [M] = [.offer(transfer: t, purpose: FileProto.Purpose.send, entries: 1, total: UInt64(body.count)),
                             FileUploadSelfTest.entry(t, 0, "photo.jpg", size: body.count)]
            msgs += FileUploadSelfTest.chunks(t, 0, body)
            msgs.append(.fileEnd(transfer: t, index: 0, sha256: FileUploadSelfTest.sha(body)))
            for m in msgs { _ = file.send(type: m.type, payload: m.encode()!) }
            var got: [M] = []
            while let p = file.receive(timeout: 5), let m = FileProto.decode(type: p.type, payload: p.payload) {
                got.append(m)
                if case .result = m { break }
            }
            return got
        }
        let first = drop(21)
        expect(first.first == .reply(transfer: 21, status: FileProto.Status.ok) &&
               first.last == .result(transfer: 21, status: FileProto.Status.ok, filesOK: 1), "send e2e: first drop REPLY ok, RESULT ok")
        let second = drop(22)
        expect(second.last == .result(transfer: 22, status: FileProto.Status.ok, filesOK: 1), "send e2e: second drop RESULT ok")
        let dest = folder.primary
        let names = ((try? fm.contentsOfDirectory(atPath: dest.path)) ?? []).sorted()
        expect(names == ["photo 2.jpg", "photo.jpg"], "send e2e: same name twice gives photo.jpg and photo 2.jpg (\(names))")
        expect((try? Data(contentsOf: dest.appendingPathComponent("photo 2.jpg"))).map(Array.init) == body,
               "send e2e: bytes match")
        expect(board.fileURLs.isEmpty, "send e2e: a drop leaves the pasteboard alone")
        expect(FileUploadSelfTest.transferDirs(staging).isEmpty, "send e2e: no staging left after a send")
        wait(until: { opened.count == 2 })
        expect(opened.all == [dest, dest], "send e2e: the folder opens after each drop (\(opened.count))")
        _ = file.send(type: 0x5C, payload: [0, 0, 0, 21])            // REVEAL
        wait(until: { opened.count == 3 })
        expect(opened.count == 3 && opened.all.last == dest, "send e2e: REVEAL opens the folder again")
        _ = file.send(type: 0x5B, payload: [1, 2, 3, 4])
        let pong = file.receive(timeout: 3)
        expect(pong?.type == 0x5B, "send e2e: REVEAL gets no reply; the next answer is the PING echo")
        return 0
    }

    /// F3 over a real socket: a Finder copy is announced only on a session
    /// that asked for announces, the text session does not send the
    /// filename text while it is open, REQUEST pulls the bytes, and a text
    /// copy made mid-paste waits until the paste is quiet, then cancels the
    /// announce and syncs.
    private static func fileAnnounceEndToEnd(_ expect: (Bool, String) -> Void) -> Int {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("jl-announce-e2e-\(getpid())", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: root) }
        let src = root.appendingPathComponent("src/report.bin")
        try? FileManager.default.createDirectory(at: src.deletingLastPathComponent(), withIntermediateDirectories: true)
        let body = FileAnnounceSelfTest.body(90_000)
        FileManager.default.createFile(atPath: src.path, contents: Data(body))
        let board = FakeClipboard(text: "before-announce")
        let cache = InputSourceCache(backend: FakeInputSource(id: "com.apple.keylayout.US"),
                                     notification: "io.jerislink.selftest.announce.\(getpid())")
        guard let (server, port) = startServer(inject: false, helperPort: nil, clipboard: board, inputSources: cache,
                                               fileStagingRoot: root.appendingPathComponent("staging")),
              let text = MRC1Client(port: port), let upload = MRC1Client(port: port), let pull = MRC1Client(port: port) else {
            expect(false, "announce e2e: server and sessions start")
            return 0
        }
        defer { text.close(); upload.close(); pull.close(); server.stop() }
        typealias M = FileProto.Message
        func next(_ c: MRC1Client, _ timeout: Double = 3) -> M? {
            c.receive(timeout: timeout).flatMap { FileProto.decode(type: $0.type, payload: $0.payload) }
        }
        _ = text.send(type: 0x30, payload: [])
        _ = upload.send(type: 0x50, payload: [1, 0, 0])                                   // caps 0: uploads only
        _ = pull.send(type: 0x50, payload: [1, 0, UInt8(FileProto.Caps.announce)])
        expect(next(upload) == .helloAck(proto: 1, caps: FileProto.Caps.host, maxChunk: FileProto.maxChunk, maxTotal: FileProto.maxTotalBytes),
               "announce e2e: HELLO_ACK advertises upload|announce")
        _ = next(pull)
        wait(until: { board.counts.changeCountReads >= 6 })

        board.localCopyFiles([src])
        guard case let .offer(t, purpose, entries, total)? = next(pull) else {
            expect(false, "announce e2e: Finder copy is announced")
            return 0
        }
        expect(purpose == FileProto.Purpose.announce && entries == 1 && total == UInt64(body.count), "announce e2e: OFFER purpose=announce")
        var st = stat()
        let mtime: Int64 = lstat(src.path, &st) == 0 ? Int64(st.st_mtimespec.tv_sec) : -1
        expect(next(pull) == .entry(transfer: t, index: 0, kind: FileProto.EntryKind.file, size: UInt64(body.count),
                                    mtime: mtime, path: Array("report.bin".utf8)),
               "announce e2e: ENTRY with the name, size and mtime")
        expect(upload.receive(timeout: 0.5) == nil, "announce e2e: a session without the announce cap gets nothing")
        expect(text.receive(timeout: 0.5) == nil, "announce e2e: text session does not send the filename text")

        // Explorer pulls in parts. A Mac copy between two parts (F3 r3,
        // Morris's Cmd+C mid-paste) must not cut the paste off: no CANCEL,
        // the next part is served, and the Windows clipboard is not touched.
        let half = body.count / 2
        _ = pull.send(type: FileProto.MsgType.request, payload: M.request(transfer: t, index: 0, offset: 0, length: UInt32(half)).encode()!)
        var got: [UInt8] = []
        var end: M?
        while got.count < half, let m = next(pull) {
            if case let .data(_, _, off, b) = m, off == UInt64(got.count) { got += b }
        }
        expect(got.count == half, "announce e2e: the first part arrives")
        board.localCopy("plain text")
        expect(pull.receive(timeout: 1) == nil, "announce e2e: a Mac copy mid-paste sends no CANCEL")
        expect(text.receive(timeout: 0.5) == nil, "announce e2e: and does not replace the Windows clipboard mid-paste")
        _ = pull.send(type: FileProto.MsgType.request,
                      payload: M.request(transfer: t, index: 0, offset: UInt64(half), length: UInt32(body.count - half)).encode()!)
        while let m = next(pull) {
            if case let .data(_, _, off, b) = m, off == UInt64(got.count) { got += b }
            if case .fileEnd = m { end = m; break }
            if case .reply = m { break }
        }
        expect(got == body && end == .fileEnd(transfer: t, index: 0, sha256: FileUploadSelfTest.sha(body)),
               "announce e2e: the rest is served after the Mac copy, bytes and FILE_END match")

        // Once the paste is quiet the waiting copy goes through.
        expect(next(pull, ControlServer.pullHoldSeconds + 3) == .cancel(transfer: t, reason: FileProto.Status.cancelled),
               "announce e2e: after the paste, the text copy cancels the announce")
        expect(text.receive(timeout: ControlServer.pullHoldSeconds + 3)?.payload == Array("plain text".utf8),
               "announce e2e: and the text then syncs")
        pull.close()
        wait(until: { server.statsLine().contains("file_announces=1 file_pulls=1 file_tx_bytes=\(body.count)") })
        expect(server.statsLine().contains("file_announces=1 file_pulls=1 file_tx_bytes=\(body.count)"),
               "announce e2e: stats (\(server.statsLine()))")
        return 0
    }

    /// r5: pushes go to the newest push-capable session that is still
    /// heard from. A second viewer window on the same PC can leave the
    /// first one's pull session open but silent; the broker skips it.
    private static func pushBrokerRouting(_ expect: (Bool, String) -> Void) {
        final class Clock: @unchecked Sendable { var t: Double = 1000 }
        let clock = Clock()
        let broker = PushBroker(now: { clock.t })
        let push = FileProto.Caps.pushService
        func job() -> PushJob { PushJob(files: []) }
        /// Offers a job; returns the session that took it, or the answer.
        func route() -> (UInt64?, SendWire.Reply?) {
            let j = job()
            if let r = broker.offer(j) { return (nil, r) }
            for id in UInt64(1)...20 {
                if let got = broker.take(session: id) { broker.finished(got); return (id, nil) }
            }
            return (nil, nil)
        }

        expect(route().1 == .notConnected, "push route: no session is not_connected")
        let a = broker.register(peerCaps: push)
        let up = broker.register(peerCaps: 0)
        expect(route().0 == a, "push route: a fresh push session takes the push")
        clock.t += PushBroker.liveSeconds - 1
        expect(route().0 == a, "push route: a session quiet for less than the live window still takes it")
        clock.t += 2
        expect(route().1 == .notConnected, "push route: a push session quiet past the live window is not_connected")
        broker.heard(up)
        expect(route().1 == .notConnected, "push route: a live caps-0 session does not make a quiet push session live")
        broker.heard(a)
        expect(route().0 == a, "push route: a PING makes the session live again")

        // A second viewer's pull session opens later, then goes quiet; the
        // older one keeps pinging and gets the push.
        let b = broker.register(peerCaps: push)
        expect(route().0 == b, "push route: the newest live push session wins")
        clock.t += 20; broker.heard(a)
        clock.t += 20; broker.heard(a)
        expect(route().0 == a, "push route: a newer but quiet session is skipped for an older live one")
        broker.heard(b)
        expect(route().0 == b, "push route: once heard again the newer session wins again")
        broker.unregister(b)
        broker.unregister(a)
        expect(route().1 == .oldViewer, "push route: only a caps-0 session left is old_viewer")
        broker.unregister(up)
        expect(broker.sessionCount == 0 && broker.isIdle, "push route: the broker is empty and idle")
    }

    /// F5b over real sockets: the send socket hands open files to the
    /// newest file session, which pushes them (OFFER purpose=push) and
    /// serves the viewer's REQUESTs. No session, an old viewer, a second
    /// push, an untrusted peer, a bad name and a folder each get their answer.
    private static func filePushEndToEnd(_ expect: (Bool, String) -> Void) -> Int {
        let root = FileManager.default.temporaryDirectory.appendingPathComponent("jl-push-e2e-\(getpid())", isDirectory: true)
        let sockDir = "/tmp/jlps-\(getpid())"
        defer { try? FileManager.default.removeItem(at: root); try? FileManager.default.removeItem(atPath: sockDir) }
        try? FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        let body = FileAnnounceSelfTest.body(70_000, seed: 5)
        let bigPath = root.appendingPathComponent("a.bin").path
        let emptyPath = root.appendingPathComponent("empty.txt").path
        FileManager.default.createFile(atPath: bigPath, contents: Data(body))
        FileManager.default.createFile(atPath: emptyPath, contents: Data())

        let broker = PushBroker()
        let socket = SendSocketServer(path: sockDir + "/send.sock", broker: broker, peerCheck: { _ in true })
        let refusing = SendSocketServer(path: sockDir + "/refuse.sock", broker: broker, peerCheck: { _ in false })
        do { try socket.start(); try refusing.start() } catch {
            expect(false, "push e2e: send sockets start (\(error.localizedDescription))")
            return 0
        }
        defer { socket.stop(); refusing.stop() }
        var st = stat()
        expect(lstat(sockDir, &st) == 0 && (st.st_mode & 0o777) == 0o700, "push e2e: socket folder is 0700")
        expect(lstat(socket.path, &st) == 0 && (st.st_mode & 0o777) == 0o600 && (st.st_mode & S_IFMT) == S_IFSOCK,
               "push e2e: socket is 0600")

        let sockPath = socket.path
        func submit(_ paths: [String], names: [String]? = nil, path: String? = nil) -> String? {
            pushSubmit(paths, names: names, path: path ?? sockPath)
        }
        final class Box: @unchecked Sendable { var reply: String?; let done = DispatchSemaphore(value: 0) }
        func submitAsync(_ paths: [String]) -> Box {
            let box = Box()
            Thread.detachNewThread { box.reply = pushSubmit(paths, names: nil, path: sockPath); box.done.signal() }
            return box
        }

        expect(submit([bigPath], path: refusing.path) == nil, "push e2e: an untrusted peer is closed with no reply")
        expect(refusing.refusedPeers == 1, "push e2e: the refusal is counted")
        expect(submit([bigPath]) == "not_connected", "push e2e: no viewer session answers not_connected")

        let board = FakeClipboard(text: "before-push")
        let cache = InputSourceCache(backend: FakeInputSource(id: "com.apple.keylayout.US"),
                                     notification: "io.jerislink.selftest.push.\(getpid())")
        guard let port = freeLoopbackPort() else { expect(false, "push e2e: free port"); return 0 }
        let server = ControlServer(bindIP: ListenConfig.loopbackIP, allowedClientIP: ListenConfig.loopbackIP,
                                   port: port, inject: false,
                                   settingsClientIP: { ListenConfig.loopbackIP }, acceptProxy: false,
                                   inputHelper: nil, allowFileSessions: true,
                                   fileStagingRoot: root.appendingPathComponent("staging"),
                                   clipboard: board, inputSources: cache, pushBroker: broker,
                                   frontmostApp: { nil })
        do { try server.start() } catch { expect(false, "push e2e: server starts"); return 0 }
        defer { server.stop() }
        typealias M = FileProto.Message
        func next(_ c: MRC1Client, _ timeout: Double = 3) -> M? {
            c.receive(timeout: timeout).flatMap { FileProto.decode(type: $0.type, payload: $0.payload) }
        }

        guard let old = MRC1Client(port: port) else { expect(false, "push e2e: old viewer connects"); return 0 }
        _ = old.send(type: 0x50, payload: [1, 0, UInt8(FileProto.Caps.upload)])
        expect(next(old) == .helloAck(proto: 1, caps: FileProto.Caps.host, maxChunk: FileProto.maxChunk, maxTotal: FileProto.maxTotalBytes),
               "push e2e: HELLO_ACK advertises the push service")
        wait(until: { broker.sessionCount == 1 })
        expect(submit([bigPath]) == "old_viewer", "push e2e: a viewer without the push cap answers old_viewer")
        // r4: keep this caps-0 session open. The viewer opens a caps-0
        // upload session and a push-capable pull session in either order;
        // `old` connects before the pull session, `upload` after it.
        defer { old.close() }

        guard let pull = MRC1Client(port: port) else { expect(false, "push e2e: viewer connects"); return 0 }
        defer { pull.close() }
        _ = pull.send(type: 0x50, payload: [1, 0, UInt8(FileProto.Caps.pushService)])
        _ = next(pull)
        wait(until: { broker.sessionCount == 2 })
        guard let upload = MRC1Client(port: port) else { expect(false, "push e2e: upload session connects"); return 0 }
        defer { upload.close() }
        _ = upload.send(type: 0x50, payload: [1, 0, 0])
        _ = next(upload)
        wait(until: { broker.sessionCount == 3 })
        expect(submit([emptyPath], names: ["a/b"]) == "bad_name", "push e2e: a name with a slash is refused")
        expect(submit([emptyPath], names: [".."]) == "bad_name", "push e2e: a dot name is refused")
        expect(submit([root.path], names: ["folder"]) == "bad_name", "push e2e: a folder descriptor is refused")
        expect(pull.receive(timeout: 0.3) == nil, "push e2e: refused batches send nothing to the viewer")

        // A push: OFFER + ENTRYs, REPLY ok, then the files by REQUEST.
        let first = submitAsync([bigPath, emptyPath])
        guard case let .offer(t, purpose, entries, total)? = next(pull) else {
            expect(false, "push e2e: OFFER arrives")
            return 0
        }
        expect(purpose == FileProto.Purpose.push && entries == 2 && total == UInt64(body.count) && t & 0x8000_0001 == 0x8000_0000,
               "push e2e: OFFER purpose=push, 2 entries, even id with the top bit")
        _ = lstat(bigPath, &st)
        expect(next(pull) == .entry(transfer: t, index: 0, kind: FileProto.EntryKind.file, size: UInt64(body.count),
                                    mtime: Int64(st.st_mtimespec.tv_sec), path: Array("a.bin".utf8)),
               "push e2e: ENTRY 0 with name, size and mtime")
        guard case let .entry(_, 1, _, 0, _, name1)? = next(pull) else { expect(false, "push e2e: ENTRY 1"); return 0 }
        expect(name1 == Array("empty.txt".utf8), "push e2e: ENTRY 1 is the empty file")
        expect(submit([bigPath]) == "busy", "push e2e: a second push while one runs answers busy")
        _ = pull.send(type: FileProto.MsgType.reply, payload: M.reply(transfer: t, status: FileProto.Status.ok).encode()!)
        expect(first.done.wait(timeout: .now() + 5) == .success && first.reply == "ok", "push e2e: the helper hears ok after REPLY ok")

        var got: [UInt8] = []
        var end: M?
        for off in stride(from: 0, to: body.count, by: 40_000) {
            let len = min(40_000, body.count - off)
            _ = pull.send(type: FileProto.MsgType.request,
                          payload: M.request(transfer: t, index: 0, offset: UInt64(off), length: UInt32(len)).encode()!)
        }
        while let m = next(pull) {
            if case let .data(_, 0, o, b) = m, o == UInt64(got.count) { got += b }
            if case .fileEnd = m { end = m; break }
            if case .reply = m { break }
        }
        expect(got == body && end == .fileEnd(transfer: t, index: 0, sha256: FileUploadSelfTest.sha(body)),
               "push e2e: file 0 bytes and FILE_END match")
        _ = pull.send(type: FileProto.MsgType.request, payload: M.request(transfer: t, index: 1, offset: 0, length: 0).encode()!)
        expect(next(pull) == .fileEnd(transfer: t, index: 1, sha256: FileUploadSelfTest.sha([])),
               "push e2e: the empty file gets FILE_END at once")
        _ = pull.send(type: FileProto.MsgType.result, payload: M.result(transfer: t, status: FileProto.Status.ok, filesOK: 2).encode()!)
        wait(until: { broker.isIdle })
        expect(broker.isIdle, "push e2e: RESULT ends the push")

        // A refusal from the viewer reaches the helper; an out-of-order
        // REQUEST is refused.
        let second = submitAsync([bigPath])
        guard case let .offer(t2, _, _, _)? = next(pull) else { expect(false, "push e2e: second OFFER"); return 0 }
        _ = next(pull)
        _ = pull.send(type: FileProto.MsgType.reply, payload: M.reply(transfer: t2, status: FileProto.Status.noSpace).encode()!)
        expect(second.done.wait(timeout: .now() + 5) == .success && second.reply == "no_space",
               "push e2e: a viewer refusal reaches the helper (no_space)")
        let third = submitAsync([bigPath])
        guard case let .offer(t3, _, _, _)? = next(pull) else { expect(false, "push e2e: third OFFER"); return 0 }
        _ = next(pull)
        _ = pull.send(type: FileProto.MsgType.reply, payload: M.reply(transfer: t3, status: FileProto.Status.ok).encode()!)
        _ = third.done.wait(timeout: .now() + 5)
        _ = pull.send(type: FileProto.MsgType.request, payload: M.request(transfer: t3, index: 0, offset: 100, length: 10).encode()!)
        expect(next(pull) == .reply(transfer: t3, status: FileProto.Status.failed), "push e2e: an out-of-order REQUEST is refused")
        wait(until: { broker.isIdle })
        expect(broker.isIdle, "push e2e: and the push ends")

        // The session closing mid-push lets go of the files.
        let fourth = submitAsync([bigPath])
        guard case .offer? = next(pull) else { expect(false, "push e2e: fourth OFFER"); return 0 }
        pull.close()
        expect(fourth.done.wait(timeout: .now() + 5) == .success && fourth.reply == "not_connected",
               "push e2e: a session closing before REPLY answers not_connected")
        wait(until: { broker.isIdle })
        expect(broker.isIdle, "push e2e: the broker is idle after the session closed")
        wait(until: { broker.sessionCount == 2 })
        expect(submit([bigPath]) == "old_viewer", "push e2e: with only caps-0 sessions left the push answers old_viewer")
        wait(until: { server.statsLine().contains("file_pushes=4") })
        expect(server.statsLine().contains("file_pushes=4"), "push e2e: stats (\(server.statsLine()))")

        // The real peer check never trusts this test process.
        var pair: [Int32] = [-1, -1]
        if socketpair(AF_UNIX, SOCK_STREAM, 0, &pair) == 0 {
            expect(!SendSocketServer.isTrustedHelper(pair[0]), "push e2e: the signature check refuses a process that is not the helper")
            Darwin.close(pair[0]); Darwin.close(pair[1])
        }
        expect(SendSocketServer.requirement.contains("identifier \"org.jeris.jerislink.send\"")
               && SendSocketServer.requirement.contains("leaf[subject.OU] = \"DD6947X9AG\""),
               "push e2e: the requirement names the helper and the team")
        return 0
    }

    /// Opens the paths like the helper and submits them; closes its copies.
    private static func pushSubmit(_ paths: [String], names: [String]?, path: String) -> String? {
        let fds = paths.map { open($0, O_RDONLY | O_CLOEXEC) }
        defer { fds.forEach { if $0 >= 0 { Darwin.close($0) } } }
        let leafs = names ?? paths.map { ($0 as NSString).lastPathComponent }
        return SendWire.submit(zip(leafs, fds).map { (name: Array($0.0.utf8), fd: $0.1) }, path: path, timeout: 15)
    }

    // MARK: mouse relay refusal

    /// A mouse relay listener as the control service starts it, with its
    /// caller check answered by `decision` (a refusal is what a video agent
    /// run from another executable gets).
    private static func mouseRelay(helperPort: UInt16, decision: RelayCaller.Decision,
                                   tag: String) -> (server: ControlServer, port: UInt16)? {
        guard let port = freeLoopbackPort() else { return nil }
        let cache = InputSourceCache(backend: FakeInputSource(id: "com.apple.keylayout.US"),
                                     notification: "io.jerislink.selftest.\(tag).\(getpid())")
        let server = ControlServer(bindIP: ListenConfig.loopbackIP, allowedClientIP: ListenConfig.loopbackIP,
                                   port: port, inject: true,
                                   settingsClientIP: { nil }, acceptProxy: false,
                                   inputHelper: InputHelperClient(port: helperPort), announceInputSessions: false,
                                   allowSensitiveControl: false, relayMouseOnly: true,
                                   relayCaller: { _, _ in decision },
                                   clipboard: FakeClipboard(text: nil), inputSources: cache,
                                   frontmostApp: { nil })
        do { try server.start() } catch { return nil }
        return (server, port)
    }

    /// The control service refuses the relay caller: it writes the refusal
    /// notice and closes each relay connection without reading. The client
    /// used to report every move as sent; now the next move finds the
    /// notice, counts the moves sent on that connection as refused, logs
    /// once, and the moves never reach the helper.
    private static func relayRefusalCounted(_ expect: (Bool, String) -> Void) -> Int {
        guard let helper = FakeInputHelper.start() else {
            expect(false, "relay refusal: fake input helper listens"); return 0
        }
        defer { helper.stop() }
        guard let relay = mouseRelay(helperPort: helper.port, decision: .reject("other-executable"),
                                     tag: "relayrefusal") else {
            expect(false, "relay refusal: refusing relay listener starts"); return 0
        }
        defer { relay.server.stop() }
        let log = RelayLogCapture()
        let client = LocalControlMouseClient(port: relay.port, logOutput: log.output)
        defer { client.closeConnection() }

        let moves = 8
        var allSent = true
        var taken: UInt64 = 0
        for i in 0..<moves {
            allSent = client.sendMouseMoveNormalized(nx: UInt16(100 + i), ny: 200) && allSent
            taken += client.takeRefusedMoves()
            // Let the relay refuse and close this connection before the next move.
            wait(until: { relay.server.relayRejected >= UInt64(i + 1) })
            usleep(50_000)
        }
        // Each move after the first found the previous connection refused.
        expect(allSent && client.refusedConnections == UInt64(moves - 1) && client.refusedMoves == UInt64(moves - 1)
               && taken == UInt64(moves - 1) && client.disconnects == 0,
               "relay refusal: \(moves - 1) refused connections and moves found and handed back (sent=\(allSent) refused=\(client.refusedConnections) moves=\(client.refusedMoves) taken=\(taken))")
        client.flushLog()
        let lines = log.lines
        expect(client.logLines == 1 && lines.count == 1 && lines[0].contains("connection refused (refusal notice"),
               "relay refusal: logged once, then rate-limited: \(lines.first ?? "none")")
        expect(client.failedSends == 0, "relay refusal: no failed sends counted (failed=\(client.failedSends))")
        expect(helper.count(type: 0x24) == 0 && relay.server.relayRejected == UInt64(moves),
               "relay refusal: no move reached the input helper, the relay refused \(relay.server.relayRejected) connections")
        return 0
    }

    /// The same path through the video service's UDP receive loop:
    /// `mouse_udp_forwarded` no longer counts moves the relay refused, and
    /// the stats line carries the refusal counters.
    private static func relayRefusalNotForwarded(_ expect: (Bool, String) -> Void) -> Int {
        guard let helper = FakeInputHelper.start() else {
            expect(false, "relay refusal udp: fake input helper listens"); return 0
        }
        defer { helper.stop() }
        guard let relay = mouseRelay(helperPort: helper.port, decision: .reject("other-executable"),
                                     tag: "relayrefusaludp"),
              let udpPort = freeLoopbackPort() else {
            expect(false, "relay refusal udp: refusing relay listener starts"); return 0
        }
        defer { relay.server.stop() }
        let udp = MouseMoveUDPServer(bindIP: ListenConfig.loopbackIP, allowedClientIP: ListenConfig.loopbackIP,
                                     port: udpPort, relayPort: relay.port)
        do { try udp.start() } catch { expect(false, "relay refusal udp: mouse UDP listener starts"); return 0 }
        defer { udp.stop() }
        let s = Darwin.socket(AF_INET, SOCK_DGRAM, 0)
        guard s >= 0 else { expect(false, "relay refusal udp: sender socket"); return 0 }
        defer { Darwin.close(s) }
        var addr = loopbackAddress(port: udpPort)
        let moves = 5
        for i in 0..<moves {
            let seq = UInt8(i + 1)
            let bytes: [UInt8] = [0x4d, 0x52, 0x4d, 0x31, 1, 0x24, 0, 0, 0, seq, 0x80, 0, 0x80, 0]
            _ = withUnsafePointer(to: &addr) { p in
                p.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                    bytes.withUnsafeBytes { Darwin.sendto(s, $0.baseAddress!, bytes.count, 0, sa, socklen_t(MemoryLayout<sockaddr_in>.size)) }
                }
            }
            wait(until: { udp.received >= UInt64(i + 1) && relay.server.relayRejected >= UInt64(i + 1) })
            usleep(50_000)
        }
        // The last move's connection is refused too, but only the next move
        // would find that out: one optimistic count is left.
        let refused = UInt64(moves - 1)
        let stats = udp.statsLine()
        expect(udp.received == UInt64(moves) && udp.forwarded == 1
               && stats.contains("mouse_relay_refused=\(refused) mouse_relay_refused_moves=\(refused) mouse_relay_send_failed=0 mouse_relay_disconnects=0"),
               "relay refusal udp: forwarded \(udp.forwarded) of \(moves) refused moves (was \(moves)); \(stats.split(separator: " ").filter { $0.hasPrefix("mouse_") }.joined(separator: " "))")
        expect(helper.count(type: 0x24) == 0, "relay refusal udp: no move reached the input helper")
        return 0
    }

    /// What the refusing relay writes: the 9-byte notice, then end of stream.
    private static func relayNoticeOnWire(_ expect: (Bool, String) -> Void, port: UInt16) {
        let s = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard s >= 0 else { expect(false, "relay notice: socket"); return }
        defer { Darwin.close(s) }
        var tv = timeval(tv_sec: 2, tv_usec: 0)
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        var addr = loopbackAddress(port: port)
        let rc = withUnsafePointer(to: &addr) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
        }
        guard rc == 0 else { expect(false, "relay notice: connect"); return }
        var got: [UInt8] = []
        var buf = [UInt8](repeating: 0, count: 64)
        var ended = false
        while got.count <= 64 {
            let n = buf.withUnsafeMutableBytes { Darwin.recv(s, $0.baseAddress!, $0.count, 0) }
            if n == 0 { ended = true; break }
            if n < 0 { break }
            got += buf[0..<n]
        }
        let want = MouseRelayRefusal.notice(MouseRelayRefusal.callerRefused)
        expect(got == want && ended,
               "relay notice: a refused caller reads MRC1 0x7A reason 1, then end of stream (got \(got.map { String(format: "%02x", $0) }.joined()), ended=\(ended))")
    }

    /// Collects relay log lines. With `gate`, each write waits for a signal
    /// (at most 10 s): a stalled stdout.
    private final class RelayLogCapture: @unchecked Sendable {
        private let lock = NSLock()
        private var stored: [String] = []
        private let gate: DispatchSemaphore?
        let queue = DispatchQueue(label: "io.jerislink.selftest.relaylog")
        init(gate: DispatchSemaphore? = nil) { self.gate = gate }

        var lines: [String] { lock.lock(); defer { lock.unlock() }; return stored }

        private func write(_ line: String) {
            if let gate { _ = gate.wait(timeout: .now() + 10) }
            lock.lock(); stored.append(line); lock.unlock()
        }

        var output: LocalControlMouseClient.LogOutput {
            LocalControlMouseClient.LogOutput(queue: queue, write: { line in self.write(line) })
        }
    }

    /// A relay stand-in that never writes the refusal notice. It reads each
    /// connection's first move, then ends it with a plain close (the client
    /// sees end of stream) or an abortive one (SO_LINGER 0: a reset). With
    /// `hold`, connections stay open until `endAll()`.
    private final class NoNoticeRelay: @unchecked Sendable {
        enum End { case close, reset }
        let port: UInt16
        private let fd: Int32
        private let end: End
        private let hold: Bool
        private let lock = NSLock()
        private var held: [Int32] = []
        private var acceptedCount: UInt64 = 0
        private var endedCount: UInt64 = 0

        var accepted: UInt64 { lock.lock(); defer { lock.unlock() }; return acceptedCount }
        var ended: UInt64 { lock.lock(); defer { lock.unlock() }; return endedCount }

        private init(fd: Int32, port: UInt16, end: End, hold: Bool) {
            self.fd = fd; self.port = port; self.end = end; self.hold = hold
        }

        static func start(end: End, hold: Bool = false) -> NoNoticeRelay? {
            guard let port = ControlServiceSelfTest.freeLoopbackPort() else { return nil }
            let s = Darwin.socket(AF_INET, SOCK_STREAM, 0)
            guard s >= 0 else { return nil }
            var addr = ControlServiceSelfTest.loopbackAddress(port: port)
            let rc = withUnsafePointer(to: &addr) { p in
                p.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.bind(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
            }
            guard rc == 0, Darwin.listen(s, 8) == 0 else { Darwin.close(s); return nil }
            let relay = NoNoticeRelay(fd: s, port: port, end: end, hold: hold)
            Thread.detachNewThread { relay.acceptLoop() }
            return relay
        }

        private func acceptLoop() {
            while true {
                let c = Darwin.accept(fd, nil, nil)
                if c < 0 { return }
                // Read the first move, so a plain close leaves nothing
                // unread (end of stream, not a reset).
                var buf = [UInt8](repeating: 0, count: 64)
                _ = buf.withUnsafeMutableBytes { Darwin.recv(c, $0.baseAddress!, $0.count, 0) }
                lock.lock(); acceptedCount += 1; if hold { held.append(c) }; lock.unlock()
                if !hold { finish(c) }
            }
        }

        private func finish(_ c: Int32) {
            if end == .reset {
                var lg = linger(l_onoff: 1, l_linger: 0)
                setsockopt(c, SOL_SOCKET, SO_LINGER, &lg, socklen_t(MemoryLayout<linger>.size))
            }
            Darwin.close(c)
            lock.lock(); endedCount += 1; lock.unlock()
        }

        func endAll() {
            lock.lock(); let all = held; held.removeAll(); lock.unlock()
            for c in all { finish(c) }
        }

        func stop() { endAll(); Darwin.shutdown(fd, SHUT_RDWR); Darwin.close(fd) }
    }

    /// The relay connection ends without the refusal notice, by end of
    /// stream and then by a reset: a disconnect of unknown cause. Counted
    /// and logged, never counted or taken back as refused.
    private static func relayDisconnectNotRefusal(_ expect: (Bool, String) -> Void) -> Int {
        for end in [NoNoticeRelay.End.close, .reset] {
            let name = end == .close ? "end of stream" : "reset"
            guard let relay = NoNoticeRelay.start(end: end) else {
                expect(false, "relay disconnect (\(name)): listener starts"); continue
            }
            defer { relay.stop() }
            let log = RelayLogCapture()
            let client = LocalControlMouseClient(port: relay.port, logOutput: log.output)
            defer { client.closeConnection() }
            let moves = 6
            var allSent = true
            var taken: UInt64 = 0
            for i in 0..<moves {
                allSent = client.sendMouseMoveNormalized(nx: UInt16(i), ny: 9) && allSent
                taken += client.takeRefusedMoves()
                wait(until: { relay.ended >= UInt64(i + 1) })
                usleep(50_000)
            }
            client.flushLog()
            let lines = log.lines
            expect(allSent && client.disconnects == UInt64(moves - 1) && client.refusedConnections == 0
                   && client.refusedMoves == 0 && taken == 0 && client.failedSends == 0,
                   "relay disconnect (\(name)): \(moves - 1) disconnects of unknown cause, nothing refused or taken back (sent=\(allSent) disconnects=\(client.disconnects) refused=\(client.refusedConnections) taken=\(taken))")
            expect(client.logLines == 1 && lines.count == 1 && lines[0].contains("without a refusal notice")
                   && lines[0].contains(end == .close ? "(closed)" : "(reset errno="),
                   "relay disconnect (\(name)): logged once on the log queue: \(lines.first ?? "none")")
        }
        return 0
    }

    /// A confirmed connection reset under the client: the next send fails.
    /// With no notice to read that is a disconnect of unknown cause, not a
    /// refusal; the move goes out on a new connection.
    private static func relaySendFailureNotRefusal(_ expect: (Bool, String) -> Void) -> Int {
        guard let relay = NoNoticeRelay.start(end: .reset, hold: true) else {
            expect(false, "relay send failure: listener starts"); return 0
        }
        defer { relay.stop() }
        let log = RelayLogCapture()
        let client = LocalControlMouseClient(port: relay.port, confirmWindowNs: 0, logOutput: log.output)
        defer { client.closeConnection() }
        var ok = client.sendMouseMoveNormalized(nx: 1, ny: 1)       // connects
        wait(until: { relay.accepted >= 1 })
        ok = client.sendMouseMoveNormalized(nx: 2, ny: 2) && ok     // peek: open, window 0: confirmed
        let peeksConfirmed = client.peeks
        relay.endAll()
        usleep(100_000)
        // Confirmed: no peek before a send. A send can still land in the
        // buffer right after a reset, so allow a second try.
        var tries = 0
        while client.disconnects == 0 && tries < 3 {
            ok = client.sendMouseMoveNormalized(nx: 3, ny: 3) && ok
            tries += 1
        }
        wait(until: { relay.accepted >= 2 })
        client.flushLog()
        let lines = log.lines
        expect(ok && client.disconnects == 1 && client.refusedConnections == 0 && client.takeRefusedMoves() == 0
               && client.failedSends == 0 && relay.accepted == 2,
               "relay send failure: one disconnect of unknown cause, nothing refused, the move went out on a new connection (disconnects=\(client.disconnects) refused=\(client.refusedConnections) failed=\(client.failedSends) connections=\(relay.accepted) tries=\(tries))")
        expect(peeksConfirmed == 1 && client.peeks == peeksConfirmed + 1 && lines.count == 1
               && lines[0].contains("(send failed errno=") && lines[0].contains("without a refusal notice"),
               "relay send failure: one peek, only after the failed send, to look for the notice (peeks \(peeksConfirmed) -> \(client.peeks)): \(lines.first ?? "none")")
        return 0
    }

    private static func sendUDPMove(_ s: Int32, port: UInt16, seq: UInt8) {
        var addr = loopbackAddress(port: port)
        let bytes: [UInt8] = [0x4d, 0x52, 0x4d, 0x31, 1, 0x24, 0, 0, 0, seq, 0x80, 0, 0x80, 0]
        _ = withUnsafePointer(to: &addr) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                bytes.withUnsafeBytes { Darwin.sendto(s, $0.baseAddress!, bytes.count, 0, sa, socklen_t(MemoryLayout<sockaddr_in>.size)) }
            }
        }
    }

    /// Through the UDP receive loop: relay connections lost without the
    /// notice take nothing off `mouse_udp_forwarded`.
    private static func relayDisconnectStaysForwarded(_ expect: (Bool, String) -> Void) -> Int {
        guard let relay = NoNoticeRelay.start(end: .close), let udpPort = freeLoopbackPort() else {
            expect(false, "relay disconnect udp: listener starts"); return 0
        }
        defer { relay.stop() }
        let udp = MouseMoveUDPServer(bindIP: ListenConfig.loopbackIP, allowedClientIP: ListenConfig.loopbackIP,
                                     port: udpPort, relayPort: relay.port)
        do { try udp.start() } catch { expect(false, "relay disconnect udp: mouse UDP listener starts"); return 0 }
        defer { udp.stop() }
        let s = Darwin.socket(AF_INET, SOCK_DGRAM, 0)
        guard s >= 0 else { expect(false, "relay disconnect udp: sender socket"); return 0 }
        defer { Darwin.close(s) }
        let moves = 5
        for i in 0..<moves {
            sendUDPMove(s, port: udpPort, seq: UInt8(i + 1))
            wait(until: { udp.received >= UInt64(i + 1) && relay.ended >= UInt64(i + 1) })
            usleep(50_000)
        }
        let stats = udp.statsLine()
        expect(udp.received == UInt64(moves) && udp.forwarded == UInt64(moves)
               && stats.contains("mouse_relay_refused=0 mouse_relay_refused_moves=0 mouse_relay_send_failed=0 mouse_relay_disconnects=\(moves - 1)"),
               "relay disconnect udp: all \(moves) moves stay forwarded, \(moves - 1) disconnects counted; \(stats.split(separator: " ").filter { $0.hasPrefix("mouse_") }.joined(separator: " "))")
        return 0
    }

    /// The log write stalls (a stuck stdout) while the relay keeps refusing.
    /// Each move still returns at once: the client only hands the line to
    /// its log queue. The lines come out once the write moves again.
    private static func relayLogOffReceiveQueue(_ expect: (Bool, String) -> Void) -> Int {
        guard let helper = FakeInputHelper.start() else {
            expect(false, "relay log queue: fake input helper listens"); return 0
        }
        defer { helper.stop() }
        guard let relay = mouseRelay(helperPort: helper.port, decision: .reject("other-executable"),
                                     tag: "relaylogqueue") else {
            expect(false, "relay log queue: refusing relay listener starts"); return 0
        }
        defer { relay.server.stop() }
        relayNoticeOnWire(expect, port: relay.port)
        let gate = DispatchSemaphore(value: 0)
        let log = RelayLogCapture(gate: gate)
        let client = LocalControlMouseClient(port: relay.port, logIntervalNs: 0, logOutput: log.output)
        defer { client.closeConnection() }
        let base = relay.server.relayRejected
        let moves = 6
        var slowest: UInt64 = 0
        for i in 0..<moves {
            let t0 = DispatchTime.now().uptimeNanoseconds
            _ = client.sendMouseMoveNormalized(nx: UInt16(i), ny: 5)
            _ = client.takeRefusedMoves()
            slowest = max(slowest, DispatchTime.now().uptimeNanoseconds - t0)
            wait(until: { relay.server.relayRejected >= base + UInt64(i + 1) })
            usleep(50_000)
        }
        let writtenWhileStalled = log.lines.count
        for _ in 0..<moves { gate.signal() }
        client.flushLog()
        let lines = log.lines
        expect(client.refusedConnections == UInt64(moves - 1) && client.logLines == UInt64(moves - 1)
               && writtenWhileStalled == 0 && slowest < 200_000_000,
               "relay log queue: \(moves - 1) refusals logged while the write was stalled; slowest move call \(slowest / 1000) us (a write on the caller's queue would wait up to 10 s), \(writtenWhileStalled) line(s) written meanwhile")
        expect(lines.count == moves - 1 && lines.allSatisfy { $0.contains("connection refused (refusal notice") },
               "relay log queue: all \(moves - 1) lines written once the write moved (\(lines.count))")
        return 0
    }

    /// An accepting relay: the connection is confirmed after the window and
    /// from then on a move is one send() and nothing else (no peek).
    private static func relayAcceptedConfirms(_ expect: (Bool, String) -> Void) -> Int {
        guard let helper = FakeInputHelper.start() else {
            expect(false, "relay confirm: fake input helper listens"); return 0
        }
        defer { helper.stop() }
        guard let relay = mouseRelay(helperPort: helper.port, decision: .allow(pid: getpid()),
                                     tag: "relayconfirm") else {
            expect(false, "relay confirm: accepting relay listener starts"); return 0
        }
        defer { relay.server.stop() }
        let client = LocalControlMouseClient(port: relay.port, confirmWindowNs: 200_000_000)
        defer { client.closeConnection() }

        let first = client.sendMouseMoveNormalized(nx: 1, ny: 1)       // connects: nothing to peek yet
        let early = client.sendMouseMoveNormalized(nx: 2, ny: 2)       // peek: open, inside the window
        let peeksEarly = client.peeks
        usleep(250_000)
        let late = client.sendMouseMoveNormalized(nx: 3, ny: 3)        // peek: open, past the window: confirmed
        let peeksConfirmed = client.peeks
        var steady = true
        for i in 0..<1000 { steady = client.sendMouseMoveNormalized(nx: UInt16(i), ny: 7) && steady }
        wait(until: { helper.count(type: 0x24) >= 1003 })
        expect(first && early && late && steady && peeksEarly == 1 && peeksConfirmed == 2 && client.peeks == 2,
               "relay confirm: confirmed after the window, then 1000 moves with no peek (peeks \(peeksEarly) -> \(peeksConfirmed) -> \(client.peeks))")
        expect(helper.count(type: 0x24) == 1003 && client.refusedConnections == 0 && client.takeRefusedMoves() == 0
               && client.failedSends == 0 && client.logLines == 0,
               "relay confirm: all 1003 moves reached the helper, nothing refused or logged (helper=\(helper.count(type: 0x24)))")
        return 0
    }

    /// Reads and drops everything on each connection (the bench's relay).
    private final class DrainListener: @unchecked Sendable {
        let port: UInt16
        private let fd: Int32
        private init(fd: Int32, port: UInt16) { self.fd = fd; self.port = port }

        static func start() -> DrainListener? {
            guard let port = ControlServiceSelfTest.freeLoopbackPort() else { return nil }
            let s = Darwin.socket(AF_INET, SOCK_STREAM, 0)
            guard s >= 0 else { return nil }
            var addr = ControlServiceSelfTest.loopbackAddress(port: port)
            let rc = withUnsafePointer(to: &addr) { p in
                p.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.bind(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
            }
            guard rc == 0, Darwin.listen(s, 8) == 0 else { Darwin.close(s); return nil }
            let d = DrainListener(fd: s, port: port)
            Thread.detachNewThread {
                while true {
                    let c = Darwin.accept(s, nil, nil)
                    if c < 0 { return }
                    Thread.detachNewThread {
                        var buf = [UInt8](repeating: 0, count: 65536)
                        while buf.withUnsafeMutableBytes({ Darwin.recv(c, $0.baseAddress!, $0.count, 0) }) > 0 {}
                        Darwin.close(c)
                    }
                }
            }
            return d
        }

        func stop() { Darwin.shutdown(fd, SHUT_RDWR); Darwin.close(fd) }
    }

    /// The relay client as it was before the refusal check (copied), the
    /// bench's baseline.
    private final class LegacyRelayClient {
        private let port: UInt16
        private var fd: Int32 = -1
        init(port: UInt16) { self.port = port }
        deinit { closeConnection() }
        func closeConnection() {
            if fd >= 0 { Darwin.shutdown(fd, SHUT_RDWR); Darwin.close(fd); fd = -1 }
        }
        private func ensureConnected() -> Bool {
            if fd >= 0 { return true }
            let s = Darwin.socket(AF_INET, SOCK_STREAM, 0)
            guard s >= 0 else { return false }
            var noSigPipe: Int32 = 1
            setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, socklen_t(MemoryLayout<Int32>.size))
            var noDelay: Int32 = 1
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &noDelay, socklen_t(MemoryLayout<Int32>.size))
            var addr = ControlServiceSelfTest.loopbackAddress(port: port)
            let rc = withUnsafePointer(to: &addr) { p in
                p.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                    Darwin.connect(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }
            guard rc == 0 else { Darwin.close(s); return false }
            fd = s
            return true
        }
        private func sendAll(_ bytes: [UInt8]) -> Bool {
            guard ensureConnected() else { return false }
            var offset = 0
            while offset < bytes.count {
                let n = bytes.withUnsafeBytes { raw in
                    Darwin.send(fd, raw.baseAddress!.advanced(by: offset), bytes.count - offset, 0)
                }
                if n <= 0 { closeConnection(); return false }
                offset += n
            }
            return true
        }
        func sendMouseMoveNormalized(nx: UInt16, ny: UInt16) -> Bool {
            let payload: [UInt8] = [UInt8(nx >> 8), UInt8(nx & 0xff), UInt8(ny >> 8), UInt8(ny & 0xff)]
            let n = UInt16(payload.count)
            let packet: [UInt8] = [0x4d, 0x52, 0x43, 0x31, 1, 0x24, UInt8(n >> 8), UInt8(n & 0xff)] + payload
            if sendAll(packet) { return true }
            closeConnection()
            return sendAll(packet)
        }
    }

    /// Cost of one relayed move on the UDP receive loop, before and after
    /// the refusal check. Interleaved blocks of calls to one draining relay:
    ///   before     the old client (copied above)
    ///   after      the new client once its connection is confirmed (steady state)
    ///   unconfirmed the new client peeking before every send (its first
    ///              window of a connection, the worst case)
    private static func relayMoveBench(_ expect: (Bool, String) -> Void) -> Int {
        guard let drain = DrainListener.start() else { expect(false, "relay bench: drain listener"); return 0 }
        defer { drain.stop() }
        let before = LegacyRelayClient(port: drain.port)
        let after = LocalControlMouseClient(port: drain.port, confirmWindowNs: 0)
        let unconfirmed = LocalControlMouseClient(port: drain.port, confirmWindowNs: UInt64.max)
        defer { before.closeConnection(); after.closeConnection(); unconfirmed.closeConnection() }
        // Connect all three; `after` confirms on its second move.
        var ok = before.sendMouseMoveNormalized(nx: 0, ny: 0)
        ok = after.sendMouseMoveNormalized(nx: 0, ny: 0) && after.sendMouseMoveNormalized(nx: 0, ny: 0) && ok
        ok = unconfirmed.sendMouseMoveNormalized(nx: 0, ny: 0) && ok
        let afterPeeks = after.peeks

        let rounds = 40, block = 250, warm = 4
        var tBefore: [UInt64] = [], tAfter: [UInt64] = [], tUnconfirmed: [UInt64] = []
        tBefore.reserveCapacity(rounds * block); tAfter.reserveCapacity(rounds * block); tUnconfirmed.reserveCapacity(rounds * block)
        for r in 0..<(rounds + warm) {
            let keep = r >= warm
            // Rotate the order so no form always runs first.
            for k in 0..<3 {
                switch (r + k) % 3 {
                case 0:
                    for i in 0..<block {
                        let t0 = DispatchTime.now().uptimeNanoseconds
                        ok = before.sendMouseMoveNormalized(nx: UInt16(i), ny: 1) && ok
                        if keep { tBefore.append(DispatchTime.now().uptimeNanoseconds - t0) }
                    }
                case 1:
                    for i in 0..<block {
                        let t0 = DispatchTime.now().uptimeNanoseconds
                        ok = after.sendMouseMoveNormalized(nx: UInt16(i), ny: 2) && ok
                        if keep { tAfter.append(DispatchTime.now().uptimeNanoseconds - t0) }
                    }
                default:
                    for i in 0..<block {
                        let t0 = DispatchTime.now().uptimeNanoseconds
                        ok = unconfirmed.sendMouseMoveNormalized(nx: UInt16(i), ny: 3) && ok
                        if keep { tUnconfirmed.append(DispatchTime.now().uptimeNanoseconds - t0) }
                    }
                }
            }
        }
        func pct(_ v: [UInt64], _ p: Double) -> Double {
            let s = v.sorted()
            return Double(s[min(s.count - 1, Int(Double(s.count) * p))]) / 1000
        }
        let n = tBefore.count
        let b50 = pct(tBefore, 0.5), a50 = pct(tAfter, 0.5), u50 = pct(tUnconfirmed, 0.5)
        print(String(format: "BENCH relay move: n=%ld per form, us per call", n))
        print(String(format: "BENCH relay move: before      p50=%.2f p95=%.2f p99=%.2f us", b50, pct(tBefore, 0.95), pct(tBefore, 0.99)))
        print(String(format: "BENCH relay move: after       p50=%.2f p95=%.2f p99=%.2f us", a50, pct(tAfter, 0.95), pct(tAfter, 0.99)))
        print(String(format: "BENCH relay move: unconfirmed p50=%.2f p95=%.2f p99=%.2f us", u50, pct(tUnconfirmed, 0.95), pct(tUnconfirmed, 0.99)))
        print(String(format: "BENCH relay move: after-before p50=%+.2f us, unconfirmed-before p50=%+.2f us; peeks after confirm=%llu",
                     a50 - b50, u50 - b50, after.peeks - afterPeeks))
        expect(ok && tAfter.count == n && tUnconfirmed.count == n, "relay bench: every timed move sent")
        expect(after.peeks == afterPeeks && afterPeeks == 1 && unconfirmed.peeks == UInt64(n + warm * block),
               "relay bench: steady state makes no peek (after: \(after.peeks - afterPeeks) during \(n + warm * block) moves); unconfirmed peeks every move (\(unconfirmed.peeks))")
        expect(a50 - b50 < 5, String(format: "relay bench: steady-state move costs no more than before (p50 %+.2f us, bound 5 us)", a50 - b50))
        return 0
    }

    static func freeLoopbackPort() -> UInt16? {
        let s = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard s >= 0 else { return nil }
        defer { Darwin.close(s) }
        var addr = loopbackAddress(port: 0)
        let rc = withUnsafePointer(to: &addr) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.bind(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
        }
        guard rc == 0 else { return nil }
        var len = socklen_t(MemoryLayout<sockaddr_in>.size)
        let got = withUnsafeMutablePointer(to: &addr) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) { getsockname(s, $0, &len) }
        }
        guard got == 0 else { return nil }
        return UInt16(bigEndian: addr.sin_port)
    }

    static func loopbackAddress(port: UInt16) -> sockaddr_in {
        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = port.bigEndian
        _ = "127.0.0.1".withCString { inet_pton(AF_INET, $0, &addr.sin_addr) }
        return addr
    }
}

/// A viewer-side MRC1 connection for the self-test.
final class MRC1Client {
    private var fd: Int32
    /// r9: the host closed the connection (a read saw EOF).
    private(set) var sawEOF = false
    /// r3: that close was a reset (RST), not a FIN.
    private(set) var sawReset = false

    /// `receiveBuffer` (r9): a small SO_RCVBUF, set before connecting, so a
    /// test viewer that stops reading holds the host's sends back.
    init?(port: UInt16, on ip: String = ListenConfig.loopbackIP, receiveBuffer: Int32? = nil) {
        let s = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard s >= 0 else { return nil }
        var noSigPipe: Int32 = 1
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, socklen_t(MemoryLayout<Int32>.size))
        if var size = receiveBuffer {
            setsockopt(s, SOL_SOCKET, SO_RCVBUF, &size, socklen_t(MemoryLayout<Int32>.size))
        }
        var addr = ControlServiceSelfTest.loopbackAddress(port: port)
        _ = inet_pton(AF_INET, ip, &addr.sin_addr)
        let rc = withUnsafePointer(to: &addr) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
        }
        guard rc == 0 else { Darwin.close(s); return nil }
        fd = s
    }

    func send(type: UInt8, payload: [UInt8]) -> Bool {
        let n = UInt16(payload.count)
        let bytes: [UInt8] = [0x4d, 0x52, 0x43, 0x31, 1, type, UInt8(n >> 8), UInt8(n & 0xff)] + payload
        let sent = bytes.withUnsafeBytes { Darwin.send(fd, $0.baseAddress!, bytes.count, 0) }
        return sent == bytes.count
    }

    func close() {
        if fd >= 0 { Darwin.close(fd); fd = -1 }
    }

    /// r10: the host closed or reset this connection, seen without reading:
    /// the TCP state has left ESTABLISHED (TSI_S_ESTABLISHED = 4).
    func hostClosed() -> Bool {
        guard fd >= 0 else { return true }
        var info = tcp_connection_info()
        var len = socklen_t(MemoryLayout<tcp_connection_info>.size)
        guard getsockopt(fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &len) == 0 else { return true }
        return info.tcpi_state != 4
    }

    /// Bytes as they are (a PROXY header ahead of the MRC1 stream).
    func sendRaw(_ bytes: [UInt8]) -> Bool {
        let sent = bytes.withUnsafeBytes { Darwin.send(fd, $0.baseAddress!, bytes.count, 0) }
        return sent == bytes.count
    }

    /// r11: the bytes the host sent, up to 64 KiB, after waiting up to
    /// `timeout` s: 0 when none came, -1 once the host closed.
    func readAny(timeout: Double) -> Int {
        var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
        guard Darwin.poll(&pfd, 1, Int32(timeout * 1000)) > 0 else { return 0 }
        var buf = [UInt8](repeating: 0, count: 65536)
        let n = buf.withUnsafeMutableBytes { Darwin.recv(fd, $0.baseAddress!, 65536, 0) }
        if n == 0 || (n < 0 && errno == ECONNRESET) { sawEOF = true; return -1 }
        return max(0, n)
    }

    /// Next MRC1 packet from the host, or nil after `timeout` seconds.
    func receive(timeout: Double) -> (type: UInt8, payload: [UInt8])? {
        guard let header = recvExact(8, timeout: timeout), header[0] == 0x4d, header[3] == 0x31 else { return nil }
        let len = Int(UInt16(header[6]) << 8 | UInt16(header[7]))
        guard let payload = recvExact(len, timeout: 2) else { return nil }
        return (header[5], payload)
    }

    private func recvExact(_ count: Int, timeout: Double) -> [UInt8]? {
        if count == 0 { return [] }
        var out = [UInt8](repeating: 0, count: count)
        var off = 0
        let deadline = Date().addingTimeInterval(timeout)
        while off < count {
            let left = Int32(max(0, deadline.timeIntervalSinceNow) * 1000)
            var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
            guard Darwin.poll(&pfd, 1, left) > 0 else { return nil }
            let n = out.withUnsafeMutableBytes { Darwin.recv(fd, $0.baseAddress!.advanced(by: off), count - off, 0) }
            // r10: a reset (the host's SO_LINGER 0 close) is a close too.
            if n == 0 || (n < 0 && errno == ECONNRESET) { sawEOF = true }
            if n < 0 && errno == ECONNRESET { sawReset = true }
            if n <= 0 { return nil }
            off += n
        }
        return out
    }

    deinit { close() }
}

/// Pasteboard stand-in: counts change-count and content reads.
final class FakeClipboard: ClipboardBackend, @unchecked Sendable {
    struct Counts { var changeCountReads = 0; var textReads = 0 }
    private let lock = NSLock()
    private var count = 1
    private var text: String?
    private var c = Counts()
    private var written: [String] = []

    init(text: String?) { self.text = text }

    /// r13: called inside a gated write, before its check (like a write
    /// queued on the main thread that runs later); "text" or "files".
    var landHook: (@Sendable (String) -> Void)?

    func writeText(_ value: String, when live: () -> Bool) -> Int? {
        landHook?("text")
        guard live() else { return nil }
        return writeText(value)
    }

    func writeFileURLs(_ value: [URL], when live: () -> Bool) -> Int? {
        landHook?("files")
        guard live() else { return nil }
        return writeFileURLs(value)
    }

    var counts: Counts { lock.lock(); defer { lock.unlock() }; return c }
    var writes: [String] { lock.lock(); defer { lock.unlock() }; return written }

    /// A copy made on the Mac itself.
    func localCopy(_ value: String) {
        lock.lock(); count += 1; text = value; copied = nil; lock.unlock()
    }

    func changeCount() -> Int {
        lock.lock(); defer { lock.unlock() }
        c.changeCountReads += 1
        return count
    }

    func readText() -> String? {
        lock.lock(); defer { lock.unlock() }
        c.textReads += 1
        return text
    }

    func writeText(_ value: String) -> Int? {
        lock.lock(); defer { lock.unlock() }
        written.append(value)
        count += 1
        text = value
        return count
    }

    private var urls: [URL] = []
    private var fileMark: Int?
    var fileURLs: [URL] { lock.lock(); defer { lock.unlock() }; return urls }

    /// Like NSPasteboard: file URLs also read back as a string.
    func writeFileURLs(_ value: [URL]) -> Int? {
        lock.lock(); defer { lock.unlock() }
        urls = value
        count += 1
        text = value.first?.path
        fileMark = count
        return count
    }

    func ownFileWriteChangeCount() -> Int? {
        lock.lock(); defer { lock.unlock() }
        return fileMark
    }

    private var copied: [URL]?

    /// A Finder copy on the Mac itself: file URLs plus the filename text.
    func localCopyFiles(_ value: [URL]) {
        lock.lock(); count += 1; copied = value; text = value.first?.lastPathComponent; lock.unlock()
    }

    func readFileURLs() -> [URL]? {
        lock.lock(); defer { lock.unlock() }
        return copied
    }
}

/// Text Input Sources stand-in: counts reads and selects; never touches TIS.
private final class FakeInputSource: InputSourceBackend, @unchecked Sendable {
    struct Counts { var current = 0; var selects = 0 }
    private let lock = NSLock()
    private var id: String?
    private var c = Counts()

    init(id: String?) { self.id = id }

    var counts: Counts { lock.lock(); defer { lock.unlock() }; return c }
    func set(_ value: String?) { lock.lock(); id = value; lock.unlock() }

    func currentID() -> String? {
        lock.lock(); defer { lock.unlock() }
        c.current += 1
        return id
    }

    /// The cache's notification refresh: not a per-key read, not counted.
    func currentIDOnMain() -> String? {
        lock.lock(); defer { lock.unlock() }
        return id
    }

    func select(id value: String) -> Bool {
        lock.lock(); defer { lock.unlock() }
        c.selects += 1
        id = value
        return true
    }
}

private final class HopBox: @unchecked Sendable {
    var afterCounts: UInt64 = 0
    var afterRead: UInt64 = 0
}

/// Stand-in for JerisLink Input Helper: MRI1 on a free loopback port, one
/// connection at a time (accept, serve until EOF, accept the next), exactly
/// like the real helper's run loop. Records what it receives; posts nothing.
private final class FakeInputHelper: @unchecked Sendable {
    struct Event: Equatable {
        let type: UInt8
        let payload: [UInt8]
    }

    let port: UInt16
    private let listenFD: Int32
    private let lock = NSLock()
    private var events: [Event] = []
    /// When each event was read (uptime ns), in the order of `events`.
    private var times: [UInt64] = []
    private var active = 0
    private var accepted = 0
    private var current: Int32 = -1
    private(set) var maxConcurrentConnections = 0
    private var stopping = false
    /// Signalled when the accept loop has closed the listening socket.
    private let loopDone = DispatchSemaphore(value: 0)

    private init(fd: Int32, port: UInt16) {
        listenFD = fd
        self.port = port
    }

    static func start(port: UInt16 = 0) -> FakeInputHelper? {
        let s = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard s >= 0 else { return nil }
        var yes: Int32 = 1
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, socklen_t(MemoryLayout<Int32>.size))
        var addr = ControlServiceSelfTest.loopbackAddress(port: port)
        let rc = withUnsafePointer(to: &addr) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.bind(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
        }
        guard rc == 0, Darwin.listen(s, 4) == 0 else { Darwin.close(s); return nil }
        var len = socklen_t(MemoryLayout<sockaddr_in>.size)
        _ = withUnsafeMutablePointer(to: &addr) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) { getsockname(s, $0, &len) }
        }
        let helper = FakeInputHelper(fd: s, port: UInt16(bigEndian: addr.sin_port))
        Thread.detachNewThread { helper.acceptLoop() }
        return helper
    }

    /// Only the accept loop closes the listening socket, after its last
    /// accept(). Closing it here while the loop could still call accept()
    /// let the next FakeInputHelper reuse the descriptor number, and the
    /// stopped helper's loop then took that helper's connections (events
    /// recorded on the wrong helper, depending on timing). stop() ends the
    /// served connection, wakes a blocked accept() and waits for the loop,
    /// so the port is free again when it returns.
    func stop() {
        lock.lock(); stopping = true; let c = current; lock.unlock()
        if c >= 0 { Darwin.shutdown(c, SHUT_RDWR) }
        let wake = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        if wake >= 0 {
            var addr = ControlServiceSelfTest.loopbackAddress(port: port)
            _ = withUnsafePointer(to: &addr) { p in
                p.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(wake, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
            }
            Darwin.close(wake)
        }
        _ = loopDone.wait(timeout: .now() + 3)
    }

    func received(_ event: Event) -> Bool {
        lock.lock(); defer { lock.unlock() }
        return events.contains(event)
    }

    func count(type: UInt8) -> Int {
        lock.lock(); defer { lock.unlock() }
        return events.filter { $0.type == type }.count
    }

    func firstIndex(of event: Event) -> Int? {
        lock.lock(); defer { lock.unlock() }
        return events.firstIndex(of: event)
    }

    func firstIndex(type: UInt8) -> Int? {
        lock.lock(); defer { lock.unlock() }
        return events.firstIndex { $0.type == type }
    }

    func snapshot() -> [Event] {
        lock.lock(); defer { lock.unlock() }
        return events
    }

    func eventCount() -> Int {
        lock.lock(); defer { lock.unlock() }
        return events.count
    }

    /// Event `i` and when the helper read it (uptime ns).
    func timedEvent(_ i: Int) -> (Event, UInt64)? {
        lock.lock(); defer { lock.unlock() }
        guard i >= 0, i < events.count else { return nil }
        return (events[i], times[i])
    }

    /// Connections accepted so far.
    var connections: Int {
        lock.lock(); defer { lock.unlock() }
        return accepted
    }

    /// Close the connection being served, as a helper restart would.
    func dropCurrentConnection() {
        lock.lock(); let c = current; lock.unlock()
        if c >= 0 { Darwin.shutdown(c, SHUT_RDWR) }
    }

    /// Wait until no client is being served (after the root-cause probe).
    func waitIdle() {
        for _ in 0..<250 {
            lock.lock(); let busy = active > 0; lock.unlock()
            if !busy { return }
            usleep(20_000)
        }
    }

    private func acceptLoop() {
        defer {
            Darwin.close(listenFD)
            loopDone.signal()
        }
        while true {
            lock.lock(); let stopped = stopping; lock.unlock()
            if stopped { return }
            let c = Darwin.accept(listenFD, nil, nil)
            if c < 0 { continue }
            lock.lock()
            if stopping {                    // stop()'s wake-up connection
                lock.unlock()
                Darwin.close(c)
                return
            }
            active += 1
            accepted += 1
            current = c
            maxConcurrentConnections = max(maxConcurrentConnections, active)
            lock.unlock()
            serve(c)
            lock.lock(); current = -1; lock.unlock()
            Darwin.close(c)
            lock.lock(); active -= 1; lock.unlock()
        }
    }

    private func serve(_ fd: Int32) {
        while let header = recvExact(fd, 8) {
            guard header[0] == 0x4d, header[1] == 0x52, header[2] == 0x49, header[3] == 0x31, header[4] == 1 else { return }
            let len = Int(UInt16(header[6]) << 8 | UInt16(header[7]))
            guard len <= 4096, let payload = recvExact(fd, len) else { return }
            if header[5] == 0x01 { // PING -> PONG
                let reply: [UInt8] = [0x4d, 0x52, 0x49, 0x31, 1, 0x02, header[6], header[7]] + payload
                _ = reply.withUnsafeBytes { Darwin.send(fd, $0.baseAddress!, reply.count, 0) }
                continue
            }
            let now = DispatchTime.now().uptimeNanoseconds
            lock.lock(); events.append(Event(type: header[5], payload: payload)); times.append(now); lock.unlock()
        }
    }

    private func recvExact(_ fd: Int32, _ count: Int) -> [UInt8]? {
        if count == 0 { return [] }
        var out = [UInt8](repeating: 0, count: count)
        var off = 0
        while off < count {
            let n = out.withUnsafeMutableBytes { Darwin.recv(fd, $0.baseAddress!.advanced(by: off), count - off, 0) }
            if n <= 0 { return nil }
            off += n
        }
        return out
    }
}

private final class FakeBox: @unchecked Sendable {
    var fake: FakeInputHelper?
}

private final class StartResult: @unchecked Sendable {
    var servers: [ControlServer] = []
    var error: Error?
}

/// The frontmost app the finder-paste self-test pretends to have.
private final class FrontBox: @unchecked Sendable {
    private let lock = NSLock()
    private var id: String?
    init(_ id: String?) { self.id = id }
    func set(_ value: String?) { lock.lock(); id = value; lock.unlock() }
    func get() -> String? { lock.lock(); defer { lock.unlock() }; return id }
}
