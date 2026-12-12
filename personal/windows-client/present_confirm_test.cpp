// Console unit test for which frame the D3D11 presenter may name in
// FRAME_SHOWN (present_confirm.hpp, review of #106 r5 item 1). No Win32:
// the present ids and frame statistics are played in by hand.
// 1. A present that returned S_OK confirms nothing; the frame statistics
//    naming its present id do.
// 2. A queued present replaced by a newer one before it reached the
//    screen: the statistics skip its id, so its frame is never named; the
//    newer one is.
// 3. Statistics that name a present not recorded (an occluded one, one
//    with no frame id, one older than the ring) confirm nothing.
// 4. pending(): the presenter reads the statistics again only while a
//    recorded present is newer than the one they named.
// 5. The 32-bit present id wraps.
// 6. A new swap chain (resetPresents) forgets the old ids but keeps what
//    was confirmed.
// Review of #106 r6 (item 1), a bounded wait for the statistics:
// 7. named() moves once per newer present the statistics name (the same
//    frame drawn again too), not on a read that names the same one again
//    or one not recorded.
// 8. Presents the statistics never name stall after ConfirmStall::kStallMs,
//    not before; so do presents that could not be recorded at all.
// 9. Statistics that lag a few presents behind but keep naming newer ones
//    never stall, though a present is always pending.
// 10. Statistics that worked and then stopped stall kStallMs after the
//     last one they named.
// 11. A hidden window (clear()) stops the clock; the next visible present
//     starts it again.
// 12. confirmRecovery(): only for a host that reads FRAME_SHOWN and only
//     when stalled; the CPU presenter, or nothing for HEVC. Hand test of
//     #106 at b3e19f5: once the GPU presenter presented on the window,
//     not the CPU presenter (GDI shows nothing there) but end_session.
// Hand test of #106 at b3e19f5, the viewer behind another window:
// 13. Presents while the window is not in front never stall, whether the
//     statistics name nothing or name some with more pending; the log of
//     that test (named presents, then presents at 1 fps never named)
//     does not stall.
// 14. In front again: no stall until a present, then kStallMs after it;
//     a stall that began in front ends when the window leaves the front.
// Hand test of #106 at b3e19f5, a viewer that connects again on its own:
// 15. renegotiateOnReconnect(): a read-only view, and an interactive view
//     whose host is not known yet, renegotiate as before; so does an
//     interactive view of a host that reads FRAME_SHOWN (a new session
//     generation needs caps 0x20 again); one of a Mac or of a Windows host
//     without the cap does not.
// 16. frameShownDue(): any frame on a new connection, then one other than
//     the one last told, older too: a host that started again counts its
//     frames from 1, and a viewer that told the old host's id on the new
//     connection would otherwise stay quiet until the new ids passed it.
#include "host_info.hpp"
#include "present_confirm.hpp"

#include <cstdio>

using namespace jl;

static int gFailures = 0;

static void expect(bool ok, const char* what, int line) {
    if (!ok) {
        ++gFailures;
        std::printf("FAIL line %d: %s\n", line, what);
    }
}
#define EXPECT(cond) expect((cond), #cond, __LINE__)

