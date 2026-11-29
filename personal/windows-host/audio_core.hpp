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

// -------------------------------------------------------------- gap fill

// Pepper's H4 review, item 1: silence on the host's clock while a capture
// is open but loopback hands over nothing. Loopback only delivers while
// the device's mix runs; the silent render stream keeps it running, but
// that stream can fail to open or break later, and then nothing comes
// while nothing plays.
//
// The timeline is the end of what was handed on (captured or filled), on
// the capture clock (LoopbackSource::nowUs). When no captured block has
// arrived for kStallUs, silence fills the timeline up to kLagUs before
// now, and keeps doing so on every pump until a block reaches past the
// filled timeline: the viewer keeps getting one packet per 10 ms. That
// block ends the fill and joins the timeline: a small gap before it is
// filled too, and its frames whose time was already filled are dropped
// (kLagUs, more than loopback's own delay, keeps that rare). A block
// wholly inside what was filled is dropped and the fill goes on (Pepper's
// second H4 review: ending the fill there let the next such block out as
// it was, back in time). A jump of more than kJoinMaxUs ahead restarts the
// stream instead of filling it; blocks wholly behind the fill that keep
// coming, with no stall between them, for more than kJoinMaxUs are a clock
// that disagrees, not loopback catching up, and the stream restarts on them
// rather than drop the sound for good: the only way the timeline goes back,
// and the restart flag says so. Such blocks that come now and then, with
// loopback stalled between them, are dropped and never restart (Pepper's
// third H4 review: the 200 ms had counted the time with no block).
// Otherwise the packets stay one run: no restart flag, so the viewer
// neither resyncs nor buffers again.
class GapFill {
public:
    static constexpr uint64_t kStallUs = 30'000;
    static constexpr uint64_t kLagUs = 20'000;
    static constexpr uint64_t kJoinMaxUs = 200'000;

    // A capture opened at nowUs: nothing handed on yet, the timeline
    // starts there.
    void reset(uint64_t nowUs) {
        anchorUs_ = nowUs;
        frames_ = 0;
        lastBlockUs_ = nowUs;
        filling_ = false;
    }
    bool filling() const { return filling_; }
    uint64_t spans() const { return spans_; }
    uint64_t endUs() const { return anchorUs_ + frames_ * 1'000'000 / kSampleRate; }

