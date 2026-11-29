#pragma once
// H4: what Windows plays, as interleaved 48 kHz stereo s16 for the
// pipeline (audio_core.hpp). Design doc §3 (H4).
//
// WASAPI loopback on the default output device (eRender, eConsole), shared
// mode; Windows converts to 48 kHz stereo float (AUTOCONVERTPCM) and, when
// it will not, the device's own mix format is taken at 48 kHz and reduced
// to stereo here. Never changes, mutes or takes over a device.
//
// Silence: loopback hands over nothing while nothing plays, so while it
// captures, a silent render stream of its own runs on the same device
// (written as zeros, never audible). The device's mix then always runs and
// loopback delivers on the device's clock even in silence (zeros, which
// Windows may also flag silent), so the viewer gets one packet per 10 ms
// whether anything plays or not. Opening that stream can fail for a moment
// right after a switch (AUDCLNT_E_DEVICE_IN_USE was seen on jenny-win01
// when the default moved while a sound played): it is tried again once a
// second while the capture runs. Pepper's H4 review, item 1: a stream that
// ran and then fails (topping it up returns an error) is released and
// opened again the same way, and while it is down and loopback hands over
// nothing, silence is made on this PC's clock with the capture still open
// (jlh::audio::GapFill): the packets never stop.
//
// The default device follows Windows: a device switch (Sound settings, a
// headset plugged in), a device that goes away or is disabled, or a
// capture the device invalidated (format change), reopens on the new
// default at once (IMMNotificationClient only raises flags; the capture
// thread acts, plus a check of the default once a second in case a
// notification is missed). With no output device at all nothing is
// captured: silence is made on this PC's clock instead
// (jlh::audio::SilenceClock), the viewer's stream and the connection stay
// up, and the first device that appears is used. Each switch tells the
// viewer to resync (the restart flag).
//
// One thread (the audio thread, COM MTA) calls everything here.

#include "audio_core.hpp"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct IMMDeviceEnumerator;
struct IMMDevice;
struct IAudioClient;
struct IAudioCaptureClient;
struct IAudioRenderClient;

namespace jlh::audio {

class NotificationClient;

class LoopbackSource {
public:
    using Log = std::function<void(const std::string&)>;
    // pcm: `frames` interleaved stereo s16 frames, the first at captureUs
    // (nowUs's clock). discontinuity: see Pipeline::push.
    using Sink = std::function<void(const int16_t* pcm, size_t frames, uint64_t captureUs, bool discontinuity)>;

    struct Stats {
        uint64_t opens = 0;          // captures opened
        uint64_t deviceChanges = 0;  // reopened for a switch, a device gone, an invalidated capture
        uint64_t noDevice = 0;       // spans with no output device
        uint64_t openFailures = 0;
        uint64_t blocks = 0;         // loopback buffers read
        uint64_t silentBlocks = 0;   // of those, flagged silent by Windows
        uint64_t glitches = 0;       // loopback buffers flagged as a discontinuity after the first
        uint64_t capturedFrames = 0;
        uint64_t silenceFrames = 0;  // made here while nothing could be captured
        bool keepAlive = false;      // the silent render stream runs
        uint64_t keepAliveFailures = 0;  // tries to open it that failed
        uint64_t keepAliveLost = 0;      // it ran, then failed: released, opened again a second later
        uint64_t fillFrames = 0;     // silence made while a capture was open but handed over nothing
        uint64_t fillSpans = 0;      // times that began
        uint64_t joinDropped = 0;    // captured frames dropped, their time already filled
    uint64_t faultDropped = 0;   // --audio-probe-keepalive-fault only: silent loopback buffers dropped
    };

    explicit LoopbackSource(Log log);
    ~LoopbackSource();
    LoopbackSource(const LoopbackSource&) = delete;
    LoopbackSource& operator=(const LoopbackSource&) = delete;

    // The device enumerator and its notifications. False: no sound at all.
    bool init(std::string& err);
    // Every few ms while a viewer wants sound: follows the default device,
    // reads what loopback has and hands it to `sink` in order (or silence
    // when there is nothing to capture).
    void pump(const Sink& sink);
    // Nobody wants sound: the capture closes and the device is let go.
    void stop();

    bool capturing() const { return open_; }
    const std::string& deviceName() const { return devName_; }
    const Stats& stats() const { return st_; }

    // QueryPerformanceCounter in microseconds: the clock WASAPI stamps
    // loopback buffers with, so captured and made-up audio share one
    // timeline.
    static uint64_t nowUs();

    // --audio-probe-keepalive-fault only: while on, the silent render
    // stream acts as broken (topping it up and opening it fail with
    // E_FAIL) and loopback as a real card's without it (silent buffers are
    // dropped: nothing comes while nothing plays), so the probe shows the
    // stream released, the gap filled, sound joining and the stream back
    // once it is off. Never set by the host itself.
    void setKeepAliveFault(bool on) { keepFault_ = on; }

private:
    bool tryOpen(uint64_t now);
    void reopen(const char* reason, uint64_t now);
    void closeDevice();
    bool openKeepAlive();
    long topUpKeepAlive();  // HRESULT
    void loseKeepAlive(long hr, uint64_t now);
    long readAll(const Sink& sink);  // HRESULT
    void handOn(const Sink& sink, const int16_t* pcm, size_t frames, uint64_t captureUs);
    void handOnSilence(const Sink& sink, size_t frames, uint64_t firstUs);
    bool deviceActive();
    std::wstring defaultId();
    void fail(const char* step, long hr);

    Log log_;
    IMMDeviceEnumerator* enum_ = nullptr;
    NotificationClient* notify_ = nullptr;
    IMMDevice* dev_ = nullptr;
    IAudioClient* capClient_ = nullptr;
    IAudioCaptureClient* cap_ = nullptr;
    IAudioClient* keepClient_ = nullptr;
    IAudioRenderClient* keepRender_ = nullptr;
    uint32_t keepFrames_ = 0;
    uint32_t keepBlockAlign_ = 0;
    PcmFormat fmt_;
    std::wstring devId_;
    std::string devName_;
    bool open_ = false;
    bool discontinuity_ = true;
    bool firstBlock_ = true;
    bool noDeviceLogged_ = false;
    std::string lastFail_;
    uint64_t nextTryUs_ = 0;
    uint64_t nextDefaultCheckUs_ = 0;
    uint64_t nextKeepTryUs_ = 0;
    bool keepFailLogged_ = false;  // this capture's silent render stream failed and was logged
    bool keepFault_ = false;
    bool fillLogged_ = false;      // this capture's first gap fill was logged
    SilenceClock silence_;
    GapFill gap_;
    std::vector<int16_t> buf_, zeros_;
    Stats st_;
};

}  // namespace jlh::audio
