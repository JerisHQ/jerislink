// ABR v1, viewer side (no Win32): the MRM1 0x42 receiver report, the
// arrival-delay slope estimator, and a C++ copy of the host AbrController
// (mac-host AbrController.swift is the one that runs; this copy drives the
// loss/congestion simulation and pins the same golden trace).
//
// MRM1 0x42 receiver report, viewer -> host, every 250 ms, only when the host
// set video config ACK flag 0x40 (ABR) and the viewer has --abr on:
//   0  "MRM1"   4  version 1   5  type 0x42   6  seq u32 BE
//   10 flags u8 (bit0: slope valid)
//   11 window_ms u16
//   13 expected u32         originals the host sent (finalized frames, delta)
//   17 lost_raw u32         of those, never arrived as an original (delta)
//   21 lost_after_nack u32  never arrived nor repaired in time (delta)
//   25 slope i16            arrival-delay slope, 0.1 ms per 250 ms
//   27 rtt_ms u16           last ping RTT, 0 = unknown
//   29 bytes total. Hosts ignore trailing bytes.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <string>
#include <vector>

namespace jl {

constexpr uint8_t kAckFlagAbr = 0x40;
constexpr size_t kReceiverReportBytes = 29;
constexpr double kReceiverReportIntervalMs = 250.0;

struct ReceiverReport {
    bool slopeValid = false;
    uint16_t windowMs = 0;
    uint32_t expected = 0, lostRaw = 0, lostAfterNack = 0;
    int16_t slope01Ms = 0;  // 0.1 ms per 250 ms
    uint16_t rttMs = 0;
};

inline std::vector<uint8_t> encodeReceiverReport(uint32_t seq, const ReceiverReport& r) {
    std::vector<uint8_t> p{'M', 'R', 'M', '1', 1, 0x42,
                           uint8_t(seq >> 24), uint8_t(seq >> 16), uint8_t(seq >> 8), uint8_t(seq)};
    auto be16 = [&](uint16_t v) { p.push_back(uint8_t(v >> 8)); p.push_back(uint8_t(v)); };
    auto be32 = [&](uint32_t v) { for (int i = 3; i >= 0; --i) p.push_back(uint8_t(v >> (8 * i))); };
    p.push_back(r.slopeValid ? 0x01 : 0x00);
    be16(r.windowMs);
    be32(r.expected);
    be32(r.lostRaw);
    be32(r.lostAfterNack);
    be16(uint16_t(r.slope01Ms));
    be16(r.rttMs);
    return p;
}

// Host-side decode with the same checks as the Swift ReceiverReport.parse:
// false when short, window_ms is 0, or not lost_after_nack <= lost_raw <=
// expected (the viewer's counters always satisfy that).
inline bool decodeReceiverReport(const uint8_t* b, size_t n, ReceiverReport& out) {
    if (n < kReceiverReportBytes) return false;
    auto u16 = [&](size_t i) { return uint16_t(uint16_t(b[i]) << 8 | b[i + 1]); };
    auto u32 = [&](size_t i) { return uint32_t(u16(i)) << 16 | u16(i + 2); };
    ReceiverReport r;
    r.slopeValid = (b[10] & 0x01) != 0;
    r.windowMs = u16(11);
    r.expected = u32(13);
    r.lostRaw = u32(17);
    r.lostAfterNack = u32(21);
    r.slope01Ms = int16_t(u16(25));
    r.rttMs = u16(27);
    if (r.windowMs == 0 || r.lostAfterNack > r.lostRaw || r.lostRaw > r.expected) return false;
    out = r;
    return true;
}

inline int16_t abrSlopeTo01Ms(double ms) {
    const double v = std::clamp(ms * 10.0, -32767.0, 32767.0);
    return int16_t(v < 0 ? v - 0.5 : v + 0.5);
}

// The viewer's ping RTT: MRM1 0x43 every second, the host's 0x44 echo; the
// RTT is smoothed by 1/8 an echo, starting at the first. reportMs() is what
// goes in the 0x42 report's rtt_ms (offset 27, whole ms, 0 = unknown):
//   - 0 before the first echo.
//   - 0 when the newest echo came more than kFreshUs ago: the smoothed value
//     then says nothing about the path now. Without this, a viewer whose
//     echoes stopped kept sending its last RTT, which a Windows host under
//     35 fps reads as flat, so clear, and climbs on (H6 host: RttTrend in
//     windows-host/host_netq.hpp).
//   - else the smoothed RTT rounded, and at least 1: a real RTT under 0.5 ms
//     (same machine, fast LAN) rounded to 0 read as unknown, so that host
//     never climbed back after a step down.
// kFreshUs: an echo a second when the path is fine, so a gap past 1 s plus
// jitter is one lost ping or echo, and past 2 s two in a row. 2.5 s lets one
// go missing, as the host's own echo freshness (RttTrend::kPingFreshMs). It
// is under RttTrend's 3 s minimum history, so a stale run alone can never
// make a reading; the first 0 clears that history, and a reading needs 3 s
// of fresh echoes again. A stale tail can stretch the flat reading it
// follows by at most 2.5 s. The NACK hold (VideoReceiver::setRttMs) keeps
// the last smoothed value: it is the best guess for a resend's round trip.
class PingRtt {
public:
    static constexpr uint64_t kFreshUs = 2'500'000;

