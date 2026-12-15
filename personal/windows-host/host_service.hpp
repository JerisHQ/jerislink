#pragma once

// H7a: the JerisLinkHost service's decisions, with no Windows calls, so
// host_test.cpp checks them on any platform. host_service_win.cpp does the
// Windows side.
//
// The service ("JerisLinkHost.exe --service [host options]") runs as
// LocalSystem in session 0 and never listens on the network. It starts one
// agent ("JerisLinkHost.exe --agent [host options]") in the console
// session, as SYSTEM, on winsta0\default, inside a job object that ends it
// with the service, and keeps exactly one running:
//   - The console session or the user logged on there changed (a logon, a
//     logoff, a user switch, a remote session taking the console): the
//     agent is ended and a new one starts at once for the new session.
//   - No console session (0xFFFFFFFF, or session 0 while Windows starts or
//     ends): no agent until there is one.
//   - The agent ended by itself: started again after a delay
//     (Supervisor). A settings problem (64 bad options, 77 not elevated,
//     78 no password or no listen address) is retried every 30 s, logged
//     once per code and then every 10 minutes; anything else (2 a port
//     taken, a crash) backs off 1, 2, 4 ... 60 s, back to 1 s once an agent
//     ran for 60 s.
//   - The agent ended with 0x40010004 (DBG_TERMINATE_PROCESS: Windows ends
//     a session's processes with it when the user signs out, about a
//     second before the service hears of the logoff; but anything may end
//     a process with that code, so the code alone proves nothing): no new
//     agent while the service waits up to 10 s for proof (SignOutCheck),
//     judged by when the proof happened, not by when the service looked: a
//     logoff of that session heard after the agent started, or Windows
//     saying nobody is signed in to that session now. Either is a
//     sign-out, not a crash. Another user's logon in that session is
//     logged apart, as an identity change: the old logon is gone, but that
//     alone does not say why its agent ended. After either, the logon that
//     ended never gets an agent again, and in that session a user the
//     service cannot read gets none until Windows says nobody is signed in
//     there or shows a new logon there; the next agent starts for what the
//     console shows. Without proof within 10 s it is a crash: logged as
//     one, counted and backed off.
// The agent is the host itself (host_main.cpp): it needs a password before
// it listens, as always. Its file work runs as the console session's user
// (host_user_context.hpp, SessionContext).
//
// The exe and every folder above it must be writable only by SYSTEM,
// Administrators and TrustedInstaller (pathTrust): a SYSTEM service started
// from a folder a user can write to would run that user's code.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

namespace jlh::service {

// ---- Exit codes

// The host's (and so the agent's) exits the supervisor tells apart.
constexpr uint32_t kHostBadOptions = 64;
constexpr uint32_t kHostNotElevated = 77;
constexpr uint32_t kHostNotConfigured = 78;   // no password, or no listen address
constexpr uint32_t kHostBindFailed = 2;
// Windows ends the processes of a session the user signs out of with
// DBG_TERMINATE_PROCESS, the agent too (it runs as SYSTEM, but in that
// session), before WTS_SESSION_LOGOFF reaches the service. Review of #102
// r6 (item 1): any process may end the agent with this code too, so it
// only makes the service look for proof of a sign-out (SignOutCheck).
constexpr uint32_t kSessionEnded = 0x40010004u;
// The service's own, as its service-specific exit code (sc query shows it).
constexpr uint32_t kServiceBadOptions = 1;
constexpr uint32_t kServiceUnsafePath = 2;
constexpr uint32_t kServiceNotSystem = 3;
constexpr uint32_t kServiceFailed = 4;        // the service's own setup (job object, log) failed
// "JerisLinkHost.exe --service" started from a console, not by the service
// control manager.
constexpr int kNotFromScm = 64;

// MaybeSignOut: 0x40010004, decided by SignOutCheck as SessionEnd (a
// sign-out), IdentityChanged (another logon in that session) or Crash.
// exitKind() never gives SessionEnd or IdentityChanged.
enum class ExitKind { Config, Crash, MaybeSignOut, SessionEnd, IdentityChanged };

inline ExitKind exitKind(uint32_t code) {
    if (code == kHostBadOptions || code == kHostNotElevated || code == kHostNotConfigured) return ExitKind::Config;
    if (code == kSessionEnded) return ExitKind::MaybeSignOut;
    return ExitKind::Crash;
}

inline const char* exitKindName(ExitKind k) {
    switch (k) {
    case ExitKind::Config: return "config";
    case ExitKind::MaybeSignOut: return "pending";
    case ExitKind::IdentityChanged: return "identity_changed";
    case ExitKind::SessionEnd: return "session_end";
    case ExitKind::Crash: break;
    }
    return "crash";
}

// ---- Restart policy

class Supervisor {
public:
    static constexpr uint64_t kConfigRetryMs = 30'000;
    static constexpr uint64_t kCrashFirstMs = 1'000;
    static constexpr uint64_t kCrashMaxMs = 60'000;
    static constexpr uint64_t kStableMs = 60'000;   // an agent that ran this long resets the backoff
    static constexpr uint64_t kConfigLogEveryMs = 600'000;
    // After an exit with 0x40010004: how long the service waits for proof
    // of a sign-out (SignOutCheck) before it counts the exit as a crash.
    static constexpr uint64_t kSessionEndWaitMs = 10'000;

    // The agent ended with `code` after `ranMs`: how long to wait before
    // the next one.
    uint64_t exited(uint32_t code, uint64_t ranMs) {
        if (ranMs >= kStableMs) crashes_ = 0;
        const ExitKind kind = exitKind(code);
        if (kind == ExitKind::Config) return kConfigRetryMs;
        // Not decided yet (SignOutCheck): the backoff waits for the decision.
        if (kind == ExitKind::MaybeSignOut) return kSessionEndWaitMs;
        return crashDelay();
    }
    // SignOutCheck found no proof of a sign-out after an exit with
    // 0x40010004: a crash after all, counted and backed off as one (from
    // the decision). A sign-out leaves the backoff where it was.
    uint64_t notSignedOut() { return crashDelay(); }
    // A new console session or user: the next agent starts at once, with
    // a fresh backoff.
    void sessionChanged() { crashes_ = 0; }
    int crashes() const { return crashes_; }

