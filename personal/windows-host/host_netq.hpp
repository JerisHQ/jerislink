// JerisLink Windows host, H6: network quality (design doc 2026-11-27, H6).
//
// The macOS host's NACK retransmit and ABR, on the same wire: the viewer
// asks for lost MR02 packets with MRM1 0x41 and this host resends them from
// a short cache (byte for byte the originals, plus MR02 flag 0x04); the
// viewer's MRM1 0x42 receiver reports drive the AbrController the viewer
// tests share (../windows-client/abr.hpp, the Swift one's C++ copy), and
// the encoder bitrate, the retransmit budget and the pace rate follow it.
// Swift: UDPFrameSender.swift (RetransmitFrameCache, RetransmitBudget,
// retransmit, packetIndices, abrWindow, setVideoBitrate) and
// AbrController.swift (AbrHost). Platform-free: host_test.cpp runs the
// same code against the viewer's own receiver (video_receiver.hpp).
#pragma once

#include "host_protocol.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace jlh::netq {

// One frame's MR02 datagrams before the session's tag goes on
// (packetizeMr02ToSeal), as the cache keeps them.
using Packets = std::vector<std::vector<uint8_t>>;

constexpr uint8_t kMr02Retransmit = 0x04;  // the macOS host's flag

// The resent copy: the original byte for byte, plus flag 0x04.
inline std::vector<uint8_t> retransmitCopy(const std::vector<uint8_t>& original) {
    std::vector<uint8_t> p = original;
    if (p.size() > 5) p[5] |= kMr02Retransmit;
    return p;
}

// Packet indices for NACK ranges, sorted and without duplicates; ranges past
// the end of the frame are clipped; (0, 0xFFFF) is the whole frame.
// Swift: UDPFrameSender.packetIndices.
inline std::vector<size_t> packetIndices(const std::vector<NackRange>& ranges, size_t packetCount) {
    std::vector<size_t> out;
    if (packetCount == 0) return out;
    std::vector<bool> wanted(packetCount, false);
    for (const auto& r : ranges) {
        if (r.wholeFrame()) {
            out.resize(packetCount);
            for (size_t i = 0; i < packetCount; ++i) out[i] = i;
            return out;
        }
        const size_t start = r.start;
        const size_t end = std::min(start + size_t(r.count), packetCount);
        for (size_t i = start; i < end; ++i) wanted[i] = true;
    }
    for (size_t i = 0; i < packetCount; ++i)
        if (wanted[i]) out.push_back(i);
    return out;
}

// Frames kept for NACK retransmit. A frame leaves the cache when it is
// older than 250 ms, or when the cache holds more than 4 MiB or 32 frames
// (oldest first). A frame id that goes backwards drops the old frames.
// Swift: RetransmitFrameCache. Here each frame also carries the session
// generation it went to: only a NACK of that session finds it.
class RetransmitCache {
public:
    static constexpr uint64_t kMaxAgeUs = 250'000;
    static constexpr size_t kMaxBytes = 4 * 1024 * 1024;
    static constexpr size_t kMaxFrames = 32;

    struct Entry {
        uint64_t gen = 0, frameId = 0;
        std::shared_ptr<const Packets> packets;
        size_t bytes = 0;
        uint64_t insertedUs = 0;
        uint64_t visit = 0;  // H7b r3: the desktop visit its picture is of (0: none)
    };

    void insert(uint64_t gen, uint64_t frameId, std::shared_ptr<const Packets> packets, uint64_t nowUs,
                uint64_t visit = 0) {
        if (!packets) return;
        if (!entries_.empty() && frameId <= entries_.back().frameId) {
            clear();
            ++resets_;
        }
        Entry e;
        e.gen = gen;
        e.frameId = frameId;
        e.visit = visit;
        for (const auto& p : *packets) e.bytes += p.size();
        e.packets = std::move(packets);
        e.insertedUs = nowUs;
        bytes_ += e.bytes;
        entries_.push_back(std::move(e));
        evict(nowUs);
    }
    void evict(uint64_t nowUs) {
        while (!entries_.empty() &&
               (entries_.size() > kMaxFrames || bytes_ > kMaxBytes || expired(entries_.front(), nowUs))) {
            bytes_ -= entries_.front().bytes;
            entries_.pop_front();
        }
    }
    // The newest entry for (gen, frame id) that has not expired.
    const Entry* lookup(uint64_t gen, uint64_t frameId, uint64_t nowUs) const {
        for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
            if (it->frameId != frameId) continue;
            if (it->gen != gen || expired(*it, nowUs)) return nullptr;
            return &*it;
        }
        return nullptr;
    }
    // H7b r3 (review of #106 r3, item 2): forgets every frame of session
    // `gen` and desktop visit `visit`; how many. A NACK of one then misses
    // (the caller asks for a keyframe).
    size_t dropVisit(uint64_t gen, uint64_t visit) {
        const size_t before = entries_.size();
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->gen == gen && it->visit == visit) {
                bytes_ -= it->bytes;
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        return before - entries_.size();
    }
    void clear() {
        entries_.clear();
        bytes_ = 0;
    }
    size_t frames() const { return entries_.size(); }
    size_t bytes() const { return bytes_; }
    uint64_t resets() const { return resets_; }

