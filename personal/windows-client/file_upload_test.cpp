// Tests for file_upload.hpp (F2 Windows->Mac paste): the Cmd+V hold in both
// keyboard presets, the 3 s paste window, the pacer, chip and confirm text,
// and the disconnect confirm keys. H5: the Ctrl+V hold for a Windows host
// (keys go through as they are) and its texts.
#include "file_upload.hpp"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

using namespace jl::fileup;
using jl::keymap::KeyEvent;
using jl::keymap::kAlt;
using jl::keymap::kCtrl;
using jl::keymap::kWin;
using jl::keymap::kShift;

namespace {

int gPass = 0;
int gFail = 0;

void expect(bool cond, const std::string& what) {
    if (cond) { ++gPass; std::printf("PASS %s\n", what.c_str()); }
    else { ++gFail; std::printf("FAIL %s\n", what.c_str()); }
}

std::string show(const std::vector<KeyEvent>& ev) {
    std::string s;
    for (const auto& e : ev) {
        if (!s.empty()) s += ' ';
        s += (e.down ? "+" : "-") + std::to_string(e.semantic);
    }
    return s.empty() ? "(none)" : s;
}

void expectEvents(const std::vector<KeyEvent>& got, const std::vector<KeyEvent>& want, const std::string& what) {
    const bool ok = got == want;
    expect(ok, what + (ok ? "" : "  got [" + show(got) + "] want [" + show(want) + "]"));
}

KeyEvent D(uint16_t s) { return {true, s}; }
KeyEvent U(uint16_t s) { return {false, s}; }
constexpr uint16_t V = 'V';

void macPresetChord() {
    PasteGate g;
    int asked = 0;
    auto yes = [&] { ++asked; return true; };
    // Physical Ctrl down goes out as Control.
    auto r = g.filter({D(kCtrl)}, 0, yes);
    expectEvents(r.events, {D(kCtrl)}, "mac: Ctrl down passes");
    expect(!r.startUpload && asked == 0, "mac: eligibility not asked for a modifier");
    // Keymap turns Ctrl+V into one output: release Control, Command chord.
    r = g.filter({U(kCtrl), D(kWin), D(V), U(V), U(kWin)}, 10, yes);
    expectEvents(r.events, {U(kCtrl), D(kWin), U(kWin)}, "mac: Ctrl+V chord held (V down and up swallowed)");
    expect(r.startUpload && asked == 1 && g.holding(), "mac: Ctrl+V starts the upload");
    // Translator re-sends Control after the physical V up.
    r = g.filter({D(kCtrl)}, 20, yes);
    expectEvents(r.events, {D(kCtrl)}, "mac: Control re-sent passes");
    // A second Ctrl+V while uploading is swallowed, eligibility not asked.
    r = g.filter({U(kCtrl), D(kWin), D(V), U(V), U(kWin)}, 30, yes);
    expectEvents(r.events, {U(kCtrl), D(kWin), U(kWin)}, "mac: second Ctrl+V while held is swallowed");
    expect(!r.startUpload && asked == 1, "mac: no second upload");
    r = g.filter({D(kCtrl)}, 35, yes);
    // Upload done in time: plain Cmd+V with Control lifted around it.
    const auto f = g.finish(true, 1200);
    expect(f.outcome == PasteGate::Outcome::Paste, "mac: finished within 3 s pastes");
    expectEvents(f.events, {U(kCtrl), D(kWin), D(V), U(V), U(kWin), D(kCtrl)}, "mac: paste chord lifts and restores Control");
    expect(!g.holding(), "mac: hold cleared");
}

void windowsPreset() {
    PasteGate g;
    auto yes = [] { return true; };
    auto r = g.filter({D(kWin)}, 0, yes);   // Ctrl = Command in this preset
    expectEvents(r.events, {D(kWin)}, "win: Command down passes");
    r = g.filter({D(V)}, 5, yes);
    expectEvents(r.events, {}, "win: V down held");
    expect(r.startUpload, "win: upload starts");
    r = g.filter({D(V)}, 30, yes);
    expectEvents(r.events, {}, "win: auto-repeat V swallowed");
    r = g.filter({U(V)}, 40, yes);
    expectEvents(r.events, {}, "win: V up swallowed");
    // Other keys still pass while held.
    r = g.filter({D(kShift), U(kShift)}, 50, yes);
    expectEvents(r.events, {D(kShift), U(kShift)}, "win: other keys pass while held");
    const auto f = g.finish(true, 2900);
    expect(f.outcome == PasteGate::Outcome::Paste, "win: 2.9 s still pastes");
    expectEvents(f.events, {D(V), U(V)}, "win: Command still held, only V is sent");
    r = g.filter({U(kWin)}, 3000, yes);
    expectEvents(r.events, {U(kWin)}, "win: Command up passes");
}

void notEligible() {
    PasteGate g;
    auto no = [] { return false; };
    auto r = g.filter({D(kWin), D(V), U(V), U(kWin)}, 0, no);
    expectEvents(r.events, {D(kWin), D(V), U(V), U(kWin)}, "not eligible (no files / old host): Cmd+V passes through");
    expect(!r.startUpload && !g.holding(), "not eligible: no upload");
    // V without Command never asks.
    int asked = 0;
    r = g.filter({D(V), U(V)}, 0, [&] { ++asked; return true; });
    expectEvents(r.events, {D(V), U(V)}, "plain V passes");
    expect(asked == 0, "plain V never asks eligibility");
    expect(g.finish(true, 0).outcome == PasteGate::Outcome::None, "finish without hold does nothing");
}

// A transfer is running (Send to / drop / paste upload, or a Mac->Windows
// pull): a Cmd+V with new copied files is eaten, never passed to the Mac
// (where it would paste a stale pasteboard) and never a second upload.
void busy() {
    auto yes = [] { return true; };
    auto no = [] { return false; };
    for (const char* kind : {"upload busy", "pull busy"}) {
        const std::string k = kind;
        PasteGate g;
        int busyAsked = 0;
        auto running = [&] { ++busyAsked; return true; };
        auto r = g.filter({D(kWin), D(V)}, 0, yes, running);
        expectEvents(r.events, {D(kWin)}, k + ": V down eaten");
        expect(r.refusedBusy && !r.startUpload && !g.holding() && busyAsked == 1,
               k + ": refused, no upload, no hold");
        r = g.filter({D(V)}, 30, yes, running);
        expectEvents(r.events, {}, k + ": auto-repeat V eaten");
        expect(!r.refusedBusy && busyAsked == 1, k + ": repeat refuses once only");
        r = g.filter({U(V), U(kWin)}, 40, yes, running);
        expectEvents(r.events, {U(kWin)}, k + ": V up eaten, Command up passes");
        expect(g.finish(true, 50).outcome == PasteGate::Outcome::None, k + ": nothing to finish");
        // The transfer ended: the same clipboard pastes normally.
        r = g.filter({D(kWin), D(V), U(V), U(kWin)}, 100, yes, no);
        expectEvents(r.events, {D(kWin), U(kWin)}, k + ": after it ends, Cmd+V is held for upload");
        expect(r.startUpload && !r.refusedBusy && g.holding(), k + ": after it ends, upload starts");
    }
    {
        PasteGate g;
        int busyAsked = 0;
        auto r = g.filter({D(kWin), D(V), U(V), U(kWin)}, 0, no, [&] { ++busyAsked; return true; });
        expectEvents(r.events, {D(kWin), D(V), U(V), U(kWin)},
                     "busy, no files (text) or old host: Cmd+V passes through");
        expect(!r.refusedBusy && !r.startUpload && busyAsked == 0, "busy, no files: busy never asked, no refusal");
    }
    {
        // Hand test r2, case 1: during a Send to, Ctrl+C inside the viewer
        // goes to the Mac as Cmd+C; the Mac's text then syncs to the Windows
        // clipboard (no files). The Cmd+V that follows is a text paste and
        // passes, busy or not: Finder makes a text clipping of it.
        PasteGate g;
        int busyAsked = 0;
        const uint16_t C = 'C';
        auto r = g.filter({D(kWin), D(C), U(C), D(V), U(V), U(kWin)}, 0, no, [&] { ++busyAsked; return true; });
        expectEvents(r.events, {D(kWin), D(C), U(C), D(V), U(V), U(kWin)},
                     "busy, Mac copy then Cmd+V: both go to the Mac unchanged");
        expect(!r.refusedBusy && busyAsked == 0, "busy, Mac text on the clipboard: not refused");
    }
    {
        PasteGate g;
        auto r = g.filter({D(kWin), D(V), U(V), U(kWin)}, 0, yes, no);
        expectEvents(r.events, {D(kWin), U(kWin)}, "not busy: Cmd+V held as before");
        expect(r.startUpload && !r.refusedBusy, "not busy: upload starts as before");
    }
    {
        PasteGate g;
        g.filter({D(kWin), D(V)}, 0, yes, yes);
        g.modifiersReleased();  // focus left before V up
        auto r = g.filter({D(kWin), D(V), U(V), U(kWin)}, 500, yes, no);
        expect(r.startUpload, "refusal does not stick after focus loss");
    }
    expect(pasteBusy() == "A transfer is running. Wait or cancel it in Files, then press Cmd+V again.",
           "text: busy notice");
}

// Large file pasted, then text copied on Windows and pasted while the upload
// still runs: the text Cmd+V goes to the Mac, the held file paste is given up.
void textWhileHeld() {
    auto yes = [] { return true; };
    auto no = [] { return false; };
    {
        PasteGate g;
        bool clipText = false;
        int askedPass = 0;
        auto pass = [&] { ++askedPass; return clipText; };
        auto r = g.filter({U(kCtrl), D(kWin), D(V)}, 0, yes, no, pass);
        expect(r.startUpload && g.holding(), "text-held: file Ctrl+V starts the upload");
        r = g.filter({D(V), D(V)}, 30, yes, no, pass);  // auto-repeat of the held press
        expectEvents(r.events, {}, "text-held: repeats of the held press stay swallowed");
        expect(askedPass == 0, "text-held: pass not asked for repeats of the held press");
        r = g.filter({U(V), U(kWin), D(kCtrl)}, 60, yes, no, pass);
        expectEvents(r.events, {U(kWin), D(kCtrl)}, "text-held: held V up swallowed");
        // Same clipboard (files): a second Ctrl+V is still swallowed.
        r = g.filter({U(kCtrl), D(kWin), D(V), U(V), U(kWin), D(kCtrl)}, 500, yes, no, pass);
        expectEvents(r.events, {U(kCtrl), D(kWin), U(kWin), D(kCtrl)}, "text-held: same files, second press swallowed");
        // Text copied on Windows: the next Ctrl+V goes out whole.
        clipText = true;
        r = g.filter({U(kCtrl), D(kWin), D(V), D(V), U(V), U(kWin), D(kCtrl)}, 9000, yes, no, pass);
        expectEvents(r.events, {U(kCtrl), D(kWin), D(V), D(V), U(V), U(kWin), D(kCtrl)},
                     "text-held: text Ctrl+V passes (down, repeat, up)");
        expect(!r.startUpload && g.holding(), "text-held: upload keeps running, no new upload");
        // A further text paste passes too.
        r = g.filter({U(kCtrl), D(kWin), D(V), U(V), U(kWin), D(kCtrl)}, 9500, yes, no, pass);
        expectEvents(r.events, {U(kCtrl), D(kWin), D(V), U(V), U(kWin), D(kCtrl)}, "text-held: next text Ctrl+V passes");
        const auto f = g.finish(true, 9600);
        expect(f.outcome == PasteGate::Outcome::Late && f.events.empty(), "text-held: files never pasted over the text");
        expect(f.superseded, "text-held: viewer told to send the text again");
        // Next hold starts clean.
        r = g.filter({U(kCtrl), D(kWin), D(V), U(V), U(kWin)}, 20000, yes, no, pass);
        expect(r.startUpload, "text-held: next file paste holds again");
        const auto f2 = g.finish(true, 20500);
        expect(f2.outcome == PasteGate::Outcome::Paste && !f2.superseded, "text-held: clean hold pastes, not superseded");
    }
    {
        // Within 3 s too: a text paste during the hold still wins.
        PasteGate g;
        g.filter({D(kWin), D(V), U(V)}, 0, yes, no, yes);
        auto r = g.filter({D(V), U(V)}, 100, yes, no, yes);
        expectEvents(r.events, {D(V), U(V)}, "text-held: fast text Cmd+V passes");
        const auto f = g.finish(true, 200);
        expect(f.outcome == PasteGate::Outcome::Late && f.superseded, "text-held: fast upload not pasted after text");
    }
    {
        // Without Cmd held a V is just a letter: never asked, never passed by
        // the gate rule (a Mac host eats it while the paste is held).
        PasteGate g;
        int askedPass = 0;
        auto pass = [&] { ++askedPass; return true; };
        g.filter({D(kWin), D(V), U(V), U(kWin)}, 0, yes, no, pass);
        auto r = g.filter({D(V), U(V)}, 100, yes, no, pass);
        expect(askedPass == 0, "text-held: plain V not asked");
        expectEvents(r.events, {}, "text-held: plain V eaten while held (Mac host)");
    }
}

// Pepper r4 point 1: the r4 wait rule (only that press and a new paste key
// are eaten) is for a Windows host (Ctrl+V) only. A Mac host (Cmd+V) keeps
// the gate main and r3 have: while a paste is held or refused every V press
// is eaten, whatever else is down; modifiers go out as they are. Uses only
// what main's PasteGate has, so the same checks run against main and r3.
void macHostWhileHeld() {
    auto yes = [] { return true; };
    auto no = [] { return false; };
    {
        PasteGate g;
        int asked = 0, passAsked = 0;
        auto count = [&] { ++asked; return true; };
        auto pass = [&] { ++passAsked; return false; };
        auto r = g.filter({D(kWin), D(V)}, 0, count, no, pass);
        expectEvents(r.events, {D(kWin)}, "machost lock: Cmd+V held");
        expect(r.startUpload && g.holding() && asked == 1, "machost lock: upload starts");
        r = g.filter({U(kWin), D(V), D(V), U(V)}, 30, count, no, pass);
        expectEvents(r.events, {U(kWin)}, "machost lock: Cmd let go, the held press's repeats and up eaten");
        r = g.filter({D(V), D(V), U(V)}, 60, count, no, pass);
        expectEvents(r.events, {}, "machost lock: plain V during the wait eaten (down, repeat, up)");
        r = g.filter({D(kCtrl), D(V), D(V), U(V), U(kCtrl)}, 90, count, no, pass);
        expectEvents(r.events, {D(kCtrl), U(kCtrl)}, "machost lock: Control+V during the wait: V eaten");
        r = g.filter({D(kShift), D(V), U(V), U(kShift)}, 120, count, no, pass);
        expectEvents(r.events, {D(kShift), U(kShift)}, "machost lock: Shift+V during the wait: V eaten");
        r = g.filter({D(kAlt), D(V), U(V), U(kAlt)}, 150, count, no, pass);
        expectEvents(r.events, {D(kAlt), U(kAlt)}, "machost lock: Option+V during the wait: V eaten");
        expect(asked == 1 && passAsked == 0 && !r.startUpload, "machost lock: none of them asks or starts an upload");
        r = g.filter({D(kWin), D(V), D(V), U(V), U(kWin)}, 180, count, no, pass);
        expectEvents(r.events, {D(kWin), U(kWin)}, "machost lock: a new Cmd+V during the wait eaten (down, repeat, up)");
        expect(asked == 1 && passAsked == 1 && !r.startUpload, "machost lock: no second upload");
        r = g.filter({D(V), U(V)}, 210, count, no, pass);
        expectEvents(r.events, {}, "machost lock: then a plain V is still eaten");
        expect(g.holding(), "machost lock: hold kept");
        const auto f = g.finish(true, 500);
        expect(f.outcome == PasteGate::Outcome::Paste && !f.superseded, "machost lock: hold still pastes");
        expectEvents(f.events, {D(kWin), D(V), U(V), U(kWin)}, "machost lock: the paste is a whole Cmd+V");
        r = g.filter({D(V), U(V)}, 600, count, no, pass);
        expectEvents(r.events, {D(V), U(V)}, "machost lock: after the hold a plain V goes out");
        expect(asked == 1, "machost lock: plain V never asks for files");
    }
    {
        // Refused while a transfer runs: Cmd let go while V is down, the
        // press's repeats and up are eaten.
        PasteGate g;
        auto r = g.filter({D(kWin), D(V), U(kWin), D(V), D(V), U(V)}, 0, yes, yes);
        expectEvents(r.events, {D(kWin), U(kWin)}, "machost lock busy: refused press eaten, also after Cmd up");
        expect(r.refusedBusy && !g.holding(), "machost lock busy: refused once, no hold");
        r = g.filter({D(V), U(V)}, 50, yes, yes);
        expectEvents(r.events, {D(V), U(V)}, "machost lock busy: next plain V goes out (no hold, not refused)");
    }
    {
        // Mac keyboard preset: Ctrl+V comes as Control up, Command chord,
        // Control again; a plain V typed during the wait is eaten.
        PasteGate g;
        auto r = g.filter({D(kCtrl), U(kCtrl), D(kWin), D(V), U(V), U(kWin), D(kCtrl)}, 0, yes, no, no);
        expect(r.startUpload && g.holding(), "machost lock mac preset: Ctrl+V held");
        r = g.filter({U(kCtrl), D(V), U(V)}, 40, yes, no, no);
        expectEvents(r.events, {U(kCtrl)}, "machost lock mac preset: plain V during the wait eaten");
    }
}

void lateAndFailed() {
    auto yes = [] { return true; };
    {
        PasteGate g;
        g.filter({D(kWin), D(V), U(V), U(kWin)}, 1000, yes);
        const auto f = g.finish(true, 4001);
        expect(f.outcome == PasteGate::Outcome::Late && f.events.empty(), "late: over 3 s gives Ready, no keys");
        // Next Cmd+V asks again; the viewer answers no (same clipboard), so it passes.
        auto r = g.filter({D(kWin), D(V), U(V), U(kWin)}, 5000, [] { return false; });
        expectEvents(r.events, {D(kWin), D(V), U(V), U(kWin)}, "late: next Cmd+V goes to the Mac");
    }
    {
        PasteGate g;
        g.filter({D(kWin), D(V)}, 0, yes);
        g.abandon();
        g.modifiersReleased();
        const auto f = g.finish(true, 500);
        expect(f.outcome == PasteGate::Outcome::Late && f.events.empty(), "focus lost: never pastes, Ready instead");
        auto r = g.filter({U(V)}, 600, yes);
        expectEvents(r.events, {U(V)}, "after release a stray V up passes (harmless)");
    }
    {
        PasteGate g;
        g.filter({D(kWin), D(V), U(V), U(kWin)}, 0, yes);
        const auto f = g.finish(false, 100);
        expect(f.outcome == PasteGate::Outcome::Dropped && f.events.empty(), "failed upload: paste dropped");
    }
}

// H5: a Windows host. Keys go through as they are (keymap pass-through), so
// the paste key is Ctrl (kCtrl) + V; Win+V (clipboard history), Shift+Insert
// and Ctrl+Alt+V (AltGr) are never held.
void windowsHostCtrlV() {
    using jl::keymap::vk::Insert;
    auto yes = [] { return true; };
    auto no = [] { return false; };
    {
        PasteGate g(kCtrl);
        expect(g.pasteModifier() == kCtrl, "winhost: gate made for Ctrl+V");
        int asked = 0;
        auto count = [&] { ++asked; return true; };
        auto r = g.filter({D(kCtrl)}, 0, count);
        expectEvents(r.events, {D(kCtrl)}, "winhost: Ctrl down passes");
        expect(asked == 0, "winhost: eligibility not asked for a modifier");
        r = g.filter({D(V)}, 5, count);
        expectEvents(r.events, {}, "winhost: Ctrl+V with new files: V down held");
        expect(r.startUpload && asked == 1 && g.holding(), "winhost: Ctrl+V starts the upload");
        r = g.filter({D(V), D(V)}, 30, count);
        expectEvents(r.events, {}, "winhost: auto-repeat V swallowed");
        r = g.filter({U(V)}, 40, count);
        expectEvents(r.events, {}, "winhost: V up swallowed");
        r = g.filter({D(V), U(V)}, 60, count);
        expectEvents(r.events, {}, "winhost: second Ctrl+V while held swallowed");
        expect(asked == 1 && !r.startUpload, "winhost: no second upload");
        r = g.filter({D(kShift), U(kShift)}, 70, count);
        expectEvents(r.events, {D(kShift), U(kShift)}, "winhost: other keys pass while held");
        const auto f = g.finish(true, 2900);
        expect(f.outcome == PasteGate::Outcome::Paste, "winhost: done within 3 s pastes");
        expectEvents(f.events, {D(V), U(V)}, "winhost: Ctrl still held, only V is sent");
        r = g.filter({U(kCtrl)}, 3000, count);
        expectEvents(r.events, {U(kCtrl)}, "winhost: Ctrl up passes");
    }
    {
        // Ctrl let go before the upload ended: a whole Ctrl+V is sent.
        PasteGate g(kCtrl);
        g.filter({D(kCtrl), D(V), U(V), U(kCtrl)}, 0, yes);
        const auto f = g.finish(true, 800);
        expect(f.outcome == PasteGate::Outcome::Paste, "winhost: Ctrl released, still pastes");
        expectEvents(f.events, {D(kCtrl), D(V), U(V), U(kCtrl)}, "winhost: sends Ctrl+V whole");
    }
    {
        // Win pressed during the hold (Win+Ctrl+V is no paste): Win is lifted
        // and put back; so are Shift and Alt.
        PasteGate g(kCtrl);
        g.filter({D(kCtrl), D(V), D(kWin)}, 0, yes);
        auto f = g.finish(true, 500);
        expectEvents(f.events, {U(kWin), D(V), U(V), D(kWin)}, "winhost: Win pressed during the hold lifted around the paste");
        PasteGate g2(kCtrl);
        g2.filter({D(kCtrl), D(V), D(kShift), D(kAlt)}, 0, yes);
        f = g2.finish(true, 500);
        expectEvents(f.events, {U(kShift), U(kAlt), D(V), U(V), D(kAlt), D(kShift)},
                     "winhost: Shift and Alt pressed during the hold lifted around the paste");
    }
    {
        // Text (no new files): Ctrl+V goes out at once.
        PasteGate g(kCtrl);
        auto r = g.filter({D(kCtrl), D(V), U(V), U(kCtrl)}, 0, no);
        expectEvents(r.events, {D(kCtrl), D(V), U(V), U(kCtrl)}, "winhost: text Ctrl+V passes at once");
        expect(!r.startUpload && !g.holding(), "winhost: text Ctrl+V starts nothing");
    }
    {
        // Not the paste key: never asked, never held.
        PasteGate g(kCtrl);
        int asked = 0;
        auto count = [&] { ++asked; return true; };
        auto r = g.filter({D(kWin), D(V), U(V), U(kWin)}, 0, count);
        expectEvents(r.events, {D(kWin), D(V), U(V), U(kWin)}, "winhost: Win+V (clipboard history) passes");
        r = g.filter({D(kShift), D(Insert), U(Insert), U(kShift)}, 10, count);
        expectEvents(r.events, {D(kShift), D(Insert), U(Insert), U(kShift)}, "winhost: Shift+Insert passes");
        r = g.filter({D(kCtrl), D(kAlt), D(V), U(V), U(kAlt), U(kCtrl)}, 20, count);
        expectEvents(r.events, {D(kCtrl), D(kAlt), D(V), U(V), U(kAlt), U(kCtrl)},
                     "winhost: Ctrl+Alt+V (AltGr) passes");
        r = g.filter({D(V), U(V)}, 30, count);
        expectEvents(r.events, {D(V), U(V)}, "winhost: plain V passes");
        expect(asked == 0 && !g.holding(), "winhost: none of them asks for files");
        // Alt let go: Ctrl+V is the paste key again.
        r = g.filter({D(kCtrl), D(V)}, 40, count);
        expect(r.startUpload && asked == 1, "winhost: Ctrl+V after Alt up is held");
    }
    // Pepper r2 point 4: only a plain Ctrl+V is held. Ctrl+V with Shift,
    // Alt or Win as well goes through as it is (Ctrl+Shift+V pastes plain
    // text in many apps), with new files on the clipboard, before an upload,
    // while one is held and while a transfer runs.
    for (const uint16_t extra : {kShift, kAlt, kWin}) {
        const std::string x = extra == kShift ? "Ctrl+Shift+V" : extra == kAlt ? "Ctrl+Alt+V" : "Win+Ctrl+V";
        int asked = 0, busyAsked = 0;
        auto count = [&] { ++asked; return true; };
        auto running = [&] { ++busyAsked; return true; };
        {
            // Before an upload, both orders of the modifiers.
            PasteGate g(kCtrl);
            auto r = g.filter({D(kCtrl), D(extra), D(V), D(V), U(V), U(extra), U(kCtrl)}, 0, count, running);
            expectEvents(r.events, {D(kCtrl), D(extra), D(V), D(V), U(V), U(extra), U(kCtrl)},
                         "winhost " + x + ": passes as it is (down, repeat, up)");
            r = g.filter({D(extra), D(kCtrl), D(V), U(V), U(kCtrl), U(extra)}, 10, count, running);
            expectEvents(r.events, {D(extra), D(kCtrl), D(V), U(V), U(kCtrl), U(extra)},
                         "winhost " + x + ": modifier first, passes as it is");
            expect(asked == 0 && busyAsked == 0 && !r.startUpload && !r.refusedBusy && !g.holding(),
                   "winhost " + x + ": never asks for files, never holds or refuses");
        }
        {
            // While a paste upload is held: the press goes out, the hold
            // stays and still pastes a plain Ctrl+V.
            PasteGate g(kCtrl);
            auto r = g.filter({D(kCtrl), D(V), U(V)}, 0, count);
            expect(r.startUpload && g.holding() && asked == 1, "winhost " + x + ": plain Ctrl+V held first");
            r = g.filter({D(extra), D(V), D(V), U(V), U(extra)}, 100, count, running, [] { return false; });
            expectEvents(r.events, {D(extra), D(V), D(V), U(V), U(extra)},
                         "winhost " + x + " while held: passes as it is (down, repeat, up)");
            expect(asked == 1 && busyAsked == 0 && !r.startUpload && g.holding(),
                   "winhost " + x + " while held: no new upload, hold kept");
            const auto f = g.finish(true, 500);
            expect(f.outcome == PasteGate::Outcome::Paste && !f.superseded, "winhost " + x + " while held: hold still pastes");
            expectEvents(f.events, {D(V), U(V)}, "winhost " + x + " while held: the paste is a plain Ctrl+V");
            r = g.filter({U(kCtrl)}, 600, count);
            expectEvents(r.events, {U(kCtrl)}, "winhost " + x + " while held: Ctrl up passes");
        }
        {
            // While a transfer runs (busy): not eaten, no busy notice.
            PasteGate g(kCtrl);
            auto r = g.filter({D(kCtrl), D(extra), D(V), U(V), U(extra), U(kCtrl)}, 0, count, running);
            expectEvents(r.events, {D(kCtrl), D(extra), D(V), U(V), U(extra), U(kCtrl)},
                         "winhost " + x + " while busy: passes as it is");
            expect(!r.refusedBusy && busyAsked == 0, "winhost " + x + " while busy: no refusal");
        }
        {
            // The held press's own repeats stay swallowed when a modifier is
            // added (it is the same press); its up too.
            PasteGate g(kCtrl);
            g.filter({D(kCtrl), D(V)}, 0, [] { return true; });
            auto r = g.filter({D(extra), D(V), D(V), U(V), U(extra), U(kCtrl)}, 30, count);
            expectEvents(r.events, {D(extra), U(extra), U(kCtrl)}, "winhost " + x + ": repeats of the held press stay held");
        }
        {
            // A Mac host is unchanged: its paste key is Cmd+V.
            PasteGate g;
            auto r = g.filter({D(kCtrl), D(extra), D(V), U(V), U(extra), U(kCtrl)}, 0, [] { return true; });
            if (extra != kWin) {
                expectEvents(r.events, {D(kCtrl), D(extra), D(V), U(V), U(extra), U(kCtrl)},
                             "machost: Control+" + x.substr(5) + " passes");
            }
        }
    }
    // Pepper r3 point 4: while a paste is held (or refused), only that
    // press's repeats and up and a new plain Ctrl+V are eaten. Ctrl let go,
    // then a plain V, and Win+V go out as they are.
    {
        PasteGate g(kCtrl);
        int asked = 0, passAsked = 0;
        auto count = [&] { ++asked; return true; };
        auto pass = [&] { ++passAsked; return false; };
        auto r = g.filter({D(kCtrl), D(V)}, 0, count, nullptr, pass);
        expect(r.startUpload && g.holding(), "winhost r4: Ctrl+V held");
        r = g.filter({D(V), U(kCtrl), D(V), D(V)}, 30, count, nullptr, pass);
        expectEvents(r.events, {U(kCtrl)}, "winhost r4: repeats of the held press eaten, also after Ctrl up");
        r = g.filter({U(V)}, 60, count, nullptr, pass);
        expectEvents(r.events, {}, "winhost r4: up of the held press eaten");
        r = g.filter({D(V), D(V), U(V)}, 100, count, nullptr, pass);
        expectEvents(r.events, {D(V), D(V), U(V)}, "winhost r4: plain V during the wait passes (down, repeat, up)");
        r = g.filter({D(kWin), D(V), D(V), U(V), U(kWin)}, 150, count, nullptr, pass);
        expectEvents(r.events, {D(kWin), D(V), D(V), U(V), U(kWin)}, "winhost r4: Win+V during the wait passes");
        r = g.filter({D(kShift), D(V), U(V), U(kShift)}, 180, count, nullptr, pass);
        expectEvents(r.events, {D(kShift), D(V), U(V), U(kShift)}, "winhost r4: Shift+V during the wait passes");
        expect(asked == 1 && passAsked == 0 && g.holding() && !r.startUpload,
               "winhost r4: none of them asks for files or starts an upload");
        r = g.filter({D(kCtrl), D(V), D(V), U(V)}, 200, count, nullptr, pass);
        expectEvents(r.events, {D(kCtrl)}, "winhost r4: a new plain Ctrl+V during the wait is eaten (down, repeat, up)");
        expect(asked == 1 && passAsked == 1 && !r.startUpload, "winhost r4: no second upload");
        r = g.filter({U(kCtrl), D(V), U(V)}, 220, count, nullptr, pass);
        expectEvents(r.events, {U(kCtrl), D(V), U(V)}, "winhost r4: then a plain V passes again");
        const auto f = g.finish(true, 500);
        expect(f.outcome == PasteGate::Outcome::Paste && !f.superseded, "winhost r4: hold still pastes");
        expectEvents(f.events, {D(kCtrl), D(V), U(V), U(kCtrl)}, "winhost r4: the paste is a whole plain Ctrl+V");
    }
    {
        // Ctrl let go while the held V is still down, then V let go and
        // pressed again: the second press is a plain V and passes.
        PasteGate g(kCtrl);
        g.filter({D(kCtrl), D(V), U(kCtrl)}, 0, yes);
        auto r = g.filter({U(V), D(V), U(V)}, 50, yes);
        expectEvents(r.events, {D(V), U(V)}, "winhost r4: held up eaten, next plain V passes");
        r = g.filter({D(kWin), D(V), U(V), U(kWin)}, 80, yes);
        expectEvents(r.events, {D(kWin), D(V), U(V), U(kWin)}, "winhost r4: Win+V passes after Ctrl up");
        expect(g.holding(), "winhost r4: hold kept");
    }
    {
        // Refused while a transfer runs: that press is eaten, a plain V after it passes.
        PasteGate g(kCtrl);
        auto r = g.filter({D(kCtrl), D(V), U(kCtrl), D(V), U(V), D(V), U(V)}, 0, yes, yes);
        expectEvents(r.events, {D(kCtrl), U(kCtrl), D(V), U(V)}, "winhost r4 busy: refused press eaten, next plain V passes");
        expect(r.refusedBusy && !g.holding(), "winhost r4 busy: refused once");
        r = g.filter({D(kCtrl), D(V)}, 10, yes, yes);
        r = g.filter({D(kWin), D(V), U(V), U(kWin)}, 20, yes, yes);
        expectEvents(r.events, {D(kWin), U(kWin)}, "winhost r4 busy: refused V still down, its repeat with Win and its up eaten");
    }
    {
        // The Mac gate leaves Ctrl+V alone (Mac hosts keep Cmd+V).
        PasteGate g;
        int asked = 0;
        auto count = [&] { ++asked; return true; };
        auto r = g.filter({D(kCtrl), D(V), U(V), U(kCtrl)}, 0, count);
        expectEvents(r.events, {D(kCtrl), D(V), U(V), U(kCtrl)}, "machost: Control+V passes, not asked");
        expect(asked == 0 && g.pasteModifier() == kWin, "machost: paste key stays Cmd+V");
    }
    {
        // A transfer runs: the Ctrl+V with new files is eaten, never pasted stale.
        PasteGate g(kCtrl);
        auto r = g.filter({D(kCtrl), D(V), D(V), U(V), U(kCtrl)}, 0, yes, yes);
        expectEvents(r.events, {D(kCtrl), U(kCtrl)}, "winhost busy: V down, repeat and up eaten");
        expect(r.refusedBusy && !r.startUpload && !g.holding(), "winhost busy: refused, no upload");
        r = g.filter({D(kCtrl), D(V), U(V), U(kCtrl)}, 100, yes, no);
        expect(r.startUpload, "winhost busy: next Ctrl+V after the transfer holds");
    }
    {
        // Over 3 s: no keys, the chip says Ready.
        PasteGate g(kCtrl);
        g.filter({D(kCtrl), D(V), U(V), U(kCtrl)}, 1000, yes);
        const auto f = g.finish(true, 4001);
        expect(f.outcome == PasteGate::Outcome::Late && f.events.empty(), "winhost: over 3 s gives Ready, no keys");
        auto r = g.filter({D(kCtrl), D(V), U(V), U(kCtrl)}, 5000, no);
        expectEvents(r.events, {D(kCtrl), D(V), U(V), U(kCtrl)}, "winhost: next Ctrl+V (same files) passes");
    }
    {
        // Upload failed: dropped, nothing sent.
        PasteGate g(kCtrl);
        g.filter({D(kCtrl), D(V)}, 0, yes);
        const auto f = g.finish(false, 100);
        expect(f.outcome == PasteGate::Outcome::Dropped && f.events.empty(), "winhost: failed upload dropped");
    }
    {
        // Text copied while the file paste is held: the text Ctrl+V goes out
        // and the files are never pasted over it.
        PasteGate g(kCtrl);
        g.filter({D(kCtrl), D(V), U(V)}, 0, yes, no, yes);
        auto r = g.filter({D(V), U(V)}, 100, yes, no, yes);
        expectEvents(r.events, {D(V), U(V)}, "winhost text-held: text Ctrl+V passes");
        const auto f = g.finish(true, 200);
        expect(f.outcome == PasteGate::Outcome::Late && f.superseded, "winhost text-held: files not pasted");
    }
    {
        // HOST_INFO said Windows while a Cmd+V paste was held: it is never
        // sent with either key (Late), and Ctrl+V then holds.
        PasteGate g;
        g.filter({D(kWin), D(V), U(V)}, 0, yes);
        g.setPasteModifier(kCtrl);
        expect(g.pasteModifier() == kCtrl, "switch: gate now Ctrl+V");
        const auto f = g.finish(true, 100);
        expect(f.outcome == PasteGate::Outcome::Late && f.events.empty(), "switch: held paste ends as Ready");
        auto r = g.filter({D(kCtrl), D(V)}, 200, yes);
        expect(r.startUpload, "switch: Ctrl+V holds after the switch");
        g.finish(true, 300);
        g.setPasteModifier(kCtrl);  // same key again: nothing changes
        r = g.filter({U(V), D(V)}, 400, yes);
        expect(r.startUpload, "switch: same modifier keeps the held Ctrl");
        g.setPasteModifier(kWin);
        expect(g.pasteModifier() == kWin, "switch: back to Cmd+V for a Mac host");
    }
    // Texts for a Windows host.
    expect(pasteBusy(true) == "A transfer is running. Wait or cancel it in Files, then press Ctrl+V again.",
           "winhost text: busy notice");
    expect(pastedText(3, true) == "Pasted 3 files on the Windows PC", "winhost text: pasted chip");
    expect(pasteReadyText(true) == "Ready, press Ctrl+V again", "winhost text: ready chip");
    expect(pasteFailedText(true) == "Paste to the Windows PC failed", "winhost text: failed chip");
    expect(pastedText(1) == "Pasted 1 file on the Mac" && pasteReadyText() == "Ready, press Cmd+V again" &&
               pasteFailedText() == "Paste to the Mac failed",
           "machost text: chips unchanged");
    expect(chipTextReceive(20, 5000000, 70000000, true) == "\xE2\x86\x93 20 files from Windows \xC2\xB7 5 / 70 MB",
           "winhost text: Send to push chip");
    expect(confirmBody(2, 1200000000, 4000000000ull, true) ==
               "2 file(s) are still transferring (1.2 GB of 4.0 GB). If you disconnect now, the transfer "
               "stops and unfinished files are removed from the Windows PC. Files that already finished are kept.",
           "winhost text: confirm body");
    expect(confirmBodyPush(2, 70000, 4000000000ull, true) ==
               "2 file(s) from the Windows PC are still arriving in Downloads\\JerisLink (70 KB of 4.0 GB). If you "
               "disconnect now, the unfinished file is removed. Files that already arrived are kept.",
           "winhost text: confirm push body");
    expect(receiveFailedText(true) == "Receiving from the Windows PC failed \xE2\x80\x94 send again from Explorer",
           "winhost text: push failed");
    expect(receiveFailedText() == "Receiving from the Mac failed \xE2\x80\x94 send again from Finder",
           "machost text: push failed unchanged");
    expect(pullFailedText(true) == "Paste from the Windows PC failed \xE2\x80\x94 copy there and try again",
           "winhost text: pull failed");
    expect(pullFailedText() == "Paste from the Mac failed \xE2\x80\x94 copy on the Mac and try again",
           "machost text: pull failed unchanged");
}

void pacer() {
    Pacer p(100);  // 12.5 MB/s = 12500 bytes/ms
    double t = 0;
    uint64_t sent = 0;
    for (int i = 0; i < 4000; ++i) {     // 4000 x 32 KiB = 131 MB
        const double d = p.delayMs(32768, t);
        t += d;
        sent += 32768;
    }
    const double mbps = sent * 8.0 / (t * 1000.0);
    expect(std::fabs(mbps - 100.0) < 2.0, "pacer: 100 Mbps cap holds (" + std::to_string(mbps) + ")");
    Pacer off(0);
    expect(off.delayMs(1 << 30, 0) == 0.0, "pacer: 0 means no cap");
    Pacer b(100);
    expect(b.delayMs(32768, 0) == 0.0, "pacer: first chunk immediate");
    // After a long idle, at most 50 ms of burst is credited.
    b.delayMs(32768, 10000);
    double burst = 0;
    int freeChunks = 0;
    for (int i = 0; i < 100 && burst == 0; ++i) {
        burst = b.delayMs(32768, 10000);
        if (burst == 0) ++freeChunks;
    }
    expect(freeChunks <= 21, "pacer: idle credit capped (" + std::to_string(freeChunks) + " free chunks)");
}

void text() {
    expect(formatBytes(0) == "0 B" && formatBytes(999) == "999 B", "bytes: under 1 KB");
    expect(formatBytes(1200000000) == "1.2 GB", "bytes: 1.2 GB");
    expect(formatBytes(85000000) == "85 MB", "bytes: 85 MB");
    expect(formatBytes(4000000000ull) == "4.0 GB", "bytes: 4.0 GB");
    expect(formatPair(1200000000, 4000000000ull) == "1.2 / 4.0 GB", "pair: 1.2 / 4.0 GB");
    expect(formatPair(5, 900) == "5 / 900 B", "pair: bytes");
    expect(chipText(3, 1200000000, 4000000000ull, 85000000) ==
               "\xE2\x86\x91 3 files \xC2\xB7 1.2 / 4.0 GB \xC2\xB7 85 MB/s",
           "chip: doc example");
    expect(chipText(1, 0, 70000, 0) == "\xE2\x86\x91 1 file \xC2\xB7 0 / 70 KB", "chip: one file, no rate yet");
    expect(confirmBody(2, 1200000000, 4000000000ull) ==
               "2 file(s) are still transferring (1.2 GB of 4.0 GB). If you disconnect now, the transfer "
               "stops and unfinished files are removed from the Mac. Files that already finished are kept.",
           "confirm: body text per doc");
    expect(confirmBodyPull(1, 70000, 4000000000ull) ==
               "1 file(s) are still being pasted into this PC (70 KB of 4.0 GB). If you disconnect now, the paste "
               "stops and Explorer reports the unfinished files. Files that already finished are kept.",
           "confirm: Mac->Windows paste variant");
    expect(chipTextReceive(20, 5000000, 70000000) == "\xE2\x86\x93 20 files from the Mac \xC2\xB7 5 / 70 MB",
           "chip: F5b push from Finder");
    expect(receivedText(1) == "Received 1 file in Downloads\\JerisLink", "chip: F5b push done");
    expect(confirmBodyPush(2, 70000, 4000000000ull) ==
               "2 file(s) from the Mac are still arriving in Downloads\\JerisLink (70 KB of 4.0 GB). If you "
               "disconnect now, the unfinished file is removed. Files that already arrived are kept.",
           "confirm: F5b push variant");
}

void confirmKeys() {
    namespace vk = jl::keymap::vk;
    ConfirmKeys k;
    expect(k.focus() == ConfirmKeys::Button::Keep, "confirm: Keep is the default");
    expect(k.key(vk::Return) == ConfirmKeys::Action::Keep, "confirm: Enter keeps");
    expect(k.key(vk::Escape) == ConfirmKeys::Action::Keep, "confirm: Esc keeps");
    expect(k.key(vk::Space) == ConfirmKeys::Action::Keep, "confirm: Space on Keep keeps");
    expect(k.key(vk::Tab) == ConfirmKeys::Action::None && k.focus() == ConfirmKeys::Button::Disconnect,
           "confirm: Tab moves to Disconnect");
    expect(k.key(vk::Return) == ConfirmKeys::Action::Keep, "confirm: Enter keeps even on Disconnect");
    expect(k.key(vk::Space) == ConfirmKeys::Action::Disconnect, "confirm: Tab then Space disconnects");
    expect(k.key('A') == ConfirmKeys::Action::None, "confirm: other keys do nothing");
    k.reset();
    expect(k.focus() == ConfirmKeys::Button::Keep, "confirm: reset back to Keep");
}

}  // namespace

int main() {
    macPresetChord();
    windowsPreset();
    notEligible();
    busy();
    lateAndFailed();
    textWhileHeld();
    macHostWhileHeld();
    windowsHostCtrlV();
    pacer();
    text();
    confirmKeys();
    std::printf("%d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
