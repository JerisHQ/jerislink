// Console test for the --fullscreen-proto window rules (fullscreen_proto.hpp),
// reviews of #120 r1 and r2. The pure rules first, then real Win32 windows on
// this desktop (per-monitor DPI aware, as the viewer):
// 1. A fit (display change, DPI change, restore) never raises the viewer
//    over the window in front or activates it: z-order, active and
//    foreground window are the same after it. Control: the r0 fit
//    (HWND_TOP, no SWP_NOZORDER / SWP_NOACTIVATE) puts the viewer on top.
// 2. A display or DPI change while minimized is fitted on restore, and a
//    restore fits a window that no longer covers its monitor. Control: the
//    r0 handler (skip while minimized, nothing on restore) leaves the
//    restored window short of the monitor.
// 3. A fit that does not cover the monitor, a style that does not stay
//    borderless and a window that cannot be read all put the window back
//    (style and rectangle), say why in the log, and leave the prototype
//    off, so tearing is off and the log says mode=off.
// Review r2:
// 1. A plain resize, move or minimize (no display or DPI message) that
//    leaves the monitor uncovered clears the window flag at once: no
//    tearing presents, actual mode=off, "uncovered" in the log; covering
//    the monitor again turns it back on.
// 2. The way back is read back: a rectangle moved by WM_WINDOWPOSCHANGING
//    or a style changed by WM_STYLECHANGING is logged as not restored (0),
//    although SetWindowPos and SetWindowLongPtr report success.
// Off (the default): enter() and the window events do nothing at all.
#include "fullscreen_proto.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace jl::fsproto;

static int gFailures = 0;
static int gChecks = 0;

static void expect(bool ok, const char* what, int line) {
    ++gChecks;
    if (!ok) {
        ++gFailures;
        std::printf("FAIL line %d: %s\n", line, what);
    }
}
#define EXPECT(cond) expect((cond), #cond, __LINE__)

static_assert((kPlaceFlags & SWP_NOZORDER) != 0, "a fit must keep the z-order");
static_assert((kPlaceFlags & SWP_NOACTIVATE) != 0, "a fit must not activate the window");
static_assert((kPlaceFlags & SWP_SHOWWINDOW) == 0, "a fit must not show the window");

