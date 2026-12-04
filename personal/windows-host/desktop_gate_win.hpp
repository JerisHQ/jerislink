#pragma once

// H7a, review of #102 (item 4): the agent (SYSTEM, in the console session,
// on winsta0\Default) shows and drives only the user's own desktop. While
// another desktop takes the input (the UAC prompt, the lock screen, the
// sign-in screen: "Winlogon"; a screen saver), capture hands out no new
// picture and no input goes to Windows (host_service.hpp, normalDesktop).
// The host started any other way (not --agent) runs as a user, who cannot
// open those desktops anyway: the gate stays off and nothing changes.

#include <windows.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>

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

struct State {
    std::atomic<bool> on{false};
    std::mutex m;
    std::wstring last = L"Default";
    std::function<void(const std::string&)> log;
};

inline State& state() {
    static State s;
    return s;
}

// The agent turns the gate on before it captures or injects; `log` gets one
// line at each change of the input desktop.
inline void enable(std::function<void(const std::string&)> log) {
    State& s = state();
    {
        std::lock_guard<std::mutex> g(s.m);
        s.log = std::move(log);
    }
    s.on.store(true);
}

// True when capture may hand out a picture and input may go to Windows now:
// the gate is off, or the input desktop is the user's own.
inline bool open() {
    State& s = state();
    if (!s.on.load(std::memory_order_relaxed)) return true;
    const std::wstring name = inputDesktopName();
    const bool ok = service::normalDesktop(name);
    std::lock_guard<std::mutex> g(s.m);
    if (name != s.last) {
        s.last = name;
        if (s.log) {
            std::string n;
            for (wchar_t c : name) n.push_back(c > 0x20 && c < 0x7F ? char(c) : '?');
            s.log("desktop.gate input_desktop=" + (n.empty() ? std::string("unknown") : n) +
                  (ok ? " capture=on input=on" : " capture=paused input=dropped"));
        }
    }
    return ok;
}

}  // namespace jlh::desktopgate
