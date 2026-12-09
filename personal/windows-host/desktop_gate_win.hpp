#pragma once

// H7a, review of #102 (item 4): the agent (SYSTEM, in the console session,
// on winsta0\Default) shows and drives only the user's own desktop, and
// only while the session is unlocked. While another desktop takes the
// input (the UAC prompt and the sign-in screen: "Winlogon"; a screen
// saver), or while the session is locked, capture hands out no new picture
// and no input goes to Windows. The lock screen cannot be told by the
// desktop's name: on Windows 11 it holds "Winlogon" only for a moment after
// the lock, then the input desktop is "Default" again, showing the lock
// screen, until the user signs in again. So the session's lock state is
// followed as well.
//
// Review of #102 r2: the gate fails closed (host_service.hpp, LockGate,
// has the rules and host_test drives them):
//   - WM_WTSSESSION_CHANGE (WTSRegisterSessionNotification, a hidden window
//     on a thread of its own, registered before the session is first
//     asked): until it is registered the gate is closed, and if registering
//     fails or the window's message loop ends it stays closed;
//   - WTS_SESSION_LOCK holds the gate closed until WTS_SESSION_UNLOCK comes
//     and the session, asked after that, says it is unlocked: an answer
//     that is old, or says unlocked while the lock event holds, does not
//     open it;
//   - WTSQuerySessionInformationW(WTSSessionInfoEx) is asked after every
//     event, at every change of the input desktop's name, and when the last
//     answer is older than kLockAskMs; a session that cannot be asked
//     counts as locked;
//   - review of #102 r3: with each answer the session's processes are
//     listed (WTSEnumerateProcessesW), and while LogonUI.exe (the lock
//     screen) runs in this session the gate stays closed, whatever the
//     session answers and however late the lock event is; a list that
//     cannot be had counts as the lock screen up;
//   - after any change of the input desktop's name, "Default" has to hold
//     kDesktopSettleMs before the gate opens again.
// Capture asks the gate before and after each grab and again as the frame
// is handed out (and puts it in the encoder's slot under the gate's lock,
// review of #102 r3), and DDA's staging copy is never handed out again once
// the gate closed after it was made (frame_slot.hpp, gateHandOut,
// handOutUnder and stagedCopyUsable); input asks it before each SendInput
// and, review of #102 r4, makes the SendInput under the gate's lock too
// (inject, injectUnder; input_win.cpp).
//
// Log lines: "desktop.lock events=on" (or "events=off err=<n>", and
// "events=off ended=1 err=<n>" when the watch ends), then "desktop.lock
// start locked=<0|1|unknown> lock_screen=<0|1|unknown>"; "desktop.lock
// event=<n>" for each session event (7 lock, 8 unlock); and "desktop.gate
// input_desktop=<name> capture=<on|paused> input=<on|dropped>
// locked=<0|1|unknown> why=<...> capture_total=<n> capture_last=<time|none>
// lock_screen=<0|1|unknown>" at each change of the input desktop, of why=,
// of locked= or of lock_screen=, starting from the user's own desktop,
// unlocked, no lock screen and open: an agent that has only seen that
// writes no desktop.gate line. capture_total counts the frames the capture
// thread handed out since the agent started (also on each stats line), and
// capture_last is when the last of them was handed out (local time, as the
// log's own, with a "T"), so the log shows that no frame went out from the
// moment the gate closed.
// Review of #104 r15 (item 1): each desktop.gate line, and each stats line
// while the gate is on, ends with " gate_seq=<n> gate_sent=<n>
// gate_refused=<n>" (frame_slot.hpp, GateRecord), read under the gate's
// lock: gate_seq moves by one at each desktop.gate line, at each SendInput
// the gate let through (gate_sent) and at each input it refused because it
// was closed (gate_refused). A desktop.gate line's own gate_seq is its
// place in that order; a stats line's is the last event before it was
// read. So gate_sent on the line that closed the gate counts every
// SendInput made before it, and nothing more, and a refusal made by the
// call that closed it counts after that line.
// The host started any other way (not --agent) runs as a user, who cannot
// open those desktops anyway: the gate stays off and nothing changes.
//
// H7b, follow mode (service::SecureDesktopMode::follow, the agent's
// default; the registry's SecureDesktop value "pause" keeps all of the
// above): capture and input follow the input desktop instead of stopping at
// it, so a UAC prompt, the lock screen and the sign-in screen are shown on
// the viewer and driven from it, as at the machine itself.
//   - Capture: the capture thread sets itself to the input desktop
//     (OpenInputDesktop with kCaptureAccess, SetThreadDesktop:
//     followCaptureThread) before it opens DDA or GDI, and before each
//     grab compares the input desktop's name with its own (threadLeft);
//     on a change it ends, as on DDA's ACCESS_LOST, and the capture that
//     opens again does so on the new desktop (host_main.cpp). The gate is
//     still asked and still logs, but hands every frame of the input
//     desktop out (handOut), each tagged with its visit of that desktop.
//     Review of #106 r1 (item 3): no frame while the capture thread could
//     not follow, or while the input desktop cannot be named; the capture
//     is opened again.
//   - Input: before each SendInput, under the gate's lock as before, the
//     calling thread sets itself to the input desktop (kInputAccess) if it
//     is not on it yet. Review of #106 r1 (item 2): at each change of the
//     input desktop, input is refused (gate_refused counts it; nothing is
//     kept for later) until the viewer says it presented a frame of the new
//     one (MRC1 FRAME_SHOWN, on the control connection the input comes on;
//     LockGate::followInput), so that keys and clicks meant for one
//     desktop never land on the next: an Enter typed as a UAC prompt comes
//     up does not answer it. A viewer without FRAME_SHOWN drives the
//     user's own desktop only, as in H7a.
//   - Clipboard and file work go on only while LockGate is open (the
//     user's own desktop, unlocked; userDesktop(), host_main.cpp), in
//     either mode, and (review of #106 r1, item 4) ask again right before
//     anything lands or is sent that it is still the same stretch of it
//     (stillUserDesktop()).
//   - What stays: no picture and no input before AUTH, only the input owner
//     injects, file actions run as the logged-on user, the password is
//     required.
// Log lines in follow mode: "desktop.gate mode=follow input_desktop=<name>
// capture=on input=<on|await_frame|user_only|settle|dropped>
// clipboard=<on|paused>" and the rest as above, at each change of those
// fields too; "desktop.follow thread=<capture|input> tid=<n> desktop=<name>
// ok=1" when a thread moved to a desktop, "ok=0 err=<n>" when it could not
// (once per change); "desktop.follow thread=<..> tid=<n> close=kept err=<n>
// kept_total=<n>" and "desktop.follow leave tid=<n> restore=<ok|fail err=<n>>
// close=<ok|kept err=<n>> kept_total=<n>" when a desktop handle could not be
// closed (kept, closed later); "desktop.input proof=sent ..." when the first
// frame of a visit went out and "desktop.input proof=shown ..." when the
// viewer presented it (frameSent, frameShown).

