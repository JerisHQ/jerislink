// Temporary, for this branch's CI only, never merged.
//
// Whether a process hears that another one changed the main display's mode:
// through CoreGraphics' callback, and in the mode it reads afterwards. The
// main run loop runs as in the host, under an async main.
//
//   listen plain | load | app <seconds>     load: NSApplicationLoad, app: NSApplication.shared
//
//   swiftc -parse-as-library listen.swift -o listen
import AppKit
import CoreGraphics

let began = Date()
func say(_ text: String) { print("\(String(format: "%5.2f", Date().timeIntervalSince(began))) s  \(text)") }
func mode() -> String {
    let main = CGMainDisplayID()
    let bounds = CGDisplayBounds(main).size
    guard let mode = CGDisplayCopyDisplayMode(main) else { return "display \(main): no mode" }
    return "display \(main): mode \(mode.pixelWidth)x\(mode.pixelHeight), bounds \(Int(bounds.width))x\(Int(bounds.height))"
}

@main struct Listen {
    static func main() async {
        setvbuf(stdout, nil, _IOLBF, 0)
        let kind = CommandLine.arguments[1], seconds = Double(CommandLine.arguments[2])!
        await MainActor.run {
            // Not in the Swift interface of every SDK, so it is looked up by name.
            if kind == "load", let load = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "NSApplicationLoad") {
                say("NSApplicationLoad: \(unsafeBitCast(load, to: (@convention(c) () -> Bool).self)())")
            }
            if kind == "app" { NSApplication.shared.setActivationPolicy(.accessory) }
        }
        let result = CGDisplayRegisterReconfigurationCallback({ display, flags, _ in
            say("callback: display \(display), flags 0x\(String(flags.rawValue, radix: 16))\(Thread.isMainThread ? "" : ", not on the main thread")")
        }, nil)
        say("registered: \(result == .success), \(mode())")
        var last = mode()
        while Date().timeIntervalSince(began) < seconds {
            try? await Task.sleep(for: .milliseconds(200))
            let now = mode()
            if now != last { say(now) }
            last = now
        }
        say("at the end \(last)")
    }
}
