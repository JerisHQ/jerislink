import Darwin
import Foundation
import Security

/// The session link (PR-C): the control service tells the video service
/// which viewer the UDP paths serve, and with which key.
///
/// The control service is the only process that sees AUTH, so it owns the
/// session (SessionBroker). The video service sends video and audio, and
/// takes MRM1 input, only for the session announced here (design §5): the
/// peer IP of the authenticated control connection and, in password mode,
/// K_s for the UDP tags. Nothing announced, or the link down: nothing is
/// sent and no input is taken.
///
/// Transport: a unix stream socket in the same 0700 per-user folder as the
/// send socket, mode 0600. The server checks every peer's uid and its code
/// signature (by audit token) against this executable's own designated
/// requirement, so only another JerisLinkHost of this build can read K_s.
///
/// Wire: a session or none frame per change and one on connect, a picture
/// frame when a capture's area comes into use or ends, and the last one again
/// on connect:
///
///     "JLS1" type(1) len(2, BE) body
///     type 1 session: gen(8) boot(8) ipLen(1) ip(ASCII) hasKey(1) [key(32)]
///     type 0 none:    gen(8) boot(8)
///     type 2 picture: ipLen(1) ip(ASCII) [width(2) height(2) borderX(2) borderY(2)]
///
/// r4: boot is the control service's random start number
/// (UDPPeerSession.boot), so a session after a restart never has the same
/// identity as one before it.
///
/// Session and none go from the control service to the video service, picture
/// goes the other way: where the running capture puts the display in the
/// encoded frame (PictureArea), so the control service can place the pointer;
/// without the numbers: no capture. The address is the one the video service
/// listens on, and only the control service on the same one takes it. The
/// area holds as long as the connection does, so nothing has to be cleaned up
/// after a video service that crashed. A video service from before this frame
/// sends none (positions go on as they came), and a control service from
/// before it does not read them.
enum SessionLinkWire {
    static let magic: [UInt8] = Array("JLS1".utf8)
    static let typeNone: UInt8 = 0
    static let typeSession: UInt8 = 1
    static let typePicture: UInt8 = 2
    static let maxBody = 8 + 8 + 1 + 15 + 1 + ConnAuth.keyBytes

    static var socketPath: String {
        if let path = ProcessInfo.processInfo.environment["JERISLINK_SESSION_SOCKET"], !path.isEmpty { return path }
        return SendWire.socketDirectory + "/session.sock"
    }

    static func encode(_ s: UDPPeerSession?, generation: UInt64, boot: UInt64? = nil) -> [UInt8] {
        var body = be64(generation) + be64(boot ?? s?.boot ?? 0)
        let type: UInt8
        if let s, s.peerIP.utf8.count <= 15 {
            type = typeSession
            body.append(UInt8(s.peerIP.utf8.count))
            body.append(contentsOf: Array(s.peerIP.utf8))
            if let key = s.sessionKey, key.count == ConnAuth.keyBytes {
                body.append(1)
                body.append(contentsOf: key)
            } else {
                body.append(0)
            }
        } else {
            type = typeNone
        }
        return magic + [type, UInt8(body.count >> 8), UInt8(body.count & 0xff)] + body
    }

    /// One frame: its generation, the session (nil: none) and the control
    /// service's boot number.
    struct Frame: Equatable {
        var generation: UInt64
        var session: UDPPeerSession?
        var boot: UInt64 = 0
    }

    /// nil: malformed (the client drops the link). r2: a "none" frame keeps
    /// its generation too, so an old one is refused like any other.
    static func decode(type: UInt8, body all: [UInt8]) -> Frame? {
        guard all.count >= 16 else { return nil }
        let gen = all[0..<8].reduce(UInt64(0)) { $0 << 8 | UInt64($1) }
        let boot = all[8..<16].reduce(UInt64(0)) { $0 << 8 | UInt64($1) }
        let body = Array(all[16...])
        switch type {
        case typeNone:
            return body.isEmpty ? Frame(generation: gen, session: nil, boot: boot) : nil
        case typeSession:
            guard body.count >= 2 else { return nil }
            let ipLen = Int(body[0])
            guard ipLen >= 7, ipLen <= 15, body.count >= 1 + ipLen + 1 else { return nil }
            guard let ip = String(bytes: body[1..<(1 + ipLen)], encoding: .ascii), ListenConfig.isIPv4(ip) else { return nil }
            let hasKey = body[1 + ipLen]
            let rest = body.count - (2 + ipLen)
            switch (hasKey, rest) {
            case (0, 0):
                return Frame(generation: gen, session: UDPPeerSession(generation: gen, peerIP: ip, sessionKey: nil, boot: boot), boot: boot)
            case (1, ConnAuth.keyBytes):
                return Frame(generation: gen, session: UDPPeerSession(generation: gen, peerIP: ip, sessionKey: Array(body[(2 + ipLen)...]),
                                                                      boot: boot), boot: boot)
            default: return nil
            }
        default:
            return nil
        }
    }