#include <windows.h>
#include <wtsapi32.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "frame_slot.hpp"
#include "host_service.hpp"

namespace jlh::desktopgate {

// A desktop's name, "" when it cannot be had.
inline std::wstring desktopName(HDESK d) {
    wchar_t name[256] = {};
    DWORD need = 0;
    const BOOL named = GetUserObjectInformationW(d, UOI_NAME, name, sizeof(name) - sizeof(wchar_t), &need);
    return named ? std::wstring(name) : std::wstring();
}

// The input desktop's name ("Default", "Winlogon"), "" when it cannot be
// opened or named.
inline std::wstring inputDesktopName() {
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return {};
    std::wstring name = desktopName(d);
    CloseDesktop(d);
    return name;
}

// This process's session (the console session, for the agent): locked,
// unlocked, or unknown when Windows cannot say.
inline service::SessionLock askSessionLock() {
    LPWSTR buf = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfoEx, &buf, &bytes) ||
        !buf)
        return service::SessionLock::unknown;
    service::SessionLock out = service::SessionLock::unknown;
    if (bytes >= sizeof(WTSINFOEXW)) {
        const auto* ex = reinterpret_cast<const WTSINFOEXW*>(buf);
        if (ex->Level == 1) out = service::sessionLockFromFlags(ex->Data.WTSInfoExLevel1.SessionFlags);
    }
    WTSFreeMemory(buf);
    return out;
}

// Review of #102 r3: whether the lock screen (LogonUI.exe) runs in this
// process's session. The agent runs as SYSTEM, which lists every session's
// processes; unknown when the list or this session's id cannot be had.
inline service::LockScreen askLockScreen() {
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return service::LockScreen::unknown;
    WTS_PROCESS_INFOW* list = nullptr;
    DWORD n = 0;
    if (!WTSEnumerateProcessesW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &list, &n) || !list)
        return service::LockScreen::unknown;
    service::LockScreen out = service::LockScreen::absent;
    for (DWORD i = 0; i < n; ++i) {
        if (service::lockScreenProcess(list[i].SessionId, list[i].pProcessName, session)) {
            out = service::LockScreen::shown;
            break;
        }
    }
    WTSFreeMemory(list);
    return out;
}

// H7b: what the last desktop.follow line of a thread (or of the capture,
// whose thread is new at each open) said.
struct FollowLogged {
    std::wstring name;
    DWORD err = DWORD(-1);
};

struct State {
    std::atomic<bool> on{false};
    // H7b: follow mode (set once, before `on`).
    std::atomic<bool> follow{false};
    std::mutex m;
    service::LockGate gate;
    // What the last desktop.gate line said (at first: the user's own
    // desktop, unlocked and open, so that nothing is logged while that
    // holds).
    std::wstring loggedDesktop = L"Default";
    service::GateWhy loggedWhy = service::GateWhy::open;
    service::SessionLock loggedLock = service::SessionLock::unlocked;
    service::LockScreen loggedScreen = service::LockScreen::absent;
    service::FollowInput loggedInput = service::FollowInput::on;  // follow mode
    FollowLogged captureLogged;  // follow mode: the capture thread's moves
    service::SecureInputLog secureInput;  // follow mode: input sent to a secure desktop
    std::function<void(const std::string&)> log;
    // What crossed the gate, in order (review of #104 r15; guarded by m).
    GateRecord record;
    // Frames the capture thread handed out (handOut), and when the last one
    // went (FILETIME, UTC; 0: none yet). Counted with the gate off too.
    std::atomic<uint64_t> frames{0};
    std::atomic<uint64_t> lastFrameFt{0};
};

inline State& state() {
    static State s;
    return s;
}

inline std::string ascii(const std::wstring& w) {
    std::string n;
    for (wchar_t c : w) n.push_back(c > 0x20 && c < 0x7F ? char(c) : '?');
    return n;
}

// "2026-01-02T03:04:05.678" in local time, as the log's own clock; "none".
inline std::string localTime(uint64_t ft) {
    if (!ft) return "none";
    FILETIME utc{DWORD(ft & 0xFFFFFFFFu), DWORD(ft >> 32)}, local{};
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&utc, &local) || !FileTimeToSystemTime(&local, &st)) return "unknown";
    char b[40];
    std::snprintf(b, sizeof(b), "%04d-%02d-%02dT%02d:%02d:%02d.%03d", st.wYear, st.wMonth, st.wDay, st.wHour,
                  st.wMinute, st.wSecond, st.wMilliseconds);
    return b;
}

