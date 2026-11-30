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
// Only samples of the current sampling generation count (PlayerSync below).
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

    // Takes back the change the last window made (`before` is the delay
    // it had): the player could not be given it (PlayerSync::tick).
    void undoChange(double before) {
        extraMs_ = before;
        if (changes_) --changes_;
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
// next window would add the same skew again). A new player is given the
// controller's delay at once, so the two never differ.
//
// Pepper's review of #87 r2: a sampling generation. A new one starts when
// the player starts or stops, when the video stream is reset (a reconnect
// that keeps the same player) and when the player opens its audio device
// again (a new output latency); with it the controller starts a new window.
// Each video frame keeps the generation it was queued for decode in
// (VideoWorker), each audio packet the one it arrived in (JitterBuffer),
// and only samples of the current generation are counted. Without it,
// frames still queued in the decode thread at a player start or stop, and
// audio and video of the stream before a reset, were measured in the new
// window and moved the delay by a skew that was not the new one's.
//
// Pepper's review of #87 r3:
// 1. The device count comes with the samples. The player hands back its
//    device opens with each take and each new generation, read under the
//    lock its samples are taken under and its device count moves under;
//    when a take's count is not the generation's, none of that take's
//    samples count (some were heard on the new device) and a new
//    generation starts. Reading the count first and taking after let a
//    reopen in between put the new device's samples in the old window.
//    The delay a window moved is set under the same check: when the device
//    opened again after the window's last take, the player keeps its delay,
//    the controller takes the change back and a new generation starts, so
//    a delay is only ever set from and for one device's window.
// 2. The media session. tick() is given the session the viewer is in (a
//    new one at every control AUTH; the host starts its new stream at the
//    same moment) and starts a new generation when it moved, before taking
//    anything. A reconnect whose frame IDs carry on from the old stream's
//    never makes the receiver reset, so streamReset() alone missed it.
// Player: setSyncDelayMs(double): always (a new player),
//         bool setSyncDelayMs(double, uint64_t opens): only while its
//         device opens are still `opens` (read under the same lock),
//         uint64_t setSyncGeneration(uint64_t): its device opens,
//         uint64_t takeSyncSamples(std::vector<int64_t>&): its device
//         opens, with the samples (both read under one lock).
// Video:  takeSyncSamples(std::vector<int64_t>&, uint64_t generation): the
//         samples of that generation since the last take; the rest go.
template <class Player>
class PlayerSync {
public:
    explicit PlayerSync(Controller& c) : c_(c) {}

    void playerStarted(Player& p) {
        p_ = &p;
        newGeneration();
        p_->setSyncDelayMs(c_.extraMs());
    }
    void playerStopped() {
        p_ = nullptr;
        newGeneration();
    }
    // The video stream started again (the receiver's stream reset).
    void streamReset() { newGeneration(); }
    bool hasPlayer() const { return p_ != nullptr; }
    // Stamped on each video frame as it is queued for decode.
    uint64_t generation() const { return gen_; }

    // Every 250 ms or so, with the media session the viewer is in. Takes
    // the video samples (always, so they do not pile up; they count only
    // while a player runs) and the player's, and sets the player's delay
    // when the window moved it. A window is only ever made of samples of
    // one generation, so of one session and one audio device.
    template <class Video>
    Controller::Window tick(double nowMs, uint64_t session, Video& video, bool& done) {
        mediaSession(session);
        video_.clear();
        video.takeSyncSamples(video_, gen_);
        if (p_) {
            audio_.clear();
            if (p_->takeSyncSamples(audio_) == opens_) {
                c_.noteVideo(video_);
                c_.noteAudio(audio_);
            } else {
                newGeneration();  // the device opened again: this take counts for nothing
            }
        }
        const double before = c_.extraMs();
        auto w = c_.update(nowMs, done);
        if (done && w.changed && p_ && !p_->setSyncDelayMs(w.extraMs, opens_)) {
            // The device opened again after the window's last take: the
            // window was the old device's, its change is not the new one's.
            c_.undoChange(before);
            w.changed = false;
            w.extraMs = before;
            newGeneration();
        }
        return w;
    }

private:
    void mediaSession(uint64_t session) {
        if (session == session_) return;
        session_ = session;
        newGeneration();
    }
    void newGeneration() {
        ++gen_;
        c_.restart();
        if (p_) opens_ = p_->setSyncGeneration(gen_);
    }

    Controller& c_;
    Player* p_ = nullptr;
    uint64_t gen_ = 0;
    uint64_t opens_ = 0;    // the player's device opens when the generation started
    uint64_t session_ = 0;  // the media session tick() was last given
    std::vector<int64_t> video_, audio_;
};

}  // namespace jl::avsync