    // Whether to log this exit: always for a crash or a 0x40010004 exit; a
    // settings exit once per code, and again every 10 minutes while it lasts.
    bool logExit(uint32_t code, uint64_t nowMs) {
        if (exitKind(code) != ExitKind::Config) {
            lastConfig_.reset();
            return true;
        }
        if (lastConfig_ && *lastConfig_ == code && nowMs - lastConfigLogMs_ < kConfigLogEveryMs) return false;
        lastConfig_ = code;
        lastConfigLogMs_ = nowMs;
        return true;
    }

private:
    uint64_t crashDelay() {
        const int n = std::min(crashes_, 6);   // 1 << 6 s = 64 s, capped below
        ++crashes_;
        return std::min<uint64_t>(kCrashFirstMs << n, kCrashMaxMs);
    }

    int crashes_ = 0;
    std::optional<uint32_t> lastConfig_;
    uint64_t lastConfigLogMs_ = 0;
};

// ---- What the agent runs for

constexpr uint32_t kNoSession = 0xFFFFFFFFu;

struct SessionKey {
    uint32_t session = kNoSession;   // WTSGetActiveConsoleSessionId
    uint64_t logon = 0;              // the logon id of the user logged on there; 0 none (the sign-in screen)
    bool operator==(const SessionKey& o) const { return session == o.session && logon == o.logon; }
    bool operator!=(const SessionKey& o) const { return !(*this == o); }
};

// An agent can run there: a real console session (not 0, the services'
// session, and not "none").
inline bool runnable(const SessionKey& k) { return k.session != kNoSession && k.session != 0; }

// What the console showed, and when the service had the answer: the time is
// read after the query returns (review of #102 r8), so a proof that a slow
// query gave only after the deadline is late, even if the query began in
// time.
struct ConsoleSeen {
    SessionKey key;
    bool noUser = false;   // Windows said nobody is signed in there
    uint64_t atMs = 0;     // when the query returned
};

template <class Query, class Clock>
ConsoleSeen seeConsole(Query&& query, Clock&& clock) {
    ConsoleSeen s;
    s.key = query(s.noUser);
    s.atMs = clock();
    return s;
}

// ---- Whether an exit with 0x40010004 was a sign-out

// Review of #102 r6 (items 1 and 2), r7 (items 1 and 2) and r8. The exit code
// alone proves nothing (anything may end a process with
// DBG_TERMINATE_PROCESS), so after such an exit (begin) the service starts
// no agent and waits, up to kSessionEndWaitMs, for proof. A proof counts
// only if it happened before the deadline, judged by when it happened, not
// by when step() runs (the loop may look late):
//   - logoff: a WTS_SESSION_LOGOFF for the agent's session, heard after
//     the agent started (not one from before, of an earlier session with
//     the same number); it happened when the service control handler heard
//     it (its tick);
//   - no_user: the console in that session, and Windows says nobody is
//     signed in there (WTSQueryUserToken failed with ERROR_NO_TOKEN; a
//     token it could not read for another reason is no proof); only for an
//     agent that ran for a user; it happened when the first query that
//     showed it returned (seeConsole), not when that query began.
// Either is a sign-out (signedOut, SessionEnd). Apart from these:
//   - new_logon: the console in that session with another user's logon
//     (identityChanged, IdentityChanged): the old logon is gone, but that
//     alone does not say why its agent ended, so it is not logged as a
//     sign-out; also judged by when that query returned.
// After a sign-out or an identity change the logon that ended never gets
// an agent again (Windows does not reuse a logon id while it runs), and
// the agent's session is held, wherever the console was when it was
// decided and however often it leaves and comes back: there a user the
// service could not read gets no agent until the console shows that
// session with nobody signed in, as Windows says, or with a new logon
// (release). No proof by the deadline: a crash (notSignedOut).
// The capture and input gate (LockGate) is not changed by any of this:
// whatever agent runs, it still shows and drives only an unlocked user
// desktop.
class SignOutCheck {
public:
    static constexpr uint64_t kWaitMs = Supervisor::kSessionEndWaitMs;
    static constexpr size_t kKeepLogoffs = 16;
    static constexpr size_t kKeepEnded = 64;

    enum class Outcome { none, pending, signedOut, identityChanged, notSignedOut };
    enum class Why { none, logoff, new_logon, no_user, not_confirmed };
    // Why no agent may start now: waiting for proof; the console shows the
    // logon that ended; a held session shows a user the service could not
    // read.
    enum class Hold { none, pending, signed_out, user_unknown };

    // A WTS_SESSION_LOGOFF for `session`, heard at `tickMs` (the service
    // control handler's GetTickCount64).
    void logoff(uint32_t session, uint64_t tickMs) {
        logoffs_.push_back({session, tickMs});
        if (logoffs_.size() > kKeepLogoffs) logoffs_.erase(logoffs_.begin());
    }

    // The agent that ran for `key` since `startedMs` ended with 0x40010004;
    // the service saw it at `nowMs`.
    void begin(const SessionKey& key, uint64_t startedMs, uint64_t nowMs) {
        pending_ = true;
        key_ = key;
        startedMs_ = startedMs;
        noticedMs_ = nowMs;
        why_ = Why::none;
        waitedMs_ = 0;
    }

    // Each turn of the service's loop, with what the console shows
    // (`noUser`: Windows said nobody is signed in there) and when the
    // query that showed it returned (`seenMs`). Gives the decision once
    // (signedOut, identityChanged or notSignedOut), pending while it waits,
    // none otherwise.
    Outcome step(const SessionKey& console, bool noUser, uint64_t seenMs) {
        const Outcome o = pending_ ? judge(console, noUser, seenMs) : Outcome::none;
        release(console, noUser);
        return o;
    }
    Outcome step(const ConsoleSeen& c) { return step(c.key, c.noUser, c.atMs); }

    // Whether an agent may start for what the console shows (after step()
    // in the same turn).
    Hold hold(const SessionKey& console, bool noUser) const {
        if (pending_) return Hold::pending;
        if (console.logon && hasEnded(console.logon)) return Hold::signed_out;
        if (console.logon == 0 && !noUser && isHeld(console.session)) return Hold::user_unknown;
        return Hold::none;
    }

