import Foundation
import ApplicationServices
import AppKit

struct Options {
    var durationSeconds: Double = 10
    var width: Int32?
    var height: Int32?
    var fps: Int32 = 60
    var bitrateMbps: Int = 20
    var codec: VideoCodec = .h264
    var colorRange: String = "video"
    var keyframeInterval: Int32?
    var requestedMaxEncoderLatency: Double?
    var inputQueueMaxCount: Int?
    var maxFrameDelayCount: Int?
    var captureQueueDepth: Int = 3
    /// How captured frames reach the encoder (CaptureHandoff). Default: latest
    /// (4K HEVC on a real host: capture -> encoded p50 about 84 ms with queue
    /// depth 5, about 23 ms with latest). `--capture-handoff queue` keeps the
    /// old path.
    var captureHandoff: CaptureHandoff = .latest
    /// `latest` handoff: frames inside the encoder at once (LatestFrameEncoder).
    var handoffMaxInFlight: Int = 1
    /// kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality. Default off, as before.
    var prioritizeSpeed = false
    var h264Profile: String = "constrained-high"
    var outputPath: String = "output.h264"
    var bindIP: String?
    var clientIP: String?
    var clientPort: UInt16 = 38401
    var packetBytes: Int = 1200
    /// Host send pacing (UDPPacing): 0 = off (old behaviour), else Mbps.
    var udpPaceMbps: Int = 0
    var udpPaceBurstKB: Int = UDPPacing.defaultBurstKB
    /// NACK retransmit (MRM1 0x41) with a 250 ms / 4 MiB / 32-frame cache.
    var nackEnabled = true
    /// ABR v1 (MRM1 0x42 receiver reports): bitrate between 6 Mbps and
    /// bitrateMbps. Only acts when a viewer sends reports.
    var abrEnabled = true
    /// Audio (MRA1): an audio-only ScreenCaptureKit stream that runs only while
    /// a viewer sends MRM1 0x45 requests. Never touches the Mac output device.
    var audioEnabled = true
    /// The pace rate came from UDPPacing.autoMbps, so it follows the ABR bitrate.
    var udpPaceAuto = false
    var controlPort: UInt16 = 38400
    /// `--service control`: loopback listener for the video service's mouse
    /// relay (MouseMoveUDPServer -> 127.0.0.1:38411). 0 = off.
    var relayPort: UInt16 = 38411
    var mouseUDPPort: UInt16?
    var controlClientIP: String?
    /// PR-C (`--service video`): serve the viewer the control service
    /// announces over the session link instead of the fixed clientIP.
    var sessionLink = false
    var controlInject = false
    var controlOnly = false
    var controlServerEnabled = true
    var requestPostEventAccess = false
    var requestScreenCaptureAccess = false
    var captureCursor = true
    /// `--input-probe on` (or JERISLINK_INPUT_PROBE=on): host input-latency
    /// fields (InputSignal, InputProbeStats). Control service: MRI1 send
    /// times, input stamps. Video service: the probe fields on the stats
    /// line. Default off; nothing on the wire.
    var inputProbe = false
    /// `--input-capture on` (or JERISLINK_INPUT_CAPTURE=on): video service:
    /// capture up to twice fps, pace frames to fps and let the first frame
    /// after an input through early (CapturePacer); control service: stamp
    /// input for it, as `--input-probe` does. Default off.
    var inputCapture = false
    var service: String?
    /// Diagnostics: capture this display instead of the main display while it exists.
    var displayID: UInt32?
    /// Ceiling on the encoded area when the size follows the display; 0 = none.
    var maxEncodePixels: Int = DisplayModeResolver.defaultMaxEncodePixels
    /// video-settings.plist `maxEncodePixels` (`--service video`).
    var lowerEncodeCap: Int?
    /// video-settings.plist `captureAutoRecovery` (`--service video`).
    var captureAutoRecovery = false
    /// When `--service video` read that file (VideoEncodeState.now()).
    var settingsReadAt: UInt64?
    var encodeLimit: EncodeLimit { EncodeLimit(maxPixels: maxEncodePixels, lowerCap: lowerEncodeCap) }
    var showVersion = false
    var showVideoConfig = false
    var registerAgents = false
    var unregisterAgents = false
    var showAgentStatus = false

