#pragma once

// H7a, review of #102 (item 4): the agent (SYSTEM, in the console session,
// on winsta0\Default) shows and drives only the user's own desktop, and
// only while the session is unlocked. While another desktop takes the
// input (the UAC prompt and the sign-in screen: "Winlogon"; a screen
// saver), or while the session is locked, capture hands out no new picture
// and no input goes to Windows (host_service.hpp, gateOpen). The lock
// screen cannot be told by the desktop's name: on Windows 11 it holds
// "Winlogon" only for a moment after the lock, then the input desktop is
// "Default" again, showing the lock screen, until the user signs in
// again. So the session's own lock state is asked as well:
//   - WTSQuerySessionInformationW(WTSSessionInfoEx) when the gate is turned
//     on, at every change of the input desktop's name, at every session
//     event and when the last answer is older than kLockAskMs;
//   - WM_WTSSESSION_CHANGE (WTSRegisterSessionNotification, a hidden window
//     on a thread of its own): WTS_SESSION_LOCK closes the gate at once;
//     WTS_SESSION_UNLOCK and every other event only make it ask again.
// A session that cannot be asked counts as locked.
// Log lines: "desktop.lock start locked=<0|1|unknown>" when the gate is
// turned on, "desktop.lock events=on" (or "events=off err=<n>"), and
// "desktop.gate input_desktop=<name> capture=<on|paused> input=<on|dropped>
// locked=<0|1|unknown>" at each change from what was logged last, starting
// from the user's own desktop, unlocked: an agent that has only seen that
// writes no desktop.gate line.
// The host started any other way (not --agent) runs as a user, who cannot
// open those desktops anyway: the gate stays off and nothing changes.

#include <windows.h>
#include <wtsapi32.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "host_service.hpp"

namespace jlh::desktopgate {

// The input desktop's name ("Default", "Winlogon"), "" when it cannot be
// opened or named.
inline std::wstring inputDesktopName() {
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return {};
    wchar_t name[256] = {};
    DWORD need = 0;
    const BOOL named = GetUserObjectInformationW(d, UOI_NAME, name, sizeof(name) - sizeof(wchar_t), &need);
    CloseDesktop(d);
    return named ? std::wstring(name) : std::wstring();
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

struct State {
    std::atomic<bool> on{false};
    std::mutex m;
    std::wstring last = L"Default";
    service::SessionLock lock = service::SessionLock::unknown;
    // What the last desktop.gate line said (at first: the user's own
    // desktop, unlocked, so that nothing is logged while that holds).
    service::SessionLock loggedLock = service::SessionLock::unlocked;
    bool asked = false;
    uint64_t askedAt = 0;
    std::function<void(const std::string&)> log;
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

// With s.m held: the session asked again now.
inline void askLocked(State& s) {
    s.lock = askSessionLock();
    s.asked = true;
    s.askedAt = GetTickCount64();
}

// WM_WTSSESSION_CHANGE for this session (lock-watch thread).
inline void onSessionEvent(unsigned long event) {
    State& s = state();
    std::lock_guard<std::mutex> g(s.m);
    s.lock = service::sessionLockAfter(s.lock, event);
    if (service::lockAskAgain(event)) askLocked(s);
}

inline LRESULT CALLBACK lockWatchProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_WTSSESSION_CHANGE) {
        onSessionEvent(static_cast<unsigned long>(wp));
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

// A hidden window on a thread of its own gets this session's events for
// the life of the process. If it cannot, the gate still asks the session
// (at each desktop change and every kLockAskMs); it says so in the log.
inline void watchSessionEvents() {
    std::thread([] {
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
            if (s.log)
                s.log(on ? std::string("desktop.lock events=on")
                         : "desktop.lock events=off err=" + std::to_string(err));
        }
        if (!on) {
            if (w) DestroyWindow(w);
            return;
        }
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
        WTSUnRegisterSessionNotification(w);
        DestroyWindow(w);
    }).detach();
}

// The agent turns the gate on before it captures or injects; `log` gets one
// line now (the session's lock state), one when the lock events are on or
// off, and one at each change of the input desktop or of the lock state
// seen by open().
inline void enable(std::function<void(const std::string&)> log) {
    State& s = state();
    {
        std::lock_guard<std::mutex> g(s.m);
        s.log = std::move(log);
        askLocked(s);
        if (s.log) s.log(std::string("desktop.lock start locked=") + service::sessionLockName(s.lock));
    }
    s.on.store(true);
    watchSessionEvents();
}

// True when capture may hand out a picture and input may go to Windows now:
// the gate is off, or the session is unlocked and the input desktop is the
// user's own.
inline bool open() {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) return true;
    const std::wstring name = inputDesktopName();
    std::lock_guard<std::mutex> g(s.m);
    const bool changed = name != s.last;
    if (service::lockAskDue(changed, s.asked, s.askedAt, GetTickCount64())) askLocked(s);
    const bool ok = service::gateOpen(s.lock, name);
    if (changed || s.lock != s.loggedLock) {
        s.last = name;
        s.loggedLock = s.lock;
        if (s.log) {
            const std::string n = ascii(name);
            s.log("desktop.gate input_desktop=" + (n.empty() ? std::string("unknown") : n) +
                  (ok ? " capture=on input=on" : " capture=paused input=dropped") +
                  " locked=" + service::sessionLockName(s.lock));
        }
    }
    return ok;
}

}  // namespace jlh::desktopgate
