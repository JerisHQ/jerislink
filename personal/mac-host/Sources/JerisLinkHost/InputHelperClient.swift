import Foundation
import Darwin

/// Connection to JerisLink Input Helper (MRI1 on 127.0.0.1:38410).
///
/// The helper serves one connection at a time: it handles a client until that
/// client disconnects, then accepts the next. A process must therefore use a
/// single InputHelperClient for every ControlServer it runs (see
/// `ControlService`); a second connection would sit in the helper's backlog and
/// its events would never be posted. All calls are serialised by `lock`, and
/// socket timeouts keep a busy or wedged helper from blocking a caller forever.
///
/// Helper EOF is detected off the event path: a dispatch read source watches
/// the MRI1 socket. The helper never sends unsolicited data, so the socket only
/// turns readable outside `ping()` when the helper closed it (or sent junk).
/// The source then closes the socket under `lock`, and the next send
/// reconnects and re-announces live sessions. Sending an event costs one
/// send(), nothing else. `ping()` holds `lock` for its whole round trip, so the
/// source cannot steal its reply; if the source fires for a reply, it waits
/// for the lock, finds nothing to read and leaves the socket alone.
/// Residual risk: if the helper dies after the source last ran and before a
/// send, that one packet goes into the dead socket and is lost; the next send
/// fails and reconnects.
final class InputHelperClient: @unchecked Sendable {
    static let defaultPort: UInt16 = 38410
    private static let ioTimeoutSeconds = 2

    private let host = "127.0.0.1"
    private let port: UInt16
    private let lock = NSLock()
    private var fd: Int32 = -1
    /// Viewer input sessions this host has started (SESSION_START delivered)
    /// and not yet ended. Re-announced on every new MRI1 connection, so a
    /// helper that restarted or dropped the socket learns the live sessions
    /// again before the next event.
    private var announcedSessions: [UInt32] = []
    /// EOF monitor for the current socket; nil while disconnected.
    private var monitor: DispatchSourceRead?
    private var monitorGeneration: UInt64 = 0
    private let monitorQueue = DispatchQueue(label: "jerislink.input-helper.eof")
    /// Times the EOF monitor ran (self-test: must not grow with events).
    private var monitorWakeups = 0
    /// Self-test hook: runs after a SESSION_START that did not reach the
    /// helper, before `sendSessionStart` returns. Nil in production.
    var afterFailedSessionStart: (() -> Void)?

    /// `--input-probe on` or `--input-capture on`: times every send and
    /// stamps input times for the video service (InputSignal). Nil by default.
    private let probe: InputSignal.Poster?
    /// Where the picture is in the frame that viewers point at.
    private let pictureArea: PictureAreaInUse?

    /// `port` nil: JERISLINK_INPUT_HELPER_PORT, else 38410.
    /// `pictureArea` nil: positions go to the helper as they come.
    init(port: UInt16? = nil, probe: InputSignal.Poster? = nil, pictureArea: PictureAreaInUse? = nil) {
        self.probe = probe
        self.pictureArea = pictureArea
        if let port {
            self.port = port
        } else if let raw = ProcessInfo.processInfo.environment["JERISLINK_INPUT_HELPER_PORT"],
                  let parsed = UInt16(raw), parsed > 0 {
            self.port = parsed
        } else {
            self.port = Self.defaultPort
        }
    }

    deinit { closeLocked() }

    func closeConnection() {
        lock.lock(); defer { lock.unlock() }
        closeLocked()
    }

    /// Send one packet, reconnecting once if the connection dropped.
    /// `signal`: a key, button or scroll (stamped for the probe; moves are not).
    private func deliver(_ bytes: [UInt8], signal: Bool = false) -> Bool {
        let startNs = probe != nil ? DispatchTime.now().uptimeNanoseconds : 0
        lock.lock()
        let ok = deliverLocked(bytes)
        // The send-end time is taken, and the stamp published, under this
        // lock: concurrent sends stamp in the order they reached the helper,
        // and the probe's minimum gap between stamps holds.
        let line = ok ? probe?.delivered(startNs: startNs, endNs: DispatchTime.now().uptimeNanoseconds, signal: signal) : nil
        lock.unlock()
        if let line { probe?.emit(line) }
        return ok
    }

    private func deliverLocked(_ bytes: [UInt8]) -> Bool {
        if sendAll(bytes) { return true }
        closeLocked()
        return sendAll(bytes)
    }

    private func closeLocked() {
        guard fd >= 0 else { return }
        Darwin.shutdown(fd, SHUT_RDWR)
        if let monitor {
            // The cancel handler closes the fd, after the source is done with it.
            monitor.cancel()
            self.monitor = nil
        } else {
            Darwin.close(fd)
        }
        fd = -1
    }

    private func startMonitorLocked(_ s: Int32) {
        monitorGeneration &+= 1
        let generation = monitorGeneration
        let source = DispatchSource.makeReadSource(fileDescriptor: s, queue: monitorQueue)
        source.setEventHandler { [weak self] in self?.monitorFired(fd: s, generation: generation) }
        source.setCancelHandler { Darwin.close(s) }
        monitor = source
        source.resume()
    }

