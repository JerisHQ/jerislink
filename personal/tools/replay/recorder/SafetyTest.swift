import AppKit
import os

/// What the recorder must not do: touch files it has not made, write past its
/// limits, look at the pointer when its own window is not being dragged, or go
/// on when it was told to stop, cannot write any more or is alone. And whether
/// its windows go where the analysis needs them. Part of the self-test.
@MainActor struct SafetyTest {
    let room: URL                               // a new folder; everything here happens in it

    private let files = FileManager.default
    private let meta = Meta(kind: "selftest", stream: [320, 200], scale: 1, menuBar: 0, title: 0, patches: [], display: "none")

    init(room: URL) { self.room = room }

    func run() throws {
        try files.createDirectory(at: room, withIntermediateDirectories: false)
        defer { try? files.removeItem(at: room) }
        try newFolder()
        try otherFiles()
        try deletion()
        try sizeLimit()
        try diskLimit()
        try pointer()
        try patience()
        try waiting()
        try stopping()
        try places()
    }

    private func check(_ what: String, _ passed: Bool) throws {
        guard passed else { throw Problem("not so: \(what)") }
        print("ok: \(what)")
    }

    // MARK: files

    private func newFolder() throws {
        let folder = room.appendingPathComponent("there")
        try files.createDirectory(at: folder, withIntermediateDirectories: false)
        try check("an empty folder that is there already is not used", refused { _ = try Recording(folder: folder, meta: meta) })
        try write("drag.pixels", in: folder)
        let before = try contents(folder)
        try check("nor one with files, and they stay as they are",
                  refused { _ = try Recording(folder: folder, meta: meta) } && contents(folder) == before)
        let link = room.appendingPathComponent("link")
        try files.createSymbolicLink(at: link, withDestinationURL: folder)
        try check("nor a link to one", refused { _ = try Recording(folder: link, meta: meta) } && contents(folder) == before)
    }

    private func otherFiles() throws {
        let folder = room.appendingPathComponent("shared")
        let recording = try Recording(folder: folder, meta: meta)
        for name in ["note.txt", "scroll.pixels", "filter.events.jsonl"] { try write(name, in: folder) }
        var others = try contents(folder)
        others["meta.json"] = nil
        try check("a scene does not write into a file that is there", refused { try recording.begin("scroll") })
        try recording.begin("filter")
        draw(on: recording)
        try check("nor does its end", refused { try recording.end(complete: true) })
        try recording.begin("drag")
        draw(on: recording)
        try recording.discard()
        try recording.finish(complete: false)
        try check("a recording that is given up takes only its own files along", contents(folder) == others)
    }

    private func deletion() throws {
        let list = room.appendingPathComponent("recordings")
        let away = room.appendingPathComponent("away")
        func folder(_ name: String) throws -> URL {
            let url = list.appendingPathComponent(name)
            try files.createDirectory(at: url, withIntermediateDirectories: true)
            return url
        }
        try finished(list.appendingPathComponent("1-finished"))
        let broken = try Recording(folder: list.appendingPathComponent("2-broken-off"), meta: meta)
        try broken.begin("drag")
        draw(on: broken)
        try finished(list.appendingPathComponent("3-with-a-note"))
        try write("note.txt", in: list.appendingPathComponent("3-with-a-note"))
        try finished(list.appendingPathComponent("4-with-a-link"))
        try write("note.txt", in: away, new: true)
        try files.createSymbolicLink(at: list.appendingPathComponent("4-with-a-link/scroll.pixels"),
                                     withDestinationURL: away.appendingPathComponent("note.txt"))
        try finished(away.appendingPathComponent("recording"))
        try files.createSymbolicLink(at: list.appendingPathComponent("link"), withDestinationURL: away.appendingPathComponent("recording"))
        try write("drag.pixels", in: folder("no-meta"))
        try write("meta.json", in: folder("no-json"))
        try write("meta.json", "{\"tool\": \"another\"}", in: folder("another-tool"))
        try write("drag.pixels", in: folder("another-tool"))
        try write("note.txt", in: list)

        let before = try contents(list)
        let outside = try contents(away)
        let ours = try Recording.ours(in: list)
        try check("only this app's own recordings are up for deletion",
                  ours.map(\.lastPathComponent) == ["1-finished", "2-broken-off", "3-with-a-note", "4-with-a-link"])
        for recording in ours { try Recording.remove(recording) }
        let kept = ["3-with-a-note", "3-with-a-note/note.txt", "4-with-a-link", "4-with-a-link/scroll.pixels", "another-tool",
                    "another-tool/drag.pixels", "another-tool/meta.json", "link", "no-json", "no-json/meta.json", "no-meta",
                    "no-meta/drag.pixels", "note.txt"]
        try check("everything else stays as it is", contents(list) == before.filter { kept.contains($0.key) } && contents(list).count == kept.count)
        try check("so does what a link leads to", contents(away) == outside)
        try check("nothing of ours is left", Recording.ours(in: list).isEmpty)
    }

