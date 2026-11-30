// Console unit test for av_sync.hpp (no Win32): the A/V sync controller.
// 1. Median: odd, even, empty.
// 2. Window timing: nothing is evaluated before 2 s; a window needs enough
//    video and audio samples.
// 3. Video late by 80 ms: the extra audio delay goes to 80 and stays (the
//    next window, measured with the delay in place, is inside the deadband).
// 4. Deadband: a 10 ms skew changes nothing.
// 5. Limits: a 400 ms skew is clamped to 150; audio late only brings the
//    delay back down to 0, never below; a 5 s skew (a clock jump) is ignored.
// 6. Apply off (--av-sync off): skew measured and reported, delay stays 0.
// 7. The clock offset between the machines cancels (same skew with any
//    offset added to both sides).
// 8. PlayerSync (#87 r1 item 2): a player stopped and started again at the
//    same address gets the controller's delay at once, and the next window
//    does not add the same skew again.
// 9. PlayerSync: a stop mid-window drops the old player's samples (nothing
//    is measured without a player); a new player at another address starts
//    a full window of its own samples only.
// 10. (#87 r2 a) Frames still queued for decode when the player stops and
//     starts again (and frames queued with no player) are not counted in the
//     new player's window.
// 11. (#87 r2 b) A stream reset that keeps the same player drops the old
//     stream's samples on both sides (in the window, queued, buffered); the
//     window starts again and the delay is not corrected twice.
// 12. (#87 r2) An audio device reopen starts a new generation at the next
//     tick: a new window without the old device's audio.
#include "av_sync.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace jl::avsync;

static int gFailures = 0;
#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
            ++gFailures;                                                             \
        }                                                                            \
    } while (0)

static bool near(double a, double b, double eps = 0.5) { return std::fabs(a - b) <= eps; }

// n samples around `centerUs` with a +-spreadUs spread (deterministic).
static std::vector<int64_t> samples(size_t n, int64_t centerUs, int64_t spreadUs = 3000) {
    std::vector<int64_t> v;
    for (size_t i = 0; i < n; ++i) {
        const int64_t k = int64_t(i % 7) - 3;  // -3..3, symmetric
        v.push_back(centerUs + k * spreadUs / 3);
    }
    return v;
}

// One 2 s window: 120 frames and 200 audio packets at the given lateness.
static Controller::Window window(Controller& c, double& nowMs, int64_t videoUs, int64_t audioUs,
                                 size_t nVideo = 120, size_t nAudio = 200) {
    c.noteVideo(samples(nVideo, videoUs));
    c.noteAudio(samples(nAudio, audioUs));
    bool done = false;
    Controller::Window w = c.update(nowMs, done);
    CHECK(!done || nowMs == 0);
    nowMs += 2000;
    w = c.update(nowMs, done);
    CHECK(done);
    return w;
}

static void testMedian() {
    std::vector<int64_t> odd{5, 1, 9, 3, 7};
    CHECK(medianUs(odd) == 5.0);
    std::vector<int64_t> even{4, 1, 3, 2};
    CHECK(medianUs(even) == 2.5);
    std::vector<int64_t> none;
    CHECK(medianUs(none) == 0.0);
    std::vector<int64_t> one{42};
    CHECK(medianUs(one) == 42.0);
}

static void testWindowTiming() {
    Controller c;
    bool done = true;
    c.noteVideo(samples(120, 100000));
    c.noteAudio(samples(200, 20000));
    c.update(1000, done);  // starts the window
    CHECK(!done);
    c.update(2999, done);
    CHECK(!done);
    Controller::Window w = c.update(3000, done);
    CHECK(done);
    CHECK(w.measured);
    CHECK(w.video == 120 && w.audio == 200);

    // Too few frames (a still screen): not measured, delay unchanged.
    Controller d;
    double now = 0;
    w = window(d, now, 100000, 20000, 5, 200);
    CHECK(!w.measured && !w.changed);
    CHECK(d.extraMs() == 0);
    // Too few audio packets (silence is still sent, but a gap): not measured.
    w = window(d, now, 100000, 20000, 120, 20);
    CHECK(!w.measured && !w.changed);
    // Samples from a skipped window are not carried into the next one.
    w = window(d, now, 100000, 20000, 0, 0);
    CHECK(w.video == 0 && w.audio == 0);
}

