#include "input_win.hpp"

#include "desktop_gate_win.hpp"
#include "input_kind_win.hpp"

#include <windows.h>

#include <algorithm>

namespace jlh {

static_assert(vk::Back == VK_BACK && vk::Tab == VK_TAB && vk::Return == VK_RETURN && vk::Capital == VK_CAPITAL &&
                  vk::Escape == VK_ESCAPE && vk::Space == VK_SPACE && vk::Prior == VK_PRIOR && vk::Next == VK_NEXT &&
                  vk::End == VK_END && vk::Home == VK_HOME && vk::Left == VK_LEFT && vk::Up == VK_UP &&
                  vk::Right == VK_RIGHT && vk::Down == VK_DOWN && vk::Insert == VK_INSERT && vk::Delete == VK_DELETE,
              "host_protocol.hpp VK constants");
static_assert(vk::LWin == VK_LWIN && vk::RWin == VK_RWIN && vk::Numpad0 == VK_NUMPAD0 && vk::Numpad9 == VK_NUMPAD9 &&
                  vk::Multiply == VK_MULTIPLY && vk::Add == VK_ADD && vk::Subtract == VK_SUBTRACT &&
                  vk::Decimal == VK_DECIMAL && vk::Divide == VK_DIVIDE && vk::F1 == VK_F1 && vk::F12 == VK_F12 &&
                  vk::LShift == VK_LSHIFT && vk::RShift == VK_RSHIFT && vk::LControl == VK_LCONTROL && vk::RControl == VK_RCONTROL &&
                  vk::LMenu == VK_LMENU && vk::RMenu == VK_RMENU,
              "host_protocol.hpp VK constants");
static_assert(vk::Oem1 == VK_OEM_1 && vk::OemPlus == VK_OEM_PLUS && vk::OemComma == VK_OEM_COMMA &&
                  vk::OemMinus == VK_OEM_MINUS && vk::OemPeriod == VK_OEM_PERIOD && vk::Oem2 == VK_OEM_2 &&
                  vk::Oem3 == VK_OEM_3 && vk::Oem4 == VK_OEM_4 && vk::Oem5 == VK_OEM_5 && vk::Oem6 == VK_OEM_6 &&
                  vk::Oem7 == VK_OEM_7,
              "host_protocol.hpp VK constants");
static_assert(keyflag::Extended == KEYEVENTF_EXTENDEDKEY && keyflag::KeyUp == KEYEVENTF_KEYUP &&
                  keyflag::ScanCode == KEYEVENTF_SCANCODE,
              "host_protocol.hpp KEYEVENTF constants");

namespace {

// `prepare(in, n)` runs right before SendInput, on the thread that sends it:
// in follow mode, after that thread moved onto the input desktop, so what
// it reads (the foreground window, its keyboard layout) is that desktop's.
template <class Prepare>
bool sendInputs(INPUT* in, UINT n, std::atomic<unsigned long>& lastError, Prepare&& prepare) {
    // H7a, review of #102 (item 4): nothing goes to a secure desktop (the
    // UAC prompt, the lock or sign-in screen) while the agent's gate is on;
    // the event counts as one Windows did not take. Review of #102 r2: asked
    // right before each SendInput, and it fails closed (lock event, lock
    // watch not registered or ended, an answer older than the last event,
    // the user's desktop back for less than kDesktopSettleMs). Review of
    // #102 r4: the check and the SendInput are one step under the gate's
    // lock (desktopgate::inject), so a lock event that comes after the
    // check waits until the events went in, and every SendInput after it
    // finds the gate closed. The agent installs no hook of its own, so
    // SendInput does not come back to this process while the lock is held.
    // PR #106 hand test: in follow mode the gate logs a press (a mouse
    // button down, a key down) that went to a secure desktop; it is told
    // which of the two, never the button or the key. The kind is read here,
    // before prepare: a key comes in with its VK and up flag already set
    // (input_kind_win.hpp, keyInput).
    const service::SentInput kind = sentInputKind(in, n);
    bool sent = false;
    DWORD err = 0;
    if (desktopgate::inject(
            [&] {
                sent = true;
                prepare(in, n);
                if (SendInput(n, in, sizeof(INPUT)) == n) return true;
                err = GetLastError();
                return false;
            },
            kind))
        return true;
    lastError = sent ? err : ERROR_ACCESS_DENIED;
    return false;
}

bool sendInputs(INPUT* in, UINT n, std::atomic<unsigned long>& lastError) {
    return sendInputs(in, n, lastError, [](INPUT*, UINT) {});
}

// The keyboard layout of the window that gets the keys: the foreground
// window's thread on the calling thread's desktop (the input desktop when
// it runs in prepare), else this thread's own.
HKL keyTargetLayout() {
    const HWND fg = GetForegroundWindow();
    const DWORD tid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const HKL h = tid ? GetKeyboardLayout(tid) : nullptr;
    return h ? h : GetKeyboardLayout(0);
}

uint64_t hklValue(HKL h) { return uint64_t(reinterpret_cast<uintptr_t>(h)); }

INPUT mouseInput(DWORD flags, LONG dx = 0, LONG dy = 0, DWORD data = 0) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    in.mi.mouseData = data;
    in.mi.dwFlags = flags;
    return in;
}

}  // namespace

