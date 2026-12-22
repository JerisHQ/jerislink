import Foundation
import Darwin

struct VideoSettingsAck {
    let status: UInt8
    let codec: UInt8
    let flags: UInt8
    let bitrateMbps: UInt16
    let framebufferWidth: UInt16
    let framebufferHeight: UInt16

    init(status: UInt8, codec: UInt8, flags: UInt8, bitrateMbps: UInt16,
         framebufferWidth: UInt16 = 0, framebufferHeight: UInt16 = 0) {
        self.status = status
        self.codec = codec
        self.flags = flags
        self.bitrateMbps = bitrateMbps
        self.framebufferWidth = framebufferWidth
        self.framebufferHeight = framebufferHeight
    }

    var payload: [UInt8] {
        [
            1,
            status,
            codec,
            flags,
            UInt8(bitrateMbps >> 8),
            UInt8(bitrateMbps & 0xff),
            UInt8(framebufferWidth >> 8),
            UInt8(framebufferWidth & 0xff),
            UInt8(framebufferHeight >> 8),
            UInt8(framebufferHeight & 0xff)
        ]
    }
}

/// Everything the video service reads from video-settings.plist. Each key falls
/// back to its default on its own, as the old video-watchdog.zsh did.
struct PersistedVideoSettings: Equatable {
    var codec = "h264"
    var bitrateMbps = 25
    var fps: Int32 = 60
    var keepDisplayAwake = false
    /// udpPaceMbps: missing = auto (UDPPacing.autoMbps), 0 = off, 1...1000 = Mbps.
    var udpPaceMbps: Int?
    var udpPaceBurstKB = UDPPacing.defaultBurstKB
    /// nack: missing = on. Off makes the host drop NACKs and leave ACK flag
    /// 0x20 clear, so the viewer falls back to keyframe requests only.
    var nack = true
    /// abr: missing = on. Off leaves ACK flag 0x40 clear, so the viewer sends
    /// no receiver reports and the bitrate stays at bitrateMbps (as before).
    var abr = true
    /// audio: missing = on. Off leaves ACK flag 0x80 clear, so the viewer never
    /// asks for MRA1 audio and the host never starts the audio capture.
    var audio = true
    /// maxEncodePixels: missing = the default ceiling
    /// (DisplayModeResolver.defaultMaxEncodePixels). It only lowers the ceiling:
    /// a viewer smaller than the Mac's display gets a smaller picture, which the
    /// encoder finishes sooner. EncodeLimit turns it into a size.
    var maxEncodePixels: Int?
    static let maxEncodePixelsRange = (1280 * 720)...DisplayModeResolver.defaultMaxEncodePixels

    /// What a video service that starts now adopts.
    var encodeLimit: EncodeLimit { EncodeLimit(lowerCap: maxEncodePixels) }

    /// Apple's ScreenCaptureKit 60 fps sample uses queueDepth 5. With depth 2 a
    /// BetterDisplay 4K virtual screen stops delivering frames after the first
    /// few (macOS 27.2). 30 fps keeps the low-latency depth 2.
    var captureQueueDepth: Int { fps == 60 ? 5 : 2 }

    init() {}

    init(dictionary dict: [String: Any]) {
        if let codec = dict["codec"] as? String, codec == "h264" || codec == "hevc" { self.codec = codec }
        if let bitrate = Self.int(dict["bitrateMbps"]), (4...100).contains(bitrate) { bitrateMbps = bitrate }
        if let fps = Self.int(dict["fps"]), fps == 30 || fps == 60 { self.fps = Int32(fps) }
        keepDisplayAwake = Self.bool(dict["keepDisplayAwake"]) ?? false
        if let pace = Self.int(dict["udpPaceMbps"]), (0...1000).contains(pace) { udpPaceMbps = pace }
        if let burst = Self.int(dict["udpPaceBurstKB"]), (2...1024).contains(burst) { udpPaceBurstKB = burst }
        nack = Self.bool(dict["nack"]) ?? true
        abr = Self.bool(dict["abr"]) ?? true
        audio = Self.bool(dict["audio"]) ?? true
        if let pixels = Self.wholeNumber(dict["maxEncodePixels"]), Self.maxEncodePixelsRange.contains(pixels) {
            maxEncodePixels = pixels
        }
    }

    var pacing: UDPPacing {
        UDPPacing(mbps: udpPaceMbps ?? UDPPacing.autoMbps(bitrateMbps: bitrateMbps),
                  burstBytes: udpPaceBurstKB * 1024)
    }