    struct Join {
        size_t silence = 0;      // silent frames to hand on before the block, from silenceUs
        uint64_t silenceUs = 0;
        size_t skip = 0;         // frames to drop from the block's start (all of them: drop it)
        bool restart = false;    // hand the block on as a discontinuity
    };
    // A captured block of `frames` from captureUs on, read at nowUs.
    Join captured(uint64_t captureUs, size_t frames, uint64_t nowUs) {
        Join j;
        // The first block after loopback stalled (nothing for kStallUs, as
        // for starting the fill) starts a new run of blocks.
        if (nowUs >= lastBlockUs_ + kStallUs) runSinceUs_ = nowUs;
        lastBlockUs_ = nowUs;
        if (filling_) {
            const uint64_t end = endUs();
            if (captureUs >= end) {
                const uint64_t gap = captureUs - end;
                if (gap > kJoinMaxUs) {
                    j.restart = true;
                } else {
                    j.silence = size_t(gap * kSampleRate / 1'000'000);
                    j.silenceUs = end;
                }
            } else {
                const uint64_t skip = ((end - captureUs) * kSampleRate + 999'999) / 1'000'000;
                if (skip < frames) {
                    j.skip = size_t(skip);  // the part past the fill goes on from its end
                } else {
                    // All of it was filled: dropped, the timeline stays and
                    // the fill goes on. A fill starts with a stall, so every
                    // block of this run so far was dropped like this one.
                    // Only when they have kept coming for more than
                    // kJoinMaxUs is that a clock running behind, and the
                    // stream restarts on them. The time with no block at
                    // all does not count (Pepper's third H4 review).
                    if (nowUs <= runSinceUs_ + kJoinMaxUs) {
                        j.skip = frames;
                        return j;
                    }
                    j.restart = true;
                }
            }
            filling_ = false;
        }
        anchorUs_ = captureUs;
        frames_ = frames;
        return j;
    }
    // Silence due by nowUs (0: none), the first frame at firstUs. At most
    // 200 ms at once: after a longer hold-up of the thread the timeline
    // jumps to the last 200 ms and restart says so.
    size_t due(uint64_t nowUs, uint64_t& firstUs, bool& restart) {
        restart = false;
        if (!filling_) {
            if (nowUs < lastBlockUs_ + kStallUs) return 0;
            filling_ = true;
            ++spans_;
        }
        if (nowUs < anchorUs_ + kLagUs) return 0;
        const uint64_t total = (nowUs - kLagUs - anchorUs_) * kSampleRate / 1'000'000;
        if (total <= frames_) return 0;
        uint64_t n = total - frames_;
        constexpr uint64_t kMax = kSampleRate / 5;
        if (n > kMax) {
            frames_ = total - kMax;
            n = kMax;
            restart = true;
        }
        firstUs = anchorUs_ + frames_ * 1'000'000 / kSampleRate;
        frames_ += n;
        return size_t(n);
    }

private:
    uint64_t anchorUs_ = 0, frames_ = 0;  // the timeline ends frames_ after anchorUs_
    uint64_t lastBlockUs_ = 0;            // when loopback last handed over a block
    bool filling_ = false;
    uint64_t runSinceUs_ = 0;             // when the first block after loopback last stalled came
                                          // (set before a fill reads it: a fill starts with a stall)
    uint64_t spans_ = 0;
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

inline const char* notedName(RequestState::Noted n) {
    switch (n) {
    case RequestState::Noted::Started: return "start";
    case RequestState::Noted::Refreshed: return "refresh";
    case RequestState::Noted::Moved: return "moved";
    case RequestState::Noted::Stopped: return "stop";
    case RequestState::Noted::NotOpus: return "not_opus";
    }
    return "?";
}

// Pepper's H4 review, item 2: the requests the MRM1 thread noted, for the
// audio thread to log. The MRM1 thread (the pointer's) only counts here,
// under the lock it already holds for RequestState, and never writes the
// log; the audio thread takes one line at most every kIntervalMs with the
// counts since the last line and the last request's details. A repeat
// (Refreshed, once a second per viewer) is not a line.
class RequestLog {
public:
    static constexpr int64_t kIntervalMs = 1000;
    struct Line {
        uint64_t started = 0, moved = 0, stopped = 0, notOpus = 0;
        RequestState::Noted last = RequestState::Noted::Refreshed;
        uint32_t peer = 0;  // IPv4, network byte order
        uint16_t port = 0;
        uint64_t gen = 0;
        uint8_t flags = 0;
        uint64_t total = 0;  // 0x45 requests counted when the last one came
    };

    void note(RequestState::Noted n, uint32_t peer, uint8_t flags, uint16_t port, uint64_t gen, uint64_t total) {
        switch (n) {
        case RequestState::Noted::Started: ++p_.started; break;
        case RequestState::Noted::Moved: ++p_.moved; break;
        case RequestState::Noted::Stopped: ++p_.stopped; break;
        case RequestState::Noted::NotOpus: ++p_.notOpus; break;
        case RequestState::Noted::Refreshed: return;
        }
        p_.last = n;
        p_.peer = peer;
        p_.flags = flags;
        p_.port = port;
        p_.gen = gen;
        p_.total = total;
        pending_ = true;
    }
    // The line due at nowMs, if any.
    bool take(int64_t nowMs, Line& out) {
        if (!pending_ || nowMs < nextMs_) return false;
        out = p_;
        p_ = Line{};
        pending_ = false;
        nextMs_ = nowMs + kIntervalMs;
        return true;
    }

private:
    Line p_;
    bool pending_ = false;
    int64_t nextMs_ = INT64_MIN;
};

// The audio thread's own audio.start (and moved) and audio.stop lines, one
// a second at most (Pepper's H4 review, item 2, the same rule as
// RequestLog): every line takes the log lock the video thread shares and
// holds up this thread's packets while it is written, and a viewer can
// move its port or turn sound on and off on every request. The first
// change in a second is written at once; the rest are counted, and once
// the second is up one line says how many and how it ended.
class StreamLog {
public:
    static constexpr int64_t kIntervalMs = 1000;
    enum class Kind : uint8_t { Start, Moved, Stop };
    struct Folded {
        uint64_t starts = 0, moves = 0, stops = 0;
        Kind last = Kind::Stop;
    };

    // A change at nowMs. True: write its line now. False: it is counted
    // for the next take().
    bool note(Kind k, int64_t nowMs) {
        if (!pending_ && nowMs >= nextMs_) {
            nextMs_ = nowMs + kIntervalMs;
            return true;
        }
        ++(k == Kind::Start ? f_.starts : k == Kind::Moved ? f_.moves : f_.stops);
        f_.last = k;
        pending_ = true;
        return false;
    }
    // The changes not written, once their second is up.
    bool take(int64_t nowMs, Folded& out) {
        if (!pending_ || nowMs < nextMs_) return false;
        out = f_;
        f_ = Folded{};
        pending_ = false;
        nextMs_ = nowMs + kIntervalMs;
        return true;
    }

private:
    Folded f_;
    bool pending_ = false;
    int64_t nextMs_ = INT64_MIN;
};

inline const char* streamKindName(StreamLog::Kind k) {
    switch (k) {
    case StreamLog::Kind::Start: return "start";
    case StreamLog::Kind::Moved: return "moved";
    case StreamLog::Kind::Stop: return "stop";
    }
    return "?";
}

}  // namespace jlh::audio
