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
// 12. (#87 r2, r3) An audio device reopen: the take that comes with the new
//     count counts for nothing and starts a new generation; the next window
//     has none of the old device's audio.
// 13. (#87 r3 item 1) The device opens again after the tick started and
//     before the player's samples are taken: that take, with new-device
//     samples, does not finish the old window or move the delay.
// 14. (#87 r3 item 1) The device opens again after the window's last take
//     and before its delay is set: the player keeps its delay, the
//     controller takes the change back, the new device is measured alone.
// 15. (#87 r3 item 2) A reconnect that keeps the player and whose frame IDs
//     carry on, through the real VideoReceiver wired as the viewer wires it:
//     no stream reset, yet the new media session starts a new generation and
//     the old stream's samples stay out of the new window.
// 16. (#87 r4) An AUTH completes inside the old session's last take, before
//     the player reads the session: that take does not finish the old
//     window or move the delay; the next window is the new session's.
// 17. (#87 r4) An AUTH completes after the old session's last take and
//     before its delay is set: the player keeps its delay, the controller
//     takes the change back, the new session is measured alone.
// 18. (#87 r5) An AUTH comes while the delay is set, before the player's
//     check or between its check and its write: it waits for the session
//     hold and lands after, so the delay is written in the window's session
//     (the one it measured); the new session starts from that delay and its
//     own window measures with it in place.
#include "av_sync.hpp"
#include "video_receiver.hpp"

#include <cmath>
#include <cstdio>
#include <functional>
#include <utility>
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

// The media session tick() is given to read (the viewer reads its UDP
// session generation) and to hold while it sets a delay (#87 r5,
// udptag::SessionRead). A test moves it on as the control thread's AUTH
// does: publish() moves it at once, or, while it is held, when the hold
// ends (a publish waits for the lock the hold keeps).
struct MediaSession {
    explicit MediaSession(uint64_t session = 1) : now(session) {}
    mutable uint64_t now;
    mutable bool held = false;
    mutable uint64_t waiting = 0;               // publishes waiting for the hold
    mutable std::function<void()> beforeHold;  // once, just before the next hold
    uint64_t operator()() const { return now; }
    void publish() const {
        if (held) ++waiting;
        else ++now;
    }
    template <class F>
    auto hold(F&& f) const {
        if (beforeHold) {
            auto g = std::move(beforeHold);
            beforeHold = nullptr;
            g();
        }
        held = true;
        auto r = f();
        held = false;
        now += waiting;
        waiting = 0;
        return r;
    }
};
const MediaSession kSession{};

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
// out baseUs + that delay after its capture (25 packets a take), packets
// already received that keep the generation they arrived in (JitterBuffer),
// and its device opens (AudioPlayer: handed back with each take and each
// new generation, under the lock the samples are taken under), with the
// media session read under the same lock at each take and checked set.
struct FakePlayer {
    double delayMs = 0;
    int64_t baseUs = 0;
    int setCalls = 0;
    uint64_t gen = 0;
    uint64_t opens = 0;
    std::vector<Stamped> buffered;
    std::vector<uint64_t> writeSessions;  // the session each checked delay was written in
    // Run once, first thing in the next take or checked delay set: what the
    // render thread (or the control thread's AUTH) did just before the
    // player's lock was taken; beforeWrite between the set's check and its
    // write.
    std::function<void(FakePlayer&)> beforeTake, beforeSet, beforeWrite;
    void setSyncDelayMs(double ms) {
        delayMs = ms;
        ++setCalls;
    }
    template <class Session>
    bool setSyncDelayMs(double ms, uint64_t o, uint64_t session, Session& current) {
        once(beforeSet);
        if (!SyncStamp{opens, current()}.same(o, session)) return false;  // as AudioPlayer
        once(beforeWrite);
        writeSessions.push_back(current());
        setSyncDelayMs(ms);
        return true;
    }
    uint64_t setSyncGeneration(uint64_t g) {
        gen = g;
        return opens;
    }
    // Packets arriving now, heard at the next take.
    void arrive(const std::vector<int64_t>& us) {
        for (int64_t v : us) buffered.push_back({gen, v});
    }
    template <class Session>
    SyncStamp takeSyncSamples(std::vector<int64_t>& out, Session& current) {
        once(beforeTake);
        takeCurrent(buffered, gen, out);
        const auto s = samples(25, baseUs + int64_t(std::llround(delayMs * 1000)));
        out.insert(out.end(), s.begin(), s.end());
        return {opens, current()};
    }

private:
    void once(std::function<void(FakePlayer&)>& f) {
        if (!f) return;
        auto g = std::move(f);
        f = nullptr;
        g(*this);
    }
};