    bool pending() const { return pending_; }
    uint64_t deadline() const { return noticedMs_ + kWaitMs; }
    // The last decision's reason, and how long after the exit its proof
    // happened (for a crash: how long after the exit it was decided).
    Why why() const { return why_; }
    uint64_t waitedMs() const { return waitedMs_; }
    const SessionKey& key() const { return key_; }

private:
    struct Logoff {
        uint32_t session;
        uint64_t tickMs;
    };

    Outcome judge(const SessionKey& console, bool noUser, uint64_t seenMs) {
        const uint64_t until = deadline();
        // The first logoff of the agent's session heard since it started:
        // a proof when it was heard, whenever step() sees it.
        std::optional<uint64_t> logoffMs;
        for (const auto& l : logoffs_)
            if (l.session == key_.session && l.tickMs >= startedMs_ && (!logoffMs || l.tickMs < *logoffMs))
                logoffMs = l.tickMs;
        if (logoffMs && *logoffMs < until) return decide(Why::logoff, *logoffMs);
        // What the console shows: a proof when the query returned, if that
        // is in time.
        if (seenMs < until && console.session == key_.session && key_.logon != 0) {
            if (console.logon == 0 && noUser) return decide(Why::no_user, seenMs);
            if (console.logon != 0 && console.logon != key_.logon) return decide(Why::new_logon, seenMs);
        }
        if (seenMs >= until) return decide(Why::not_confirmed, seenMs);
        return Outcome::pending;
    }

    Outcome decide(Why w, uint64_t atMs) {
        pending_ = false;
        why_ = w;
        waitedMs_ = atMs > noticedMs_ ? atMs - noticedMs_ : 0;
        if (w == Why::not_confirmed) return Outcome::notSignedOut;
        if (key_.logon) {
            ended_.push_back(key_.logon);
            if (ended_.size() > kKeepEnded) ended_.erase(ended_.begin());
        }
        if (!isHeld(key_.session)) held_.push_back(key_.session);
        return w == Why::new_logon ? Outcome::identityChanged : Outcome::signedOut;
    }

    // The console in a held session with nobody signed in, as Windows
    // says, or with a logon that did not end: no longer held.
    void release(const SessionKey& console, bool noUser) {
        if (console.logon == 0 ? !noUser : hasEnded(console.logon)) return;
        held_.erase(std::remove(held_.begin(), held_.end(), console.session), held_.end());
    }

    bool hasEnded(uint64_t logon) const { return std::find(ended_.begin(), ended_.end(), logon) != ended_.end(); }
    bool isHeld(uint32_t session) const { return std::find(held_.begin(), held_.end(), session) != held_.end(); }

