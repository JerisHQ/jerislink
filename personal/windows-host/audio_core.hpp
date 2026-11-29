#pragma once
// H4: the host side of the sound, without Windows headers so host_test.cpp
// can drive it on any platform. The Mac host is the reference
// (mac-host AudioStreamer.swift, COpusShim/jl_opus.c); nothing here is new
// wire.
//
// MRA1 v2 (host -> viewer, one UDP datagram per packet, sealed with the
// session's h2v tag like every other host datagram; the viewer's parser is
// windows-client/audio_jitter.hpp parseMra1):
//   0..3   "MRA1"
//   4      version 2 (Opus)
//   5      flags (0x01 = first packet after the capture (re)started)
//   6..9   sequence, big-endian u32 (one per packet, wraps)
//   10..17 capture time of the first frame, microseconds, big-endian u64
//   18..19 frame count, big-endian u16: 480 (10 ms at 48 kHz)
//   20...  one Opus packet (1..1275 bytes) that decodes to 480 stereo frames
//
// The viewer asks with MRM1 0x45 (13 bytes: flags u8, port u16 BE) at
// least every 10 s (it sends one a second): flag 0x01 send audio to this
// viewer's address at `port`, 0x02 it decodes Opus; flags 0 stop at once.
// This host sends Opus only: a request without 0x02 (an A1 viewer, which
// cannot talk to a Windows host anyway) is ignored. The request belongs to
// the session it came in: another session forgets it.
//
// Opus as the Mac: 48 kHz stereo, OPUS_APPLICATION_AUDIO, 128 kbps VBR,
// complexity 10, in-band FEC flag on with 0 % expected loss (CELT only at
// this rate, so no FEC is coded; the viewer conceals loss with PLC).

#include <opus.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace jlh::audio {

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
constexpr int kFramesPerPacket = 480;  // 10 ms
constexpr size_t kHeaderBytes = 20;
constexpr size_t kMaxOpusPayload = 1275;
constexpr size_t kMaxPacketBytes = kHeaderBytes + kMaxOpusPayload;
constexpr uint8_t kVersionOpus = 2;
constexpr uint8_t kFlagRestart = 0x01;
constexpr uint8_t kRequestEnable = 0x01;
constexpr uint8_t kRequestOpus = 0x02;
constexpr int kOpusBitrate = 128000;
constexpr int kOpusComplexity = 10;
// The viewer repeats 0x45 every second; the slack covers a viewer main loop
// held up by a long window drag (as the Mac).
constexpr int64_t kRequestTimeoutMs = 10'000;

// One MRA1 v2 datagram into `out` (at least kHeaderBytes + bytes). Returns
// its length, 0 when the payload is empty or too long.
inline size_t writeMra1Opus(uint8_t* out, size_t cap, uint32_t seq, uint64_t captureUs, uint8_t flags,
                            uint16_t frames, const uint8_t* opus, size_t bytes) {
    if (bytes == 0 || bytes > kMaxOpusPayload || cap < kHeaderBytes + bytes) return 0;
    out[0] = 'M';
    out[1] = 'R';
    out[2] = 'A';
    out[3] = '1';
    out[4] = kVersionOpus;
    out[5] = flags;
    for (int i = 0; i < 4; ++i) out[6 + i] = uint8_t(seq >> (24 - 8 * i));
    for (int i = 0; i < 8; ++i) out[10 + i] = uint8_t(captureUs >> (56 - 8 * i));
    out[18] = uint8_t(frames >> 8);
    out[19] = uint8_t(frames);
    std::memcpy(out + kHeaderBytes, opus, bytes);
    return kHeaderBytes + bytes;
}

// ------------------------------------------------------------ conversion

// One interleaved capture format (what WASAPI hands over).
struct PcmFormat {
    int channels = 2;
    int bitsPerSample = 32;  // container bits: 16, 24 or 32
    bool isFloat = true;
    int blockAlign = 8;      // bytes per frame
};

inline bool convertible(const PcmFormat& f) {
    if (f.channels < 1 || f.channels > 32) return false;
    if (f.isFloat) return f.bitsPerSample == 32 && f.blockAlign == f.channels * 4;
    return (f.bitsPerSample == 16 || f.bitsPerSample == 24 || f.bitsPerSample == 32) &&
           f.blockAlign == f.channels * f.bitsPerSample / 8;
}