static void testVideoLate() {
    Controller c;
    double now = 0;
    // Video comes out 80 ms after its capture plus offset, audio 0 ms.
    Controller::Window w = window(c, now, 80000, 0);
    CHECK(w.measured && w.changed);
    CHECK(near(w.skewMs, 80));
    CHECK(near(c.extraMs(), 80));
    CHECK(c.changes() == 1);
    // With the delay applied the audio now comes out 80 ms later: skew ~0.
    w = window(c, now, 80000, 80000);
    CHECK(w.measured && !w.changed);
    CHECK(near(w.skewMs, 0));
    CHECK(near(c.extraMs(), 80));
    // Video gets 20 ms faster (network better): audio follows down by 20.
    w = window(c, now, 60000, 80000);
    CHECK(w.changed);
    CHECK(near(c.extraMs(), 60));
}

static void testDeadband() {
    Controller c;
    double now = 0;
    Controller::Window w = window(c, now, 10000, 0);
    CHECK(w.measured && !w.changed);
    CHECK(near(w.skewMs, 10));
    CHECK(c.extraMs() == 0);
    w = window(c, now, 0, 14000);
    CHECK(w.measured && !w.changed);
    CHECK(c.extraMs() == 0);
}

static void testLimits() {
    Controller c;
    double now = 0;
    Controller::Window w = window(c, now, 400000, 0);
    CHECK(w.changed);
    CHECK(near(c.extraMs(), 150));
    // Audio later than video: the delay comes down but never below 0.
    w = window(c, now, 0, 400000);
    CHECK(w.changed);
    CHECK(c.extraMs() == 0);
    w = window(c, now, 0, 100000);
    CHECK(w.measured && !w.changed);
    CHECK(c.extraMs() == 0);
    // A 5 s skew is not a sync error: ignored, not even reported as measured.
    w = window(c, now, 5000000, 0);
    CHECK(!w.measured && !w.changed);
    CHECK(c.extraMs() == 0);
}

static void testApplyOff() {
    Controller c(false);
    double now = 0;
    Controller::Window w = window(c, now, 90000, 0);
    CHECK(!c.applying());
    CHECK(w.measured && !w.changed);
    CHECK(near(w.skewMs, 90));
    CHECK(near(c.lastSkewMs(), 90));
    CHECK(c.extraMs() == 0);
    CHECK(c.measured() == 1 && c.changes() == 0);
}

static void testOffsetCancels() {
    // The two clocks differ by an unknown amount (here -3 h and +7 h in us):
    // both samples carry it, the skew does not.
    for (int64_t offset : {int64_t(-10800000000LL), int64_t(0), int64_t(25200000000LL)}) {
        Controller c;
        double now = 0;
        Controller::Window w = window(c, now, offset + 70000, offset + 25000);
        CHECK(w.measured);
        CHECK(near(w.skewMs, 45));
        CHECK(near(c.extraMs(), 45));
    }
}

// A sample on its way, with the sampling generation it was stamped with.
struct Stamped {
    uint64_t gen;
    int64_t us;
};
// What VideoWorker and JitterBuffer do with them: only those of the
// generation asked for are counted; the others go with them.
static void takeCurrent(std::vector<Stamped>& q, uint64_t gen, std::vector<int64_t>& out) {
    for (const auto& s : q) {
        if (s.gen == gen) out.push_back(s.us);
    }
    q.clear();
}

// The decode queue: a frame keeps the generation it was queued in
// (VideoWorker::pushFrame); its sample comes out when it is decoded.
struct FakeVideo {
    std::vector<Stamped> q;
    void queue(uint64_t gen, const std::vector<int64_t>& us) {
        for (int64_t v : us) q.push_back({gen, v});
    }
    void takeSyncSamples(std::vector<int64_t>& out, uint64_t gen) { takeCurrent(q, gen, out); }
};

// A player as the viewer drives it: the delay set on it, audio that comes
// out baseUs + that delay after its capture (25 packets a take), and
// packets already received that keep the generation they arrived in
// (JitterBuffer).
struct FakePlayer {
    double delayMs = 0;
    int64_t baseUs = 0;
    int setCalls = 0;
    uint64_t gen = 0;
    uint64_t opens = 0;
    std::vector<Stamped> buffered;
    void setSyncDelayMs(double ms) {
        delayMs = ms;
        ++setCalls;
    }
    void setSyncGeneration(uint64_t g) { gen = g; }
    uint64_t deviceOpens() const { return opens; }
    // Packets arriving now, heard at the next take.
    void arrive(const std::vector<int64_t>& us) {
        for (int64_t v : us) buffered.push_back({gen, v});
    }
    void takeSyncSamples(std::vector<int64_t>& out) {
        takeCurrent(buffered, gen, out);
        const auto s = samples(25, baseUs + int64_t(std::llround(delayMs * 1000)));
        out.insert(out.end(), s.begin(), s.end());
    }
};

