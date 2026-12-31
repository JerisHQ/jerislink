// --fullscreen-proto (prototype, off by default): the borderless window over
// its whole monitor, and the mode the viewer really runs, for the log.
//
// Review of #120 r1:
//  1. A fit only places and sizes the window (kPlaceFlags: SWP_NOZORDER,
//     SWP_NOACTIVATE). A resolution change, a restore or a DPI change after
//     Alt+Tab never puts the viewer over the window in front or takes the
//     keyboard, so input never goes to the host without the user choosing it.
//  2. A display or DPI change while the window is minimized is remembered
//     and fitted on restore (RefitGate), and a restore also fits when the
//     window no longer covers its monitor. WM_DPICHANGED fits the monitor,
//     not the rectangle Windows suggests.
//  3. Every Win32 call is checked and the window and its client area are
//     read back. A fit that does not cover the monitor puts the window back
//     as it was (style and rectangle) and the prototype is off from then on.
//     Tearing follows what the window really became (wantTearingSwapChain,
//     tearsNow), and actualLine() writes the mode really in use.
//
// Review of #120 r2:
//  1. on() (the prototype is engaged: borderless, not put back) and
//     active() (the window covers its monitor right now) are two states.
//     Every WM_WINDOWPOSCHANGED reads the window back (onPositionChanged):
//     a move, a resize or a minimize that leaves the monitor uncovered
//     clears active() at once, so presents stop tearing and the log says
//     mode=off; covering the monitor again sets it back. The window is not
//     moved for it: display, DPI and restore fits still need on().
//  2. The way back reads the style and the rectangle back after setting
//     them. style_restored and rect_restored are 1 only when they match
//     what was saved, not when the calls report success (WM_STYLECHANGING
//     and WM_WINDOWPOSCHANGING can change both on the way).
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <utility>

namespace jl::fsproto {

enum class Mode { Off, Borderless, Tearing };

inline const char* modeName(Mode m) {
    switch (m) {
    case Mode::Borderless: return "borderless";
    case Mode::Tearing: return "tearing";
    case Mode::Off: break;
    }
    return "off";
}

// viewer_options.hpp has already refused any other value.
inline Mode parseMode(const std::string& s) {
    if (s == "borderless") return Mode::Borderless;
    if (s == "tearing") return Mode::Tearing;
    return Mode::Off;
}

// The GPU presenter asks for a tearing swap chain only when the window really
// became the borderless window over its monitor, not because the command
// line asked for it.
inline bool wantTearingSwapChain(Mode requested, bool windowCoversMonitor) {
    return requested == Mode::Tearing && windowCoversMonitor;
}

// A present asks for tearing only while the window still covers its monitor.
inline bool tearsNow(bool swapChainTears, bool windowCoversMonitor) {
    return swapChainTears && windowCoversMonitor;
}

// The mode in use: the window decides borderless, the swap chain tearing.
inline Mode actualMode(Mode requested, bool windowCoversMonitor, bool swapChainTears) {
    if (requested == Mode::Off || !windowCoversMonitor) return Mode::Off;
    if (requested == Mode::Tearing && swapChainTears) return Mode::Tearing;
    return Mode::Borderless;
}

inline std::string actualLine(Mode requested, bool windowCoversMonitor, bool swapChainTears, const char* why) {
    std::string s = "fullscreen_proto.actual mode=";
    s += modeName(actualMode(requested, windowCoversMonitor, swapChainTears));
    s += " requested=";
    s += modeName(requested);
    s += " window=";
    s += windowCoversMonitor ? "fullscreen" : "normal";
    s += " swapchain_tearing=";
    s += swapChainTears ? "on" : "off";
    s += " why=";
    s += why;
    return s;
}

struct Box {
    long left = 0, top = 0, right = 0, bottom = 0;
};

inline bool sameBox(const Box& a, const Box& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

// A fit worked only when the window and its client area are both exactly the monitor.
inline bool coversMonitor(const Box& window, const Box& clientOnScreen, const Box& monitor) {
    return sameBox(window, monitor) && sameBox(clientOnScreen, monitor);
}

inline std::string boxText(const Box& b) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%ld,%ld,%ld,%ld", b.left, b.top, b.right, b.bottom);
    return buf;
}

// Display and DPI changes that come while the window is minimized.
class RefitGate {
public:
    // A display or DPI change. True: fit now. False: minimized, fit on restore.
    bool onChange(bool iconic) {
        if (iconic) {
            pending_ = true;
            return false;
        }
        pending_ = false;
        return true;
    }
    // The window came back from minimized. True: fit now.
    bool onRestore(bool coversNow) {
        const bool fit = pending_ || !coversNow;
        pending_ = false;
        return fit;
    }
    bool pending() const { return pending_; }

private:
    bool pending_ = false;
};

// SetWindowPos flags of every fit and of the way back: place and size only.
// No z-order change and no activation: the window in front stays in front
// and keeps the keyboard.
constexpr UINT kPlaceFlags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_FRAMECHANGED;

inline Box toBox(const RECT& r) { return Box{r.left, r.top, r.right, r.bottom}; }

// No caption and no sizing frame: what the borderless window needs.
inline bool styleIsBorderless(LONG_PTR style) {
    return (style & WS_POPUP) != 0 && (style & WS_CAPTION) == 0 && (style & WS_THICKFRAME) == 0;
}

// Where the window, its client area (screen coordinates) and its monitor
// are now. False (with the failing step and error) when one cannot be read.
struct Placement {
    Box window, client, monitor;
};
inline bool readPlacement(HWND hwnd, Placement& out, const char*& step, DWORD& error) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!mon || !GetMonitorInfoW(mon, &mi)) {
        step = "monitor";
        error = GetLastError();
        return false;
    }
    RECT w{};
    RECT c{};
    if (!GetWindowRect(hwnd, &w) || !GetClientRect(hwnd, &c)) {
        step = "read_back";
        error = GetLastError();
        return false;
    }
    POINT tl{c.left, c.top};
    POINT br{c.right, c.bottom};
    if (!ClientToScreen(hwnd, &tl) || !ClientToScreen(hwnd, &br)) {
        step = "read_back";
        error = GetLastError();
        return false;
    }
    out.window = toBox(w);
    out.client = Box{tl.x, tl.y, br.x, br.y};
    out.monitor = toBox(mi.rcMonitor);
    return true;
}