namespace {

// --- pure rules -----------------------------------------------------------

void testModes() {
    EXPECT(parseMode("off") == Mode::Off);
    EXPECT(parseMode("borderless") == Mode::Borderless);
    EXPECT(parseMode("tearing") == Mode::Tearing);
    EXPECT(parseMode("") == Mode::Off);
    EXPECT(std::string(modeName(Mode::Off)) == "off");
    EXPECT(std::string(modeName(Mode::Borderless)) == "borderless");
    EXPECT(std::string(modeName(Mode::Tearing)) == "tearing");
}

void testTearingFollowsWindow() {
    // Item 3: the command line alone never makes a tearing swap chain.
    EXPECT(wantTearingSwapChain(Mode::Tearing, true));
    EXPECT(!wantTearingSwapChain(Mode::Tearing, false));
    EXPECT(!wantTearingSwapChain(Mode::Borderless, true));
    EXPECT(!wantTearingSwapChain(Mode::Off, true));
    EXPECT(tearsNow(true, true));
    EXPECT(!tearsNow(true, false));
    EXPECT(!tearsNow(false, true));

    EXPECT(actualMode(Mode::Off, true, true) == Mode::Off);
    EXPECT(actualMode(Mode::Borderless, false, false) == Mode::Off);
    EXPECT(actualMode(Mode::Borderless, true, false) == Mode::Borderless);
    EXPECT(actualMode(Mode::Tearing, true, true) == Mode::Tearing);
    // Tearing asked, the system has none: the session runs borderless.
    EXPECT(actualMode(Mode::Tearing, true, false) == Mode::Borderless);
    // The window went back: whatever the swap chain can do, mode=off.
    EXPECT(actualMode(Mode::Tearing, false, true) == Mode::Off);

    EXPECT(actualLine(Mode::Tearing, true, true, "start") ==
           "fullscreen_proto.actual mode=tearing requested=tearing window=fullscreen swapchain_tearing=on why=start");
    EXPECT(actualLine(Mode::Tearing, false, false, "start") ==
           "fullscreen_proto.actual mode=off requested=tearing window=normal swapchain_tearing=off why=start");
    EXPECT(actualLine(Mode::Borderless, true, false, "change") ==
           "fullscreen_proto.actual mode=borderless requested=borderless window=fullscreen swapchain_tearing=off why=change");
}

void testCovers() {
    const Box m{0, 0, 1920, 1080};
    EXPECT(coversMonitor(m, m, m));
    EXPECT(!coversMonitor(Box{0, 0, 1904, 1080}, Box{0, 0, 1904, 1080}, m));
    // The window fills the monitor but a frame still eats into the client.
    EXPECT(!coversMonitor(m, Box{8, 31, 1912, 1072}, m));
    EXPECT(!coversMonitor(Box{1920, 0, 3840, 1080}, Box{1920, 0, 3840, 1080}, m));
    EXPECT(boxText(Box{-1920, 0, 0, 1080}) == "-1920,0,0,1080");
    EXPECT(styleIsBorderless(WS_POPUP | WS_MINIMIZEBOX | WS_VISIBLE));
    EXPECT(!styleIsBorderless(WS_OVERLAPPEDWINDOW));
    EXPECT(!styleIsBorderless(WS_POPUP | WS_CAPTION));
    EXPECT(!styleIsBorderless(WS_POPUP | WS_THICKFRAME));
}

void testRefitGate() {
    RefitGate g;
    EXPECT(g.onChange(false));  // shown: fit now
    EXPECT(!g.pending());
    EXPECT(!g.onChange(true));  // minimized: later
    EXPECT(g.pending());
    EXPECT(g.onRestore(true));  // a change waited: fit even if it still covers
    EXPECT(!g.pending());
    EXPECT(!g.onRestore(true));  // nothing waited, still covers
    EXPECT(g.onRestore(false));  // nothing waited, no longer covers
    EXPECT(!g.onChange(true));
    EXPECT(g.onChange(false));  // a later change while shown fits and clears it
    EXPECT(!g.pending());
}

// --- real windows ---------------------------------------------------------

struct TestWin {
    Window* proto = nullptr;
    // The r0 handler: WM_DISPLAYCHANGE fits only when not minimized, with
    // HWND_TOP and without SWP_NOZORDER / SWP_NOACTIVATE; nothing on WM_SIZE.
    bool r0 = false;
    // WM_WINDOWPOSCHANGING takes 16 px off a size as wide as the monitor.
    bool shrink = false;
    // WM_STYLECHANGING keeps the caption.
    bool keepCaption = false;
    // WM_WINDOWPOSCHANGING moves a request for nudgeAt's top-left 24 px right.
    bool nudge = false;
    RECT nudgeAt{};
    // WM_STYLECHANGING drops the sizing frame from a style with a caption.
    bool dropFrameOnBack = false;
};

std::vector<std::string> gLog;

Window::Log logger() {
    return [](const std::string& line) {
        std::printf("  log: %s\n", line.c_str());
        gLog.push_back(line);
    };
}

bool logged(const std::string& needle) {
    for (const auto& l : gLog)
        if (l.find(needle) != std::string::npos) return true;
    return false;
}

Box monitorOf(HWND h) {
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
    return toBox(mi.rcMonitor);
}

// r0 fullscreenProtoFit(), kept here as the control.
void r0Fit(HWND h) {
    const Box m = monitorOf(h);
    SetWindowPos(h, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
}

LRESULT CALLBACK testProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(h, msg, wp, lp);
    }
    auto* t = reinterpret_cast<TestWin*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (!t) return DefWindowProcW(h, msg, wp, lp);
    switch (msg) {
    case WM_WINDOWPOSCHANGING: {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        if (t->shrink) {
            const Box m = monitorOf(h);
            if (!(pos->flags & SWP_NOSIZE) && pos->cx >= m.right - m.left) pos->cx -= 16;
        }
        if (t->nudge && !(pos->flags & SWP_NOMOVE) && pos->x == t->nudgeAt.left && pos->y == t->nudgeAt.top)
            pos->x += 24;
        break;
    }
    case WM_WINDOWPOSCHANGED:
        if (t->proto && !t->r0) t->proto->onPositionChanged(h);
        break;
    case WM_STYLECHANGING:
        if (wp == static_cast<WPARAM>(GWL_STYLE)) {
            auto* ss = reinterpret_cast<STYLESTRUCT*>(lp);
            if (t->keepCaption) ss->styleNew |= WS_CAPTION;
            if (t->dropFrameOnBack && (ss->styleNew & WS_CAPTION) == WS_CAPTION) ss->styleNew &= ~WS_THICKFRAME;
        }
        break;
    case WM_DISPLAYCHANGE:
        if (t->r0) {
            if (!IsIconic(h)) r0Fit(h);
        } else if (t->proto) {
            t->proto->onDisplayChange(h, "display_change");
        }
        break;
    case WM_DPICHANGED:
        if (t->proto && !t->r0) {
            t->proto->onDisplayChange(h, "dpi_changed");
            return 0;
        }
        break;
    case WM_SIZE:
        if (t->proto && !t->r0) t->proto->onSize(h, static_cast<UINT>(wp));
        return 0;
    default:
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

const wchar_t* kClass = L"JerislinkFullscreenProtoTest";

HWND makeWindow(TestWin* t, const wchar_t* title, int x, int y, int w, int hgt) {
    return CreateWindowExW(0, kClass, title, WS_OVERLAPPEDWINDOW, x, y, w, hgt, nullptr, nullptr,
                           GetModuleHandleW(nullptr), t);
}

void pump() {
    MSG m;
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
}

// upper is somewhere above lower in the z-order.
bool isAbove(HWND upper, HWND lower) {
    for (HWND h = GetWindow(upper, GW_HWNDNEXT); h; h = GetWindow(h, GW_HWNDNEXT))
        if (h == lower) return true;
    return false;
}

bool covers(HWND h) {
    Placement p;
    const char* step = "";
    DWORD error = 0;
    return readPlacement(h, p, step, error) && coversMonitor(p.window, p.client, p.monitor);
}

bool sameRect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

void sendDisplayChange(HWND h) {
    const Box m = monitorOf(h);
    SendMessageW(h, WM_DISPLAYCHANGE, 32, MAKELPARAM(m.right - m.left, m.bottom - m.top));
}

void sendDpiChanged(HWND h) {
    // The rectangle Windows would suggest: the window at a new scale. The
    // prototype covers the monitor instead.
    RECT suggested{40, 40, 840, 640};
    SendMessageW(h, WM_DPICHANGED, MAKEWPARAM(144, 144), reinterpret_cast<LPARAM>(&suggested));
}

// While minimized the restored rectangle no longer covers the monitor, as
// after a resolution change made the monitor larger.
void shrinkNormalRect(HWND h) {
    WINDOWPLACEMENT wpl{};
    wpl.length = sizeof(wpl);
    GetWindowPlacement(h, &wpl);
    wpl.rcNormalPosition = RECT{50, 50, 450, 350};
    wpl.showCmd = SW_SHOWMINNOACTIVE;
    SetWindowPlacement(h, &wpl);
}

void testOff() {
    std::printf("off (the default)\n");
    gLog.clear();
    TestWin t;
    Window proto(logger());
    t.proto = &proto;
    HWND h = makeWindow(&t, L"off", 100, 100, 640, 480);
    EXPECT(h != nullptr);
    RECT before{};
    GetWindowRect(h, &before);
    const LONG_PTR styleBefore = GetWindowLongPtrW(h, GWL_STYLE);
    EXPECT(!proto.enter(h, Mode::Off));
    EXPECT(!proto.active());
    ShowWindow(h, SW_SHOWNOACTIVATE);
    sendDisplayChange(h);
    sendDpiChanged(h);
    ShowWindow(h, SW_SHOWMINNOACTIVE);
    ShowWindow(h, SW_SHOWNOACTIVATE);
    pump();
    RECT after{};
    GetWindowRect(h, &after);
    EXPECT(sameRect(before, after));
    EXPECT((GetWindowLongPtrW(h, GWL_STYLE) & ~static_cast<LONG_PTR>(WS_VISIBLE | WS_MINIMIZE)) ==
           (styleBefore & ~static_cast<LONG_PTR>(WS_VISIBLE | WS_MINIMIZE)));
    EXPECT(gLog.empty());
    EXPECT(proto.fits() == 0 && proto.reverts() == 0);
    // Review r2: a resize and a move without the prototype log nothing either.
    SetWindowPos(h, nullptr, 0, 0, 300, 200, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(h, nullptr, 150, 150, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    pump();
    EXPECT(gLog.empty());
    EXPECT(!proto.active());
    EXPECT(proto.fits() == 0 && proto.reverts() == 0);
    DestroyWindow(h);
}

void testWindowRules() {
    gLog.clear();
    TestWin pt;
    Window proto(logger());
    pt.proto = &proto;
    HWND p = makeWindow(&pt, L"viewer", 100, 100, 640, 480);
    EXPECT(p != nullptr);
    RECT normalRect{};
    GetWindowRect(p, &normalRect);

    std::printf("enter\n");
    EXPECT(proto.enter(p, Mode::Tearing));
    EXPECT(proto.active());
    EXPECT(proto.activeFlag()->load());
    EXPECT(styleIsBorderless(GetWindowLongPtrW(p, GWL_STYLE)));
    EXPECT(covers(p));
    EXPECT(logged("window.fullscreen_proto=fit why=start"));
    EXPECT(logged("window.fullscreen_proto=on mode=tearing"));
    EXPECT(wantTearingSwapChain(proto.requested(), proto.active()));
    ShowWindow(p, SW_SHOW);
    pump();

    // The window the user Alt+Tabbed to.
    TestWin ot;
    HWND o = makeWindow(&ot, L"other", 200, 200, 400, 300);
    EXPECT(o != nullptr);
    ShowWindow(o, SW_SHOW);
    SetWindowPos(o, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetActiveWindow(o);
    pump();
    EXPECT(isAbove(o, p));  // precondition

    std::printf("item 1: display and DPI change with another window in front\n");
    {
        const HWND activeBefore = GetActiveWindow();
        const HWND foregroundBefore = GetForegroundWindow();
        std::printf("  active=%s foreground=%s\n",
                    activeBefore == o ? "other" : activeBefore == p ? "viewer" : "none/else",
                    foregroundBefore == o ? "other" : foregroundBefore == p ? "viewer" : "none/else");
        sendDisplayChange(p);
        pump();
        EXPECT(logged("window.fullscreen_proto=fit why=display_change"));
        EXPECT(covers(p));
        EXPECT(isAbove(o, p));
        EXPECT(GetActiveWindow() == activeBefore);
        EXPECT(GetForegroundWindow() == foregroundBefore);

        // A DPI change after the window moved off its monitor size.
        SetWindowPos(p, nullptr, 0, 0, 300, 200, SWP_NOZORDER | SWP_NOACTIVATE);
        EXPECT(!covers(p));
        sendDpiChanged(p);
        pump();
        EXPECT(logged("window.fullscreen_proto=fit why=dpi_changed"));
        EXPECT(covers(p));
        EXPECT(isAbove(o, p));
        EXPECT(GetActiveWindow() == activeBefore);
        EXPECT(GetForegroundWindow() == foregroundBefore);

        // Control: the r0 fit puts the viewer over the window in front.
        r0Fit(p);
        pump();
        const bool r0Raised = isAbove(p, o);
        std::printf("  control r0 fit: viewer raised over the other window=%s, active=%s\n",
                    r0Raised ? "yes" : "no", GetActiveWindow() == p ? "viewer" : "unchanged/else");
        EXPECT(r0Raised);
        // Back as it was for the next steps.
        SetWindowPos(o, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetActiveWindow(o);
        pump();
        EXPECT(isAbove(o, p));
    }

    std::printf("item 2: changes while minimized, and restore\n");
    {
        const uint64_t fitsBefore = proto.fits();
        // Nothing changed: the restore only checks.
        ShowWindow(p, SW_SHOWMINNOACTIVE);
        EXPECT(IsIconic(p));
        ShowWindow(p, SW_SHOWNOACTIVATE);
        pump();
        EXPECT(!IsIconic(p));
        EXPECT(logged("window.fullscreen_proto=restore_checked covers=1"));
        EXPECT(proto.fits() == fitsBefore);
        EXPECT(covers(p));

        // A display change while minimized: deferred, fitted on restore.
        ShowWindow(p, SW_SHOWMINNOACTIVE);
        shrinkNormalRect(p);
        sendDisplayChange(p);
        EXPECT(logged("window.fullscreen_proto=fit_deferred why=display_change minimized=1"));
        EXPECT(IsIconic(p));
        ShowWindow(p, SW_SHOWNOACTIVATE);
        pump();
        EXPECT(!IsIconic(p));
        EXPECT(logged("window.fullscreen_proto=fit why=restore_after_change"));
        EXPECT(covers(p));
        EXPECT(proto.active());

        // A DPI change while minimized: the same.
        gLog.clear();
        ShowWindow(p, SW_SHOWMINNOACTIVE);
        shrinkNormalRect(p);
        sendDpiChanged(p);
        EXPECT(logged("window.fullscreen_proto=fit_deferred why=dpi_changed minimized=1"));
        ShowWindow(p, SW_SHOWNOACTIVATE);
        pump();
        EXPECT(logged("window.fullscreen_proto=fit why=restore_after_change"));
        EXPECT(covers(p));

        // No message at all, but the restored window falls short: fitted.
        gLog.clear();
        ShowWindow(p, SW_SHOWMINNOACTIVE);
        shrinkNormalRect(p);
        ShowWindow(p, SW_SHOWNOACTIVATE);
        pump();
        EXPECT(logged("window.fullscreen_proto=fit why=restore"));
        EXPECT(covers(p));
        EXPECT(proto.active());
        EXPECT(proto.reverts() == 0);

        // Control: the r0 handler skips the change while minimized and does
        // nothing on restore; the window stays short of the monitor.
        TestWin ct;
        Window unused(logger());
        ct.proto = &unused;
        ct.r0 = true;
        HWND c = makeWindow(&ct, L"r0", 120, 120, 640, 480);
        SetWindowLongPtrW(c, GWL_STYLE, WS_POPUP | WS_MINIMIZEBOX);
        r0Fit(c);
        ShowWindow(c, SW_SHOWNOACTIVATE);
        pump();
        EXPECT(covers(c));
        ShowWindow(c, SW_SHOWMINNOACTIVE);
        shrinkNormalRect(c);
        sendDisplayChange(c);
        ShowWindow(c, SW_SHOWNOACTIVATE);
        pump();
        const bool r0Covers = covers(c);
        std::printf("  control r0 handler: restored window covers its monitor=%s\n", r0Covers ? "yes" : "no");
        EXPECT(!r0Covers);
        DestroyWindow(c);
        SetWindowPos(o, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetActiveWindow(o);
        pump();
    }

    std::printf("item 3: a fit that fails at run time puts the window back\n");
    {
        gLog.clear();
        EXPECT(isAbove(o, p));
        const HWND activeBefore = GetActiveWindow();
        const HWND foregroundBefore = GetForegroundWindow();
        pt.shrink = true;
        sendDisplayChange(p);
        pump();
        EXPECT(logged("window.fullscreen_proto=fit_failed why=display_change step=check"));
        EXPECT(logged("window.fullscreen_proto=off reason=refit_failed why=display_change mode=tearing "
                      "style_restored=1 rect_restored=1"));
        EXPECT(!proto.active());
        EXPECT(!proto.activeFlag()->load());
        EXPECT(proto.reverts() == 1);
        const LONG_PTR style = GetWindowLongPtrW(p, GWL_STYLE);
        EXPECT((style & WS_CAPTION) == WS_CAPTION);
        EXPECT((style & WS_THICKFRAME) != 0);
        EXPECT((style & WS_POPUP) == 0);
        RECT now{};
        GetWindowRect(p, &now);
        EXPECT(sameRect(now, normalRect));
        EXPECT(isAbove(o, p));
        EXPECT(GetActiveWindow() == activeBefore);
        EXPECT(GetForegroundWindow() == foregroundBefore);
        // Tearing follows the window: no tearing presents, the log says off.
        EXPECT(!tearsNow(true, proto.activeFlag()->load()));
        EXPECT(actualLine(proto.requested(), proto.active(), true, "change") ==
               "fullscreen_proto.actual mode=off requested=tearing window=normal swapchain_tearing=on why=change");
        // Off from here on: later changes leave the window alone.
        pt.shrink = false;
        gLog.clear();
        sendDisplayChange(p);
        ShowWindow(p, SW_SHOWMINNOACTIVE);
        ShowWindow(p, SW_SHOWNOACTIVATE);
        pump();
        EXPECT(gLog.empty());
        EXPECT(!covers(p));
    }
    DestroyWindow(o);
    DestroyWindow(p);
}

void testEnterFailures() {
    std::printf("item 3: enter that cannot cover the monitor\n");
    {
        gLog.clear();
        TestWin t;
        Window proto(logger());
        t.proto = &proto;
        t.shrink = true;
        HWND q = makeWindow(&t, L"shrink", 120, 120, 500, 400);
        RECT before{};
        GetWindowRect(q, &before);
        EXPECT(!proto.enter(q, Mode::Tearing));
        EXPECT(!proto.active());
        EXPECT(logged("window.fullscreen_proto=fit_failed why=start step=check"));
        EXPECT(logged("window.fullscreen_proto=off reason=enter_failed why=start mode=tearing "
                      "style_restored=1 rect_restored=1"));
        EXPECT(!logged("window.fullscreen_proto=on"));
        const LONG_PTR style = GetWindowLongPtrW(q, GWL_STYLE);
        EXPECT((style & WS_CAPTION) == WS_CAPTION && (style & WS_THICKFRAME) != 0 && (style & WS_POPUP) == 0);
        RECT after{};
        GetWindowRect(q, &after);
        EXPECT(sameRect(before, after));
        EXPECT(!wantTearingSwapChain(proto.requested(), proto.active()));
        EXPECT(actualLine(proto.requested(), proto.active(), false, "start") ==
               "fullscreen_proto.actual mode=off requested=tearing window=normal swapchain_tearing=off why=start");
        DestroyWindow(q);
    }
    std::printf("item 3: enter whose style does not stay borderless\n");
    {
        gLog.clear();
        TestWin t;
        Window proto(logger());
        t.proto = &proto;
        t.keepCaption = true;
        HWND q = makeWindow(&t, L"caption", 120, 120, 500, 400);
        RECT before{};
        GetWindowRect(q, &before);
        EXPECT(!proto.enter(q, Mode::Borderless));
        EXPECT(!proto.active());
        EXPECT(logged("window.fullscreen_proto=fit_failed why=start step=set_style"));
        EXPECT(logged("window.fullscreen_proto=off reason=enter_failed why=start mode=borderless"));
        EXPECT(!logged("window.fullscreen_proto=fit why=start"));
        RECT after{};
        GetWindowRect(q, &after);
        EXPECT(sameRect(before, after));
        DestroyWindow(q);
    }
    std::printf("item 3: enter on a window that is gone\n");
    {
        gLog.clear();
        TestWin t;
        Window proto(logger());
        HWND q = makeWindow(&t, L"gone", 120, 120, 500, 400);
        DestroyWindow(q);
        EXPECT(!proto.enter(q, Mode::Tearing));
        EXPECT(!proto.active());
        EXPECT(logged("window.fullscreen_proto=fit_failed why=start step=read_style"));
        EXPECT(logged("window.fullscreen_proto=off reason=enter_failed mode=tearing"));
    }
}

// Review r2, item 1: no display or DPI message, only the window moving or
// changing size, as a drag, a snap or another program can do.
void testMoveResize() {
    std::printf("review r2 item 1: a plain resize or move, no display or DPI message\n");
    gLog.clear();
    TestWin t;
    Window proto(logger());
    t.proto = &proto;
    HWND p = makeWindow(&t, L"move", 100, 100, 640, 480);
    EXPECT(p != nullptr);
    EXPECT(proto.enter(p, Mode::Tearing));
    ShowWindow(p, SW_SHOWNOACTIVATE);
    pump();
    EXPECT(covers(p));
    EXPECT(proto.active());
    EXPECT(tearsNow(true, proto.activeFlag()->load()));
    const Box m = monitorOf(p);
    const uint64_t fitsBefore = proto.fits();

    // Smaller, same place: the window flag is cleared at once.
    gLog.clear();
    SetWindowPos(p, nullptr, 0, 0, 300, 200, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    pump();
    EXPECT(!covers(p));  // precondition
    EXPECT(!proto.active());
    EXPECT(!proto.activeFlag()->load());
    EXPECT(!tearsNow(true, proto.activeFlag()->load()));
    EXPECT(actualLine(proto.requested(), proto.active(), true, "change") ==
           "fullscreen_proto.actual mode=off requested=tearing window=normal swapchain_tearing=on why=change");
    EXPECT(logged("window.fullscreen_proto=uncovered minimized=0"));
    // The size the window was given stays: only the flag follows it.
    EXPECT(proto.fits() == fitsBefore);
    EXPECT(proto.reverts() == 0);

    // Over the whole monitor again: tearing again.
    gLog.clear();
    SetWindowPos(p, nullptr, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_NOZORDER | SWP_NOACTIVATE);
    pump();
    EXPECT(covers(p));
    EXPECT(proto.active());
    EXPECT(tearsNow(true, proto.activeFlag()->load()));
    EXPECT(logged("window.fullscreen_proto=covered"));

    // Moved, same size: no longer over the monitor.
    gLog.clear();
    SetWindowPos(p, nullptr, m.left + 100, m.top + 50, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    pump();
    EXPECT(!covers(p));  // precondition
    EXPECT(!proto.active());
    EXPECT(!tearsNow(true, proto.activeFlag()->load()));
    EXPECT(actualMode(proto.requested(), proto.active(), true) == Mode::Off);
    EXPECT(logged("window.fullscreen_proto=uncovered minimized=0"));

    // Still the prototype: a display change covers the monitor again.
    gLog.clear();
    sendDisplayChange(p);
    pump();
    EXPECT(logged("window.fullscreen_proto=fit why=display_change"));
    EXPECT(covers(p));
    EXPECT(proto.active());
    EXPECT(tearsNow(true, proto.activeFlag()->load()));

    // Minimized: not over the monitor either; covered again on restore.
    gLog.clear();
    ShowWindow(p, SW_SHOWMINNOACTIVE);
    pump();
    EXPECT(IsIconic(p));
    EXPECT(!proto.active());
    EXPECT(!tearsNow(true, proto.activeFlag()->load()));
    EXPECT(logged("window.fullscreen_proto=uncovered minimized=1"));
    ShowWindow(p, SW_SHOWNOACTIVATE);
    pump();
    EXPECT(covers(p));
    EXPECT(proto.active());
    EXPECT(logged("window.fullscreen_proto=covered"));
    EXPECT(proto.reverts() == 0);
    DestroyWindow(p);
}

// Review r2, item 2: Windows can change the way back and still report
// success. The fit fails (shrink), so enter() puts the window back.
void testPutBackReadBack() {
    std::printf("review r2 item 2: the rectangle of the way back is moved by WM_WINDOWPOSCHANGING\n");
    {
        gLog.clear();
        TestWin t;
        Window proto(logger());
        t.proto = &proto;
        t.shrink = true;
        HWND q = makeWindow(&t, L"nudge", 120, 120, 500, 400);
        RECT before{};
        GetWindowRect(q, &before);
        t.nudge = true;
        t.nudgeAt = before;
        EXPECT(!proto.enter(q, Mode::Tearing));
        EXPECT(!proto.active());
        RECT after{};
        GetWindowRect(q, &after);
        EXPECT(after.left == before.left + 24 && after.top == before.top);  // precondition
        EXPECT(logged("window.fullscreen_proto=off reason=enter_failed why=start mode=tearing "
                      "style_restored=1 rect_restored=0"));
        EXPECT(!logged("rect_restored=1"));
        DestroyWindow(q);
    }
    std::printf("review r2 item 2: the style of the way back is changed by WM_STYLECHANGING\n");
    {
        gLog.clear();
        TestWin t;
        Window proto(logger());
        t.proto = &proto;
        t.shrink = true;
        t.dropFrameOnBack = true;
        HWND q = makeWindow(&t, L"frame", 120, 120, 500, 400);
        EXPECT(!proto.enter(q, Mode::Tearing));
        EXPECT(!proto.active());
        EXPECT((GetWindowLongPtrW(q, GWL_STYLE) & WS_THICKFRAME) == 0);  // precondition
        EXPECT(logged("window.fullscreen_proto=off reason=enter_failed why=start mode=tearing "
                      "style_restored=0 rect_restored=1"));
        EXPECT(!logged("style_restored=1"));
        DestroyWindow(q);
    }
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testModes();
    testTearingFollowsWindow();
    testCovers();
    testRefitGate();

    const BOOL dpi = SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::printf("per-monitor DPI aware v2=%s\n", dpi ? "yes" : "no");
    WNDCLASSW wc{};
    wc.lpfnWndProc = testProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    EXPECT(RegisterClassW(&wc) != 0);
    testOff();
    testWindowRules();
    testEnterFailures();
    testMoveResize();
    testPutBackReadBack();

    std::printf("%s: %d checks, %d failed\n", gFailures ? "FAIL" : "PASS", gChecks, gFailures);
    return gFailures ? 1 : 0;
}
