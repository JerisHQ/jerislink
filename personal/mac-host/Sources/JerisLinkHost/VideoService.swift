import Darwin
import Foundation
import IOKit.pwr_mgt

/// `--service video`: the video host as a launchd agent.
///
/// Replaces the old video-watchdog.zsh. It takes its addresses from the listen
/// endpoint (ListenConfig: listen.plist, else network.conf or the environment),
/// waits until that address is up on this Mac, reads codec, bitrate, fps and
/// keepDisplayAwake from video-settings.plist, and then runs the normal 24-hour video session. launchd (KeepAlive) restarts it
/// when it exits, crashes, or is restarted by the control service.
enum VideoService {
    static var supportDirectory: URL {
        FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Application Support/JerisLink", isDirectory: true)
    }

    static var networkConfURL: URL {
        if let path = ProcessInfo.processInfo.environment["JERISLINK_NETWORK_CONF"], !path.isEmpty {
            return URL(fileURLWithPath: path)
        }
        return supportDirectory.appendingPathComponent("network.conf")
    }

    /// Parses the simple `KEY=value` lines of network.conf (a zsh file).
    static func parseConf(_ text: String) -> [String: String] {
        var values: [String: String] = [:]
        for raw in text.split(whereSeparator: \.isNewline) {
            var line = String(raw)
            if let hash = line.firstIndex(of: "#") { line = String(line[..<hash]) }
            line = line.trimmingCharacters(in: .whitespaces)
            if line.hasPrefix("export ") { line = String(line.dropFirst(7)).trimmingCharacters(in: .whitespaces) }
            guard let eq = line.firstIndex(of: "=") else { continue }
            let key = line[..<eq].trimmingCharacters(in: .whitespaces)
            var value = line[line.index(after: eq)...].trimmingCharacters(in: .whitespaces)
            if value.count >= 2, let first = value.first, first == value.last, first == "\"" || first == "'" {
                value = String(value.dropFirst().dropLast())
            }
            if !key.isEmpty { values[key] = value }
        }
        return values
    }

    /// network.conf wins over the environment, as in the old watchdog.
    static func loadAddresses() -> (bindIP: String?, clientIP: String?) {
        let env = ProcessInfo.processInfo.environment
        var conf: [String: String] = [:]
        if let text = try? String(contentsOf: networkConfURL, encoding: .utf8) {
            conf = parseConf(text)
        }
        func pick(_ key: String) -> String? {
            let value = conf[key] ?? env[key]
            guard let value, !value.isEmpty else { return nil }
            return value
        }
        return (pick("JERISLINK_BIND_IP"), pick("JERISLINK_CLIENT_IP"))
    }

    // ISO8601DateFormatter is thread-safe; make it once, not per line.
    nonisolated(unsafe) private static let stampFormatter = ISO8601DateFormatter()

    /// Keeps the adopted settings published until this process ends (`announce`).
    nonisolated(unsafe) private static var encodeState: VideoEncodeState.Holder?

    static func log(_ message: String) {
        let stamp = stampFormatter.string(from: Date())
        print("\(stamp) video-service: \(message)")
        fflush(stdout)
    }

