// Down/up parity for remote mouse buttons: every down the viewer sends gets
// exactly one up, whatever order the window messages arrive in. And the
// picture gate (picture_fit.hpp pointerGate, #115 review r2): a new down or
// wheel notch with no picture under it is not sent, an up always is.
#include "mouse_buttons.hpp"
#include "picture_fit.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int gPass = 0;
int gFail = 0;

void expect(bool cond, const std::string& what) {
    if (cond) { ++gPass; std::printf("PASS %s\n", what.c_str()); }
    else { ++gFail; std::printf("FAIL %s\n", what.c_str()); }
}

struct Wire {
    std::vector<int> downs = std::vector<int>(RemoteButtons::kCount, 0);
    std::vector<int> ups = std::vector<int>(RemoteButtons::kCount, 0);
    bool balanced() const {
        for (size_t b = 0; b < downs.size(); ++b) if (downs[b] != ups[b]) return false;
        return true;
    }
};

// What the viewer's window procedure does, minus Win32.
struct Viewer {
    RemoteButtons buttons;
    Wire wire;
    void buttonDown(uint8_t b) { ++wire.downs[b]; buttons.down(b); }
    void buttonUp(uint8_t b) { if (buttons.up(b)) ++wire.ups[b]; }
    uint8_t lostCapture() { return buttons.releaseAll([&](uint8_t b) { ++wire.ups[b]; }); }
    uint8_t focusKill() { return lostCapture(); }
};

// The viewer's button and wheel handlers with the picture gate, minus Win32
// (viewer.cpp: WM_*BUTTONDOWN, WM_*BUTTONUP, WM_MOUSE(H)WHEEL), through the
// real jl::pointerGate and RemoteButtons. `lastSent` stands for
// ControlChannel::lastPointer(); `wire` is what reaches the host, in order.
// A position the control channel puts in front of a button or a scroll is
// the last one sent (control_reconnect_test covers that part).
// A 1000x600 window shows a 1920x1080 picture in rows 19..580: black bars
// above and below.
struct GatedViewer {
    int clientW = 1000, clientH = 600;
    uint32_t picW = 1920, picH = 1080;
    uint64_t lastSent = 0;
    RemoteButtons buttons;
    std::vector<std::string> wire;
    int drops = 0;

    static std::string at(uint64_t p) {
        return std::to_string((p >> 16) & 0xffff) + "," + std::to_string(p & 0xffff);
    }
    void send(uint16_t qx, uint16_t qy) {  // sendPicturePointer
        lastSent = (uint64_t(1) << 32) | (uint64_t(qx) << 16) | qy;
        wire.push_back("move " + at(lastSent));
    }
    void move(int x, int y) {  // WM_MOUSEMOVE, and before an up: sendAbsolutePointer
        uint16_t qx = 0, qy = 0;
        if (jl::pointerToPicture(clientW, clientH, picW, picH, x, y, qx, qy)) send(qx, qy);
    }
    jl::PointerGate gate(int x, int y, uint16_t& qx, uint16_t& qy) const {
        return jl::pointerGate(clientW, clientH, picW, picH, x, y, lastSent, qx, qy);
    }
    bool down(uint8_t b, int x, int y) {
        uint16_t qx = 0, qy = 0;
        if (gate(x, y, qx, qy) == jl::PointerGate::Drop) { ++drops; return false; }
        send(qx, qy);
        wire.push_back("down " + std::to_string(b) + " at " + at(lastSent));
        buttons.down(b);
        return true;
    }
    void up(uint8_t b, int x, int y) {  // no gate: a down that was sent gets its up
        if (!buttons.up(b)) return;
        move(x, y);
        wire.push_back("up " + std::to_string(b) + " at " + at(lastSent));
    }
    void wheel(int x, int y) {
        uint16_t qx = 0, qy = 0;
        const jl::PointerGate g = gate(x, y, qx, qy);
        if (g == jl::PointerGate::Drop) { ++drops; return; }
        if (g == jl::PointerGate::Move) send(qx, qy);
        wire.push_back("scroll at " + at(lastSent));
    }
    std::string joined() const {
        std::string out;
        for (const auto& w : wire) out += (out.empty() ? "" : " | ") + w;
        return out;
    }
};