    bool pending_ = false;
    SessionKey key_;
    uint64_t startedMs_ = 0, noticedMs_ = 0;
    Why why_ = Why::none;
    uint64_t waitedMs_ = 0;
    std::vector<Logoff> logoffs_;
    std::vector<uint64_t> ended_;    // logon ids that ended
    std::vector<uint32_t> held_;     // sessions held, each once; only release() frees one
};

inline const char* signOutWhyName(SignOutCheck::Why w) {
    switch (w) {
    case SignOutCheck::Why::logoff: return "logoff";
    case SignOutCheck::Why::new_logon: return "new_logon";
    case SignOutCheck::Why::no_user: return "no_user";
    case SignOutCheck::Why::not_confirmed: return "not_confirmed";
    case SignOutCheck::Why::none: break;
    }
    return "none";
}

inline const char* signOutHoldName(SignOutCheck::Hold h) {
    switch (h) {
    case SignOutCheck::Hold::pending: return "pending";
    case SignOutCheck::Hold::signed_out: return "signed_out";
    case SignOutCheck::Hold::user_unknown: return "user_unknown";
    case SignOutCheck::Hold::none: break;
    }
    return "none";
}

// ---- The host options the service passes on to the agent

// Options that make the host do something else than serve (or that only
// the service adds) are refused in the service's command line; everything
// else is checked by the host's own option parser.
inline std::optional<std::string> serviceOptionRefusal(const std::vector<std::string>& args) {
    static const char* const kRefused[] = {"--probe",       "--connection-settings", "--audio-probe",
                                           "--video-bench", "--snapshot",            "--seconds",
                                           "--send-to",     "--send-to-too-many",    "--install-send-to",
                                           "--service",     "--agent",               "--audio-probe-keepalive-fault",
                                           "--check-service-path", "--check-service-folder", "--autostart"};
    for (const auto& a : args)
        for (const char* r : kRefused)
            if (a == r) return a + " does not go with --service";
    return std::nullopt;
}

// One argument for a Windows command line, quoted so CommandLineToArgvW
// and the C runtime read it back unchanged.
template <class S>
S quoteArg(const S& a) {
    using C = typename S::value_type;
    if (!a.empty() && a.find_first_of(S{C(' '), C('\t'), C('\n'), C('\v'), C('"')}) == S::npos) return a;
    S out(1, C('"'));
    size_t slashes = 0;
    for (C c : a) {
        if (c == C('\\')) {
            ++slashes;
            continue;
        }
        if (c == C('"')) out.append(slashes * 2 + 1, C('\\'));
        else out.append(slashes, C('\\'));
        slashes = 0;
        out.push_back(c);
    }
    out.append(slashes * 2, C('\\'));
    out.push_back(C('"'));
    return out;
}

// ---- The desktop the agent shows and drives

// A desktop's name against `lower` (lower case ASCII), ignoring case.
inline bool desktopNamed(const std::wstring& name, const wchar_t* lower) {
    size_t i = 0;
    for (; i < name.size() && lower[i]; ++i) {
        wchar_t c = name[i];
        if (c >= L'A' && c <= L'Z') c = wchar_t(c - L'A' + L'a');
        if (c != lower[i]) return false;
    }
    return i == name.size() && !lower[i];
}

// Review of #102 (item 4): the agent runs as SYSTEM, which may open the
// secure desktops ("Winlogon": the UAC prompt, the sign-in screen, the lock
// screen for a moment). H7a captures and injects only while the user's own
// desktop ("Default") takes the input and the session is unlocked
// (LockGate, below); any other name, or "" (the input desktop could not be
// opened), means no picture and no input. H7b and H7c decide the secure
// desktops.
inline bool normalDesktop(const std::wstring& inputDesktop) { return desktopNamed(inputDesktop, L"default"); }

// The secure desktop: the sign-in screen, the lock screen's password box,
// the UAC prompt.
inline bool winlogonDesktop(const std::wstring& name) { return desktopNamed(name, L"winlogon"); }

// Whether the console session is locked. The input desktop's name alone
// does not tell: on Windows 11 the lock screen takes "Winlogon" only for a
// moment, then the input desktop is "Default" again while the session
// stays locked and the lock screen is what "Default" shows. Unknown (the
// session could not be asked) counts as locked.
enum class SessionLock { unknown, unlocked, locked };

// From WTSINFOEX_LEVEL1's SessionFlags: WTS_SESSIONSTATE_LOCK (0) and
// WTS_SESSIONSTATE_UNLOCK (1) on Windows 10 and later (Windows 7 and
// Server 2008 R2 had the two swapped); anything else, unknown.
inline SessionLock sessionLockFromFlags(long flags) {
    return flags == 0 ? SessionLock::locked : flags == 1 ? SessionLock::unlocked : SessionLock::unknown;
}

// For the log ("locked=1").
inline const char* sessionLockName(SessionLock l) {
    return l == SessionLock::unlocked ? "0" : l == SessionLock::locked ? "1" : "unknown";
}

// Review of #102 r3: whether this session's lock screen is up, asked apart
// from the session's lock state. LogonUI.exe shows the lock screen and the
// sign-in screen: Windows starts it in the session at the lock and it ends
// after the unlock (it does not run while the user works). A late lock
// event and a session that still answers "unlocked" do not make it go
// away, so while it runs the gate stays closed. Unknown (the processes
// could not be listed) counts as up.
enum class LockScreen { unknown, absent, shown };

// For the log ("lock_screen=1").
inline const char* lockScreenName(LockScreen l) {
    return l == LockScreen::absent ? "0" : l == LockScreen::shown ? "1" : "unknown";
}

// Whether a process (its session and image name, from the list of all
// processes) is the lock screen of session `session`: LogonUI.exe there,
// the name compared without regard to case.
inline bool lockScreenProcess(unsigned long processSession, const wchar_t* name, unsigned long session) {
    if (processSession != session || !name) return false;
    static const wchar_t kName[] = L"logonui.exe";
    size_t i = 0;
    for (; kName[i]; ++i) {
        wchar_t c = name[i];
        if (c >= L'A' && c <= L'Z') c = wchar_t(c - L'A' + L'a');
        if (c != kName[i]) return false;
    }
    return name[i] == 0;
}

// WM_WTSSESSION_CHANGE codes (winuser.h) the gate acts on.
constexpr unsigned long kWtsSessionLock = 7;    // WTS_SESSION_LOCK
constexpr unsigned long kWtsSessionUnlock = 8;  // WTS_SESSION_UNLOCK

// How old the last answer may be before the gate asks the session again.
constexpr uint64_t kLockAskMs = 250;

// Review of #102 r2 (fail-open on a late lock notice): after any change of
// the input desktop's name, the user's own desktop has to hold this long
// before the gate opens again. On Windows 11 the lock shows "Winlogon" for
// about 0.6 s and then "Default" again, still locked; the lock event came
// about 0.1 s after the switch on a test host. A UAC prompt that ends gives
// the picture and input back this much later. Review of #102 r3: this wait
// alone does not keep the gate closed for a lock event later than that
// while the session still answers "unlocked"; the lock screen (LockScreen)
// does.
constexpr uint64_t kDesktopSettleMs = 1000;

// Why the gate is closed (the log's why=), or open.
enum class GateWhy {
    open,
    events_pending,  // the lock-watch window is not registered yet
    events_off,      // registering failed, or the watch ended: closed for good
    lock_event,      // WTS_SESSION_LOCK came, and no WTS_SESSION_UNLOCK since
    not_asked,       // the session was not asked since the last event
    locked,          // the session says it is locked
    unknown,         // the session could not be asked or gave no answer
    lock_screen,     // LogonUI.exe runs in this session (review of #102 r3)
    lock_screen_unknown,  // the processes could not be listed
    desktop,         // another desktop takes the input (UAC prompt, sign-in screen, "")
    settle,          // the user's own desktop again, less than kDesktopSettleMs ago
};

inline const char* gateWhyName(GateWhy w) {
    switch (w) {
    case GateWhy::open: return "open";
    case GateWhy::events_pending: return "events_pending";
    case GateWhy::events_off: return "events_off";
    case GateWhy::lock_event: return "lock_event";
    case GateWhy::not_asked: return "not_asked";
    case GateWhy::locked: return "locked";
    case GateWhy::unknown: return "unknown";
    case GateWhy::lock_screen: return "lock_screen";
    case GateWhy::lock_screen_unknown: return "lock_screen_unknown";
    case GateWhy::desktop: return "desktop";
    case GateWhy::settle: return "settle";
    }
    return "unknown";
}

// H7b: what the agent does while the session is locked or another desktop
// takes the input (the registry's SecureDesktop value, host_config_win.hpp).
//   follow (the default): capture and input follow the input desktop, so a
//     UAC prompt, the lock screen and the sign-in screen are seen and driven
//     from the viewer; clipboard and file work wait for the user's own
//     desktop (LockGate open);
//   pause: H7a's gate, nothing from or to those desktops.
enum class SecureDesktopMode { follow, pause };

inline const char* secureDesktopModeName(SecureDesktopMode m) {
    return m == SecureDesktopMode::follow ? "follow" : "pause";
}

// The registry's text: unset is follow; "follow" or "pause" (any case);
// anything else is pause, the narrower one, and `bad` says so.
inline SecureDesktopMode secureDesktopModeFrom(const std::string& v, bool set, bool& bad) {
    bad = false;
    if (!set) return SecureDesktopMode::follow;
    std::string l;
    for (char c : v) l.push_back(c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c);
    if (l == "follow") return SecureDesktopMode::follow;
    if (l == "pause") return SecureDesktopMode::pause;
    bad = true;
    return SecureDesktopMode::pause;
}

// H7b follow mode: input to the input desktop (LockGate::followInput).
enum class FollowInput {
    on,
    await_frame,  // the viewer has not shown a frame of this desktop yet (FRAME_SHOWN)
    user_only,    // a viewer that sends no FRAME_SHOWN, and the gate is closed: H7a's rule
    settle,       // the same, the user's own desktop again less than kDesktopSettleMs ago
    dropped,      // the input desktop could not be named
};

inline const char* followInputName(FollowInput f) {
    switch (f) {
    case FollowInput::on: return "on";
    case FollowInput::await_frame: return "await_frame";
    case FollowInput::user_only: return "user_only";
    case FollowInput::settle: return "settle";
    case FollowInput::dropped: return "dropped";
    }
    return "dropped";
}

// H7b follow mode: a log line for input that went to a secure desktop (an
// input desktop other than the user's own, normalDesktop: the UAC prompt,
// the sign-in and lock credential screens), so that a hand test can match
// a viewer's click to the host. What was pressed is never written. Each
// mouse button press: "desktop.input sent=button desktop=<name> visit=<n>
// n=<presses on this visit>". Keys: at most one line every kKeyLineMs,
// "desktop.input sent=key desktop=<name> visit=<n>", with no count and no
// key. Moves, wheel turns and releases: none.
enum class SentInput { other, button, key };

class SecureInputLog {
public:
    static constexpr uint64_t kKeyLineMs = 1000;