// H7b r1 (review item 1): the access the input thread's follow() opens
// the input desktop with, and nothing more: the thread moves the pointer and
// injects (SetCursorPos: DESKTOP_WRITEOBJECTS; SendInput:
// DESKTOP_JOURNALPLAYBACK) and reads (DESKTOP_READOBJECTS). It does not
// hook, make windows or menus, list the desktop's windows or switch
// desktops (SwitchDesktop is never called: whichever desktop Windows shows
// is followed), so no DESKTOP_HOOKCONTROL, CREATEWINDOW, CREATEMENU,
// ENUMERATE or SWITCHDESKTOP, and no DF_ALLOWOTHERACCOUNTHOOK.
constexpr ACCESS_MASK kInputAccess = DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_JOURNALPLAYBACK;

// H7b, PR #106 hand test: the capture thread's. With kInputAccess the
// agent's DuplicateOutput failed with E_ACCESSDENIED on real hardware, on
// the user's desktop as on the UAC prompt (the thread was on the input
// desktop: its follow() had just succeeded), and the capture fell back to
// GDI; with GENERIC_ALL (and DF_ALLOWOTHERACCOUNTHOOK, the access before
// review r1) DDA opened on the UAC prompt on the same machine. GENERIC_ALL
// is what Microsoft's Desktop Duplication sample opens the input desktop
// with for the thread that calls DuplicateOutput. A CI runner (a software
// adapter) duplicates with every mask tried, as the user and as SYSTEM, so
// no narrower mask can be shown to work on a real adapter there
// (desktop_access_test.cpp). Safe: the handle only goes to
// SetThreadDesktop (not inheritable, never duplicated, closed when the
// thread leaves the desktop), and the capture thread only reads the screen
// and the cursor: it does not hook, make windows, inject, switch desktops
// or change the desktop's security. The agent runs as LocalSystem, which
// the desktops' DACLs already grant full access (MAXIMUM_ALLOWED gives
// SYSTEM the same mask), so this limits the handle, not the process: no
// right is added. Still no DF_ALLOWOTHERACCOUNTHOOK, which would let other
// accounts' processes hook into the agent.
constexpr ACCESS_MASK kCaptureAccess = GENERIC_ALL;

// H7b r1 (review item 3): desktop handles a CloseDesktop failed on (one
// still in use: a thread that could not go back to the desktop it started
// on keeps the one it was on until it ends). Kept here, never dropped, and
// closed again at the next move of any thread and as each follow thread
// ends; `failures` counts every close that failed, for the log.
struct StaleDesktops {
    std::mutex m;
    std::vector<HDESK> handles;
    uint64_t failures = 0;
};

inline StaleDesktops& staleDesktops() {
    static StaleDesktops s;
    return s;
}

// Closes `d`; if Windows refuses, it is kept for a later try. True: closed.
inline bool closeOrKeep(HDESK d, DWORD& err) {
    err = 0;
    if (!d || CloseDesktop(d)) return true;
    err = GetLastError();
    StaleDesktops& s = staleDesktops();
    std::lock_guard<std::mutex> g(s.m);
    s.handles.push_back(d);
    ++s.failures;
    return false;
}

// Tries the kept handles again; the ones closed now are dropped. Returns
// how many are still kept.
inline size_t closeStaleDesktops() {
    StaleDesktops& s = staleDesktops();
    std::lock_guard<std::mutex> g(s.m);
    std::vector<HDESK> keep;
    for (HDESK d : s.handles)
        if (!CloseDesktop(d)) keep.push_back(d);
    s.handles.swap(keep);
    return s.handles.size();
}

inline size_t staleDesktopCount() {
    StaleDesktops& s = staleDesktops();
    std::lock_guard<std::mutex> g(s.m);
    return s.handles.size();
}

// H7b follow mode: the desktop this thread is set to. A thread starts on
// the agent's own (winsta0\Default); follow() moves it to the input desktop
// (SetThreadDesktop fails on a thread that owns a window or a hook: the
// capture and input threads own none). At the thread's end it goes back to
// the desktop it started on and the one it opened is closed. H7b r1
// (review item 3): every SetThreadDesktop and CloseDesktop result is
// checked. A handle that does not close is kept (closeOrKeep) and closed
// later, never lost; `closeErr` holds the last such failure of a move for
// the caller to log (follow() may run under the gate's lock), and the end
// of the thread logs its own.
struct ThreadDesktop {
    HDESK original = nullptr;  // the thread's desktop before the first move (the system's: never closed)
    HDESK opened = nullptr;    // the desktop the thread is on, opened by follow()
    std::wstring name;         // its name
    ACCESS_MASK access = 0;    // the access `opened` was asked with
    FollowLogged logged;       // an input thread's desktop.follow lines
    DWORD closeErr = 0;        // a close that failed in the last follow() (the handle is kept)

    ThreadDesktop() = default;
    ThreadDesktop(const ThreadDesktop&) = delete;
    ThreadDesktop& operator=(const ThreadDesktop&) = delete;
    ~ThreadDesktop();