    /// `area` nil: no capture. nil when the address or a size does not fit.
    static func encodePicture(_ area: PictureArea?, bindIP: String) -> [UInt8]? {
        guard ListenConfig.isIPv4(bindIP), bindIP.utf8.count <= 15 else { return nil }
        var body = [UInt8(bindIP.utf8.count)] + Array(bindIP.utf8)
        if let area {
            for n in [area.width, area.height, area.borderX, area.borderY] {
                guard let n = UInt16(exactly: n) else { return nil }
                body += [UInt8(n >> 8), UInt8(n & 0xff)]
            }
        }
        return magic + [typePicture, 0, UInt8(body.count)] + body
    }

    /// nil: malformed (the server drops the link).
    static func decodePicture(_ body: [UInt8]) -> (bindIP: String, area: PictureArea?)? {
        guard let ipLen = body.first.map(Int.init), ipLen >= 7, ipLen <= 15, body.count >= 1 + ipLen,
              let ip = String(bytes: body[1..<(1 + ipLen)], encoding: .ascii), ListenConfig.isIPv4(ip) else { return nil }
        let rest = Array(body[(1 + ipLen)...])
        if rest.isEmpty { return (ip, nil) }
        guard rest.count == 8 else { return nil }
        let n = (0..<4).map { Int(rest[2 * $0]) << 8 | Int(rest[2 * $0 + 1]) }
        guard let area = PictureArea(width: n[0], height: n[1], borderX: n[2], borderY: n[3]) else { return nil }
        return (ip, area)
    }

    private static func be64(_ v: UInt64) -> [UInt8] { (0..<8).map { UInt8(truncatingIfNeeded: v >> (56 - 8 * $0)) } }
}

/// Which viewer the UDP paths serve, kept by the control service (design
/// §5, §5.2).
///
/// - Password mode: the latest control-channel (chan 1) AUTH. r12 (Morris's
///   decision after Pepper's r11 review: "old connections are void, every
///   login is new, nothing resumes"): a control AUTH with the right password
///   takes over at once by moving the session epoch on. Every connection
///   admitted before (any channel, any address, the same viewer's own
///   ones too) is void from that moment: each side effect checks the epoch
///   when it runs (`live`) and gives up when it moved. The old sockets are
///   closed in the background (`closeQueue`), so the new AUTH_OK never
///   waits for them.
/// - r14 (Pepper's r13 review, item 4): takeover is never automatic. A
///   viewer's own reconnect (control AUTH flagged "auto", see
///   `ConnAuth.Response`) never takes over while another control
///   connection is open (`autoRefused`); it gets REPLACED and its viewer
///   stops. Only a manual connect (no flag) takes over. The broker keeps no
///   list of replaced ids: it only looks at what is open now.
/// - Transition mode: the newest open connection the whitelist admitted,
///   untagged (0.3 behaviour). Nothing is closed: one viewer opens several
///   connections (control, clipboard, file, ping).
final class SessionBroker: @unchecked Sendable {
    struct Entry {
        var token: UInt64
        var peerIP: String
        var channel: ConnAuth.Channel?
        var sessionKey: [UInt8]?
        /// r4: the AUTH_RESULT session_id of this connection (password mode).
        var authSession: [UInt8]?
        /// r12: the epoch this connection was admitted in.
        var epoch: UInt64
        var close: @Sendable () -> Void
    }

    let passwordMode: Bool
    /// r4 (Pepper's r3 review, item 3): picked once per start, never 0, so
    /// (boot, generation) names one session even across restarts.
    let boot: UInt64
    private let lock = NSLock()
    /// Held from a change through its listeners (taken before `lock`).
    private let orderLock = NSLock()
    private var entries: [Entry] = []
    private var nextToken: UInt64 = 0
    private var generation: UInt64 = 0
    private var announced: UDPPeerSession?
    private var listeners: [@Sendable (UDPPeerSession?, UInt64) -> Void] = []
    private let log: (String) -> Void
    private var replacedCount: UInt64 = 0
    private var resumeRefusedCount: UInt64 = 0
    /// r12: moves on with every password-mode control takeover.
    private var epoch: UInt64 = 0
    /// r12: the session id of the newest control takeover, kept after its
    /// connection closes. A clipboard, file or ping AUTH must name it.
    private var currentID: [UInt8]?
    /// r12: closes the connections a takeover voided, off the AUTH path.
    private let closeQueue = DispatchQueue(label: "JerisLink.SessionBroker.close")
    /// Connections closed by a newer AUTH.
    var replaced: UInt64 { lock.lock(); defer { lock.unlock() }; return replacedCount }
    /// r4: reconnects refused because another viewer holds the session.
    /// r14: an auto control reconnect while a control connection was open,
    /// or a channel AUTH not naming the newest control session.
    var resumesRefused: UInt64 { lock.lock(); defer { lock.unlock() }; return resumeRefusedCount }

    init(passwordMode: Bool, boot: UInt64? = nil, log: @escaping (String) -> Void = { print($0); fflush(stdout) }) {
        self.passwordMode = passwordMode
        self.boot = boot ?? Self.randomBoot()
        self.log = log
    }