    static func load(from url: URL) -> PersistedVideoSettings {
        guard let data = try? Data(contentsOf: url),
              let object = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil),
              let dict = object as? [String: Any]
        else { return PersistedVideoSettings() }
        return PersistedVideoSettings(dictionary: dict)
    }

    var summary: String {
        "codec=\(codec) bitrate=\(bitrateMbps) Mbps fps=\(fps) captureQueueDepth=\(captureQueueDepth) keepDisplayAwake=\(keepDisplayAwake) \(pacing.summary) nack=\(nack ? "on" : "off") abr=\(abr ? "on" : "off") audio=\(audio ? "on" : "off")\(maxEncodePixels.map { " maxEncodePixels=\($0)" } ?? "")"
    }

    private static func isBool(_ n: NSNumber) -> Bool { CFGetTypeID(n) == CFBooleanGetTypeID() }

    private static func int(_ value: Any?) -> Int? {
        if let n = value as? NSNumber, !isBool(n) { return n.intValue }
        if let s = value as? String { return Int(s.trimmingCharacters(in: .whitespaces)) }
        return nil
    }

    /// Like `int`, but a number that is not whole is refused, not cut:
    /// 8294400.5 is above the limit, not 8294400.
    private static func wholeNumber(_ value: Any?) -> Int? {
        if let n = value as? NSNumber, !isBool(n) { return Int(exactly: n) }
        return int(value)
    }

    /// `<true/>`, `1`, "true" or "1" mean true, like the old watchdog.
    private static func bool(_ value: Any?) -> Bool? {
        if let n = value as? NSNumber { return isBool(n) ? n.boolValue : n.intValue == 1 }
        if let s = value as? String { return s == "true" || s == "1" }
        return nil
    }
}

final class VideoSettingsController: @unchecked Sendable {
    private let lock = NSLock()
    private let fileURL: URL
    private let hostExecutablePattern: String
    private let restartOverride: (() -> Bool)?
    private let mainDisplay: () -> (width: Int, height: Int)?

    static var defaultFileURL: URL {
        if let path = ProcessInfo.processInfo.environment["JERISLINK_VIDEO_SETTINGS"], !path.isEmpty {
            return URL(fileURLWithPath: path)
        }
        return FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/JerisLink", isDirectory: true)
            .appendingPathComponent("video-settings.plist")
    }

    /// `restart` replaces the launchd restart (self-test); it returns whether
    /// the video service was restarted. Setting
    /// JERISLINK_NO_VIDEO_RESTART=1 logs instead of restarting (private test hosts).
    /// `mainDisplay`: the main display's framebuffer size (self-test).
    init(fileURL: URL = VideoSettingsController.defaultFileURL, restart: (() -> Bool)? = nil,
         mainDisplay: @escaping () -> (width: Int, height: Int)? = VideoSettingsController.currentMainDisplaySize) {
        self.fileURL = fileURL
        self.restartOverride = restart
        self.mainDisplay = mainDisplay
        // Fallback for a video host started by hand from this executable.
        let executable = Bundle.main.executablePath ?? CommandLine.arguments[0]
        self.hostExecutablePattern = "^" + Self.extendedRegexEscaped(executable) + " --duration 86400( |$)"
    }

    /// ACK for a request that was not applied (not the configured viewer): the
    /// current persisted settings, status 0, flag 0x10 = ignored. Nothing is
    /// written and nothing restarts.
    func currentAck(ignored: Bool) -> VideoSettingsAck {
        let current: (codec: String, bitrateMbps: Int)
        lock.lock()
        current = readCurrent()
        lock.unlock()
        let (framebufferWidth, framebufferHeight) = negotiatedStreamSize(servedLimit())
        var flags: UInt8 = 0x02 // host HEVC
        if framebufferWidth > 0 && framebufferHeight > 0 { flags |= 0x08 }
        if ignored { flags |= 0x10 }
        if nackEnabled() { flags |= 0x20 } // host retransmits on NACK
        if abrEnabled() { flags |= 0x40 }  // host takes MRM1 0x42 receiver reports
        if audioEnabled() { flags |= 0x80 } // host sends MRA1 audio on MRM1 0x45
        return VideoSettingsAck(
            status: 0,
            codec: current.codec == "hevc" ? 2 : 1,
            flags: flags,
            bitrateMbps: UInt16(current.bitrateMbps),
            framebufferWidth: framebufferWidth,
            framebufferHeight: framebufferHeight
        )
    }

    /// remote_size in the ACK: the size the video service encodes, not the
    /// native framebuffer. Above the ceiling the stream is scaled down (for
    /// example 4352x2448 -> 3840x2160). A viewer that starts its H.264 decoder
    /// at the native size showed green where the smaller picture did not cover
    /// the decoder surface. Same rule as the video service: EncodeLimit.
    private func negotiatedStreamSize(_ limit: EncodeLimit) -> (width: UInt16, height: UInt16) {
        guard let display = mainDisplay() else { return (0, 0) }
        return Self.streamSizeForNegotiation(pixelWidth: display.width, pixelHeight: display.height, limit: limit)
    }