    // MARK: limits

    private func sizeLimit() throws {
        let limits = Recording.Limits(most: 3 << 20, free: 0)
        let folder = room.appendingPathComponent("full")
        let recording = try finished(folder, limits: limits)
        try recording.begin("scroll")
        var drawn = 0
        while recording.problem == nil, drawn < 100 {
            draw(on: recording)
            drawn += 1
        }
        try recording.end(complete: true)
        try recording.finish(complete: true)
        let size = try contents(folder).values.reduce(0) { $0 + $1.count }
        try check("a recording ends below its limit, with every file counted (\(size) of \(limits.most) bytes)",
                  drawn < 100 && size <= limits.most && size > limits.most - 2 * Recording.spare)
        let frames = try lines(folder.appendingPathComponent("scroll.frames.jsonl"))
        let boxes = frames.last?["boxes"] as? [[Int]] ?? []
        let pixels = try Data(contentsOf: folder.appendingPathComponent("scroll.pixels")).count
        try check("its last scene can be read up to the last frame there was room for",
                  frames.count == drawn - 1 && boxes.last.map { $0[4] + $0[5] } == pixels)
        let scenes = try lines(folder.appendingPathComponent("meta.json"), whole: true).first?["scenes"] as? [[String: Any]] ?? []
        try check("and counts as incomplete", scenes.map { $0["complete"] as? Bool } == [true, false])

        let other = room.appendingPathComponent("lines")
        let long = try finished(other, limits: Recording.Limits(most: 2 << 20, free: 0))
        let before = try contents(other)
        try long.begin("scroll")
        for y in 0 ..< 60_000 { long.event(Event(e: "scroll", y: Double(y), view: 640)) }
        try check("a scene whose lines do not fit goes, the one before it stays",
                  refused { try long.end(complete: true) } && contents(other) == before)
    }

    private func diskLimit() throws {
        let disk = OSAllocatedUnfairLock(initialState: 1000)
        let limits = Recording.Limits(free: 1000, available: { _ in disk.withLock { $0 } })
        let folder = room.appendingPathComponent("disk")
        try check("no recording begins when the disk is full",
                  refused { _ = try Recording(folder: folder, meta: meta, limits: limits) } && !files.fileExists(atPath: folder.path))
        disk.withLock { $0 = 1 << 40 }
        let recording = try finished(folder, limits: limits)
        let before = try contents(folder)
        try recording.begin("scroll")
        draw(on: recording)
        let pixels = try contents(folder)["scroll.pixels"]
        disk.withLock { $0 = 1000 + Recording.spare + 128_000 }     // half a frame
        try check("so far there was room", recording.problem == nil)
        draw(on: recording)
        try check("a frame the disk has no room for is not written", recording.problem != nil && contents(folder)["scroll.pixels"] == pixels)
        disk.withLock { $0 = 1000 }
        try check("nor are the last files of its scene", refused { try recording.end(complete: true) } && contents(folder) == before)
    }

    // MARK: the pointer