    /// Blocks until the listen endpoint is ready (ListenConfig: listen.plist,
    /// else network.conf), then returns the production video options. Video,
    /// mouse UDP and the control service all use this same endpoint.
    static func resolveOptions(base: Options) async -> Options {
        LogFiles.startCapping()
        let endpoint = await ListenConfig.waitForEndpoint(log: log)
        let bindIP = endpoint.bindIP
        let clientIP = endpoint.clientIP
        // passwordSet decides whether UDP input is on (JerisLinkHostMain):
        // restart with the control service when it changes.
        // The UDP input itself closes at once (LegacyAuthWatch); this restart
        // only reopens it after a password is cleared.
        let startedPasswordState = ListenConfig.passwordState()
        ListenConfig.exitWhenEndpointChanges(from: endpoint, log: log) {
            ListenConfig.passwordState() != startedPasswordState ? "config.auth_changed keys=passwordSet" : nil
        }
        let readAt = VideoEncodeState.now()
        let settings = PersistedVideoSettings.load(from: VideoSettingsController.defaultFileURL)
        let codec: VideoCodec = settings.codec == "hevc" ? .hevc : .h264
        log("starting video \(endpoint.summary) \(settings.summary)")
        if settings.keepDisplayAwake {
            log(DisplayAwake.hold()
                ? "display sleep prevention held for this video service"
                : "keepDisplayAwake: could not create the display sleep assertion")
        }

        var o = base
        // Run until launchd stops the service. This used to be 86400 (a
        // "run for a day" bench value from the A/B helper), which restarted
        // the stream every 24 h.
        o.durationSeconds = .infinity
        o.fps = settings.fps
        o.bitrateMbps = settings.bitrateMbps
        o.codec = codec
        o.colorRange = "full"
        // 10 s at 60 fps: periodic IDRs cost 36-85 ms each at 4K. Loss
        // recovery uses viewer keyframe requests, and a new viewer gets a
        // forced IDR (MouseMoveUDPServer new session).
        o.keyframeInterval = 600
        o.h264Profile = "constrained-high"
        o.captureQueueDepth = settings.captureQueueDepth
        o.lowerEncodeCap = settings.maxEncodePixels
        o.settingsReadAt = readAt
        o.captureAutoRecovery = settings.captureAutoRecovery
        o.bindIP = bindIP
        // PR-C: the viewer comes from the control service over the session
        // link (any whitelisted viewer, or the password session), so
        // clientIP may be empty; 0.0.0.0 only fills the sender's default.
        o.sessionLink = true
        o.clientIP = clientIP.isEmpty ? "0.0.0.0" : clientIP
        o.controlClientIP = clientIP.isEmpty ? nil : clientIP
        o.clientPort = 38402
        o.packetBytes = 1200
        o.udpPaceMbps = settings.pacing.mbps
        o.udpPaceBurstKB = settings.udpPaceBurstKB
        o.nackEnabled = settings.nack
        o.abrEnabled = settings.abr
        o.audioEnabled = settings.audio
        o.udpPaceAuto = settings.udpPaceMbps == nil
        o.mouseUDPPort = 38412
        o.controlServerEnabled = false
        o.captureCursor = false
        o.outputPath = "/dev/null"
        return o
    }

    /// Tells the control service on `bindIP` what this process serves. Called
    /// once the input port is bound there: a viewer only gets pictures from the
    /// process that holds that port on the address it connected to, and only
    /// one can. A video service that ends before this point leaves the file of
    /// the one that is still serving alone.
    ///
    /// Returns the lower cap to encode under: none when it could not be
    /// announced, because no viewer would be told the smaller size.
    static func announce(_ o: Options, on bindIP: String, for settings: URL = VideoSettingsController.defaultFileURL) -> Int? {
        guard let readAt = o.settingsReadAt else { return o.lowerEncodeCap }
        do {
            encodeState = try VideoEncodeState.publish(
                AdoptedVideoSettings(limit: o.encodeLimit, codec: o.codec.rawValue, bitrateMbps: o.bitrateMbps, readAt: readAt,
                                     byLaunchd: JerisLinkAgents.isAgent(JerisLinkAgents.videoLabel)),
                for: settings, on: bindIP)
            return o.lowerEncodeCap
        } catch {
            log("could not announce the adopted settings (\(error.localizedDescription))"
                + (o.lowerEncodeCap.map { "; maxEncodePixels=\($0) not used" } ?? ""))
            return nil
        }
    }
}

/// keepDisplayAwake: what the old watchdog did with `caffeinate -u -t 3` and
/// `caffeinate -d -w <host pid>`. Headless or virtual displays can drop out of
/// ScreenCaptureKit after idle display sleep. The assertion lives as long as
/// this process; launchd starts a new one with a fresh assertion.
enum DisplayAwake {
    nonisolated(unsafe) private static var assertionID: IOPMAssertionID = 0

    static func hold() -> Bool {
        let reason = "JerisLink video streaming (keepDisplayAwake)" as CFString
        var activity: IOPMAssertionID = 0
        _ = IOPMAssertionDeclareUserActivity(reason, kIOPMUserActiveLocal, &activity)
        if assertionID != 0 { return true }
        return IOPMAssertionCreateWithName(
            kIOPMAssertionTypePreventUserIdleDisplaySleep as CFString,
            IOPMAssertionLevel(kIOPMAssertionLevelOn),
            reason,
            &assertionID
        ) == kIOReturnSuccess
    }
}