// 250 ms ticks until a window is done; each queues 15 frames videoUs late
// (in the generation current then, as the viewer's submit hook does).
static Controller::Window runWindow(PlayerSync<FakePlayer>& s, FakeVideo& v, double& nowMs, int64_t videoUs,
                                    int* ticks = nullptr, const MediaSession& session = kSession) {
    Controller::Window w;
    bool done = false;
    int n = 0;
    while (!done && n < 20) {
        v.queue(s.generation(), samples(15, videoUs));
        w = s.tick(nowMs, session, v, done);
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
            s.tick(now, kSession, v, done);
            CHECK(!done);
            now += 250;
        }
        s.playerStopped();
    }
    // No player for 3 s: video samples are not kept, nothing is measured,
    // and the old player's samples do not finish a window.
    for (int i = 0; i < 12; ++i) {
        v.queue(s.generation(), samples(15, 0));
        const Controller::Window w = s.tick(now, kSession, v, done);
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
        s.tick(now, kSession, v, done);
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
// a new output latency). The next take comes with the new count: it counts
// for nothing (#87 r3) and a new generation starts, so the window starts
// again without audio heard on the old device or frames queued before.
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
        s.tick(now, kSession, v, done);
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
    CHECK(w.video == 8 * 15 && w.audio == 8 * 25);  // the first tick's take is dropped whole
    CHECK(w.measured && w.changed && near(w.skewMs, 40));
    CHECK(near(c.extraMs(), 40) && near(p.delayMs, 40));
    // No reopen: the same generation.
    w = runWindow(s, v, now, 0);
    CHECK(w.measured && !w.changed && s.generation() == g + 1);
}

// Pepper's review of #87 r3, item 1: the device opens again after the tick
// started and before the player's samples are taken (r2 read the count at
// the start of the tick and took the samples after). The old device's
// window is all but done: 8 takes with audio and video on time. The 9th
// take's audio was heard on the new device, 80 ms earlier, and there is
// enough of it to move the median; in the old window it read as an 80 ms
// skew and the delay went to 80. That take comes back with the new count:
// it counts for nothing, the delay stays, a new generation starts and the
// next window is the new device's alone.
static void testReopenBetweenCountAndTake() {
    Controller c;
    PlayerSync<FakePlayer> s(c);
    FakeVideo v;
    FakePlayer p;
    double now = 0;
    bool done = false;
    s.playerStarted(p);
    for (int i = 0; i < 8; ++i) {
        v.queue(s.generation(), samples(15, 0));
        s.tick(now, kSession, v, done);
        CHECK(!done);
        now += 250;
    }
    const uint64_t g = s.generation();
    const int setCalls = p.setCalls;
    p.beforeTake = [](FakePlayer& q) {
        ++q.opens;                       // the render thread opened the new device
        q.baseUs = -80000;               // whose audio comes out 80 ms earlier
        q.arrive(samples(250, -80000));  // and pulled these on it
    };
    v.queue(s.generation(), samples(15, 0));
    Controller::Window w = s.tick(now, kSession, v, done);
    now += 250;
    CHECK(!p.beforeTake);  // the reopen did happen inside the take
    CHECK(!done && !w.measured && !w.changed);
    CHECK(c.extraMs() == 0 && c.changes() == 0 && c.measured() == 0);
    CHECK(p.delayMs == 0 && p.setCalls == setCalls);
    CHECK(s.generation() == g + 1 && p.gen == s.generation());
    // The new device's window (it started at the take that was dropped):
    // its own samples only, and the delay moves once, by its skew.
    int ticks = 0;
    w = runWindow(s, v, now, 0, &ticks);
    CHECK(ticks == 8);
    CHECK(w.video == 8 * 15 && w.audio == 8 * 25);
    CHECK(w.measured && w.changed && near(w.skewMs, 80));
    CHECK(near(c.extraMs(), 80) && near(p.delayMs, 80) && c.changes() == 1);
    w = runWindow(s, v, now, 0);
    CHECK(w.measured && !w.changed && near(w.skewMs, 0));
    CHECK(s.generation() == g + 1);
}

