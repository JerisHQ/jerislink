import Foundation
import Darwin
import CoreGraphics
import ApplicationServices
import AppKit

/// Decides when the status file may be rewritten: on connect/disconnect
/// (`force`) and otherwise at most once per `minInterval`. Pure, so the
/// self-test drives it with fixed times.
struct StatusThrottle {
    let minIntervalNs: UInt64
    private(set) var lastWriteNs: UInt64? = nil
    private(set) var dirty = false

    init(minIntervalNs: UInt64 = 1_000_000_000) {
        self.minIntervalNs = minIntervalNs
    }

    /// Marks the status changed and returns true when it should be written now.
    mutating func shouldWrite(nowNs: UInt64, force: Bool = false) -> Bool {
        dirty = true
        if !force, let last = lastWriteNs, nowNs &- last < minIntervalNs { return false }
        lastWriteNs = nowNs
        dirty = false
        return true
    }
}

/// Main display bounds, re-read at most every `maxAgeNs` and on every viewer
/// connect, instead of a WindowServer query per mouse event. A display mode
/// change takes effect within `maxAgeNs`.
struct DisplayBoundsCache {
    let maxAgeNs: UInt64
    private var bounds = CGRect.zero
    private var readAtNs: UInt64? = nil

    init(maxAgeNs: UInt64 = 500_000_000) {
        self.maxAgeNs = maxAgeNs
    }

    mutating func invalidate() { readAtNs = nil }

    mutating func get(nowNs: UInt64, read: () -> CGRect) -> CGRect {
        if let at = readAtNs, nowNs &- at < maxAgeNs { return bounds }
        bounds = read()
        readAtNs = nowNs
        return bounds
    }
}

@inline(__always) private func monotonicNs() -> UInt64 {
    DispatchTime.now().uptimeNanoseconds
}

/// Debug mode: JERISLINK_DEBUG=1 (exactly "1") in the helper's environment.
/// Off by default; read once at start.
enum DebugMode {
    static func enabled(_ env: [String: String]) -> Bool { env["JERISLINK_DEBUG"] == "1" }
    static let current = enabled(ProcessInfo.processInfo.environment)
}

/// Debug mode only (`DebugMode`): one line per injected mouse button on
/// stderr (launchd's /tmp/jerislink-input-helper.err): UTC time with
/// milliseconds, button, down/up, flags and click state. Never key codes. The
/// file is emptied when it passes 10 MB.
enum ButtonLog {
    static let maxBytes: off_t = 10 * 1024 * 1024
    nonisolated(unsafe) private static var linesSinceCheck = 0
    nonisolated(unsafe) private static let clock: ISO8601DateFormatter = {
        let f = ISO8601DateFormatter()
        f.formatOptions = [.withInternetDateTime, .withFractionalSeconds]
        f.timeZone = TimeZone(identifier: "UTC")
        return f
    }()

    static func timestamp(_ date: Date = Date()) -> String { clock.string(from: date) }

    static func line(button: CGMouseButton, down: Bool, flags: CGEventFlags, clickState: Int64,
                     source: String) -> String {
        let name: String
        switch button {
        case .left: name = "left"
        case .right: name = "right"
        default: name = "middle"
        }
        return "button=\(name) \(down ? "down" : "up") flags=0x\(String(flags.rawValue, radix: 16)) clickState=\(clickState) source=\(source)"
    }

    static func writeStderr(_ text: String) {
        let s = "\(timestamp()) \(text)\n"
        _ = s.withCString { Darwin.write(STDERR_FILENO, $0, strlen($0)) }
        linesSinceCheck += 1
        if linesSinceCheck >= 256 {
            linesSinceCheck = 0
            cap(fd: STDERR_FILENO)
        }
    }

    /// Empties `fd` when it is a regular file larger than `maxBytes`.
    static func cap(fd: Int32) {
        var st = stat()
        guard fstat(fd, &st) == 0, (st.st_mode & S_IFMT) == S_IFREG, st.st_size > maxBytes else { return }
        let flags = fcntl(fd, F_GETFL)
        if flags >= 0 && flags & O_APPEND == 0 { _ = fcntl(fd, F_SETFL, flags | O_APPEND) }
        _ = ftruncate(fd, 0)
    }
}

private let statusDirURL: URL = {
    let dir = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Library/Application Support/JerisLink", isDirectory: true)
    try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    return dir
}()

/// MRI1 session lifecycle (loopback only). Payload: a 4-byte big-endian
/// session id. The control service sends SESSION_START once when a viewer
/// connection sends its first key or mouse message, SESSION_END when that
/// connection closes, and START again for every live session after it
/// reconnects to the helper. Never per event. Older control services never
/// send them.
enum MRI1Session {
    static let start: UInt8 = 0x50
    static let end: UInt8 = 0x51
}

/// MRI1 0x26 POINTER_AT (nx, ny big-endian, the 0x24 scale): where the next
/// message, a button or a scroll, was made. The control service sends it in
/// the same write as that message when the viewer put a 0x24 in front of it.
/// The button or scroll is posted there, not at the cursor: a late move from
/// the loopback relay may have moved the cursor in between. Pins the next
/// message only; older control services never send it.
enum MRI1Pointer {
    static let at: UInt8 = 0x26
}

/// MRI1 0x60 FORCE_QUIT_OPEN: open the Force Quit Applications window.
/// A synthetic Command+Option+Escape reaches loginwindow but does not open it
/// (JerisLink hand tests r1/r2, 2026-11-17), so this presses
/// Apple menu > Force Quit through Accessibility: first in the frontmost app,
/// then in Finder. Never quits anything itself.
enum ForceQuitMenu {
    static let type: UInt8 = 0x60
    private static let escapeKey = 53          // kVK_Escape
    private static let escapeGlyph = 27        // kMenuEscapeGlyph
    private static let optionOnly = 2          // kAXMenuItemModifierOption, Command implied

    /// True for the Command+Option+Escape menu shortcut. Pure for the self-test.
    static func isForceQuitShortcut(cmdChar: String?, virtualKey: Int?, glyph: Int?, modifiers: Int?) -> Bool {
        guard modifiers == optionOnly else { return false }
        return virtualKey == escapeKey || glyph == escapeGlyph || cmdChar == "\u{1b}"
    }

    private static func attribute(_ element: AXUIElement, _ name: String) -> AnyObject? {
        var value: AnyObject?
        guard AXUIElementCopyAttributeValue(element, name as CFString, &value) == .success else { return nil }
        return value
    }

    private static func children(_ element: AXUIElement) -> [AXUIElement] {
        attribute(element, kAXChildrenAttribute) as? [AXUIElement] ?? []
    }

    private static func int(_ element: AXUIElement, _ name: String) -> Int? {
        (attribute(element, name) as? NSNumber)?.intValue
    }

    /// Presses the Force Quit item of `pid`'s Apple menu. Returns a log word.
    private static func press(pid: pid_t) -> String {
        let app = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(app, 0.5)
        guard let barObj = attribute(app, kAXMenuBarAttribute) else { return "no_menubar" }
        let bar = barObj as! AXUIElement
        guard let appleItem = children(bar).first, let appleMenu = children(appleItem).first else { return "no_apple_menu" }
        for item in children(appleMenu) {
            let match = isForceQuitShortcut(cmdChar: attribute(item, kAXMenuItemCmdCharAttribute) as? String,
                                            virtualKey: int(item, kAXMenuItemCmdVirtualKeyAttribute),
                                            glyph: int(item, kAXMenuItemCmdGlyphAttribute),
                                            modifiers: int(item, kAXMenuItemCmdModifiersAttribute))
            guard match else { continue }
            let err = AXUIElementPerformAction(item, kAXPressAction as CFString)
            return err == .success ? "pressed" : "press_error_\(err.rawValue)"
        }
        return "no_item"
    }