    static func parse() -> Options {
        var o = Options()
        // The bundled LaunchAgents pass only `--service`, so the input probe
        // flags can also come from the environment (launchctl setenv).
        // Arguments below win.
        let env = ProcessInfo.processInfo.environment
        if let v = env["JERISLINK_INPUT_PROBE"] { o.inputProbe = v == "on" }
        if let v = env["JERISLINK_INPUT_CAPTURE"] { o.inputCapture = v == "on" }
        let args = Array(CommandLine.arguments.dropFirst())
        var i = 0
        while i < args.count {
            let key = args[i]
            if key == "--control-inject" {
                o.controlInject = true
                i += 1
                continue
            }
            if key == "--control-only" {
                o.controlOnly = true
                i += 1
                continue
            }
            if key == "--no-control-server" {
                o.controlServerEnabled = false
                i += 1
                continue
            }
            if key == "--request-post-event-access" {
                o.requestPostEventAccess = true
                i += 1
                continue
            }
            if key == "--request-screen-capture-access" {
                o.requestScreenCaptureAccess = true
                i += 1
                continue
            }
            if key == "--version" {
                o.showVersion = true
                i += 1
                continue
            }
            if key == "--video-config" {
                o.showVideoConfig = true
                i += 1
                continue
            }
            if key == "--register" {
                o.registerAgents = true
                i += 1
                continue
            }
            if key == "--unregister" {
                o.unregisterAgents = true
                i += 1
                continue
            }
            if key == "--status" {
                o.showAgentStatus = true
                i += 1
                continue
            }
            if key == "--hide-cursor" {
                o.captureCursor = false
                i += 1
                continue
            }
            guard i + 1 < args.count else { break }
            let value = args[i + 1]
            switch key {
            case "--duration": o.durationSeconds = Double(value) ?? o.durationSeconds
            case "--width":
                if let parsed = Int32(value), parsed > 0 { o.width = parsed }
            case "--height":
                if let parsed = Int32(value), parsed > 0 { o.height = parsed }
            case "--fps": o.fps = Int32(value) ?? o.fps
            case "--bitrate-mbps": o.bitrateMbps = Int(value) ?? o.bitrateMbps
            case "--codec": o.codec = VideoCodec(rawValue: value.lowercased()) ?? o.codec
            case "--keyframe-interval":
                if let parsed = Int32(value), parsed > 0 { o.keyframeInterval = parsed }
            case "--requested-max-encoder-latency":
                if let parsed = Double(value), parsed >= 0 { o.requestedMaxEncoderLatency = parsed }
            case "--input-queue-max-count":
                if let parsed = Int(value), parsed > 0 { o.inputQueueMaxCount = parsed }
            case "--max-frame-delay-count":
                if let parsed = Int(value), parsed >= 0 { o.maxFrameDelayCount = parsed }
            case "--capture-queue-depth":
                if let parsed = Int(value), parsed >= 1 && parsed <= 8 { o.captureQueueDepth = parsed }
            case "--capture-handoff":
                if let parsed = CaptureHandoff(rawValue: value.lowercased()) { o.captureHandoff = parsed }
            case "--handoff-max-in-flight":
                if let parsed = Int(value), parsed >= 1 && parsed <= 4 { o.handoffMaxInFlight = parsed }
            case "--prioritize-speed":
                if value == "on" { o.prioritizeSpeed = true } else if value == "off" { o.prioritizeSpeed = false }
            case "--h264-profile":
                let normalized = value.lowercased()
                if ["constrained-high", "constrained-baseline", "main", "high"].contains(normalized) {
                    o.h264Profile = normalized
                }
            case "--range":
                let normalized = value.lowercased()
                if normalized == "video" || normalized == "full" {
                    o.colorRange = normalized
                }
            case "--output": o.outputPath = value
            case "--bind-ip": o.bindIP = value
            case "--client-ip": o.clientIP = value
            case "--client-port": o.clientPort = UInt16(value) ?? o.clientPort
            case "--packet-bytes": o.packetBytes = Int(value) ?? o.packetBytes
            case "--udp-pace-mbps":
                if let parsed = Int(value), parsed >= 0 { o.udpPaceMbps = parsed }
            case "--udp-pace-burst-kb":
                if let parsed = Int(value), parsed > 0 { o.udpPaceBurstKB = parsed }
            case "--nack":
                if value == "on" { o.nackEnabled = true } else if value == "off" { o.nackEnabled = false }
            case "--abr":
                if value == "on" { o.abrEnabled = true } else if value == "off" { o.abrEnabled = false }
            case "--input-probe":
                if value == "on" { o.inputProbe = true } else if value == "off" { o.inputProbe = false }
            case "--input-capture":
                if value == "on" { o.inputCapture = true } else if value == "off" { o.inputCapture = false }
            case "--control-port": o.controlPort = UInt16(value) ?? o.controlPort
            case "--mouse-udp-port": o.mouseUDPPort = UInt16(value)
            case "--relay-port": o.relayPort = UInt16(value) ?? o.relayPort
            case "--control-client-ip": o.controlClientIP = value
            case "--service": o.service = value
            case "--display-id":
                if let parsed = UInt32(value), parsed > 0 { o.displayID = parsed }
            case "--max-encode-pixels":
                if let parsed = Int(value), parsed >= 0 { o.maxEncodePixels = parsed }
            default: break
            }
            i += 2
        }
        if o.codec == .hevc && o.outputPath == "output.h264" {
            o.outputPath = "output.hevc"
        }
        if o.controlClientIP == nil { o.controlClientIP = o.clientIP }
        return o
    }
}

