#pragma once
#include "../core/net_compat.hpp"
#include "conn_auth.hpp"
#include "host_info.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

struct VideoConfigResult {
    bool negotiated = false;
    bool streamRestarted = false;
    bool hostSupportsHevc = false;
    bool codecFallback = false;
    bool hostSupportsNack = false;  // ACK flag 0x20: host keeps a frame cache and answers MRM1 0x41
    bool hostSupportsAbr = false;   // ACK flag 0x40: host adapts its bitrate to MRM1 0x42 reports
    bool hostSupportsAudio = false; // ACK flag 0x80: host streams MRA1 audio on an MRM1 0x45 request
    std::string codec = "h264";
    uint16_t bitrateMbps = 25;
    uint16_t remoteWidth = 0;
    uint16_t remoteHeight = 0;
    // H2 (Pepper's H2 review, items 1 and 4): an ACK was read, so what
    // kind of host this is is known: hostInfo when the ACK said a HOST_INFO
    // follows (a Windows host; read right there), none for a macOS host.
    bool acked = false;
    std::optional<jl::hostinfo::Info> hostInfo;
};

class ControlChannel {
public:
    // M0 (Mac viewer): sockets through jl::net (core/net_compat.hpp),
    // Winsock on Windows and POSIX on the Mac.
    using Socket = jl::net::Socket;
    static constexpr Socket kNoSocket = jl::net::kInvalidSocket;

    ControlChannel(std::string localIp, std::string remoteIp, uint16_t port)
        : localIp_(std::move(localIp)), remoteIp_(std::move(remoteIp)), port_(port) {}
    ~ControlChannel() {
        stop();
        close();
    }

    void close() {
        if (async_) {
            std::lock_guard<std::mutex> g(async_->m);
            closeSocket(async_->s);
            return;
        }
        closeSocket(s_);
    }