private:
    static bool expired(const Entry& e, uint64_t nowUs) { return nowUs > e.insertedUs && nowUs - e.insertedUs > kMaxAgeUs; }
    std::deque<Entry> entries_;  // oldest first
    size_t bytes_ = 0;
    uint64_t resets_ = 0;
};

// At most 20% of the video bitrate in any 100 ms window (sliding: a send
// stays counted for 100 ms after it went out). A NACK that does not fit is
// dropped whole and the caller asks for a keyframe instead. A clock that
// went backwards empties the window. Swift: RetransmitBudget.
class RetransmitBudget {
public:
    static constexpr uint64_t kWindowUs = 100'000;
    explicit RetransmitBudget(int kbps) { setKbps(kbps); }
    // bitrate/8 bytes a second, /10 per 100 ms, 20% of that.
    void setKbps(int kbps) { bytesPerWindow_ = std::max<size_t>(1, size_t(std::max(1, kbps)) * 1000 / 8 / 10 / 5); }
    size_t bytesPerWindow() const { return bytesPerWindow_; }
    size_t used() const { return used_; }
    bool take(size_t bytes, uint64_t nowUs) {
        while (!sends_.empty() && (nowUs < sends_.front().first || nowUs - sends_.front().first >= kWindowUs)) {
            used_ -= sends_.front().second;
            sends_.pop_front();
        }
        if (used_ + bytes > bytesPerWindow_) return false;
        sends_.emplace_back(nowUs, bytes);
        used_ += bytes;
        return true;
    }

private:
    size_t bytesPerWindow_ = 1;
    size_t used_ = 0;
    std::deque<std::pair<uint64_t, size_t>> sends_;
};

// The macOS host's split of the link between video and audio: the video
// encoder gets the ABR (or fixed) bitrate minus the Opus reservation (128
// kbit/s plus MRA1 and UDP/IPv4 headers at 100 packets a second, 170
// kbit/s rounded up), never below half of it. Swift: videoBps in
// JerisLinkHostMain.swift, MRA1.opusReserveKbps.
constexpr uint32_t kOpusReserveKbps = 170;
inline uint32_t videoKbps(uint32_t totalKbps, bool audio) {
    if (!audio) return totalKbps;
    return std::max(totalKbps > kOpusReserveKbps ? totalKbps - kOpusReserveKbps : 0u, totalKbps / 2);
}
// The pace rate follows ABR as the Mac's does with udpPaceAuto: Pacer's
// 4 x bitrate (40 to 400 Mbit/s) of the total, rounded up to whole Mbit/s.
inline int paceBitrateMbps(uint32_t totalKbps) { return int(std::max<uint32_t>(1, (totalKbps + 999) / 1000)); }

// What one NACK did. Swift: UDPFrameSender.RetransmitResult. QueueFull
// (Windows only): the resends already waiting fill the queue's cap; the
// caller asks for a keyframe, as for OverBudget.
enum class NackResult { Disabled, Held, Miss, OverBudget, QueueFull, Sent };
inline const char* nackResultName(NackResult r) {
    switch (r) {
    case NackResult::Disabled: return "disabled";
    case NackResult::Held: return "held";
    case NackResult::Miss: return "miss";
    case NackResult::OverBudget: return "over_budget";
    case NackResult::QueueFull: return "queue_full";
    case NackResult::Sent: return "sent";
    }
    return "?";
}

// A resend waiting for the pacer: the packet (flag 0x04 already set, no tag
// yet), the session generation it may go to, and when it was queued.
// H7b r3 (review of #106 r3, items 1 and 2): also its frame, its index in
// that frame and the desktop visit the frame's picture is of (0: none), so
// the sender drops it once that visit is over, and counts it as that
// packet sent when it goes (SentFrames).
struct Resend {
    uint64_t gen = 0;
    std::vector<uint8_t> packet;
    uint64_t queuedUs = 0;
    uint64_t frameId = 0;
    size_t index = 0;
    uint64_t visit = 0;
};

// The state the video sender (encode thread), the MRM1 thread (NACKs,
// receiver reports) and the resend thread share, under one lock. Swift:
// the cache, budget, pending queue and send-cadence slope of
// UDPFrameSender.
//
// Pepper's H6 r1 review, item 3: the waiting resends are copies of their
// own, and the budget only limits how fast they are queued, so a sender
// that stalls must not pile them up. The queue holds at most 2048 packets
// and 2 MiB (a NACK that would pass either is refused whole: QueueFull),
// and a resend queued more than 250 ms ago (the cache's age) is dropped
// when the queue is next touched, at the latest when a sender takes it.
class Retransmitter {
public:
    static constexpr size_t kMaxPendingPackets = 2048;
    static constexpr size_t kMaxPendingBytes = 2 * 1024 * 1024;
    static constexpr uint64_t kMaxPendingAgeUs = RetransmitCache::kMaxAgeUs;