void InputInjector::setDesktop(const DesktopRect& r) {
    if (r.width <= 0 || r.height <= 0) return;
    std::lock_guard<std::mutex> g(m_);
    desktop_ = r;
    haveDesktop_ = true;
}

DesktopRect InputInjector::desktopLocked() const {
    if (haveDesktop_) return desktop_;
    return DesktopRect{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
}

bool InputInjector::apply(const InputEvent& e, HeldInput::Owner owner, HeldInput& held) {
    switch (e.kind) {
    case InputEvent::Kind::Key: return key(e.semantic, e.down, owner, held);
    case InputEvent::Kind::Button: return button(e.button, e.down, owner, held);
    case InputEvent::Kind::MoveNorm:
    case InputEvent::Kind::PointerSync: return moveNormalized(e.x, e.y);
    case InputEvent::Kind::MoveAbsPixels: {
        DesktopRect r;
        {
            std::lock_guard<std::mutex> g(m_);
            r = desktopLocked();
        }
        return movePixel(r.left + std::min(e.x, std::max(0, r.width - 1)),
                         r.top + std::min(e.y, std::max(0, r.height - 1)));
    }
    case InputEvent::Kind::MoveRel: return moveRelative(e.x, e.y);
    case InputEvent::Kind::Scroll: return scroll(e.x, e.y);
    case InputEvent::Kind::TaskManager: return taskManager(held);
    }
    return false;
}

bool InputInjector::moveNormalized(int nx, int ny) {
    DesktopRect r;
    {
        std::lock_guard<std::mutex> g(m_);
        r = desktopLocked();
    }
    int px = 0, py = 0;
    normToDesktop(nx, ny, r, px, py);
    return movePixel(px, py);
}

bool InputInjector::movePixel(int x, int y) {
    const int vl = GetSystemMetrics(SM_XVIRTUALSCREEN), vt = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    INPUT in = mouseInput(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, toAbsolute(x, vl, vw),
                          toAbsolute(y, vt, vh));
    if (!sendInputs(&in, 1, lastError_)) { ++failed_; return false; }
    ++injected_;
    return true;
}

bool InputInjector::moveRelative(int dx, int dy) {
    INPUT in = mouseInput(MOUSEEVENTF_MOVE, dx, dy);
    if (!sendInputs(&in, 1, lastError_)) { ++failed_; return false; }
    ++injected_;
    return true;
}

bool InputInjector::scroll(int dx, int dy) {
    // The viewer sends WM_MOUSEWHEEL / WM_MOUSEHWHEEL deltas (120 a notch at
    // its default --scroll-scale 1), same signs as Windows: through as is.
    INPUT in[2];
    UINT n = 0;
    if (dy) in[n++] = mouseInput(MOUSEEVENTF_WHEEL, 0, 0, DWORD(dy));
    if (dx) in[n++] = mouseInput(MOUSEEVENTF_HWHEEL, 0, 0, DWORD(dx));
    if (!n) { ++ignored_; return false; }
    if (!sendInputs(in, n, lastError_)) { ++failed_; return false; }
    ++injected_;
    return true;
}

bool InputInjector::sendButton(uint8_t b, bool down) {
    static const DWORD kDown[3] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN};
    static const DWORD kUp[3] = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP};
    INPUT in = mouseInput(down ? kDown[b] : kUp[b]);
    return sendInputs(&in, 1, lastError_);
}