namespace {

void testPresentIsNotShown() {
    PresentConfirm c;
    EXPECT(c.confirmed() == 0 && !c.pending());
    c.onPresented(1, 100);
    EXPECT(c.confirmed() == 0 && c.pending());     // queued only
    EXPECT(!c.onStatistics(0));                     // the screen still shows nothing of ours
    EXPECT(c.confirmed() == 0 && c.pending());
    EXPECT(c.onStatistics(1));                      // DXGI: present 1 reached the screen
    EXPECT(c.confirmed() == 100 && !c.pending());
    EXPECT(!c.onStatistics(1));                     // the same statistics again
    EXPECT(c.confirmed() == 100);
}

void testReplacedIsNeverNamed() {
    PresentConfirm c;
    c.onPresented(5, 200);
    c.onPresented(6, 201);  // replaces 5 in the queue before the next refresh
    EXPECT(c.pending());
    EXPECT(c.onStatistics(6));
    EXPECT(c.confirmed() == 201 && !c.pending());
    // 200 was never confirmed at any point: confirmed() went 0 -> 201.
    PresentConfirm d;
    d.onPresented(5, 200);
    d.onPresented(6, 201);
    d.onPresented(7, 202);
    EXPECT(d.onStatistics(5) && d.confirmed() == 200 && d.pending());  // 5 shown, 6 and 7 queued
    EXPECT(d.onStatistics(7) && d.confirmed() == 202 && !d.pending()); // 6 replaced by 7
}

void testUnrecordedConfirmsNothing() {
    PresentConfirm c;
    c.onPresented(10, 0);  // no frame id: not recorded
    EXPECT(!c.pending());
    c.onPresented(11, 300);
    EXPECT(!c.onStatistics(10) && c.confirmed() == 0 && c.pending());
    EXPECT(!c.onStatistics(12) && c.confirmed() == 0 && !c.pending());  // a present after ours: 11 is gone
    // Overwritten in the ring: present 40 shares slot 8 with present 8.
    PresentConfirm r;
    r.onPresented(8, 400);
    for (uint32_t id = 9; id <= 40; ++id) r.onPresented(id, 400 + id);
    EXPECT(!r.onStatistics(8) && r.confirmed() == 0 && r.pending());
    EXPECT(r.onStatistics(40) && r.confirmed() == 440 && !r.pending());
}

void testRepaintKeepsFrame() {
    PresentConfirm c;
    c.onPresented(1, 50);
    EXPECT(c.onStatistics(1) && c.confirmed() == 50);
    c.onPresented(2, 50);  // the same frame drawn again (WM_PAINT, resize)
    EXPECT(c.pending());
    EXPECT(!c.onStatistics(2) && c.confirmed() == 50 && !c.pending());
}

void testWrap() {
    PresentConfirm c;
    c.onPresented(0xFFFFFFFEu, 600);
    c.onPresented(0xFFFFFFFFu, 601);
    c.onPresented(0u, 602);
    EXPECT(c.onStatistics(0xFFFFFFFFu) && c.confirmed() == 601 && c.pending());
    EXPECT(c.onStatistics(0u) && c.confirmed() == 602 && !c.pending());
}

void testNewSwapChain() {
    PresentConfirm c;
    c.onPresented(3, 700);
    EXPECT(c.onStatistics(3) && c.confirmed() == 700);
    c.onPresented(4, 701);
    c.resetPresents();  // present 4 is gone with its swap chain
    EXPECT(!c.pending() && c.confirmed() == 700);
    EXPECT(!c.onStatistics(4) && c.confirmed() == 700);
    c.onPresented(1, 702);
    EXPECT(c.onStatistics(1) && c.confirmed() == 702);
}

void testNamedCounts() {
    PresentConfirm c;
    EXPECT(c.named() == 0);
    c.onPresented(1, 10);
    c.onPresented(2, 11);
    EXPECT(c.onStatistics(1) && c.named() == 1);
    EXPECT(!c.onStatistics(1) && c.named() == 1);   // the same one again
    EXPECT(c.onStatistics(2) && c.named() == 2);
    c.onPresented(3, 11);                            // the same frame drawn again
    EXPECT(!c.onStatistics(3) && c.named() == 3);
    c.onPresented(5, 12);
    EXPECT(!c.onStatistics(4) && c.named() == 3);   // 4 not recorded (occluded)
    c.resetPresents();                               // a new swap chain: ids from 0
    c.onPresented(1, 13);
    EXPECT(c.onStatistics(1) && c.named() == 4);
}

void testStallWhenNeverNamed() {
    const double k = ConfirmStall::kStallMs;
    PresentConfirm c;
    ConfirmStall s;
    EXPECT(!s.stalled(0.0) && !s.stalled(100000.0));  // nothing presented
    double t = 1000.0;
    for (uint32_t id = 1; t < 1000.0 + k + 100.0; ++id, t += 16.0) {
        s.onPresent(t);
        c.onPresented(id, 100 + id);
        c.onStatistics(0);                        // the statistics name nothing of ours
        s.onStatistics(c.named(), c.pending(), t);
        EXPECT(s.stalled(t) == (t - 1000.0 >= k));
    }
    EXPECT(c.confirmed() == 0 && s.presentsWaiting() > 100);
    EXPECT(s.waitedMs(t) >= k);
    // GetLastPresentCount failing: nothing recorded, nothing named.
    ConfirmStall u;
    u.onPresent(0.0);
    u.onStatistics(0, false, 10.0);
    u.onPresent(16.0);
    EXPECT(!u.stalled(k - 1.0) && u.stalled(k));
}

void testLaggingStatisticsDoNotStall() {
    PresentConfirm c;
    ConfirmStall s;
    double t = 0.0;
    bool stalled = false;
    for (uint32_t id = 1; id < 1000; ++id, t += 16.0) {   // 16 s at 60 fps
        s.onPresent(t);
        c.onPresented(id, 1000 + id);
        if (id > 3) c.onStatistics(id - 3);                 // three presents behind
        s.onStatistics(c.named(), c.pending(), t);
        stalled = stalled || s.stalled(t);
    }
    EXPECT(!stalled && c.pending() && c.confirmed() == 1000 + 996);
}

void testStatisticsStop() {
    const double k = ConfirmStall::kStallMs;
    PresentConfirm c;
    ConfirmStall s;
    s.onPresent(0.0);
    c.onPresented(1, 1);
    c.onStatistics(1);
    s.onStatistics(c.named(), c.pending(), 20.0);   // named, nothing after it
    EXPECT(!s.stalled(20.0 + k));                    // nothing owed
    s.onPresent(500.0);
    c.onPresented(2, 2);
    s.onStatistics(c.named(), c.pending(), 510.0);  // read, 2 not named
    s.onPresent(600.0);
    c.onPresented(3, 3);
    c.onStatistics(2);
    s.onStatistics(c.named(), c.pending(), 620.0);  // 2 named, 3 pending
    EXPECT(!s.stalled(620.0 + k - 1.0) && s.stalled(620.0 + k));
}

void testHiddenStopsClock() {
    const double k = ConfirmStall::kStallMs;
    ConfirmStall s;
    s.onPresent(0.0);
    s.clear();                         // minimized at 1000 ms
    EXPECT(!s.stalled(1000.0 + 10 * k));
    s.onPresent(50000.0);              // visible again
    EXPECT(!s.stalled(50000.0 + k - 1.0) && s.stalled(50000.0 + k));
}

void testRecoveryPolicy() {
    EXPECT(confirmRecovery(false, true, true, false) == ConfirmRecovery::none);    // host needs no proof
    EXPECT(confirmRecovery(true, false, true, false) == ConfirmRecovery::none);    // statistics fine
    EXPECT(confirmRecovery(true, true, true, false) == ConfirmRecovery::cpu);      // nothing flipped yet
    EXPECT(confirmRecovery(true, true, false, false) == ConfirmRecovery::unavailable);  // HEVC
    EXPECT(confirmRecovery(false, true, false, false) == ConfirmRecovery::none);
    // The GPU presenter presented on the window: GDI shows nothing there.
    EXPECT(confirmRecovery(true, true, true, true) == ConfirmRecovery::end_session);
    EXPECT(confirmRecovery(true, false, true, true) == ConfirmRecovery::none);
    EXPECT(confirmRecovery(false, true, true, true) == ConfirmRecovery::none);
    EXPECT(confirmRecovery(true, true, false, true) == ConfirmRecovery::unavailable);
}

void testBackgroundDoesNotStall() {
    const double k = ConfirmStall::kStallMs;
    // The hand test's log: named presents in front, the window goes behind
    // the browser, then 3 presents at 1 fps the statistics never name. At
    // b3e19f5 this stalled 3001 ms after the first of them.
    {
        PresentConfirm c;
        ConfirmStall s;
        double t = 0.0;
        uint32_t id = 1;
        for (; id <= 300; ++id, t += 16.0) {
            s.foreground(true);
            s.onPresent(t);
            c.onPresented(id, 1000 + id);
            c.onStatistics(id);
            s.onStatistics(c.named(), c.pending(), t);
        }
        EXPECT(!s.stalled(t) && c.confirmed() == 1300);
        const double away = t + 100.0;
        s.foreground(false);                     // the browser in front
        bool stalled = false;
        for (int i = 0; i < 60; ++i, ++id) {     // a minute at 1 fps
            const double p = away + 500.0 + 1000.0 * i;
            s.foreground(false);
            s.onPresent(p);
            c.onPresented(id, 1000 + id);
            c.onStatistics(300);                  // still names the last one in front
            s.onStatistics(c.named(), c.pending(), p);
            stalled = stalled || s.stalled(p) || s.stalled(p + 999.0);
        }
        EXPECT(!stalled && c.confirmed() == 1300 && s.presentsWaiting() == 0);
        EXPECT(!s.stalled(away + 10 * k));       // no presents at all for a while
    }
    // Behind: statistics that name a newer present with more pending do not
    // start the clock either.
    {
        PresentConfirm c;
        ConfirmStall s;
        s.foreground(false);
        for (uint32_t id = 1; id <= 10; ++id) c.onPresented(id, id);
        c.onStatistics(5);
        s.onStatistics(c.named(), c.pending(), 100.0);
        EXPECT(c.pending() && !s.stalled(100.0 + 10 * k));
    }
}

void testFrontAgainStartsClock() {
    const double k = ConfirmStall::kStallMs;
    ConfirmStall s;
    s.foreground(false);
    s.onPresent(0.0);
    s.foreground(true);                         // in front at 1000 ms
    EXPECT(!s.stalled(1000.0 + 10 * k));        // nothing presented in front yet
    s.onPresent(20000.0);
    s.onPresent(20016.0);
    EXPECT(!s.stalled(20000.0 + k - 1.0) && s.stalled(20000.0 + k));
    EXPECT(s.presentsWaiting() == 2);
    // A stall that began in front ends once the window leaves the front,
    // and coming back does not bring the old clock back.
    s.foreground(false);
    EXPECT(!s.stalled(20000.0 + 2 * k));
    s.foreground(true);
    EXPECT(!s.stalled(20000.0 + 3 * k));
    s.onPresent(40000.0);
    EXPECT(!s.stalled(40000.0 + k - 1.0) && s.stalled(40000.0 + k));
    // Telling it the same state again changes nothing.
    s.foreground(true);
    EXPECT(s.stalled(40000.0 + k));
}

void testRenegotiateOnReconnect() {
    using jl::hostinfo::frameShownFor;
    using jl::hostinfo::renegotiateOnReconnect;
    hostinfo::Info win;
    win.format = 1;
    win.platform = hostinfo::kPlatformWindows;
    win.caps = hostinfo::kCapKeyboard | hostinfo::kCapPointer | hostinfo::kCapFrameShown;
    hostinfo::Info oldWin = win;
    oldWin.caps &= ~hostinfo::kCapFrameShown;
    hostinfo::Info mac;
    mac.format = 1;
    mac.platform = hostinfo::kPlatformMac;
    mac.caps = hostinfo::kCapFrameShown;  // ignored: not a Windows host
    const std::optional<hostinfo::Info> none;  // an ACK without HOST_INFO: a Mac
    // Read-only views (PR-C r5) and views whose host is not known yet (H2)
    // renegotiate, as before.
    EXPECT(renegotiateOnReconnect(false, true, false));
    EXPECT(renegotiateOnReconnect(false, true, true));
    EXPECT(renegotiateOnReconnect(true, false, false));
    // The hand test: an interactive view of a host that reads FRAME_SHOWN
    // renegotiates, so its next session says caps 0x20 again.
    EXPECT(frameShownFor(win));
    EXPECT(renegotiateOnReconnect(true, true, frameShownFor(win)));
    // An interactive view of a Mac, or of a Windows host without the cap:
    // no VIDEO_CONFIG on a new session, as before.
    EXPECT(!renegotiateOnReconnect(true, true, frameShownFor(none)));
    EXPECT(!renegotiateOnReconnect(true, true, frameShownFor(mac)));
    EXPECT(!renegotiateOnReconnect(true, true, frameShownFor(oldWin)));
}

void testFrameShownDue() {
    using jl::hostinfo::frameShownDue;
    // Nothing on screen: never.
    EXPECT(!frameShownDue(0, 0, false));
    EXPECT(!frameShownDue(0, 7, true));
    // A new connection hears the frame on screen, even the one told before.
    EXPECT(frameShownDue(7, 7, false));
    EXPECT(frameShownDue(7, 0, false));
    // The same connection: a newer frame, not the same one again.
    EXPECT(frameShownDue(8, 7, true));
    EXPECT(!frameShownDue(7, 7, true));
    // An older one: the host started again.
    EXPECT(frameShownDue(2, 7, true));

    // The case: the viewer told frame 1800 of the old host process. The
    // host starts again, the viewer connects again on its own while frame
    // 1800 is still on screen, then shows the new process's frames 1, 2...
    // The new host takes as proof only a frame it sent, so 1800 proves
    // nothing; frame 1 must be told on that connection.
    uint64_t told = 1800, gen = 1, toldGen = 1;
    const auto tick = [&](uint64_t shown) {
        if (!frameShownDue(shown, told, toldGen == gen)) return false;
        told = shown;
        toldGen = gen;
        return true;
    };
    ++gen;                    // the new connection
    EXPECT(tick(1800));       // the old frame, still on screen: told
    EXPECT(tick(1));          // the new host's first frame: told
    EXPECT(!tick(1));         // not again
    EXPECT(tick(2));
    EXPECT(told == 2 && toldGen == gen);
}

}  // namespace

int main() {
    testPresentIsNotShown();
    testReplacedIsNeverNamed();
    testUnrecordedConfirmsNothing();
    testRepaintKeepsFrame();
    testWrap();
    testNewSwapChain();
    testNamedCounts();
    testStallWhenNeverNamed();
    testLaggingStatisticsDoNotStall();
    testStatisticsStop();
    testHiddenStopsClock();
    testRecoveryPolicy();
    testBackgroundDoesNotStall();
    testFrontAgainStartsClock();
    testRenegotiateOnReconnect();
    testFrameShownDue();
    if (gFailures) {
        std::printf("%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("present_confirm tests passed\n");
    return 0;
}