    struct Stats {
        uint64_t nackRx = 0, packetsResent = 0, bytesResent = 0, miss = 0, overBudget = 0, held = 0, disabled = 0;
        size_t cacheFrames = 0, cacheBytes = 0, budgetBytes = 0, pending = 0, pendingBytes = 0;
        uint64_t cacheResets = 0, pendingDropped = 0;
        // NACKs refused by the queue's cap; resends dropped as too old; and
        // resends dropped because their viewer was refused (refuseSession,
        // or a held NACK), the one in hand included.
        uint64_t queueFull = 0, pendingExpired = 0, pendingRefused = 0;
        // H7b r3: resends dropped because their desktop visit was over
        // (dropVisit), the one in hand included.
        uint64_t pendingOldVisit = 0;
    };
    struct AbrWindow {
        int queueMax = 0;
        uint64_t overBudgetTotal = 0;
        jl::ArrivalSlope::Window sendSlope;
    };

    Retransmitter(bool enabled, uint32_t totalKbps, double nominalFrameMs)
        : enabled_(enabled), budget_(int(totalKbps)), sendSlope_(nominalFrameMs) {}

    bool enabled() const { return enabled_; }

    // Encode thread: the encoder handed over frame `frameId` (ABR's
    // send-cadence slope, abr.hpp compensateSlope). Swift: noteFrameCadence.
    void noteFrameCadence(uint64_t frameId, double nowMs) {
        std::lock_guard<std::mutex> g(m_);
        sendSlope_.onPacket(frameId, false, nowMs);
    }
    // Encode thread, before the frame's first packet leaves (as the Mac):
    // keep it for NACKs of session `gen`. H7b r3: `visit`, the desktop
    // visit its picture is of, goes with each of its resends.
    void noteFrame(uint64_t gen, uint64_t frameId, std::shared_ptr<const Packets> packets, uint64_t nowUs,
                   uint64_t visit = 0) {
        if (!enabled_) return;
        std::lock_guard<std::mutex> g(m_);
        cache_.insert(gen, frameId, std::move(packets), nowUs, visit);
    }

    // MRM1 thread, for a NACK of session `gen` the listener accepted (tag,
    // format, anti-replay). Sent: the packets wait for the pacer
    // (takeResend). Miss, OverBudget and QueueFull: the caller asks for a
    // keyframe. `held`: the viewer is refused (blocked, or the lockdown; the
    // Mac's streamOpen gate): nothing goes, and the resends of that session
    // still waiting are dropped too.
    NackResult onNack(uint64_t gen, uint64_t frameId, const std::vector<NackRange>& ranges, uint64_t nowUs,
                      bool held = false, size_t* packetsOut = nullptr) {
        std::lock_guard<std::mutex> g(m_);
        ++stats_.nackRx;
        if (packetsOut) *packetsOut = 0;
        if (!enabled_) { ++stats_.disabled; return NackResult::Disabled; }
        if (held) {
            ++stats_.held;
            stats_.pendingRefused += purgeLocked(gen);
            return NackResult::Held;
        }
        cache_.evict(nowUs);
        const auto* e = cache_.lookup(gen, frameId, nowUs);
        if (!e) { ++stats_.miss; return NackResult::Miss; }
        const auto idx = packetIndices(ranges, e->packets->size());
        size_t bytes = 0;
        for (size_t i : idx) bytes += (*e->packets)[i].size();
        expireLocked(nowUs);
        if (pending_.size() + idx.size() > kMaxPendingPackets || pendingBytes_ + bytes > kMaxPendingBytes) {
            ++stats_.queueFull;
            return NackResult::QueueFull;
        }
        if (!budget_.take(bytes, nowUs)) { ++stats_.overBudget; return NackResult::OverBudget; }
        for (size_t i : idx) pending_.push_back(Resend{gen, retransmitCopy((*e->packets)[i]), nowUs, frameId, i, e->visit});
        pendingBytes_ += bytes;
        stats_.packetsResent += idx.size();
        stats_.bytesResent += bytes;
        if (packetsOut) *packetsOut = idx.size();
        cv_.notify_one();
        return NackResult::Sent;
    }