// The prototype's window state, owned by the UI thread. active() is also
// read by the video thread (activeFlag()) for each present.
class Window {
public:
    using Log = std::function<void(const std::string&)>;
    explicit Window(Log log) : log_(std::move(log)) {}

    Mode requested() const { return requested_; }
    // True from a successful enter() until the window is put back: the
    // window is borderless and display, DPI and restore changes fit it.
    bool on() const { return on_; }
    // True while the window covers its monitor right now (on() and the last
    // read-back covered it). Moves, resizes and minimize clear it.
    bool active() const { return active_.load(std::memory_order_relaxed); }
    const std::atomic<bool>* activeFlag() const { return &active_; }
    uint64_t fits() const { return fits_; }
    uint64_t reverts() const { return reverts_; }

    // Before the first show: no caption, no frame, over the whole monitor.
    // False: the window is as it was (style and rectangle), prototype off.
    bool enter(HWND hwnd, Mode requested) {
        requested_ = requested;
        if (requested == Mode::Off) return false;
        SetLastError(0);
        const LONG_PTR oldStyle = GetWindowLongPtrW(hwnd, GWL_STYLE);
        if (oldStyle == 0 && GetLastError() != 0) {
            failed("start", "read_style", GetLastError(), "");
            log("window.fullscreen_proto=off reason=enter_failed mode=" + std::string(modeName(requested)));
            return false;
        }
        if (!GetWindowRect(hwnd, &savedRect_)) {
            failed("start", "read_rect", GetLastError(), "");
            log("window.fullscreen_proto=off reason=enter_failed mode=" + std::string(modeName(requested)));
            return false;
        }
        savedStyle_ = oldStyle;
        haveSaved_ = true;
        // WS_MINIMIZEBOX keeps minimize from the taskbar button.
        const LONG_PTR want = (oldStyle & WS_VISIBLE) | WS_POPUP | WS_MINIMIZEBOX;
        SetLastError(0);
        const LONG_PTR prev = SetWindowLongPtrW(hwnd, GWL_STYLE, want);
        const DWORD setError = GetLastError();
        if ((prev == 0 && setError != 0) || !styleIsBorderless(GetWindowLongPtrW(hwnd, GWL_STYLE))) {
            failed("start", "set_style", setError, "");
            putBack(hwnd, "enter_failed", "start");
            return false;
        }
        if (!fit(hwnd, "start")) {
            putBack(hwnd, "enter_failed", "start");
            return false;
        }
        on_ = true;
        active_.store(true, std::memory_order_relaxed);
        log("window.fullscreen_proto=on mode=" + std::string(modeName(requested)));
        return true;
    }