// #87 r3 item 1, the delay: the device opens again after the window's last
// take and before its delay is set. The window was the old device's (video
// 80 ms late, audio on time): it is measured, but its 80 ms is not given to
// the new device. The player keeps its delay, the controller takes the
// change back and a new generation starts; the next window measures the new
// device (audio 30 ms earlier on it: 110 ms) and sets that.
static void testReopenBetweenTakeAndSet() {
    Controller c;
    PlayerSync<FakePlayer> s(c);
    FakeVideo v;
    FakePlayer p;
    double now = 0;
    s.playerStarted(p);
    const int setCalls = p.setCalls;
    p.beforeSet = [](FakePlayer& q) {
        ++q.opens;
        q.baseUs = -30000;
    };
    Controller::Window w = runWindow(s, v, now, 80000);
    const uint64_t g = s.generation();
    CHECK(!p.beforeSet);  // the reopen did happen inside the set
    CHECK(w.measured && !w.changed && near(w.skewMs, 80) && w.extraMs == 0);
    CHECK(c.extraMs() == 0 && c.changes() == 0);
    CHECK(p.delayMs == 0 && p.setCalls == setCalls);
    CHECK(p.gen == g);  // a new generation, the player's count taken with it
    int ticks = 0;
    w = runWindow(s, v, now, 80000, &ticks);
    CHECK(ticks == 9);
    CHECK(w.video == 9 * 15 && w.audio == 9 * 25);
    CHECK(w.measured && w.changed && near(w.skewMs, 110));
    CHECK(near(c.extraMs(), 110) && near(p.delayMs, 110) && c.changes() == 1);
    CHECK(s.generation() == g);
}

// A one-packet MR02 frame with a capture time (flag 0x08, 28-byte header).
static std::vector<uint8_t> capturePacket(uint64_t fid, bool key, uint64_t captureUs) {
    std::vector<uint8_t> p{'M', 'R', '0', '2', 1};
    p.push_back(uint8_t((key ? 0x01 : 0x00) | 0x02 | jl::kMr02CaptureTimeFlag));
    for (int i = 7; i >= 0; --i) p.push_back(uint8_t(fid >> (8 * i)));
    const uint16_t payload = 8;
    for (uint16_t x : {uint16_t(0), uint16_t(1), payload}) {
        p.push_back(uint8_t(x >> 8));
        p.push_back(uint8_t(x));
    }
    for (int i = 7; i >= 0; --i) p.push_back(uint8_t(captureUs >> (8 * i)));
    for (uint16_t i = 0; i < payload; ++i) p.push_back(uint8_t(fid + i));
    return p;
}