    // Senders: the oldest resend waiting that is not too old at `nowUs`
    // (the clock onNack was given), if any.
    bool takeResend(Resend& out, uint64_t nowUs) {
        std::lock_guard<std::mutex> g(m_);
        expireLocked(nowUs);
        return popLocked(out);
    }
    // The resend thread: waits up to `timeout` for one; `nowUs()` is that
    // clock, read when one is there.
    template <class Rep, class Period, class Now>
    bool waitResend(Resend& out, std::chrono::duration<Rep, Period> timeout, Now&& nowUs) {
        const auto until = std::chrono::steady_clock::now() + timeout;
        std::unique_lock<std::mutex> g(m_);
        for (;;) {
            if (!cv_.wait_until(g, until, [&] { return !pending_.empty(); })) return false;
            expireLocked(nowUs());
            if (popLocked(out)) return true;
        }
    }
    // A sender found a resend's session gone: it and every other waiting
    // resend of that session are dropped.
    void dropSession(uint64_t gen) {
        std::lock_guard<std::mutex> g(m_);
        stats_.pendingDropped += purgeLocked(gen) + 1;
    }
    // A sender found the viewer of a resend refused right before it would
    // have left (paceThenSend): it and every waiting resend of that session
    // are dropped. The Mac's drainRetransmits: removeAll on a refusal.
    void refuseSession(uint64_t gen) {
        std::lock_guard<std::mutex> g(m_);
        stats_.pendingRefused += purgeLocked(gen) + 1;
    }
    // H7b r3 (review of #106 r3, item 2): the desktop visit `visit` of
    // session `gen` is over (a sender found so right before a packet of it
    // would have left): its frames leave the cache and its waiting resends
    // are dropped; `inHand`, one a sender took already counts too. How
    // many resends were dropped.
    size_t dropVisit(uint64_t gen, uint64_t visit, bool inHand) {
        std::lock_guard<std::mutex> g(m_);
        cache_.dropVisit(gen, visit);
        const size_t before = pending_.size();
        for (const auto& r : pending_)
            if (r.gen == gen && r.visit == visit) pendingBytes_ -= r.packet.size();
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(),
                                      [&](const Resend& r) { return r.gen == gen && r.visit == visit; }),
                       pending_.end());
        const size_t n = before - pending_.size() + (inHand ? 1 : 0);
        stats_.pendingOldVisit += n;
        return n;
    }
    void wake() { cv_.notify_all(); }

    // ABR input for one receiver report. Windows sends each frame inline on
    // the encode thread, so no frames queue at the pacer: queueMax is 0
    // (a slow send shows as a slower cadence, which sendSlope measures).
    AbrWindow abrWindow() {
        std::lock_guard<std::mutex> g(m_);
        AbrWindow w;
        w.queueMax = 0;
        w.overBudgetTotal = stats_.overBudget;
        w.sendSlope = sendSlope_.take();
        return w;
    }

    // The ABR bitrate changed: the budget follows it (the total, as the Mac).
    void setTotalKbps(uint32_t kbps) {
        std::lock_guard<std::mutex> g(m_);
        budget_.setKbps(int(kbps));
    }
    // New viewer session: old frames can no longer be asked for.
    void clear() {
        std::lock_guard<std::mutex> g(m_);
        cache_.clear();
        pending_.clear();
        pendingBytes_ = 0;
    }
    // Capture restart (another size): as a new session, and the send
    // cadence starts again (Swift: captureRestarted).
    void captureRestarted() {
        std::lock_guard<std::mutex> g(m_);
        cache_.clear();
        pending_.clear();
        pendingBytes_ = 0;
        sendSlope_.reset();
    }

    Stats stats() {
        std::lock_guard<std::mutex> g(m_);
        Stats s = stats_;
        s.cacheFrames = cache_.frames();
        s.cacheBytes = cache_.bytes();
        s.cacheResets = cache_.resets();
        s.budgetBytes = budget_.bytesPerWindow();
        s.pending = pending_.size();
        s.pendingBytes = pendingBytes_;
        return s;
    }

private:
    bool popLocked(Resend& out) {
        if (pending_.empty()) return false;
        pendingBytes_ -= pending_.front().packet.size();
        out = std::move(pending_.front());
        pending_.pop_front();
        return true;
    }
    // Oldest first: they were queued in clock order.
    void expireLocked(uint64_t nowUs) {
        while (!pending_.empty() && nowUs > pending_.front().queuedUs &&
               nowUs - pending_.front().queuedUs > kMaxPendingAgeUs) {
            pendingBytes_ -= pending_.front().packet.size();
            pending_.pop_front();
            ++stats_.pendingExpired;
        }
    }
    // Drops every waiting resend of session `gen`; how many.
    size_t purgeLocked(uint64_t gen) {
        const size_t before = pending_.size();
        for (const auto& r : pending_)
            if (r.gen == gen) pendingBytes_ -= r.packet.size();
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const Resend& r) { return r.gen == gen; }),
                       pending_.end());
        return before - pending_.size();
    }

    const bool enabled_;
    std::mutex m_;
    std::condition_variable cv_;
    RetransmitCache cache_;
    RetransmitBudget budget_;
    std::deque<Resend> pending_;
    size_t pendingBytes_ = 0;
    jl::ArrivalSlope sendSlope_;
    Stats stats_;
};

// One resend a sender took, in the order the Mac's drainRetransmits keeps
// (Pepper's H6 r1 review, item 2): the pacing wait first; then the viewer
// is asked again (`refused()`, the guard's answer at that moment), so a
// block or lockdown that came in while the resend waited in the queue or
// at the pacer stops it; then `send(r)`. A refusal drops it and every
// resend of its session still waiting. False when it did not go to send.
template <class Pace, class Refused, class Send>
bool paceThenSend(Retransmitter& q, const Resend& r, Pace&& pace, Refused&& refused, Send&& send) {
    pace(r.packet.size());
    if (refused()) {
        q.refuseSession(r.gen);
        return false;
    }
    send(r);
    return true;
}