    // Puts this thread on the input desktop, opened with `mask`
    // (kCaptureAccess or kInputAccess). `want`: the name it must have
    // ("" takes whichever it is). True: the thread is on it; false: `err`
    // says why (ERROR_INVALID_STATE: the input desktop is another one now).
    bool follow(const std::wstring& want, DWORD& err, ACCESS_MASK mask) {
        err = 0;
        closeErr = 0;
        if (opened && access == mask && !want.empty() && name == want) return true;
        closeStaleDesktops();
        HDESK d = OpenInputDesktop(0, FALSE, mask);
        if (!d) {
            err = GetLastError();
            return false;
        }
        std::wstring got = desktopName(d);
        if (got.empty() || (!want.empty() && got != want)) {
            closeOrKeep(d, closeErr);
            err = got.empty() ? ERROR_INVALID_NAME : ERROR_INVALID_STATE;
            return false;
        }
        if (opened && access == mask && got == name) {  // on it already ("" asked again)
            closeOrKeep(d, closeErr);
            return true;
        }
        if (!original) original = GetThreadDesktop(GetCurrentThreadId());
        if (!SetThreadDesktop(d)) {
            err = GetLastError();
            closeOrKeep(d, closeErr);
            return false;
        }
        // The thread is on `d` now; the desktop it left can be closed.
        if (opened) closeOrKeep(opened, closeErr);
        opened = d;
        access = mask;
        name = std::move(got);
        return true;
    }
};

// The thread's end: back to the desktop it started on, then the one it was
// on is closed. If the way back fails the thread still uses that desktop
// and Windows will not close it: it is kept and closed once the thread is
// gone (closeStaleDesktops). Logged when either fails; no lock is held at
// a thread's end.
inline ThreadDesktop::~ThreadDesktop() {
    if (!opened) return;
    const bool back = !original || SetThreadDesktop(original);
    const DWORD backErr = back ? 0 : GetLastError();
    DWORD err = 0;
    const bool closed = closeOrKeep(opened, err);
    if (back && closed) return;
    State& s = state();
    std::lock_guard<std::mutex> g(s.m);
    if (s.log)
        s.log("desktop.follow leave tid=" + std::to_string(GetCurrentThreadId()) + " restore=" +
              (back ? std::string("ok") : "fail err=" + std::to_string(backErr)) + " close=" +
              (closed ? std::string("ok") : "kept err=" + std::to_string(err)) +
              " kept_total=" + std::to_string(staleDesktopCount()));
}

inline ThreadDesktop& threadDesktop() {
    thread_local ThreadDesktop t;
    return t;
}

// With s.m held: the session and its lock screen asked now, after every
// event recorded so far.
inline void askLocked(State& s) {
    const service::SessionLock l = askSessionLock();
    s.gate.answer(l, askLockScreen(), GetTickCount64());
}

// WM_WTSSESSION_CHANGE for this session (lock-watch thread). A lock event
// holds the gate closed by itself; after any other event the session is
// asked again at once.
inline void onSessionEvent(unsigned long event) {
    State& s = state();
    std::lock_guard<std::mutex> g(s.m);
    s.gate.event(event);
    if (event != service::kWtsSessionLock) askLocked(s);
    if (s.log) s.log("desktop.lock event=" + std::to_string(event));
}

inline LRESULT CALLBACK lockWatchProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_WTSSESSION_CHANGE) {
        onSessionEvent(static_cast<unsigned long>(wp));
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

// A hidden window on a thread of its own gets this session's events for
// the life of the process. Registered first, then the session is asked:
// a lock or unlock after the answer comes as an event. `ready` is set once
// that is done or failed. If it cannot register, or its message loop ends,
// the gate stays closed (LockGate::eventsOff) and the log says so.
inline void watchSessionEvents(std::shared_ptr<std::promise<void>> ready) {
    std::thread([ready] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = lockWatchProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"JerisLinkHostLockWatch";
        RegisterClassW(&wc);
        HWND w = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance,
                                 nullptr);
        const bool on = w && WTSRegisterSessionNotification(w, NOTIFY_FOR_THIS_SESSION);
        const DWORD err = on ? 0 : GetLastError();
        {
            State& s = state();
            std::lock_guard<std::mutex> g(s.m);
            if (on) {
                s.gate.eventsOn();
                askLocked(s);
                if (s.log) {
                    s.log("desktop.lock events=on");
                    s.log(std::string("desktop.lock start locked=") + service::sessionLockName(s.gate.shown()) +
                          " lock_screen=" + service::lockScreenName(s.gate.screen()));
                }
            } else {
                s.gate.eventsOff();
                if (s.log) s.log("desktop.lock events=off err=" + std::to_string(err));
            }
        }
        ready->set_value();
        if (!on) {
            if (w) DestroyWindow(w);
            return;
        }
        MSG m;
        BOOL got;
        while ((got = GetMessageW(&m, nullptr, 0, 0)) > 0) DispatchMessageW(&m);
        const DWORD endErr = got < 0 ? GetLastError() : 0;
        {
            State& s = state();
            std::lock_guard<std::mutex> g(s.m);
            s.gate.eventsOff();
            if (s.log) s.log("desktop.lock events=off ended=1 err=" + std::to_string(endErr));
        }
        WTSUnRegisterSessionNotification(w);
        DestroyWindow(w);
    }).detach();
}

// The agent turns the gate on before it captures or injects. Closed until
// the lock-watch window is registered and the session was asked; this
// waits up to 5 s for that (the log says "events=pending" if it took
// longer: the gate opens once it is done).
inline void enable(std::function<void(const std::string&)> log,
                   service::SecureDesktopMode mode = service::SecureDesktopMode::pause) {
    State& s = state();
    {
        std::lock_guard<std::mutex> g(s.m);
        s.log = std::move(log);
    }
    s.follow.store(mode == service::SecureDesktopMode::follow);
    s.on.store(true);
    auto ready = std::make_shared<std::promise<void>>();
    std::future<void> done = ready->get_future();
    watchSessionEvents(ready);
    if (done.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        std::lock_guard<std::mutex> g(s.m);
        if (s.log) s.log("desktop.lock events=pending");
    }
}