// 250 ms ticks until a window is done; each queues 15 frames videoUs late
// (in the generation current then, as the viewer's submit hook does).
static Controller::Window runWindow(PlayerSync<FakePlayer>& s, FakeVideo& v, double& nowMs, int64_t videoUs,
                                    int* ticks = nullptr) {
    Controller::Window w;
    bool done = false;
    int n = 0;
    while (!done && n < 20) {
        v.queue(s.generation(), samples(15, videoUs));
        w = s.tick(nowMs, v, done);
        nowMs += 250;
        ++n;
    }
    CHECK(done);
    if (ticks) *ticks = n;
    return w;
}

static void testPlayerRestartSameAddress() {
    Controller c;
    PlayerSync<FakePlayer> s(c);
    FakeVideo v;
    FakePlayer p;  // one object for both players: the allocator gave the address back
    double now = 0;
    s.playerStarted(p);
    CHECK(s.hasPlayer());
    CHECK(p.delayMs == 0 && p.setCalls == 1);
    // Video 80 ms later than audio: the delay goes to 80 on the player.
    Controller::Window w = runWindow(s, v, now, 80000);
    CHECK(w.measured && w.changed);
    CHECK(near(c.extraMs(), 80) && near(p.delayMs, 80));
    w = runWindow(s, v, now, 80000);
    CHECK(w.measured && !w.changed);
    // Stopped and started again: a new player, same address, no delay yet.
    s.playerStopped();
    CHECK(!s.hasPlayer());
    p = FakePlayer{};
    s.playerStarted(p);
    CHECK(near(p.delayMs, 80));  // the controller's delay, at once
    CHECK(near(c.extraMs(), 80));
    w = runWindow(s, v, now, 80000);
    CHECK(w.measured && !w.changed);  // not 80 + 80 (clamped to 150)
    CHECK(near(w.skewMs, 0));
    CHECK(near(c.extraMs(), 80) && near(p.delayMs, 80));
    CHECK(c.changes() == 1);
    // And again, twice in a row: still 80.
    for (int i = 0; i < 2; ++i) {
        s.playerStopped();
        p = FakePlayer{};
        s.playerStarted(p);
        w = runWindow(s, v, now, 80000);
        CHECK(w.measured && !w.changed);
    }
    CHECK(near(c.extraMs(), 80) && near(p.delayMs, 80) && c.changes() == 1);
}

static void testPlayerStopMidWindow() {
    Controller c;
    PlayerSync<FakePlayer> s(c);
    FakeVideo v;
    double now = 0;
    bool done = false;
    {
        FakePlayer a;
        a.baseUs = -300000;  // its audio would read as 300 ms ahead of video
        s.playerStarted(a);
        for (int i = 0; i < 6; ++i) {
            v.queue(s.generation(), samples(15, 0));
            s.tick(now, v, done);
            CHECK(!done);
            now += 250;
        }
        s.playerStopped();
    }
    // No player for 3 s: video samples are not kept, nothing is measured,
    // and the old player's samples do not finish a window.
    for (int i = 0; i < 12; ++i) {
        v.queue(s.generation(), samples(15, 0));
        const Controller::Window w = s.tick(now, v, done);
        CHECK(!w.measured && !w.changed);
        now += 250;
    }
    CHECK(v.q.empty());  // taken all the same
    CHECK(c.extraMs() == 0 && c.measured() == 0);
    // A new player at another address: a full window of its own samples.
    FakePlayer b;
    b.baseUs = -40000;  // audio 40 ms ahead of video
    s.playerStarted(b);
    CHECK(b.delayMs == 0 && b.setCalls == 1);
    int ticks = 0;
    const Controller::Window w = runWindow(s, v, now, 0, &ticks);
    CHECK(ticks == 9);  // 0 to 2000 ms after the start
    CHECK(w.video == 9 * 15 && w.audio == 9 * 25);
    CHECK(w.measured && w.changed);
    CHECK(near(w.skewMs, 40));
    CHECK(near(c.extraMs(), 40) && near(b.delayMs, 40));
    CHECK(b.setCalls == 2);
}