    /// Frontmost app first (its menu bar is the one on screen), then Finder,
    /// which is always running and answers when the front app hangs.
    static func open() -> String {
        guard AXIsProcessTrusted() else { return "ax_untrusted" }
        var tried: [String] = []
        // Asked of Accessibility, not NSWorkspace: the helper runs no AppKit
        // run loop, so NSWorkspace's frontmost app could be stale.
        let systemWide = AXUIElementCreateSystemWide()
        AXUIElementSetMessagingTimeout(systemWide, 0.5)
        var frontPid: pid_t = 0
        if let focused = attribute(systemWide, kAXFocusedApplicationAttribute),
           AXUIElementGetPid(focused as! AXUIElement, &frontPid) == .success, frontPid > 0 {
            let r = press(pid: frontPid)
            if r == "pressed" { return "pressed via=front" }
            tried.append("front=\(r)")
        }
        if let finder = NSRunningApplication.runningApplications(withBundleIdentifier: "com.apple.finder").first,
           finder.processIdentifier != frontPid {
            let r = press(pid: finder.processIdentifier)
            if r == "pressed" { return "pressed via=finder " + tried.joined(separator: " ") }
            tried.append("finder=\(r)")
        }
        return "failed " + tried.joined(separator: " ")
    }
}

final class InputHelper {
    private let host = "127.0.0.1"
    private let port: UInt16 = 38410
    private var listenFD: Int32 = -1
    private var keyEvents: UInt64 = 0
    private var mouseEvents: UInt64 = 0
    private var leftDown = false
    private var rightDown = false
    private var middleDown = false
    private var controlDown = false
    private var optionDown = false
    private var commandDown = false
    private var shiftDown = false
    /// Post-event access as checked when the current viewer connected. Events
    /// are always posted: without access macOS drops them, and posting
    /// unconditionally means a grant made mid-session works at once.
    private var postEventAccess = false
    private var statusThrottle = StatusThrottle()
    private var displayBounds = DisplayBoundsCache()
    /// Viewer input sessions announced with SESSION_START and not yet ended.
    /// A set of ids, not a counter: an END for a session from before a socket
    /// drop must not end a session that started after it.
    private(set) var activeSessions: Set<UInt32> = []
    /// `clientConnected=true` or `clientClosed=true`, kept on every status
    /// line until the next lifecycle message.
    private var lifecycleNote = ""
    private(set) var preflightCalls = 0
    private(set) var statusWrites = 0
    private(set) var lastStatus = ""

    private let preflight: () -> Bool
    private let postEvent: (CGEvent) -> Void
    private let mouseLocation: () -> CGPoint?
    /// nil: keep the status in `lastStatus` only (self-test).
    private let statusURL: URL?
    /// Receives one line per injected button (see ButtonLog); debug mode only.
    private let log: (String) -> Void
    private let debug: Bool
    private let openForceQuit: () -> Void
    private(set) var forceQuitRequests: UInt64 = 0
    private let readDisplayBounds: () -> CGRect
    /// POINTER_AT for the next message (MRI1Pointer); cleared by every message.
    private var pinned: CGPoint?
    /// Where the last move this helper posted went (nil: none yet on this
    /// connection). A pinned button moves the cursor first only when it is
    /// somewhere else, so the common case posts no extra event.
    private(set) var lastPostedTarget: CGPoint?

    init(preflight: @escaping () -> Bool = { CGPreflightPostEventAccess() },
         postEvent: @escaping (CGEvent) -> Void = { $0.post(tap: .cghidEventTap) },
         mouseLocation: @escaping () -> CGPoint? = { CGEvent(source: nil)?.location },
         statusURL: URL? = statusDirURL.appendingPathComponent("input-helper-status.txt"),
         log: @escaping (String) -> Void = { ButtonLog.writeStderr($0) },
         debug: Bool = DebugMode.current,
         openForceQuit: @escaping () -> Void = {
             // Off the socket thread: each Accessibility call may wait up to 0.5 s.
             DispatchQueue.global(qos: .userInitiated).async {
                 FileHandle.standardError.write(Data("force_quit=\(ForceQuitMenu.open())\n".utf8))
             }
         },
         readDisplayBounds: @escaping () -> CGRect = { CGDisplayBounds(CGMainDisplayID()) }) {
        self.readDisplayBounds = readDisplayBounds
        self.debug = debug
        self.openForceQuit = openForceQuit
        self.preflight = preflight
        self.postEvent = postEvent
        self.mouseLocation = mouseLocation
        self.statusURL = statusURL
        self.log = log
    }

    var shiftHeld: Bool { shiftDown }
    var leftButtonHeld: Bool { leftDown }
    var anyHeld: Bool {
        controlDown || optionDown || commandDown || shiftDown || leftDown || rightDown || middleDown
    }

    private func currentFlags() -> CGEventFlags {
        var f: CGEventFlags = []
        if controlDown { f.insert(.maskControl) }
        if optionDown { f.insert(.maskAlternate) }
        if commandDown { f.insert(.maskCommand) }
        if shiftDown { f.insert(.maskShift) }
        return f
    }

    /// Rewrites the status file on connect/disconnect (`force`) and otherwise
    /// at most once a second. It holds counters only, never key codes.
    private func updateStatus(extra: @autoclosure () -> String? = nil, force: Bool = false) {
        guard statusThrottle.shouldWrite(nowNs: monotonicNs(), force: force) else { return }
        var s = "listening 127.0.0.1:38410 postEvent=\(postEventAccess) keyEvents=\(keyEvents) mouseEvents=\(mouseEvents)"
        s += " flags=0x\(String(currentFlags().rawValue, radix: 16)) activeSessions=\(activeSessions.count)"
        if !lifecycleNote.isEmpty { s += " \(lifecycleNote)" }
        if let extra = extra() { s += " \(extra)" }
        s += "\n"
        statusWrites += 1
        lastStatus = s
        if let statusURL { try? s.write(to: statusURL, atomically: true, encoding: .utf8) }
    }

    /// SESSION_START: one permission check per viewer input session (not per
    /// event) and a forced status write. Held keys and buttons are kept: a
    /// second viewer joining must not break a drag or a held Shift.
    private func sessionStarted(_ id: UInt32) {
        // A repeated START for a live id changes nothing: one check per session.
        guard activeSessions.insert(id).inserted else { return }
        preflightCalls += 1
        postEventAccess = preflight()
        if !postEventAccess {
            FileHandle.standardError.write(Data("input helper: post-event (Accessibility) access is not granted; input from the viewer is dropped by macOS until it is\n".utf8))
        }
        displayBounds.invalidate()
        lifecycleNote = postEventAccess ? "clientConnected=true" : "clientConnected=true postEventDenied=true"
        updateStatus(force: true)
    }