// With s.m held, the gate on and `name` the input desktop now: asks the
// session if due, checks the gate and logs a change. `closings` gets the
// gate's count of closings as of this answer. True: LockGate is open (the
// user's own desktop, unlocked). `input` (if given) gets what input may do
// now: in follow mode LockGate::followInput, else on while open.
inline bool openLocked(State& s, const std::wstring& name, uint64_t& closings,
                       service::FollowInput* input = nullptr) {
    const uint64_t now = GetTickCount64();
    if (s.gate.askDue(name != s.gate.desktop(), now)) askLocked(s);
    const service::GateWhy why = s.gate.check(name, now);
    const service::SessionLock shown = s.gate.shown();
    const service::LockScreen screen = s.gate.screen();
    const bool ok = why == service::GateWhy::open;
    const bool follow = s.follow.load(std::memory_order_relaxed);
    const service::FollowInput in =
        follow ? s.gate.followInput(now) : (ok ? service::FollowInput::on : service::FollowInput::dropped);
    if (input) *input = in;
    if (name != s.loggedDesktop || why != s.loggedWhy || shown != s.loggedLock || screen != s.loggedScreen ||
        (follow && in != s.loggedInput)) {
        s.loggedDesktop = name;
        s.loggedWhy = why;
        s.loggedLock = shown;
        s.loggedScreen = screen;
        s.loggedInput = in;
        s.record.line();
        if (s.log) {
            // The count first: countFrame() stores the time before it counts,
            // so capture_last is never older than the frame counted.
            const uint64_t frames = s.frames.load();
            const uint64_t lastFt = s.lastFrameFt.load();
            const std::string n = ascii(name);
            const std::string head =
                follow ? std::string("desktop.gate mode=follow input_desktop=") : std::string("desktop.gate input_desktop=");
            const std::string what = follow ? std::string(" capture=on input=") + service::followInputName(in) +
                                                  (ok ? " clipboard=on" : " clipboard=paused")
                                            : (ok ? std::string(" capture=on input=on")
                                                  : std::string(" capture=paused input=dropped"));
            s.log(head + (n.empty() ? std::string("unknown") : n) + what + " locked=" +
                  service::sessionLockName(shown) + " why=" + service::gateWhyName(why) +
                  " capture_total=" + std::to_string(frames) + " capture_last=" + localTime(lastFt) +
                  " lock_screen=" + service::lockScreenName(screen) + gateRecordText(s.record));
        }
    }
    closings = s.gate.closings();
    return ok;
}

// True when capture may hand out a picture now: the gate is off, follow
// mode (asked and logged all the same), or LockGate opens it. `closings`
// gets the gate's count of closings as of this answer (0 with the gate off
// and in follow mode).
inline bool open(uint64_t& closings) {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) {
        closings = 0;
        return true;
    }
    const std::wstring name = inputDesktopName();
    std::lock_guard<std::mutex> g(s.m);
    const bool ok = openLocked(s, name, closings);
    if (!s.follow.load(std::memory_order_relaxed)) return ok;
    closings = 0;
    return true;
}

// Clipboard and file work (host_main.cpp): true while the gate is off or
// LockGate is open (the user's own desktop, unlocked), in either mode.
// H7b r1 (review item 4): `stretch` (if given) gets the stretch of the
// user's desktop this answer is in; stillUserDesktop() asks again, right
// before the work lands or is sent, that it is the same one.
using Stretch = service::LockGate::Stretch;

inline bool userDesktop(Stretch* stretch = nullptr) {
    State& s = state();
    if (stretch) *stretch = Stretch{};
    if (!s.on.load(std::memory_order_relaxed)) return true;
    const std::wstring name = inputDesktopName();
    std::lock_guard<std::mutex> g(s.m);
    uint64_t closings = 0;
    const bool ok = openLocked(s, name, closings);
    if (stretch) *stretch = s.gate.stretch();
    return ok;
}

// The input desktop named again now: still the user's own, unlocked, in
// the stretch userDesktop() gave (no switch, lock or closing since). With
// the gate off, true.
inline bool stillUserDesktop(const Stretch& stretch) {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) return true;
    const std::wstring name = inputDesktopName();
    std::lock_guard<std::mutex> g(s.m);
    uint64_t closings = 0;
    return openLocked(s, name, closings) && s.gate.stretch() == stretch;
}

// H7b r2 (review of #106 r2, item 3): clipboard and file work whose step
// lands or leaves (the clipboard written, a text sent, Explorer let run)
// does that step inside commitOnUserDesktop, not after an answer that may
// be old by then. Under the gate's lock the input desktop is named and the
// gate asked (the user's own desktop, unlocked, and in the stretch
// `stretch` if given); only then does `commit()` run, still under the
// lock, so a lock or unlock event (which takes the lock) comes before the
// check (nothing is done) or after commit() returned. A switch or a lock
// Windows has made but the gate has not heard of yet is looked for once
// commit() returned: the input desktop named again and the session asked
// again; if either moved, `changed`, and the caller takes back what it did
// (or ends it). commit() takes none of the gate's locks. With the gate
// off, commit() at once.
enum class Commit { committed, withheld, changed };

template <class F>
Commit commitOnUserDesktop(const Stretch* stretch, F&& commit) {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) {
        commit();
        return Commit::committed;
    }
    std::lock_guard<std::mutex> g(s.m);
    const std::wstring name = inputDesktopName();
    uint64_t closings = 0;
    if (!openLocked(s, name, closings)) return Commit::withheld;
    const Stretch at = s.gate.stretch();
    if (stretch && at != *stretch) return Commit::withheld;
    commit();
    const std::wstring after = inputDesktopName();
    askLocked(s);
    if (after == name && openLocked(s, after, closings) && s.gate.stretch() == at) return Commit::committed;
    if (after != name) openLocked(s, after, closings);  // the gate hears of the switch (and logs it)
    return Commit::changed;
}