inline int16_t floatToS16(float v) {
    if (!(v == v)) return 0;  // NaN
    const float c = std::clamp(v, -1.0f, 1.0f);
    return int16_t(std::lround(c * 32767.0f));
}

// `frames` frames of `f` to interleaved stereo s16 (out: frames * 2).
// Mono goes to both sides; more than two channels keep front left and
// front right (WASAPI's own conversion, when Windows did it, already
// mixed the rest in). data == nullptr: silence.
inline bool toStereoS16(const uint8_t* data, size_t frames, const PcmFormat& f, int16_t* out) {
    if (!convertible(f)) return false;
    if (!data) {
        std::fill(out, out + frames * kChannels, int16_t(0));
        return true;
    }
    const int bytes = f.bitsPerSample / 8;
    auto sample = [&](const uint8_t* frame, int ch) -> int16_t {
        const uint8_t* s = frame + size_t(ch) * size_t(bytes);
        if (f.isFloat) {
            float v;
            std::memcpy(&v, s, 4);
            return floatToS16(v);
        }
        if (bytes == 2) return int16_t(uint16_t(s[0]) | uint16_t(s[1]) << 8);
        // 24 / 32-bit integer: the top 16 bits.
        return int16_t(uint16_t(s[bytes - 2]) | uint16_t(s[bytes - 1]) << 8);
    };
    for (size_t i = 0; i < frames; ++i) {
        const uint8_t* fr = data + i * size_t(f.blockAlign);
        const int16_t l = sample(fr, 0);
        out[i * 2] = l;
        out[i * 2 + 1] = f.channels >= 2 ? sample(fr, 1) : l;
    }
    return true;
}

// ---------------------------------------------------------------- chunker

// Cuts interleaved stereo s16 into 480-frame packets and gives each the
// capture time of its first frame (the Mac AudioChunker): the start time of
// the oldest pending frame plus the frames before it.
class Chunker {
public:
    // Appends `frames` captured from `captureUs` on and calls
    // onChunk(const int16_t* pcm, uint64_t captureUs) per complete packet.
    template <class F>
    void append(const int16_t* pcm, size_t frames, uint64_t captureUs, F&& onChunk) {
        if (pending_.empty()) startUs_ = captureUs;
        pending_.insert(pending_.end(), pcm, pcm + frames * kChannels);
        const size_t chunk = size_t(kFramesPerPacket) * kChannels;
        size_t off = 0;
        while (pending_.size() - off >= chunk) {
            onChunk(pending_.data() + off, startUs_ + framesToUs(off / kChannels));
            off += chunk;
        }
        if (off) {
            pending_.erase(pending_.begin(), pending_.begin() + std::ptrdiff_t(off));
            startUs_ += framesToUs(off / kChannels);
        }
    }
    void reset() { pending_.clear(); }
    size_t pendingFrames() const { return pending_.size() / kChannels; }

    static uint64_t framesToUs(uint64_t frames) { return frames * 1'000'000 / kSampleRate; }

private:
    std::vector<int16_t> pending_;
    uint64_t startUs_ = 0;
};

// ------------------------------------------------------------ level meter

// RMS and peak of what was captured over one log window, in dBFS (the Mac
// AudioLevelMeter).
class LevelMeter {
public:
    struct Level {
        double rmsDb = -120, peakDb = -120;
        uint64_t frames = 0;
    };
    void add(const int16_t* pcm, size_t frames) {
        for (size_t i = 0; i < frames * kChannels; ++i) {
            const double v = pcm[i] / 32768.0;
            sum_ += v * v;
            peak_ = std::max(peak_, std::fabs(v));
        }
        frames_ += frames;
    }
    static double dbfs(double linear) { return linear > 0 ? std::max(-120.0, 20 * std::log10(linear)) : -120.0; }
    Level take() {
        const double n = double(frames_) * kChannels;
        Level l{dbfs(n > 0 ? std::sqrt(sum_ / n) : 0), dbfs(peak_), frames_};
        sum_ = peak_ = 0;
        frames_ = 0;
        return l;
    }

private:
    double sum_ = 0, peak_ = 0;
    uint64_t frames_ = 0;
};