// H7b r3 (review of #106 r3, item 1): which frames went out whole. A frame
// counts as sent to its viewer (the desktop gate's frameSent(), which lets
// that viewer's FRAME_SHOWN for it prove the visit) only once each of its
// packets went to the socket at least once: in the frame's own send or in
// a NACK repair. A frame none of whose packets went (or one with a packet
// that never did) never counts. A packet the test link (--test-*) lost
// counts as gone, as it does in the frame's own count.
// The encode thread (begin, the frame's packets) and the resend thread
// (repairs) both call it; it has its own lock and takes no other.
class SentFrames {
public:
    static constexpr size_t kKept = 128;

    // Frame `frameId` of session `gen`, a picture of desktop visit `visit`,
    // in `packets` packets, is about to go out. Ignored for no packets.
    void begin(uint64_t gen, uint64_t frameId, uint64_t visit, size_t packets) {
        if (packets == 0) return;
        std::lock_guard<std::mutex> g(m_);
        Entry e;
        e.gen = gen;
        e.frameId = frameId;
        e.visit = visit;
        e.went.assign(packets, false);
        e.missing = packets;
        frames_.push_back(std::move(e));
        while (frames_.size() > kKept) frames_.pop_front();
    }
    // Packet `index` of that frame went. The frame's visit, once: when this
    // packet is the last of it to go for the first time.
    std::optional<uint64_t> sent(uint64_t gen, uint64_t frameId, size_t index) {
        std::lock_guard<std::mutex> g(m_);
        for (auto it = frames_.rbegin(); it != frames_.rend(); ++it) {
            if (it->gen != gen || it->frameId != frameId) continue;
            if (index >= it->went.size() || it->went[index]) return std::nullopt;
            it->went[index] = true;
            if (--it->missing != 0) return std::nullopt;
            return it->visit;
        }
        return std::nullopt;
    }
    size_t size() const {
        std::lock_guard<std::mutex> g(m_);
        return frames_.size();
    }

private:
    struct Entry {
        uint64_t gen = 0, frameId = 0, visit = 0;
        std::vector<bool> went;
        size_t missing = 0;
    };
    mutable std::mutex m_;
    std::deque<Entry> frames_;  // oldest first
};

// H7b r4 (review of #106 r4, item 1): one packet of a frame, in its own
// send or a NACK repair, through the test link (--test-*; `pass()`, true:
// it goes on to the socket; true with no test link) and then the socket
// (`write()`, true: the socket took it). A packet the test link loses is
// gone as far as the link simulation's stats go (`lost`), but it never
// reached the socket, so only a packet the socket took counts toward its
// frame in `frames` (`whole`: the frame's visit when this packet was the
// last of it to go).
struct PacketSend {
    bool lost = false;  // the test link dropped it before the socket
    bool took = false;  // the socket took it
    std::optional<uint64_t> whole;
};
template <class Pass, class Write>
PacketSend sendCounted(SentFrames& frames, uint64_t gen, uint64_t frameId, size_t index, Pass&& pass, Write&& write) {
    PacketSend r;
    if (!pass()) {
        r.lost = true;
        return r;
    }
    r.took = write();
    if (r.took) r.whole = frames.sent(gen, frameId, index);
    return r;
}

// Windows only: the delay evidence for a host the viewer cannot measure
// (AbrHost, slow host). The viewer's 0x42 already carries rtt_ms (offset
// 27): its ping RTT (0x43 every second, the host's 0x44 echo), smoothed by
// 1/8 a ping, 0 until the first echo. The echo leaves on the same path as
// the video, so a queue that builds on that path raises it. Over the last
// 4 s of reports (at least 3 s):
//   flat:    highest and lowest in the window at most 2 ms apart (the
//            rounding of the smoothed value and a little jitter): the RTT
//            holds, no queue builds. Counts as clear, as the relay jitter
//            gate's flat.
//   rising:  the RTT now more than 2 ms over the window's lowest. The rise
//            over the window becomes a slope in the controller's unit (0.1
//            ms per 250 ms), at least 1.1 ms so it is never clear; above
//            4 ms twice it steps down ("delay").
//   falling: neither: the smoothed RTT is coming down from an earlier
//            queue. It lags the real RTT by seconds, so a new build-up can
//            hide under it: no evidence either way, unknown.
//   unknown: rtt_ms 0, no ping of this session echoed in the last 2.5 s (a
//            stale RTT is no evidence), or under 3 s of history: neither
//            clear nor delay, as the Mac's unknown slope.
// The smoothing makes this slower than the viewer's own slope: a steady
// build-up shows at 1/8 of its size after a second, so a step down comes
// seconds after the Mac's would; and after a queue the smoothed RTT takes
// tens of seconds to hold still again, so the climb back waits that long.
class RttTrend {
public:
    static constexpr uint64_t kWindowMs = 4000;     // as SlopeFilter's 16 reports
    static constexpr uint64_t kMinSpanMs = 3000;
    static constexpr uint64_t kPingFreshMs = 2500;  // a ping a second; one may be lost
    static constexpr int kFlatRiseMs = 2;
    static constexpr int kNotClear01Ms = 11;        // AbrController: clear only up to 1 ms per 250 ms