    static func randomBoot() -> UInt64 {
        let v = ConnAuth.random(8).reduce(UInt64(0)) { $0 << 8 | UInt64($1) }
        return v == 0 ? 1 : v
    }

    /// The session and its generation as of now.
    var current: (UDPPeerSession?, UInt64) {
        lock.lock(); defer { lock.unlock() }
        return (announced, generation)
    }

    /// The viewer the UDP paths serve now (the relay's blacklist check).
    var activePeerIP: String? { current.0?.peerIP }

    /// Called with every change (and its generation), outside `lock` and
    /// in generation order (under `orderLock`): a listener must not call
    /// `begin` or `end`.
    func onChange(_ handler: @escaping @Sendable (UDPPeerSession?, UInt64) -> Void) {
        lock.lock(); listeners.append(handler); lock.unlock()
    }

    /// r14 (Pepper's r13 review, item 4; replaces the r12/r13 replaced-id
    /// list): a control AUTH flagged "auto" (the viewer reconnecting on its
    /// own) is refused while any control connection is open, whoever holds
    /// it: it never takes over. A manual connect (no flag) always takes
    /// over. Stateless: only what is open now counts, nothing is
    /// remembered, so nothing expires.
    func autoRefused(auto: Bool) -> Bool {
        guard passwordMode, auto else { return false }
        lock.lock(); defer { lock.unlock() }
        return controlOpenLocked()
    }

    private func controlOpenLocked() -> Bool { entries.contains { $0.channel == .control } }

    /// r9: a clipboard, file or ping AUTH (password mode) is let in only
    /// when it names the newest control session. r12: no older one.
    func channelAdmitted(_ resume: [UInt8]?) -> Bool {
        guard passwordMode else { return true }
        guard let resume else { return false }
        lock.lock(); defer { lock.unlock() }
        return resume == currentID
    }

    /// One admitted connection with no AUTH ids (transition mode, and the
    /// broker self-test). Password mode: only the control channel, with its
    /// K_s, becomes the session. Returns the token for `end`.
    func begin(peerIP: String, channel: ConnAuth.Channel?, sessionKey: [UInt8]?,
               close: @escaping @Sendable () -> Void) -> UInt64 {
        take(peerIP: peerIP, channel: channel, sessionKey: sessionKey, authSession: nil, resume: nil,
             auto: false, checkIDs: false, close: close)!
    }

    /// `begin` with the AUTH session_id and, for another channel, the
    /// control session it names. A password-mode control AUTH takes over
    /// here, before its AUTH_OK goes out, unless it is `auto` and a control
    /// connection is open (r14, `autoRefused`). nil: refused, nothing
    /// changed and nothing closed. Other channels: `channelAdmitted`. Both
    /// checked under the lock, so no AUTH can come in between.
    func admit(peerIP: String, channel: ConnAuth.Channel?, sessionKey: [UInt8]?, authSession: [UInt8]?,
               resume: [UInt8]?, auto: Bool = false, close: @escaping @Sendable () -> Void) -> UInt64? {
        take(peerIP: peerIP, channel: channel, sessionKey: sessionKey, authSession: authSession, resume: resume,
             auto: auto, checkIDs: true, close: close)
    }

    /// r12: the connection is still in the epoch it was admitted in. Checked
    /// right before each side effect (pasteboard write, file step, reply).
    func live(_ token: UInt64) -> Bool {
        lock.lock(); defer { lock.unlock() }
        return entries.contains { $0.token == token && $0.epoch == epoch }
    }

    private func take(peerIP: String, channel: ConnAuth.Channel?, sessionKey: [UInt8]?, authSession: [UInt8]?,
                      resume: [UInt8]?, auto: Bool, checkIDs: Bool, close: @escaping @Sendable () -> Void) -> UInt64? {
        var voided: [Entry] = []
        // r2 (Pepper's PR-C review, item 1): the change and its listeners
        // run under `orderLock`, so two changes never reach the listeners
        // (and the session link's serial send queue) in the other order.
        orderLock.lock()
        lock.lock()
        if passwordMode && checkIDs {
            let refused = channel == .control ? auto && controlOpenLocked() : resume != currentID || resume == nil
            if refused {
                resumeRefusedCount &+= 1
                lock.unlock()
                orderLock.unlock()
                return nil
            }
        }
        nextToken &+= 1
        let token = nextToken
        var entry = Entry(token: token, peerIP: peerIP, channel: channel, sessionKey: sessionKey,
                          authSession: authSession, epoch: epoch, close: close)
        if passwordMode && channel == .control {
            // §5.2: one viewer at a time; the newest AUTH wins. r12: one
            // step, under the lock: the epoch moves on and everything
            // admitted before is void, whoever and wherever it came from.
            epoch &+= 1
            entry.epoch = epoch
            if checkIDs, let authSession {
                currentID = authSession
            }
            voided = entries
            entries.removeAll()
        }
        entries.append(entry)
        replacedCount &+= UInt64(voided.count)
        let change = recomputeLocked()
        lock.unlock()
        publish(change)
        orderLock.unlock()
        // r12 (Pepper's r11 review, item 1): the old sockets are closed in
        // the background. They are void already (`live`), so the new
        // viewer's AUTH_OK does not wait for an old connection stuck in a
        // file step or a pasteboard write.
        if !voided.isEmpty {
            let toClose = voided
            closeQueue.async { [self] in
                for e in toClose {
                    log("auth.replaced old_peer=\(e.peerIP) chan=\(e.channel?.name ?? "open") new_peer=\(peerIP); old connection closed")
                    e.close()
                }
            }
        }
        return token
    }

