// Temporary: something that moves, so that there is a picture to send.
import AppKit
@main struct Moving {
    @MainActor static func main() {
        let app = NSApplication.shared
        app.setActivationPolicy(.accessory)
        let window = NSWindow(contentRect: NSRect(x: 40, y: 120, width: 200, height: 120), styleMask: [.borderless], backing: .buffered, defer: false)
        window.level = .floating
        window.orderFrontRegardless()
        var n = 0
        Timer.scheduledTimer(withTimeInterval: 0.1, repeats: true) { _ in
            MainActor.assumeIsolated {
                n += 1
                window.backgroundColor = NSColor(hue: CGFloat(n % 50) / 50, saturation: 1, brightness: 1, alpha: 1)
                window.display()
            }
        }
        app.run()
    }
}
