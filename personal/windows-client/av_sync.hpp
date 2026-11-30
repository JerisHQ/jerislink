#pragma once
// A/V sync for the viewer (2026-11-30). Portable, no Windows headers, so
// av_sync_test.cpp drives it with synthetic samples.
//
// A Windows host stamps each video frame with its capture time (MR02 flag
// 0x08) on the clock it stamps MRA1 audio with. The viewer takes samples
// on its own steady clock of how late each one comes out:
//   video: when a frame's decode returned, minus its capture time
//          (VideoWorker::takeSyncSamples);
//   audio: when a packet's first frame is heard (device queue and stream
//          latency included), minus its capture time
//          (JitterBuffer::takeSyncSamples, only while no delay change is
//          being made up).
// Both carry the same unknown offset between the two machines' clocks, so
// it cancels in skew = median(video) - median(audio): positive when the
// picture comes out later than the sound captured at the same moment.
//
// Every window (2 s) with enough of both, the controller moves the extra
// audio delay by the skew when it is outside the deadband (15 ms), within
// 0 to 150 ms. Audio is only ever delayed, never video: the picture keeps
// its latency (input feels the same), and when the sound is the later one
// the extra delay only comes back down to 0. A skew over 1 s is not a sync
// error (a clock jump, a stall) and is ignored. With apply off
// (--av-sync off) it still measures, for the log, and the delay stays 0.
//
// The video sample is taken when decode returns, before the frame waits for
// its present (up to one refresh) and the display's own delay; the audio
// one stops at the device's stream latency (no DAC or speaker delay).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace jl::avsync {

struct Config {
    double windowMs = 2000.0;
    double deadbandMs = 15.0;
    double maxExtraMs = 150.0;
    double maxSkewMs = 1000.0;
    size_t minVideo = 10;  // samples in a window: frames
    size_t minAudio = 50;  // packets (10 ms Opus: 200 in 2 s)
    size_t maxSamples = 8192;
};

// Median of v (reorders it); 0 when empty.
inline double medianUs(std::vector<int64_t>& v) {
    if (v.empty()) return 0.0;
    const size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(mid), v.end());
    const double hi = double(v[mid]);
    if (v.size() % 2) return hi;
    const double lo = double(*std::max_element(v.begin(), v.begin() + std::ptrdiff_t(mid)));
    return (lo + hi) / 2.0;
}

class Controller {
public:
    explicit Controller(bool apply = true, Config cfg = {}) : cfg_(cfg), apply_(apply) {}

    void noteVideo(const std::vector<int64_t>& us) { add(video_, us); }
    void noteAudio(const std::vector<int64_t>& us) { add(audio_, us); }

    struct Window {
        bool measured = false;  // enough of both: skewMs is this window's
        bool changed = false;   // extraMs moved
        double skewMs = 0;
        double videoMs = 0, audioMs = 0;  // the two medians (clock offset included)
        double extraMs = 0;     // the extra audio delay after this window
        size_t video = 0, audio = 0;
    };

    // Call often with the viewer's clock in ms. Once a window has passed it
    // is evaluated and a new one starts; `done` is set then.
    Window update(double nowMs, bool& done) {
        Window w;
        done = false;
        w.extraMs = extraMs_;
        if (windowStartMs_ < 0) windowStartMs_ = nowMs;
        if (nowMs - windowStartMs_ < cfg_.windowMs) return w;
        done = true;
        windowStartMs_ = nowMs;
        w.video = video_.size();
        w.audio = audio_.size();
        if (w.video >= cfg_.minVideo && w.audio >= cfg_.minAudio) {
            w.videoMs = medianUs(video_) / 1000.0;
            w.audioMs = medianUs(audio_) / 1000.0;
            w.skewMs = w.videoMs - w.audioMs;
            if (std::fabs(w.skewMs) <= cfg_.maxSkewMs) {
                w.measured = true;
                lastSkewMs_ = w.skewMs;
                ++measured_;
                if (apply_ && std::fabs(w.skewMs) > cfg_.deadbandMs) {
                    const double next = std::clamp(extraMs_ + w.skewMs, 0.0, cfg_.maxExtraMs);
                    if (std::fabs(next - extraMs_) >= 1.0) {
                        extraMs_ = next;
                        w.changed = true;
                        ++changes_;
                    }
                }
            }
        }
        w.extraMs = extraMs_;
        video_.clear();
        audio_.clear();
        return w;
    }

    // Drops the samples taken so far and starts a new window at the next
    // update. The extra delay stays: the caller gives it to the new player.
    void restart() {
        video_.clear();
        audio_.clear();
        windowStartMs_ = -1;
    }

    double extraMs() const { return extraMs_; }
    double lastSkewMs() const { return lastSkewMs_; }
    bool applying() const { return apply_; }
    uint64_t measured() const { return measured_; }
    uint64_t changes() const { return changes_; }

private:
    void add(std::vector<int64_t>& to, const std::vector<int64_t>& us) {
        for (int64_t v : us) {
            if (to.size() >= cfg_.maxSamples) break;
            to.push_back(v);
        }
    }

    Config cfg_;
    bool apply_ = true;
    std::vector<int64_t> video_, audio_;
    double windowStartMs_ = -1;
    double extraMs_ = 0;
    double lastSkewMs_ = 0;
    uint64_t measured_ = 0, changes_ = 0;
};

// The viewer's side (viewer.cpp): one controller, at most one audio player
// at a time. Pepper's review of #87 r1, item 2: the player is known only by
// its start and stop, never by its address (a player stopped and started
// again can get the same address back from the allocator, and a new one
// starts with no delay while the controller still held the old one, so the
// next window would add the same skew again). On both, the samples of
// before go and a new window starts; a new player is given the
// controller's delay at once, so the two never differ.
// Player: setSyncDelayMs(double), takeSyncSamples(std::vector<int64_t>&).
template <class Player>
class PlayerSync {
public:
    explicit PlayerSync(Controller& c) : c_(c) {}

    void playerStarted(Player& p) {
        c_.restart();
        p_ = &p;
        p_->setSyncDelayMs(c_.extraMs());
    }
    void playerStopped() {
        c_.restart();
        p_ = nullptr;
    }
    bool hasPlayer() const { return p_ != nullptr; }

    // Every 250 ms or so, with the video samples taken since the last call
    // (they count only while a player runs). Sets the player's delay when
    // the window moved it.
    Controller::Window tick(double nowMs, const std::vector<int64_t>& video, bool& done) {
        if (p_) {
            c_.noteVideo(video);
            audio_.clear();
            p_->takeSyncSamples(audio_);
            c_.noteAudio(audio_);
        }
        const auto w = c_.update(nowMs, done);
        if (done && w.changed && p_) p_->setSyncDelayMs(w.extraMs);
        return w;
    }

private:
    Controller& c_;
    Player* p_ = nullptr;
    std::vector<int64_t> audio_;
};

}  // namespace jl::avsync
