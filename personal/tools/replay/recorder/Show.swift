import AppKit

/// Shows the test scenes one after another and records them.
@MainActor final class Show {
    /// Where to drag the window, as parts of the room there is. Not at the menu
    /// bar or a side of the screen: macOS tiles a window that is dropped there.
    static let targets: [(x: Double, y: Double)] = [
        (0.85, 0.65), (0.15, 0.25), (0.75, 0.12), (0.25, 0.75), (0.9, 0.35), (0.4, 0.9), (0.05, 0.5), (0.55, 0.15), (0.95, 0.8), (0.3, 0.3),
        (0.7, 0.55), (0.1, 0.85), (0.35, 0.1), (0.8, 0.45), (0.2, 0.6), (0.6, 0.15), (0.05, 0.7), (0.9, 0.2), (0.5, 0.75), (0.1, 0.1),
    ]
    private static let farEnough = 100.0        // points
    private static let labelHeight = 50.0
    private static let size = NSSize(width: 1100, height: 640)

    private let screen = NSScreen.screens[0].frame
    private let menuBar: Double
    private let room: CGRect                    // for the test windows: the menu bar, the label and the Dock stay free
    private let stream: [Int]
    private let recording: Recording
    private let backdrop: Backdrop
    private let behind: NSWindow
    private let dragged = StageWindow(DragContent(frame: NSRect(origin: .zero, size: DragContent.size)), title: "拖呢個視窗")
    private let stop: (_ why: String) -> Void
    private var front: StageWindow?
    private var capture: Capture?

    init(folder: URL, stop: @escaping (_ why: String) -> Void) throws {
        guard let mode = CGDisplayCopyDisplayMode(CGMainDisplayID()), mode.pixelWidth > 0 else { throw Problem("讀唔到螢幕大細。") }
        self.stop = stop
        let width = min(3840, mode.pixelWidth) & ~1
        stream = [width, Int((Double(width) * screen.height / screen.width).rounded()) & ~1]
        let visible = NSScreen.screens[0].visibleFrame
        menuBar = screen.maxY - visible.maxY
        room = CGRect(x: visible.minX, y: menuBar, width: visible.width, height: visible.height - Self.labelHeight)
        recording = try Recording(folder: folder, meta: Meta(
            kind: "capture", stream: stream, scale: Double(width) / screen.width, menuBar: menuBar,
            title: dragged.titleHeight, patches: Look.patches(screen.size),
            display: "\(mode.pixelWidth)x\(mode.pixelHeight), \(mode.refreshRate) Hz"))
        backdrop = Backdrop(frame: NSRect(origin: .zero, size: screen.size))
        backdrop.labelAt = CGPoint(x: room.midX, y: room.maxY + Self.labelHeight / 2)
        behind = NSWindow(contentRect: screen, styleMask: [.borderless], backing: .buffered, defer: false)
        behind.isReleasedWhenClosed = false
        behind.contentView = backdrop
    }

    /// The trial goes through every kind of scene too, only shorter.
    func run(trial: Bool) async throws {
        let brake = Brake(stop)
        defer {
            brake.disarm()
            front?.orderOut(nil)
            behind.orderOut(nil)
        }
        do {
            behind.orderFront(nil)
            NSApp.activate()
            try await pause(0.5)                // macOS has to list the window first
            guard NSApp.isActive else { throw Problem("第二個 app 喺前面，未開始錄。") }
            let recording = recording
            capture = try await Capture(size: stream, queue: recording.queue) {
                recording.frame($0, callback: $1, pixels: $2, rowBytes: $3)
            }
        } catch {
            try? recording.discard()
            throw error
        }
        do {
            try await drag(count: trial ? 2 : Self.targets.count)
            try await scroll(seconds: trial ? 3 : 20)
            if trial {
                try await type(.english, "試錄", keys: 25)
            } else {
                for (i, document) in Typist.Document.allCases.enumerated() { try await type(document, "打字 \(i + 1)/3") }
            }
            try await switchFilter(rounds: trial ? 2 : 20)
        } catch {
            await capture?.stop()
            try? recording.end(complete: false)
            try? recording.finish(complete: false)
            throw error
        }
        await capture?.stop()
        try recording.finish(complete: true)
    }

    // MARK: scenes

    private func drag(count: Int) async throws {
        present(dragged)
        try await begin("drag", "拖視窗", with: mark)
        let sampler = Sampler(window: CGWindowID(dragged.windowNumber), recording: recording)
        defer { sampler.stop() }
        var done = 0
        aim(done, of: count)
        for await distance in sampler.releases where distance >= Self.farEnough {
            let presses = sampler.presses
            try await pause(0.4)
            // Taken again at once: no telling where it would have come to rest.
            if sampler.presses != presses { continue }
            done += 1
            if done == count { break }
            aim(done, of: count)
        }
        try Task.checkCancellation()
        if done < count { throw Problem("兩分鐘冇人掂過測試視窗。") }
        backdrop.target = nil
        try recording.end(complete: true)
    }

    private func aim(_ i: Int, of count: Int) {
        let (x, y) = Self.targets[i]
        let size = dragged.frame.size
        let box = CGRect(x: (room.minX + x * (room.width - size.width)).rounded(),
                         y: (room.minY + y * (room.height - size.height)).rounded(),
                         width: size.width, height: size.height)
        backdrop.target = (i + 1, box)
        backdrop.label = "撳住標題列，將個視窗拖去綠色框\(i % 3 == 2 ? "，今次快啲" : "")（\(i + 1)/\(count)）"
        recording.event(Event(e: "target", n: i + 1, box: [box.minX, box.minY, box.width, box.height]))
    }