    void onEcho(uint64_t nowUs, double rttMs) {
        last_ = rttMs;
        max_ = std::max(max_, rttMs);
        ewma_ = echoes_ == 0 ? rttMs : ewma_ + (rttMs - ewma_) / 8.0;
        ++echoes_;
        lastEchoUs_ = nowUs;
    }
    bool fresh(uint64_t nowUs) const {
        return echoes_ > 0 && (nowUs < lastEchoUs_ || nowUs - lastEchoUs_ <= kFreshUs);
    }
    uint16_t reportMs(uint64_t nowUs) const {
        if (!fresh(nowUs)) return 0;
        return uint16_t(std::clamp(ewma_ + 0.5, 1.0, 65535.0));
    }

    double smoothedMs() const { return ewma_; }
    double maxMs() const { return max_; }
    double lastMs() const { return last_; }
    uint64_t echoes() const { return echoes_; }

private:
    double ewma_ = 0.0, max_ = 0.0, last_ = 0.0;
    uint64_t echoes_ = 0, lastEchoUs_ = 0;
};

// Arrival-delay slope (D4 A: no host timestamp). For each new frame id the
// first original packet's arrival time is taken; for consecutive frame ids
// the gap minus the nominal frame interval T is the change in one-way delay.
// Gaps outside [0.25 T, 1.75 T] are left out: the host only encodes frames
// the screen changed, so a skipped capture (2 T, 3 T ...) is not a queue.
// The window's slope is the mean excess per frame scaled to 250 ms; fewer
// than 6 samples means "unknown" (valid = false).
class ArrivalSlope {
public:
    explicit ArrivalSlope(double nominalFrameMs) : t_(nominalFrameMs > 0 ? nominalFrameMs : 1000.0 / 60) {}

    void onPacket(uint64_t fid, bool retransmit, double nowMs) {
        if (retransmit) return;
        if (have_ && fid <= last_) {
            if (fid + 2 < last_ && last_ - fid > 120) { last_ = fid; at_ = nowMs; }  // host restart
            return;
        }
        if (have_ && fid == last_ + 1) {
            const double gap = nowMs - at_;
            if (gap >= 0.25 * t_ && gap <= 1.75 * t_) { sum_ += gap - t_; ++n_; }
            else ++skipped_;
        }
        have_ = true;
        last_ = fid;
        at_ = nowMs;
    }
    // Capture restart on the host: frame ids start again at 1, which the
    // 120-frame rule above does not see when the old id was small. Forget
    // the baseline and the open window.
    void reset() { have_ = false; last_ = 0; at_ = 0; sum_ = 0; n_ = 0; }

