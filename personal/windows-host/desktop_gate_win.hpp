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

#include "frame_slot.hpp"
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

struct State {
    std::atomic<bool> on{false};
    std::mutex m;
    service::LockGate gate;
    // What the last desktop.gate line said (at first: the user's own
    // desktop, unlocked and open, so that nothing is logged while that
    // holds).
    std::wstring loggedDesktop = L"Default";
    service::GateWhy loggedWhy = service::GateWhy::open;
    service::SessionLock loggedLock = service::SessionLock::unlocked;
    service::LockScreen loggedScreen = service::LockScreen::absent;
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
inline void enable(std::function<void(const std::string&)> log) {
    State& s = state();
    {
        std::lock_guard<std::mutex> g(s.m);
        s.log = std::move(log);
    }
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
// gate's count of closings as of this answer.
inline bool openLocked(State& s, const std::wstring& name, uint64_t& closings) {
    const uint64_t now = GetTickCount64();
    if (s.gate.askDue(name != s.gate.desktop(), now)) askLocked(s);
    const service::GateWhy why = s.gate.check(name, now);
    const service::SessionLock shown = s.gate.shown();
    const service::LockScreen screen = s.gate.screen();
    const bool ok = why == service::GateWhy::open;
    if (name != s.loggedDesktop || why != s.loggedWhy || shown != s.loggedLock || screen != s.loggedScreen) {
        s.loggedDesktop = name;
        s.loggedWhy = why;
        s.loggedLock = shown;
        s.loggedScreen = screen;
        s.record.line();
        if (s.log) {
            // The count first: countFrame() stores the time before it counts,
            // so capture_last is never older than the frame counted.
            const uint64_t frames = s.frames.load();
            const uint64_t lastFt = s.lastFrameFt.load();
            const std::string n = ascii(name);
            s.log("desktop.gate input_desktop=" + (n.empty() ? std::string("unknown") : n) +
                  (ok ? " capture=on input=on" : " capture=paused input=dropped") +
                  " locked=" + service::sessionLockName(shown) + " why=" + service::gateWhyName(why) +
                  " capture_total=" + std::to_string(frames) + " capture_last=" + localTime(lastFt) +
                  " lock_screen=" + service::lockScreenName(screen) + gateRecordText(s.record));
        }
    }
    closings = s.gate.closings();
    return ok;
}

// True when capture may hand out a picture and input may go to Windows now:
// the gate is off, or LockGate opens it. `closings` gets the gate's count
// of closings as of this answer (0 with the gate off).
inline bool open(uint64_t& closings) {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) {
        closings = 0;
        return true;
    }
    const std::wstring name = inputDesktopName();
    std::lock_guard<std::mutex> g(s.m);
    return openLocked(s, name, closings);
}

inline bool open() {
    uint64_t closings = 0;
    return open(closings);
}

// The gate's count of closings now, without asking anything (0 with the
// gate off): taken before a grab begins (host_main.cpp).
inline uint64_t closings() {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) return 0;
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
// frame is published after it until the gate opens again.
template <class Publish>
bool handOut(uint64_t closingsAtGrab, Publish&& publish) {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) {
        if (!publish()) return false;
        countFrame(s);
        return true;
    }
    const std::wstring name = inputDesktopName();
    return handOutUnder(
        s.m, closingsAtGrab, [&](uint64_t& closingsNow) { return openLocked(s, name, closingsNow); }, publish,
        [&] { countFrame(s); });
}

// Input goes to Windows (input_win.cpp, sendInputs): `send()` injects the
// events (true: Windows took them all). Review of #102 r4: the gate is
// asked and send() runs under the gate's lock (frame_slot.hpp,
// injectUnder), so a lock event comes before the check (nothing is sent)
// or after send() returned, never between. False: the gate is closed and
// send() was not called, or send() failed. With the gate off, send() only.
template <class Send>
bool inject(Send&& send) {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) return send();
    const std::wstring name = inputDesktopName();
    return injectUnder(
        s.m, s.record,
        [&] {
            uint64_t closings = 0;
            return openLocked(s, name, closings);
        },
        send);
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