    // `kind` went to the input desktop `desktop` on visit `visit`
    // (LockGate::epoch) at `nowMs`: the line to log, or "" for none.
    std::string sent(const std::wstring& desktop, uint64_t visit, SentInput kind, uint64_t nowMs) {
        if (kind == SentInput::other || desktop.empty() || normalDesktop(desktop)) return {};
        if (visit != visit_) {
            visit_ = visit;
            buttons_ = 0;
            keyLogged_ = false;
        }
        const std::string where = " desktop=" + printable(desktop) + " visit=" + std::to_string(visit);
        if (kind == SentInput::button) {
            ++buttons_;
            return "desktop.input sent=button" + where + " n=" + std::to_string(buttons_);
        }
        if (keyLogged_ && nowMs - keyAtMs_ < kKeyLineMs) return {};
        keyLogged_ = true;
        keyAtMs_ = nowMs;
        return "desktop.input sent=key" + where;
    }

private:
    static std::string printable(const std::wstring& w) {
        std::string n;
        for (wchar_t c : w) n.push_back(c > 0x20 && c < 0x7F ? char(c) : '?');
        return n;
    }
    uint64_t visit_ = 0;
    uint64_t buttons_ = 0;
    uint64_t keyAtMs_ = 0;
    bool keyLogged_ = false;
};

// The gate's state (desktop_gate_win.hpp keeps one, under its mutex; no
// Windows calls here, so host_test drives it). Review of #102 r2: it fails
// closed. It opens only when all of these hold, else check() says why not:
//   - the lock-watch window gets this session's events (eventsOn); before
//     that, and for good once registering failed or the watch ended
//     (eventsOff), it stays closed;
//   - no WTS_SESSION_LOCK without a WTS_SESSION_UNLOCK after it: a lock
//     event holds the gate closed whatever the session answers, until an
//     unlock event comes;
//   - the session's last answer was asked after the last event and says
//     unlocked (an answer from before an unlock event does not count, and
//     neither does one that says locked or could not be had);
//   - asked with it, the session's lock screen is not up (review of #102
//     r3: LogonUI.exe does not run in the session; a lock whose event is
//     late, with the session still answering "unlocked", keeps the gate
//     closed for as long as the lock screen is up, not just for
//     kDesktopSettleMs; a list that could not be had counts as up);
//   - the user's own desktop takes the input, and has for kDesktopSettleMs
//     when the input desktop changed.
// Each time the gate goes from open to closed, and at each lock event and
// eventsOff, closings() counts one: a frame captured before that count
// moved is never handed out after it (capture.cpp, host_main.cpp).
class LockGate {
public:
    // The lock-watch window is registered: events from now on. The session
    // has to be asked after this.
    void eventsOn() {
        if (events_ == Events::off) return;
        events_ = Events::on;
        ++seq_;
    }
    // Registering failed or the watch ended.
    void eventsOff() {
        if (events_ != Events::off) ++closings_;
        events_ = Events::off;
    }
    // A WM_WTSSESSION_CHANGE for this session (the WTS_* code). Every
    // event makes the last answer too old to count.
    // H7b r2 (review of #106 r2, item 2): a lock and an unlock each start a
    // new visit of the input desktop, whatever its name does (the lock
    // screen and the desktop after the unlock can both be "Default"), so
    // input waits for a frame captured after it (followInput).
    void event(unsigned long e) {
        ++seq_;
        if (e == kWtsSessionLock) {
            ++closings_;
            latched_ = true;
            newVisit();
            lockSeen_ = LockSeen::locked;
        } else if (e == kWtsSessionUnlock) {
            latched_ = false;
            newVisit();
            lockSeen_ = LockSeen::unlocked;
        }
    }
    // Ask the session now: never asked, an event since, the input desktop
    // changed, or the answer is kLockAskMs old.
    bool askDue(bool desktopChanged, uint64_t nowMs) const {
        return !asked_ || answerSeq_ != seq_ || desktopChanged || nowMs - askedAtMs_ >= kLockAskMs;
    }
    // The session's answer and its lock screen, asked after every event
    // recorded so far (the caller holds the lock events are recorded under
    // while it asks).
    void answer(SessionLock l, LockScreen screen, uint64_t nowMs) {
        answer_ = l;
        screen_ = screen;
        answerSeq_ = seq_;
        asked_ = true;
        askedAtMs_ = nowMs;
        // H7b r2 (item 2): a lock or an unlock that only the answers show
        // (its event late, or the watch gone) starts a new visit too. Only
        // a move between two known states: the first answer, and answers
        // that cannot tell, start none.
        const LockSeen now = lockedNow();
        if (now == LockSeen::unknown) return;
        if (lockSeen_ != LockSeen::unknown && now != lockSeen_) newVisit();
        lockSeen_ = now;
    }
    // The input desktop now (`name`, "" when it could not be named):
    // open, or why not.
    GateWhy check(const std::wstring& name, uint64_t nowMs) {
        if (name != desktop_) {
            desktop_ = name;
            changedAtMs_ = nowMs;
            settling_ = true;
            // H7b r1 (review item 2): a new visit of the input desktop; no
            // frame of it was sent or shown yet.
            newVisit();
        }
        const GateWhy w = why(nowMs);
        if (w == GateWhy::open) settling_ = false;
        if (wasOpen_ && w != GateWhy::open) ++closings_;
        wasOpen_ = w == GateWhy::open;
        return w;
    }
    // For the log's locked=: 1 while a lock event holds, else the last
    // answer if it counts, else unknown.
    SessionLock shown() const {
        if (latched_) return SessionLock::locked;
        if (!asked_ || answerSeq_ != seq_) return SessionLock::unknown;
        return answer_;
    }
    // For the log's lock_screen=: the last answer's, if it counts, else
    // unknown.
    LockScreen screen() const {
        if (!asked_ || answerSeq_ != seq_) return LockScreen::unknown;
        return screen_;
    }
    uint64_t closings() const { return closings_; }
    const std::wstring& desktop() const { return desktop_; }