    // Fit again now (the first show turned into a maximize). On failure the
    // window goes back as it was and the prototype is off.
    bool refit(HWND hwnd, const char* why) {
        if (!on_) return false;
        if (fit(hwnd, why)) return true;
        putBack(hwnd, "refit_failed", why);
        return false;
    }

    // WM_DISPLAYCHANGE ("display_change") or WM_DPICHANGED ("dpi_changed").
    void onDisplayChange(HWND hwnd, const char* why) {
        if (!on_) return;
        if (!gate_.onChange(IsIconic(hwnd) != FALSE)) {
            log(std::string("window.fullscreen_proto=fit_deferred why=") + why + " minimized=1");
            return;
        }
        refit(hwnd, why);
    }

    // WM_SIZE (type = wParam). Coming back from minimized: fit when a change
    // waited, or when the window no longer covers its monitor.
    void onSize(HWND hwnd, UINT type) {
        const UINT prev = lastSize_;
        lastSize_ = type;
        if (!on_ || type == SIZE_MINIMIZED || prev != SIZE_MINIMIZED) return;
        const bool waited = gate_.pending();
        Placement p;
        const char* step = "";
        DWORD error = 0;
        const bool covers = readPlacement(hwnd, p, step, error) && coversMonitor(p.window, p.client, p.monitor);
        if (!gate_.onRestore(covers)) {
            // It covers: onPositionChanged() has normally set this already.
            active_.store(true, std::memory_order_relaxed);
            log("window.fullscreen_proto=restore_checked covers=1");
            return;
        }
        refit(hwnd, waited ? "restore_after_change" : "restore");
    }

    // WM_WINDOWPOSCHANGED: the window moved, changed size, was minimized or
    // restored. Reads it back; when it no longer covers its monitor the
    // window flag (and with it tearing) is cleared at once, and set again
    // when it covers the monitor again. The window itself is left where it
    // is. Nothing while the prototype is off, or during our own fit.
    void onPositionChanged(HWND hwnd) {
        if (!on_ || placing_) return;
        Placement p;
        const char* step = "";
        DWORD error = 0;
        const bool read = readPlacement(hwnd, p, step, error);
        const bool covers = read && coversMonitor(p.window, p.client, p.monitor);
        if (covers == active()) return;
        active_.store(covers, std::memory_order_relaxed);
        if (covers) {
            log("window.fullscreen_proto=covered monitor=" + boxText(p.monitor));
            return;
        }
        std::string s = std::string("window.fullscreen_proto=uncovered minimized=") + (IsIconic(hwnd) ? "1" : "0");
        if (read)
            s += " window=" + boxText(p.window) + " client=" + boxText(p.client) + " monitor=" + boxText(p.monitor);
        else
            s += std::string(" step=") + step + " error=" + std::to_string(error);
        log(s);
    }

private:
    void log(const std::string& s) const {
        if (log_) log_(s);
    }

    bool failed(const char* why, const char* step, DWORD error, const std::string& detail) const {
        log(std::string("window.fullscreen_proto=fit_failed why=") + why + " step=" + step +
            " error=" + std::to_string(error) + detail);
        return false;
    }