    static func currentMainDisplaySize() -> (width: Int, height: Int)? {
        guard let mode = try? DisplayModeResolver.currentMainDisplay() else { return nil }
        return (mode.pixelWidth, mode.pixelHeight)
    }

    static func streamSizeForNegotiation(pixelWidth: Int, pixelHeight: Int,
                                         limit: EncodeLimit = EncodeLimit()) -> (width: UInt16, height: UInt16) {
        guard pixelWidth > 0, pixelHeight > 0 else { return (0, 0) }
        let stream = limit.streamSize(width: pixelWidth, height: pixelHeight)
        guard stream.width > 0, stream.height > 0,
              stream.width <= Int(UInt16.max), stream.height <= Int(UInt16.max) else { return (0, 0) }
        return (UInt16(stream.width), UInt16(stream.height))
    }

    static func extendedRegexEscaped(_ text: String) -> String {
        var out = ""
        for ch in text {
            if "\\.[]()*+?{}|^$".contains(ch) { out.append("\\") }
            out.append(ch)
        }
        return out
    }

    /// Codec and bitrate persisted by the control service; h264 / 25 Mbps by default.
    static func readPersisted(from url: URL = defaultFileURL) -> (codec: String, bitrateMbps: Int) {
        let settings = PersistedVideoSettings.load(from: url)
        return (settings.codec, settings.bitrateMbps)
    }

    func apply(request payload: [UInt8]) -> VideoSettingsAck {
        guard payload.count == 6, payload[0] == 1 else {
            return VideoSettingsAck(status: 1, codec: 1, flags: 0, bitrateMbps: 25)
        }

        let requestedCodec = payload[1]
        let clientCaps = payload[2]
        let requestedBitrate = UInt16(payload[4]) << 8 | UInt16(payload[5])

        let clientH264 = (clientCaps & 0x01) != 0
        let clientHEVC = (clientCaps & 0x02) != 0
        // Caps 0x04: the viewer wants audio. Informational only; audio itself is
        // opted in per session by MRM1 0x45 on the video process (ACK flag 0x80).
        print("Video settings request client_audio=\((clientCaps & 0x04) != 0 ? "on" : "off")")
        guard clientH264 else {
            return VideoSettingsAck(status: 1, codec: 1, flags: 0, bitrateMbps: 25)
        }
        guard requestedCodec <= 2 else {
            return VideoSettingsAck(status: 1, codec: 1, flags: 0, bitrateMbps: 25)
        }
        if requestedBitrate != 0 && !(4...100).contains(requestedBitrate) {
            return VideoSettingsAck(status: 1, codec: 1, flags: 0, bitrateMbps: 25)
        }

        // v0.0.9.x Phase 1: the current JerisLink macOS Host has verified
        // VideoToolbox H.264 and HEVC encode paths. Client decoder capability
        // determines whether Auto may select HEVC.
        let hostHEVC = true
        let selectedCodec: UInt8
        var fallback = false
        switch requestedCodec {
        case 0: // Auto
            selectedCodec = (hostHEVC && clientHEVC) ? 2 : 1
        case 1: // H.264
            selectedCodec = 1
        case 2: // HEVC
            if hostHEVC && clientHEVC {
                selectedCodec = 2
            } else {
                selectedCodec = 1
                fallback = true
            }
        default:
            selectedCodec = 1
        }

        let selectedBitrate: UInt16
        if requestedBitrate == 0 {
            selectedBitrate = selectedCodec == 2 ? 18 : 25
        } else {
            selectedBitrate = requestedBitrate
        }

        let codecName = selectedCodec == 2 ? "hevc" : "h264"

        lock.lock()
        defer { lock.unlock() }

        do {
            let old = readCurrent()
            let changed = old.codec != codecName || old.bitrateMbps != Int(selectedBitrate)
            if changed {
                try persist(codec: codecName, bitrateMbps: Int(selectedBitrate))
            }

            // The video service that takes over after a restart reads the file;
            // without one, the running service keeps what it adopted.
            var restarted = false
            if changed {
                restarted = requestVideoRestart()
            } else {
                print("Video settings unchanged codec=\(codecName) bitrate_mbps=\(selectedBitrate); no restart")
            }
            let (framebufferWidth, framebufferHeight) = negotiatedStreamSize(restarted ? fileLimit() : servedLimit())

            var flags: UInt8 = 0
            if changed { flags |= 0x01 }
            if hostHEVC { flags |= 0x02 }
            if fallback { flags |= 0x04 }
            if framebufferWidth > 0 && framebufferHeight > 0 { flags |= 0x08 }
            if nackEnabled() { flags |= 0x20 }
            if abrEnabled() { flags |= 0x40 }
            if audioEnabled() { flags |= 0x80 }

            return VideoSettingsAck(
                status: 0,
                codec: selectedCodec,
                flags: flags,
                bitrateMbps: selectedBitrate,
                framebufferWidth: framebufferWidth,
                framebufferHeight: framebufferHeight
            )
        } catch {
            print("Video settings apply failed: \(error)")
            return VideoSettingsAck(status: 2, codec: 1, flags: hostHEVC ? 0x02 : 0, bitrateMbps: 25)
        }
    }