    // H7b r1 (review item 4): one stretch of the input desktop, as clipboard
    // and file work hold it: the same visit (no change of the name) and no
    // closing of the gate (no lock event, no check that found it closed)
    // since it was taken. Taken while the gate is open, and asked again,
    // with the gate still open, right before anything lands or is sent.
    struct Stretch {
        uint64_t epoch = 0, closings = 0;
        bool operator==(const Stretch& o) const { return epoch == o.epoch && closings == o.closings; }
        bool operator!=(const Stretch& o) const { return !(*this == o); }
    };
    Stretch stretch() const { return Stretch{epoch_, closings_}; }

    // H7b follow mode (SecureDesktopMode::follow): whether input may go to
    // the input desktop check() was last given, whichever it is (the UAC
    // prompt and the sign-in screen too). Dropped while it could not be
    // named.
    // H7b r1 (review item 2): a name kept for a while is no proof that the
    // viewer shows that desktop yet. Each change of the name starts a new
    // visit (epoch()), and input to it is refused (dropped, never kept for
    // later: whatever was typed or queued for the desktop before is gone)
    // until the newest session's viewer says it presented a frame captured
    // on this visit: frameSent() keeps the ids of such frames sent,
    // frameShown() takes the viewer's MRC1 FRAME_SHOWN. Review of #106 r2
    // (item 1): only the id of a frame this host sent, on this visit, while
    // the connection the FRAME_SHOWN came on was the session's control
    // login proves it; an id not sent (later or earlier), one of another
    // visit, and one sent before that login prove nothing. A lock and an
    // unlock are new visits too (event(), answer()). The viewer sends
    // FRAME_SHOWN on the control connection its keys and clicks go on, so
    // whatever it sent before reaches the host before the proof, and is
    // refused. A viewer
    // that sends no FRAME_SHOWN (viewer(): an older one) gets H7a's rule
    // instead: input only while the gate is open (the user's own desktop,
    // unlocked, settled), none to a secure desktop.
    FollowInput followInput(uint64_t nowMs) const {
        if (desktop_.empty()) return FollowInput::dropped;
        if (!showsFrames_) {
            const GateWhy w = why(nowMs);
            if (w == GateWhy::open) return FollowInput::on;
            return w == GateWhy::settle ? FollowInput::settle : FollowInput::user_only;
        }
        return shownEpoch_ == epoch_ ? FollowInput::on : FollowInput::await_frame;
    }

    // The visit of the input desktop check() was last given: one more at
    // each change of its name, and (review of #106 r2, item 2) at each lock
    // and unlock (from 1). A frame captured on that desktop during this
    // visit carries it (frameSent); 0 is no visit.
    uint64_t epoch() const { return epoch_; }

    // The frames sent on this visit that a FRAME_SHOWN may name: the
    // newest this many (the viewer reports the newest frame it presented,
    // every 50 ms at most; at 60 fps about 4 s of frames).
    static constexpr size_t kSentKept = 256;

    // Whether the session `generation`'s viewer sends FRAME_SHOWN
    // (VIDEO_CONFIG caps 0x20), from its control connection `conn`. A note
    // for an older generation, or (review of #106 r2, item 1) from a
    // connection of this one that a later login replaced, is ignored; a
    // newer generation starts with nothing shown or sent.
    void viewer(uint64_t generation, uint64_t conn, bool showsFrames) {
        if (generation < generation_) return;
        if (generation == generation_ && conn != conn_) return;
        if (generation > generation_) {
            shownEpoch_ = 0;
            conn_ = conn;
            clearSent();
        }
        generation_ = generation;
        showsFrames_ = showsFrames;
    }
    // A control login of the session `generation`, on connection `conn`. A
    // new session (a takeover) is taken as one whose viewer sends no
    // FRAME_SHOWN until its VIDEO_CONFIG says otherwise; the same session
    // (the same viewer, reconnecting) keeps what its VIDEO_CONFIG said but
    // proves the visit again on the new connection, with a frame sent from
    // now on (review of #106 r2, item 1).
    void login(uint64_t generation, uint64_t conn) {
        if (generation < generation_) return;
        if (generation > generation_) showsFrames_ = false;
        generation_ = generation;
        conn_ = conn;
        shownEpoch_ = 0;
        clearSent();
    }
    bool showsFrames() const { return showsFrames_; }

    // Frame `fid` went to the session `generation`, captured on visit
    // `epoch` (0: not on the input desktop). Kept for frameShown() while it
    // is a frame of this visit sent to the newest session, and this visit
    // is not proven yet. True for the first one kept since the visit or
    // the login began (for the log).
    bool frameSent(uint64_t generation, uint64_t fid, uint64_t epoch) {
        if (epoch == 0 || epoch != epoch_ || fid == 0 || generation != generation_) return false;
        if (shownEpoch_ == epoch_) return false;
        sent_[sentCount_ % kSentKept] = fid;
        ++sentCount_;
        if (firstFid_ != 0) return false;
        firstFid_ = fid;
        return true;
    }