    /// r12 (self-test): returns once the closes queued so far have run.
    func flushClosesForTest() { closeQueue.sync {} }

    /// r9: the AUTH_OK of an admitted control AUTH did not go out. Its
    /// connection ends and its id stops counting: no channel comes in on it.
    func abandon(_ token: UInt64) {
        orderLock.lock()
        lock.lock()
        if let e = entries.first(where: { $0.token == token }), let id = e.authSession, id == currentID {
            currentID = nil
        }
        entries.removeAll { $0.token == token }
        let change = recomputeLocked()
        lock.unlock()
        publish(change)
        orderLock.unlock()
    }

    func end(_ token: UInt64) {
        orderLock.lock()
        lock.lock()
        entries.removeAll { $0.token == token }
        let change = recomputeLocked()
        lock.unlock()
        publish(change)
        orderLock.unlock()
    }

    /// The announced session from `entries`. Caller holds `lock`.
    private func recomputeLocked() -> (UDPPeerSession?, UInt64, [@Sendable (UDPPeerSession?, UInt64) -> Void])? {
        let source: Entry?
        if passwordMode {
            source = entries.last { $0.channel == .control && $0.sessionKey != nil }
        } else {
            source = entries.last
        }
        let wanted = source.map { (ip: $0.peerIP, key: $0.sessionKey) }
        let same = wanted?.ip == announced?.peerIP && wanted?.key == announced?.sessionKey && (wanted == nil) == (announced == nil)
        if same { return nil }
        generation &+= 1
        announced = wanted.map { UDPPeerSession(generation: generation, peerIP: $0.ip, sessionKey: $0.key, boot: boot) }
        return (announced, generation, listeners)
    }

    private func publish(_ change: (UDPPeerSession?, UInt64, [@Sendable (UDPPeerSession?, UInt64) -> Void])?) {
        guard let (session, gen, run) = change else { return }
        log("session.link gen=\(gen) \(session.map { "peer=\($0.peerIP) udp=\($0.tagged ? "tagged" : "untagged")" } ?? "none")")
        run.forEach { $0(session, gen) }
    }
}

/// The control service's end of the session link.
final class SessionLinkServer: @unchecked Sendable {
    typealias PeerCheck = @Sendable (Int32) -> Bool

    let path: String
    private let broker: SessionBroker
    private let peerCheck: PeerCheck
    private let lock = NSLock()
    private var listenFD: Int32 = -1
    /// One connected video service. Used in `sendQueue`, which also reads.
    private final class Client {
        let source: DispatchSourceRead
        /// Counts the connections: a later one has a higher number.
        let number: UInt64
        var unread: [UInt8] = []
        init(_ source: DispatchSourceRead, number: UInt64) { self.source = source; self.number = number }
    }
    private var clients: [Int32: Client] = [:]
    private var connections: UInt64 = 0
    /// Serializes frames so every client sees the changes in order.
    private let sendQueue = DispatchQueue(label: "JerisLink.SessionLink.send")
    private(set) var refusedPeers: UInt64 = 0
    /// The address this control service listens on, and where the picture area
    /// its video service announces goes.
    private let bindIP: String?
    private let pictureArea: PictureAreaInUse?
    /// The connection the area in use came from.
    private var pictureFrom: Client?

    init(path: String = SessionLinkWire.socketPath, broker: SessionBroker,
         bindIP: String? = nil, pictureArea: PictureAreaInUse? = nil,
         peerCheck: @escaping PeerCheck = { SessionLinkServer.isSameProgram($0) }) {
        self.path = path
        self.broker = broker
        self.bindIP = bindIP
        self.pictureArea = pictureArea
        self.peerCheck = peerCheck
    }

