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

}  // namespace

int main() {
    testPresentIsNotShown();
    testReplacedIsNeverNamed();
    testUnrecordedConfirmsNothing();
    testRepaintKeepsFrame();
    testWrap();
    testNewSwapChain();
    if (gFailures) {
        std::printf("%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("present_confirm tests passed\n");
    return 0;
}