    struct Window { bool valid = false; double slopeMs = 0; int samples = 0; };
    Window take() {
        Window w;
        w.samples = n_;
        w.valid = n_ >= 6;
        if (w.valid) w.slopeMs = sum_ / n_ * (kReceiverReportIntervalMs / t_);
        sum_ = 0;
        n_ = 0;
        return w;
    }
    uint64_t skipped() const { return skipped_; }

private:
    double t_;
    bool have_ = false;
    uint64_t last_ = 0;
    double at_ = 0;
    double sum_ = 0;
    int n_ = 0;
    uint64_t skipped_ = 0;
};

// Host send-cadence compensation (host only, no wire change). The viewer
// measures arrival gaps against the nominal 1000/fps, so a host that hands
// frames to the sender slower than that (encode or capture bound: ~50 fps
// with a 60 fps setting) reads as delay growing by 15 x (gap - T) per 250 ms
// while no queue grows. The host runs the same ArrivalSlope over the times
// the encoder hands it frames and subtracts its own slope. When the host
// window has too few in-range gaps (e.g. a 30 fps cadence) the viewer slope
// is left out as unknown; loss, send queue and NACK budget still apply.
struct SlopeEstimate {
    bool valid = false;  // slope01Ms is a measurement the controller uses
    int slope01Ms = 0;
    bool flat = false;   // gated: within the jitter, no sustained growth
};
inline SlopeEstimate compensateSlope(bool viewerValid, int viewer01Ms, const ArrivalSlope::Window& host) {
    if (!viewerValid || !host.valid) return {};
    return {true, viewer01Ms - int(abrSlopeTo01Ms(host.slopeMs))};
}

// Host-side delay signal for the controller: compensateSlope, then a jitter
// gate. Over a relay (DERP) the compensated slope still moves by ~8 ms from
// one 250 ms window to the next, twice the 4 ms delay threshold, and would
// never stay under the 1 ms "clear" limit. The noise is the median |change|
// between consecutive compensated slopes over the last 16 reports (4 s); a
// slope within 2x that noise is "flat within noise": no delay step-down, and
// it counts as clear. Each slope is the delay change over its 250 ms window,
// so the sum of the last 16 is the delay added over ~4 s. When that sum is
// above 30 ms the gate does not apply: the slope is reported as their mean
// (the trend), so a queue that grows under heavy jitter is still seen.
// A side with no measurement is unknown: neither delay nor clear. Direct
// paths have almost no noise and behave as before. Swift: AbrController.swift
// SlopeFilter, same rules and test vectors.
class SlopeFilter {
public:
    static constexpr size_t kHistory = 16;
    static constexpr size_t kMinDiffs = 4;
    static constexpr int kDriftLimit01Ms = 300;  // 30 ms added over the last 16 reports

    SlopeEstimate onReport(bool viewerValid, int viewer01Ms, const ArrivalSlope::Window& host) {
        SlopeEstimate e = compensateSlope(viewerValid, viewer01Ms, host);
        if (!e.valid) { haveLast_ = false; return e; }
        if (haveLast_) {
            diffs_.push_back(std::abs(e.slope01Ms - last_));
            if (diffs_.size() > kHistory) diffs_.pop_front();
        }
        haveLast_ = true;
        last_ = e.slope01Ms;
        slopes_.push_back(e.slope01Ms);
        if (slopes_.size() > kHistory) slopes_.pop_front();
        const int n = noise01Ms();
        if (n > 0 && std::abs(e.slope01Ms) <= 2 * n) {
            if (drift01Ms() > kDriftLimit01Ms) e.slope01Ms = trend01Ms();  // sustained growth
            else { e.valid = false; e.flat = true; }
        }
        return e;
    }
    // Delay added over the last 16 compensated slopes (0.1 ms), and their mean.
    int drift01Ms() const {
        int s = 0;
        for (int v : slopes_) s += v;
        return s;
    }
    int trend01Ms() const { return slopes_.empty() ? 0 : drift01Ms() / int(slopes_.size()); }
    // Median |change| between consecutive compensated slopes (0.1 ms), 0 until 4 changes.
    int noise01Ms() const {
        if (diffs_.size() < kMinDiffs) return 0;
        std::vector<int> d(diffs_.begin(), diffs_.end());
        std::nth_element(d.begin(), d.begin() + d.size() / 2, d.end());
        return d[d.size() / 2];
    }
    void reset() { diffs_.clear(); slopes_.clear(); haveLast_ = false; last_ = 0; }

private:
    std::deque<int> diffs_;
    std::deque<int> slopes_;
    bool haveLast_ = false;
    int last_ = 0;
};

// Host controller, design 2.2 (D5 A: bitrate only). Integer kbps; the Swift
// AbrController must give the same output for the same inputs (golden test).
struct AbrInput {
    uint64_t nowMs = 0;
    uint32_t expected = 0, lostRaw = 0, lostAfterNack = 0;
    bool slopeValid = false;
    int slope01Ms = 0;
    uint64_t overBudgetDelta = 0;  // host nack_over_budget since the last report
    int queueMax = 0;              // host send queue max since the last report
    // Slope state: slopeValid = measured (slope01Ms); slopeFlat = within the
    // relay jitter (SlopeFilter gate), counts as clear; neither = unknown.
    bool slopeFlat = false;
};

struct AbrChange { uint32_t fromKbps = 0, toKbps = 0; std::string reason; };

class AbrController {
public:
    explicit AbrController(uint32_t ceilingKbps) : ceiling_(std::max<uint32_t>(1, ceilingKbps)) { reset(); }