    func start() throws {
        try SendSocketServer.prepareDirectory((path as NSString).deletingLastPathComponent)
        var st = stat()
        if lstat(path, &st) == 0 {
            guard (st.st_mode & S_IFMT) == S_IFSOCK else { throw Self.error("session socket path is not a socket") }
            unlink(path)
        }
        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { throw Self.error("session socket failed errno=\(errno)") }
        _ = fcntl(fd, F_SETFD, FD_CLOEXEC)
        guard var addr = SendWire.address(path) else { Darwin.close(fd); throw Self.error("session socket path too long") }
        let rc = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.bind(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) }
        }
        guard rc == 0, chmod(path, 0o600) == 0, Darwin.listen(fd, 4) == 0 else {
            let e = errno
            Darwin.close(fd)
            throw Self.error("session socket bind/listen failed errno=\(e)")
        }
        lock.lock(); listenFD = fd; lock.unlock()
        broker.onChange { [weak self] session, gen in self?.broadcast(session, gen) }
        let t = Thread { [self] in acceptLoop(fd) }
        t.name = "JerisLink.SessionLink"
        t.start()
        print("session.link_socket=listening")
    }

    func stop() {
        lock.lock()
        let fd = listenFD
        listenFD = -1
        let open = clients
        clients.removeAll()
        if pictureFrom != nil { pictureFrom = nil; pictureArea?.set(nil) }
        lock.unlock()
        for (c, client) in open { Darwin.shutdown(c, SHUT_RDWR); client.source.cancel() }
        if fd >= 0 { Darwin.shutdown(fd, SHUT_RDWR); Darwin.close(fd); unlink(path) }
    }

    private func acceptLoop(_ fd: Int32) {
        while true {
            // Every time: once stopped, the number of this descriptor can be another listener's.
            lock.lock(); let open = listenFD == fd; lock.unlock()
            if !open { return }
            let c = Darwin.accept(fd, nil, nil)
            if c < 0 {
                if errno != EINTR, errno != ECONNABORTED { usleep(100_000) }
                continue
            }
            _ = fcntl(c, F_SETFD, FD_CLOEXEC)
            SendWire.setTimeouts(c, seconds: 2)
            var uid: uid_t = 0
            var gid: gid_t = 0
            guard getpeereid(c, &uid, &gid) == 0, uid == getuid(), peerCheck(c) else {
                lock.lock(); refusedPeers &+= 1; lock.unlock()
                print("session.link peer=refused")
                Darwin.close(c)
                continue
            }
            // Registered and sent the current state in the send queue, so a
            // change made meanwhile is never sent before it.
            sendQueue.async { [self] in
                let source = DispatchSource.makeReadSource(fileDescriptor: c, queue: sendQueue)
                source.setEventHandler { [weak self] in self?.read(c) }
                // The descriptor stays open until the source is done with it.
                source.setCancelHandler { Darwin.close(c) }
                lock.lock()
                let running = listenFD == fd
                if running {
                    connections &+= 1
                    clients[c] = Client(source, number: connections)
                }
                lock.unlock()
                source.activate()
                guard running else { source.cancel(); return }
                let (session, gen) = broker.current
                if !SendWire.send(c, SessionLinkWire.encode(session, generation: gen, boot: broker.boot)) { drop(c) }
            }
        }
    }

    private func broadcast(_ session: UDPPeerSession?, _ gen: UInt64) {
        let frame = SessionLinkWire.encode(session, generation: gen, boot: broker.boot)
        sendQueue.async { [self] in
            lock.lock(); let open = clients.keys.sorted(); lock.unlock()
            for c in open where !SendWire.send(c, frame) { drop(c) }
        }
    }

    /// Ends a connection and withdraws the area that came over it.
    private func drop(_ c: Int32) {
        lock.lock()
        let client = clients.removeValue(forKey: c)
        if let client, client === pictureFrom { pictureFrom = nil; pictureArea?.set(nil) }
        lock.unlock()
        guard let client else { return }
        Darwin.shutdown(c, SHUT_RDWR)
        client.source.cancel()
    }

    /// What a video service sent: its picture area. Runs in `sendQueue`.
    private func read(_ c: Int32) {
        lock.lock(); let client = clients[c]; lock.unlock()
        guard let client else { return }
        var buffer = [UInt8](repeating: 0, count: 512)
        let n = Darwin.recv(c, &buffer, buffer.count, MSG_DONTWAIT)
        if n < 0, errno == EAGAIN || errno == EINTR { return }
        guard n > 0 else { drop(c); return }
        client.unread += buffer[0..<n]
        while client.unread.count >= 7 {
            let head = Array(client.unread[0..<7])
            let len = Int(head[5]) << 8 | Int(head[6])
            guard Array(head[0..<4]) == SessionLinkWire.magic, head[4] == SessionLinkWire.typePicture,
                  len <= SessionLinkWire.maxBody else { return refuse(c) }
            guard client.unread.count >= 7 + len else { return }
            guard let picture = SessionLinkWire.decodePicture(Array(client.unread[7..<(7 + len)])) else { return refuse(c) }
            client.unread.removeFirst(7 + len)
            take(picture.area, bindIP: picture.bindIP, from: client)
        }
    }

    private func refuse(_ c: Int32) {
        print("session.link frame=malformed; connection closed")
        drop(c)
    }

    /// The newest area counts, but not one from a connection older than the
    /// one in use: a video service that connected again can have left frames
    /// in its old one. "No capture" only from the connection whose area is in
    /// use.
    private func take(_ area: PictureArea?, bindIP: String, from client: Client) {
        guard bindIP == self.bindIP else { return }
        lock.lock(); defer { lock.unlock() }
        guard clients.values.contains(where: { $0 === client }) else { return }
        if let area {
            guard client.number >= pictureFrom?.number ?? 0 else { return }
            pictureFrom = client
            pictureArea?.set(area)
        } else if client === pictureFrom {
            pictureFrom = nil
            pictureArea?.set(nil)
        }
    }

    // MARK: Peer check

    /// True when the process at the other end of `sock` (by audit token)
    /// satisfies this executable's own designated requirement: the same
    /// signed JerisLinkHost (Developer ID: same identifier and team; ad hoc
    /// builds: the same cdhash).
    static func isSameProgram(_ sock: Int32) -> Bool {
        var token = audit_token_t()
        var len = socklen_t(MemoryLayout<audit_token_t>.size)
        guard getsockopt(sock, 0 /* SOL_LOCAL */, 6 /* LOCAL_PEERTOKEN */, &token, &len) == 0,
              Int(len) == MemoryLayout<audit_token_t>.size else { return false }
        guard let requirement = ownRequirement else { return false }
        let tokenData = withUnsafeBytes(of: &token) { Data($0) }
        var code: SecCode?
        guard SecCodeCopyGuestWithAttributes(nil, [kSecGuestAttributeAudit: tokenData] as CFDictionary,
                                             SecCSFlags(), &code) == errSecSuccess, let code else { return false }
        return SecCodeCheckValidity(code, SecCSFlags(rawValue: kSecCSStrictValidate), requirement) == errSecSuccess
    }

    nonisolated(unsafe) private static let ownRequirement: SecRequirement? = {
        var me: SecCode?
        guard SecCodeCopySelf(SecCSFlags(), &me) == errSecSuccess, let me else { return nil }
        var staticMe: SecStaticCode?
        guard SecCodeCopyStaticCode(me, SecCSFlags(), &staticMe) == errSecSuccess, let staticMe else { return nil }
        var req: SecRequirement?
        guard SecCodeCopyDesignatedRequirement(staticMe, SecCSFlags(), &req) == errSecSuccess else { return nil }
        return req
    }()

    private static func error(_ s: String) -> NSError {
        NSError(domain: "JerisLink.SessionLink", code: 1, userInfo: [NSLocalizedDescriptionKey: s])
    }
}