void pictureGateTests() {
    using jl::PointerGate;
    uint16_t qx = 0, qy = 0;
    // Where the picture is: rows 19..580 of the 1000x600 window.
    const jl::FitRect r = jl::fitPicture(1000, 600, 1920, 1080);
    expect(r.x == 0 && r.y == 19 && r.w == 1000 && r.h == 562, "gate: 1920x1080 in 1000x600 sits in rows 19..580");
    expect(jl::pointerGate(1000, 600, 1920, 1080, 500, 5, 0, qx, qy) == PointerGate::Drop, "gate: top black bar drops");
    expect(jl::pointerGate(1000, 600, 1920, 1080, 500, 590, 0, qx, qy) == PointerGate::Drop,
           "gate: bottom black bar drops");
    expect(jl::pointerGate(1000, 600, 1920, 1080, 500, 18, 0, qx, qy) == PointerGate::Drop &&
               jl::pointerGate(1000, 600, 1920, 1080, 500, 19, 0, qx, qy) == PointerGate::Move && qy == 0,
           "gate: the first picture row is in, the row above it out");
    expect(jl::pointerGate(1000, 600, 0, 0, 500, 300, 0, qx, qy) == PointerGate::Drop,
           "gate: picture size not known yet drops");
    expect(jl::pointerGate(1000, 600, 1920, 1080, -3, 300, 0, qx, qy) == PointerGate::Drop,
           "gate: a point outside the window (wheel over another window) drops");
    expect(jl::pointerGate(1000, 600, 1920, 1080, 500, 300, 0, qx, qy) == PointerGate::Move,
           "gate: on the picture with nothing sent yet: move first");
    const uint64_t here = (uint64_t(1) << 32) | (uint64_t(qx) << 16) | qy;
    expect(jl::pointerGate(1000, 600, 1920, 1080, 500, 300, here, qx, qy) == PointerGate::Send,
           "gate: on the picture where the last move went: send as it is");
    expect(jl::pointerGate(1000, 600, 1920, 1080, 600, 300, here, qx, qy) == PointerGate::Move,
           "gate: on the picture somewhere else: move first");
    expect(std::string(jl::pointerGateName(PointerGate::Drop)) == "drop" &&
               std::string(jl::pointerGateName(PointerGate::Move)) == "move" &&
               std::string(jl::pointerGateName(PointerGate::Send)) == "send",
           "gate: names");

    {
        GatedViewer v;
        v.move(500, 300);
        const size_t before = v.wire.size();
        expect(!v.down(0, 500, 5) && v.drops == 1 && v.wire.size() == before && !v.buttons.anyHeld(),
               "black bar: a left press there is not sent and nothing is held");
        v.up(0, 500, 5);
        expect(v.wire.size() == before, "black bar: its up sends nothing either");
        expect(!v.down(1, 500, 595) && !v.down(2, 500, 595) && v.wire.size() == before,
               "black bar: right and middle presses there are not sent");
    }
    {
        GatedViewer v;
        v.move(500, 300);
        const std::string p = GatedViewer::at(v.lastSent);
        v.down(0, 500, 300);
        v.move(500, 590);  // dragged onto the bottom bar: no move goes out
        v.up(0, 500, 590);
        expect(v.joined() == "move " + p + " | move " + p + " | down 0 at " + p + " | up 0 at " + p,
               "black bar: a left button held from the picture is released over the bar, at the last position on "
               "the picture (" + v.joined() + ")");
        expect(v.buttons.anyHeld() == false && v.drops == 0, "black bar: nothing stays held");
    }
    {
        GatedViewer v;
        v.down(0, 500, 300);
        const size_t before = v.wire.size();
        expect(!v.down(1, 500, 5) && v.wire.size() == before && v.buttons.held(0) && !v.buttons.held(1),
               "black bar: a right press there while left is held is not sent; left stays held");
        v.up(1, 500, 5);
        v.up(0, 500, 5);
        expect(v.wire.size() == before + 1 && v.wire.back().rfind("up 0 at ", 0) == 0 && !v.buttons.anyHeld(),
               "black bar: the left release goes (" + v.wire.back() + "), the right one with no down does not");
    }
    {
        GatedViewer v;
        v.picW = v.picH = 0;
        expect(!v.down(0, 500, 300) && v.wire.empty(), "no picture size yet: a press is not sent");
        v.wheel(500, 300);
        expect(v.wire.empty() && v.drops == 2, "no picture size yet: a wheel notch is not sent");
    }
    {
        GatedViewer v;
        v.move(500, 300);
        const std::string p = GatedViewer::at(v.lastSent);
        v.wheel(500, 300);
        v.wheel(500, 300);
        expect(v.joined() == "move " + p + " | scroll at " + p + " | scroll at " + p,
               "wheel: two notches where the pointer is send no extra move (" + v.joined() + ")");
        v.move(700, 400);  // a move between two notches
        const std::string q = GatedViewer::at(v.lastSent);
        v.wheel(700, 400);
        expect(v.wire.back() == "scroll at " + q && q != p, "wheel: a notch after a move between notches goes at the new spot");
        v.wheel(300, 200);  // the wheel's own point, no WM_MOUSEMOVE for it yet
        const std::string r2 = GatedViewer::at(v.lastSent);
        expect(r2 != q && v.wire[v.wire.size() - 2] == "move " + r2 && v.wire.back() == "scroll at " + r2,
               "wheel: a notch somewhere the last move did not go: the move there goes first");
        const size_t before = v.wire.size();
        v.wheel(500, 5);
        v.wheel(500, 595);
        expect(v.wire.size() == before && v.drops == 2, "wheel: notches over the black bars are not sent");
    }
}

}  // namespace

