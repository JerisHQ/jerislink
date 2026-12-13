// JerisLink Windows host, H7b: the display stays on while a viewer streams
// (--keep-display on|off, on by default).
//
// When Windows turns the display off for idle time (the power plan, or the
// lock screen's own shorter timeout), Desktop Duplication may fail with
// E_ACCESSDENIED (0x80070005) until it is on again, and nobody at the PC
// wakes it for a remote viewer. Other streaming hosts hold
// ES_DISPLAY_REQUIRED while they capture for the same reason. The host
// asks for it while a session holds the stream and gives it back when
// none does; --keep-display off never asks.
//
// SetThreadExecutionState is per thread: the request stays while the
// thread that made it lives, and only that thread can change it. The host
// calls it from the video loop's thread only, which runs as long as the
// host serves.
//
// Portable: KeepDisplay decides; apply() is Windows only.
#pragma once

#ifdef _WIN32
#include <windows.h>
#endif

namespace jlh::display {

// What to ask Windows for on this turn of the video loop.
enum class Request { none, hold, release };

inline const char* requestName(Request r) {
    switch (r) {
    case Request::hold: return "hold";
    case Request::release: return "release";
    case Request::none: break;
    }
    return "none";
}

// The request the video loop's thread holds. update() is given, on every
// turn, whether a session holds the stream; it answers hold once when one
// starts (on only), release once when none is left (or the host stops),
// and none otherwise. A failed hold is not asked again until the next
// session: the stream does not depend on it, and the log says so once.
class KeepDisplay {
public:
    explicit KeepDisplay(bool on) : on_(on) {}

    bool on() const { return on_; }
    bool held() const { return held_; }

    Request update(bool session) {
        if (session && on_ && !held_ && !tried_) {
            tried_ = true;
            return Request::hold;
        }
        if (!session) {
            tried_ = false;
            if (held_) return Request::release;
        }
        return Request::none;
    }

    // What apply() did with the request update() gave.
    void applied(Request r, bool ok) {
        if (r == Request::hold) held_ = ok;
        else if (r == Request::release) held_ = false;
    }

    // The host stops: release if held.
    Request stop() {
        tried_ = false;
        return held_ ? Request::release : Request::none;
    }

private:
    bool on_;
    bool held_ = false;
    bool tried_ = false;  // a hold was asked in this session
};

#ifdef _WIN32
// The execution state this thread asks for: the display (and so the
// system) required, or nothing beyond ES_CONTINUOUS (the request cleared).
// Returns the thread's state before, 0 when Windows refused.
inline EXECUTION_STATE apply(Request r) {
    if (r == Request::hold) return SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED);
    if (r == Request::release) return SetThreadExecutionState(ES_CONTINUOUS);
    return 0;
}
#endif

}  // namespace jlh::display