inline bool following() {
    State& s = state();
    return s.on.load(std::memory_order_relaxed) && s.follow.load(std::memory_order_relaxed);
}

// With s.m held: a desktop.follow line when this move, or its failure, is
// not the one `logged` holds (an input thread's own; the capture's, kept
// in State as its thread is new at each open).
inline void logFollowLocked(State& s, FollowLogged& logged, const char* kind, const std::wstring& name, bool ok,
                            DWORD err) {
    const DWORD e = ok ? 0 : err;
    if (name == logged.name && e == logged.err) return;
    logged.name = name;
    logged.err = e;
    if (!s.log) return;
    const std::string n = ascii(name);
    s.log(std::string("desktop.follow thread=") + kind + " tid=" + std::to_string(GetCurrentThreadId()) +
          " desktop=" + (n.empty() ? std::string("unknown") : n) +
          (ok ? std::string(" ok=1") : " ok=0 err=" + std::to_string(e)));
}

// The desktop this thread is on now: the one follow() opened, else the
// one it started on.
inline std::wstring threadDesktopName(const ThreadDesktop& t) {
    if (t.opened) return t.name;
    HDESK d = GetThreadDesktop(GetCurrentThreadId());  // not to be closed
    return d ? desktopName(d) : std::wstring();
}

// PR #106: true on a thread that follow mode moved onto the secure desktop
// ("Winlogon"), so what it sends now goes there (input_win.cpp, sendKeyVk,
// in desktopgate::inject's send).
inline bool onSecureDesktop() { return following() && service::winlogonDesktop(threadDesktopName(threadDesktop())); }

// With s.m held: a desktop handle the last follow() of `t` could not close
// (kept, closeOrKeep) is logged.
inline void logCloseLocked(State& s, const ThreadDesktop& t, const char* kind) {
    if (!t.closeErr || !s.log) return;
    s.log(std::string("desktop.follow thread=") + kind + " tid=" + std::to_string(GetCurrentThreadId()) +
          " close=kept err=" + std::to_string(t.closeErr) + " kept_total=" + std::to_string(staleDesktopCount()));
}

// Follow mode, the capture thread before it opens DDA or GDI: onto the
// input desktop, whichever it is. A no-op otherwise. H7b r1 (review item
// 3): false (logged, `why` for the caller) when it could not; the capture
// then does not open at all (no frame of a desktop that is not the input
// one), and the caller tries again after its back-off.
// H7b r2 (review of #106 r2, item 2): the visit of the input desktop the
// capture thread opened on (LockGate::epoch(), followCaptureThread). Each
// capture thread is new at each open, so this is its own.
inline uint64_t& captureVisit() {
    thread_local uint64_t visit = 0;
    return visit;
}

inline bool followCaptureThread(std::string* why = nullptr) {
    if (!following()) return true;
    State& s = state();
    ThreadDesktop& t = threadDesktop();
    DWORD err = 0;
    const bool ok = t.follow(std::wstring(), err, kCaptureAccess);
    const std::wstring name = ok ? t.name : inputDesktopName();
    // Named again for the gate: if it moved since follow(), threadLeft()
    // sees that before the first grab.
    const std::wstring input = ok ? inputDesktopName() : name;
    std::lock_guard<std::mutex> g(s.m);
    logFollowLocked(s, s.captureLogged, "capture", name, ok, err);
    logCloseLocked(s, t, "capture");
    if (!ok && why) *why = "desktop.follow_failed err=" + std::to_string(err);
    if (ok) {
        // H7b r2 (item 2): the visit this capture shows. Asked after the
        // gate heard the desktop's name (a new name is a new visit), so a
        // picture grabbed from here on is one of it.
        uint64_t closings = 0;
        openLocked(s, input, closings);
        captureVisit() = s.gate.epoch();
    }
    return ok;
}

// PR #106 hand test (DDA refused with access denied on every desktop,
// the user's own included): where the calling capture thread stood when
// it opened, for the capture.open line. The desktop it is on and the input
// desktop, whether follow mode moved it (moved=1) and with what access,
// the process's session and the console's. Nothing secret, nothing that
// names the machine.
inline std::string ddaContext() {
    const ThreadDesktop& t = threadDesktop();
    const std::wstring mine = threadDesktopName(t);
    const std::wstring input = inputDesktopName();
    DWORD session = DWORD(-1);
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) session = DWORD(-1);
    char access[16];
    std::snprintf(access, sizeof access, "0x%08lx", static_cast<unsigned long>(t.opened ? t.access : 0));
    return "dda_context=\"thread_desktop=" + (mine.empty() ? std::string("unknown") : ascii(mine)) +
           " input_desktop=" + (input.empty() ? std::string("unknown") : ascii(input)) +
           " moved=" + (t.opened ? "1" : "0") + " access=" + access +
           " session=" + std::to_string(long(session)) +
           " console=" + std::to_string(long(WTSGetActiveConsoleSessionId())) +
           " follow=" + (following() ? "1" : "0") + "\"";
}