/// The video service's end: keeps `state` in step with the control
/// service. Link down (control service restarting, not started yet):
/// no session.
final class SessionLinkClient: @unchecked Sendable {
    private let path: String
    private let state: UDPSessionState
    private let retry: TimeInterval
    private let lock = NSLock()
    private var stopped = false
    private var fd: Int32 = -1
    /// The last `announce`, for every new connection too.
    private var picture: [UInt8]?
    private let serverCheck: @Sendable (Int32) -> Bool

    init(path: String = SessionLinkWire.socketPath, state: UDPSessionState, retry: TimeInterval = 0.5,
         serverCheck: @escaping @Sendable (Int32) -> Bool = { SessionLinkServer.isSameProgram($0) }) {
        self.path = path
        self.state = state
        self.retry = retry
        self.serverCheck = serverCheck
    }

    func start() {
        let t = Thread { [self] in run() }
        t.name = "JerisLink.SessionLinkClient"
        t.start()
    }

    func stop() {
        lock.lock(); stopped = true; let s = fd; lock.unlock()
        if s >= 0 { Darwin.shutdown(s, SHUT_RDWR) }
    }

    private var isStopped: Bool { lock.lock(); defer { lock.unlock() }; return stopped }

    /// Tells the control service where the running capture puts the display in
    /// the encoded frame; nil: no capture. Does not wait for it.
    func announce(_ area: PictureArea?, bindIP: String) {
        let frame = SessionLinkWire.encodePicture(area, bindIP: bindIP)
        if frame == nil {
            print("session.link_client picture=not_sent (it does not fit a frame); the control service has none")
            fflush(stdout)
        }
        lock.lock(); defer { lock.unlock() }
        picture = frame ?? SessionLinkWire.encodePicture(nil, bindIP: bindIP)
        if fd >= 0 { sendPicture(fd) }
    }

    /// Under `lock`, and for `announce` on the thread that sends the video, so
    /// it must not wait for a reader. A socket without room, or a frame that
    /// does not go out whole, ends the connection: the area goes with it, and
    /// the next connection starts with this one. (A control service from
    /// before picture frames never reads them, so its socket is full after some
    /// 250 of them; that costs one reconnect.) `poll` asks for the room,
    /// because on macOS a send on a blocking socket waits in spite of
    /// MSG_DONTWAIT; `sendLimitMicroseconds` is the bound should it be wrong.
    private func sendPicture(_ s: Int32) {
        guard let picture else { return }
        var room = pollfd(fd: s, events: Int16(POLLOUT), revents: 0)
        guard Darwin.poll(&room, 1, 0) == 1, Darwin.send(s, picture, picture.count, 0) == picture.count else {
            Darwin.shutdown(s, SHUT_RDWR)
            return
        }
    }

    private static let sendLimitMicroseconds: Int32 = 10_000

    private func run() {
        var logged = false
        while !isStopped {
            if let s = connect() {
                lock.lock(); fd = s; sendPicture(s); lock.unlock()
                print("session.link_client=connected")
                fflush(stdout)
                logged = false
                readLoop(s)
                lock.lock(); fd = -1; lock.unlock()
                Darwin.close(s)
                state.set(nil)
                print("session.link_client=disconnected (no session until it is back)")
                fflush(stdout)
            } else if !logged {
                print("session.link_client=waiting (control service not reachable; nothing sent)")
                fflush(stdout)
                logged = true
            }
            Thread.sleep(forTimeInterval: retry)
        }
    }