    private func pointer() throws {
        var down = false
        var hand = CGPoint(x: 900, y: 500)
        var window = CGRect(x: 100, y: 100, width: 200, height: 80)
        var looks = 0
        var moves: [Event] = []                 // of the pointer, as written down
        var time: UInt64 = 0
        func follow() -> Follower {
            Follower(isDown: { down }, pointer: { looks += 1; return hand }, place: { window },
                     write: { event, _ in if event.e == "mouse" { moves.append(event) } })
        }
        var follower = follow()
        /// In 40 steps. The window goes along when it is told to.
        func move(_ far: Double, window along: Bool = false) -> Drag? {
            var drag: Drag?
            for _ in 0 ..< 40 {
                time += 1_000_000
                if let ended = follower.step(at: time) { drag = ended }
                hand.x += far / 40
                if along { window.origin.x += far / 40 }
            }
            return drag
        }

        _ = move(-80)
        try check("without a press nobody looks where the pointer is", looks == 0 && moves.isEmpty)
        down = true
        _ = move(-80)
        down = false
        _ = move(-80)
        try check("a press beside the window is looked at once and not written down", looks == 1 && moves.isEmpty && follower.presses == 0)
        hand = CGPoint(x: 150, y: 110)
        down = true
        _ = move(20)
        down = false
        try check("a press that does not move the window is not written down", move(20) == nil && moves.isEmpty && follower.presses == 1)
        for n in 1 ... 2 {
            (moves, looks) = ([], 0)
            hand = CGPoint(x: window.minX + 50, y: 110)
            let from = window
            down = true
            _ = move(120, window: true)
            down = false
            let drag = move(400)
            let way: [Double?] = (0 ... 40).map { from.minX + 50 + 3 * Double($0) }
            let button: [Bool?] = (0 ... 40).map { $0 < 40 }
            let written = moves.map(\.x) == way && moves.map(\.down) == button
            try check("drag \(n) of the window is written down from the press to the release, and no more", written && looks == 41)
            try check("it says from where to where, and how far", drag == Drag(from: from, to: window) && drag?.distance == 120)
        }
        (moves, looks) = ([], 0)
        hand = CGPoint(x: window.minX + 50, y: 110)
        down = true
        follower = follow()
        _ = move(80, window: true)
        try check("a button that was down before the start does not count", looks == 0 && moves.isEmpty)
    }

    // MARK: stopping

    /// On a made-up clock.
    private func patience() throws {
        var down = false
        var hand = CGPoint(x: 150, y: 110)
        let window = CGRect(x: 100, y: 100, width: 200, height: 80)
        var follower = Follower(isDown: { down }, pointer: { hand }, place: { window }, write: { _, _ in })
        func press(at second: UInt64) {
            for (i, pressed) in [false, true, false].enumerated() {
                down = pressed
                _ = follower.step(at: second * 1_000_000_000 + UInt64(i))
            }
        }
        func ends(at second: UInt64) -> Bool {
            let before = follower.isIdle(at: second * 1_000_000_000 - 1)
            let after = follower.isIdle(at: second * 1_000_000_000 + 1)
            return !before && after
        }
        _ = follower.step(at: 7_000_000_000)
        try check("two minutes without a hand on the window are enough", ends(at: 127))
        hand.x = 900
        press(at: 60)
        try check("a press beside it does not start them again", ends(at: 127))
        hand.x = 150
        press(at: 70)
        try check("a press on it does", ends(at: 190))
    }

    private func waiting() throws {
        let over = OSAllocatedUnfairLock(initialState: false)
        /// Whether somebody who waits for drags is let go.
        func ends(within seconds: Double, patience: UInt64 = 120_000_000_000,
                  after act: (Sampler, Task<Void, Never>) -> Void = { _, _ in }) -> Bool {
            let sampler = Sampler(until: { over.withLock { $0 } }) {
                Follower(patience: patience, isDown: { false }, pointer: { .zero }, place: { nil }, write: { _, _ in })
            }
            defer { sampler.stop() }
            let done = DispatchSemaphore(value: 0)
            let wait = Task.detached {
                for await _ in sampler.drags {}
                done.signal()
            }
            act(sampler, wait)
            return done.wait(timeout: .now() + seconds) == .success
        }
        try check("the wait for a drag goes on while nothing is wrong", !ends(within: 0.2))
        try check("it ends when nobody is there", ends(within: 5, patience: 50_000_000))
        try check("when the recording is over", ends(within: 5) { sampler, _ in sampler.stop() })
        try check("when it is told to stop", ends(within: 5) { _, wait in wait.cancel() })
        try check("and when the recording cannot go on", ends(within: 5) { _, _ in
            usleep(50_000)
            over.withLock { $0 = true }
        })
    }

    @MainActor private final class Stops { var count = 0 }

    private func stopping() throws {
        let stopped = Stops()
        func press(_ key: UInt16, _ text: String) {
            NSApp.sendEvent(NSEvent.keyEvent(
                with: .keyDown, location: .zero, modifierFlags: [], timestamp: 0, windowNumber: 0, context: nil,
                characters: text, charactersIgnoringModifiers: text, isARepeat: false, keyCode: key)!)
        }
        func escape() { press(53, "\u{1b}") }
        func tell(_ name: Notification.Name, _ object: AnyObject) {
            NotificationCenter.default.post(name: name, object: object)
            RunLoop.main.run(until: Date(timeIntervalSinceNow: 0.02))
        }
        let window = StageWindow(NSView(frame: NSRect(x: 0, y: 0, width: 40, height: 40)), title: "")
        var brakes: [Brake] = []                // kept, so that only what they were told ends them
        func arm() { brakes.append(Brake { _ in stopped.count += 1 }) }
        arm()
        press(0, "a")
        tell(NSWindow.didResignKeyNotification, NSWindow())
        try check("another key, or another window, does not stop a recording", stopped.count == 0)
        escape()
        escape()
        try check("Esc does, once", stopped.count == 1)
        arm()
        tell(NSApplication.didResignActiveNotification, NSApplication.shared)
        try check("so does another app in front", stopped.count == 2)
        arm()
        tell(NSWindow.didResignKeyNotification, window)
        try check("so does a keyboard that went somewhere else", stopped.count == 3)
        arm()
        brakes[3].disarm()
        escape()
        tell(NSApplication.didResignActiveNotification, NSApplication.shared)
        try check("after the recording none of them does anything", stopped.count == 3)
    }

