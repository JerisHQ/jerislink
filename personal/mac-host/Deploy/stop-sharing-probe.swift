// Temporary: which streams does macOS end, and what does it report, when somebody presses "Stop Sharing"?
import CoreMedia
import Foundation
import ScreenCaptureKit

final class Ear: NSObject, SCStreamDelegate, SCStreamOutput, @unchecked Sendable {
    let name: String
    private let lock = NSLock()
    private var n = 0
    init(_ name: String) { self.name = name }
    var count: Int { lock.lock(); defer { lock.unlock() }; return n }
    func stream(_ stream: SCStream, didStopWithError error: any Error) {
        let e = error as NSError
        say("REPORT stream=\(name) \(e.domain) \(e.code) \"\(e.localizedDescription)\"")
    }
    func stream(_ stream: SCStream, didOutputSampleBuffer b: CMSampleBuffer, of type: SCStreamOutputType) { lock.lock(); n += 1; lock.unlock() }
}
let began = Date()
func say(_ s: String) { print(String(format: "%6.2f", Date().timeIntervalSince(began)), s); fflush(stdout) }

@main struct Probe {
    static func main() async throws {
        let display = try await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: true).displays[0]
        func stream(_ ear: Ear, sound: Bool) throws -> SCStream {
            let c = SCStreamConfiguration()
            c.width = sound ? 2 : display.width
            c.height = sound ? 2 : display.height
            c.minimumFrameInterval = CMTime(value: 1, timescale: sound ? 1 : 30)
            c.capturesAudio = sound
            c.excludesCurrentProcessAudio = sound
            let s = SCStream(filter: SCContentFilter(display: display, excludingApplications: [], exceptingWindows: []), configuration: c, delegate: ear)
            try s.addStreamOutput(ear, type: .screen, sampleHandlerQueue: DispatchQueue(label: ear.name))
            if sound { try s.addStreamOutput(ear, type: .audio, sampleHandlerQueue: DispatchQueue(label: ear.name + "2")) }
            return s
        }
        let picture = Ear("picture"), sound = Ear("sound")
        let a = try stream(picture, sound: false), b = try stream(sound, sound: true)
        try await a.startCapture()
        try await b.startCapture()
        say("both run")
        for _ in 0..<60 {
            try await Task.sleep(for: .seconds(2))
            say("buffers picture=\(picture.count) sound=\(sound.count)")
        }
        _ = (a, b)
    }
}