    private func monitorFired(fd s: Int32, generation: UInt64) {
        lock.lock(); defer { lock.unlock() }
        guard fd == s, generation == monitorGeneration else { return }
        monitorWakeups += 1
        var buf = [UInt8](repeating: 0, count: 256)
        let n = buf.withUnsafeMutableBytes { Darwin.recv(s, $0.baseAddress!, $0.count, MSG_DONTWAIT) }
        if n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) { closeLocked() }
        // n > 0: unsolicited bytes; the helper sends none, drop them.
    }

    /// Self-test only.
    var isConnected: Bool {
        lock.lock(); defer { lock.unlock() }
        return fd >= 0
    }

    /// Self-test only: TCP_NODELAY on the current socket (nil when disconnected).
    var socketNoDelay: Bool? {
        lock.lock(); defer { lock.unlock() }
        guard fd >= 0 else { return nil }
        var value: Int32 = 0
        var len = socklen_t(MemoryLayout<Int32>.size)
        guard getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &value, &len) == 0 else { return nil }
        return value != 0
    }

    /// Self-test only.
    var eofMonitorWakeups: Int {
        lock.lock(); defer { lock.unlock() }
        return monitorWakeups
    }

    private func ensureConnected() -> Bool {
        if fd >= 0 { return true }
        let s = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard s >= 0 else { return false }
        var noSigPipe: Int32 = 1
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: Self.ioTimeoutSeconds, tv_usec: 0)
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        // One small send() per event: without TCP_NODELAY, Nagle holds an
        // event while the previous one is unacknowledged (delayed ACK).
        var noDelay: Int32 = 1
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &noDelay, socklen_t(MemoryLayout<Int32>.size))
        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = port.bigEndian
        _ = host.withCString { inet_pton(AF_INET, $0, &addr.sin_addr) }
        let rc = withUnsafePointer(to: &addr) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard rc == 0 else { Darwin.close(s); return false }
        fd = s
        startMonitorLocked(s)
        // A new MRI1 connection starts with an empty session set in the
        // helper: re-announce every live session before anything else.
        for id in announcedSessions {
            guard writeAll(packet(type: Self.sessionStartType, payload: Self.sessionIDBytes(id))) else { return false }
        }
        return true
    }

    private func packet(type: UInt8, payload: [UInt8]) -> [UInt8] {
        let n = UInt16(payload.count)
        return [0x4d,0x52,0x49,0x31,1,type,UInt8(n >> 8),UInt8(n & 0xff)] + payload
    }

    private func sendAll(_ bytes: [UInt8]) -> Bool {
        guard ensureConnected() else { return false }
        return writeAll(bytes)
    }

    /// Write on the current socket; closes it on failure.
    private func writeAll(_ bytes: [UInt8]) -> Bool {
        var off = 0
        while off < bytes.count {
            let n = bytes.withUnsafeBytes { raw in
                Darwin.send(fd, raw.baseAddress!.advanced(by: off), bytes.count - off, 0)
            }
            if n <= 0 { closeLocked(); return false }
            off += n
        }
        return true
    }

    private func recvExact(_ count: Int) -> [UInt8]? {
        var out = [UInt8](repeating: 0, count: count)
        var off = 0
        while off < count {
            let n = out.withUnsafeMutableBytes { raw in
                Darwin.recv(fd, raw.baseAddress!.advanced(by: off), count - off, 0)
            }
            if n <= 0 { closeLocked(); return nil }
            off += n
        }
        return out
    }

    func ping() -> Bool {
        lock.lock(); defer { lock.unlock() }
        let payload: [UInt8] = [0x12,0x34,0x56,0x78]
        guard sendAll(packet(type: 0x01, payload: payload)), let h = recvExact(8) else { return false }
        let len = Int(UInt16(h[6]) << 8 | UInt16(h[7]))
        guard h[0] == 0x4d, h[1] == 0x52, h[2] == 0x49, h[3] == 0x31, h[4] == 1, h[5] == 0x02,
              let p = recvExact(len) else { return false }
        return p == payload
    }

    /// MRI1 SESSION_START (0x50) and SESSION_END (0x51), payload: a 4-byte
    /// big-endian session id. Sent once per viewer input session by
    /// `ControlServer`, never per event. The helper keeps a set of live ids,
    /// checks post-event access on a new START and ignores an END for an id it
    /// does not know (a session from before a helper restart).
    static let sessionStartType: UInt8 = 0x50
    static let sessionEndType: UInt8 = 0x51

    static func sessionIDBytes(_ id: UInt32) -> [UInt8] {
        [UInt8(id >> 24), UInt8((id >> 16) & 0xff), UInt8((id >> 8) & 0xff), UInt8(id & 0xff)]
    }

    /// True when START reached the helper; only then is the session announced
    /// again after a reconnect.
    func sendSessionStart(id: UInt32) -> Bool {
        lock.lock(); defer { lock.unlock() }
        guard deliverLocked(packet(type: Self.sessionStartType, payload: Self.sessionIDBytes(id))) else {
            afterFailedSessionStart?()
            return false
        }
        if !announcedSessions.contains(id) { announcedSessions.append(id) }
        return true
    }

    func sendSessionEnd(id: UInt32) -> Bool {
        lock.lock(); defer { lock.unlock() }
        announcedSessions.removeAll { $0 == id }
        return deliverLocked(packet(type: Self.sessionEndType, payload: Self.sessionIDBytes(id)))
    }

    func sendKey(cgCode: UInt16, down: Bool) -> Bool {
        let payload: [UInt8] = [down ? 1 : 0, UInt8(cgCode >> 8), UInt8(cgCode & 0xff)]
        let bytes = packet(type: 0x10, payload: payload)
        return deliver(bytes, signal: true)
    }


    private func int16Bytes(_ v: Int16) -> [UInt8] {
        let u = UInt16(bitPattern: v)
        return [UInt8(u >> 8), UInt8(u & 0xff)]
    }

    private func uint16Bytes(_ v: UInt16) -> [UInt8] {
        [UInt8(v >> 8), UInt8(v & 0xff)]
    }

    func sendMouseMove(dx: Int16, dy: Int16) -> Bool {
        let bytes = packet(type: 0x20, payload: int16Bytes(dx) + int16Bytes(dy))
        return deliver(bytes)
    }

    func sendMouseMoveAbsolute(x: UInt16, y: UInt16) -> Bool {
        let bytes = packet(type: 0x23, payload: uint16Bytes(x) + uint16Bytes(y))
        return deliver(bytes)
    }

    /// `nx`, `ny`: over the whole encoded frame, as the viewer sent them, or
    /// `converted`: over the display already (a move from the relay).
    func sendMouseMoveNormalized(nx: UInt16, ny: UInt16, converted: Bool = false) -> Bool {
        let sent = NormalizedPoint(nx: nx, ny: ny)
        let at = converted ? sent : onDisplay(sent)
        let bytes = packet(type: 0x24, payload: uint16Bytes(at.nx) + uint16Bytes(at.ny))
        return deliver(bytes)
    }

    /// MRI1 POINTER_AT (0x26), payload nx, ny (big-endian, 0...65535, the
    /// 0x24 scale): the position the next message (a button or a scroll) was
    /// made at. It goes in the same send() as that message, so nothing (a
    /// move from the loopback relay) can come between them; the helper posts
    /// the button or scroll there instead of at the cursor. A helper without
    /// it ignores the type and posts at the cursor, as before.
    static let pointerAtType: UInt8 = 0x26

    /// A position in the 0x24 scale.
    struct NormalizedPoint: Equatable {
        let nx: UInt16
        let ny: UInt16
    }

    /// The helper spreads positions over the display, the viewer over the
    /// frame: they differ when the picture has a border (PictureArea). Every
    /// position from a viewer's own connection goes through here once, right
    /// before it is sent. A move over UDP does so in the host that got it.
    private func onDisplay(_ at: NormalizedPoint) -> NormalizedPoint {
        pictureArea?.latest()?.onDisplay(at) ?? at
    }

    /// `packet(type:payload:)`, behind a POINTER_AT when `at` is set, in
    /// one buffer (one deliver(), one send()).
    private func positioned(_ at: NormalizedPoint?, type: UInt8, payload: [UInt8]) -> [UInt8] {
        guard let at = at.map(onDisplay) else { return packet(type: type, payload: payload) }
        var bytes = packet(type: Self.pointerAtType, payload: uint16Bytes(at.nx) + uint16Bytes(at.ny))
        bytes += packet(type: type, payload: payload)
        return bytes
    }

    func sendMouseButton(button: UInt8, down: Bool, at: NormalizedPoint? = nil) -> Bool {
        deliver(positioned(at, type: 0x21, payload: [button, down ? 1 : 0]), signal: true)
    }

    func sendMouseButtonExtended(button: UInt8, down: Bool, clickCount: UInt8, at: NormalizedPoint? = nil) -> Bool {
        deliver(positioned(at, type: 0x25, payload: [button, down ? 1 : 0, max(1, clickCount)]), signal: true)
    }

    func sendScroll(dx: Int16, dy: Int16, at: NormalizedPoint? = nil) -> Bool {
        deliver(positioned(at, type: 0x22, payload: int16Bytes(dx) + int16Bytes(dy)), signal: true)
    }

    /// FORCE_QUIT_OPEN, empty payload: the helper opens the Force Quit
    /// Applications window. A helper without it ignores the type.
    static let forceQuitOpenType: UInt8 = 0x60

    func sendForceQuitOpen() -> Bool {
        deliver(packet(type: Self.forceQuitOpenType, payload: []))
    }
}