    // MARK: the screen

    private func places() throws {
        let size = CGSize(width: DragContent.size.width, height: DragContent.size.height + 32)
        func fits(_ screen: CGRect, _ visible: CGRect) -> Bool {
            let room = Show.room(screen: screen, visible: visible)
            let window = Show.middle(of: room, size)
            let track = Show.track(beside: window)
            let patches = Look.patches(screen.size).map { CGRect(x: $0.x - 10, y: $0.y - 10, width: 20, height: 20) }
            return room.contains(window) && room.contains(track) && !window.intersects(track)
                && !patches.contains { $0.intersects(window) || $0.intersects(track) }
        }
        let screens = [(1008, 567), (1024, 640), (1280, 720), (1512, 982), (1920, 1080), (3840, 2160)].map {
            CGRect(x: 0, y: 0, width: $0.0, height: $0.1)
        }
        try check("the drag window has room on every screen, with the backdrop's moving square beside it", screens.allSatisfy {
            // A menu bar, and a Dock below, on the left or on the right. From the bottom left, as macOS has it.
            fits($0, CGRect(x: 0, y: 100, width: $0.width, height: $0.height - 124))
                && fits($0, CGRect(x: 100, y: 0, width: $0.width - 100, height: $0.height - 24))
                && fits($0, CGRect(x: 0, y: 0, width: $0.width - 100, height: $0.height - 24))
        })
        func seen(_ x: Double, _ y: Double) -> Bool {
            Show.isSeen(CGRect(origin: CGPoint(x: x, y: y), size: size), title: 32, on: screens[1].size)
        }
        try check("a drag counts as long as the window's square stays on the screen as a whole",
                  seen(-40, 100) && !seen(-41, 100) && seen(944, 100) && !seen(945, 100) && seen(100, 528) && !seen(100, 529))
    }

    // MARK: helpers

    private func refused(_ work: () throws -> Void) -> Bool {
        do {
            try work()
            return false
        } catch {
            return true
        }
    }

    private func write(_ name: String, _ text: String = "not ours", in folder: URL, new: Bool = false) throws {
        if new { try files.createDirectory(at: folder, withIntermediateDirectories: false) }
        try Data(text.utf8).write(to: folder.appendingPathComponent(name))
    }

    /// Everything in a folder and below it, links not followed down.
    private func contents(_ folder: URL) throws -> [String: Data] {
        var found: [String: Data] = [:]
        for name in try files.subpathsOfDirectory(atPath: folder.path) {
            found[name] = files.contents(atPath: folder.appendingPathComponent(name).path) ?? Data("a folder".utf8)
        }
        return found
    }

    private func lines(_ file: URL, whole: Bool = false) throws -> [[String: Any]] {
        let data = try Data(contentsOf: file)
        let parts = whole ? [data] : data.split(separator: UInt8(ascii: "\n"))
        return try parts.map { try JSONSerialization.jsonObject(with: $0) as? [String: Any] ?? [:] }
    }

    /// A recording with one finished scene.
    @discardableResult
    private func finished(_ folder: URL, limits: Recording.Limits = .init()) throws -> Recording {
        let recording = try Recording(folder: folder, meta: meta, limits: limits)
        try recording.begin("drag")
        draw(on: recording)
        try recording.end(complete: true)
        return recording
    }

    /// One frame of noise, which packing does not make smaller.
    private func draw(on recording: Recording) {
        let size = meta.stream[0] * meta.stream[1] * 4
        let noise = UnsafeMutableRawPointer.allocate(byteCount: size, alignment: 64)
        defer { noise.deallocate() }
        arc4random_buf(noise, size)
        recording.queue.sync {
            recording.frame(FrameInfo(shown: now(), dirty: [], content: []), callback: now(), pixels: noise, rowBytes: meta.stream[0] * 4)
        }
    }
}