// Follow mode, the capture thread before each grab: true when the input
// desktop is no longer the one this thread is on, `why` for the log; the
// capture is then opened again, on a new thread that follows the new one.
// H7b r1 (review item 3): an input desktop that cannot be named counts as
// left too ("desktop.unknown"): no frame goes out while it is not known
// which desktop takes the input, and the capture opens again (after the
// caller's back-off) once it is. Always false outside follow mode.
inline bool threadLeft(std::string& why) {
    if (!following()) return false;
    const std::wstring now = inputDesktopName();
    const std::wstring mine = threadDesktopName(threadDesktop());
    if (now.empty()) {
        why = "desktop.unknown from=" + (mine.empty() ? std::string("unknown") : ascii(mine));
        return true;
    }
    if (now != mine) {
        why = "desktop.switched from=" + (mine.empty() ? std::string("unknown") : ascii(mine)) + " to=" + ascii(now);
        return true;
    }
    // H7b r2 (review of #106 r2, item 2): the same desktop, but a new
    // visit of it (a lock or an unlock; the lock screen and the desktop
    // after it can both be "Default"): the capture opens again, so no
    // picture grabbed on the visit before (DDA's staged copy included) is
    // handed out as one of the new visit.
    State& s = state();
    std::lock_guard<std::mutex> g(s.m);
    const uint64_t visit = s.gate.epoch();
    if (visit == captureVisit()) return false;
    why = "desktop.visit from=" + std::to_string(captureVisit()) + " to=" + std::to_string(visit) +
          " desktop=" + ascii(now);
    return true;
}

inline bool open() {
    uint64_t closings = 0;
    return open(closings);
}

// The gate's count of closings now, without asking anything (0 with the
// gate off and in follow mode): taken before a grab begins (host_main.cpp).
inline uint64_t closings() {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed) || s.follow.load(std::memory_order_relaxed)) return 0;
    std::lock_guard<std::mutex> g(s.m);
    return s.gate.closings();
}

// Counts a frame handed out, and when. The time is stored before the count
// (open()'s log reads them the other way round).
inline void countFrame(State& s) {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    s.lastFrameFt.store((uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
    s.frames.fetch_add(1);
}

// The capture thread hands a frame out (host_main.cpp), from a grab begun
// when the gate's count of closings was `closingsAtGrab`: when the gate is
// open now and has not closed since (frame_slot.hpp, gateHandOut),
// `publish()` puts it in the encoder's slot (true: it is there), and the
// frame is counted once it is. True: published and counted; false: not
// published (the gate closed, or a stale frame). Review of #102 r3: the
// check, the publish and the count are one step under the gate's lock
// (handOutUnder), so a lock event comes before the check (the frame is not
// published) or after the count, never between: a desktop.gate line that
// says capture=paused has counted every frame published before it, and no
// frame is published after it until the gate opens again. With the gate
// off, publish and count. `publish(visit)` gets the visit of the input
// desktop the frame shows (LockGate::epoch(); 0 with the gate off and in
// pause mode).
// H7b follow mode (every desktop is shown): under the gate's lock the
// input desktop is named again and the gate asked (and logged) with it;
// the frame is published only while the capture thread is still on that
// desktop (review of #106 r1, item 3: none of a desktop that is no longer
// the input one, nor while the input desktop cannot be named; threadLeft()
// then has the capture opened again), tagged with that visit. The encode
// loop hands the tag to frameSent() once the frame went out, and the
// viewer's FRAME_SHOWN for it lets input in (item 2).
template <class Publish>
bool handOut(uint64_t closingsAtGrab, Publish&& publish) {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) {
        if (!publish(uint64_t(0))) return false;
        countFrame(s);
        return true;
    }
    const std::wstring name = inputDesktopName();
    if (s.follow.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> g(s.m);
        uint64_t closingsNow = 0;
        openLocked(s, name, closingsNow);
        // H7b r2 (review of #106 r2, item 2): nor a picture grabbed on a
        // visit before this one (a lock or an unlock since the capture
        // opened; threadLeft() has it opened again).
        if (name.empty() || threadDesktopName(threadDesktop()) != name || s.gate.epoch() != captureVisit())
            return false;
        if (!publish(s.gate.epoch())) return false;
        countFrame(s);
        return true;
    }
    return handOutUnder(
        s.m, closingsAtGrab, [&](uint64_t& closingsNow) { return openLocked(s, name, closingsNow); },
        [&] { return publish(uint64_t(0)); }, [&] { countFrame(s); });
}

// Input goes to Windows (input_win.cpp, sendInputs): `send()` injects the
// events (true: Windows took them all). Review of #102 r4: the gate is
// asked and send() runs under the gate's lock (frame_slot.hpp,
// injectUnder), so a lock event comes before the check (nothing is sent)
// or after send() returned, never between. False: the gate is closed and
// send() was not called, or send() failed. With the gate off, send() only.
// H7b follow mode: under the same lock, LockGate::followInput has to say
// on, and the calling thread is moved onto the input desktop
// (ThreadDesktop) before send(); either failing is a refusal
// (gate_refused). Review of #106 r1 (item 2): on means the viewer of the
// newest session presented a frame of this visit of the input desktop
// (FRAME_SHOWN, frameShown()); until then every event is refused, so input
// queued or in flight from before the switch is dropped, never replayed
// later. An older viewer (no FRAME_SHOWN) gets H7a's rule: the user's own
// desktop, unlocked and settled, only. A desktop that switches between the
// move and send() makes SendInput fail (the thread is no longer on the
// input desktop), so nothing lands on a desktop it was not meant for.
// PR #106 hand test: once send() went in on a secure desktop, a
// desktop.input line says so (SecureInputLog: a line per button press,
// keys a line a second at most), still under the lock; `kind` is all it
// is told, never what was pressed.
template <class Send>
bool inject(Send&& send, service::SentInput kind = service::SentInput::other) {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) return send();
    const std::wstring name = inputDesktopName();
    if (!s.follow.load(std::memory_order_relaxed)) {
        return injectUnder(
            s.m, s.record,
            [&] {
                uint64_t closings = 0;
                return openLocked(s, name, closings);
            },
            send);
    }
    return injectUnder(
        s.m, s.record,
        [&] {
            uint64_t closings = 0;
            service::FollowInput in = service::FollowInput::dropped;
            openLocked(s, name, closings, &in);
            if (in != service::FollowInput::on) return false;
            ThreadDesktop& t = threadDesktop();
            DWORD err = 0;
            const bool ok = t.follow(name, err, kInputAccess);
            logFollowLocked(s, t.logged, "input", name, ok, err);
            logCloseLocked(s, t, "input");
            return ok;
        },
        [&] {
            if (!send()) return false;
            const std::string line = s.secureInput.sent(name, s.gate.epoch(), kind, GetTickCount64());
            if (!line.empty() && s.log) s.log(line);
            return true;
        });
}