    private func scroll(seconds: Int) async throws {
        let reader = Reader(size: Self.size)
        present(StageWindow(reader, title: "捲動"))
        try await begin("scroll", "上下捲動呢份文件，有快有慢，\(seconds) 秒", storeEvery: 4)
        var started = false
        reader.scrolled = { [recording] y in
            started = true
            recording.event(Event(e: "scroll", y: y, view: Self.size.height))
        }
        for _ in 0 ..< 1200 where !started { try await pause(0.1) }
        if !started { throw Problem("兩分鐘冇人掂過測試視窗。") }
        try await pause(Double(seconds))
        try recording.end(complete: true)
    }

    private func type(_ document: Typist.Document, _ label: String, keys: Int = .max) async throws {
        let typist = try Typist(document, size: Self.size)
        let window = StageWindow(typist.view, title: document.rawValue)
        present(window)
        let corner = fromTop(window.contentRect(forFrameRect: window.frame)).origin
        let onScreen = { (box: [Double]) in [box[0] + corner.x, box[1] + corner.y] + box[2...] }
        let caret = onScreen(typist.place)
        try await begin("typing-\(document.rawValue)", "\(label)：自動打字，請唔好掂滑鼠同鍵盤",
                        with: Look.Patch(colour: Look.caret, x: caret[0] + Look.caretWidth / 2, y: caret[1] + caret[2] / 2))
        var last = ContinuousClock.now
        for (i, key) in typist.keys.prefix(keys).enumerated() {
            let due = last + .seconds(key.gap)
            var blink = last + .milliseconds(500)
            while blink < due {
                try await Task.sleep(until: blink, tolerance: .zero)
                typist.blink()
                blink += .milliseconds(500)
            }
            try await Task.sleep(until: due, tolerance: .zero)
            last = .now
            let time = now()
            let (before, after) = typist.press(key)
            recording.event(Event(e: "key", n: i + 1, key: key.name, before: onScreen(before), after: onScreen(after),
                                  field: onScreen(typist.field)), at: time)
            try check()
        }
        try await pause(1)
        try recording.end(complete: true)
    }

    private func switchFilter(rounds: Int) async throws {
        present(dragged)
        try await begin("filter", "測試緊畫面切換，請唔好掂滑鼠同鍵盤", with: mark)
        let with = try await Capture.filter()
        let without = try await Capture.filter(without: CGWindowID(dragged.windowNumber))
        backdrop.moving = true                  // so that there is always a new picture
        defer { backdrop.moving = false }
        for n in 1 ... 2 * rounds {
            let window = n % 2 == 0
            let next = ContinuousClock.now + .milliseconds(350)
            let place = fromTop(dragged.frame)
            recording.event(Event(e: "window", x: place.minX, y: place.minY, w: place.width, h: place.height))
            recording.event(Event(e: "filter", n: n, window: window))
            try await capture?.use(window ? with : without)
            try await Task.sleep(until: next, tolerance: .zero)
            try check()
        }
        try recording.end(complete: true)
    }

    // MARK: windows

    /// Puts a window in the middle of the room, in place of the one before.
    private func present(_ window: StageWindow) {
        if front !== window { front?.orderOut(nil) }
        front = window
        window.setFrameOrigin(NSPoint(x: (room.midX - window.frame.width / 2).rounded(),
                                      y: (screen.maxY - room.midY - window.frame.height / 2).rounded()))
        window.makeKeyAndOrderFront(nil)
    }

    private func fromTop(_ box: NSRect) -> CGRect {
        CGRect(x: box.minX, y: screen.maxY - box.maxY, width: box.width, height: box.height)
    }

    /// The middle of the drag window's square.
    private var mark: Look.Patch {
        let corner = fromTop(dragged.contentRect(forFrameRect: dragged.frame)).origin
        let half = Look.mark / 2
        return Look.Patch(colour: Look.magenta, x: corner.x + DragContent.mark.x + half, y: corner.y + DragContent.mark.y + half)
    }

    /// Starts a scene once its picture is the right one: the four patches of
    /// the backdrop, and one in the scene's own window. If it never is, or
    /// something stops the wait, nothing of this scene is kept.
    private func begin(_ name: String, _ label: String, storeEvery: Int = 1, with own: Look.Patch? = nil) async throws {
        try recording.begin(name, storeEvery: storeEvery)
        backdrop.label = label                  // a change, so that there is a new picture
        var wanted = Look.patches(screen.size)
        if let own { wanted.append(own) }
        do {
            for _ in 0 ..< 150 {
                wanted.removeAll(where: recording.shows)
                if wanted.isEmpty { return }
                try await pause(0.02)
            }
            throw Problem("錄到嘅畫面唔啱，呢段已經刪咗。之前錄好嘅冇郁過。")
        } catch {
            try recording.discard()
            throw error
        }
    }

    private func pause(_ seconds: Double) async throws {
        try await Task.sleep(for: .seconds(seconds))
        try check()
    }

    private func check() throws {
        if let problem = recording.problem ?? capture?.problem { throw Problem(problem) }
    }
}