int main() {
    pictureGateTests();
    {
        Viewer v;
        v.buttonDown(0); v.buttonUp(0);
        expect(v.wire.balanced() && v.wire.ups[0] == 1, "plain left click: one down, one up");
    }
    {
        Viewer v;
        v.buttonDown(0);
        uint8_t mask = v.focusKill();
        expect(mask == 0x1 && v.wire.balanced(), "focus kill while left held sends the left up");
        v.buttonUp(0);  // the late WM_LBUTTONUP, if it still arrives
        expect(v.wire.ups[0] == 1, "late WM_LBUTTONUP after focus kill sends no second up");
    }
    {
        Viewer v;
        v.buttonDown(0);
        expect(v.lostCapture() == 0x1 && v.wire.balanced(), "capture taken while left held sends the left up");
    }
    {
        Viewer v;
        v.buttonDown(0); v.buttonDown(1); v.buttonDown(2);
        expect(v.focusKill() == 0x7 && v.wire.balanced(), "focus kill releases left, right and middle");
        expect(!v.buttons.anyHeld(), "nothing held after focus kill");
    }
    {
        Viewer v;
        v.buttonUp(1);
        expect(v.wire.ups[1] == 0, "up with no down sent sends nothing");
        expect(v.focusKill() == 0, "focus kill with nothing held sends nothing");
    }
    {
        Viewer v;
        v.buttonDown(0); v.buttonDown(1); v.buttonUp(1);
        expect(v.buttons.held(0) && !v.buttons.held(1), "right released while left held: left stays held");
        v.buttonUp(0);
        expect(v.wire.balanced(), "overlapping left and right clicks balance");
    }
    {
        Viewer v;
        v.buttonDown(0); v.buttonUp(0);     // double click: down, up,
        v.buttonDown(0); v.buttonUp(0);     // WM_LBUTTONDBLCLK, up
        expect(v.wire.downs[0] == 2 && v.wire.balanced(), "double click balances");
    }
    {
        // Mixed random-ish sequence: every interleaving ends balanced after a
        // final focus kill.
        Viewer v;
        const int ops[] = {0, 10, 1, 21, 11, 2, 99, 12, 0, 10, 0, 98, 10, 1, 2, 11, 99, 12};
        for (int op : ops) {
            if (op < 10) v.buttonDown(static_cast<uint8_t>(op));
            else if (op < 20) v.buttonUp(static_cast<uint8_t>(op - 10));
            else if (op == 98) v.lostCapture();
            else if (op == 99) v.focusKill();
            else v.buttonUp(static_cast<uint8_t>(op - 20));
        }
        v.focusKill();
        expect(v.wire.balanced(), "mixed sequence balanced after focus kill");
    }
    {
        // A second down while held (the first up was lost upstream): the host
        // keeps one boolean per button, so one up clears it.
        RemoteButtons b;
        b.down(0); b.down(0);
        expect(b.up(0) && !b.anyHeld() && !b.up(0), "repeated down is cleared by one up");
    }
    {
        RemoteButtons b;
        b.down(7);
        expect(!b.anyHeld() && !b.up(7), "out-of-range button is ignored");
    }
    std::printf("MouseButtonsTest %d PASS / %d FAIL\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