// ---- H7b r1 (review of #106, item 2): FRAME_SHOWN, in follow mode.
// host_main.cpp tells the gate about the session's viewer and its frames;
// the rules are LockGate's (host_service.hpp, followInput). Each takes
// the gate's lock; a no-op outside follow mode.

// A control login of the session `generation` (a new viewer, or the same
// one reconnecting) on the connection `conn` (its own token): input waits
// for a frame sent from now on and shown, said on this connection.
inline void viewerLogin(uint64_t generation, uint64_t conn) {
    if (!following()) return;
    State& s = state();
    std::lock_guard<std::mutex> g(s.m);
    s.gate.login(generation, conn);
}

// The session's VIDEO_CONFIG, on its control connection `conn`: whether
// its viewer sends FRAME_SHOWN.
inline void viewerShowsFrames(uint64_t generation, uint64_t conn, bool showsFrames) {
    if (!following()) return;
    State& s = state();
    std::lock_guard<std::mutex> g(s.m);
    s.gate.viewer(generation, conn, showsFrames);
}

// Frame `fid` went to the session `generation` (the encode loop, after
// the send), a picture of visit `visit` (handOut's tag). The first of a
// visit is logged: "desktop.input proof=sent gen=<n> fid=<n> visit=<n>".
inline void frameSent(uint64_t generation, uint64_t fid, uint64_t visit) {
    if (!following() || visit == 0) return;
    State& s = state();
    std::lock_guard<std::mutex> g(s.m);
    if (s.gate.frameSent(generation, fid, visit) && s.log)
        s.log("desktop.input proof=sent gen=" + std::to_string(generation) + " fid=" + std::to_string(fid) +
              " visit=" + std::to_string(visit) + " input_desktop=" + ascii(s.gate.desktop()));
}

// The session `generation`'s viewer presented frame `fid` (MRC1
// FRAME_SHOWN, on its control connection `conn`). When that proves this
// visit (review of #106 r2, item 1: a frame sent on it, since that
// connection's login), input goes in from now on, logged:
// "desktop.input proof=shown gen=<n> fid=<n> first=<n> visit=<n>".
inline void frameShown(uint64_t generation, uint64_t conn, uint64_t fid) {
    if (!following()) return;
    State& s = state();
    std::lock_guard<std::mutex> g(s.m);
    const uint64_t first = s.gate.proofFid();
    if (s.gate.frameShown(generation, conn, fid) && s.log)
        s.log("desktop.input proof=shown gen=" + std::to_string(generation) + " fid=" + std::to_string(fid) +
              " first=" + std::to_string(first) + " visit=" + std::to_string(s.gate.epoch()) +
              " input_desktop=" + ascii(s.gate.desktop()));
}

// ---- H7b r3 (review of #106 r3, item 2): the visit at send time, in
// follow mode. handOut() tags each picture with its visit and hands out
// none of an old one; these ask again where the picture leaves, so what
// the encoder still held from the visit before, and NACK repairs of old
// frames, never go out once that visit is over.

// The encode loop, once per frame (before encoding a picture, and before
// sending what the encoder gave back): the input desktop named and the
// gate asked (and logged) with it, as handOut() does; true while `visit`
// is still the gate's visit. Always true outside follow mode.
inline bool visitHolds(uint64_t visit) {
    if (!following()) return true;
    State& s = state();
    const std::wstring name = inputDesktopName();
    std::lock_guard<std::mutex> g(s.m);
    uint64_t closings = 0;
    openLocked(s, name, closings);
    return visit != 0 && !name.empty() && s.gate.epoch() == visit;
}

// One packet of a frame of visit `visit`, or a NACK repair of one, goes
// to the socket: `send()` runs under the gate's lock, and only while
// `visit` is still the gate's visit (a lock or an unlock event moves it at
// once). False: held back, send() not called. Outside follow mode send()
// runs and it is true. The senders call it inside the broker's send gate,
// after the pacing wait: the order is broker, then the gate's lock, and
// nothing under the gate's lock takes the broker's. Review of #106 r4
// (item 2): a UAC switch during the pacing wait is not left for the next
// frame's visitHolds() to find: under the lock the input desktop is named
// again right before the write (one OpenInputDesktop per packet) and the
// gate told of it (openLocked, which moves the visit on a new name); a
// name that cannot be read, or a visit that moved, holds the packet back
// (frame_slot.hpp, sendOnVisitUnder).
template <class Send>
bool sendOnVisit(uint64_t visit, Send&& send) {
    if (!following()) {
        send();
        return true;
    }
    State& s = state();
    return sendOnVisitUnder(
        s.m, visit, [] { return inputDesktopName(); },
        [&](const std::wstring& name) {
            uint64_t closings = 0;
            openLocked(s, name, closings);
        },
        [&] { return s.gate.epoch(); }, send);
}

inline uint64_t framesOut() { return state().frames.load(); }

// The gate's record as the stats line ends with it, read under the gate's
// lock (review of #104 r15); "" with the gate off.
inline std::string recordText() {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) return std::string();
    std::lock_guard<std::mutex> g(s.m);
    return gateRecordText(s.record);
}

}  // namespace jlh::desktopgate