    // The viewer of the session `generation` presented frame `fid`, says
    // its control connection `conn`. True when that proves this visit now
    // (input goes in from here): the newest session's viewer, which sends
    // FRAME_SHOWN, on the connection of its latest login, named a frame
    // frameSent() kept (review of #106 r2, item 1: exactly one sent on this
    // visit since that login; no other id, however it compares).
    bool frameShown(uint64_t generation, uint64_t conn, uint64_t fid) {
        if (!showsFrames_ || generation != generation_ || conn != conn_ || shownEpoch_ == epoch_) return false;
        if (!wasSent(fid)) return false;
        shownEpoch_ = epoch_;
        return true;
    }
    // The first frame kept on this visit since the login (0: none yet).
    uint64_t proofFid() const { return firstFid_; }

private:
    enum class LockSeen { unknown, locked, unlocked };
    // The lock as the gate knows it now: a lock event that holds, else the
    // last answer if it counts and tells (locked, or the lock screen up;
    // unlocked with the lock screen gone).
    LockSeen lockedNow() const {
        if (latched_) return LockSeen::locked;
        if (!asked_ || answerSeq_ != seq_) return LockSeen::unknown;
        if (answer_ == SessionLock::locked || screen_ == LockScreen::shown) return LockSeen::locked;
        if (answer_ == SessionLock::unlocked && screen_ == LockScreen::absent) return LockSeen::unlocked;
        return LockSeen::unknown;
    }
    // A new visit: nothing of it sent or shown yet.
    void newVisit() {
        ++epoch_;
        clearSent();
    }
    void clearSent() {
        sentCount_ = 0;
        firstFid_ = 0;
    }
    bool wasSent(uint64_t fid) const {
        const size_t n = size_t(std::min<uint64_t>(sentCount_, kSentKept));
        for (size_t i = 0; i < n; ++i)
            if (sent_[i] == fid) return true;
        return false;
    }

    GateWhy why(uint64_t nowMs) const {
        if (events_ == Events::pending) return GateWhy::events_pending;
        if (events_ == Events::off) return GateWhy::events_off;
        if (latched_) return GateWhy::lock_event;
        if (!asked_ || answerSeq_ != seq_) return GateWhy::not_asked;
        if (answer_ == SessionLock::locked) return GateWhy::locked;
        if (answer_ != SessionLock::unlocked) return GateWhy::unknown;
        if (screen_ == LockScreen::shown) return GateWhy::lock_screen;
        if (screen_ != LockScreen::absent) return GateWhy::lock_screen_unknown;
        if (!normalDesktop(desktop_)) return GateWhy::desktop;
        if (settling_ && nowMs - changedAtMs_ < kDesktopSettleMs) return GateWhy::settle;
        return GateWhy::open;
    }