// Pepper's review of #87 r2 (a): video frames still queued for decode when
// the player stops and starts again. A decoder stall left 120 frames in the
// queue (480 ms late by the time they decode), and 30 more were queued
// while there was no player; they decode after the new player started.
static void testQueuedVideoAcrossPlayerRestart() {
    Controller c;
    PlayerSync<FakePlayer> s(c);
    FakeVideo v;
    FakePlayer p;
    double now = 0;
    s.playerStarted(p);
    Controller::Window w = runWindow(s, v, now, 80000);
    CHECK(w.measured && w.changed && near(c.extraMs(), 80));
    v.queue(s.generation(), samples(120, 480000));
    s.playerStopped();
    v.queue(s.generation(), samples(30, 480000));
    p = FakePlayer{};
    s.playerStarted(p);
    CHECK(near(p.delayMs, 80));
    CHECK(v.q.size() == 150);  // still queued
    // The stall clears: the old frames come out at the first take, and the
    // window holds only frames queued after the start.
    int ticks = 0;
    w = runWindow(s, v, now, 80000, &ticks);
    CHECK(ticks == 9);
    CHECK(w.video == 9 * 15 && w.audio == 9 * 25);
    CHECK(w.measured && !w.changed && near(w.skewMs, 0));
    CHECK(near(c.extraMs(), 80) && near(p.delayMs, 80) && c.changes() == 1);
}

// Pepper's review of #87 r2 (b): a reconnect that keeps the same player,
// i.e. a stream reset mid-window. The old stream's samples already in the
// window, its frames still queued and its audio still buffered are all
// dropped (on both sides); the window starts again at the reset with the
// new stream's samples only, so the delay is not corrected again.
static void testStreamResetSamePlayer() {
    Controller c;
    PlayerSync<FakePlayer> s(c);
    FakeVideo v;
    FakePlayer p;
    double now = 0;
    bool done = false;
    s.playerStarted(p);
    Controller::Window w = runWindow(s, v, now, 80000);
    CHECK(w.changed && near(c.extraMs(), 80) && near(p.delayMs, 80));
    const int setCalls = p.setCalls;
    // The old stream goes bad: video 380 ms late for 5 ticks of the window.
    for (int i = 0; i < 5; ++i) {
        v.queue(s.generation(), samples(15, 380000));
        s.tick(now, v, done);
        CHECK(!done);
        now += 250;
    }
    // Still on their way at the reset: old frames and old audio.
    v.queue(s.generation(), samples(60, 380000));
    p.arrive(samples(100, -300000));
    const uint64_t g = s.generation();
    s.streamReset();
    CHECK(s.hasPlayer() && s.generation() != g && p.gen == s.generation());
    int ticks = 0;
    w = runWindow(s, v, now, 80000, &ticks);
    CHECK(ticks == 9);  // a full window from the reset
    CHECK(w.video == 9 * 15 && w.audio == 9 * 25);
    CHECK(w.measured && !w.changed && near(w.skewMs, 0));
    CHECK(near(c.extraMs(), 80) && near(p.delayMs, 80));
    CHECK(p.setCalls == setCalls && c.changes() == 1);
}

// #87 r2: the player opens its audio device again (a default output switch,
// a new output latency). The next tick starts a new generation: the window
// starts again, and audio heard on the old device and frames queued before
// the tick saw the reopen are not counted.
static void testDeviceReopen() {
    Controller c;
    PlayerSync<FakePlayer> s(c);
    FakeVideo v;
    FakePlayer p;
    double now = 0;
    bool done = false;
    s.playerStarted(p);
    for (int i = 0; i < 5; ++i) {
        v.queue(s.generation(), samples(15, 0));
        s.tick(now, v, done);
        CHECK(!done);
        now += 250;
    }
    p.arrive(samples(100, 200000));  // heard on the old device, not taken yet
    ++p.opens;
    p.baseUs = -40000;  // the new device: audio 40 ms ahead of video
    const uint64_t g = s.generation();
    int ticks = 0;
    Controller::Window w = runWindow(s, v, now, 0, &ticks);
    CHECK(s.generation() == g + 1 && p.gen == s.generation());
    CHECK(ticks == 9);
    CHECK(w.video == 8 * 15 && w.audio == 9 * 25);  // the first tick's frames were queued before it
    CHECK(w.measured && w.changed && near(w.skewMs, 40));
    CHECK(near(c.extraMs(), 40) && near(p.delayMs, 40));
    // No reopen: the same generation.
    w = runWindow(s, v, now, 0);
    CHECK(w.measured && !w.changed && s.generation() == g + 1);
}

int main() {
    testMedian();
    testWindowTiming();
    testVideoLate();
    testDeadband();
    testLimits();
    testApplyOff();
    testOffsetCancels();
    testPlayerRestartSameAddress();
    testPlayerStopMidWindow();
    testQueuedVideoAcrossPlayerRestart();
    testStreamResetSamePlayer();
    testDeviceReopen();
    if (gFailures) {
        std::printf("%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("av_sync_test: all passed\n");
    return 0;
}
