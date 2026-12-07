// JerisLink Windows host: the one-frame hand-off of the capture pipeline,
// the capture thread's stop and the waits it ends, and the percentile the
// stats line and --video-bench print.
//
// The capture thread (GDI, and since 2026-11-29 DDA) puts each grab here and
// the encode thread takes the newest one. One slot: a grab the encode thread
// has not taken yet is replaced by the next (counted in dropped()), so the
// encoder never works through a queue of old frames. Portable: host_test.cpp
// checks it on any platform.
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace jlh {

template <class T>
class LatestSlot {
public:
    // Never waits. `item` goes into the slot and comes back holding what the
    // slot held before: an untaken item (dropped, returns true) or the
    // buffer the consumer last swapped in. Items are swapped, never copied,
    // so three buffers (the producer's, the slot's, the consumer's) go round
    // with no allocation once they have grown.
    bool put(T& item) {
        std::unique_lock<std::mutex> l(m_);
        return putLocked(l, item);
    }

    // As put(), for an item begun under `epoch` (read with epoch() before
    // the grab started). An item from an earlier epoch is stale: it is not
    // put, `item` is left as it was, and put() returns false (counted in
    // stale() and dropped()).
    bool put(T& item, uint64_t epoch) {
        std::unique_lock<std::mutex> l(m_);
        if (epoch != epoch_) {
            ++puts_;
            ++stale_;
            ++dropped_;
            return false;
        }
        return putLocked(l, item);
    }

    // As put(item, epoch), but true when `item` went into the slot (a
    // replaced item included) and false only when it was stale and not put
    // (review of #102 r3: the gate counts a frame only once it is in the
    // slot).
    bool putCurrent(T& item, uint64_t epoch) {
        std::unique_lock<std::mutex> l(m_);
        if (epoch != epoch_) {
            ++puts_;
            ++stale_;
            ++dropped_;
            return false;
        }
        putLocked(l, item);
        return true;
    }

    // The current epoch. The producer reads it before it starts a grab and
    // passes it to put().
    uint64_t epoch() const { std::lock_guard<std::mutex> g(m_); return epoch_; }

    // Starts a new epoch (2026-11-29, a new viewer session): an item waiting
    // in the slot is dropped, and so is every item begun before this call
    // that is put later. Returns the new epoch.
    uint64_t advanceEpoch() {
        std::lock_guard<std::mutex> g(m_);
        ++epoch_;
        if (full_) {
            full_ = false;  // its buffer stays here and goes back to the producer on its next put
            ++stale_;
            ++dropped_;
        }
        return epoch_;
    }

    // Waits until an item is in the slot, `deadline` passes or close(). True
    // with the item swapped into `item` (the slot keeps the old one for the
    // producer). An item put before close() is still handed out.
    template <class C, class D>
    bool take(T& item, std::chrono::time_point<C, D> deadline) {
        std::unique_lock<std::mutex> l(m_);
        cv_.wait_until(l, deadline, [&] { return full_ || closed_; });
        if (!full_) return false;
        using std::swap;
        swap(slot_, item);
        full_ = false;
        ++takes_;
        return true;
    }

    // Wakes a waiting take() for good: it returns false from now on once the
    // slot is empty.
    void close() {
        {
            std::lock_guard<std::mutex> g(m_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    uint64_t puts() const { std::lock_guard<std::mutex> g(m_); return puts_; }
    uint64_t takes() const { std::lock_guard<std::mutex> g(m_); return takes_; }
    // Items never taken: replaced by a newer one, or stale.
    uint64_t dropped() const { std::lock_guard<std::mutex> g(m_); return dropped_; }
    // Items dropped by advanceEpoch(): waiting in the slot then, or begun before it.
    uint64_t stale() const { std::lock_guard<std::mutex> g(m_); return stale_; }

private:
    bool putLocked(std::unique_lock<std::mutex>& l, T& item) {
        using std::swap;
        swap(slot_, item);
        const bool replaced = full_;
        full_ = true;
        ++puts_;
        if (replaced) ++dropped_;
        l.unlock();
        cv_.notify_one();
        return replaced;
    }

    mutable std::mutex m_;
    std::condition_variable cv_;
    T slot_{};
    bool full_ = false;
    bool closed_ = false;
    uint64_t epoch_ = 0;
    uint64_t puts_ = 0, takes_ = 0, dropped_ = 0, stale_ = 0;
};

// The encode thread's side of a LatestSlot across viewer sessions
// (2026-11-29, review of #85). After a takeover the new viewer's first IDR
// could come from the picture converted for the old viewer (when no grab came
// before the take() deadline) or from a grab begun before the takeover. Now
// newSession() (a new AUTH, a takeover) starts a new slot epoch, which drops
// the grab waiting in the slot and every grab begun before it (one still
// running included), and forgets the cached picture. take() then hands out
// only grabs begun after newSession(), and picture() stays false until one
// has been taken: only then may the encode thread encode (the first IDR, a
// keyframe request, the static refresh). One thread only (the encode thread).
template <class T>
class SessionFeed {
public:
    explicit SessionFeed(LatestSlot<T>& slot) : slot_(slot) {}

    void newSession() {
        slot_.advanceEpoch();
        picture_ = false;
    }

    template <class C, class D>
    bool take(T& item, std::chrono::time_point<C, D> deadline) {
        if (!slot_.take(item, deadline)) return false;
        picture_ = true;
        return true;
    }

    // True once a grab of this session was taken.
    bool picture() const { return picture_; }

private:
    LatestSlot<T>& slot_;
    bool picture_ = false;
};

// The capture thread's side of a new session with DDA (2026-11-29).
// Duplication hands out a frame only when the desktop changed, so on a still
// desktop no grab would begin after newSession() and the new viewer would get
// no picture until something moved. Instead, when an acquire begun under the
// slot's current epoch times out (nothing changed since the last frame
// duplication handed out, whose copy capture still holds) and no grab has
// been put under that epoch yet, the thread puts that copy again under it:
// the desktop as it is now, after the session began. One thread only (the
// capture thread).
class RepeatOnNewSession {
public:
    // acquire() under `epoch` returned 0 (timed out): put the held frame again?
    bool wanted(uint64_t epoch) const { return !put_ || epoch != epoch_; }
    // A grab begun under `epoch` was put (a stale put included: the next
    // pass reads the newer epoch and asks again).
    void put(uint64_t epoch) {
        put_ = true;
        epoch_ = epoch;
    }

private:
    bool put_ = false;
    uint64_t epoch_ = 0;
};

// H7a, review of #102 r2: the agent's desktop gate (host_service.hpp,
// LockGate) counts each closing (`closings`: open to closed, a lock event,
// the lock events lost). A frame goes to the viewer only when the gate is
// open as it is handed out and the count has not moved since the grab
// began: one captured while the gate closed and opened again in between
// (a lock and an unlock, a UAC prompt) is dropped, not handed out late.
inline bool gateHandOut(bool gateOpenNow, uint64_t closingsAtGrab, uint64_t closingsNow) {
    return gateOpenNow && closingsAtGrab == closingsNow;
}

// Review of #102 r3: the hand-out itself, under the gate's lock `m` (the
// lock session events are recorded under). `ask(closingsNow)` asks the
// gate (true: open) and sets its count of closings; when gateHandOut lets
// the frame go, `publish()` puts it where the encoder takes it (true: it is
// there) and only then `count()` counts it. All three run before `m` is
// let go, so a lock event (which takes `m`) comes either before the check,
// and the frame is not published, or after the frame is published and
// counted: never between them. Lock order: `m`, then whatever publish()
// takes (the slot's own lock); nothing takes them the other way round.
template <class Mutex, class Ask, class Publish, class Count>
bool handOutUnder(Mutex& m, uint64_t closingsAtGrab, Ask&& ask, Publish&& publish, Count&& count) {
    std::lock_guard<Mutex> g(m);
    uint64_t closingsNow = 0;
    const bool openNow = ask(closingsNow);
    if (!gateHandOut(openNow, closingsAtGrab, closingsNow)) return false;
    if (!publish()) return false;
    count();
    return true;
}

// Review of #104 r15 (item 1): the gate's own record of what crossed it,
// kept under the gate's lock, so a log can put input in order against the
// gate closing without the clock. `seq` moves by one at each desktop.gate
// line (line()), at each SendInput the gate let through (`sent`, counted
// before the call whether or not Windows takes the events) and at each
// input the gate refused because it was closed (`refused`). Logging only:
// nothing reads it to decide anything.
struct GateRecord {
    uint64_t seq = 0;
    uint64_t sent = 0;
    uint64_t refused = 0;
    void line() { ++seq; }
};

// " gate_seq=<n> gate_sent=<n> gate_refused=<n>", as the desktop.gate and
// stats lines end with it.
inline std::string gateRecordText(const GateRecord& r) {
    return " gate_seq=" + std::to_string(r.seq) + " gate_sent=" + std::to_string(r.sent) +
           " gate_refused=" + std::to_string(r.refused);
}

// Review of #102 r4: input's check and its injection, the same way, under
// the gate's lock `m`. `ask()` asks the gate (true: open); only then does
// `send()` hand the events to Windows (true: Windows took them all), and
// `m` is let go only after send() returns. A lock event (which takes `m`)
// therefore comes before the check, and nothing is sent, or after the
// events went in: never between the check and the injection. False: the
// gate is closed (send() not called) or send() failed. Lock order: `m`,
// and send() takes none of the gate's locks. `record` (guarded by `m`)
// counts the refusal or the send in the same step, after ask() (which may
// write the desktop.gate line that closes the gate) and before send().
template <class Mutex, class Ask, class Send>
bool injectUnder(Mutex& m, GateRecord& record, Ask&& ask, Send&& send) {
    std::lock_guard<Mutex> g(m);
    if (!ask()) {
        ++record.seq;
        ++record.refused;
        return false;
    }
    ++record.seq;
    ++record.sent;
    return send();
}

// H7b r4 (review of #106 r4, item 2): one packet of a frame of desktop
// visit `visit` (0: of none), or a NACK repair of one, right before the
// socket write, under the gate's lock `m`. Pacing may have waited a while
// by then, so the input desktop is named again here (`nameNow()`, empty
// when it cannot be opened or named) and the gate told of it
// (`hear(name)`: a new name is a new visit); `epoch()` is the gate's visit
// after that. `send()` runs, with `m` still held, only when the name is
// known and the visit is still `visit`. False: held back, send() not
// called. Lock order: `m`, then what send() takes; send() takes none of
// the gate's locks.
template <class Mutex, class NameNow, class Hear, class Epoch, class Send>
bool sendOnVisitUnder(Mutex& m, uint64_t visit, NameNow&& nameNow, Hear&& hear, Epoch&& epoch, Send&& send) {
    std::lock_guard<Mutex> g(m);
    const auto name = nameNow();
    hear(name);
    if (visit == 0 || name.empty() || epoch() != visit) return false;
    send();
    return true;
}

// The same for DDA's staging copy (capture.cpp, repeat()): it holds the
// desktop as it was when the copy was made, under `closingsAtCopy`. It may
// go out again only while the gate is open and has not closed since; once
// the count moved the copy is dropped for good (a gate closed is not "no
// new frame"), and only a frame acquired after the gate opened again is
// handed out.
inline bool stagedCopyUsable(bool staged, uint64_t closingsAtCopy, bool gateOpenNow, uint64_t closingsNow) {
    return staged && gateHandOut(gateOpenNow, closingsAtCopy, closingsNow);
}

// The capture thread's stop (2026-11-29, review of #86). Its pacing wait
// (one --fps interval: 1 s at --fps 1) and DDA's wait for the readback of a
// frame (pollUntil) end at stop(), so stop() does not wait for them to run
// out. Any thread.
class StopFlag {
public:
    void stop() {
        {
            std::lock_guard<std::mutex> g(m_);
            stop_ = true;
        }
        cv_.notify_all();
    }

    bool stopped() const {
        std::lock_guard<std::mutex> g(m_);
        return stop_;
    }

    // Waits until `deadline` or stop(): true when stopped.
    template <class C, class D>
    bool waitUntil(std::chrono::time_point<C, D> deadline) const {
        std::unique_lock<std::mutex> l(m_);
        cv_.wait_until(l, deadline, [&] { return stop_; });
        return stop_;
    }

private:
    mutable std::mutex m_;
    mutable std::condition_variable cv_;
    bool stop_ = false;
};

// Calls ready() until it returns true (true) or `stop` is stopped (false;
// a null `stop` never is). For `spin` after the first call it tries again at
// once (yielding the processor), then every `nap`, each nap ended at once by
// stop(). DDA's readback (2026-11-29, review of #86): a blocking Map waited
// for the copy however long it took, holding stop() with it; Map with
// DO_NOT_WAIT is tried this way instead. The spin keeps a readback that
// takes 2 ms from waiting a whole timer tick (about 15.6 ms on Windows).
template <class F>
bool pollUntil(F&& ready, const StopFlag* stop, std::chrono::microseconds spin, std::chrono::microseconds nap) {
    using Clock = std::chrono::steady_clock;
    const auto t0 = Clock::now();
    for (;;) {
        if (ready()) return true;
        if (stop && stop->stopped()) return false;
        if (Clock::now() - t0 < spin) {
            std::this_thread::yield();
        } else if (stop) {
            if (stop->waitUntil(Clock::now() + nap)) return false;
        } else {
            std::this_thread::sleep_for(nap);
        }
    }
}

// Nearest-rank percentile, q in [0, 1]: the smallest value with at least
// q of the values at or below it (q = 0.5 of {1, 2, 3, 4} is 2). Reorders
// v. 0 when v is empty.
inline double percentile(std::vector<double>& v, double q) {
    if (v.empty()) return 0.0;
    if (q < 0) q = 0;
    if (q > 1) q = 1;
    size_t rank = size_t(q * double(v.size()) + 0.999999999);  // ceil, without <cmath>
    if (rank < 1) rank = 1;
    if (rank > v.size()) rank = v.size();
    std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(rank - 1), v.end());
    return v[rank - 1];
}

}  // namespace jlh
