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
    };

    void insert(uint64_t gen, uint64_t frameId, std::shared_ptr<const Packets> packets, uint64_t nowUs) {
        if (!packets) return;
        if (!entries_.empty() && frameId <= entries_.back().frameId) {
            clear();
            ++resets_;
        }
        Entry e;
        e.gen = gen;
        e.frameId = frameId;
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

// What one NACK did. Swift: UDPFrameSender.RetransmitResult.
enum class NackResult { Disabled, Held, Miss, OverBudget, Sent };
inline const char* nackResultName(NackResult r) {
    switch (r) {
    case NackResult::Disabled: return "disabled";
    case NackResult::Held: return "held";
    case NackResult::Miss: return "miss";
    case NackResult::OverBudget: return "over_budget";
    case NackResult::Sent: return "sent";
    }
    return "?";
}

// A resend waiting for the pacer: the packet (flag 0x04 already set, no tag
// yet) and the session generation it may go to.
struct Resend {
    uint64_t gen = 0;
    std::vector<uint8_t> packet;
};

// The state the video sender (encode thread), the MRM1 thread (NACKs,
// receiver reports) and the resend thread share, under one lock. Swift:
// the cache, budget, pending queue and send-cadence slope of
// UDPFrameSender.
class Retransmitter {
public:
    struct Stats {
        uint64_t nackRx = 0, packetsResent = 0, bytesResent = 0, miss = 0, overBudget = 0, held = 0, disabled = 0;
        size_t cacheFrames = 0, cacheBytes = 0, budgetBytes = 0, pending = 0;
        uint64_t cacheResets = 0, pendingDropped = 0;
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
    // keep it for NACKs of session `gen`.
    void noteFrame(uint64_t gen, uint64_t frameId, std::shared_ptr<const Packets> packets, uint64_t nowUs) {
        if (!enabled_) return;
        std::lock_guard<std::mutex> g(m_);
        cache_.insert(gen, frameId, std::move(packets), nowUs);
    }

    // MRM1 thread, for a NACK of session `gen` the listener accepted (tag,
    // format, anti-replay). Sent: the packets wait for the pacer
    // (takeResend). Miss and OverBudget: the caller asks for a keyframe.
    // `held`: the viewer is blocked (the Mac's streamOpen gate); nothing goes.
    NackResult onNack(uint64_t gen, uint64_t frameId, const std::vector<NackRange>& ranges, uint64_t nowUs,
                      bool held = false, size_t* packetsOut = nullptr) {
        std::lock_guard<std::mutex> g(m_);
        ++stats_.nackRx;
        if (packetsOut) *packetsOut = 0;
        if (!enabled_) { ++stats_.disabled; return NackResult::Disabled; }
        if (held) { ++stats_.held; return NackResult::Held; }
        cache_.evict(nowUs);
        const auto* e = cache_.lookup(gen, frameId, nowUs);
        if (!e) { ++stats_.miss; return NackResult::Miss; }
        const auto idx = packetIndices(ranges, e->packets->size());
        size_t bytes = 0;
        for (size_t i : idx) bytes += (*e->packets)[i].size();
        if (!budget_.take(bytes, nowUs)) { ++stats_.overBudget; return NackResult::OverBudget; }
        for (size_t i : idx) pending_.push_back(Resend{gen, retransmitCopy((*e->packets)[i])});
        stats_.packetsResent += idx.size();
        stats_.bytesResent += bytes;
        if (packetsOut) *packetsOut = idx.size();
        cv_.notify_one();
        return NackResult::Sent;
    }

    // Senders: the oldest resend waiting, if any.
    bool takeResend(Resend& out) {
        std::lock_guard<std::mutex> g(m_);
        if (pending_.empty()) return false;
        out = std::move(pending_.front());
        pending_.pop_front();
        return true;
    }
    // The resend thread: waits up to `timeout` for one.
    template <class Rep, class Period>
    bool waitResend(Resend& out, std::chrono::duration<Rep, Period> timeout) {
        std::unique_lock<std::mutex> g(m_);
        if (!cv_.wait_for(g, timeout, [&] { return !pending_.empty(); })) return false;
        out = std::move(pending_.front());
        pending_.pop_front();
        return true;
    }
    // A sender found a resend's session gone: it and every other waiting
    // resend of that session are dropped.
    void dropSession(uint64_t gen) {
        std::lock_guard<std::mutex> g(m_);
        const size_t before = pending_.size();
        pending_.erase(std::remove_if(pending_.begin(), pending_.end(), [&](const Resend& r) { return r.gen == gen; }),
                       pending_.end());
        stats_.pendingDropped += before - pending_.size() + 1;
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
    }
    // Capture restart (another size): as a new session, and the send
    // cadence starts again (Swift: captureRestarted).
    void captureRestarted() {
        std::lock_guard<std::mutex> g(m_);
        cache_.clear();
        pending_.clear();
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
        return s;
    }

private:
    const bool enabled_;
    std::mutex m_;
    std::condition_variable cv_;
    RetransmitCache cache_;
    RetransmitBudget budget_;
    std::deque<Resend> pending_;
    jl::ArrivalSlope sendSlope_;
    Stats stats_;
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
// viewer's slope unknown on every report, so the controller never sees
// "clear" and a bitrate that stepped down never climbs back. For such a host,
// a report with no viewer slope while the host's own cadence window is valid
// counts as "flat" (no delay measurement, clear for the climb), as the relay
// jitter gate does. Loss, NACK budget and send queue still apply. A host at
// 60 fps (the Mac's cadence) keeps the Mac's rule: unknown stays unknown.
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
        if (sendSlope) {
            auto e = slopeFilter_.onReport(r.slopeValid, r.slope01Ms, *sendSlope);
            if (slowHost_ && !r.slopeValid && sendSlope->valid) {
                e.flat = true;
                ++viewerSlopeUnmeasured_;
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
            if (slowHost_) s += " abr_slope_viewer_unmeasured=" + std::to_string(viewerSlopeUnmeasured_);
        }
        return s;
    }

private:
    bool newSessionLocked(uint64_t gen, jl::AbrChange& out) {
        gen_ = gen;
        const uint32_t from = controller_.current();
        controller_.reset();
        slopeFilter_.reset();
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
    uint64_t viewerSlopeUnmeasured_ = 0;  // reports counted as flat by the slow-host rule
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