@main
struct JerisLinkHostMain {
    static func main() async {
        let rawArgs = CommandLine.arguments
        if rawArgs.count == 3, rawArgs[1] == DisplayModeResolver.probeModeFlag {
            DisplayModeResolver.runModeProbe(rawArgs[2])
        }
        if rawArgs.count == 2, rawArgs[1] == "--self-test" {
            let peer = ControlPeerSelfTest.run()
            let listen = ListenConfigSelfTest.run()
            let control = ControlServiceSelfTest.run()
            let nack = RetransmitSelfTest.run()
            let abr = AbrSelfTest.run()
            let logs = LogHygieneSelfTest.run()
            let audio = AudioSelfTest.run()
            let display = await DisplayFollowerSelfTest.run()
            let recovery = await CaptureRecoverySelfTest.run()
            let stopSharing = await StopSharingSelfTest.run()
            let presence = await ViewerPresenceSelfTest.run()
            let video = VideoDiagSelfTest.run()
            let encodeLimit = EncodeLimitSelfTest.run()
            let pictureArea = PictureAreaSelfTest.run()
            let files = FileProtocolSelfTest.run()
            let auth = AuthSelfTest.run()
            let udpAuth = UDPAuthSelfTest.run()
            let connSettings = ConnectionSettingsSelfTest.run()
            let handoff = CaptureHandoffSelfTest.run()
            let inputProbe = InputProbeSelfTest.run()
            let bundle = JerisLinkBundle.selfTest()
            exit(peer == 0 && listen == 0 && control == 0 && nack == 0 && abr == 0 && logs == 0 && audio == 0 && display == 0 && recovery == 0 && stopSharing == 0 && presence == 0 && video == 0 && encodeLimit == 0 && pictureArea == 0 && files == 0 && auth == 0 && udpAuth == 0 && connSettings == 0 && handoff == 0 && inputProbe == 0 && bundle == 0 ? 0 : 1)
        }
        // PR-C: the 連線設定 window on its own (also a button in the launcher).
        if rawArgs.count == 2, rawArgs[1] == "--connection-settings" {
            await MainActor.run {
                NSApplication.shared.setActivationPolicy(.accessory)
                ConnectionSettingsWindow().runModal()
            }
            exit(0)
        }
        // r2 (Pepper's PR-C review, item 4): the password is set and cleared
        // only in 連線設定 (design §10); there is no command-line way. The
        // code paths are covered by --self-test (ConnectionSettingsSelfTest).
        // PR-C: what the UDP tags cost on this Mac at 4K60 (default 50, 80, 150 Mbps).
        if rawArgs.count >= 2, rawArgs[1] == "--udp-tag-bench" {
            let rates = rawArgs.dropFirst(2).compactMap { Int($0) }
            exit(UDPAuthSelfTest.bench(mbps: rates.isEmpty ? [50, 80, 150] : rates))
        }
        // Capture -> encoded latency of the VideoToolbox encoders for each capture
        // handoff, queue depth and speed setting, fed like ScreenCaptureKit.
        // No screen capture, no network, no settings change.
        if rawArgs.count >= 2, rawArgs[1] == "--encode-bench" {
            exit(EncodeBench.run(arguments: Array(rawArgs.dropFirst(2))))
        }
        // H.264 encode -> decode check on the hardware encoder at the capped
        // sizes. No screen capture, no network, no settings change.
        if rawArgs.count == 3, rawArgs[1] == "--h264-roundtrip-test", rawArgs[2] == "hardware" {
            exit(VideoDiagSelfTest.roundTrip(hardware: true) == 0 ? 0 : 1)
        }
        var o = Options.parse()
        let hostVersion = Bundle.main.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? "dev"
        if o.showVersion {
            print("JerisLink Host v\(hostVersion)")
            return
        }
        if o.showVideoConfig {
            // What `--service video` will use, read from video-settings.plist.
            print("video-settings: \(VideoSettingsController.defaultFileURL.path)")
            print(PersistedVideoSettings.load(from: VideoSettingsController.defaultFileURL).summary)
            return
        }
        if JerisLinkBundle.isServiceHelper && (o.registerAgents || o.unregisterAgents || o.showAgentStatus) {
            // SMAppService looks for the agent plists in the main bundle.
            fputs("Error: run this from JerisLink.app/Contents/MacOS/JerisLinkHost\n", stderr)
            exit(2)
        }
        if o.registerAgents || o.unregisterAgents {
            let errors = o.registerAgents ? JerisLinkAgents.registerAll() : JerisLinkAgents.unregisterAll()
            JerisLinkAgents.statusLines().forEach { print($0) }
            if o.registerAgents && JerisLinkAgents.needsUserApproval {
                print("Allow JerisLink in System Settings > General > Login Items & Extensions.")
            }
            errors.forEach { fputs("Error: \($0)\n", stderr) }
            exit(errors.isEmpty ? 0 : 1)
        }
        if o.showAgentStatus {
            JerisLinkAgents.statusLines().forEach { print($0) }
            return
        }
        // Opened from Finder or at login as JerisLink.app with no arguments.
        if CommandLine.arguments.count == 1,
           Bundle.main.bundleIdentifier == JerisLinkAgents.launcherBundleIdentifier {
            if JerisLinkBundle.isServiceHelper {
                JerisLinkBundle.openApp()
            } else {
                await MainActor.run { JerisLinkLauncher.run() }
            }
            return
        }
        if let service = o.service {
            switch service {
            case "video":
                o = await VideoService.resolveOptions(base: o)
            case "control":
                await ControlService.run(o)
            default:
                fputs("Fatal: unknown --service \(service) (expected video or control)\n", stderr)
                exit(2)
            }
        }
        if o.requestPostEventAccess {
            let before = CGPreflightPostEventAccess()
            print("PostEvent permission before request: \(before)")
            let result = CGRequestPostEventAccess()
            let after = CGPreflightPostEventAccess()
            print("CGRequestPostEventAccess result: \(result)")
            print("PostEvent permission after request: \(after)")
            return
        }
        if o.requestScreenCaptureAccess {
            let before = CGPreflightScreenCaptureAccess()
            print("ScreenCapture permission before request: \(before)")
            let result = CGRequestScreenCaptureAccess()
            let after = CGPreflightScreenCaptureAccess()
            print("CGRequestScreenCaptureAccess result: \(result)")
            print("ScreenCapture permission after request: \(after)")
            return
        }
        if o.controlOnly {
            guard let bindIP = o.bindIP else {
                fputs("Fatal: --control-only requires --bind-ip\n", stderr)
                exit(2)
            }
            // This listener has no AUTH step: it runs only while listen.plist
            // says no password, checked again for every connection; once that
            // stops (password set, file unreadable or invalid) it exits
            // (--service control is the authenticated one).
            let legacy = LegacyAuthWatch()
            guard legacy.isOpen else {
                fputs("config.refused reason=legacy_listener_without_auth entry=--control-only cause=\(legacy.reason ?? "-") (use --service control)\n", stderr)
                exit(78)
            }
            do {
                let control = ControlServer.legacyListener(bindIP: bindIP,
                                                           allowedClientIP: o.controlClientIP,
                                                           port: o.controlPort,
                                                           inject: o.controlInject,
                                                           admit: { legacy.check() })
                legacy.onClose { reason in
                    fputs("config.refused reason=legacy_listener_without_auth entry=--control-only cause=\(reason); exiting\n", stderr)
                    control.stop()
                    exit(78)
                }
                legacy.startPolling()
                try control.start()
                print("JerisLink control-only service")
                print("Control MRC1: \(bindIP):\(o.controlPort), allowedClient=\(o.controlClientIP ?? "any"), inject=\(o.controlInject ? "requested" : "off")")
                while true {
                    try await Task.sleep(for: .seconds(3600))
                }
            } catch {
                fputs("Fatal: \(error.localizedDescription)\n", stderr)
                exit(1)
            }
        }
        if (o.width == nil) != (o.height == nil) {
            fputs("Fatal: --width and --height must be provided together\n", stderr)
            exit(2)
        }
        let autoResolution = o.width == nil
        let outputURL = URL(fileURLWithPath: o.outputPath).standardizedFileURL
        print("JerisLink Host v\(hostVersion)")
        print("Output: \(outputURL.path)")
        if autoResolution {
            print("Resolution: auto-native framebuffer, encoded area <= \(o.maxEncodePixels > 0 ? String(o.maxEncodePixels) : "unlimited") px\(o.lowerEncodeCap.map { ", maxEncodePixels=\($0)" } ?? "")")
        } else {
            print("Resolution override: \(o.width!)x\(o.height!)")
        }
        print("Frame rate: \(o.fps) fps")
        print("Bitrate: \(o.bitrateMbps) Mbps")
        print("Codec: \(o.codec.rawValue)")
        print("Range: \(o.colorRange)")
        print("Keyframe interval: \(o.keyframeInterval ?? o.fps) frames")
        if let requested = o.requestedMaxEncoderLatency {
            print("Requested max encoder latency: \(requested)")
        }
        if let inputQueueMaxCount = o.inputQueueMaxCount {
            print("Input queue max count: \(inputQueueMaxCount)")
        }
        if let maxFrameDelayCount = o.maxFrameDelayCount {
            print("Max frame delay count: \(maxFrameDelayCount)")
        }
        print("Capture queue depth: \(o.captureQueueDepth)")
        print("Capture handoff: \(o.captureHandoff.rawValue)\(o.captureHandoff == .latest ? " max_in_flight=\(o.handoffMaxInFlight)" : "")")
        print("Prioritize encoding speed: \(o.prioritizeSpeed ? "on" : "off")")
        print("H264 profile: \(o.h264Profile)")
        print("Duration: \(o.durationSeconds) s")

        do {
            var sender: UDPFrameSender?
            var control: ControlServer?
            var mouseUDP: MouseMoveUDPServer?
            // Capture runs only while the viewer is heard on the MRM1 port.
            var presence: ViewerPresence?
            // PR-C: the session link state, when on (audio follows it, r3).
            var sessionState: UDPSessionState?
            var sessionLink: SessionLinkClient?
            // Where the picture of this process's capture is, for the moves it
            // gets over UDP and for its own control listener.
            let pictureArea = PictureAreaInUse()
            if let bindIP = o.bindIP, let clientIP = o.clientIP {
                sender = try UDPFrameSender(bindIP: bindIP, clientIP: clientIP,
                                            clientPort: o.clientPort, packetBytes: o.packetBytes,
                                            pacing: UDPPacing(mbps: o.udpPaceMbps,
                                                              burstBytes: o.udpPaceBurstKB * 1024),
                                            retransmit: o.nackEnabled,
                                            videoBitrateMbps: o.bitrateMbps,
                                            nominalFps: Int(o.fps))
                // Password set (or listen.plist unreadable): no listener
                // without AUTH. UDP input is only IP-checked, so it stays off
                // until PR-C binds it to an authenticated session; video,
                // audio and presence go on. Checked at start, per legacy
                // connection, per UDP 0x24 datagram and every 0.5 s
                // (LegacyAuthWatch); closing revokes the UDP input and its
                // relay connection before anything else is handled.
                // r6 (B5): and nothing while the pending journal does not read.
                // r7 (B5): nor while the one viewer it accepts is on the
                // blacklist (listen.plist or the pending journal).
                let journalHold = PendingJournalHold()
                let legacy = LegacyAuthWatch()
                // PR-C: with the session link the viewer is the control
                // service's live session (peer IP and, in password mode, the
                // UDP key), not clientIP. No session: nothing is sent and no
                // datagram is taken. Tags are required while listen.plist
                // does not say "no password" (unknown included).
                var udpSession: UDPSessionState?
                if o.sessionLink {
                    let state = UDPSessionState(requireTags: ListenConfig.passwordState() != .off)
                    udpSession = state
                    sessionState = state
                    sender?.setSession(state)
                    let link = SessionLinkClient(state: state)
                    link.start()
                    sessionLink = link
                }
                // r9: nor does video, audio or a NACK resend go to a blocked
                // viewer (or while the journal does not read): asked per frame.
                if let sender {
                    let streamHold = PendingJournalHold(entry: "udp_stream")
                    if let udpSession {
                        sender.setStreamGate { streamHold.reason(for: udpSession.session?.peerIP) == nil }
                    } else {
                        let streamViewer = clientIP
                        sender.setStreamGate { streamHold.reason(for: streamViewer) == nil }
                    }
                }
                if let mouseUDPPort = o.mouseUDPPort {
                    let viewer = ViewerPresence()
                    presence = viewer
                    let server: MouseMoveUDPServer
                    if let udpSession {
                        // Tagged input is authenticated (K_s from the control
                        // AUTH), so a password does not close it; untagged
                        // (transition) input still asks LegacyAuthWatch.
                        server = MouseMoveUDPServer(bindIP: bindIP, allowedClientIP: nil,
                                                    port: mouseUDPPort, presence: viewer,
                                                    pictureArea: pictureArea,
                                                    inputAllowed: {
                                                        guard let s = udpSession.session else { return false }
                                                        return (s.tagged || legacy.check()) && journalHold.reason(for: s.peerIP) == nil
                                                    },
                                                    outputAllowed: { journalHold.reason(for: udpSession.session?.peerIP) == nil },
                                                    udpSession: udpSession)
                        if !udpSession.requireTags {
                            legacy.onClose { reason in server.revokeInput(reason: reason) }
                        }
                    } else {
                        // With the control listener in another process
                        // (--no-control-server) clicks go on as they came, so
                        // moves do too.
                        let udpViewer = o.controlClientIP ?? clientIP
                        server = MouseMoveUDPServer(bindIP: bindIP,
                                                    allowedClientIP: udpViewer,
                                                    port: mouseUDPPort, presence: viewer,
                                                    pictureArea: o.controlServerEnabled ? pictureArea : nil,
                                                    inputAllowed: PendingJournalHold.udpInputAllowed(legacy: legacy, hold: journalHold,
                                                                                                     viewerIP: udpViewer),
                                                    outputAllowed: { journalHold.reason(for: udpViewer) == nil })
                        legacy.onClose { reason in server.revokeInput(reason: reason) }
                    }
                    try server.start()
                    mouseUDP = server
                    o.lowerEncodeCap = VideoService.announce(o, on: bindIP)
                }
                if o.controlServerEnabled && !legacy.isOpen {
                    print("config.refused reason=legacy_listener_without_auth entry=video-control cause=\(legacy.reason ?? "-") (use --service control)")
                } else if o.controlServerEnabled {
                    let legacyControl = ControlServer.legacyListener(bindIP: bindIP, allowedClientIP: o.controlClientIP,
                                                                     port: o.controlPort, inject: o.controlInject,
                                                                     pictureArea: pictureArea,
                                                                     admit: { legacy.check() })
                    legacy.onClose { reason in
                        print("config.refused reason=legacy_listener_without_auth entry=video-control cause=\(reason); listener stopped")
                        legacyControl.stop()
                    }
                    control = legacyControl
                    try control?.start()
                }
                legacy.startPolling()
            }
            defer { control?.stop() }
            defer { mouseUDP?.stop() }
            // nil: run until stopped (the video service). A finite --duration
            // is for benches.
            let deadline: Date? = o.durationSeconds.isFinite ? Date().addingTimeInterval(o.durationSeconds) : nil
            // captureAutoRecovery has a loop of its own. nil: the one further down,
            // as it was before there was a choice.
            let recovery: CaptureRecovery<CaptureTarget>? = o.captureAutoRecovery
                ? .live(pinnedDisplayID: o.displayID, presence: presence, session: sessionState, deadline: deadline) : nil
            // "Stop Sharing" ends picture and sound with either loop.
            let watch = recovery?.watch ?? presence.map { p in
                CaptureWatch(now: { DispatchTime.now().uptimeNanoseconds }, viewer: { p.isActive() ? .ready : .gone },
                             datagramsHeard: { p.datagramsHeard }, log: { VideoService.log($0) }, wake: { DisplayChangeMonitor.shared.signal() })
            }
            if let watch {
                if o.settingsReadAt != nil, let bindIP = o.bindIP {
                    watch.keepStop(in: URL(fileURLWithPath: "\(VideoSettingsController.defaultFileURL.path).stopped-\(bindIP)"))
                }
                // A viewer can connect before there is a first capture.
                mouseUDP?.setNewSessionHandler { watch.viewerConnected() }
                sender?.follow(watch)
            }
            var audio: AudioStreamer?
            if o.audioEnabled, let audioSender = sender, let mouseUDP {
                let streamer = AudioStreamer(watch: watch, send: { packet, port, generation in
                    audioSender.sendAudio(packet, port: port, generation: generation)
                })
                mouseUDP.setAudioRequestHandler { enable, port, opus, generation in
                    streamer.noteRequest(enable: enable, port: port, opus: opus, generation: generation)
                }
                // r3 (Pepper's PR-C r2 review, item 5): a request belongs to the
                // session it came in. Another viewer (or none) ends it; the
                // new viewer's own 0x45 starts audio to its own port.
                sessionState?.onChange { session in streamer.sessionChanged(to: session?.id) }
                audio = streamer
            }
            defer { audio?.shutdown() }
            print("Audio: \(audio != nil ? "on (MRA1 on viewer request: v2 Opus 48 kHz stereo 10 ms \(MRA1.opusBitrate / 1000) kbps FEC on, or v1 s16 PCM 5 ms for A1 viewers; video budget minus \(MRA1.opusReserveKbps) kbps; Mac output device untouched)" : "off")")
            // Audio rides the same link: the video encoder gets the ABR (or
            // fixed) bitrate minus the Opus reservation, never below half of it.
            let audioReserveKbps = audio != nil ? MRA1.opusReserveKbps : 0
            let videoBps: @Sendable (Int) -> Int = { totalKbps in max(totalKbps - audioReserveKbps, totalKbps / 2) * 1000 }
            let abr = AbrHost(enabled: o.abrEnabled && sender != nil && mouseUDP != nil, ceilingMbps: o.bitrateMbps)
            // --input-probe / --input-capture: one stats object for the process,
            // a fresh InputProbeEncoder per capture session.
            let inputSignal: InputSignal.Reader? = (o.inputProbe || o.inputCapture) ? InputSignal.Reader() : nil
            // input_signal starts at 0; each InputProbeEncoder sets it once it
            // has checked that a control service stamps input.
            let inputProbe: InputProbeStats? = inputSignal != nil ? InputProbeStats(gate: o.inputCapture) : nil
            let inputStamp: InputStampSource? = inputSignal.map { InputStampSource($0) }
            sender?.setStatsSuffix { abr.statsFields() + (inputProbe.map { " " + $0.fields() } ?? "") }
            if inputProbe != nil {
                print("Input probe: on input_capture=\(o.inputCapture ? "on" : "off") signal=\(inputSignal?.available == true ? "notify" : "unavailable")")
                if o.inputCapture {
                    // The gate's interval is the handoff enqueue interval, not
                    // the encoder submit interval: say so where it is read.
                    print(CaptureGateRule(fps: o.fps).handoffLine(handoff: o.captureHandoff))
                }
            }
            print("ABR: \(abr.enabled ? "on ceiling=\(o.bitrateMbps)Mbps floor=\(min(6, o.bitrateMbps))Mbps idr_cap=\(AbrHost.idrCapFrames)x pace_follows=\(o.udpPaceAuto)" : "off")")

            let displayEvents = DisplayChangeMonitor.shared.register()
            print("Display changes: \(displayEvents ? "CoreGraphics reconfiguration callback" : "callback not registered; only the captured frames show them")")
            let keyframeGate = KeyframeRequestGate(minimumInterval: 0.15)
            if let presence {
                print("Viewer presence: capture runs while the viewer is heard; stops after \(Int(ViewerPresence.idleSeconds)) s without a datagram (\(Int(ViewerPresence.fallbackSeconds)) s before the session's first keep-alive)")
            }
            // Tells the input side where the picture is in the frame: this
            // process, and the control service over the session link.
            let capturedPicture: CapturedPicture
            if let sessionLink, let bindIP = o.bindIP {
                capturedPicture = CapturedPicture { area in
                    pictureArea.set(area)
                    sessionLink.announce(area, bindIP: bindIP)
                }
            } else {
                capturedPicture = CapturedPicture { pictureArea.set($0) }
            }
            /// The capture last started; its area can still be in use.
            var captureNumber: UInt64?
            var sessionIndex = 0
            var streamIDs = StreamFrameIDs()
            /// The encoder and the capture for a display, with everything that
            /// talks to them; not started. `ticket`: with captureAutoRecovery.
            func makeCapture(_ target: CaptureTarget, _ ticket: CaptureTicket? = nil) throws
                -> (capture: ScreenCaptureHost, encoder: any FrameEncoder, picture: PictureArea, number: UInt64) {
                // Capture follows the native framebuffer; ScreenCaptureKit scales
                // it down to the encoded size when it is over the ceiling.
                let stream = o.encodeLimit.streamSize(width: target.pixelWidth, height: target.pixelHeight)
                let targetWidth = o.width ?? Int32(stream.width)
                let targetHeight = o.height ?? Int32(stream.height)
                let capped = autoResolution && (stream.width != target.pixelWidth || stream.height != target.pixelHeight)

                if autoResolution, let note = o.encodeLimit.unusedCapNote(width: target.pixelWidth, height: target.pixelHeight) {
                    print(note)
                }
                print("Capture session \(sessionIndex): \(target.summary) target=\(targetWidth)x\(targetHeight)\(capped ? " (capped from \(target.pixelWidth)x\(target.pixelHeight))" : "") refresh=\(String(format: "%.2f", target.refreshRate))Hz")

                sender?.captureBegins()
                // Without captureAutoRecovery every capture starts at 1.
                let idsBefore = ticket == nil ? 0
                    : streamIDs.next(width: targetWidth, height: targetHeight, lastSent: sender?.endCapture() ?? 0)

                let baseEncoder: any FrameEncoder
                switch o.codec {
                case .h264:
                    baseEncoder = try H264Encoder(width: targetWidth, height: targetHeight, fps: o.fps,
                                              bitrate: videoBps(o.bitrateMbps * 1000),
                                              keyframeInterval: o.keyframeInterval ?? o.fps,
                                              requestedMaxEncoderLatency: o.requestedMaxEncoderLatency,
                                              inputQueueMaxCount: o.inputQueueMaxCount,
                                              maxFrameDelayCount: o.maxFrameDelayCount,
                                              profile: o.h264Profile,
                                              prioritizeSpeed: o.prioritizeSpeed,
                                              outputURL: outputURL, udpSender: sender, wireIDsAfter: idsBefore)
                case .hevc:
                    baseEncoder = try HEVCEncoder(width: targetWidth, height: targetHeight, fps: o.fps,
                                              bitrate: videoBps(o.bitrateMbps * 1000),
                                              keyframeInterval: o.keyframeInterval ?? o.fps,
                                              prioritizeSpeed: o.prioritizeSpeed,
                                              outputURL: outputURL, udpSender: sender, wireIDsAfter: idsBefore)
                }
                // Everything below (capture, keyframe requests, ABR, stats)
                // goes through the handoff; it forwards all but encode.
                let encoder: any FrameEncoder
                if o.captureHandoff == .latest {
                    encoder = LatestFrameEncoder(inner: baseEncoder, maxInFlight: o.handoffMaxInFlight)
                } else {
                    encoder = baseEncoder
                }

                // No closure here: capturing `o` would tie `capture` to the main
                // actor and it could not be sent to start()/stop().
                let captureEncoder: any FrameEncoder
                if let inputProbe {
                    captureEncoder = InputProbeEncoder(inner: encoder, stats: inputProbe, signal: inputStamp,
                                                       rule: o.inputCapture ? CaptureGateRule(fps: o.fps) : nil)
                } else {
                    captureEncoder = encoder
                }
                let picture = PictureArea(displayWidth: target.pixelWidth, displayHeight: target.pixelHeight,
                                          width: Int(targetWidth), height: Int(targetHeight))
                // After a display change the area of the capture before stays
                // in use until this one's first frame is sent.
                let number = capturedPicture.begin(picture)
                captureNumber = number
                sender?.whenNextFrameIsSent {
                    capturedPicture.firstFrameSent(number)
                    ticket?.frameSent()
                }
                let capture = ScreenCaptureHost(encoder: captureEncoder, ticket: ticket, sharing: ticket == nil ? watch : nil,
                                                onError: { capturedPicture.end(number) })
                mouseUDP?.setKeyframeRequestHandler {
                    // The viewer asks again every ~100 ms while it waits, and each
                    // forced IDR is ~250 UDP packets at 4K, so forward at most one
                    // request per 500 ms instead of an IDR every few frames.
                    if keyframeGate.allow() { encoder.requestKeyframe() }
                }
                let nackSender = sender
                // ABR: the encoder of this capture session starts at the current
                // ABR bitrate (and with the IDR cap) and follows every change.
                let applyAbr: (AbrChange) -> Void = { change in
                    encoder.setRateTarget(bitrateBps: videoBps(change.toKbps), idrCapFrames: AbrHost.idrCapFrames)
                    nackSender?.setVideoBitrate(kbps: change.toKbps, paceFollows: o.udpPaceAuto)
                    encoder.noteAbrChange(change)
                }
                if abr.enabled {
                    encoder.setRateTarget(bitrateBps: videoBps(abr.currentKbps), idrCapFrames: AbrHost.idrCapFrames)
                    mouseUDP?.setReceiverReportHandler { report in
                        guard let nackSender else { return }
                        let window = nackSender.abrWindow()
                        if let change = abr.onReport(report, overBudgetTotal: window.overBudgetTotal,
                                                     queueMax: window.queueMax, sendSlope: window.sendSlope) {
                            applyAbr(change)
                        }
                    }
                }
                mouseUDP?.setNackHandler { frameID, ranges in
                    guard let nackSender else { return }
                    switch nackSender.retransmit(frameID: frameID, ranges: ranges) {
                    case .miss, .overBudget:
                        // D2-B: a NACK the cache cannot serve becomes one
                        // keyframe, through the same gate as viewer requests.
                        if keyframeGate.allow() { encoder.requestKeyframe() }
                    case .sent, .disabled, .held:
                        break
                    }
                }
                mouseUDP?.setNewSessionHandler {
                    // A viewer connected or reconnected: send it an IDR now
                    // instead of waiting up to 10 s for the periodic one.
                    print("video.viewer_new_session forcing keyframe")
                    watch?.viewerConnected()
                    if let change = abr.reset() { applyAbr(change) }
                    nackSender?.clearRetransmitCache()
                    encoder.requestKeyframe()
                    keyframeGate.markForced()
                }
                if sessionIndex > 1 {
                    // Restart after a display change: the viewer keeps the same
                    // UDP stream, so make it resync on the new size at once.
                    // Frame ids restart at 1: reset the send-cadence slope and
                    // the ABR jitter history with the retransmit cache.
                    nackSender?.captureRestarted()
                    abr.captureRestarted()
                    encoder.requestKeyframe()
                    keyframeGate.markForced()
                }
                return (capture, encoder, picture, number)
            }
            if let recovery {
                try await CaptureRecoveryLoop.run(
                    recovery, picture: capturedPicture, monitor: .shared, deadline: deadline, presence: presence,
                    waitForViewer: {
                        print("video.viewer_wait capture=off")
                        fflush(stdout)
                        guard let presence, await presence.wait(active: true, deadline: deadline) else { return }
                        print("video.viewer_active capture=on datagrams=\(presence.datagramsHeard)")
                        fflush(stdout)
                    },
                    make: { target, ticket in
                        sessionIndex += 1
                        let index = sessionIndex, startedAt = Date()
                        let (capture, encoder, picture, number) = try makeCapture(target, ticket)
                        return RecoverableCapture(
                            number: number,
                            start: { [w = picture.width, h = picture.height, fps = o.fps, fullRange = o.colorRange == "full",
                                      cursor = o.captureCursor, depth = o.captureQueueDepth, inputCapture = o.inputCapture] in
                                try await capture.start(display: target.display, targetWidth: w, targetHeight: h, picture: picture,
                                                        fps: fps, fullRange: fullRange, showsCursor: cursor,
                                                        queueDepth: depth, inputCapture: inputCapture)
                                print("Capture started. Move windows around to create motion.")
                            },
                            stop: { try await capture.stopConfirmed() },
                            isChange: { current in
                                current.displayID != target.displayID ||
                                    (autoResolution && !current.sameCapture(as: target)) ||
                                    !picture.holds(displayWidth: current.pixelWidth, displayHeight: current.pixelHeight)
                            },
                            ended: { ending in
                                print("Capture session \(index) complete: \(encoder.statsLine()) seconds=\(String(format: "%.1f", Date().timeIntervalSince(startedAt))) \(keyframeGate.statsLine()) display_reconfigurations=\(DisplayChangeMonitor.shared.reconfigurationCount)")
                                switch ending {
                                case .displayChanged(let current):
                                    print("Display changed: \(target.summary) -> \(current.summary); restarting capture\(autoResolution ? " at native framebuffer size" : "")")
                                case .viewerLeft:
                                    print("video.viewer_idle silence_s=\(String(format: "%.1f", presence?.silenceSeconds() ?? -1)) capture=stopped encode=stopped udp=stopped")
                                case .failed, .over:
                                    break
                                }
                                fflush(stdout)
                            })
                    })
            }
            while recovery == nil, deadline.map({ Date() < $0 }) ?? true {
                // Both before the look at the rule: a stop that comes after it
                // wakes the loop as soon as there is a capture to end.
                let displayGeneration = DisplayChangeMonitor.shared.currentGeneration
                let stops = watch?.timesStopped ?? 0
                if let watch, watch.isStoppedByUser {
                    // Not even after a display change, for whoever is there.
                    if let captureNumber { capturedPicture.end(captureNumber) }
                    await watch.waitWhileStopped(deadline: deadline)
                    continue
                }
                if let presence, !presence.isActive() {
                    // No viewer: no capture, no encode, nothing sent.
                    if let captureNumber { capturedPicture.end(captureNumber) }
                    print("video.viewer_wait capture=off")
                    fflush(stdout)
                    guard await presence.wait(active: true, deadline: deadline) else { break }
                    print("video.viewer_active capture=on datagrams=\(presence.datagramsHeard)")
                    fflush(stdout)
                    continue
                }
                sessionIndex += 1
                let target = try await DisplayModeResolver.captureTarget(pinnedDisplayID: o.displayID)
                let (capture, encoder, picture, number) = try makeCapture(target)
                let targetWidth = picture.width, targetHeight = picture.height
                let sessionStart = Date()
                do {
                    try await capture.start(display: target.display,
                                            targetWidth: Int(targetWidth), targetHeight: Int(targetHeight), picture: picture, fps: o.fps,
                                            fullRange: o.colorRange == "full", showsCursor: o.captureCursor,
                                            queueDepth: o.captureQueueDepth, inputCapture: o.inputCapture)
                } catch {
                    capturedPicture.end(number)
                    if let watch, watch.timesStopped != stops {
                        watch.logEnd(.picture, await capture.stop())
                        continue
                    }
                    throw error
                }
                print("Capture started. Move windows around to create motion.")

                // Follow display changes (a display added or removed, the main
                // display changing, a resolution or HiDPI change). Sleeps until
                // CoreGraphics reports a reconfiguration or the frames show one
                // (ScreenCaptureHost), with no timer, then looks up
                // ScreenCaptureKit a few times while it settles.
                // The viewer going quiet wakes it too (a watcher signals on every idle
                // transition, not only the first).
                let changedTarget: CaptureTarget? = await DisplayFollower.waitForChangeOrViewerIdle(
                    monitor: .shared, since: displayGeneration, deadline: deadline, presence: presence,
                    sleep: { if let watch { await watch.sleep($0, since: stops) } else { try? await Task.sleep(for: $0) } },
                    query: { try? await DisplayModeResolver.captureTarget(pinnedDisplayID: o.displayID) },
                    isChange: { current in
                        current.displayID != target.displayID ||
                            (autoResolution && !current.sameCapture(as: target)) ||
                            // --width and --height stay, the picture's place in them may not.
                            !picture.holds(displayWidth: current.pixelWidth, displayHeight: current.pixelHeight)
                    },
                    alsoStop: { watch.map { $0.timesStopped != stops } ?? false })
                // Before the deadline, nil means the viewer went quiet.
                let viewerIdle = changedTarget == nil && presence != nil && (deadline.map { Date() < $0 } ?? true)
                let silence = presence?.silenceSeconds() ?? -1

                let notEnded = await capture.stop()
                print("Capture session \(sessionIndex) complete: \(encoder.statsLine()) seconds=\(String(format: "%.1f", Date().timeIntervalSince(sessionStart))) \(keyframeGate.statsLine()) display_reconfigurations=\(DisplayChangeMonitor.shared.reconfigurationCount)")
                if let watch, watch.timesStopped != stops {
                    watch.logEnd(.picture, notEnded)
                    continue
                }

                if let changedTarget {
                    print("Display changed: \(target.summary) -> \(changedTarget.summary); restarting capture\(autoResolution ? " at native framebuffer size" : "")")
                    continue
                }
                capturedPicture.end(number)
                if viewerIdle {
                    print("video.viewer_idle silence_s=\(String(format: "%.1f", silence)) capture=stopped encode=stopped udp=stopped")
                    fflush(stdout)
                    continue
                }
                break
            }
            if let control { print("Control complete: \(control.statsLine())") }
            if let mouseUDP { print("Mouse UDP complete: \(mouseUDP.statsLine())") }
            if let audio { print("Audio complete: \(audio.statsLine())") }
            print("Wrote: \(outputURL.path)")
        } catch {
            fputs("Fatal: \(error.localizedDescription)\n", stderr)
            exit(1)
        }
    }
}