    /// SESSION_END: forced status write. Held keys and buttons are released
    /// only when the last session ends, so nothing stays stuck after the last
    /// viewer leaves while another viewer's drag survives.
    private func sessionEnded(_ id: UInt32) {
        // Unknown or stale id (started before a socket drop): ignore it.
        guard activeSessions.remove(id) != nil else { return }
        if activeSessions.isEmpty && anyHeld { releaseHeld(reason: "session_end") }
        lifecycleNote = "clientClosed=true"
        updateStatus(force: true)
    }

    /// Post key-up for held modifiers and button-up for held mouse buttons.
    private func releaseHeld(reason: String) {
        let modifiers: [(Bool, CGKeyCode)] = [(controlDown, 59), (optionDown, 58), (commandDown, 55), (shiftDown, 56)]
        controlDown = false; optionDown = false; commandDown = false; shiftDown = false
        for (held, key) in modifiers where held {
            if let e = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: false) {
                e.flags = currentFlags()
                postEvent(e)
            }
        }
        let buttons: [(Bool, CGEventType, CGMouseButton)] = [(leftDown, .leftMouseUp, .left),
                                                             (rightDown, .rightMouseUp, .right),
                                                             (middleDown, .otherMouseUp, .center)]
        leftDown = false; rightDown = false; middleDown = false
        let pos = mouseLocation() ?? .zero
        for (held, type, button) in buttons where held {
            if let e = CGEvent(mouseEventSource: nil, mouseType: type, mouseCursorPosition: pos, mouseButton: button) {
                let flags = currentFlags()
                e.flags = flags
                postEvent(e)
                if debug {
                    log(ButtonLog.line(button: button, down: false, flags: flags, clickState: 1,
                                       source: "release reason=\(reason)"))
                }
            }
        }
    }

    private func mainDisplayBounds() -> CGRect {
        displayBounds.get(nowNs: monotonicNs(), read: readDisplayBounds)
    }

    private func packet(type: UInt8, payload: [UInt8]) -> [UInt8] {
        let n = UInt16(payload.count)
        return [0x4d,0x52,0x49,0x31,1,type,UInt8(n >> 8),UInt8(n & 0xff)] + payload
    }

    private func sendAll(_ fd: Int32, _ bytes: [UInt8]) -> Bool {
        var off = 0
        while off < bytes.count {
            let n = bytes.withUnsafeBytes { raw -> Int in
                Darwin.send(fd, raw.baseAddress!.advanced(by: off), bytes.count - off, 0)
            }
            if n <= 0 { return false }
            off += n
        }
        return true
    }

    private func recvExact(_ fd: Int32, _ count: Int) -> [UInt8]? {
        if count == 0 { return [] }
        var out = [UInt8](repeating: 0, count: count)
        var off = 0
        while off < count {
            let n = out.withUnsafeMutableBytes { raw -> Int in
                Darwin.recv(fd, raw.baseAddress!.advanced(by: off), count - off, 0)
            }
            if n <= 0 { return nil }
            off += n
        }
        return out
    }

    private func isModifier(_ cg: UInt16) -> Bool {
        cg == 59 || cg == 58 || cg == 55 || cg == 56
    }

    private func setModifier(_ cg: UInt16, down: Bool) {
        switch cg {
        case 59: controlDown = down
        case 58: optionDown = down
        case 55: commandDown = down
        case 56: shiftDown = down
        default: break
        }
    }

    private func postKey(cg: UInt16, down: Bool) {
        keyEvents += 1

        if isModifier(cg) {
            setModifier(cg, down: down)
        }
        let flags = currentFlags()

        if let e = CGEvent(keyboardEventSource: nil,
                           virtualKey: CGKeyCode(cg),
                           keyDown: down) {
            e.flags = flags
            postEvent(e)
        }

        updateStatus()
    }



    private func decodeInt16(_ p: [UInt8], _ i: Int) -> Int16 {
        Int16(bitPattern: UInt16(p[i]) << 8 | UInt16(p[i + 1]))
    }

    private func postMouseMove(dx: Int16, dy: Int16) {
        mouseEvents += 1
        guard let base = mouseLocation() else {
            updateStatus(extra: "mouseLocationUnavailable=true")
            return
        }
        let target = CGPoint(x: base.x + CGFloat(dx), y: base.y + CGFloat(dy))
        postMouseMoveEvent(target: target)
        updateStatus()
    }

    private func postMouseMoveAbsolute(x: UInt16, y: UInt16) {
        mouseEvents += 1
        let bounds = mainDisplayBounds()
        let tx = min(max(CGFloat(x), bounds.minX), bounds.maxX - 1)
        let ty = min(max(CGFloat(y), bounds.minY), bounds.maxY - 1)
        let target = CGPoint(x: tx, y: ty)
        postMouseMoveEvent(target: target)
        updateStatus()
    }

    /// A 0x24 / POINTER_AT position on the main display.
    private func normalizedTarget(nx: UInt16, ny: UInt16, in bounds: CGRect) -> CGPoint {
        let fx = CGFloat(nx) / 65535.0
        let fy = CGFloat(ny) / 65535.0
        return CGPoint(x: bounds.minX + fx * max(0, bounds.width - 1),
                       y: bounds.minY + fy * max(0, bounds.height - 1))
    }

    private func postMouseMoveNormalized(nx: UInt16, ny: UInt16) {
        mouseEvents += 1
        let bounds = mainDisplayBounds()
        postMouseMoveEvent(target: normalizedTarget(nx: nx, ny: ny, in: bounds))
        updateStatus(extra: "bounds=\(Int(bounds.width))x\(Int(bounds.height))")
    }

    private func postMouseMoveEvent(target: CGPoint) {
        let type: CGEventType
        let button: CGMouseButton
        if leftDown { type = .leftMouseDragged; button = .left }
        else if rightDown { type = .rightMouseDragged; button = .right }
        else { type = .mouseMoved; button = .left }
        if let e = CGEvent(mouseEventSource: nil, mouseType: type, mouseCursorPosition: target, mouseButton: button) {
            postEvent(e)
        }
        lastPostedTarget = target
    }

    /// A pinned button or scroll: the cursor goes to `pin` first when the
    /// last move this helper posted went elsewhere (a relayed move came in
    /// between). Otherwise nothing extra is posted.
    private func moveToPin(_ pin: CGPoint) {
        if lastPostedTarget != pin { postMouseMoveEvent(target: pin) }
    }

    private func postMouseButton(button code: UInt8, down: Bool, clickCount: UInt8 = 1, at pin: CGPoint? = nil) {
        mouseEvents += 1
        let pos: CGPoint
        if let pin, code <= 2 {
            // Where the viewer made the click, not where the cursor is now
            // (MRI1Pointer). No cursor query.
            moveToPin(pin)
            pos = pin
        } else {
            guard let here = mouseLocation() else { return }
            pos = here
        }
        let type: CGEventType
        let button: CGMouseButton
        switch code {
        case 0:
            leftDown = down; type = down ? .leftMouseDown : .leftMouseUp; button = .left
        case 1:
            rightDown = down; type = down ? .rightMouseDown : .rightMouseUp; button = .right
        case 2:
            middleDown = down; type = down ? .otherMouseDown : .otherMouseUp; button = .center
        default:
            updateStatus(extra: "badMouseButton=\(code)")
            return
        }
        if let e = CGEvent(mouseEventSource: nil, mouseType: type, mouseCursorPosition: pos, mouseButton: button) {
            let clickState = Int64(max(1, clickCount))
            e.setIntegerValueField(.mouseEventClickState, value: clickState)
            // Only the modifiers the viewer holds: a stale modifier elsewhere in
            // the system state must not turn a left click into a Control-click.
            let flags = currentFlags()
            e.flags = flags
            postEvent(e)
            if debug {
                log(ButtonLog.line(button: button, down: down, flags: flags, clickState: clickState, source: "viewer"))
            }
        }
        updateStatus()
    }

    private func postScroll(dx: Int16, dy: Int16, at pin: CGPoint? = nil) {
        mouseEvents += 1
        // Pinned: scroll where the viewer scrolled (MRI1Pointer).
        if let pin { moveToPin(pin) }
        if let e = CGEvent(scrollWheelEvent2Source: nil,
                           units: .pixel,
                           wheelCount: 2,
                           wheel1: Int32(dy),
                           wheel2: Int32(dx),
                           wheel3: 0) {
            if let pin { e.location = pin }
            postEvent(e)
        }
        updateStatus()
    }


    private func handleClient(_ fd: Int32) {
        while true {
            guard let h = recvExact(fd, 8) else { return }
            guard h[0] == 0x4d, h[1] == 0x52, h[2] == 0x49, h[3] == 0x31, h[4] == 1 else { return }
            let len = Int(UInt16(h[6]) << 8 | UInt16(h[7]))
            guard len <= 4096, let p = recvExact(fd, len) else { return }
            if let reply = handle(type: h[5], payload: p) { _ = sendAll(fd, reply) }
        }
    }

    static func sessionID(_ p: [UInt8]) -> UInt32? {
        guard p.count == 4 else { return nil }
        return UInt32(p[0]) << 24 | UInt32(p[1]) << 16 | UInt32(p[2]) << 8 | UInt32(p[3])
    }

    /// The MRI1 socket closed: release held keys and buttons (post the ups,
    /// so macOS does not keep them down), then forget every session. The
    /// control service re-announces live sessions when it reconnects.
    func connectionClosed() {
        if anyHeld { releaseHeld(reason: "connection_closed") }
        controlDown = false
        optionDown = false
        commandDown = false
        shiftDown = false
        leftDown = false
        rightDown = false
        middleDown = false
        pinned = nil
        lastPostedTarget = nil
        activeSessions.removeAll()
        lifecycleNote = "clientClosed=true"
        updateStatus(force: true)
    }

    /// One MRI1 message. Returns the reply to send, if any.
    func handle(type: UInt8, payload p: [UInt8]) -> [UInt8]? {
        // A POINTER_AT holds for the message right after it only.
        let pin = pinned
        pinned = nil
        switch type {
        case MRI1Pointer.at:
            guard p.count == 4 else { return nil }
            let nx = UInt16(p[0]) << 8 | UInt16(p[1])
            let ny = UInt16(p[2]) << 8 | UInt16(p[3])
            pinned = normalizedTarget(nx: nx, ny: ny, in: mainDisplayBounds())
        case 0x01:
            return packet(type: 0x02, payload: p)
        case MRI1Session.start:
            guard let id = Self.sessionID(p) else { return nil }
            sessionStarted(id)
        case MRI1Session.end:
            guard let id = Self.sessionID(p) else { return nil }
            sessionEnded(id)
        case 0x10:
            guard p.count == 3 else { return nil }
            let down = p[0] != 0
            let cg = UInt16(p[1]) << 8 | UInt16(p[2])
            postKey(cg: cg, down: down)
        case 0x20:
            guard p.count == 4 else { return nil }
            postMouseMove(dx: decodeInt16(p, 0), dy: decodeInt16(p, 2))
        case 0x21:
            guard p.count == 2 else { return nil }
            postMouseButton(button: p[0], down: p[1] != 0, at: pin)
        case 0x25:
            guard p.count == 3 else { return nil }
            postMouseButton(button: p[0], down: p[1] != 0, clickCount: p[2], at: pin)
        case 0x22:
            guard p.count == 4 else { return nil }
            postScroll(dx: decodeInt16(p, 0), dy: decodeInt16(p, 2), at: pin)
        case 0x23:
            guard p.count == 4 else { return nil }
            let x = UInt16(p[0]) << 8 | UInt16(p[1])
            let y = UInt16(p[2]) << 8 | UInt16(p[3])
            postMouseMoveAbsolute(x: x, y: y)
        case 0x24:
            guard p.count == 4 else { return nil }
            let nx = UInt16(p[0]) << 8 | UInt16(p[1])
            let ny = UInt16(p[2]) << 8 | UInt16(p[3])
            postMouseMoveNormalized(nx: nx, ny: ny)
        case ForceQuitMenu.type:
            // Only for a live viewer session, like every other input message.
            guard p.isEmpty, !activeSessions.isEmpty else { return nil }
            forceQuitRequests += 1
            openForceQuit()
        default:
            break
        }
        return nil
    }

    func run() throws {
        let s = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard s >= 0 else { throw NSError(domain: "MRI1", code: 1) }
        var yes: Int32 = 1
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, socklen_t(MemoryLayout<Int32>.size))
        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = port.bigEndian
        _ = host.withCString { inet_pton(AF_INET, $0, &addr.sin_addr) }
        let brc = withUnsafePointer(to: &addr) { p in
            p.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(s, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard brc == 0 else { Darwin.close(s); throw NSError(domain: "MRI1", code: 2) }
        guard Darwin.listen(s, 4) == 0 else { Darwin.close(s); throw NSError(domain: "MRI1", code: 3) }
        listenFD = s
        postEventAccess = preflight()
        updateStatus(force: true)

        while true {
            let c = Darwin.accept(s, nil, nil)
            if c < 0 { continue }
            var noSigPipe: Int32 = 1
            setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, socklen_t(MemoryLayout<Int32>.size))
            // Access is checked per viewer session (SESSION_START), not here:
            // the control service keeps this connection for its lifetime.
            displayBounds.invalidate()
            handleClient(c)
            Darwin.close(c)
            connectionClosed()
        }
    }
}