// An up frame, by HeldInput's rule (Pepper's reviews of 8f8a33b, item 2,
// of f97ad11, item 1, of 04622f0 and of c397898, item 1): it ends the
// sender's own claim only, and goes to Windows only when no other
// connection still holds it.
bool InputInjector::countUp(HeldInput::Up r) {
    switch (r) {
    case HeldInput::Up::Sent: ++injected_; return true;
    case HeldInput::Up::Held: ++upsHeld_; return true;
    case HeldInput::Up::Failed: break;
    }
    ++failed_;
    return false;
}

bool InputInjector::button(uint8_t b, bool down, HeldInput::Owner owner, HeldInput& held) {
    if (b > 2) { ++ignored_; return false; }
    if (!down) return countUp(held.releaseButton(b, owner, [this](uint8_t x) { return sendButton(x, false); }));
    if (!sendButton(b, true)) {
        ++failed_;
        return false;
    }
    held.pressButton(b, owner);
    ++injected_;
    return true;
}

// The VK as sent, with the scan code of the layout the receiving window has
// (host_protocol.hpp, keyInject). This thread's own layout is not that one
// on a secure desktop: the agent runs as SYSTEM, the sign-in screen has the
// layout of whoever signs in.
// The key trace (key_trace.hpp), when an administrator armed it, gets the
// key as it went out, and the Shift keys' state on the input desktop right
// before it.
bool InputInjector::sendKeyVk(uint16_t v, bool down) {
    armKeyTrace(GetTickCount64());
    const uint64_t now = GetTickCount64();  // after the arm: a trace armed just now takes this key
    const bool traced = traceLog_ && trace_.live(now);
    INPUT in = keyInput(v, down);
    KeyTrace::Event t;
    t.vk = v;
    t.down = down;
    t.flags = in.ki.dwFlags;
    const bool ok = sendInputs(&in, 1, lastError_, [this, v, down, traced, &t](INPUT* p, UINT) {
        const HKL target = keyTargetLayout();
        noteKeyLayout(target);
        const KeyInject k = keyInject(v, down, uint16_t(MapVirtualKeyExW(v, MAPVK_VK_TO_VSC, target)));
        p->ki.wVk = k.vk;
        p->ki.wScan = k.scan;
        p->ki.dwFlags = k.flags;
        if (!traced) return;
        t.scan = k.scan;
        t.flags = k.flags;
        t.hkl = hklValue(target);
        t.lshift = (GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0;
        t.rshift = (GetAsyncKeyState(VK_RSHIFT) & 0x8000) != 0;
    });
    if (traced) {
        t.sent = ok;
        const uint64_t at = GetTickCount64();
        const std::string line = trace_.record(t, at);
        if (!line.empty()) traceLog_(line);
        const std::string off = trace_.expire(at);
        if (!off.empty()) traceLog_(off);
    }
    return ok;
}

void InputInjector::setKeyTrace(std::function<bool()> takeArm, std::function<void(const std::string&)> log) {
    takeTraceArm_ = std::move(takeArm);
    traceLog_ = std::move(log);
}

// At most once a second, from whichever thread comes first (a key going
// out, the stats line); takeArm removes the arm, so only one of them gets it.
// The trace starts at a clock read taken after takeArm (a registry read and
// delete), not at the read that let this thread ask.
void InputInjector::armKeyTrace(uint64_t nowMs) {
    if (!takeTraceArm_ || !traceLog_) return;
    if (!KeyTrace::askDue(traceAskedMs_, nowMs)) return;
    if (takeTraceArm_()) traceLog_(trace_.arm(GetTickCount64()));
}

const char* InputInjector::pollKeyTrace() {
    armKeyTrace(GetTickCount64());
    const uint64_t now = GetTickCount64();  // after the arm, so a trace armed here is not ended at once
    if (traceLog_) {
        const std::string off = trace_.expire(now);
        if (!off.empty()) traceLog_(off);
    }
    return trace_.state(now);
}

// Only layouts go in the log (the stats line), never a key: the layout the
// keys went to, this thread's, and how many of the keys this host presses
// have another scan code in the one than in the other (worked out over the
// whole set when either layout changes, not over what was typed; 0 with
// no look when the two are the same layout).
void InputInjector::noteKeyLayout(void* layout) {
    const HKL target = static_cast<HKL>(layout);
    const HKL agent = GetKeyboardLayout(0);
    if (keyHkl_.load() == hklValue(target) && agentHkl_.load() == hklValue(agent)) return;
    uint32_t differs = 0;
    for (uint32_t s = 1; target != agent && s < 256; ++s) {
        const uint16_t v = semanticToVk(uint16_t(s));
        if (!v) continue;
        if (MapVirtualKeyW(v, MAPVK_VK_TO_VSC) != MapVirtualKeyExW(v, MAPVK_VK_TO_VSC, target)) ++differs;
    }
    layoutDiffers_.store(differs);
    agentHkl_.store(hklValue(agent));
    keyHkl_.store(hklValue(target));
}

bool InputInjector::key(uint16_t semantic, bool down, HeldInput::Owner owner, HeldInput& held) {
    const uint16_t v = semanticToVk(semantic);
    if (!v) { ++ignored_; return false; }
    // Caps Lock comes as a tap (down, up); it toggles, nothing stays held.
    if (!down) {
        const HeldInput::Up r = held.releaseKey(v, owner, [this](uint16_t x) { return sendKeyVk(x, false); });
        if (r == HeldInput::Up::Sent) ++keysIn_;
        else if (r == HeldInput::Up::Failed) ++keysFailed_;
        return countUp(r);
    }
    if (!sendKeyVk(v, true)) {
        ++failed_;
        ++keysFailed_;
        return false;
    }
    held.pressKey(v, owner);
    ++injected_;
    ++keysIn_;
    return true;
}

bool InputInjector::taskManager(HeldInput& held) {
    // The chord and its rules: host_protocol.hpp, taskManagerChord.
    if (!taskManagerChord(held, [this](uint16_t v, bool down) { return sendKeyVk(v, down); })) {
        ++failed_;
        return false;
    }
    ++injected_;
    return true;
}

bool InputInjector::upKey(uint16_t vk) { return sendKeyVk(vk, false); }

bool InputInjector::upButton(uint8_t b) { return b < 3 && sendButton(b, false); }

CursorShape currentCursorShape() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return CursorShape::Arrow;
    // System cursors are shared handles: the one in CURSORINFO is the one
    // LoadCursor hands out, in any process.
    static const struct {
        LPCWSTR id;
        CursorShape shape;
    } kMap[] = {
        {IDC_IBEAM, CursorShape::IBeam},          {IDC_HAND, CursorShape::PointingHand},
        {IDC_SIZEWE, CursorShape::ResizeLeftRight}, {IDC_SIZENS, CursorShape::ResizeUpDown},
        {IDC_SIZENWSE, CursorShape::ResizeNwse},  {IDC_SIZENESW, CursorShape::ResizeNesw},
        {IDC_CROSS, CursorShape::Crosshair},      {IDC_NO, CursorShape::NotAllowed},
        {IDC_WAIT, CursorShape::Wait},            {IDC_APPSTARTING, CursorShape::AppStarting},
        {IDC_SIZEALL, CursorShape::Move},
    };
    for (const auto& m : kMap)
        if (ci.hCursor == LoadCursorW(nullptr, m.id)) return m.shape;
    return CursorShape::Arrow;
}

}  // namespace jlh