    enum class State { Unknown, Flat, Rising, Falling };
    struct Reading {
        State state = State::Unknown;
        int riseMs = 0, slope01Ms = 0;
        // As the controller's slope input.
        jl::SlopeEstimate estimate() const {
            if (state == State::Flat) return {false, 0, true};
            if (state == State::Rising) return {true, slope01Ms, false};
            return {};
        }
    };

    Reading onReport(uint64_t nowMs, uint16_t rttMs, bool pingFresh) {
        if (rttMs == 0 || !pingFresh || (!h_.empty() && nowMs < h_.back().first)) {
            reset();
            return {};
        }
        h_.emplace_back(nowMs, int(rttMs));
        while (nowMs - h_.front().first > kWindowMs) h_.pop_front();
        const uint64_t span = nowMs - h_.front().first;
        if (span < kMinSpanMs) return {};
        int lowest = h_.front().second, highest = lowest;
        for (const auto& s : h_) {
            lowest = std::min(lowest, s.second);
            highest = std::max(highest, s.second);
        }
        Reading r;
        r.riseMs = int(rttMs) - lowest;
        if (r.riseMs <= kFlatRiseMs) {
            r.state = highest - lowest <= kFlatRiseMs ? State::Flat : State::Falling;
            return r;
        }
        r.state = State::Rising;
        const int64_t slope = (int64_t(r.riseMs) * 10 * int64_t(jl::kReceiverReportIntervalMs) + int64_t(span / 2)) /
                              int64_t(span);
        r.slope01Ms = int(std::clamp<int64_t>(slope, kNotClear01Ms, 32767));
        return r;
    }
    void reset() { h_.clear(); }

private:
    std::deque<std::pair<uint64_t, int>> h_;  // (report ms, rtt_ms), oldest first
};

// The macOS host's AbrHost (AbrController.swift) over the shared
// controller: one 0x42 report plus the sender's window in, a bitrate change
// out. Thread-safe. Each report belongs to a session generation; the first
// report of another session, or newSession() for it, starts again at the
// ceiling (Swift: reset() on the new-session handler).
//
// Windows only: the viewer measures its arrival slope against its own frame
// time (viewer --fps, 60 by default; not on the wire) and counts a gap only
// up to 1.75x that (abr.hpp ArrivalSlope), 29.2 ms at 60. A host slower than
// that (--fps 30, the Windows default: 33.3 ms gaps) leaves the default
// viewer's slope unknown on every report, so the controller would never see
// "clear" and a bitrate that stepped down would never climb back. Pepper's
// H6 r1 review, item 1: the host's own cadence window says nothing about a
// queue on the path, so it is no evidence for a climb. For such a host a
// report with no viewer slope takes RttTrend's reading instead: flat counts
// as clear, rising as a measured slope (not clear; a step down when it is
// steep), falling and unknown stay unknown. Loss, NACK budget and send queue apply as
// always. A host at 35 fps or more keeps the Mac's rule: unknown stays
// unknown.
class AbrHost {
public:
    static constexpr double kViewerDefaultFrameMs = 1000.0 / 60;  // viewer_options.hpp fps = 60
    // hostFrameMs: the host's own frame time (1000 / --fps).
    AbrHost(bool enabled, uint32_t ceilingKbps, double hostFrameMs = kViewerDefaultFrameMs)
        : enabled_(enabled), controller_(ceilingKbps), slowHost_(hostFrameMs > 1.75 * kViewerDefaultFrameMs) {
        current_ = controller_.current();
    }
    // True when the default viewer cannot measure this host's cadence.
    bool slowHost() const { return slowHost_; }

    // The MRM1 thread echoed a ping (0x44) of session `gen` at `nowMs`: the
    // viewer's rtt_ms is being kept up (RttTrend's freshness).
    void notePing(uint64_t gen, uint64_t nowMs) {
        std::lock_guard<std::mutex> g(m_);
        havePing_ = true;
        pingGen_ = gen;
        pingMs_ = nowMs;
    }

    bool enabled() const { return enabled_; }
    // Lock-free for the encode thread, which reads it each frame.
    uint32_t currentKbps() const { return current_.load(); }
    uint32_t ceilingKbps() const {
        std::lock_guard<std::mutex> g(m_);
        return controller_.ceiling();
    }

    // A new viewer session `gen`: back to the ceiling. True with the change
    // when the bitrate was below it. The session it already has (its first
    // report came first) is not started again.
    bool newSession(uint64_t gen, jl::AbrChange& out) {
        std::lock_guard<std::mutex> g(m_);
        if (gen == gen_) return false;
        return newSessionLocked(gen, out);
    }
    // VIDEO_CONFIG moved the ceiling (the macOS host restarts its video
    // service for that): a new controller there, at the new ceiling.
    bool setCeiling(uint32_t ceilingKbps, jl::AbrChange& out) {
        std::lock_guard<std::mutex> g(m_);
        if (ceilingKbps == controller_.ceiling()) return false;
        const uint32_t from = controller_.current();
        const uint64_t downs = downsBefore_ + controller_.downs(), ups = upsBefore_ + controller_.ups();
        controller_ = jl::AbrController(ceilingKbps);
        downsBefore_ = downs;
        upsBefore_ = ups;
        slopeFilter_.reset();
        current_ = controller_.current();
        if (from == controller_.current()) return false;
        out = {from, controller_.current(), "ceiling"};
        return true;
    }
    // Capture restarted in the same session: the jitter history no longer
    // matches the sender's cadence. The bitrate stays.
    void captureRestarted() {
        std::lock_guard<std::mutex> g(m_);
        slopeFilter_.reset();
        haveEffective_ = false;
        haveHostSlope_ = false;
    }