// ------------------------------------------------------------------ Opus

class OpusEnc {
public:
    OpusEnc() = default;
    ~OpusEnc() {
        if (enc_) opus_encoder_destroy(enc_);
    }
    OpusEnc(const OpusEnc&) = delete;
    OpusEnc& operator=(const OpusEnc&) = delete;

    bool open(std::string& err) {
        if (enc_) return true;
        int e = 0;
        enc_ = opus_encoder_create(kSampleRate, kChannels, OPUS_APPLICATION_AUDIO, &e);
        if (!enc_) {
            err = std::string("opus_encoder_create: ") + opus_strerror(e);
            return false;
        }
        const int r[] = {opus_encoder_ctl(enc_, OPUS_SET_BITRATE(kOpusBitrate)),
                         opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(kOpusComplexity)),
                         opus_encoder_ctl(enc_, OPUS_SET_INBAND_FEC(1)),
                         opus_encoder_ctl(enc_, OPUS_SET_PACKET_LOSS_PERC(0))};
        for (int x : r) {
            if (x != OPUS_OK) {
                err = std::string("opus_encoder_ctl: ") + opus_strerror(x);
                opus_encoder_destroy(enc_);
                enc_ = nullptr;
                return false;
            }
        }
        opus_int32 la = 0;
        if (opus_encoder_ctl(enc_, OPUS_GET_LOOKAHEAD(&la)) == OPUS_OK) lookahead_ = la;
        return true;
    }
    // One 480-frame packet. Bytes written, or <= 0 on an error.
    int encode(const int16_t* pcm, uint8_t* out, int cap) {
        if (!enc_) return OPUS_INVALID_STATE;
        return opus_encode(enc_, pcm, kFramesPerPacket, out, cap);
    }
    // A new stream (after a restart flag): no state from the old one.
    void reset() {
        if (enc_) opus_encoder_ctl(enc_, OPUS_RESET_STATE);
    }
    int lookaheadFrames() const { return lookahead_; }

private:
    OpusEncoder* enc_ = nullptr;
    int lookahead_ = 0;
};

// -------------------------------------------------------------- pipeline

// Captured stereo s16 in, MRA1 v2 datagrams out: the chunker, the level
// meter, the encoder, the sequence and the restart flag. One thread.
class Pipeline {
public:
    bool open(std::string& err) { return enc_.open(err); }
    void setFirstSeq(uint32_t seq) { seq_ = seq; }

    // discontinuity: these frames do not follow the last ones (a new
    // capture, another device, generated silence instead of capture, a
    // new viewer): the partial packet goes, the encoder starts over and
    // the next packet carries the restart flag, so the viewer resyncs.
    template <class Emit>
    void push(const int16_t* pcm, size_t frames, uint64_t captureUs, bool discontinuity, Emit&& emit) {
        if (discontinuity) restart();
        meter_.add(pcm, frames);
        chunker_.append(pcm, frames, captureUs, [&](const int16_t* c, uint64_t us) {
            uint8_t opus[kMaxOpusPayload];
            const int n = enc_.encode(c, opus, int(sizeof(opus)));
            if (n <= 0) {
                ++encodeErrors_;  // the viewer conceals the gap (PLC)
                return;
            }
            uint8_t pkt[kMaxPacketBytes];
            const size_t m = writeMra1Opus(pkt, sizeof(pkt), ++seq_, us, flags_, uint16_t(kFramesPerPacket), opus,
                                           size_t(n));
            flags_ = 0;
            ++packets_;
            payloadBytes_ += uint64_t(n);
            windowPayloadBytes_ += uint64_t(n);
            emit(pkt, m);
        });
    }
    void restart() {
        chunker_.reset();
        enc_.reset();
        flags_ = kFlagRestart;
    }