    private func connect() -> Int32? {
        let s = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard s >= 0 else { return nil }
        _ = fcntl(s, F_SETFD, FD_CLOEXEC)
        var one: Int32 = 1
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var limit = timeval(tv_sec: 0, tv_usec: Self.sendLimitMicroseconds)
        guard setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &limit, socklen_t(MemoryLayout<timeval>.size)) == 0,
              var addr = SendWire.address(path) else { Darwin.close(s); return nil }
        let rc = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { Darwin.connect(s, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) }
        }
        guard rc == 0 else { Darwin.close(s); return nil }
        // The server must be the same program too: K_s is only taken from it.
        guard serverCheck(s) else {
            print("session.link_client server=refused")
            Darwin.close(s)
            return nil
        }
        return s
    }

    /// r2 (Pepper's PR-C review, item 1): a frame older than the last one
    /// on this connection is refused, "none" included, so an old K_s or
    /// destination never comes back. The same generation again is fine (the
    /// state sent on connect can repeat a change). A new connection starts
    /// over: a restarted control service counts from 1, and the state was
    /// cleared when the old link went down. r4: the frame's boot number goes
    /// into the session it announces, so a generation counted again after a
    /// restart still names a different session (UDPPeerSession.ID).
    static func accept(_ frame: SessionLinkWire.Frame, after last: UInt64?) -> Bool {
        guard let last else { return true }
        return frame.generation >= last
    }

    private func readLoop(_ s: Int32) {
        var none: [Int32] = []
        var last: UInt64?
        while !isStopped {
            guard let head = SendWire.receive(s, 7, fds: &none), none.isEmpty,
                  Array(head[0..<4]) == SessionLinkWire.magic else { return }
            let len = Int(head[5]) << 8 | Int(head[6])
            guard len <= SessionLinkWire.maxBody, let body = SendWire.receive(s, len, fds: &none), none.isEmpty,
                  let frame = SessionLinkWire.decode(type: head[4], body: body) else { return }
            guard Self.accept(frame, after: last) else {
                print("session.link_client stale gen=\(frame.generation) last=\(last ?? 0); ignored")
                fflush(stdout)
                continue
            }
            last = frame.generation
            state.set(frame.session)
        }
    }
}

/// r2 (Pepper's PR-C review, item 2): how SessionBroker ends a connection
/// that a newer AUTH replaced. `kick` (any thread) stops the connection's
/// loop, so it takes no more input, and the handler can still write the
/// "replaced" notice. A handler stuck writing to a viewer that stopped
/// reading is cut off fully after `hardCloseAfter`. `finish` (the handler,
/// before its fd is closed) makes a late kick a no-op, so a reused
/// descriptor number is never touched.
///
/// r4: a connection that gets the notice (`wake`: the control channel) is
/// woken through a pipe instead of a read-side shutdown. On macOS, input
/// that reaches a socket after `shutdown(SHUT_RD)` is answered with an RST,
/// so a viewer still sending mouse input reset its own connection before
/// the notice could be written (`auth.replaced_notice sent=0`). Other
/// channels still shut the read side.
final class KickHandle: @unchecked Sendable {
    static let hardCloseAfter: TimeInterval = 2
    /// r3: how long the control channel keeps a kicked socket open after
    /// the "replaced" notice and FIN (below hardCloseAfter).
    static let noticeLinger: TimeInterval = 1
    private let lock = NSLock()
    private var fd: Int32
    private var wasKicked = false
    private var wakeRead: Int32 = -1
    private var wakeWrite: Int32 = -1
    /// r12: asks the broker whether this connection's epoch still counts
    /// (`SessionBroker.live`). Kept on this object, which lives exactly as
    /// long as its connection, never keyed by the descriptor number.
    private var liveCheck: (@Sendable () -> Bool)?
    /// r13: run once when the connection is kicked (the takeover's
    /// background close), e.g. to abort a push job the session holds.
    private var onKickActions: [@Sendable () -> Void] = []
    private var kickActionsRan = false
    /// r14 (Pepper's r13 review, item 2): a frame on this connection was
    /// cut off part way (some bytes out, not all). Nothing may follow it:
    /// the viewer would read the next bytes as the rest of that frame.
    private var partialFrame = false

    init(_ fd: Int32, wake: Bool = false) {
        self.fd = fd
        var p: [Int32] = [-1, -1]
        if wake, Darwin.pipe(&p) == 0 {
            _ = Darwin.fcntl(p[1], F_SETFL, Darwin.fcntl(p[1], F_GETFL) | O_NONBLOCK)
            wakeRead = p[0]
            wakeWrite = p[1]
        }
    }

    deinit {
        if wakeRead >= 0 { Darwin.close(wakeRead) }
        if wakeWrite >= 0 { Darwin.close(wakeWrite) }
    }