    // One report of session `gen`. sendSlope: the sender's cadence window
    // since the last report (nullopt: the viewer's slope as it is).
    bool onReport(uint64_t gen, const jl::ReceiverReport& r, uint64_t overBudgetTotal, int queueMax,
                  const std::optional<jl::ArrivalSlope::Window>& sendSlope, uint64_t nowMs, jl::AbrChange& out,
                  bool* sessionReset = nullptr, jl::AbrChange* resetChange = nullptr) {
        std::lock_guard<std::mutex> g(m_);
        if (!enabled_) return false;
        if (gen != gen_) {
            jl::AbrChange c;
            const bool moved = newSessionLocked(gen, c);
            if (sessionReset) *sessionReset = moved;
            if (moved && resetChange) *resetChange = c;
        }
        ++reports_;
        jl::AbrInput i;
        i.nowMs = nowMs;
        i.expected = r.expected;
        i.lostRaw = r.lostRaw;
        i.lostAfterNack = r.lostAfterNack;
        i.slopeValid = r.slopeValid;
        i.slope01Ms = r.slope01Ms;
        // Every report, so the history is there when the viewer's slope is not.
        const bool pingFresh = havePing_ && pingGen_ == gen_ && (nowMs < pingMs_ || nowMs - pingMs_ <= RttTrend::kPingFreshMs);
        rtt_ = rttTrend_.onReport(nowMs, r.rttMs, pingFresh);
        lastRttMs_ = r.rttMs;
        if (sendSlope) {
            auto e = slopeFilter_.onReport(r.slopeValid, r.slope01Ms, *sendSlope);
            if (slowHost_ && !r.slopeValid) {
                e = rtt_.estimate();
                ++viewerSlopeUnmeasured_;
                ++rttReadings_[int(rtt_.state)];
            }
            i.slopeValid = e.valid;
            i.slope01Ms = e.slope01Ms;
            i.slopeFlat = e.flat;
            haveHostSlope_ = sendSlope->valid;
            hostSlope01Ms_ = sendSlope->valid ? jl::abrSlopeTo01Ms(sendSlope->slopeMs) : 0;
            haveEffective_ = true;
            effective_ = e;
        }
        i.overBudgetDelta = overBudgetTotal - lastOverBudget_;
        lastOverBudget_ = overBudgetTotal;
        i.queueMax = queueMax;
        lastSlope01Ms_ = r.slopeValid ? r.slope01Ms : 0;
        lastLossAfterBp_ = r.expected >= 30 ? uint64_t(r.lostAfterNack) * 10000 / r.expected : 0;
        const bool changed = controller_.onReport(i, out);
        current_ = controller_.current();
        return changed;
    }

    uint64_t downs() const {
        std::lock_guard<std::mutex> g(m_);
        return downsBefore_ + controller_.downs();
    }
    uint64_t ups() const {
        std::lock_guard<std::mutex> g(m_);
        return upsBefore_ + controller_.ups();
    }
    uint64_t reports() const {
        std::lock_guard<std::mutex> g(m_);
        return reports_;
    }

    // The Mac's stats fields (AbrHost.statsFields).
    std::string statsFields() const {
        std::lock_guard<std::mutex> g(m_);
        if (!enabled_) return "abr=off";
        char b[512];
        std::snprintf(b, sizeof(b),
                      "abr=on abr_bitrate=%ukbps abr_ceiling=%ukbps abr_down=%llu abr_up=%llu abr_reports=%llu "
                      "abr_slope=%.1fms abr_loss_after_nack=%.2f%%",
                      unsigned(controller_.current()), unsigned(controller_.ceiling()),
                      (unsigned long long)(downsBefore_ + controller_.downs()),
                      (unsigned long long)(upsBefore_ + controller_.ups()), (unsigned long long)reports_,
                      double(lastSlope01Ms_) / 10.0, double(lastLossAfterBp_) / 100.0);
        std::string s = b;
        if (haveEffective_) {
            auto ms = [](bool have, int v) {
                if (!have) return std::string("na");
                char t[32];
                std::snprintf(t, sizeof(t), "%.1fms", double(v) / 10.0);
                return std::string(t);
            };
            s += " abr_slope_host=" + ms(haveHostSlope_, hostSlope01Ms_);
            s += " abr_slope_eff=" + (effective_.flat ? std::string("flat") : ms(effective_.valid, effective_.slope01Ms));
            s += " abr_slope_noise=" + ms(true, slopeFilter_.noise01Ms());
            if (slowHost_) {
                static const char* const kState[] = {"unknown", "flat", "rising", "falling"};
                s += " abr_slope_viewer_unmeasured=" + std::to_string(viewerSlopeUnmeasured_);
                s += " abr_rtt=" + std::to_string(lastRttMs_) + "ms abr_rtt_trend=" + kState[int(rtt_.state)];
                if (rtt_.state != RttTrend::State::Unknown) s += " abr_rtt_rise=" + std::to_string(rtt_.riseMs) + "ms";
                s += " abr_rtt_flat=" + std::to_string(rttReadings_[1]) + " abr_rtt_rising=" +
                     std::to_string(rttReadings_[2]) + " abr_rtt_falling=" + std::to_string(rttReadings_[3]) +
                     " abr_rtt_unknown=" + std::to_string(rttReadings_[0]);
            }
        }
        return s;
    }

private:
    bool newSessionLocked(uint64_t gen, jl::AbrChange& out) {
        gen_ = gen;
        const uint32_t from = controller_.current();
        controller_.reset();
        slopeFilter_.reset();
        rttTrend_.reset();
        rtt_ = {};
        haveEffective_ = false;
        haveHostSlope_ = false;
        current_ = controller_.current();
        if (from == controller_.current()) return false;
        out = {from, controller_.current(), "new_session"};
        return true;
    }