    enum class Events { pending, on, off };
    Events events_ = Events::pending;
    bool latched_ = false;
    uint64_t seq_ = 0, answerSeq_ = 0;
    bool asked_ = false;
    uint64_t askedAtMs_ = 0;
    SessionLock answer_ = SessionLock::unknown;
    LockScreen screen_ = LockScreen::unknown;
    std::wstring desktop_ = L"Default";
    bool settling_ = false;
    uint64_t changedAtMs_ = 0;
    // H7b r1: the input desktop's visit, and what proves it (followInput).
    uint64_t epoch_ = 1;
    LockSeen lockSeen_ = LockSeen::unknown;  // as of the last event or answer that told
    uint64_t generation_ = 0;     // the newest session viewer() or login() heard of
    uint64_t conn_ = 0;           // its control connection, as of its latest login
    bool showsFrames_ = false;    // its viewer sends FRAME_SHOWN
    std::array<uint64_t, kSentKept> sent_{};  // frames kept (frameSent), a ring
    uint64_t sentCount_ = 0;      // kept since the visit or the login began
    uint64_t firstFid_ = 0;       // the first of them
    uint64_t shownEpoch_ = 0;     // the visit generation_'s viewer showed a frame of
    bool wasOpen_ = false;
    uint64_t closings_ = 0;
};

// ---- Who may change the exe and the folders above it

namespace sid {
inline const std::string kSystem = "S-1-5-18";
inline const std::string kAdministrators = "S-1-5-32-544";
inline const std::string kTrustedInstaller = "S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464";
}  // namespace sid

inline bool trustedSid(const std::string& s) {
    return s == sid::kSystem || s == sid::kAdministrators || s == sid::kTrustedInstaller;
}

// CREATOR OWNER: an inheritable ACE for it becomes one for whoever makes
// the file or folder, and in a folder that passes the check only SYSTEM,
// Administrators and TrustedInstaller may make one.
// Review of #107 (round 2, item 1): not CREATOR GROUP. An inheritable ACE
// for it becomes one for the primary group of whoever makes the file or
// folder (Domain Users, say, for an administrator's account), a group
// that is not trusted.
inline bool creatorOwnerSid(const std::string& s) { return s == "S-1-3-0"; }

// Access bits as winnt.h has them (a file's and a folder's share values:
// FILE_WRITE_DATA is FILE_ADD_FILE, FILE_APPEND_DATA FILE_ADD_SUBDIRECTORY).
namespace access {
constexpr uint32_t kWriteData = 0x0002;        // FILE_WRITE_DATA, FILE_ADD_FILE
constexpr uint32_t kAppendData = 0x0004;       // FILE_APPEND_DATA, FILE_ADD_SUBDIRECTORY
constexpr uint32_t kDeleteChild = 0x0040;      // FILE_DELETE_CHILD
constexpr uint32_t kDelete = 0x00010000;       // DELETE
constexpr uint32_t kWriteDac = 0x00040000;     // WRITE_DAC
constexpr uint32_t kWriteOwner = 0x00080000;   // WRITE_OWNER
constexpr uint32_t kGenericAll = 0x10000000;   // GENERIC_ALL
constexpr uint32_t kGenericWrite = 0x40000000; // GENERIC_WRITE
}  // namespace access

struct Ace {
    std::string sid;
    uint32_t mask = 0;
    bool allow = true;          // false: an access-denied ACE (never a grant)
    bool inheritOnly = false;   // applies to children only, not to this object
    bool inherits = false;      // passed on to files or folders made inside (OI or CI)
    bool known = true;          // an ACE type this check knows (allowed or denied)
};

struct ObjectSecurity {
    std::string owner;   // "" when it could not be read
    bool daclPresent = false;
    bool nullDacl = false;
    std::vector<Ace> aces;
};

enum class PathRole {
    Exe,        // the exe itself: nobody else may change or replace it
    ExeFolder,  // its folder: nobody else may add a file (a DLL the exe would load), rename or replace one
    Ancestor,   // every folder above: nobody else may rename it or what is in it, or take it over
    // Review of #102 (round 2, item 1): the folder the install script is to
    // make the exe's folder in: as Ancestor, and nobody else may add a
    // folder or file there either, so nobody can take the name (as a
    // junction, say) between the check and the script making it.
    NewFolderParent,
};

inline uint32_t forbiddenFor(PathRole role) {
    using namespace access;
    switch (role) {
    case PathRole::Exe:
        return kWriteData | kAppendData | kDelete | kWriteDac | kWriteOwner | kGenericAll | kGenericWrite;
    case PathRole::ExeFolder:
        return kWriteData | kAppendData | kDeleteChild | kDelete | kWriteDac | kWriteOwner | kGenericAll |
               kGenericWrite;
    case PathRole::Ancestor:
        return kDeleteChild | kDelete | kWriteDac | kWriteOwner | kGenericAll;
    case PathRole::NewFolderParent:
        return kWriteData | kAppendData | kDeleteChild | kDelete | kWriteDac | kWriteOwner | kGenericAll |
               kGenericWrite;
    }
    return 0;
}

// Why the object is unsafe ("owner S-...", "grant S-... 0x...",
// "inheritable grant S-... 0x..."), or nullopt when only SYSTEM,
// Administrators and TrustedInstaller may change it in the way `role`
// forbids. A deny ACE never makes an object safe (the grant check ignores
// it); a DACL that is missing or NULL lets everybody in; an ACE type this
// check does not know is unsafe.
//
// Review of #107 (item 1): the exe's folder and the folder it is to be
// made in pass on what they grant to what is made inside (the folder
// itself, the exe, the DLLs and scripts next to it) before anyone locks
// that down, so there an inheritable ACE counts too, inherit-only or not,
// against what the exe's folder forbids. Above them it does not: every
// folder of the chain is checked as it is.
inline std::optional<std::string> pathTrust(const ObjectSecurity& s, PathRole role) {
    if (s.owner.empty()) return std::string("owner unknown");
    if (!trustedSid(s.owner)) return "owner " + s.owner;
    if (!s.daclPresent || s.nullDacl) return std::string("no dacl");
    const uint32_t bad = forbiddenFor(role);
    const bool passesOn = role == PathRole::ExeFolder || role == PathRole::NewFolderParent;
    const uint32_t badInside = forbiddenFor(PathRole::ExeFolder);
    char hex[16];
    for (const auto& a : s.aces) {
        if (!a.known) return std::string("ace type unknown");
        if (!a.allow || trustedSid(a.sid)) continue;
        if (!a.inheritOnly && (a.mask & bad)) {
            std::snprintf(hex, sizeof(hex), "0x%x", unsigned(a.mask & bad));
            return "grant " + a.sid + " " + hex;
        }
        if (passesOn && a.inherits && !creatorOwnerSid(a.sid) && (a.mask & badInside)) {
            std::snprintf(hex, sizeof(hex), "0x%x", unsigned(a.mask & badInside));
            return "inheritable grant " + a.sid + " " + hex;
        }
    }
    return std::nullopt;
}

// The folders to check for an exe's full path ("C:\a\b\x.exe" -> "C:\a\b",
// "C:\a", "C:\"), nearest first; empty for a path that is not a plain
// local drive path ("\\server\share\...", "\\?\...", relative).
inline std::vector<std::wstring> parentFolders(const std::wstring& exe) {
    std::vector<std::wstring> out;
    if (exe.size() < 4 || exe[1] != L':' || exe[2] != L'\\') return out;
    const wchar_t d = exe[0];
    if (!((d >= L'A' && d <= L'Z') || (d >= L'a' && d <= L'z'))) return out;
    if (exe.find(L'/') != std::wstring::npos || exe.find(L"\\\\") != std::wstring::npos) return out;
    for (size_t i = exe.size(); i-- > 3;) {
        if (exe[i] != L'\\') continue;
        out.push_back(exe.substr(0, i));
    }
    out.push_back(exe.substr(0, 3));
    // A component "." or ".." would make the chain not the real one.
    for (const auto& f : out) {
        const size_t last = f.find_last_of(L'\\');
        const std::wstring name = last == std::wstring::npos ? f : f.substr(last + 1);
        if (name == L"." || name == L"..") return {};
    }
    const size_t last = exe.find_last_of(L'\\');
    const std::wstring file = exe.substr(last + 1);
    if (file.empty() || file == L"." || file == L"..") return {};
    return out;
}

// "C:\..." for "\\?\C:\..." (GetModuleFileNameW and GetFinalPathNameByHandleW
// may give a path that way); any other path as it is ("\\?\UNC\..." too,
// which parentFolders then refuses).
inline std::wstring withoutLongPrefix(const std::wstring& p) {
    if (p.size() >= 7 && p.compare(0, 4, L"\\\\?\\") == 0 && p[5] == L':' && p[6] == L'\\') return p.substr(4);
    return p;
}

// Review of #102 (round 2, item 1): the install folder and the folders
// above it ("C:\a\b" -> "C:\a\b", "C:\a", "C:\"), nearest first, for the check
// the install script makes before it writes anything; empty for a drive
// root or a path parentFolders refuses. One "\" at the end is dropped.
inline std::vector<std::wstring> installFolders(std::wstring folder) {
    if (folder.size() > 3 && folder.back() == L'\\') folder.pop_back();
    auto out = parentFolders(folder + L"\\JerisLinkHost.exe");
    if (out.size() < 2) return {};
    return out;
}

}  // namespace jlh::service