    uint64_t packets() const { return packets_; }
    uint64_t encodeErrors() const { return encodeErrors_; }
    uint64_t payloadBytes() const { return payloadBytes_; }
    uint64_t takeWindowPayloadBytes() {
        const uint64_t b = windowPayloadBytes_;
        windowPayloadBytes_ = 0;
        return b;
    }
    LevelMeter::Level takeLevel() { return meter_.take(); }
    uint32_t lastSeq() const { return seq_; }
    bool restartPending() const { return flags_ & kFlagRestart; }
    int lookaheadFrames() const { return enc_.lookaheadFrames(); }

private:
    OpusEnc enc_;
    Chunker chunker_;
    LevelMeter meter_;
    uint32_t seq_ = 0;
    uint8_t flags_ = kFlagRestart;
    uint64_t packets_ = 0, encodeErrors_ = 0, payloadBytes_ = 0, windowPayloadBytes_ = 0;
};

// ---------------------------------------------------------- silence clock

// Silence made on the host's own clock while there is nothing to capture
// (no output device, or it would not open): the viewer keeps getting
// 10 ms packets at the live edge, so the sound neither stops nor drifts,
// and comes back at normal latency when a device does.
class SilenceClock {
public:
    void start(uint64_t nowUs) {
        startUs_ = nowUs;
        frames_ = 0;
        running_ = true;
    }
    void stop() { running_ = false; }
    bool running() const { return running_; }
    // Frames due by nowUs that were not handed out yet, and the time of the
    // first of them. Never more than 200 ms at once (a stalled thread
    // catches up with one block; the viewer trims to the live edge).
    size_t due(uint64_t nowUs, uint64_t& firstUs) {
        if (!running_ || nowUs <= startUs_) return 0;
        const uint64_t total = (nowUs - startUs_) * kSampleRate / 1'000'000;
        if (total <= frames_) return 0;
        uint64_t n = total - frames_;
        constexpr uint64_t kMax = kSampleRate / 5;
        if (n > kMax) {
            frames_ = total - kMax;
            n = kMax;
        }
        firstUs = startUs_ + frames_ * 1'000'000 / kSampleRate;
        frames_ += n;
        return size_t(n);
    }

private:
    uint64_t startUs_ = 0, frames_ = 0;
    bool running_ = false;
};

// ---------------------------------------------------------------- request

// What the viewer asked for with MRM1 0x45, and until when. The MRM1
// thread notes requests (already through the tag, format and replay
// checks); the audio thread polls with the session the broker has now.
class RequestState {
public:
    enum class Noted { Started, Refreshed, Moved, Stopped, NotOpus };
    enum class Off { None, Timeout, Viewer, Session };
    struct Want {
        bool on = false;
        uint16_t port = 0;
        uint64_t gen = 0;
        Off why = Off::None;  // when !on: why it ended (None: nothing was asked)
    };

    Noted note(uint8_t flags, uint16_t port, uint64_t gen, int64_t nowMs) {
        if (!(flags & kRequestEnable)) {
            if (on_) stopped_ = Off::Viewer;
            on_ = false;
            return Noted::Stopped;
        }
        if (!(flags & kRequestOpus)) return Noted::NotOpus;
        const bool was = on_;
        const bool moved = was && (port != port_ || gen != gen_);
        on_ = true;
        port_ = port;
        gen_ = gen;
        untilMs_ = nowMs + kRequestTimeoutMs;
        stopped_ = Off::None;
        return !was ? Noted::Started : moved ? Noted::Moved : Noted::Refreshed;
    }

    // currentGen: the broker's session now (0: none). A request of another
    // session, or one not repeated for kRequestTimeoutMs, ends here.
    Want poll(int64_t nowMs, uint64_t currentGen) {
        if (on_ && gen_ != currentGen) {
            on_ = false;
            stopped_ = Off::Session;
        } else if (on_ && nowMs > untilMs_) {
            on_ = false;
            stopped_ = Off::Timeout;
        }
        Want w;
        w.on = on_;
        w.port = port_;
        w.gen = gen_;
        w.why = on_ ? Off::None : stopped_;
        return w;
    }

private:
    bool on_ = false;
    uint16_t port_ = 0;
    uint64_t gen_ = 0;
    int64_t untilMs_ = 0;
    Off stopped_ = Off::None;
};

inline const char* offName(RequestState::Off o) {
    switch (o) {
    case RequestState::Off::None: return "none";
    case RequestState::Off::Timeout: return "timeout";
    case RequestState::Off::Viewer: return "viewer";
    case RequestState::Off::Session: return "session";
    }
    return "?";
}

}  // namespace jlh::audio