// Pepper's review of #87 r3, item 2: a reconnect that keeps the player. At
// the new AUTH the host starts the new stream with an IDR, but its sender
// keeps counting frame IDs, so the first new frame follows the last old
// one. The real receiver, wired as the viewer wires it, never resets (the
// IDs never go back) and streamReset never runs; the new media session
// given to tick() starts the new generation. The old stream went bad before
// the reconnect (video 380 ms late) and left frames and audio on their way;
// none of it is in the new session's window, which moves nothing.
static void testReconnectFrameIdsCarryOn() {
    constexpr int64_t kHostAheadUs = 7000000;  // the host's clock, 7 s ahead
    Controller c;
    PlayerSync<FakePlayer> s(c);
    FakeVideo v;
    FakePlayer p;
    p.baseUs = -kHostAheadUs;  // audio on time
    double now = 0;
    int resets = 0;
    uint64_t submitCaptureUs = 0;
    jl::ReceiverHooks h;
    h.captureTime = [&](uint64_t, uint64_t us) { submitCaptureUs = us; };
    h.submit = [&](uint64_t, const std::vector<uint8_t>&, bool, bool) {
        // VideoWorker: the frame, its capture time and the generation it is
        // queued in; the sample is how late its decode returned.
        if (submitCaptureUs) v.queue(s.generation(), {int64_t(now * 1000) - int64_t(submitCaptureUs)});
    };
    h.resetForNewStream = [&] {
        ++resets;
        s.streamReset();
    };
    jl::VideoReceiver r(jl::ReceiverConfig{}, h);
    r.start();  // strict: a reset, then the first keyframe
    const int startResets = resets;
    uint64_t fid = 0;
    // 15 frames videoUs late (the first a keyframe when asked), then a tick.
    const auto tick = [&](uint64_t session, int64_t videoUs, bool key, bool& done) {
        for (int i = 0; i < 15; ++i) {
            const auto pkt = capturePacket(++fid, key && i == 0,
                                           uint64_t(int64_t(now * 1000) + kHostAheadUs - videoUs));
            r.onPacket(pkt.data(), pkt.size(), now, 0);
        }
        const MediaSession m{session};
        const Controller::Window w = s.tick(now, m, v, done);
        now += 250;
        return w;
    };
    s.playerStarted(p);
    bool done = false;
    Controller::Window w;
    for (int i = 0; i < 9; ++i) w = tick(1, 80000, i == 0, done);
    CHECK(done && w.measured && w.changed);
    CHECK(near(c.extraMs(), 80) && near(p.delayMs, 80));
    // The old stream goes bad: video 380 ms late for 5 ticks of the window.
    for (int i = 0; i < 5; ++i) {
        w = tick(1, 380000, false, done);
        CHECK(!done);
    }
    // Still on their way at the reconnect: the old stream's frames and audio.
    v.queue(s.generation(), samples(60, 380000 - kHostAheadUs));
    p.arrive(samples(100, -300000 - kHostAheadUs));
    const uint64_t g = s.generation();
    // The new session: a new IDR, its ID right after the old stream's last.
    const uint64_t lastOld = fid;
    int ticks = 0;
    do {
        w = tick(2, 80000, ticks == 0, done);
        ++ticks;
    } while (!done && ticks < 20);
    CHECK(fid > lastOld && r.stats().streamRestarts == 0 && resets == startResets);
    CHECK(r.stats().framesCaptureTimed == fid);
    CHECK(s.generation() == g + 1 && p.gen == s.generation());
    CHECK(ticks == 9);  // a full window from the first tick in the new session
    CHECK(w.video == 8 * 15 && w.audio == 9 * 25);  // the first tick's frames were queued before it
    CHECK(w.measured && !w.changed && near(w.skewMs, 0));
    CHECK(near(c.extraMs(), 80) && near(p.delayMs, 80) && c.changes() == 1);
}

// Pepper's review of #87 r4, the take: the control thread completes an
// AUTH while a tick runs, same player. The old session's window is all but
// done, video 80 ms late (its change would be 80). The AUTH completes inside
// the window's last take, before the player reads the session under its
// lock: the take comes back with the new session and counts for nothing,
// nothing is measured or moved, a new generation starts and the next window
// is the new session's alone (on time: it moves nothing). Reading the
// session once at the tick start, the old window set 80 ms here and the new
// session kept it.
static void testAuthInsideTake() {
    Controller c;
    PlayerSync<FakePlayer> s(c);
    FakeVideo v;
    FakePlayer p;
    MediaSession auth;
    double now = 0;
    bool done = false;
    s.playerStarted(p);
    for (int i = 0; i < 8; ++i) {
        v.queue(s.generation(), samples(15, 80000));
        s.tick(now, auth, v, done);
        CHECK(!done);
        now += 250;
    }
    const uint64_t g = s.generation();
    const int setCalls = p.setCalls;
    p.beforeTake = [&auth](FakePlayer&) { ++auth.now; };  // the AUTH completes
    v.queue(s.generation(), samples(15, 80000));
    Controller::Window w = s.tick(now, auth, v, done);
    now += 250;
    CHECK(!p.beforeTake);  // the AUTH did complete inside the take
    CHECK(!done && !w.measured && !w.changed);
    CHECK(c.extraMs() == 0 && c.changes() == 0 && c.measured() == 0);
    CHECK(p.delayMs == 0 && p.setCalls == setCalls);
    CHECK(s.generation() == g + 1 && p.gen == s.generation());
    // The new session's window (it started at the take that was dropped).
    int ticks = 0;
    w = runWindow(s, v, now, 0, &ticks, auth);
    CHECK(ticks == 8);
    CHECK(w.video == 8 * 15 && w.audio == 8 * 25);
    CHECK(w.measured && !w.changed && near(w.skewMs, 0));
    CHECK(c.extraMs() == 0 && p.delayMs == 0 && c.changes() == 0);
    CHECK(s.generation() == g + 1);  // the new session was taken in once
}