/// `JerisLinkInputHelper --self-test`: status throttle, display bounds cache
/// and the session lifecycle. Posts no events (a recording closure stands in
/// for posting) and writes no files.
func inputHelperSelfTest() -> Bool {
    var ok = true
    func check(_ cond: Bool, _ what: String) {
        if !cond { ok = false; print("FAIL \(what)") }
    }
    let s = 1_000_000_000 as UInt64
    var t = StatusThrottle(minIntervalNs: s)
    check(t.shouldWrite(nowNs: 10 * s), "first write goes through")
    check(!t.shouldWrite(nowNs: 10 * s + 1), "second write within 1 s is held")
    check(t.dirty, "held write leaves the status dirty")
    check(!t.shouldWrite(nowNs: 11 * s - 1), "still held just under 1 s")
    check(t.shouldWrite(nowNs: 11 * s), "write allowed at 1 s")
    check(!t.dirty, "write clears dirty")
    check(t.shouldWrite(nowNs: 11 * s + 5, force: true), "forced write (connect/disconnect) always goes through")
    check(!t.shouldWrite(nowNs: 11 * s + 6), "throttle restarts after a forced write")
    var held = 0
    for i in 0..<10_000 where !t.shouldWrite(nowNs: 12 * s + UInt64(i) * 100_000) { held += 1 }
    check(held == 9_999, "10k events in 1 s write once (held \(held))")

    var c = DisplayBoundsCache(maxAgeNs: 500_000_000)
    var reads = 0
    let a = CGRect(x: 0, y: 0, width: 1920, height: 1080)
    let b = CGRect(x: 0, y: 0, width: 3840, height: 2160)
    var current = a
    check(c.get(nowNs: s, read: { reads += 1; return current }) == a, "first read")
    current = b
    check(c.get(nowNs: s + 100, read: { reads += 1; return current }) == a, "cached within max age")
    check(reads == 1, "one read while cached")
    check(c.get(nowNs: s + 500_000_000, read: { reads += 1; return current }) == b, "re-read after max age")
    c.invalidate()
    current = a
    check(c.get(nowNs: s + 500_000_001, read: { reads += 1; return current }) == a, "invalidate forces a re-read")
    check(reads == 3, "three reads in total (got \(reads))")

    // Session lifecycle (MRI1 SESSION_START / SESSION_END with a session id).
    func sid(_ id: UInt32) -> [UInt8] {
        [UInt8(id >> 24), UInt8((id >> 16) & 0xff), UInt8((id >> 8) & 0xff), UInt8(id & 0xff)]
    }
    var posted: [CGEvent] = []
    var preflights = 0
    let h = InputHelper(preflight: { preflights += 1; return true },
                        postEvent: { posted.append($0) },
                        mouseLocation: { CGPoint(x: 10, y: 10) },
                        statusURL: nil)
    _ = h.handle(type: MRI1Session.start, payload: sid(1))
    check(preflights == 1 && h.preflightCalls == 1, "SESSION_START runs one preflight (got \(preflights))")
    check(h.lastStatus.contains("activeSessions=1 clientConnected=true"), "SESSION_START writes clientConnected (\(h.lastStatus))")
    _ = h.handle(type: 0x10, payload: [1, 0, 56])   // Shift down
    _ = h.handle(type: 0x21, payload: [0, 1])       // left button down: a drag starts
    for _ in 0..<100 { _ = h.handle(type: 0x20, payload: [0, 1, 0, 1]) }
    check(preflights == 1, "(c) no preflight per event (a key, a button, 100 moves; got \(preflights))")
    check(h.shiftHeld && h.leftButtonHeld, "Shift and left button are held")
    let postedBefore = posted.count
    // (a) A clipboard session sends the helper nothing; non-input traffic
    // (ping) in the meantime keeps the held state.
    check(h.handle(type: 0x01, payload: [1, 2, 3, 4]) != nil, "ping answered")
    check(h.shiftHeld && h.leftButtonHeld && posted.count == postedBefore && preflights == 1,
          "(a) non-input traffic keeps the drag and Shift, posts nothing, no preflight")
    // (b) Two input sessions.
    _ = h.handle(type: MRI1Session.start, payload: sid(2))
    check(preflights == 2 && h.activeSessions.count == 2, "(c) second SESSION_START: exactly one more preflight")
    _ = h.handle(type: MRI1Session.start, payload: sid(2))
    check(preflights == 2 && h.activeSessions.count == 2, "repeated SESSION_START for a live id: no extra preflight")
    _ = h.handle(type: MRI1Session.end, payload: sid(1))
    check(h.activeSessions == [2] && h.shiftHeld && h.leftButtonHeld && posted.count == postedBefore,
          "(b) first session ends: drag and Shift kept, nothing posted")
    check(h.lastStatus.contains("activeSessions=1 clientClosed=true"), "(d) SESSION_END writes clientClosed (\(h.lastStatus))")
    let writes = h.statusWrites
    _ = h.handle(type: MRI1Session.end, payload: sid(2))
    check(h.statusWrites == writes + 1, "(d) SESSION_END forces a status write inside the throttle window")
    check(h.activeSessions.isEmpty && !h.anyHeld, "(b) last session ends: held state released")
    check(posted.count == postedBefore + 2
          && posted[postedBefore].getIntegerValueField(.keyboardEventKeycode) == 56
          && !posted[postedBefore].flags.contains(.maskShift)
          && posted[postedBefore + 1].type == .leftMouseUp,
          "(b) last session ends: one Shift key-up and one left button-up posted")
    check(h.lastStatus.contains("activeSessions=0 clientClosed=true"), "(d) status says clientClosed activeSessions=0")
    _ = h.handle(type: 0x01, payload: [1, 2, 3, 4])
    check(h.statusWrites == writes + 1 && h.lastStatus.contains("clientClosed=true") && preflights == 2,
          "(d) clientClosed is not overwritten and no access check follows SESSION_END")
    let writesBeforeStray = h.statusWrites
    _ = h.handle(type: MRI1Session.end, payload: sid(99))
    _ = h.handle(type: MRI1Session.end, payload: [])
    check(h.activeSessions.isEmpty && posted.count == postedBefore + 2 && h.statusWrites == writesBeforeStray,
          "unknown-id or malformed SESSION_END is ignored and posts nothing")
    let denied = InputHelper(preflight: { false }, postEvent: { _ in }, mouseLocation: { .zero }, statusURL: nil)
    _ = denied.handle(type: MRI1Session.start, payload: sid(1))
    check(denied.lastStatus.contains("postEventDenied=true"), "denied access is reported in the status")

    // Round 4 (a): interleaved reconnect. Viewer A starts, the MRI1 socket
    // drops (helper forgets every session), viewer B starts and holds Shift
    // and a drag, then A's END arrives. B's state must survive; only B's own
    // END releases it.
    var rPosted: [CGEvent] = []
    var rPreflights = 0
    let r = InputHelper(preflight: { rPreflights += 1; return true },
                        postEvent: { rPosted.append($0) },
                        mouseLocation: { CGPoint(x: 10, y: 10) },
                        statusURL: nil)
    _ = r.handle(type: MRI1Session.start, payload: sid(7))          // A
    r.connectionClosed()                                             // MRI1 socket drop
    check(r.activeSessions.isEmpty, "(a) MRI1 socket drop forgets every session")
    _ = r.handle(type: MRI1Session.start, payload: sid(8))          // B
    _ = r.handle(type: 0x10, payload: [1, 0, 56])                   // B: Shift down
    _ = r.handle(type: 0x21, payload: [0, 1])                       // B: drag starts
    let rBefore = rPosted.count
    _ = r.handle(type: MRI1Session.end, payload: sid(7))            // stale END from A
    check(r.activeSessions == [8] && r.shiftHeld && r.leftButtonHeld && rPosted.count == rBefore,
          "(a) stale END from before the drop keeps B's Shift and drag")
    _ = r.handle(type: MRI1Session.end, payload: sid(8))
    check(r.activeSessions.isEmpty && !r.anyHeld && rPosted.count == rBefore + 2,
          "(a) B's own END releases Shift and the drag")
    // Same, with the control service re-announcing A after the reconnect.
    _ = r.handle(type: MRI1Session.start, payload: sid(7))
    r.connectionClosed()
    let pfBefore = rPreflights
    _ = r.handle(type: MRI1Session.start, payload: sid(7))          // re-announced A
    _ = r.handle(type: MRI1Session.start, payload: sid(8))          // B
    check(rPreflights == pfBefore + 2, "(a) re-announce after reconnect: one preflight per live session")
    _ = r.handle(type: 0x10, payload: [1, 0, 56])
    _ = r.handle(type: 0x21, payload: [0, 1])
    let rBefore2 = rPosted.count
    _ = r.handle(type: MRI1Session.end, payload: sid(7))
    check(r.activeSessions == [8] && r.shiftHeld && r.leftButtonHeld && rPosted.count == rBefore2,
          "(a) re-announced A ends: B's Shift and drag kept")
    _ = r.handle(type: MRI1Session.end, payload: sid(8))
    check(r.activeSessions.isEmpty && !r.anyHeld, "(a) last live session ends: released")
    // (b) helper side: a START that arrives late (helper was down at the
    // first input) still runs exactly one preflight.
    var lPreflights = 0
    let late = InputHelper(preflight: { lPreflights += 1; return true }, postEvent: { _ in },
                           mouseLocation: { .zero }, statusURL: nil)
    _ = late.handle(type: MRI1Session.start, payload: sid(3))
    for _ in 0..<20 { _ = late.handle(type: 0x20, payload: [0, 1, 0, 1]) }
    _ = late.handle(type: MRI1Session.end, payload: sid(3))
    check(lPreflights == 1 && late.lastStatus.contains("activeSessions=0 clientClosed=true"),
          "(b) late START: one preflight, END closes the session")

    // Mouse button flags and the per-button log (recording postEvent and log).
    var bPosted: [CGEvent] = []
    var bLog: [String] = []
    let bh = InputHelper(preflight: { true }, postEvent: { bPosted.append($0) },
                         mouseLocation: { CGPoint(x: 10, y: 10) }, statusURL: nil,
                         log: { bLog.append($0) }, debug: true)
    let modMask: CGEventFlags = [.maskControl, .maskAlternate, .maskCommand, .maskShift]
    _ = bh.handle(type: MRI1Session.start, payload: sid(1))
    _ = bh.handle(type: 0x10, payload: [1, 0, 59])                 // Control down
    _ = bh.handle(type: 0x25, payload: [0, 1, 1])                  // left down, clickState 1
    check(bPosted.last?.type == .leftMouseDown && bPosted.last?.flags.intersection(modMask) == .maskControl,
          "left click while viewer holds Control carries Control only")
    check(bLog.last == "button=left down flags=0x40000 clickState=1 source=viewer",
          "button log line for left down (\(bLog.last ?? "none"))")
    _ = bh.handle(type: 0x25, payload: [0, 0, 1])                  // left up
    _ = bh.handle(type: 0x10, payload: [0, 0, 59])                 // Control up
    _ = bh.handle(type: 0x25, payload: [0, 1, 2])                  // left down, double click
    check(bPosted.last?.type == .leftMouseDown && bPosted.last?.flags.intersection(modMask) == [],
          "left click after Control up carries no modifier")
    check(bPosted.last?.getIntegerValueField(.mouseEventClickState) == 2, "click state 2 kept on a double click")
    check(bLog.last == "button=left down flags=0x0 clickState=2 source=viewer",
          "button log line for double-click down (\(bLog.last ?? "none"))")
    _ = bh.handle(type: 0x25, payload: [0, 0, 2])
    _ = bh.handle(type: 0x21, payload: [1, 1])                     // right down
    _ = bh.handle(type: 0x21, payload: [1, 0])                     // right up
    check(bLog.suffix(2) == ["button=right down flags=0x0 clickState=1 source=viewer",
                             "button=right up flags=0x0 clickState=1 source=viewer"],
          "one log line per right down and up")
    check(bLog.count == 6, "six button lines for six button events (got \(bLog.count))")
    check(!bLog.joined().contains("key"), "button log carries no key codes")

    // MRI1 socket drop while Control and the left button are held: the ups
    // are posted, not just forgotten.
    _ = bh.handle(type: 0x10, payload: [1, 0, 59])
    _ = bh.handle(type: 0x25, payload: [0, 1, 1])
    let cBefore = bPosted.count
    bh.connectionClosed()
    let released = Array(bPosted[cBefore...])
    check(released.count == 2
          // a modifier key-up is created as flagsChanged
          && (released[0].type == .flagsChanged || released[0].type == .keyUp)
          && released[0].getIntegerValueField(.keyboardEventKeycode) == 59
          && released[0].flags.intersection(modMask) == []
          && released[1].type == .leftMouseUp && released[1].flags.intersection(modMask) == [],
          "connectionClosed posts Control key-up and left button-up (posted \(released.map { "\($0.type.rawValue)/\($0.getIntegerValueField(.keyboardEventKeycode))/0x\(String($0.flags.rawValue, radix: 16))" }))")
    check(!bh.anyHeld && bh.activeSessions.isEmpty, "connectionClosed leaves nothing held")
    check(bLog.last == "button=left up flags=0x0 clickState=1 source=release reason=connection_closed",
          "release logged with its reason (\(bLog.last ?? "none"))")
    let cAfter = bPosted.count
    bh.connectionClosed()
    check(bPosted.count == cAfter, "connectionClosed with nothing held posts nothing")
    check(ButtonLog.timestamp(Date(timeIntervalSince1970: 1_794_624_440.123)).hasSuffix(".123Z"),
          "log timestamp is UTC with milliseconds (\(ButtonLog.timestamp(Date(timeIntervalSince1970: 1_794_624_440.123))))")

    // Debug mode gate: JERISLINK_DEBUG=1 only. Default (debug off): the same
    // clicks and a release post their events but log no button lines.
    check(!DebugMode.enabled([:]), "debug mode off without JERISLINK_DEBUG")
    check(DebugMode.enabled(["JERISLINK_DEBUG": "1"]), "debug mode on with JERISLINK_DEBUG=1")
    check(!DebugMode.enabled(["JERISLINK_DEBUG": "0"]) && !DebugMode.enabled(["JERISLINK_DEBUG": "true"]),
          "debug mode off for any value other than 1")
    var qPosted: [CGEvent] = []
    var qLog: [String] = []
    let qh = InputHelper(preflight: { true }, postEvent: { qPosted.append($0) },
                         mouseLocation: { CGPoint(x: 10, y: 10) }, statusURL: nil,
                         log: { qLog.append($0) }, debug: false)
    _ = qh.handle(type: MRI1Session.start, payload: sid(1))
    _ = qh.handle(type: 0x25, payload: [0, 1, 1])                  // left down
    _ = qh.handle(type: 0x25, payload: [0, 0, 1])                  // left up
    _ = qh.handle(type: 0x21, payload: [1, 1])                     // right down
    _ = qh.handle(type: 0x21, payload: [1, 0])                     // right up
    _ = qh.handle(type: 0x25, payload: [0, 1, 1])                  // left down, then drop
    qh.connectionClosed()
    check(qPosted.filter { [.leftMouseDown, .leftMouseUp, .rightMouseDown, .rightMouseUp].contains($0.type) }.count == 6,
          "debug off: all six button events still posted (got \(qPosted.count))")
    check(qLog.isEmpty, "debug off: no button log lines (got \(qLog.count))")
    print("input helper debug mode: \(DebugMode.current ? "on" : "off")")

    // MRI1 0x60 FORCE_QUIT_OPEN: shortcut matcher and session gating.
    check(ForceQuitMenu.isForceQuitShortcut(cmdChar: "\u{1b}", virtualKey: nil, glyph: nil, modifiers: 2), "Cmd+Opt+Esc by char")
    check(ForceQuitMenu.isForceQuitShortcut(cmdChar: nil, virtualKey: 53, glyph: nil, modifiers: 2), "Cmd+Opt+Esc by virtual key")
    check(ForceQuitMenu.isForceQuitShortcut(cmdChar: nil, virtualKey: nil, glyph: 27, modifiers: 2), "Cmd+Opt+Esc by glyph")
    check(!ForceQuitMenu.isForceQuitShortcut(cmdChar: "\u{1b}", virtualKey: 53, glyph: 27, modifiers: 0), "Cmd+Esc is not Force Quit")
    check(!ForceQuitMenu.isForceQuitShortcut(cmdChar: "\u{1b}", virtualKey: 53, glyph: 27, modifiers: 3), "Shift+Cmd+Opt+Esc is not Force Quit")
    check(!ForceQuitMenu.isForceQuitShortcut(cmdChar: "Q", virtualKey: 12, glyph: nil, modifiers: 2), "Cmd+Opt+Q is not Force Quit")
    check(!ForceQuitMenu.isForceQuitShortcut(cmdChar: nil, virtualKey: nil, glyph: nil, modifiers: nil), "item without shortcut")
    var fqOpens = 0
    var fqPosted: [CGEvent] = []
    let fq = InputHelper(preflight: { true }, postEvent: { fqPosted.append($0) },
                         mouseLocation: { CGPoint(x: 10, y: 10) }, statusURL: nil,
                         openForceQuit: { fqOpens += 1 })
    _ = fq.handle(type: ForceQuitMenu.type, payload: [])
    check(fqOpens == 0, "FORCE_QUIT_OPEN without a session is ignored")
    _ = fq.handle(type: MRI1Session.start, payload: sid(9))
    _ = fq.handle(type: ForceQuitMenu.type, payload: [1])
    check(fqOpens == 0, "FORCE_QUIT_OPEN with a payload is ignored")
    _ = fq.handle(type: ForceQuitMenu.type, payload: [])
    check(fqOpens == 1 && fq.forceQuitRequests == 1 && fqPosted.isEmpty, "FORCE_QUIT_OPEN in a session opens once, posts no events")
    _ = fq.handle(type: MRI1Session.end, payload: sid(9))
    _ = fq.handle(type: ForceQuitMenu.type, payload: [])
    check(fqOpens == 1, "FORCE_QUIT_OPEN after the session ends is ignored")

    // MRI1 POINTER_AT (0x26): a button or scroll is posted where the viewer
    // made it, also when a late relayed move went in between. The cursor
    // stand-in follows every posted mouse event, as the real cursor does.
    // P and Q are ControlServiceSelfTest.pointerP and pointerQ.
    let pinBounds = CGRect(x: 0, y: 0, width: 1920, height: 1080)
    let pBytes: [UInt8] = [0x40, 0x00, 0x80, 0x00]
    let qBytes: [UInt8] = [0xc0, 0x00, 0x20, 0x00]
    func spot(_ b: [UInt8]) -> CGPoint {
        let fx = CGFloat(UInt16(b[0]) << 8 | UInt16(b[1])) / 65535.0
        let fy = CGFloat(UInt16(b[2]) << 8 | UInt16(b[3])) / 65535.0
        return CGPoint(x: fx * (pinBounds.width - 1), y: fy * (pinBounds.height - 1))
    }
    let pinP = spot(pBytes), pinQ = spot(qBytes)
    func near(_ a: CGPoint?, _ b: CGPoint) -> Bool {
        guard let a else { return false }
        return abs(a.x - b.x) < 0.01 && abs(a.y - b.y) < 0.01
    }
    // `cursor`: where the cursor stand-in was when the event was posted.
    struct Posted { let type: CGEventType; let at: CGPoint; let cursor: CGPoint }
    let pointerTypes: [CGEventType] = [.mouseMoved, .leftMouseDragged, .rightMouseDragged, .leftMouseDown, .leftMouseUp,
                                       .rightMouseDown, .rightMouseUp, .otherMouseDown, .otherMouseUp]
    // Type 0xff in a stream is not MRI1: it moves the cursor stand-in the
    // way the Mac's own mouse does, without the helper posting anything.
    let handMove: UInt8 = 0xff
    func replay(_ stream: [(UInt8, [UInt8])]) -> [Posted] {
        var out: [Posted] = []
        var cursor = CGPoint(x: 3, y: 3)
        let r = InputHelper(preflight: { true },
                            postEvent: { e in
                                guard e.type != .keyDown, e.type != .keyUp, e.type != .flagsChanged else { return }
                                out.append(Posted(type: e.type, at: e.location, cursor: cursor))
                                if pointerTypes.contains(e.type) { cursor = e.location }
                            },
                            mouseLocation: { cursor }, statusURL: nil, debug: false,
                            readDisplayBounds: { pinBounds })
        for (type, payload) in stream {
            if type == handMove { cursor = spot(payload); continue }
            _ = r.handle(type: type, payload: payload)
        }
        return out
    }
    func show(_ events: [Posted]) -> String {
        events.map { "\($0.type.rawValue)@\(Int($0.at.x)),\(Int($0.at.y))" }.joined(separator: " ")
    }
    let lateStream: [(UInt8, [UInt8])] = [
        (MRI1Session.start, sid(21)),
        (0x24, pBytes), (0x24, qBytes), (MRI1Pointer.at, pBytes), (0x25, [0, 1, 1]),
        (0x24, pBytes), (0x24, qBytes), (MRI1Pointer.at, pBytes), (0x25, [0, 0, 1]),
        (0x24, pBytes), (0x24, qBytes), (MRI1Pointer.at, pBytes), (0x22, [0, 0, 0xff, 0xf6]),
    ]
    let lateRun = replay(lateStream)
    let lateTypes: [CGEventType] = [.mouseMoved, .mouseMoved, .mouseMoved, .leftMouseDown,
                                    .leftMouseDragged, .leftMouseDragged, .leftMouseDragged, .leftMouseUp,
                                    .mouseMoved, .mouseMoved, .mouseMoved, .scrollWheel]
    check(lateRun.map(\.type) == lateTypes, "POINTER_AT after a late move: back to P, then the press, release, scroll (got \(show(lateRun)))")
    let hitTypes: [CGEventType] = [.leftMouseDown, .leftMouseUp, .scrollWheel]
    let lateHits = lateRun.filter { hitTypes.contains($0.type) }
    check(lateHits.count == 3 && lateHits.allSatisfy { near($0.at, pinP) },
          "POINTER_AT after a late move to Q: press, release and scroll land at P (got \(show(lateHits)))")
    // The same stream without POINTER_AT, as an older control service sends
    // it: the press lands at Q. This is what the checks above guard against.
    let bare = replay(lateStream.filter { $0.0 != MRI1Pointer.at })
    check(near(bare.first { $0.type == .leftMouseDown }?.at, pinQ),
          "without POINTER_AT the press lands at the late Q (the old behaviour; got \(show(bare)))")
    // Relay refused: no relayed move at all. The pin equals the last move,
    // so no extra event is posted.
    let refused = replay([(MRI1Session.start, sid(22)),
                          (0x24, pBytes), (MRI1Pointer.at, pBytes), (0x25, [0, 1, 1]),
                          (0x24, pBytes), (MRI1Pointer.at, pBytes), (0x25, [0, 0, 1])])
    check(refused.map(\.type) == [.mouseMoved, .leftMouseDown, .leftMouseDragged, .leftMouseUp]
          && refused.allSatisfy { near($0.at, pinP) },
          "POINTER_AT with the relay refused: one move per 0x24, press and release at P, nothing extra (got \(show(refused)))")
    // One message only; a bad payload pins nothing.
    let oneShot = replay([(MRI1Session.start, sid(23)), (0x24, qBytes), (MRI1Pointer.at, pBytes),
                          (0x10, [1, 0, 56]), (0x21, [0, 1])])
    check(oneShot.last?.type == .leftMouseDown && near(oneShot.last?.at, pinQ),
          "POINTER_AT pins the next message only (got \(show(oneShot)))")
    let badPin = replay([(MRI1Session.start, sid(24)), (0x24, qBytes), (MRI1Pointer.at, [0x40, 0x00]), (0x21, [0, 1])])
    check(badPin.map(\.type) == [.mouseMoved, .leftMouseDown] && near(badPin.last?.at, pinQ),
          "a POINTER_AT with a bad payload pins nothing (got \(show(badPin)))")
    // #115 review r2, item 1: wheel notches, each behind its own 0x24 P and
    // POINTER_AT P (as the control service hands on a viewer's notch). In
    // between, a late relayed move Q, or the Mac's own mouse moving the
    // cursor to Q (nothing posted, so the helper's last move is still P).
    // Every notch is posted at P with the cursor at P.
    let notch: (UInt8, [UInt8]) = (0x22, [0, 0, 0, 120])
    let notchRun = replay([(MRI1Session.start, sid(25)),
                           (0x24, pBytes), (MRI1Pointer.at, pBytes), notch,
                           (0x24, qBytes),
                           (0x24, pBytes), (MRI1Pointer.at, pBytes), notch,
                           (handMove, qBytes),
                           (0x24, pBytes), (MRI1Pointer.at, pBytes), notch])
    let notchTypes: [CGEventType] = [.mouseMoved, .scrollWheel, .mouseMoved, .mouseMoved, .scrollWheel, .mouseMoved, .scrollWheel]
    let notches = notchRun.filter { $0.type == .scrollWheel }
    let notchesAtP = notches.count == 3 && notches.allSatisfy { near($0.at, pinP) && near($0.cursor, pinP) }
    check(notchRun.map(\.type) == notchTypes && notchesAtP,
          "wheel notches behind 0x24 P: each lands at P with the cursor at P, after a late move or a hand move to Q (got \(show(notchRun)))")
    // The same notches pinned but without their own 0x24 (a viewer that put
    // the position in front of the first notch only): after the hand move the
    // helper posts no move, so the cursor is left at Q under the notch.
    let pinOnly = replay([(MRI1Session.start, sid(26)),
                          (0x24, pBytes), (MRI1Pointer.at, pBytes), notch,
                          (handMove, qBytes),
                          (MRI1Pointer.at, pBytes), notch])
    check(near(pinOnly.last?.cursor, pinQ),
          "a notch pinned without its own 0x24 after a hand move: the cursor stays at Q (the case the 0x24 per notch fixes; got \(show(pinOnly)))")

    // The helper streams the host self-test recorded through the real
    // ControlService (JERISLINK_SELFTEST_MRI1_DIR, set in CI for both).
    if let dir = ProcessInfo.processInfo.environment["JERISLINK_SELFTEST_MRI1_DIR"], !dir.isEmpty {
        for (name, hits) in [("relay-refused", 2), ("late-relay-move", 5)] {
            guard let data = FileManager.default.contents(atPath: dir + "/" + name + ".mri1") else {
                check(false, "replay: \(name).mri1 from the host self-test is there")
                continue
            }
            let bytes = [UInt8](data)
            var stream: [(UInt8, [UInt8])] = []
            var i = 0
            while i + 8 <= bytes.count, bytes[i] == 0x4d, bytes[i + 1] == 0x52, bytes[i + 2] == 0x49, bytes[i + 3] == 0x31 {
                let n = Int(bytes[i + 6]) << 8 | Int(bytes[i + 7])
                guard i + 8 + n <= bytes.count else { break }
                stream.append((bytes[i + 5], Array(bytes[(i + 8)..<(i + 8 + n)])))
                i += 8 + n
            }
            check(i == bytes.count && !stream.isEmpty, "replay: \(name).mri1 parses (\(stream.count) messages)")
            let got = replay(stream)
            let left = got.filter { hitTypes.contains($0.type) }
            check(left.count == hits && left.allSatisfy { near($0.at, pinP) },
                  "replay \(name): every left press, release and scroll lands at P (got \(show(left)))")
            if name == "late-relay-move" {
                let old = replay(stream.filter { $0.0 != MRI1Pointer.at })
                check(near(old.first { $0.type == .leftMouseDown }?.at, pinQ),
                      "replay \(name) without POINTER_AT: the press lands at Q (got \(show(old)))")
            }
            print("input helper replay \(name): \(stream.count) messages, \(left.count) presses/releases/scrolls checked at P")
        }
    }

    print(ok ? "input helper self-test: ok" : "input helper self-test: FAILED")
    return ok
}