    private func readCurrent() -> (codec: String, bitrateMbps: Int) {
        Self.readPersisted(from: fileURL)
    }

    /// ACK flag 0x20: the video service answers MRM1 0x41 NACKs (plist `nack`).
    private func nackEnabled() -> Bool {
        PersistedVideoSettings.load(from: fileURL).nack
    }

    /// ACK flag 0x40: the video service runs ABR on MRM1 0x42 reports (plist `abr`).
    private func abrEnabled() -> Bool {
        PersistedVideoSettings.load(from: fileURL).abr
    }

    /// ACK flag 0x80: the video service streams MRA1 audio on MRM1 0x45 (plist `audio`).
    private func audioEnabled() -> Bool {
        PersistedVideoSettings.load(from: fileURL).audio
    }

    /// What the next video service will adopt.
    private func fileLimit() -> EncodeLimit {
        PersistedVideoSettings.load(from: fileURL).encodeLimit
    }

    /// What the running video service adopted when it started. The file may have
    /// changed since; it only counts while no video service runs, because the
    /// next one will read it.
    private func servedLimit() -> EncodeLimit {
        let file = fileLimit()
        guard let adopted = VideoEncodeState.adopted(for: fileURL) else { return file }
        if adopted.lowerCap != file.lowerCap {
            print("Video settings maxEncodePixels changed in the file; the running video service keeps \(adopted.lowerCap.map(String.init) ?? "the default") until it restarts")
        }
        return adopted
    }

    private func persist(codec: String, bitrateMbps: Int) throws {
        let directory = fileURL.deletingLastPathComponent()
        try FileManager.default.createDirectory(
            at: directory,
            withIntermediateDirectories: true
        )
        // Keep keys this controller does not own (fps, keepDisplayAwake).
        var object: [String: Any] = [:]
        if let data = try? Data(contentsOf: fileURL),
           let existing = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil) as? [String: Any] {
            object = existing
        }
        object["version"] = 1
        object["codec"] = codec
        object["bitrateMbps"] = bitrateMbps
        let data = try PropertyListSerialization.data(
            fromPropertyList: object,
            format: .xml,
            options: 0
        )
        try data.write(to: fileURL, options: .atomic)
        print("Video settings persisted codec=\(codec) bitrate_mbps=\(bitrateMbps)")
    }

    /// Restarts the video host so it picks up the new settings. The video host
    /// normally runs as the launchd agent org.jeris.jerislink.agent.video, so
    /// `launchctl kickstart -k` stops it and launchd starts it again at once.
    /// A video host started by hand is stopped with pkill instead.
    /// False: nothing was restarted or stopped.
    private func requestVideoRestart() -> Bool {
        if let restartOverride { return restartOverride() }
        if ProcessInfo.processInfo.environment["JERISLINK_NO_VIDEO_RESTART"] == "1" {
            print("Video settings restart skipped (JERISLINK_NO_VIDEO_RESTART=1)")
            return false
        }
        let kickstart = Process()
        kickstart.executableURL = URL(fileURLWithPath: "/bin/launchctl")
        kickstart.arguments = ["kickstart", "-k", "gui/\(getuid())/\(JerisLinkAgents.videoLabel)"]
        kickstart.standardOutput = FileHandle.nullDevice
        kickstart.standardError = FileHandle.nullDevice
        if (try? kickstart.run()) != nil {
            kickstart.waitUntilExit()
            if kickstart.terminationStatus == 0 {
                print("Video settings restarted the video agent before ACK")
                return true
            }
        }
        let pattern = hostExecutablePattern
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/pkill")
        process.arguments = ["-TERM", "-f", pattern]
        do {
            try process.run()
            process.waitUntilExit()
            if process.terminationStatus == 0 {
                print("Video settings stopped current Host before ACK")
                return true
            }
            print("Video settings found no running Host to stop")
        } catch {
            print("Video settings restart request failed: \(error)")
        }
        return false
    }
}