// Pepper's review of #87 r4, the delay: the AUTH completes after the old
// session's last take and before its delay is set (r5: before the set
// holds the session). The window was the old session's (video 80 ms late):
// it is measured, but its 80 ms is not given to the new session. The
// player keeps its delay, the controller takes the change back and a new
// generation starts in the new session; the next window measures the new
// session (video 30 ms late) and sets that.
static void testAuthBetweenTakeAndSet() {
    Controller c;
    PlayerSync<FakePlayer> s(c);
    FakeVideo v;
    FakePlayer p;
    MediaSession auth;
    double now = 0;
    s.playerStarted(p);
    const int setCalls = p.setCalls;
    auth.beforeHold = [&auth] { auth.publish(); };  // the AUTH completes
    Controller::Window w = runWindow(s, v, now, 80000, nullptr, auth);
    const uint64_t g = s.generation();
    CHECK(!auth.beforeHold && auth.now == 2);  // the AUTH did complete before the set
    CHECK(w.measured && !w.changed && near(w.skewMs, 80) && w.extraMs == 0);
    CHECK(c.extraMs() == 0 && c.changes() == 0);
    CHECK(p.delayMs == 0 && p.setCalls == setCalls);
    CHECK(p.gen == g);  // a new generation, the player's count taken with it
    int ticks = 0;
    w = runWindow(s, v, now, 30000, &ticks, auth);
    CHECK(ticks == 9);
    CHECK(w.video == 9 * 15 && w.audio == 9 * 25);
    CHECK(w.measured && w.changed && near(w.skewMs, 30));
    CHECK(near(c.extraMs(), 30) && near(p.delayMs, 30) && c.changes() == 1);
    CHECK(s.generation() == g);  // the new session was taken in once
}

// Pepper's review of #87 r5: an AUTH comes while the delay is set, after
// the player read the session and before it wrote the delay (r4 read the
// session under the player's lock, but the AUTH publishes it under its own,
// so it landed in between: the old window's 80 ms was written in the new
// session). Also just inside the set, before the check. The set now runs
// with the session held: the AUTH waits and lands when the set is done.
// The window was the old session's and its change is made in it, before
// the new session begins; the new session starts from that delay, as from
// any delay before it (testReconnectFrameIdsCarryOn), and its own window,
// a new generation, measures with it in place: nothing more to move.
static void testAuthInsideSet() {
    for (int at = 0; at < 2; ++at) {  // 0: before the check, 1: after it (Pepper's)
        Controller c;
        PlayerSync<FakePlayer> s(c);
        FakeVideo v;
        FakePlayer p;
        MediaSession auth;
        double now = 0;
        s.playerStarted(p);
        (at ? p.beforeWrite : p.beforeSet) = [&auth](FakePlayer&) { auth.publish(); };  // the AUTH comes
        Controller::Window w = runWindow(s, v, now, 80000, nullptr, auth);
        CHECK(!p.beforeSet && !p.beforeWrite);       // inside the set
        CHECK(auth.now == 2 && auth.waiting == 0);  // and landed when it was done
        CHECK(p.writeSessions == std::vector<uint64_t>{1});  // written in the window's session
        CHECK(w.measured && w.changed && near(w.skewMs, 80));
        CHECK(near(c.extraMs(), 80) && near(p.delayMs, 80) && c.changes() == 1);
        const uint64_t g = s.generation();
        CHECK(p.gen == g);
        // The new session, video still 80 ms late: a new generation at its
        // first tick (whose frames were queued before it), and a window
        // that measures the 80 ms already in place.
        int ticks = 0;
        w = runWindow(s, v, now, 80000, &ticks, auth);
        CHECK(s.generation() == g + 1 && p.gen == s.generation());
        CHECK(ticks == 9);
        CHECK(w.video == 8 * 15 && w.audio == 9 * 25);
        CHECK(w.measured && !w.changed && near(w.skewMs, 0));
        CHECK(near(c.extraMs(), 80) && near(p.delayMs, 80) && c.changes() == 1);
        CHECK(p.writeSessions.size() == 1);
    }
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
    testReopenBetweenCountAndTake();
    testReopenBetweenTakeAndSet();
    testReconnectFrameIdsCarryOn();
    testAuthInsideTake();
    testAuthBetweenTakeAndSet();
    testAuthInsideSet();
    if (gFailures) {
        std::printf("%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("av_sync_test: all passed\n");
    return 0;
}