    const bool enabled_;
    mutable std::mutex m_;
    jl::AbrController controller_;
    const bool slowHost_;
    uint64_t viewerSlopeUnmeasured_ = 0;  // slow host: reports that took RttTrend's reading
    uint64_t rttReadings_[4] = {0, 0, 0, 0};  // of those: unknown, flat, rising, falling
    RttTrend rttTrend_;
    RttTrend::Reading rtt_;
    int lastRttMs_ = 0;
    bool havePing_ = false;
    uint64_t pingGen_ = 0, pingMs_ = 0;
    jl::SlopeFilter slopeFilter_;
    std::atomic<uint32_t> current_{0};
    uint64_t gen_ = 0;
    uint64_t reports_ = 0, lastOverBudget_ = 0, lastLossAfterBp_ = 0;
    uint64_t downsBefore_ = 0, upsBefore_ = 0;  // controllers before the last ceiling change
    int lastSlope01Ms_ = 0;
    bool haveHostSlope_ = false, haveEffective_ = false;
    int hostSlope01Ms_ = 0;
    jl::SlopeEstimate effective_;
};

// Test only (--test-drop-pct, --test-link-mbps; off unless given): what a
// lossy or narrow link would do to the MR02 video packets, originals and
// resends, right before they would go on the wire. Drop: each packet is
// lost with that chance. Link: a policer at that rate with 100 ms (at least
// 64 KiB) of burst; a packet over it is lost. Nothing is queued or delayed.
// Audio, MRM1 and the control connection are not touched.
class TestLink {
public:
    TestLink(double dropPct, int linkMbps, uint64_t seed)
        : dropPct_(std::clamp(dropPct, 0.0, 100.0)), linkMbps_(std::max(0, linkMbps)), rng_(seed | 1) {
        if (linkMbps_ > 0) {
            bytesPerUs_ = double(linkMbps_) * 1e6 / 8.0 / 1e6;
            depth_ = std::max(64.0 * 1024.0, bytesPerUs_ * 100'000.0);
            tokens_ = depth_;
        }
    }
    bool enabled() const { return dropPct_ > 0 || linkMbps_ > 0; }
    double dropPct() const { return dropPct_; }
    int linkMbps() const { return linkMbps_; }

    // True: the packet goes out. False: the test link lost it.
    bool pass(int64_t nowUs, size_t bytes) {
        std::lock_guard<std::mutex> g(m_);
        if (linkMbps_ > 0) {
            if (lastUs_ >= 0 && nowUs > lastUs_) tokens_ = std::min(depth_, tokens_ + double(nowUs - lastUs_) * bytesPerUs_);
            lastUs_ = std::max(lastUs_, nowUs);
            if (tokens_ < double(bytes)) {
                ++policed_;
                return false;
            }
        }
        if (dropPct_ > 0 && double(next() % 1'000'000) < dropPct_ * 10'000.0) {
            ++dropped_;
            return false;
        }
        if (linkMbps_ > 0) tokens_ -= double(bytes);
        ++passed_;
        return true;
    }
    uint64_t dropped() const { std::lock_guard<std::mutex> g(m_); return dropped_; }
    uint64_t policed() const { std::lock_guard<std::mutex> g(m_); return policed_; }
    uint64_t passed() const { std::lock_guard<std::mutex> g(m_); return passed_; }

private:
    uint64_t next() {  // xorshift64*
        rng_ ^= rng_ >> 12;
        rng_ ^= rng_ << 25;
        rng_ ^= rng_ >> 27;
        return rng_ * 0x2545F4914F6CDD1DULL;
    }
    const double dropPct_;
    const int linkMbps_;
    mutable std::mutex m_;
    uint64_t rng_;
    double bytesPerUs_ = 0, depth_ = 0, tokens_ = 0;
    int64_t lastUs_ = -1;
    uint64_t dropped_ = 0, policed_ = 0, passed_ = 0;
};

}  // namespace jlh::netq