    // Ends background reconnects: cancels a connect or AUTH in progress
    // (shutdown of its socket), drops what is still queued and joins the
    // worker thread. Returns how long the join took, in ms (-1: there was no
    // worker). After this no thread of ours uses a socket, so Winsock may be
    // cleaned up. Safe to call more than once.
    double stop() {
        std::shared_ptr<Async> a = async_;
        if (!a) return -1.0;
        const auto t0 = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> g(a->m);
            a->stopping = true;
            a->cancel = true;  // ends the worker's connect / AUTH waits within 50 ms
            a->stats.dropped += a->queue.size();
            a->queue.clear();
            if (a->pending != kNoSocket) jl::net::shutdownBoth(a->pending);
        }
        a->cv.notify_all();
        if (a->worker.joinable()) a->worker.join();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::lock_guard<std::mutex> g(a->m);
        a->connecting = false;  // a cut-short attempt is over: nothing connects any more
        closeSocket(a->noticeSock);  // r5: handed over for the notice, not read (stopping)
        if (!a->stats.joined) {
            a->stats.joined = true;
            a->stats.joinMs = ms;
        }
        return a->stats.joinMs;
    }

    // Once the session runs: a lost connection is re-made (TCP connect and
    // the connection password, up to a few seconds) on a background thread,
    // so a key or mouse event never waits for it on the UI thread, which
    // also presents the video. Events sent meanwhile wait in a short queue
    // (kQueueMax, kQueueMaxAgeMs) and go out in order once it is back.
    // Startup (ping, video negotiation) stays synchronous.
    //
    // Threads: the send methods, close(), stop() and discardQueuedInput()
    // are called from one thread (the viewer's UI thread). One worker thread
    // per channel makes the connections. Neither holds the shared lock while
    // a socket call runs: the UI sends on the live socket only while no
    // reconnect runs, and the worker connects and flushes on its own socket,
    // handing it over (under the lock) once the queue is empty.
    void setBackgroundReconnect(bool on) {
        if (on == bool(async_)) return;
        if (on) {
            auto a = std::make_shared<Async>();
            a->s = s_;
            s_ = kNoSocket;
            a->pointerSync = pointerSync_.load(std::memory_order_relaxed);
            a->liveness = liveness_.load(std::memory_order_relaxed);
            a->frameShown = frameShown_.load(std::memory_order_relaxed);
            a->liveUdp = udp_;  // r15: the start-up connection's session
            // H2 r10 (Pepper's review of f919167, item 1): the start-up
            // connection gets a liveness ping as it is adopted, before the
            // UI thread can send any input on it (viewer.cpp pumps messages
            // before its first livenessTick). Its first frame was the
            // start-up ping, so this one counts. Nothing else uses the
            // socket yet; a failed send hands it over like any live send.
            bool lost = false;
            if (a->liveness && a->s != kNoSocket) {
                if (sendAllOn(a->s, livenessPings(1))) {
                    ++a->stats.livenessPings;
                    a->lastLivenessPing = std::chrono::steady_clock::now();
                } else {
                    lost = true;
                }
            }
            if (lost) handOverForNoticeLocked(*a, a->s);  // no worker yet: nothing else holds a
            a->worker = std::thread(workerLoop, a, localIp_, remoteIp_, port_, ioTimeoutMs_, authChannel_);
            async_ = std::move(a);
        } else {
            stop();
            std::shared_ptr<Async> a = std::move(async_);
            std::lock_guard<std::mutex> g(a->m);
            closeSocket(a->s);
            pointerSync_.store(a->pointerSync, std::memory_order_relaxed);
            liveness_.store(a->liveness, std::memory_order_relaxed);
            frameShown_.store(a->frameShown, std::memory_order_relaxed);
        }
    }

    struct ReconnectStats {
        uint64_t reconnects = 0;   // background reconnects that succeeded
        uint64_t queued = 0;       // events that waited for one
        uint64_t flushed = 0;      // of those, sent once connected
        uint64_t dropped = 0;      // too old, queue full, discarded, or the attempt halted
        uint64_t discarded = 0;    // of those, dropped because the viewer lost focus
        uint64_t positioned = 0;   // queued clicks given their pointer position
        uint64_t flushWaits = 0;   // r5: flush found the send buffer full and let the lock go
        uint64_t noChallengeRetries = 0;  // r5: background NoChallenge, tried again on this channel
        uint64_t paused = 0;       // r5: those retries ran out (input dropped until a fresh key press)
        uint64_t released = 0;     // r6: key/button ups sent for downs the Mac had when focus left
        uint64_t swallowed = 0;    // r6: later ups for those, not sent again
        uint64_t pausedDrops = 0;  // r6: events dropped while paused (moves, auto-repeat...)
        uint64_t resumes = 0;      // r6: fresh key presses that ended a pause
        uint64_t owedOnDrop = 0;   // r7: ups dropped unsent while the Mac had their down: sent later instead
        uint64_t positionsSkipped = 0;  // r7: click positions left out with a button up not sent again
        uint64_t cancelledInFlight = 0;  // r8: downs taken by the worker, not sent yet, whose up was dropped
        uint64_t owedBeforeInput = 0;    // r9: owed releases sent ahead of an item the worker had taken, before it went out
        uint64_t noticeReads = 0;        // r5: failed live connections handed to the worker for the notice
        uint64_t renegotiations = 0;     // r5: background VIDEO_CONFIG exchanges that got an ACK
        uint64_t renegotiateFailures = 0;  // r5: those without one (connection closed, tried again)
        uint64_t livenessPings = 0;      // H2 r9: liveness pings sent (UI thread, and two per new connection)
        uint64_t pongs = 0;              // H2 r9: their pongs, read and dropped
        uint64_t pointerBinds = 0;       // H2 r9: MRM1 sockets named to the host (0x27 then 0x24)
        uint64_t framesShown = 0;        // H7b: FRAME_SHOWN sent (UI thread)
        bool pausedNow = false;    // r6: paused right now
        bool live = false;         // r14: a connection is up right now
        bool connecting = false;
        bool joined = false;       // stop() joined the worker
        double joinMs = 0.0;
    };

    // The viewer lost focus: input still waiting for a reconnect is stale
    // (the user is elsewhere) and must not reach the Mac later. That covers
    // the queue and an event the worker already took from it but has not
    // put on the wire yet: the generation moves on under the lock, and the
    // worker checks it and starts the send under the same lock (r5,
    // flushOneLocked), so there is no moment in between.
    // r6 (Pepper's r5 review, item 1): a key or mouse button whose down
    // already reached the Mac is released, never left held. Its up is owed:
    // sent now when the connection is live, otherwise first thing after the
    // reconnect, before any other input. A down that never went out is
    // dropped with its up: an up that arrives after the focus change (a
    // WM_KEYUP still in the message queue) is not sent either. A later up
    // for a released key (the viewer's own focus-loss cleanup, or a
    // WM_KEYUP) is not sent a second time.
    // Returns how many queued events were dropped; one cancelled in flight
    // is counted in stats.discarded when the worker drops it.
    size_t discardQueuedInput() {
        if (!async_) return 0;
        std::shared_ptr<Async> a = async_;
        // Said before taking the lock, so a worker flushing item after item
        // (lock held from one send to the next pop) lets this in first.
        ++a->discardWaiting;
        std::unique_lock<std::mutex> g(a->m);
        const size_t n = a->queue.size();
        for (const auto& q : a->queue) dropItemLocked(*a, q.bytes);
        a->queue.clear();
        ++a->generation;
        a->stats.dropped += n;
        a->stats.discarded += n;
        for (const uint16_t k : a->keysDown) { a->owedKeys.insert(k); a->swallowKeys.insert(k); }
        a->keysDown.clear();
        for (const auto& b : a->buttonsDown) { a->owedButtons[b.first] = b.second; a->swallowButtons.insert(b.first); }
        a->buttonsDown.clear();
        --a->discardWaiting;
        // Live and no reconnect running: only this (UI) thread sends on a->s.
        if (a->connecting || a->s == kNoSocket || !hasOwedLocked(*a)) return n;
        const Socket live = a->s;
        const Owed owed = takeOwedLocked(*a);
        bool failNow = false;  // tests (r3)
        if (a->failLiveSends > 0) { --a->failLiveSends; failNow = true; }
        g.unlock();
        if (!failNow && sendAllOn(live, owed.bytes)) {
            g.lock();
            a->stats.released += owed.count;
            return n;
        }
        // r3 (item 1): same as sendQueued: a notice still arriving is read
        // before the close, so no reconnect takes the session back. r5: by
        // the worker (handOverForNoticeLocked), not here on the UI thread.
        g.lock();
        restoreOwedLocked(*a, owed);
        handOverForNoticeLocked(*a, live);  // the next event reconnects and sends them first
        return n;
    }

    // r6 (Pepper's r5 review, item 2): after the background retries ran out
    // control stays paused: pointer moves, auto-repeat and other events are
    // dropped and start nothing. Only a fresh key press (WM_KEYDOWN with
    // lParam bit 30 clear, see isFreshKeyDown) gives a new budget; the
    // viewer calls this before sending that key. True when it ended a pause.
    bool resumeOnUserKey() {
        if (!async_) return false;
        std::lock_guard<std::mutex> g(async_->m);
        if (!async_->paused) return false;
        async_->paused = false;
        async_->resume = true;  // the worker resets its NoChallengeRetry
        async_->nextTry = {};
        ++async_->stats.resumes;
        return true;
    }
    // r2 (Pepper's PR-C review, item 5): a read-only view (--no-control)
    // sends no input, and input is what normally asks the worker for a
    // reconnect. Called every 250 ms by such a viewer: when the connection
    // is gone and no attempt runs, start one (same gap as an input event),
    // so the Mac keeps an authenticated session and keeps sending video.
    // Nothing when the attempt halted (wrong password, replaced...) or the
    // NoChallenge retries ran out (paused). True when it started one.
    bool keepSession() {
        if (!async_) return false;
        std::lock_guard<std::mutex> g(async_->m);
        Async& a = *async_;
        if (a.stopping || a.connecting || a.paused || a.s != kNoSocket) return false;
        if (!jl::auth::mayConnect()) return false;
        const auto now = std::chrono::steady_clock::now();
        if (now < a.nextTry) return false;
        a.connecting = true;
        a.wake = true;
        a.cv.notify_all();
        return true;
    }

    // WM_KEYDOWN / WM_SYSKEYDOWN lParam: bit 30 is set on auto-repeat.
    static constexpr bool isFreshKeyDown(uint64_t lParam) { return (lParam & (uint64_t(1) << 30)) == 0; }

    // Tests: runs on the worker after it took an event from the queue and
    // before the generation check and send (nullptr: none).
    void setBeforeFlushSendForTest(std::function<void()> fn) {
        if (!async_) return;
        std::lock_guard<std::mutex> g(async_->m);
        async_->beforeFlushSend = std::move(fn);
    }
    // Tests (r5): runs on the worker under the lock, after the generation
    // check passed and right before send() (the commit point).
    void setAtCommitForTest(std::function<void()> fn) {
        if (!async_) return;
        std::lock_guard<std::mutex> g(async_->m);
        async_->atCommit = std::move(fn);
    }
    // Tests (r5): the next `n` sends of the flush find the send buffer full
    // (nothing written); `gap` runs each time in the gap, without the lock,
    // where the worker waits for room before checking again.
    void setFlushWouldBlockForTest(int n, std::function<void()> gap) {
        if (!async_) return;
        std::lock_guard<std::mutex> g(async_->m);
        async_->forceWouldBlock = n;
        async_->flushGap = std::move(gap);
    }
    // Tests (r3): the next `n` sends on the live socket from the UI thread
    // (sendQueued, discardQueuedInput) fail as if the Mac had reset it.
    void setFailLiveSendsForTest(int n) {
        if (!async_) return;
        std::lock_guard<std::mutex> g(async_->m);
        async_->failLiveSends = n;
    }

    // The pointer position (MRC1 0x24 units) the viewer last showed the
    // Mac, by UDP or TCP. A click that has to wait for a reconnect is
    // queued right after this position, so it lands where it was made,
    // not wherever the Mac cursor is when the queue is flushed.
    // H2: `seq` is the MRM1 seq of the UDP datagram that carried it and
    // `port` the local port of the UDP socket that sent it (both 0: sent
    // by TCP). Each new UDP socket starts its seq over, so the host needs
    // both to know which moves are older (Pepper's review of 8f8a33b, item
    // 5a).
    void notePointer(uint16_t nx, uint16_t ny, uint32_t seq = 0, uint16_t port = 0) {
        lastPointer_.store((uint64_t(1) << 32) | (uint64_t(nx) << 16) | uint64_t(ny), std::memory_order_relaxed);
        lastPointerUdp_.store((uint64_t(port) << 32) | seq, std::memory_order_relaxed);
    }
    // H2 (Pepper's H2 review, item 5): the host takes MRC1 0x27
    // POINTER_SYNC (HOST_INFO cap 0x20, a Windows host). Each button frame
    // then goes behind one, in the same write: the position the viewer
    // last showed, the seq of its datagram and that socket's port. The host
    // moves there before the button and drops older moves of that socket
    // still in flight by UDP, so a press and its release land where they
    // were made even when the moves are late or lost. Off (a macOS host):
    // as before.
    // The channel sets this itself from every VIDEO_CONFIG ACK it reads,
    // the start-up one (negotiateVideo) and each renegotiation's on the
    // worker, before that connection's queue is flushed (Pepper's review of
    // 8f8a33b, item 5b). A queued click keeps its 0x24 position and gets the
    // 0x27 only when it goes out (flushOneLocked), from what the ACK of
    // that connection said. setPointerSync: the session start and tests.
    void setPointerSync(bool on) {
        if (!async_) {
            pointerSync_.store(on, std::memory_order_relaxed);
            return;
        }
        std::lock_guard<std::mutex> g(async_->m);
        async_->pointerSync = on;
    }
    bool pointerSync() const {
        if (!async_) return pointerSync_.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> g(async_->m);
        return async_->pointerSync;
    }
    // H2 r9 (Pepper's review of 0d74abe, item 1): liveness pings, on for a
    // Windows host (jl::hostinfo::livenessFor). Set like POINTER_SYNC, from
    // every ACK the channel reads; setLiveness: tests.
    void setLiveness(bool on) {
        if (!async_) {
            liveness_.store(on, std::memory_order_relaxed);
            return;
        }
        std::lock_guard<std::mutex> g(async_->m);
        async_->liveness = on;
    }
    bool liveness() const {
        if (!async_) return liveness_.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> g(async_->m);
        return async_->liveness;
    }

    // H2 r9 (Pepper's review of 0d74abe, item 1): a hung viewer app keeps
    // its TCP connection up (its OS answers keep-alive), so a Windows host
    // cannot tell it from a live one by TCP and would keep its keys down.
    // So the viewer's UI thread, the one that sends input, calls this from
    // its loop (viewer.cpp sendKeepAlives, which the modal-loop tick runs
    // too), and it sends the existing MRC1 ping (0x01) on the live control
    // connection every kLivenessPingMs. The host lets go of what this
    // viewer holds once they stop (host_protocol.hpp kLivenessTimeoutMs,
    // 5 s: five missed pings). Never from another thread: a ping says the
    // input thread runs. Only with liveness on (a Windows host; a macOS
    // host gets none). Nothing while a reconnect runs or input waits for
    // one (the worker pings a new connection itself before its input), and
    // never queued. Its pong is read and dropped by pollHostNotice. True
    // when one went out.
    static constexpr int kLivenessPingMs = 1000;
    bool livenessTick(std::chrono::steady_clock::time_point now) {
        std::shared_ptr<Async> a = async_;
        if (!a) return false;
        Socket live = kNoSocket;
        bool failNow = false;  // tests
        {
            std::lock_guard<std::mutex> g(a->m);
            if (!a->liveness || a->stopping || a->connecting || !a->queue.empty() || a->s == kNoSocket)
                return false;
            if (now - a->lastLivenessPing < std::chrono::milliseconds(kLivenessPingMs)) return false;
            live = a->s;
            a->lastLivenessPing = now;
            if (a->failLiveSends > 0) { --a->failLiveSends; failNow = true; }
        }
        if (!failNow && sendAllOn(live, livenessPings(1))) {
            std::lock_guard<std::mutex> g(a->m);
            ++a->stats.livenessPings;
            return true;
        }
        // As a failed input send: the worker reads a notice still arriving
        // and closes it; the next input reconnects.
        std::lock_guard<std::mutex> g(a->m);
        handOverForNoticeLocked(*a, live);
        return false;
    }

    // H7b (review of #106 r1, item 2): a Windows host with HOST_INFO cap
    // 0x40 lets input onto a desktop it has just switched to (a UAC prompt,
    // the sign-in screen) only once this viewer has shown a frame of it.
    // Set like liveness, from every ACK the channel reads; setFrameShown:
    // tests.
    void setFrameShown(bool on) {
        if (!async_) {
            frameShown_.store(on, std::memory_order_relaxed);
            return;
        }
        std::lock_guard<std::mutex> g(async_->m);
        async_->frameShown = on;
    }
    bool frameShown() const {
        if (!async_) return frameShown_.load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> g(async_->m);
        return async_->frameShown;
    }
    // The UI thread, the one that sends input, calls this from its loop
    // with the MR02 frame id of the newest frame on screen (0: none yet)
    // and the UDP session its first datagram was checked against
    // (jl::udptag::View::open, carried by the receiver to the present). It
    // sends MRC1 0x28 FRAME_SHOWN [frame id BE64] on the live control
    // connection when that frame's session is the one this connection is
    // bound to and either the connection is new or the frame differs from
    // the one last told (jl::hostinfo::frameShownDue), at most every
    // kFrameShownGapMs. Each connection is bound, as it goes live, to the
    // UDP session its AUTH published (its key), or to a new one published
    // then (no password: jl::udptag::publishEpoch), never to one read
    // afterwards, so a frame checked against an earlier connection's
    // session is never told, even when its id matches one the host sent
    // since and even when the reconnect completed between its check and
    // the receiver taking it: a restarted host numbers its frames from 1
    // again (review of #106 r13 item 1, r15). On the same connection as
    // keys and clicks, from the same thread: what was sent before reaches
    // the host before it. Never queued, and not while a reconnect runs or
    // input waits for one (the next tick tells the new connection). Not
    // input: sentEvents() does not count it. True when one went out.
    static constexpr int kFrameShownGapMs = 50;
    bool frameShownTick(std::chrono::steady_clock::time_point now, uint64_t shownFid, uint64_t shownGen) {
        std::shared_ptr<Async> a = async_;
        if (!a || shownFid == 0) return false;
        Socket live = kNoSocket;
        bool failNow = false;  // tests
        {
            std::lock_guard<std::mutex> g(a->m);
            if (!a->frameShown || a->stopping || a->connecting || !a->queue.empty() || a->s == kNoSocket)
                return false;
            if (!jl::hostinfo::frameShownDue(shownFid, shownGen, a->liveUdp, a->shownFid, a->shownGen)) return false;
            if (now - a->lastFrameShown < std::chrono::milliseconds(kFrameShownGapMs)) return false;
            live = a->s;
            a->shownFid = shownFid;
            a->shownGen = a->liveUdp;
            a->lastFrameShown = now;
            if (a->failLiveSends > 0) { --a->failLiveSends; failNow = true; }
        }
        if (!failNow && sendAllOn(live, packet(jl::hostinfo::kFrameShownType, jl::hostinfo::frameShownPayload(shownFid)))) {
            std::lock_guard<std::mutex> g(a->m);
            ++a->stats.framesShown;
            return true;
        }
        // As a failed input send: the worker reads a notice still arriving
        // and closes it; the next input reconnects.
        std::lock_guard<std::mutex> g(a->m);
        handOverForNoticeLocked(*a, live);
        return false;
    }
    // H2 r9 (Pepper's review of 0d74abe, item 2): a Windows host takes MRM1
    // pointer moves only from its input owner's own UDP socket, the one a
    // POINTER_SYNC (0x27) on the owner's control connection named; until
    // then it drops them. viewer.cpp calls this for each move it sent by
    // UDP (seq: that datagram's MRM1 seq, port: the UDP socket's local
    // port). It notes the position (notePointer) and, with POINTER_SYNC on,
    // names the socket on the live connection once, when the connection or
    // the port is new: 0x27 with this move (position, seq, port), then 0x24
    // at the same position, since a 0x27 waits on the host for the next
    // input frame. It is input like a key: the host makes this connection
    // the owner (the newer connection wins). Not while a reconnect runs or
    // input waits for one, nor while ups are owed: a later move does it,
    // and a click carries its 0x27 anyway. No live connection and none
    // being made: a reconnect is asked for (keepSession), since without
    // one the host moves nothing. True when the 0x27 went out.
    bool notePointerUdp(uint16_t nx, uint16_t ny, uint32_t seq, uint16_t port) {
        notePointer(nx, ny, seq, port);
        std::shared_ptr<Async> a = async_;
        if (!a || !port) return false;
        enum class Need { None, Bind, Connect };
        const auto need = [&] {
            if (!a->pointerSync || a->stopping || a->connecting || !a->queue.empty()) return Need::None;
            if (a->s == kNoSocket) return Need::Connect;
            if (hasOwedLocked(*a) || (a->boundGen == a->liveGen && a->boundPort == port)) return Need::None;
            return Need::Bind;
        };
        Need n;
        {
            std::lock_guard<std::mutex> g(a->m);
            n = need();
        }
        if (n == Need::Connect) keepSession();
        if (n != Need::Bind) return false;
        pollHostNotice();  // as sendQueued: a "replaced" notice ends the attempt first
        Socket live = kNoSocket;
        bool failNow = false;  // tests
        {
            std::lock_guard<std::mutex> g(a->m);
            if (need() != Need::Bind) return false;
            live = a->s;
            a->boundGen = a->liveGen;
            a->boundPort = port;
            if (a->failLiveSends > 0) { --a->failLiveSends; failNow = true; }
        }
        const std::vector<uint8_t> pos =
            packet(0x24, {uint8_t(nx >> 8), uint8_t(nx), uint8_t(ny >> 8), uint8_t(ny)});
        std::vector<uint8_t> wire = withPointerSync(pos, (uint64_t(port) << 32) | seq);
        wire.insert(wire.end(), pos.begin(), pos.end());
        if (!failNow && sendAllOn(live, wire)) {
            std::lock_guard<std::mutex> g(a->m);
            ++a->stats.pointerBinds;
            return true;
        }
        std::lock_guard<std::mutex> g(a->m);
        handOverForNoticeLocked(*a, live);  // the next connection is named afresh (liveGen)
        return false;
    }
    ReconnectStats reconnectStats() const {
        if (!async_) return {};
        std::lock_guard<std::mutex> g(async_->m);
        ReconnectStats r = async_->stats;
        r.connecting = async_->connecting;
        r.pausedNow = async_->paused;
        r.live = async_->s != kNoSocket;
        return r;
    }

    static constexpr size_t kQueueMax = 256;
    static constexpr int kQueueMaxAgeMs = 3000;
    static constexpr int kRetryGapMs = 250;
    // r5: a queued item that cannot start going out within this long (send
    // buffer full the whole time) ends the flush as a failed connection.
    static constexpr int kFlushSendTimeoutMs = 2000;

    bool ping(double* rttMs = nullptr) {
        const uint32_t seq = 0x4d523031;
        std::vector<uint8_t> p{
            uint8_t(seq >> 24), uint8_t(seq >> 16), uint8_t(seq >> 8), uint8_t(seq)};
        auto t0 = std::chrono::steady_clock::now();
        if (!sendPacket(0x01, p)) return false;
        uint8_t h[8]{};
        if (!recvExact(h, sizeof(h))) { close(); return false; }
        uint16_t len = uint16_t((uint16_t(h[6]) << 8) | h[7]);
        std::vector<uint8_t> reply(len);
        if (len && !recvExact(reply.data(), len)) { close(); return false; }
        bool ok = h[0]=='M' && h[1]=='R' && h[2]=='C' && h[3]=='1' && h[4]==1 && h[5]==0x02 && reply==p;
        if (ok && rttMs) {
            *rttMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-t0).count();
        }
        if (!ok) close();
        return ok;
    }

    bool sendKey(bool down, uint16_t semantic) {
        return sendPacketRetry(0x10, {uint8_t(down ? 1 : 0), uint8_t(semantic >> 8), uint8_t(semantic)});
    }

    bool sendMouseMove(int16_t dx, int16_t dy) {
        std::vector<uint8_t> p;
        putI16(p, dx); putI16(p, dy);
        return sendPacketRetry(0x20, p);
    }

    bool sendMouseMoveAbsolute(uint16_t x, uint16_t y) {
        std::vector<uint8_t> p;
        putU16(p, x); putU16(p, y);
        return sendPacketRetry(0x23, p);
    }

    bool sendMouseMoveNormalized(uint16_t nx, uint16_t ny) {
        std::vector<uint8_t> p;
        putU16(p, nx); putU16(p, ny);
        return sendPacketRetry(0x24, p);
    }

    bool sendMouseButton(uint8_t button, bool down) {
        return sendPacketRetry(0x21, {button, uint8_t(down ? 1 : 0)});
    }

    bool sendMouseButtonExtended(uint8_t button, bool down, uint8_t clickCount) {
        return sendPacketRetry(0x25, {button, uint8_t(down ? 1 : 0), clickCount});
    }

    bool sendScroll(int16_t dx, int16_t dy) {
        std::vector<uint8_t> p;
        putI16(p, dx); putI16(p, dy);
        return sendPacketRetry(0x22, p);
    }

    // FORCE_QUIT_OPEN, empty payload: the host opens the Mac's Force Quit
    // Applications window (Apple menu > Force Quit, through Accessibility).
    static constexpr uint8_t kForceQuitOpenType = 0x60;
    bool sendForceQuitOpen() {
        return sendPacketRetry(kForceQuitOpenType, {});
    }

    void setIoTimeoutMs(uint32_t timeoutMs) {
        ioTimeoutMs_ = timeoutMs ? timeoutMs : 1;
        std::unique_lock<std::mutex> g;
        Socket* sp = &s_;
        if (async_) { g = std::unique_lock<std::mutex>(async_->m); sp = &async_->s; }
        if (*sp != kNoSocket) {
            jl::net::setSendTimeoutMs(*sp, ioTimeoutMs_);
            jl::net::setRecvTimeoutMs(*sp, ioTimeoutMs_);
        }
    }

    // The MRC1 0x40 VIDEO_CONFIG payload; empty for an unknown codec.
    static std::vector<uint8_t> videoConfigPayload(const std::string& requestedCodec, bool clientH264, bool clientHevc,
                                                   uint16_t requestedBitrateMbps, bool clientAudio) {
        uint8_t codec = 0;
        if (requestedCodec == "h264") codec = 1;
        else if (requestedCodec == "hevc") codec = 2;
        else if (requestedCodec != "auto") return {};

        uint8_t caps = 0;
        if (clientH264) caps |= 0x01;
        if (clientHevc) caps |= 0x02;
        // 0x04: this viewer wants audio. Informational for the host log; the
        // audio itself starts with MRM1 0x45 on the video process.
        if (clientAudio) caps |= 0x04;
        // H2: this viewer reads a HOST_INFO behind the ACK (a Windows host
        // sends one only when asked; the macOS host ignores the bit).
        caps |= jl::hostinfo::kViewerCapHostInfo;
        // H7b: this viewer sends MRC1 0x28 FRAME_SHOWN to a host whose
        // HOST_INFO has kCapFrameShown (frameShownTick); others ignore the bit.
        caps |= jl::hostinfo::kViewerCapFrameShown;
        // 2026-11-30: this viewer reads MR02 capture times (A/V sync); a
        // host that does not know the bit ignores it.
        caps |= jl::hostinfo::kViewerCapCaptureTime;
        return {1, codec, caps, 0, uint8_t(requestedBitrateMbps >> 8), uint8_t(requestedBitrateMbps)};
    }

    // One VIDEO_CONFIG exchange on a blocking socket: sends the request,
    // reads the ACK and fills `result`. Ok: an ACK came (result.negotiated
    // false when the Mac refused the config; the connection is still good).
    // Failed: no ACK (the caller closes the socket). Replaced (PR-C r5): the
    // Mac sent the "replaced" notice in place of the ACK. Shared by the
    // start-up negotiation (UI thread) and the background renegotiation
    // after each reconnect (worker, r5). `cancel` (the worker's, set by
    // stop()): the ACK is awaited in 50 ms slices so stop() ends the wait at
    // once; Winsock's shutdown() does not wake a recv() blocked in another
    // thread.
    enum class VideoExchange { Ok, Failed, Replaced };
    static VideoExchange exchangeVideoConfig(Socket s, uint32_t ioTimeoutMs, const std::vector<uint8_t>& payload,
                                             bool clientHevc, VideoConfigResult& result,
                                             const std::atomic<bool>* cancel = nullptr) {
        const uint16_t n = static_cast<uint16_t>(payload.size());
        std::vector<uint8_t> b{'M', 'R', 'C', '1', 1, 0x40, uint8_t(n >> 8), uint8_t(n)};
        b.insert(b.end(), payload.begin(), payload.end());
        if (!sendAllOn(s, b)) return VideoExchange::Failed;

        // Applying a new video configuration can synchronously stop the old
        // Host before ACK so the client never feeds old-codec packets into a
        // newly selected decoder. Allow more time than the low-latency input
        // path's normal 100 ms receive timeout for this one control exchange.
        const uint32_t configTimeoutMs = std::max<uint32_t>(1500, ioTimeoutMs);
        jl::net::setRecvTimeoutMs(s, configTimeoutMs);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(configTimeoutMs);
        auto recvAck = [&](uint8_t* p, size_t count) {
            return cancel ? recvExactCancellable(s, p, count, deadline, *cancel) : recvExactOn(s, p, count);
        };
        uint8_t h[8]{};
        if (!recvAck(h, sizeof(h))) return VideoExchange::Failed;
        uint16_t len = uint16_t((uint16_t(h[6]) << 8) | h[7]);
        std::vector<uint8_t> reply(len);
        if (len && !recvAck(reply.data(), len)) return VideoExchange::Failed;
        if (len == 1) {
            uint8_t frame[kHostNoticeBytes]{};
            std::copy(h, h + 8, frame);
            frame[8] = reply[0];
            if (isReplacedNotice(frame, kHostNoticeBytes)) return VideoExchange::Replaced;
        }
        // H2: an 11-byte ACK only when this request asked for HOST_INFO.
        const bool askedHostInfo = payload.size() > 2 && (payload[2] & jl::hostinfo::kViewerCapHostInfo) != 0;
        if (!(h[0]=='M' && h[1]=='R' && h[2]=='C' && h[3]=='1' &&
              h[4]==1 && h[5]==0x41 &&
              (reply.size()==6 || reply.size()==10 || (reply.size()==11 && askedHostInfo)) && reply[0]==1)) {
            return VideoExchange::Failed;
        }
        // H2 (Pepper's H2 review, item 1): the ACK says whether one
        // HOST_INFO follows (sent in the same write), so it is read here,
        // whole, and nothing is left on the socket for later reads to trip
        // over. Not a HOST_INFO frame where one was promised: no ACK.
        // Pepper's review of 8f8a33b, item 4b: neither is one whose payload
        // does not decode (a bad format byte, a version longer than the
        // payload). The ACK promised to say what the host is; taking it
        // without that would leave the viewer on the Mac keymap.
        if (reply.size() == 11 && (reply[10] & jl::hostinfo::kAckExtHostInfo)) {
            uint8_t ih[jl::hostinfo::kHeaderBytes]{};
            if (!recvAck(ih, sizeof(ih)) || !jl::hostinfo::isFramePrefix(ih, sizeof(ih))) return VideoExchange::Failed;
            const size_t ilen = (size_t(ih[6]) << 8) | ih[7];
            std::vector<uint8_t> ip(ilen);
            if (!recvAck(ip.data(), ilen)) return VideoExchange::Failed;
            result.hostInfo = jl::hostinfo::decode(ip.data(), ilen);
            if (!result.hostInfo) return VideoExchange::Failed;
        }
        result.acked = true;
        jl::net::setRecvTimeoutMs(s, ioTimeoutMs);

        const uint8_t status = reply[1];
        const uint8_t selected = reply[2];
        const uint8_t flags = reply[3];
        const uint16_t bitrate = uint16_t((uint16_t(reply[4]) << 8) | reply[5]);
        if (status != 0 || (selected != 1 && selected != 2) ||
            (selected == 2 && !clientHevc)) {
            return VideoExchange::Ok;
        }

        result.negotiated = true;
        result.streamRestarted = (flags & 0x01) != 0;
        result.hostSupportsHevc = (flags & 0x02) != 0;
        result.codecFallback = (flags & 0x04) != 0;
        result.hostSupportsNack = (flags & 0x20) != 0;
        result.hostSupportsAbr = (flags & 0x40) != 0;
        result.hostSupportsAudio = (flags & 0x80) != 0;
        result.codec = selected == 2 ? "hevc" : "h264";
        result.bitrateMbps = bitrate;
        if (reply.size() >= 10 && (flags & 0x08) != 0) {
            result.remoteWidth = uint16_t((uint16_t(reply[6]) << 8) | reply[7]);
            result.remoteHeight = uint16_t((uint16_t(reply[8]) << 8) | reply[9]);
        }
        return VideoExchange::Ok;
    }

    VideoConfigResult negotiateVideo(
        const std::string& requestedCodec,
        bool clientH264,
        bool clientHevc,
        uint16_t requestedBitrateMbps,
        bool clientAudio = false) {
        VideoConfigResult result;
        const auto payload = videoConfigPayload(requestedCodec, clientH264, clientHevc, requestedBitrateMbps, clientAudio);
        if (payload.empty()) return result;
        if (!ensureConnected()) return result;
        const VideoExchange x = exchangeVideoConfig(s_, ioTimeoutMs_, payload, clientHevc, result);
        if (x == VideoExchange::Replaced) {
            if (auto c = jl::auth::current()) c->hostReplaced(authChannel_);
        }
        if (x != VideoExchange::Ok) {
            close();
        } else {
            setPointerSync(jl::hostinfo::pointerSyncFor(result.hostInfo));  // item 5b
            setLiveness(jl::hostinfo::livenessFor(result.hostInfo));        // H2 r9, item 1
            setFrameShown(jl::hostinfo::frameShownFor(result.hostInfo));    // H7b
        }
        return result;
    }

    // PR-C r5 (Pepper's r4 review, item 3): a read-only view (--no-control)
    // renegotiates the video configuration on every new control session,
    // not only the first. The worker runs the exchange on each connection a
    // background reconnect made, right after AUTH and before the connection
    // goes live, so the UI thread never waits for the ACK. The request names
    // what the session already runs (codec, bitrate), so the Mac does not
    // restart the stream; the ACK says again what the Mac offers now (audio,
    // 0x80). takeRenegotiated() hands the newest answer to the UI thread.
    // An exchange without an ACK closes that connection and the next
    // keepSession tries again (renegotiating again); a "replaced" notice in
    // place of the ACK halts the attempt.
    void setRenegotiateOnReconnect(const std::string& codec, bool clientH264, bool clientHevc,
                                   uint16_t bitrateMbps, bool clientAudio) {
        if (!async_) return;
        std::lock_guard<std::mutex> g(async_->m);
        async_->renegotiate = videoConfigPayload(codec, clientH264, clientHevc, bitrateMbps, clientAudio);
        async_->renegotiateHevc = clientHevc;
    }
    // UI thread: the answer of the latest background renegotiation, once.
    std::optional<VideoConfigResult> takeRenegotiated() {
        if (!async_) return std::nullopt;
        std::lock_guard<std::mutex> g(async_->m);
        return std::exchange(async_->renegotiated, std::nullopt);
    }
    // H2 (Pepper's H2 review, item 4): an interactive viewer whose
    // start-up exchange got no ACK renegotiates on the next connection only
    // to learn what kind of host it is; once it knows, it stops.
    void clearRenegotiateOnReconnect() {
        if (!async_) return;
        std::lock_guard<std::mutex> g(async_->m);
        async_->renegotiate.clear();
    }
    // Tests (H2): the VIDEO_CONFIG payload the renegotiation sends as is
    // (a 0.4.x viewer's, without caps 0x08).
    void setRenegotiatePayloadForTest(std::vector<uint8_t> payload) {
        if (!async_) return;
        std::lock_guard<std::mutex> g(async_->m);
        async_->renegotiate = std::move(payload);
    }
    // Tests (r5): runs on the worker before each renegotiation exchange,
    // without the lock.
    void setBeforeRenegotiateForTest(std::function<void()> fn) {
        if (!async_) return;
        std::lock_guard<std::mutex> g(async_->m);
        async_->beforeRenegotiate = std::move(fn);
    }

    // The AUTH channel this connection proves (design §5). Control by
    // default; the launch screen check uses Ping.
    void setAuthChannel(jl::auth::Channel c) { authChannel_ = c; }

    bool connected() const {
        if (async_) {
            std::lock_guard<std::mutex> g(async_->m);
            return async_->s != kNoSocket;
        }
        return s_ != kNoSocket;
    }
    // r2 (Pepper's PR-C review, item 2): UI thread only, every 250 ms and
    // before each send on the live socket. After AUTH the Mac writes
    // nothing on a control connection except, in password mode, one MRC1
    // 0x04 status 6 ("replaced") right before it closes it because another
    // viewer authenticated. Seen: the attempt halts, so no channel
    // reconnects (a reconnect would AUTH and take the session back) and the
    // launch screen says why. The Mac closed without it: the socket is
    // closed here and the next input reconnects as before. Bytes that are
    // not that notice are left alone. One zero-timeout select when idle.
    bool pollHostNotice() {
        std::shared_ptr<Async> a = async_;
        if (!a) return false;
        Socket s = kNoSocket;
        {
            std::lock_guard<std::mutex> g(a->m);
            if (a->connecting || a->stopping) return false;
            s = a->s;
        }
        if (s == kNoSocket) return false;
        // H2 r9: the pongs to the liveness pings go first.
        uint8_t b[kPongBytes]{};
        const Peek p = peekPastPongs(s, b);
        if (p.pongs) {
            std::lock_guard<std::mutex> g(a->m);
            a->stats.pongs += p.pongs;
        }
        if (!p.readable) return false;
        const int n = p.n;
        const bool replaced = isReplacedNotice(b, std::min(n, kHostNoticeBytes));
        if (n > 0 && !replaced) return false;  // partial or other bytes: not ours to read
        if (replaced) {
            jl::net::recvSome(s, b, kHostNoticeBytes);
            if (auto c = jl::auth::current()) c->hostReplaced(authChannel_);
        }
        std::lock_guard<std::mutex> g(a->m);
        if (a->s == s) closeSocket(a->s);
        return replaced;
    }

    // H2 r9: a Windows host answers each liveness ping with a pong (MRC1
    // 0x02 with the ping's 4 bytes). The whole pongs at the front of what
    // waits on s are read and dropped, so a "replaced" notice or the close
    // behind them is still seen; then up to kPongBytes of what is left are
    // peeked into b (n: recv's result; readable false: nothing waits).
    static constexpr int kPongBytes = 12;
    struct Peek {
        int pongs = 0;
        bool readable = false;
        int n = 0;
    };
    static bool isPong(const uint8_t* b, int n) {
        return n >= kPongBytes && b[0] == 'M' && b[1] == 'R' && b[2] == 'C' && b[3] == '1' && b[4] == 1 &&
               b[5] == 0x02 && b[6] == 0 && b[7] == 4;
    }
    static bool isPongPrefix(const uint8_t* b, int n) {
        static const uint8_t want[8] = {'M', 'R', 'C', '1', 1, 0x02, 0, 4};
        if (n <= 0 || n >= kPongBytes) return false;
        for (int i = 0; i < n && i < 8; ++i) if (b[i] != want[i]) return false;
        return true;
    }
    static Peek peekPastPongs(Socket s, uint8_t (&b)[kPongBytes]) {
        Peek p;
        for (;;) {
            if (jl::net::waitReadableMs(s, 0) != jl::net::Wait::Ready) return p;
            p.n = int(jl::net::peekSome(s, b, kPongBytes));
            p.readable = true;
            if (!isPong(b, p.n)) return p;
            jl::net::recvSome(s, b, kPongBytes);
            ++p.pongs;
            p.readable = false;
        }
    }

    static constexpr int kHostNoticeBytes = 9;
    static bool isReplacedNotice(const uint8_t* b, int n) {
        return n == kHostNoticeBytes && b[0] == 'M' && b[1] == 'R' && b[2] == 'C' && b[3] == '1' && b[4] == 1 &&
               b[5] == jl::auth::kTypeResult && b[6] == 0 && b[7] == 1 &&
               b[8] == uint8_t(jl::auth::Result::Status::Replaced);
    }
    static bool isNoticePrefix(const uint8_t* b, int n) {
        static const uint8_t want[kHostNoticeBytes] = {
            'M', 'R', 'C', '1', 1, jl::auth::kTypeResult, 0, 1, uint8_t(jl::auth::Result::Status::Replaced)};
        if (n <= 0 || n > kHostNoticeBytes) return false;
        for (int i = 0; i < n; ++i) if (b[i] != want[i]) return false;
        return true;
    }
    // r3 (Pepper's r2 review, item 1): a send on the live socket failed and
    // the socket is about to be closed. When the bytes waiting are the start
    // of the "replaced" notice, wait (at most kNoticeWaitMs) for the rest and
    // read it, so the attempt halts instead of the next input reconnecting
    // and taking the session back. Nothing waiting, or other bytes: false at
    // once. The Mac sends the notice, then FIN, and keeps the socket open
    // about a second (no RST), so the rest is normally already here.
    static constexpr int kNoticeWaitMs = 250;
    // r5: run by the worker; `cancel` (stop()) ends the wait.
    static bool readNoticeBeforeClose(Socket s, const std::atomic<bool>* cancel = nullptr) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kNoticeWaitMs);
        uint8_t b[kPongBytes]{};
        for (;;) {
            // H2 r9: pongs in front of the notice are read and dropped.
            const Peek p = peekPastPongs(s, b);
            if (!p.readable) return false;
            const int n = p.n;
            if (isReplacedNotice(b, std::min(n, kHostNoticeBytes))) {
                jl::net::recvSome(s, b, kHostNoticeBytes);
                return true;
            }
            if (!isNoticePrefix(b, n) && !isPongPrefix(b, n)) return false;
            if (std::chrono::steady_clock::now() >= deadline) return false;
            if (cancel && cancel->load()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    uint64_t sentEvents() const { return sentEvents_; }
    uint64_t failures() const { return failures_; }

private:
    static void putI16(std::vector<uint8_t>& p, int16_t v) {
        uint16_t u = static_cast<uint16_t>(v);
        p.push_back(uint8_t(u >> 8)); p.push_back(uint8_t(u));
    }

    static void putU16(std::vector<uint8_t>& p, uint16_t v) {
        p.push_back(uint8_t(v >> 8)); p.push_back(uint8_t(v));
    }

    static void closeSocket(Socket& s) {
        if (s != kNoSocket) {
            jl::net::shutdownBoth(s);
            jl::net::closeSocket(s);
            s = kNoSocket;
        }
    }

    bool ensureConnected() {
        if (s_ != kNoSocket) return true;
        jl::udptag::takePublished();  // r15: only what this AUTH publishes
        s_ = openSocket(localIp_, remoteIp_, port_, ioTimeoutMs_, authChannel_);
        if (s_ == kNoSocket) return false;
        udp_ = bindUdpSession(authChannel_);
        return true;
    }

    // Review of #106 r15: the UDP session a control connection that has
    // just connected is bound to (Async::liveUdp), on the thread that ran
    // its AUTH: the one that AUTH published (its key), or a new one
    // published now when it published none (no password). 0 off the
    // control channel, a session no frame is told for.
    static uint64_t bindUdpSession(jl::auth::Channel ch) {
        const uint64_t published = jl::udptag::takePublished();
        if (ch != jl::auth::Channel::Control) return 0;
        return published ? published : jl::udptag::publishEpoch();
    }

    // TCP connect, then the connection password (v0.4.0) before the first
    // message. Blocking: the UI thread only reaches it at startup.
    // `onSocket` (the background worker) is told the socket while it is
    // being connected, so stop() can cut it short, and kNoSocket just
    // before it is closed here; returning false aborts the attempt.
    static Socket openSocket(const std::string& localIp, const std::string& remoteIp, uint16_t port,
                             uint32_t ioTimeoutMs, jl::auth::Channel authChannel,
                             const std::function<bool(Socket)>& onSocket = {}) {
        // One connection at a time may answer a challenge (conn_auth.hpp).
        const auto slot = jl::auth::connectSlot();
        if (!jl::auth::mayConnect()) return kNoSocket;
        Socket s = jl::net::tcpSocket(AF_INET);
        if (s == kNoSocket) return kNoSocket;
        if (onSocket && !onSocket(s)) { jl::net::closeSocket(s); return kNoSocket; }
        auto drop = [&onSocket](Socket x) {
            if (onSocket) onSocket(kNoSocket);
            jl::net::closeSocket(x);
        };
        jl::net::setNoDelay(s);
        jl::net::setSendTimeoutMs(s, ioTimeoutMs);
        jl::net::setRecvTimeoutMs(s, ioTimeoutMs);
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port = 0;
        if (inet_pton(AF_INET, localIp.c_str(), &local.sin_addr) != 1 ||
            bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
            drop(s); return kNoSocket;
        }
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(port);
        if (inet_pton(AF_INET, remoteIp.c_str(), &remote.sin_addr) != 1) {
            drop(s); return kNoSocket;
        }

        if (!jl::net::setNonBlocking(s, true)) {
            drop(s); return kNoSocket;
        }
        const auto connectStart = jl::auth::Clock::now();
        if (connect(s, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) != 0) {
            if (!jl::net::connectPending()) {
                drop(s); return kNoSocket;
            }
            // In slices, so stop() can cut a slow connect short (jl::auth::tCancel).
            const auto connectDeadline = connectStart + std::chrono::milliseconds(ioTimeoutMs);
            jl::net::Wait w = jl::net::Wait::Timeout;
            for (;;) {
                if (jl::auth::cancelled()) { w = jl::net::Wait::Timeout; break; }
                const int ms = jl::auth::msUntil(connectDeadline);
                const int slice = std::min(ms, jl::auth::kCancelSliceMs);
                w = jl::net::waitConnectMs(s, slice);
                if (w != jl::net::Wait::Timeout || ms == 0) break;
            }
            if (w != jl::net::Wait::Ready || jl::net::socketError(s) != 0) {
                drop(s); return kNoSocket;
            }
        }
        if (!jl::net::setNonBlocking(s, false)) {
            drop(s); return kNoSocket;
        }
        // v0.4.0: prove the connection password before the first message.
        if (!jl::auth::gate(s, authChannel, jl::auth::msSince(connectStart))) {
            drop(s); return kNoSocket;
        }
        return s;
    }

    // Shared by the UI thread and the worker thread.
    // One queue item. A click that waits for a reconnect is one item
    // holding two frames, its pointer position (0x24) then the button: they
    // age out, are pushed out of a full queue, are discarded and are sent
    // together, so a click never lands without its position. H2: when the
    // connection it goes out on has POINTER_SYNC (Async::pointerSync), the
    // 0x24 goes out as a 0x27 with the seq and port kept in `udp`
    // (withPointerSync, at flush time).
    // A scroll is queued the same way behind its position
    // (PositionedScroll); a host with POINTER_SYNC (Windows) gets the
    // scroll alone, as before.
    enum class Kind : uint8_t { Event, Move, PositionedClick, Release, PositionedScroll };
    struct Queued {
        std::vector<uint8_t> bytes;
        std::chrono::steady_clock::time_point at;
        Kind kind = Kind::Event;
        uint64_t generation = 0;  // Async::generation when queued
        uint64_t udp = 0;         // PositionedClick: MRM1 port << 32 | seq of its position (0: TCP)
    };
    struct Async {
        std::mutex m;
        std::condition_variable cv;
        std::thread worker;
        Socket s = kNoSocket;        // live connection (UI sends on it)
        Socket pending = kNoSocket;  // being connected by the worker
        bool connecting = false;          // a reconnect is asked for or running
        bool wake = false;                // the worker should start one
        bool stopping = false;
        std::atomic<bool> cancel{false};  // read by the worker's socket waits (jl::auth::tCancel)
        std::chrono::steady_clock::time_point nextTry{};
        std::deque<Queued> queue;
        uint64_t generation = 0;          // moves on when the viewer loses focus
        std::function<void()> beforeFlushSend;  // tests only
        std::function<void()> atCommit;         // tests only (r5)
        std::function<void()> flushGap;         // tests only (r5)
        int forceWouldBlock = 0;                // tests only (r5)
        int failLiveSends = 0;                  // tests only (r3): live sends that fail
        std::atomic<int> discardWaiting{0};     // r5: a focus loss wants the lock
        // r6: what the Mac has down from us, as put on the wire: key
        // semantics, and mouse buttons with the frame type (0x21 / 0x25)
        // and click count of their down.
        std::set<uint16_t> keysDown;
        std::map<uint8_t, std::pair<uint8_t, uint8_t>> buttonsDown;
        // r6: released on focus loss: ups still to send, and ups the viewer
        // may send later that must not go out a second time.
        std::set<uint16_t> owedKeys;
        std::map<uint8_t, std::pair<uint8_t, uint8_t>> owedButtons;
        std::set<uint16_t> swallowKeys;
        std::set<uint8_t> swallowButtons;
        // r8 (Pepper's r7 review, item 2): the item the worker took from the
        // queue and has not committed yet (nullptr: none). It counts for the
        // drop rule like a queued item: when the up of a down in it is
        // dropped, the item is cancelled instead of sent.
        const std::vector<uint8_t>* inflight = nullptr;
        bool inflightCancelled = false;
        bool paused = false;  // r6: retries ran out; waits for a fresh key press
        bool resume = false;  // r6: a fresh key press ended the pause
        // r5 (Pepper's r4 review, item 1): a live connection whose send
        // failed on the UI thread. The worker reads a "replaced" notice still
        // arriving on it (up to kNoticeWaitMs) and closes it, before it starts
        // any reconnect, so the UI thread never waits for it.
        Socket noticeSock = kNoSocket;
        // r5 (item 3): the VIDEO_CONFIG request run on each new connection
        // (empty: none), and the newest answer for the UI thread.
        std::vector<uint8_t> renegotiate;
        bool renegotiateHevc = false;
        std::optional<VideoConfigResult> renegotiated;
        // H2 (Pepper's review of 8f8a33b, item 5b): buttons go out behind a
        // 0x27 POINTER_SYNC, as the newest ACK said (HOST_INFO cap 0x20).
        bool pointerSync = false;
        // H2 r9 (Pepper's review of 0d74abe, items 1 and 2): a Windows host
        // (the newest ACK said so, as for pointerSync) gets liveness pings,
        // the last one at lastLivenessPing. liveGen moves on with each
        // connection that goes live; boundGen and boundPort: the connection
        // and the MRM1 port last named to the host (notePointerUdp).
        bool liveness = false;
        std::chrono::steady_clock::time_point lastLivenessPing{};
        uint64_t liveGen = 1;
        uint64_t boundGen = 0;
        uint16_t boundPort = 0;
        // H7b: the host reads MRC1 0x28 FRAME_SHOWN (the newest ACK said so,
        // HOST_INFO cap 0x40); the UDP session the live connection is bound
        // to (review of #106 r15, bindUdpSession; 0: none), the frame id and
        // the session last told, and when (frameShownTick).
        bool frameShown = false;
        uint64_t liveUdp = 0;
        uint64_t shownFid = 0;
        uint64_t shownGen = 0;
        std::chrono::steady_clock::time_point lastFrameShown{};
        // The pointer position this live connection last got by TCP (a
        // positioned click or scroll, or a TCP 0x24 move: 1 << 32 | nx << 16
        // | ny), the MRM1 port << 32 | seq it was noted with, and the
        // connection (liveGen). A scroll to a Mac host goes behind its 0x24
        // position only when the pointer moved since (sendQueued).
        uint64_t tcpPos = 0;
        uint64_t tcpPosUdp = 0;
        uint64_t tcpPosGen = 0;
        std::function<void()> beforeRenegotiate;  // tests only (r5)
        ReconnectStats stats;
    };

    static std::vector<uint8_t> frameBytes(uint8_t type, std::initializer_list<uint8_t> payload) {
        std::vector<uint8_t> b{'M', 'R', 'C', '1', 1, type, 0, uint8_t(payload.size())};
        b.insert(b.end(), payload.begin(), payload.end());
        return b;
    }
    // H2 r9: n liveness pings, MRC1 0x01 with 4 bytes ("LIVE"; the host
    // echoes them in its pong and reads nothing else in them).
    static std::vector<uint8_t> livenessPings(int n) {
        std::vector<uint8_t> b;
        for (int i = 0; i < n; ++i) {
            const auto p = frameBytes(0x01, {'L', 'I', 'V', 'E'});
            b.insert(b.end(), p.begin(), p.end());
        }
        return b;
    }

    // H2: a positioned click (0x24 position, then the button) with its
    // position as MRC1 0x27 POINTER_SYNC instead: [nx BE16, ny BE16, MRM1
    // seq BE32, MRM1 port BE16] (udp = port << 32 | seq; 0 when the
    // position went by TCP: the host then only moves there).
    static std::vector<uint8_t> withPointerSync(const std::vector<uint8_t>& click, uint64_t udp) {
        if (click.size() < 12 || click[5] != 0x24 || click[6] != 0 || click[7] != 4) return click;
        const uint32_t seq = uint32_t(udp);
        const uint16_t port = uint16_t(udp >> 32);
        std::vector<uint8_t> out{'M', 'R', 'C', '1', 1, 0x27, 0, uint8_t(jl::hostinfo::kPointerSyncBytes),
                                 click[8], click[9], click[10], click[11], uint8_t(seq >> 24), uint8_t(seq >> 16),
                                 uint8_t(seq >> 8), uint8_t(seq), uint8_t(port >> 8), uint8_t(port)};
        out.insert(out.end(), click.begin() + 12, click.end());
        return out;
    }

    // Calls f(offset, size, type, payload, payloadSize) for each MRC1 frame
    // of a queue item (one frame, or a position and a click).
    template <typename F> static void forEachFrame(const std::vector<uint8_t>& b, F f) {
        size_t off = 0;
        while (off + 8 <= b.size()) {
            const size_t n = (size_t(b[off + 6]) << 8) | b[off + 7];
            if (off + 8 + n > b.size()) break;
            f(off, 8 + n, b[off + 5], b.data() + off + 8, n);
            off += 8 + n;
        }
    }

    // r6: the bytes of an item that go on the wire: an up already sent for
    // a key or button released on focus loss is left out. No state changes.
    // r7 (Pepper's r6 review, item 2): a button up that is left out takes
    // the pointer position queued with it (PositionedClick) along, so a
    // click the user made before focus left cannot move the Mac cursor
    // after the reconnect. `positionsSkipped` counts those positions.
    // H2: a POINTER_SYNC (0x27) in front of a button is left out with it.
    static std::vector<uint8_t> wireBytesLocked(const Async& a, const std::vector<uint8_t>& item,
                                                uint64_t* positionsSkipped = nullptr) {
        auto skipFrame = [&](uint8_t type, const uint8_t* p, size_t n) {
            if (type == 0x10 && n >= 3 && p[0] == 0) return a.swallowKeys.count(uint16_t((p[1] << 8) | p[2])) != 0;
            if ((type == 0x21 && n >= 2) || (type == 0x25 && n >= 3)) return p[1] == 0 && a.swallowButtons.count(p[0]) != 0;
            return false;
        };
        bool buttonSkipped = false;
        forEachFrame(item, [&](size_t, size_t, uint8_t type, const uint8_t* p, size_t n) {
            if ((type == 0x21 || type == 0x25) && skipFrame(type, p, n)) buttonSkipped = true;
        });
        std::vector<uint8_t> out;
        forEachFrame(item, [&](size_t off, size_t len, uint8_t type, const uint8_t* p, size_t n) {
            if (buttonSkipped && (type == 0x24 || type == 0x27)) {
                if (positionsSkipped) ++*positionsSkipped;
                return;
            }
            if (!skipFrame(type, p, n)) out.insert(out.end(), item.begin() + off, item.begin() + off + len);
        });
        return out;
    }

    // r6: an item went on the wire (its first bytes are out): what the Mac
    // now has down.
    static void noteWireLocked(Async& a, const std::vector<uint8_t>& item) {
        forEachFrame(item, [&](size_t, size_t, uint8_t type, const uint8_t* p, size_t n) {
            if (type == 0x10 && n >= 3) {
                const uint16_t k = uint16_t((p[1] << 8) | p[2]);
                if (p[0]) { a.keysDown.insert(k); a.swallowKeys.erase(k); }
                else if (a.swallowKeys.erase(k)) ++a.stats.swallowed;
                else a.keysDown.erase(k);
            } else if ((type == 0x21 && n >= 2) || (type == 0x25 && n >= 3)) {
                if (p[1]) { a.buttonsDown[p[0]] = {type, type == 0x25 ? p[2] : uint8_t(0)}; a.swallowButtons.erase(p[0]); }
                else if (a.swallowButtons.erase(p[0])) ++a.stats.swallowed;
                else a.buttonsDown.erase(p[0]);
            }
        });
    }

    // r7 (Pepper's r6 review, item 1): the one rule for an item dropped
    // without being sent, on every path: aged out, pushed out of a full
    // queue, paused, the attempt ended, focus loss (queued or cancelled in
    // flight), and a flush whose send failed before any byte went out.
    // - A down that never reached the Mac: its later up is not sent either
    //   (wireBytesLocked leaves it out), so the Mac never gets a lone up.
    //   A repeat of a key or button the Mac already has down changes
    //   nothing: the Mac still holds it and its up still goes.
    // - An up whose down reached the Mac: the release is owed and goes
    //   first on the next connection (takeOwedLocked), so nothing stays
    //   held. A later up of the same press is not sent again.
    // - An up whose down was dropped too: nothing to send.
    // A new down of the same key or button clears a pending skip
    // (noteWireLocked).
    // r8 (Pepper's r7 review, item 2): the item the worker took from the
    // queue but has not put on the wire (waiting for room in the send
    // buffer, without the lock) is held to the same rule. When the up of a
    // down in it is dropped, the item is cancelled and never sent
    // (flushOneLocked), so the Mac gets neither. Once its first bytes are
    // out it is no longer in flight: its down is in keysDown and the
    // dropped up is owed, as above.
    static bool inflightDownLocked(const Async& a, bool key, uint16_t id) {
        if (!a.inflight || a.inflightCancelled) return false;
        bool found = false;
        forEachFrame(*a.inflight, [&](size_t, size_t, uint8_t type, const uint8_t* p, size_t n) {
            if (key && type == 0x10 && n >= 3 && p[0] && uint16_t((p[1] << 8) | p[2]) == id) found = true;
            if (!key && ((type == 0x21 && n >= 2) || (type == 0x25 && n >= 3)) && p[1] && p[0] == id) found = true;
        });
        return found;
    }
    static void dropItemLocked(Async& a, const std::vector<uint8_t>& item) {
        forEachFrame(item, [&](size_t, size_t, uint8_t type, const uint8_t* p, size_t n) {
            if (type == 0x10 && n >= 3) {
                const uint16_t k = uint16_t((p[1] << 8) | p[2]);
                if (!p[0] && inflightDownLocked(a, true, k)) a.inflightCancelled = true;  // r8
                if (p[0]) {
                    if (!a.keysDown.count(k)) a.swallowKeys.insert(k);
                } else if (a.keysDown.erase(k)) {
                    a.owedKeys.insert(k);
                    a.swallowKeys.insert(k);
                    ++a.stats.owedOnDrop;
                }
            } else if ((type == 0x21 && n >= 2) || (type == 0x25 && n >= 3)) {
                if (!p[1] && inflightDownLocked(a, false, p[0])) a.inflightCancelled = true;  // r8
                if (p[1]) {
                    if (!a.buttonsDown.count(p[0])) a.swallowButtons.insert(p[0]);
                } else {
                    const auto it = a.buttonsDown.find(p[0]);
                    if (it != a.buttonsDown.end()) {
                        a.owedButtons[p[0]] = it->second;
                        a.buttonsDown.erase(it);
                        a.swallowButtons.insert(p[0]);
                        ++a.stats.owedOnDrop;
                    }
                }
            }
        });
    }
    static void dropQueueLocked(Async& a) {
        for (const auto& q : a.queue) dropItemLocked(a, q.bytes);
        a.stats.dropped += a.queue.size();
        a.queue.clear();
    }

    // r6: what noteWireLocked changes, so a send that failed can undo it.
    struct Held {
        std::set<uint16_t> keys, swallowKeys;
        std::map<uint8_t, std::pair<uint8_t, uint8_t>> buttons;
        std::set<uint8_t> swallowButtons;
        uint64_t swallowed = 0;
    };
    static Held heldLocked(const Async& a) {
        return Held{a.keysDown, a.swallowKeys, a.buttonsDown, a.swallowButtons, a.stats.swallowed};
    }
    static void restoreHeldLocked(Async& a, const Held& h) {
        a.keysDown = h.keys;
        a.swallowKeys = h.swallowKeys;
        a.buttonsDown = h.buttons;
        a.swallowButtons = h.swallowButtons;
        a.stats.swallowed = h.swallowed;
    }

    struct Owed {
        std::vector<uint8_t> bytes;
        std::set<uint16_t> keys;
        std::map<uint8_t, std::pair<uint8_t, uint8_t>> buttons;
        uint64_t count = 0;
    };
    static bool hasOwedLocked(const Async& a) { return !a.owedKeys.empty() || !a.owedButtons.empty(); }
    static Owed takeOwedLocked(Async& a) {
        Owed o;
        o.keys.swap(a.owedKeys);
        o.buttons.swap(a.owedButtons);
        for (const uint16_t k : o.keys) {
            const auto fr = frameBytes(0x10, {0, uint8_t(k >> 8), uint8_t(k)});
            o.bytes.insert(o.bytes.end(), fr.begin(), fr.end());
        }
        for (const auto& b : o.buttons) {
            const auto fr = b.second.first == 0x25 ? frameBytes(0x25, {b.first, 0, b.second.second})
                                                   : frameBytes(0x21, {b.first, 0});
            o.bytes.insert(o.bytes.end(), fr.begin(), fr.end());
        }
        o.count = o.keys.size() + o.buttons.size();
        return o;
    }
    static void restoreOwedLocked(Async& a, const Owed& o) {
        a.owedKeys.insert(o.keys.begin(), o.keys.end());
        for (const auto& b : o.buttons) a.owedButtons.insert(b);
    }

    static bool sendAllOn(Socket s, const std::vector<uint8_t>& b) {
        size_t off = 0;
        while (off < b.size()) {
            const long r = jl::net::sendSome(s, b.data() + off, b.size() - off);
            if (r <= 0) return false;
            off += static_cast<size_t>(r);
        }
        return true;
    }
    static bool recvExactOn(Socket s, uint8_t* p, size_t n) {
        size_t off = 0;
        while (off < n) {
            const long r = jl::net::recvSome(s, p + off, n - off);
            if (r <= 0) return false;
            off += static_cast<size_t>(r);
        }
        return true;
    }

    // r5: recvExactOn for the worker: waits for data in 50 ms slices, so
    // `cancel` (stop()) or the deadline ends it at once.
    static bool recvExactCancellable(Socket s, uint8_t* p, size_t n,
                                     std::chrono::steady_clock::time_point deadline,
                                     const std::atomic<bool>& cancel) {
        size_t off = 0;
        while (off < n) {
            if (cancel || std::chrono::steady_clock::now() >= deadline) return false;
            const jl::net::Wait w = jl::net::waitReadableMs(s, 50);
            if (w == jl::net::Wait::Error) return false;
            if (w == jl::net::Wait::Timeout) continue;
            const long r = jl::net::recvSome(s, p + off, n - off);
            if (r <= 0) return false;
            off += static_cast<size_t>(r);
        }
        return true;
    }

    static bool setNonBlocking(Socket s, bool on) {
        return jl::net::setNonBlocking(s, on);
    }

    // Waits up to `ms` for room in the send buffer of a non-blocking socket.
    static bool waitWritable(Socket s, int ms) {
        return jl::net::waitWritableMs(s, ms) == jl::net::Wait::Ready;
    }

    // The rest of a frame whose first bytes are already out (non-blocking
    // socket, no lock held).
    static bool sendRestNonBlocking(Socket s, const std::vector<uint8_t>& b, size_t off,
                                    std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& cancel) {
        while (off < b.size()) {
            const long r = jl::net::sendSome(s, b.data() + off, b.size() - off);
            if (r > 0) { off += static_cast<size_t>(r); continue; }
            if (r == 0 || !jl::net::lastWouldBlock()) return false;
            if (cancel || std::chrono::steady_clock::now() >= deadline) return false;
            waitWritable(s, 50);
        }
        return true;
    }

    // r5: the commit point for one queued item (Pepper's r4 review, item
    // 1). The generation check and the start of the send happen under a.m,
    // the lock discardQueuedInput() takes: a focus loss either comes first
    // (the item is dropped here) or waits until the item is on the wire.
    // The socket is non-blocking while the worker flushes, so the lock is
    // never held across a network wait: with the send buffer full nothing
    // is written, the lock is let go while the worker waits for room, and
    // the check runs again before the next try. Once the first bytes are
    // out the item is committed and the rest goes without the lock.
    enum class Flush { Sent, Discarded, Stopped, Failed };
    static Flush flushOneLocked(Async& a, std::unique_lock<std::mutex>& lk, Socket s, const Queued& q) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kFlushSendTimeoutMs);
        // r7: nothing of the item went out; the caller drops it (an owed
        // Release is restored by the caller instead).
        // r8: one cancelled in flight already lost its up: nothing to skip.
        const auto failedUnsent = [&] {
            if (q.kind != Kind::Release && !(a.inflight == &q.bytes && a.inflightCancelled)) dropItemLocked(a, q.bytes);
            return Flush::Failed;
        };
        for (;;) {
            if (a.discardWaiting.load()) {
                // A focus loss is waiting for the lock: it goes first, so
                // this item (not committed yet) sees its new generation.
                lk.unlock();
                while (a.discardWaiting.load()) std::this_thread::yield();
                lk.lock();
                continue;
            }
            if (a.stopping) return Flush::Stopped;
            if (q.kind != Kind::Release && q.generation != a.generation) {
                // Focus left after it was taken from the queue: stale.
                dropItemLocked(a, q.bytes);
                ++a.stats.dropped;
                ++a.stats.discarded;
                return Flush::Discarded;
            }
            if (q.kind != Kind::Release && a.inflight == &q.bytes && a.inflightCancelled) {
                // r8: the up of its down was dropped while this waited
                // (aged out, full queue, the attempt ended): neither goes.
                // Its up is already gone, so no skip is set for it.
                ++a.stats.dropped;
                ++a.stats.cancelledInFlight;
                return Flush::Discarded;
            }
            if (q.kind != Kind::Release && hasOwedLocked(a)) {
                // r9 (Pepper's r8 review): an up was dropped while this item
                // waited (for room in the send buffer, without the lock),
                // and its release is owed now. The release goes first, so
                // the Mac never gets this input with a key still held that
                // the user already let go. Then every check runs again.
                const Owed owed = takeOwedLocked(a);
                const Queued rel{owed.bytes, std::chrono::steady_clock::now(), Kind::Release, a.generation};
                const Flush fl = flushOneLocked(a, lk, s, rel);
                if (fl == Flush::Sent) {
                    a.stats.released += owed.count;
                    ++a.stats.owedBeforeInput;
                    continue;
                }
                restoreOwedLocked(a, owed);
                if (fl == Flush::Stopped) return Flush::Stopped;
                return failedUnsent();  // nothing of this item went out
            }
            if (a.atCommit && q.kind != Kind::Release) a.atCommit();
            // r6: an up for a key released on focus loss is not sent again.
            // r7: positions left out are counted once, when the item goes.
            uint64_t positionsSkipped = 0;
            // H2 (Pepper's review of 8f8a33b, item 5b): a click's position
            // frame is made now, as the ACK of this connection said (the
            // worker set a.pointerSync before the flush), not when the
            // click was queued.
            std::vector<uint8_t> synced;
            if (q.kind == Kind::PositionedClick && a.pointerSync) synced = withPointerSync(q.bytes, q.udp);
            if (q.kind == Kind::PositionedScroll && a.pointerSync && q.bytes.size() > 12)
                synced.assign(q.bytes.begin() + 12, q.bytes.end());  // the scroll alone, as before
            const std::vector<uint8_t>& item = synced.empty() ? q.bytes : synced;
            const std::vector<uint8_t> wire =
                q.kind == Kind::Release ? q.bytes : wireBytesLocked(a, item, &positionsSkipped);
            if (wire.empty()) {
                noteWireLocked(a, q.bytes);
                a.stats.positionsSkipped += positionsSkipped;
                return Flush::Sent;
            }
            long sent = -1;
            bool full = false;
            if (a.forceWouldBlock > 0) {
                --a.forceWouldBlock;
                full = true;
            } else {
                sent = jl::net::sendSome(s, wire.data(), wire.size());
                if (sent < 0) {
                    if (!jl::net::lastWouldBlock()) return failedUnsent();
                    full = true;
                } else if (sent == 0) {
                    return failedUnsent();
                }
            }
            if (!full) {
                // Committed: the Mac has (or will have) these downs and ups.
                // r8: no longer in flight; a later dropped up is owed.
                if (a.inflight == &q.bytes) a.inflight = nullptr;
                if (q.kind != Kind::Release) noteWireLocked(a, q.bytes);
                a.stats.positionsSkipped += positionsSkipped;
                if (static_cast<size_t>(sent) == wire.size()) return Flush::Sent;
                lk.unlock();
                const bool ok = sendRestNonBlocking(s, wire, static_cast<size_t>(sent), deadline, a.cancel);
                lk.lock();
                return ok ? Flush::Sent : Flush::Failed;
            }
            // Nothing written: not committed. Wait for room without the lock.
            ++a.stats.flushWaits;
            std::function<void()> gap = a.flushGap;
            lk.unlock();
            if (gap) gap();
            waitWritable(s, 50);
            lk.lock();
            if (std::chrono::steady_clock::now() >= deadline) return failedUnsent();
        }
    }

    static bool isMouseMove(const std::vector<uint8_t>& b) {
        return b.size() > 5 && (b[5] == 0x23 || b[5] == 0x24);
    }
    static bool isMouseButton(const std::vector<uint8_t>& b) {
        return b.size() > 5 && (b[5] == 0x21 || b[5] == 0x25);
    }
    static bool isScroll(const std::vector<uint8_t>& b) { return b.size() > 5 && b[5] == 0x22; }

    static void dropAgedLocked(Async& a, std::chrono::steady_clock::time_point now) {
        while (!a.queue.empty() && now - a.queue.front().at > std::chrono::milliseconds(kQueueMaxAgeMs)) {
            dropItemLocked(a, a.queue.front().bytes);  // r7
            a.queue.pop_front();
            ++a.stats.dropped;
        }
    }

    static void enqueueLocked(Async& a, std::vector<uint8_t> b, Kind kind, std::chrono::steady_clock::time_point now,
                              uint64_t udp = 0) {
        dropAgedLocked(a, now);
        // Only the latest absolute pointer position matters (never one that
        // belongs to a click).
        if (kind == Kind::Move && !a.queue.empty() && a.queue.back().kind == Kind::Move &&
            a.queue.back().bytes[5] == b[5]) {
            a.queue.back() = Queued{std::move(b), now, kind, a.generation};
            return;
        }
        if (a.queue.size() >= kQueueMax) {
            dropItemLocked(a, a.queue.front().bytes);  // r7
            a.queue.pop_front();
            ++a.stats.dropped;
        }
        a.queue.push_back(Queued{std::move(b), now, kind, a.generation, udp});
        ++a.stats.queued;
    }

    // The worker: one per channel, joined by stop(). Waits for a request,
    // connects (TCP and AUTH, without the lock), then sends the queue one
    // event at a time (lock only to pop) and hands the socket to the UI.
    static void workerLoop(std::shared_ptr<Async> a, std::string localIp, std::string remoteIp, uint16_t port,
                           uint32_t timeout, jl::auth::Channel ch) {
        const auto onSocket = [a](Socket x) {
            std::lock_guard<std::mutex> g(a->m);
            if (x != kNoSocket && a->stopping) return false;
            a->pending = x;
            return true;
        };
        jl::auth::tCancel = &a->cancel;
        // r5: a background NoChallenge is retried here (0.5, 1, 2, 4 s),
        // with the queue still waiting, before control pauses.
        jl::auth::NoChallengeRetry noChallenge(ch);
        std::unique_lock<std::mutex> lk(a->m);
        for (;;) {
            a->cv.wait(lk, [&] { return a->stopping || a->wake || a->noticeSock != kNoSocket; });
            if (a->stopping) break;
            if (a->noticeSock != kNoSocket) {
                // r5 (item 1): a live connection whose send failed. Its
                // "replaced" notice, when one is arriving, is read before
                // any reconnect: seen, the attempt halts and the reconnect
                // below finds mayConnect() false.
                Socket ns = std::exchange(a->noticeSock, kNoSocket);
                lk.unlock();
                const bool replaced = readNoticeBeforeClose(ns, &a->cancel);
                closeSocket(ns);
                if (replaced) {
                    if (auto c = jl::auth::current()) c->hostReplaced(ch);
                }
                lk.lock();
                if (a->stopping) break;
                if (!a->wake) continue;
            }
            a->wake = false;
            if (a->resume) {
                // r6: a fresh key press after a pause: a new retry budget.
                a->resume = false;
                noChallenge.reset();
            }
            lk.unlock();
            jl::udptag::takePublished();  // r15: only what this AUTH publishes
            Socket s = openSocket(localIp, remoteIp, port, timeout, ch, onSocket);
            // r15: on the thread that ran the AUTH, before the lock; bound
            // as it goes live (below).
            const uint64_t authUdp = s != kNoSocket ? bindUdpSession(ch) : uint64_t(0);
            lk.lock();
            a->pending = kNoSocket;
            if (a->stopping) { closeSocket(s); break; }
            if (s == kNoSocket) {
                const int wait = noChallenge.afterFailure();
                if (wait > 0) {
                    // The Mac (known to want a password) sent no challenge
                    // in 2 s while the session runs: try again on this
                    // channel. connecting stays set, so input keeps
                    // queueing (and ages out as usual).
                    ++a->stats.noChallengeRetries;
                    a->cv.wait_for(lk, std::chrono::milliseconds(wait), [&] { return a->stopping; });
                    if (a->stopping) break;
                    a->wake = true;
                    continue;
                }
                // The queue waits for the next event's attempt (or ages out).
                a->connecting = false;
                a->nextTry = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRetryGapMs);
                if (wait < 0) {
                    // Retries used up (reported through the Client): the
                    // waiting input is stale. r6: control stays paused until
                    // a fresh key press (resumeOnUserKey), not the next event.
                    if (!a->paused) ++a->stats.paused;
                    a->paused = true;
                    dropQueueLocked(*a);  // r7: by the drop rule
                }
                if (!jl::auth::mayConnect()) dropQueueLocked(*a);
                continue;
            }
            noChallenge.reset();
            if (!a->renegotiate.empty()) {
                // r5 (Pepper's r4 review, item 3): a new control session:
                // the video configuration is negotiated again, here and not
                // on the UI thread. pending again, so stop() cuts it short.
                const std::vector<uint8_t> req = a->renegotiate;
                const bool hevc = a->renegotiateHevc;
                const std::function<void()> hook = a->beforeRenegotiate;
                a->pending = s;
                lk.unlock();
                if (hook) hook();
                VideoConfigResult vc;
                const VideoExchange x = exchangeVideoConfig(s, timeout, req, hevc, vc, &a->cancel);
                if (x == VideoExchange::Replaced) {
                    if (auto c = jl::auth::current()) c->hostReplaced(ch);
                }
                lk.lock();
                a->pending = kNoSocket;
                if (a->stopping) { closeSocket(s); break; }
                if (x != VideoExchange::Ok) {
                    // No ACK: this connection is not used. The next
                    // keepSession (or input) reconnects and asks again.
                    closeSocket(s);
                    ++a->stats.renegotiateFailures;
                    a->connecting = false;
                    a->nextTry = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRetryGapMs);
                    if (!jl::auth::mayConnect()) dropQueueLocked(*a);
                    continue;
                }
                ++a->stats.renegotiations;
                a->renegotiated = vc;
                // Item 5b: the queue below goes out as this ACK says.
                a->pointerSync = jl::hostinfo::pointerSyncFor(vc.hostInfo);
                a->liveness = jl::hostinfo::livenessFor(vc.hostInfo);  // H2 r9
                a->frameShown = jl::hostinfo::frameShownFor(vc.hostInfo);  // H7b
            }
            bool alive = true;
            if (a->liveness) {
                // H2 r9 (Pepper's review of 0d74abe, item 1): two pings
                // before anything else on a new connection. The host counts
                // no ping that is a connection's first frame (every viewer's
                // start-up ping is one), so the second one at least starts
                // its liveness timer, before the input flushed below; then
                // the UI thread keeps them coming (livenessTick).
                lk.unlock();
                alive = sendAllOn(s, livenessPings(2));
                lk.lock();
                if (a->stopping) { closeSocket(s); break; }
                if (alive) {
                    a->stats.livenessPings += 2;
                    a->lastLivenessPing = std::chrono::steady_clock::now();
                }
            }
            if (alive) alive = setNonBlocking(s, true);
            // r8 (Pepper's r7 review, item 1): each round (1) drops what aged
            // out, (2) sends the releases owed (including those that aging
            // just made owed), (3) only then sends the next input, or hands
            // the socket over when the queue is empty. An up that ages out
            // after the reconnect so reaches the Mac before the next key,
            // and at once when nothing else waits.
            while (alive && !a->stopping) {
                dropAgedLocked(*a, std::chrono::steady_clock::now());
                if (hasOwedLocked(*a)) {
                    // r6: ups owed since focus left go before any other input.
                    const Owed owed = takeOwedLocked(*a);
                    const Queued rel{owed.bytes, std::chrono::steady_clock::now(), Kind::Release, a->generation};
                    const Flush fl = flushOneLocked(*a, lk, s, rel);
                    if (fl == Flush::Sent) { a->stats.released += owed.count; continue; }
                    restoreOwedLocked(*a, owed);
                    if (fl == Flush::Failed) alive = false;
                    break;
                }
                if (a->queue.empty()) break;
                Queued q = std::move(a->queue.front());
                a->queue.pop_front();
                // r8: in flight from here until its first bytes are out.
                a->inflight = &q.bytes;
                a->inflightCancelled = false;
                if (a->beforeFlushSend) {
                    auto hook = a->beforeFlushSend;
                    lk.unlock();
                    hook();
                    lk.lock();
                }
                const Flush f = flushOneLocked(*a, lk, s, q);
                a->inflight = nullptr;
                a->inflightCancelled = false;
                if (f == Flush::Discarded) continue;
                if (f == Flush::Sent) { ++a->stats.flushed; continue; }
                ++a->stats.dropped;
                if (f == Flush::Failed) alive = false;
                break;
            }
            // The UI thread sends on it blocking (SO_SNDTIMEO), as before.
            if (alive && !setNonBlocking(s, false)) alive = false;
            if (a->stopping) { closeSocket(s); break; }
            a->connecting = false;
            if (!alive) {
                closeSocket(s);
                a->nextTry = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRetryGapMs);
                continue;
            }
            closeSocket(a->s);
            a->s = s;
            ++a->liveGen;  // H2 r9: its MRM1 socket is not named yet (notePointerUdp)
            a->liveUdp = authUdp;  // review of #106 r15 (bindUdpSession)
            ++a->stats.reconnects;
        }
    }

    // r5 (Pepper's r4 review, item 1): UI thread, lock held. A send on the
    // live socket failed: the socket stops being live and goes to the
    // worker, which reads a "replaced" notice still arriving on it and
    // closes it before any reconnect (workerLoop). Nothing waits here.
    static void handOverForNoticeLocked(Async& a, Socket live) {
        if (a.s != live || live == kNoSocket) return;
        closeSocket(a.noticeSock);  // not taken yet: only the newest matters
        a.noticeSock = live;
        a.s = kNoSocket;
        ++a.stats.noticeReads;
        a.cv.notify_all();
    }

    // UI thread. Sends at once when connected and nothing waits ahead of
    // it; otherwise queues the event and asks the worker for a reconnect.
    // Never waits for TCP connect or AUTH, and never sends under the lock.
    bool sendQueued(std::vector<uint8_t> b) {
        std::shared_ptr<Async> a = async_;
        pollHostNotice();  // r2: a "replaced" notice ends the attempt before this input goes anywhere
        const uint64_t ptr = lastPointer_.load(std::memory_order_relaxed);
        const uint64_t udp = lastPointerUdp_.load(std::memory_order_relaxed);
        // A button with the pointer position it was made at: 0x24 then the
        // button. Queued as that; live, and at flush time, the 0x24 becomes
        // a 0x27 POINTER_SYNC when the connection has it (H2).
        std::vector<uint8_t> click;
        if (isMouseButton(b) && (ptr >> 32)) {
            click = packet(0x24, {uint8_t(ptr >> 24), uint8_t(ptr >> 16), uint8_t(ptr >> 8), uint8_t(ptr)});
            click.insert(click.end(), b.begin(), b.end());
        }
        // A scroll, the same way to a Mac host: it scrolls where its cursor
        // is (#115 review, item 2).
        const bool scroll = isScroll(b) && (ptr >> 32);
        auto atPointer = [&](const std::vector<uint8_t>& frame) {
            std::vector<uint8_t> out =
                packet(0x24, {uint8_t(ptr >> 24), uint8_t(ptr >> 16), uint8_t(ptr >> 8), uint8_t(ptr)});
            out.insert(out.end(), frame.begin(), frame.end());
            return out;
        };
        Socket live = kNoSocket;
        std::vector<uint8_t> wire;
        Owed owed;
        Held held;
        bool failNow = false;  // tests (r3)
        {
            std::lock_guard<std::mutex> g(a->m);
            if (a->stopping) return false;
            if (!a->connecting && a->queue.empty()) live = a->s;
            if (live != kNoSocket) {
                // H2: on the live connection a button goes behind a
                // POINTER_SYNC when it has one. Without it (a Mac host) it
                // goes behind its 0x24 position, the same bytes as a queued
                // click: a Mac host presses wherever its cursor is, and the
                // pointer moves only by UDP, through the video agent and the
                // host's control relay. When that path is down (the relay
                // refuses the agent, a datagram is lost) the button alone
                // would press where the cursor last stopped. Same send call:
                // 12 more bytes per button frame, no extra syscall.
                if (!click.empty()) b = a->pointerSync ? withPointerSync(click, udp) : click;
                // A scroll to a Mac host goes behind its 0x24 only when the
                // pointer moved since this connection last got a position by
                // TCP: a run of wheel notches in one place goes alone after
                // the first. A Windows host (POINTER_SYNC) gets it alone.
                if (scroll && !a->pointerSync &&
                    !(a->tcpPosGen == a->liveGen && a->tcpPos == ptr && a->tcpPosUdp == udp))
                    b = atPointer(b);
                // Only this thread uses or closes a->s while no reconnect
                // runs, so what the Mac has down is noted here, before the
                // send. r6: ups still owed go first.
                if (hasOwedLocked(*a)) owed = takeOwedLocked(*a);
                wire = owed.bytes;
                const auto own = wireBytesLocked(*a, b);
                if (own.size() >= 12 && own[5] == 0x24 && own[6] == 0 && own[7] == 4) {  // a position goes out
                    a->tcpPos = (uint64_t(1) << 32) | (uint64_t(own[8]) << 24) | (uint64_t(own[9]) << 16) |
                                (uint64_t(own[10]) << 8) | uint64_t(own[11]);
                    a->tcpPosUdp = udp;
                    a->tcpPosGen = a->liveGen;
                }
                wire.insert(wire.end(), own.begin(), own.end());
                held = heldLocked(*a);
                noteWireLocked(*a, b);
                if (a->failLiveSends > 0) { --a->failLiveSends; failNow = true; }
            }
        }
        if (live != kNoSocket) {
            if (!failNow && (wire.empty() || sendAllOn(live, wire))) {
                if (owed.count) {
                    std::lock_guard<std::mutex> g(a->m);
                    a->stats.released += owed.count;
                }
                return true;
            }
            // r3 (Pepper's r2 review, item 1): read a "replaced" notice that
            // is still arriving before closing, or the next input would AUTH
            // and take the session back. r5 (Pepper's r4 review, item 1): the
            // worker reads it (up to kNoticeWaitMs) before the reconnect this
            // input asks for below, so the UI thread does not wait. Seen: the
            // reconnect finds mayConnect() false and drops the queue.
            std::lock_guard<std::mutex> g(a->m);
            restoreOwedLocked(*a, owed);
            // r6 (win01 hand test): the send failed (the Mac had already
            // reset the connection), so the Mac did not get these downs:
            // undo the note. The item waits for the reconnect below.
            restoreHeldLocked(*a, held);
            handOverForNoticeLocked(*a, live);
        }
        std::lock_guard<std::mutex> g(a->m);
        if (a->stopping) return false;
        if (!jl::auth::mayConnect()) {
            // The attempt ended (wrong password, lockout...): nothing to wait for.
            dropQueueLocked(*a);
            dropItemLocked(*a, b);
            ++a->stats.dropped;
            return false;
        }
        if (a->paused) {
            // r6: retries ran out. Moves, auto-repeat and the rest start no
            // new round; a fresh key press (resumeOnUserKey) does.
            // r7: dropped by the same rule: an up whose down the Mac has is
            // owed and goes first once a fresh key reconnects.
            dropItemLocked(*a, b);
            ++a->stats.dropped;
            ++a->stats.pausedDrops;
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        Kind kind = isMouseMove(b) ? Kind::Move : Kind::Event;
        uint64_t itemUdp = 0;
        if (!click.empty()) {
            // The pointer moves by UDP; the click waits here for TCP. Its
            // position goes in the same item, right in front of it.
            b = std::move(click);
            kind = Kind::PositionedClick;
            itemUdp = udp;
            ++a->stats.positioned;
        } else if (scroll) {
            if (b[5] == 0x22) b = atPointer(b);  // not yet given its position on the live path
            // A host with POINTER_SYNC gets the scroll alone (flush).
            kind = Kind::PositionedScroll;
        }
        enqueueLocked(*a, std::move(b), kind, now, itemUdp);
        if (!a->connecting && now >= a->nextTry) {
            a->connecting = true;
            a->wake = true;
            a->cv.notify_all();
        }
        return false;
    }

    std::vector<uint8_t> packet(uint8_t type, const std::vector<uint8_t>& payload) const {
        uint16_t n = static_cast<uint16_t>(payload.size());
        std::vector<uint8_t> b{'M','R','C','1',1,type,uint8_t(n >> 8),uint8_t(n)};
        b.insert(b.end(), payload.begin(), payload.end());
        return b;
    }

    bool sendAll(const uint8_t* p, size_t n) {
        size_t off = 0;
        while (off < n) {
            const long r = jl::net::sendSome(s_, p + off, n - off);
            if (r <= 0) return false;
            off += static_cast<size_t>(r);
        }
        return true;
    }

    bool recvExact(uint8_t* p, size_t n) {
        size_t off = 0;
        while (off < n) {
            const long r = jl::net::recvSome(s_, p + off, n - off);
            if (r <= 0) return false;
            off += static_cast<size_t>(r);
        }
        return true;
    }

    bool sendPacket(uint8_t type, const std::vector<uint8_t>& payload) {
        if (!ensureConnected()) return false;
        auto b = packet(type, payload);
        if (!sendAll(b.data(), b.size())) { close(); return false; }
        return true;
    }

    bool sendPacketRetry(uint8_t type, const std::vector<uint8_t>& payload) {
        if (async_) {
            if (sendQueued(packet(type, payload))) { ++sentEvents_; return true; }
            ++failures_;
            return false;
        }
        if (sendPacket(type, payload)) { ++sentEvents_; return true; }
        ++failures_;
        close();
        if (sendPacket(type, payload)) { ++sentEvents_; return true; }
        ++failures_;
        return false;
    }

    std::string localIp_, remoteIp_;
    uint16_t port_;
    Socket s_ = kNoSocket;
    uint32_t ioTimeoutMs_ = 100;
    jl::auth::Channel authChannel_ = jl::auth::Channel::Control;
    uint64_t udp_ = 0;  // r15: the UDP session s_ is bound to (bindUdpSession)
    std::shared_ptr<Async> async_;
    std::atomic<uint64_t> lastPointer_{0};  // 1 << 32 | nx << 16 | ny once known
    std::atomic<uint64_t> lastPointerUdp_{0};  // H2: MRM1 port << 32 | seq of that position (0: TCP)
    std::atomic<bool> pointerSync_{false};     // H2: POINTER_SYNC before buttons (Async::pointerSync once async)
    std::atomic<bool> liveness_{false};        // H2 r9: liveness pings (Async::liveness once async)
    std::atomic<bool> frameShown_{false};      // H7b: FRAME_SHOWN (Async::frameShown once async)
    uint64_t sentEvents_ = 0;
    uint64_t failures_ = 0;
};