    // Moves and sizes the window over its monitor, then reads it back.
    bool fit(HWND hwnd, const char* why) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        if (!mon || !GetMonitorInfoW(mon, &mi)) return failed(why, "monitor", GetLastError(), "");
        const RECT m = mi.rcMonitor;
        // Our own move: onPositionChanged() waits for the read-back below.
        placing_ = true;
        const BOOL placed = SetWindowPos(hwnd, nullptr, m.left, m.top, m.right - m.left, m.bottom - m.top, kPlaceFlags);
        const DWORD placeError = GetLastError();
        placing_ = false;
        if (!placed) return failed(why, "set_window_pos", placeError, "");
        Placement p;
        const char* step = "";
        DWORD error = 0;
        if (!readPlacement(hwnd, p, step, error)) return failed(why, step, error, "");
        if (!coversMonitor(p.window, p.client, p.monitor)) {
            return failed(why, "check", 0,
                          " window=" + boxText(p.window) + " client=" + boxText(p.client) +
                              " monitor=" + boxText(p.monitor));
        }
        ++fits_;
        active_.store(true, std::memory_order_relaxed);
        char buf[192];
        std::snprintf(buf, sizeof(buf), "window.fullscreen_proto=fit why=%s monitor=%ld,%ld,%ld,%ld client=%ldx%ld",
                      why, p.monitor.left, p.monitor.top, p.monitor.right, p.monitor.bottom,
                      p.client.right - p.client.left, p.client.bottom - p.client.top);
        log(buf);
        return true;
    }

    // The window as it was before enter(): its style (keeping whether it is
    // visible or minimized now) and its rectangle; z-order and activation
    // untouched. The prototype is off from here on. Both are read back:
    // restored=1 only when the window really has them (Windows can change
    // a style or a rectangle on the way and still report success). Never
    // called while minimized, where the rectangle reads as the icon's.
    void putBack(HWND hwnd, const char* reason, const char* why) {
        on_ = false;
        active_.store(false, std::memory_order_relaxed);
        gate_ = RefitGate{};
        ++reverts_;
        bool styleOk = false;
        bool rectOk = false;
        std::string detail;
        if (haveSaved_) {
            const LONG_PTR keep = WS_VISIBLE | WS_MINIMIZE | WS_MAXIMIZE;
            const LONG_PTR back = (savedStyle_ & ~keep) | (GetWindowLongPtrW(hwnd, GWL_STYLE) & keep);
            SetLastError(0);
            const LONG_PTR prev = SetWindowLongPtrW(hwnd, GWL_STYLE, back);
            const bool styleSet = !(prev == 0 && GetLastError() != 0);
            const bool rectSet = SetWindowPos(hwnd, nullptr, savedRect_.left, savedRect_.top,
                                              savedRect_.right - savedRect_.left, savedRect_.bottom - savedRect_.top,
                                              kPlaceFlags) != FALSE;
            SetLastError(0);
            const LONG_PTR styleNow = GetWindowLongPtrW(hwnd, GWL_STYLE);
            const bool styleRead = !(styleNow == 0 && GetLastError() != 0);
            RECT rectNow{};
            const bool rectRead = GetWindowRect(hwnd, &rectNow) != FALSE;
            styleOk = styleSet && styleRead && (styleNow & ~keep) == (savedStyle_ & ~keep);
            rectOk = rectSet && rectRead && sameBox(toBox(rectNow), toBox(savedRect_));
            if (!styleOk) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), " style=0x%llx want=0x%llx set=%d",
                              static_cast<unsigned long long>(styleNow & ~keep),
                              static_cast<unsigned long long>(savedStyle_ & ~keep), styleSet ? 1 : 0);
                detail += buf;
            }
            if (!rectOk) {
                detail += " rect=" + (rectRead ? boxText(toBox(rectNow)) : std::string("unread")) +
                          " want=" + boxText(toBox(savedRect_)) + " set=" + (rectSet ? "1" : "0");
            }
        }
        log(std::string("window.fullscreen_proto=off reason=") + reason + " why=" + why +
            " mode=" + modeName(requested_) + " style_restored=" + (styleOk ? "1" : "0") +
            " rect_restored=" + (rectOk ? "1" : "0") + detail);
    }

    Log log_;
    Mode requested_ = Mode::Off;
    bool on_ = false;
    bool placing_ = false;
    std::atomic<bool> active_{false};
    RefitGate gate_;
    UINT lastSize_ = SIZE_RESTORED;
    bool haveSaved_ = false;
    LONG_PTR savedStyle_ = 0;
    RECT savedRect_{};
    uint64_t fits_ = 0;
    uint64_t reverts_ = 0;
};

}  // namespace jl::fsproto
