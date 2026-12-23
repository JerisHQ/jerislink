import AppKit

/// The app: a small window with the buttons, and the recordings folder.
@MainActor final class Director: NSObject, NSApplicationDelegate {
    private let recordings = Bundle.main.bundleURL.deletingLastPathComponent().appendingPathComponent("recordings")
    private let status = NSTextField(wrappingLabelWithString: "")
    private var window: NSWindow!
    private var work: Task<Void, Never>?
    private var why = ""                        // what stopped the recording

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.setActivationPolicy(.regular)
        NSApp.appearance = NSAppearance(named: .aqua)
        let menu = NSMenu()
        let item = menu.addItem(withTitle: "", action: nil, keyEquivalent: "")
        item.submenu = NSMenu()
        item.submenu!.addItem(withTitle: "結束", action: #selector(NSApplication.terminate), keyEquivalent: "q")
        NSApp.mainMenu = menu

        let about = NSTextField(wrappingLabelWithString: """
            淨係錄呢個 app 自己嘅測試視窗，錄影只留喺呢部 Mac。滑鼠位置只會喺你拖住測試視窗嗰陣記低。
            錄影約 7 分鐘：頭 2 分鐘要用滑鼠，之後會自己行。撳 Esc，或者轉去第二個 app，就會停。
            """)
        let stack = NSStackView(views: [
            about,
            NSButton(title: "1. 開「螢幕錄製」權限", target: self, action: #selector(askPermission)),
            NSButton(title: "2. 試錄（約 20 秒）", target: self, action: #selector(recordTrial)),
            NSButton(title: "3. 開始錄影", target: self, action: #selector(recordAll)),
            NSButton(title: "睇錄影檔案", target: self, action: #selector(showFiles)),
            NSButton(title: "刪除所有錄影…", target: self, action: #selector(deleteAll)),
            status,
        ])
        stack.orientation = .vertical
        stack.alignment = .leading
        stack.spacing = 14
        stack.edgeInsets = NSEdgeInsets(top: 24, left: 24, bottom: 24, right: 24)
        for label in [about, status] { label.preferredMaxLayoutWidth = 420 }
        window = NSWindow(contentRect: NSRect(x: 0, y: 0, width: 470, height: 360), styleMask: [.titled, .closable], backing: .buffered, defer: false)
        window.title = "JerisLink Replay Recorder"
        window.contentView = stack
        window.isReleasedWhenClosed = false
        window.center()
        say(CGPreflightScreenCaptureAccess() ? "有權限。可以試錄。" : "未有「螢幕錄製」權限。")
        window.makeKeyAndOrderFront(nil)
        NSApp.activate()
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ app: NSApplication) -> Bool { work == nil }

    private func say(_ text: String) { status.stringValue = text }

    @objc private func askPermission() {
        say(CGRequestScreenCaptureAccess() ? "有權限。可以試錄。" : "喺「系統設定」開咗權限之後，結束呢個 app 再開過。")
    }

    @objc private func recordTrial() { record(trial: true) }
    @objc private func recordAll() { record(trial: false) }

    private func record(trial: Bool) {
        guard work == nil else { return }
        guard CGPreflightScreenCaptureAccess() else { return say("未有「螢幕錄製」權限，先撳 1。") }
        let format = DateFormatter()
        format.locale = Locale(identifier: "en_US_POSIX")
        format.dateFormat = "yyyyMMdd-HHmmss"
        let folder = recordings.appendingPathComponent(format.string(from: Date()) + (trial ? "-trial" : ""))
        window.orderOut(nil)
        work = Task {
            let awake = ProcessInfo.processInfo.beginActivity(
                options: [.userInitiated, .latencyCritical, .idleDisplaySleepDisabled], reason: "recording")
            do {
                let show = try Show(folder: folder) { why in
                    self.why = why
                    self.work?.cancel()
                }
                try await show.run(trial: trial)
                say("\(trial ? "試錄成功" : "錄完")，檔案喺 \(folder.lastPathComponent)。")
            } catch is CancellationError {
                say("\(why)，已經停咗。呢次錄影唔完整。")
            } catch {
                say("停咗：\(error.localizedDescription)")
            }
            ProcessInfo.processInfo.endActivity(awake)
            work = nil
            window.makeKeyAndOrderFront(nil)
        }
    }

    @objc private func showFiles() {
        guard FileManager.default.fileExists(atPath: recordings.path) else { return say("未有錄影。") }
        NSWorkspace.shared.open(recordings)
    }

    @objc private func deleteAll() {
        guard work == nil else { return }
        guard FileManager.default.fileExists(atPath: recordings.path) else { return say("未有錄影。") }
        do {
            let ours = try Recording.ours(in: recordings)
            guard !ours.isEmpty else { return say("呢度冇呢個 app 錄嘅錄影。") }
            let alert = NSAlert()
            alert.messageText = "刪除呢個 app 錄嘅 \(ours.count) 次錄影？"
            alert.informativeText = "\(recordings.path)\n刪咗攞唔返。其他檔案會留低。"
            alert.addButton(withTitle: "取消")
            alert.addButton(withTitle: "刪除").hasDestructiveAction = true
            guard alert.runModal() == .alertSecondButtonReturn else { return }
            for recording in ours { try Recording.remove(recording) }
            let others = try FileManager.default.contentsOfDirectory(atPath: recordings.path)
            say("刪除咗 \(ours.count) 次錄影。" + (others.isEmpty ? "" : "留低咗其他檔案：\(others.sorted().joined(separator: "、"))"))
        } catch {
            say("刪除唔到：\(error.localizedDescription)")
        }
    }
}
