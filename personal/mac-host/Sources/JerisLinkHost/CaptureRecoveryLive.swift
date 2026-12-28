import CoreGraphics
import Foundation
@preconcurrency import ScreenCaptureKit

/// The macOS side of CaptureRecovery.
extension CaptureFailure {
    init(_ error: any Error) {
        if let known = error as? CaptureFailure {
            self = known
            return
        }
        let ns = error as NSError
        let kind: Kind
        if let code = (error as? SCStreamError)?.code {
            switch code {
            case .noDisplayList, .noCaptureSource: kind = .noDisplay
            case .userDeclined: kind = .notAllowed
            case .userStopped: kind = .stoppedByUser
            default: kind = .other
            }
        } else if ns.domain == DisplayModeResolver.noDisplayDomain || ns.domain == DisplayModeResolver.noSizeDomain {
            // No display, or one that has no size yet.
            kind = .noDisplay
        } else {
            kind = .other
        }
        self.init(kind, "\(ns.localizedDescription) (\(ns.domain) \(ns.code))")
    }

    /// ScreenCaptureKit's answer to stopping a stream that has already stopped
    /// or never ran.
    static func meansAlreadyStopped(_ error: any Error) -> Bool {
        (error as? SCStreamError)?.code == .attemptToStopStreamState
    }
}

extension CaptureRecovery where Target == CaptureTarget {
    /// `session`: with a session link, a viewer that is heard but has no
    /// session gets nothing, so there is nothing to start a capture for.
    static func live(pinnedDisplayID: CGDirectDisplayID?, presence: ViewerPresence?, session: UDPSessionState?,
                     deadline: Date?) -> CaptureRecovery {
        let sleep: @Sendable (Duration) async -> Void = { try? await Task.sleep(for: $0, clock: .suspending) }
        return CaptureRecovery(Environment(
            findTarget: {
                do {
                    return try await DisplayModeResolver.captureTarget(pinnedDisplayID: pinnedDisplayID)
                } catch {
                    throw CaptureFailure(error)
                }
            },
            viewer: {
                guard presence?.isActive() ?? true else { return .gone }
                return session.map { $0.session != nil } ?? true ? .ready : .noSession
            },
            datagramsHeard: { presence?.datagramsHeard ?? 0 },
            mayCapture: { CGPreflightScreenCaptureAccess() },
            displayChanges: { DisplayChangeMonitor.shared.reconfigurationCount },
            ended: { deadline.map { Date() >= $0 } ?? false },
            now: { DispatchTime.now().uptimeNanoseconds },
            sleep: sleep,
            timeLimit: sleep,
            log: { VideoService.log($0) },
            wake: { DisplayChangeMonitor.shared.signal() }))
    }
}