    /// r4: readable once kicked (-1 when this handle shuts the read side).
    var wakeFD: Int32 { wakeRead }

    var kicked: Bool { lock.lock(); defer { lock.unlock() }; return wasKicked }

    func kick() {
        lock.lock()
        let actions = kickActionsRan ? [] : onKickActions
        kickActionsRan = true
        onKickActions = []
        lock.unlock()
        for a in actions { a() }
        lock.lock()
        defer { lock.unlock() }
        guard fd >= 0, !wasKicked else { return }
        wasKicked = true
        if wakeWrite >= 0 {
            var one: UInt8 = 1
            _ = Darwin.write(wakeWrite, &one, 1)
        } else {
            Darwin.shutdown(fd, SHUT_RD)
        }
        DispatchQueue.global().asyncAfter(deadline: .now() + Self.hardCloseAfter) { [self] in
            lock.lock(); defer { lock.unlock() }
            if fd >= 0 { Darwin.shutdown(fd, SHUT_RDWR) }
        }
    }

    func finish() {
        lock.lock(); fd = -1; lock.unlock()
    }

    /// r14: a frame went out only in part (see `partialFrame`).
    func notePartialFrame() { lock.lock(); partialFrame = true; lock.unlock() }
    var sentPartialFrame: Bool { lock.lock(); defer { lock.unlock() }; return partialFrame }

    /// r13: `action` runs when this connection is kicked (at once if it
    /// already was).
    func onKick(_ action: @escaping @Sendable () -> Void) {
        lock.lock()
        let already = kickActionsRan
        if !already { onKickActions.append(action) }
        lock.unlock()
        if already { action() }
    }

    /// r12: set once the connection is in the broker.
    func bind(_ check: @escaping @Sendable () -> Bool) {
        lock.lock(); liveCheck = check; lock.unlock()
    }

    /// r12: a newer login took over (the epoch moved on) or the connection
    /// left the broker. Read when each side effect runs, so it holds from
    /// the moment of the takeover, before the old socket is closed.
    var isRevoked: Bool {
        lock.lock(); let check = liveCheck; lock.unlock()
        return !(check?() ?? true)
    }

    /// r12: runs `body` (a pasteboard write, an upload step) only while the
    /// epoch still counts. nil: void, `body` did not run. It does not hold
    /// off a takeover: a step that passed the check just before the epoch
    /// moved finishes (it came before the takeover); none starts after it.
    func whileLive<T>(_ body: () -> T) -> T? {
        if isRevoked { return nil }
        return body()
    }

    /// r4: after the notice and FIN, reads and drops what the viewer still
    /// sends until it closes, for at most `noticeLinger`. Closing with input
    /// unread would send an RST, and Windows may then throw away a notice
    /// the viewer has not read yet.
    static func drainAfterNotice(_ fd: Int32) {
        let deadline = ProcessInfo.processInfo.systemUptime + noticeLinger
        var scratch = [UInt8](repeating: 0, count: 4096)
        while true {
            let left = deadline - ProcessInfo.processInfo.systemUptime
            if left <= 0 { return }
            var pfd = pollfd(fd: fd, events: Int16(POLLIN), revents: 0)
            let ready = Darwin.poll(&pfd, 1, Int32(max(1, left * 1000)))
            if ready < 0 && errno == EINTR { continue }
            if ready <= 0 { return }
            let n = scratch.withUnsafeMutableBytes { Darwin.recv(fd, $0.baseAddress!, 4096, 0) }
            if n < 0 && (errno == EINTR || errno == EAGAIN) { continue }
            if n <= 0 { return }
        }
    }
}

/// r11 (Pepper's r10 review, item 2): the pasteboard as one admitted
/// clipboard connection sees it. r12: a write runs only while that
/// connection's epoch still counts (`KickHandle.whileLive`): a text the old
/// viewer sent just before a takeover, already read, does not land after it.
/// Reads pass through.
final class SessionGatedClipboard: ClipboardBackend, @unchecked Sendable {
    private let base: ClipboardBackend
    private let life: KickHandle

    init(_ base: ClipboardBackend, life: KickHandle) {
        self.base = base
        self.life = life
    }

    func changeCount() -> Int { base.changeCount() }
    func readText() -> String? { base.readText() }
    // r13: the check runs where the write lands (inside the base's
    // main-thread block), not before the hop.
    func writeText(_ text: String) -> Int? { base.writeText(text, when: { !life.isRevoked }) }
    func writeFileURLs(_ urls: [URL]) -> Int? { base.writeFileURLs(urls, when: { !life.isRevoked }) }
    func writeText(_ text: String, when live: () -> Bool) -> Int? {
        base.writeText(text, when: { live() && !life.isRevoked })
    }
    func writeFileURLs(_ urls: [URL], when live: () -> Bool) -> Int? {
        base.writeFileURLs(urls, when: { live() && !life.isRevoked })
    }
    func ownFileWriteChangeCount() -> Int? { base.ownFileWriteChangeCount() }
    func readFileURLs() -> [URL]? { base.readFileURLs() }
}