if CommandLine.arguments.contains("--self-test") {
    exit(inputHelperSelfTest() ? 0 : 1)
}

if CommandLine.arguments.contains("--version") {
    let version = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "dev"
    print("JerisLink Input Helper v\(version)")
    exit(0)
}

if CommandLine.arguments.contains("--release-modifiers") {
    let modifiers: [CGKeyCode] = [59, 58, 55, 56]
    let allowed = CGPreflightPostEventAccess()
    if allowed {
        for key in modifiers {
            if let e = CGEvent(keyboardEventSource: nil, virtualKey: key, keyDown: false) {
                e.flags = []
                e.post(tap: .cghidEventTap)
            }
        }
        usleep(100_000)
    }
    let flags = CGEventSource.flagsState(.combinedSessionState)
    print("releaseModifiers postEvent=\(allowed) flags=0x\(String(flags.rawValue, radix: 16)) control=\(CGEventSource.keyState(.combinedSessionState, key: 59))")
    exit(allowed ? 0 : 5)
}

if CommandLine.arguments.contains("--request-post-event-access") {
    let before = CGPreflightPostEventAccess()
    let result = CGRequestPostEventAccess()
    let after = CGPreflightPostEventAccess()
    let dir = FileManager.default.homeDirectoryForCurrentUser
        .appendingPathComponent("Library/Application Support/JerisLink", isDirectory: true)
    try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    let line = "request before=\(before) result=\(result) after=\(after)\n"
    try? line.write(to: dir.appendingPathComponent("input-helper-request.txt"), atomically: true, encoding: .utf8)
    print(line, terminator: "")
    exit(result ? 0 : 4)
}

// The helper is its own launchd agent, so this request is attributed to the
// helper's code identity (Accessibility), not to JerisLink.app.
if !CGPreflightPostEventAccess() {
    _ = CGRequestPostEventAccess()
}

do {
    try InputHelper().run()
} catch {
    try? "fatal=\(error)\n".write(to: statusDirURL.appendingPathComponent("input-helper-status.txt"), atomically: true, encoding: .utf8)
    exit(1)
}