    void reset() {
        current_ = ceiling_;
        slopeStreak_ = budgetStreak_ = queueStreak_ = 0;
        haveDown_ = haveUp_ = haveClear_ = false;
        accExpected_ = accRaw_ = accAfter_ = 0;
        clearMs_ = lastReportMs_ = 0;
    }
    uint32_t current() const { return current_; }
    uint32_t ceiling() const { return ceiling_; }
    uint32_t floor() const { return std::min<uint32_t>(6000, ceiling_); }
    uint64_t downs() const { return downs_; }
    uint64_t ups() const { return ups_; }

    // Returns true and fills `out` when the bitrate changes.
    bool onReport(const AbrInput& in, AbrChange& out) {
        const uint64_t sincePrev = in.nowMs - lastReportMs_;
        lastReportMs_ = in.nowMs;
        // Loss is judged on at least 30 expected packets; smaller reports are
        // summed until then. Unknown loss never counts as clear.
        accExpected_ += in.expected;
        accRaw_ += in.lostRaw;
        accAfter_ += in.lostAfterNack;
        const bool lossKnown = accExpected_ >= 30;
        const uint64_t afterBp = lossKnown ? accAfter_ * 10000 / accExpected_ : 0;
        const uint64_t rawBp = lossKnown ? accRaw_ * 10000 / accExpected_ : 0;
        if (lossKnown) accExpected_ = accRaw_ = accAfter_ = 0;
        slopeStreak_ = (in.slopeValid && in.slope01Ms > 40) ? slopeStreak_ + 1 : 0;
        budgetStreak_ = in.overBudgetDelta > 0 ? budgetStreak_ + 1 : 0;
        // One IDR alone queues about 3 frames at the pacer (250 packets at
        // 72 Mbps is ~40 ms), so the queue only counts when it stays.
        queueStreak_ = in.queueMax >= 3 ? queueStreak_ + 1 : 0;

        const char* reason = nullptr;
        bool heavy = false;
        if (afterBp > 1000) { heavy = true; reason = "heavy_loss"; }
        else if (budgetStreak_ >= 2) { heavy = true; reason = "nack_budget"; }
        else if (afterBp > 200) reason = "loss";
        else if (rawBp > 500) reason = "raw_loss";
        else if (slopeStreak_ >= 2) reason = "delay";
        else if (queueStreak_ >= 2) reason = "send_queue";

        if (reason) {
            haveClear_ = false;
            if (haveDown_ && in.nowMs - lastDownMs_ < 500) return false;
            const uint32_t next = std::max(floor(), heavy ? current_ / 2 : current_ * 4 / 5);
            if (next >= current_) return false;
            haveDown_ = true;
            lastDownMs_ = in.nowMs;
            ++downs_;
            out = {current_, next, reason};
            current_ = next;
            return true;
        }
        const bool clear = afterBp < 50 && !(in.slopeValid && in.slope01Ms > 10) && in.overBudgetDelta == 0;
        if (!clear) { haveClear_ = false; return false; }
        // Loss or slope unknown: not clear. The clear time so far is kept but
        // does not grow; only reports with both known count towards the 3 s.
        if (!lossKnown || !(in.slopeValid || in.slopeFlat)) return false;
        if (!haveClear_) { haveClear_ = true; clearMs_ = 0; }
        else clearMs_ += sincePrev;
        if (current_ >= ceiling_ || clearMs_ < 3000) return false;
        if (haveUp_ && in.nowMs - lastUpMs_ < 1000) return false;
        const uint32_t next = std::min(ceiling_, current_ + std::max<uint32_t>(1, ceiling_ / 20));
        haveUp_ = true;
        lastUpMs_ = in.nowMs;
        ++ups_;
        out = {current_, next, "clear"};
        current_ = next;
        return true;
    }

private:
    uint32_t ceiling_;
    uint32_t current_ = 0;
    int slopeStreak_ = 0, budgetStreak_ = 0, queueStreak_ = 0;
    bool haveDown_ = false, haveUp_ = false, haveClear_ = false;
    uint64_t lastDownMs_ = 0, lastUpMs_ = 0, clearMs_ = 0, lastReportMs_ = 0;
    uint64_t accExpected_ = 0, accRaw_ = 0, accAfter_ = 0;
    uint64_t downs_ = 0, ups_ = 0;
};

}  // namespace jl
