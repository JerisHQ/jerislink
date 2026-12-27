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
    /// captureAutoRecovery: missing = off. On starts the screen capture again
    /// after ScreenCaptureKit stopped it or did not start it, and waits for a
    /// display while there is none (CaptureRecovery).
    var captureAutoRecovery = false
    static let maxEncodePixelsRange = (1280 * 720)...DisplayModeResolver.defaultMaxEncodePixels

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
        captureAutoRecovery = dict["captureAutoRecovery"] != nil
        if captureAutoRecovery { nack = false }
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
        "codec=\(codec) bitrate=\(bitrateMbps) Mbps fps=\(fps) captureQueueDepth=\(captureQueueDepth) keepDisplayAwake=\(keepDisplayAwake) \(pacing.summary) nack=\(nack ? "on" : "off") abr=\(abr ? "on" : "off") audio=\(audio ? "on" : "off")\(maxEncodePixels.map { " maxEncodePixels=\($0)" } ?? "")\(captureAutoRecovery ? "" : " captureAutoRecovery=off")"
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
    private let bindIP: String?
    private let hostExecutablePattern: String
    private let restartOverride: (() -> Bool)?
    private let answerWithin: UInt64
    private let mainDisplay: () -> (width: Int, height: Int)?
    private let isLaunchdControl: Bool

    /// With maxEncodePixels in use an ACK waits for the video service that
    /// serves it, at most this long after the request came in (ns). The viewer
    /// waits 4000 ms for the answer when it starts and 1500 ms later on; the
    /// rest is for the network.
    static let defaultAnswerWithin: UInt64 = 1_200_000_000

    static var defaultFileURL: URL {
        if let path = ProcessInfo.processInfo.environment["JERISLINK_VIDEO_SETTINGS"], !path.isEmpty {
            return URL(fileURLWithPath: path)
        }
        return FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/JerisLink", isDirectory: true)
            .appendingPathComponent("video-settings.plist")
    }

    /// `bindIP`: the address of the control service this answers for. Its viewers
    /// get their pictures from the video service on the same address. nil: they
    /// do not come from a video service, so maxEncodePixels is not used.
    /// `restart` replaces the launchd restart (self-test); it returns whether
    /// the video service was restarted. Setting
    /// JERISLINK_NO_VIDEO_RESTART=1 logs instead of restarting (private test hosts).
    /// `answerWithin` (self-test), `mainDisplay`: the main display's framebuffer
    /// size (self-test). `isLaunchdControl`: this process is launchd's control
    /// agent, not one started by hand.
    init(fileURL: URL = VideoSettingsController.defaultFileURL, bindIP: String?, restart: (() -> Bool)? = nil,
         answerWithin: UInt64 = VideoSettingsController.defaultAnswerWithin,
         mainDisplay: @escaping () -> (width: Int, height: Int)? = VideoSettingsController.currentMainDisplaySize,
         isLaunchdControl: Bool = JerisLinkAgents.isAgent(JerisLinkAgents.controlLabel)) {
        self.fileURL = fileURL
        self.bindIP = bindIP
        self.restartOverride = restart
        self.answerWithin = answerWithin
        self.mainDisplay = mainDisplay
        self.isLaunchdControl = isLaunchdControl
        // Fallback for a video host started by hand from this executable.
        let executable = Bundle.main.executablePath ?? CommandLine.arguments[0]
        self.hostExecutablePattern = "^" + Self.extendedRegexEscaped(executable) + " --duration 86400( |$)"
    }

    /// ACK for a request that was not applied (not the configured viewer): the
    /// current persisted settings, status 0, flag 0x10 = ignored. Nothing is
    /// written and nothing restarts. With maxEncodePixels in use: the settings
    /// of the serving video service, or status 2 when none serves right now or
    /// another request takes too long.
    func currentAck(ignored: Bool) -> VideoSettingsAck {
        guard lockSettings(by: VideoEncodeState.now() + answerWithin) else {
            print("Video settings: another request took too long; answered status=2")
            return Self.failedAck
        }
        let file = PersistedVideoSettings.load(from: fileURL)
        lock.unlock()
        var current = (codec: file.codec, bitrateMbps: file.bitrateMbps)
        var limit = EncodeLimit()
        let serving = servingSettings()
        if usesLowerCap(file, serving) {
            guard let serving else {
                print("Video settings: no video service serves maxEncodePixels yet; answered status=2")
                return Self.failedAck
            }
            current = (serving.codec, serving.bitrateMbps)
            limit = serving.limit
        }
        let (framebufferWidth, framebufferHeight) = negotiatedStreamSize(limit)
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

    func apply(request payload: [UInt8]) -> VideoSettingsAck {
        let deadline = VideoEncodeState.now() + answerWithin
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

        do {
            let (changed, limit) = try adopt(codec: codecName, bitrateMbps: Int(selectedBitrate), deadline: deadline)
            let (framebufferWidth, framebufferHeight) = negotiatedStreamSize(limit)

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
            return Self.failedAck
        }
    }

    /// Status 2: nothing in it is agreed. The viewer goes on with H.264, 25 Mbps
    /// and its default size until it is closed and opened again.
    private static let failedAck = VideoSettingsAck(status: 2, codec: 1, flags: 0x02, bitrateMbps: 25)

    private struct ApplyError: Error, CustomStringConvertible { let description: String }

    private func servingSettings() -> AdoptedVideoSettings? {
        bindIP.flatMap { VideoEncodeState.adopted(for: fileURL, on: $0) }
    }

    /// Whether the size of the picture depends on maxEncodePixels: it is in the
    /// file, or the serving video service still has it. Never without a video
    /// service: nothing else reads the key.
    private func usesLowerCap(_ file: PersistedVideoSettings, _ serving: AdoptedVideoSettings?) -> Bool {
        bindIP != nil && (file.maxEncodePixels != nil || serving?.limit.lowerCap != nil)
    }

    /// With maxEncodePixels in use: whether the video agent that a restart ends
    /// and starts again is the video service this control service answers for.
    /// It is not for a second pair started by hand on another address. That one
    /// has the same settings file, but the restart would end the pictures of
    /// launchd's pair and change nothing for its own viewer.
    ///
    /// The serving video service has announced which one it is. None serves
    /// right after a restart; then only launchd's own control agent can tell,
    /// because both agents take their address from the same place. Anything
    /// else counts as no.
    private func restartReaches(_ serving: AdoptedVideoSettings?) -> Bool {
        serving?.byLaunchd ?? isLaunchdControl
    }

    /// Takes `lock`; false = not by `deadline`. The request that has it may be
    /// restarting the video service, and one from before maxEncodePixels was set
    /// waits for launchctl without a limit. With the key in use this one is
    /// answered in time all the same. Without it, it waits as long as it takes,
    /// as before that key.
    private func lockSettings(by deadline: UInt64) -> Bool {
        guard usesLowerCap(PersistedVideoSettings.load(from: fileURL), servingSettings()) else {
            lock.lock()
            return true
        }
        while !lock.try() {
            guard VideoEncodeState.now() < deadline else { return false }
            usleep(20_000)
        }
        return true
    }

    /// Stores the settings, restarts the video service when they changed, and
    /// returns the limit it encodes under.
    ///
    /// Without maxEncodePixels the answer is what it was before that key: the
    /// default limit (a --max-encode-pixels on the video service is not looked
    /// at) and no wait. With it, only the serving process knows what it read,
    /// so this returns once that process has announced the requested codec and
    /// bitrate (after the restart, if there was one), and throws when the
    /// restart failed or the deadline passed. It also throws, before anything is
    /// stored, when the restart would not reach that process.
    private func adopt(codec: String, bitrateMbps: Int, deadline: UInt64) throws -> (changed: Bool, limit: EncodeLimit) {
        func matches(_ s: AdoptedVideoSettings) -> Bool { s.codec == codec && s.bitrateMbps == bitrateMbps }

        guard lockSettings(by: deadline) else { throw ApplyError(description: "another request took too long") }
        let file = PersistedVideoSettings.load(from: fileURL)
        let serving = servingSettings()
        var lowerCap = usesLowerCap(file, serving)
        let stored = file.codec == codec && file.bitrateMbps == bitrateMbps
        // A restart that failed earlier leaves the file right and the video
        // service on the old settings: ask again.
        let changed = !stored || (lowerCap && serving.map { !matches($0) } ?? false)
        var restarted = false
        var restartAt: UInt64 = 0
        do {
            defer { lock.unlock() }
            // Too late behind another request's restart (the key was set while
            // this one waited): stop here, or it ends the video service the
            // other one waits for.
            if lowerCap && changed && VideoEncodeState.now() >= deadline {
                throw ApplyError(description: "another request took too long")
            }
            if lowerCap && changed && !restartReaches(serving) {
                guard let serving, matches(serving) else {
                    throw ApplyError(description: "launchd's video agent is not known to serve this address; nothing changed")
                }
                // It was started with these settings; only the file has others.
                print("Video settings already served codec=\(codec) bitrate_mbps=\(bitrateMbps); file left as it is, no restart")
                return (false, serving.limit)
            }
            if !stored { try persist(codec: codec, bitrateMbps: bitrateMbps) }
            if changed {
                restartAt = VideoEncodeState.now()
                restarted = requestVideoRestart(deadline: lowerCap ? deadline : nil)
            } else {
                print("Video settings unchanged codec=\(codec) bitrate_mbps=\(bitrateMbps); no restart")
            }
        }
        // Asked again right before an answer that does not wait: the key may be
        // new in the file, and a video service may have taken it already.
        if !lowerCap {
            lowerCap = usesLowerCap(PersistedVideoSettings.load(from: fileURL), servingSettings())
        }
        guard lowerCap else { return (changed, EncodeLimit()) }
        if changed && !restarted { throw ApplyError(description: "the video service was not restarted") }

        // Not under the lock: other viewers' requests go on meanwhile.
        while true {
            if let now = servingSettings(), now.readAt >= restartAt, matches(now) {
                return (changed, now.limit)
            }
            guard VideoEncodeState.now() < deadline else {
                throw ApplyError(description: "no video service serves codec=\(codec) bitrate_mbps=\(bitrateMbps) yet")
            }
            usleep(20_000)
        }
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
    /// False: nothing was restarted or stopped, or not known by `deadline`
    /// (nil = wait for launchctl and pkill as long as they take).
    private func requestVideoRestart(deadline: UInt64?) -> Bool {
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
            guard Self.finished(kickstart, by: deadline) else {
                print("Video settings restart request: launchctl has not finished in time")
                return false
            }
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
            guard Self.finished(process, by: deadline) else {
                print("Video settings restart request: pkill has not finished in time")
                return false
            }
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

    /// Waits for `process` to end; false when it still runs at `deadline`.
    static func finished(_ process: Process, by deadline: UInt64?) -> Bool {
        guard let deadline else {
            process.waitUntilExit()
            return true
        }
        while process.isRunning {
            guard VideoEncodeState.now() < deadline else { return false }
            usleep(10_000)
        }
        return true
    }
}