/// Rate limit for viewer keyframe requests (any thread). 150 ms coalesces
/// the viewer's 100 ms re-requests for one loss into one IDR, but still
/// answers a new loss almost at once, like the pre-bundle host (no gate).
final class KeyframeRequestGate: @unchecked Sendable {
    private let lock = NSLock()
    private let minimumInterval: TimeInterval
    private var lastForced: Date?
    private var forwarded: UInt64 = 0
    private var suppressed: UInt64 = 0

    init(minimumInterval: TimeInterval) { self.minimumInterval = minimumInterval }

    /// True when a forced keyframe may be sent now; records it if so.
    func allow(now: Date = Date()) -> Bool {
        lock.lock(); defer { lock.unlock() }
        if let lastForced, now.timeIntervalSince(lastForced) < minimumInterval {
            suppressed &+= 1
            return false
        }
        lastForced = now
        forwarded &+= 1
        return true
    }

    /// A keyframe forced by the host itself (capture restart) counts too.
    func markForced(now: Date = Date()) {
        lock.lock(); lastForced = now; lock.unlock()
    }

    func statsLine() -> String {
        lock.lock(); defer { lock.unlock() }
        return "keyframe_requests_forwarded=\(forwarded) keyframe_requests_suppressed=\(suppressed)"
    }
}
