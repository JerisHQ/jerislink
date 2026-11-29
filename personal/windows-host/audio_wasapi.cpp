// H4: WASAPI loopback of the default output device (audio_wasapi.hpp).

#include "audio_wasapi.hpp"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propidl.h>
#include <propsys.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace jlh::audio {

namespace {

constexpr REFERENCE_TIME kBufferHns = 2'000'000;  // 200 ms in 100 ns units
constexpr uint64_t kRetryUs = 2'000'000;            // no device / failed open: try again
constexpr uint64_t kDefaultCheckUs = 1'000'000;     // the default device looked up again
constexpr uint64_t kKeepRetryUs = 1'000'000;        // silent render stream that failed: try again
// HRESULT_FROM_WIN32(ERROR_NOT_FOUND): GetDefaultAudioEndpoint with no device.
constexpr HRESULT kNotFound = HRESULT(0x80070490);
// PKEY_Device_FriendlyName, spelled out so no GUID library is needed.
const PROPERTYKEY kFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
// KSDATAFORMAT_SUBTYPE_PCM / _IEEE_FLOAT: {0000000X-0000-0010-8000-00aa00389b71}.
bool isSubtype(const GUID& g, unsigned long tag) {
    static const unsigned char tail[8] = {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
    return g.Data1 == tag && g.Data2 == 0 && g.Data3 == 0x10 && std::memcmp(g.Data4, tail, 8) == 0;
}

template <class T>
void release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

std::string utf8(const wchar_t* w) {
    if (!w || !*w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(size_t(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

// The mix format as PcmFormat; rate out separately. False: not PCM/float.
bool describe(const WAVEFORMATEX* w, PcmFormat& f, unsigned& rate) {
    if (!w) return false;
    rate = w->nSamplesPerSec;
    f.channels = w->nChannels;
    f.bitsPerSample = w->wBitsPerSample;
    f.blockAlign = w->nBlockAlign;
    if (w->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) f.isFloat = true;
    else if (w->wFormatTag == WAVE_FORMAT_PCM) f.isFloat = false;
    else if (w->wFormatTag == WAVE_FORMAT_EXTENSIBLE && w->cbSize >= 22) {
        const auto* x = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(w);
        if (isSubtype(x->SubFormat, 3)) f.isFloat = true;
        else if (isSubtype(x->SubFormat, 1)) f.isFloat = false;
        else return false;
    } else {
        return false;
    }
    return true;
}

std::string formatText(const PcmFormat& f, unsigned rate) {
    char b[96];
    std::snprintf(b, sizeof(b), "%uHz/%dch/%dbit-%s", rate, f.channels, f.bitsPerSample, f.isFloat ? "float" : "int");
    return b;
}

}  // namespace

// Windows calls this on its own threads: it only raises flags for the
// audio thread (no COM calls, no locks, nothing that can block).
class NotificationClient final : public IMMNotificationClient {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** p) override {
        if (!p) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *p = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *p = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) defaultChanged_ = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        stateChanged_ = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        stateChanged_ = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        stateChanged_ = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

    bool takeDefaultChanged() { return defaultChanged_.exchange(false); }
    bool takeStateChanged() { return stateChanged_.exchange(false); }

private:
    std::atomic<ULONG> ref_{1};
    std::atomic<bool> defaultChanged_{false}, stateChanged_{false};
};

LoopbackSource::LoopbackSource(Log log) : log_(std::move(log)) {}

LoopbackSource::~LoopbackSource() {
    closeDevice();
    if (enum_ && notify_) enum_->UnregisterEndpointNotificationCallback(notify_);
    release(notify_);
    release(enum_);
}

uint64_t LoopbackSource::nowUs() {
    static const uint64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return uint64_t(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const uint64_t t = uint64_t(c.QuadPart);
    return t / freq * 1'000'000 + t % freq * 1'000'000 / freq;
}

bool LoopbackSource::init(std::string& err) {
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&enum_));
    if (FAILED(hr)) {
        char b[64];
        std::snprintf(b, sizeof(b), "MMDeviceEnumerator hr=0x%08lx", static_cast<unsigned long>(hr));
        err = b;
        return false;
    }
    notify_ = new NotificationClient;
    hr = enum_->RegisterEndpointNotificationCallback(notify_);
    if (FAILED(hr)) {
        // The once-a-second default check still follows a switch.
        char b[96];
        std::snprintf(b, sizeof(b), "audio.notify FAIL hr=0x%08lx (default device checked once a second)",
                      static_cast<unsigned long>(hr));
        log_(b);
        release(notify_);
    }
    return true;
}

void LoopbackSource::fail(const char* step, long hr) {
    char b[160];
    std::snprintf(b, sizeof(b), "audio.capture FAIL step=%s hr=0x%08lx", step, static_cast<unsigned long>(hr));
    // One line per distinct failure until something opens (retries every 2 s).
    if (lastFail_ != b) {
        lastFail_ = b;
        log_(std::string(b) + " (silence sent; trying again every 2 s)");
    }
    ++st_.openFailures;
}

std::wstring LoopbackSource::defaultId() {
    std::wstring id;
    IMMDevice* d = nullptr;
    if (SUCCEEDED(enum_->GetDefaultAudioEndpoint(eRender, eConsole, &d)) && d) {
        LPWSTR w = nullptr;
        if (SUCCEEDED(d->GetId(&w)) && w) {
            id = w;
            CoTaskMemFree(w);
        }
        d->Release();
    }
    return id;
}

bool LoopbackSource::deviceActive() {
    DWORD s = 0;
    return dev_ && SUCCEEDED(dev_->GetState(&s)) && s == DEVICE_STATE_ACTIVE;
}

void LoopbackSource::closeDevice() {
    if (capClient_) capClient_->Stop();
    if (keepClient_) keepClient_->Stop();
    release(cap_);
    release(capClient_);
    release(keepRender_);
    release(keepClient_);
    release(dev_);
    keepFrames_ = 0;
    st_.keepAlive = false;
    keepFailLogged_ = false;
    open_ = false;
}

bool LoopbackSource::openKeepAlive() {
    WAVEFORMATEX* mix = nullptr;
    HRESULT hr = keepFault_ ? E_FAIL
                            : dev_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                             reinterpret_cast<void**>(&keepClient_));
    if (SUCCEEDED(hr)) hr = keepClient_->GetMixFormat(&mix);
    if (SUCCEEDED(hr)) hr = keepClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, kBufferHns, 0, mix, nullptr);
    if (mix) {
        keepBlockAlign_ = mix->nBlockAlign;
        CoTaskMemFree(mix);
    }
    UINT32 frames = 0;
    if (SUCCEEDED(hr)) hr = keepClient_->GetBufferSize(&frames);
    if (SUCCEEDED(hr))
        hr = keepClient_->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&keepRender_));
    if (SUCCEEDED(hr)) {
        keepFrames_ = frames;
        hr = topUpKeepAlive();
        if (SUCCEEDED(hr)) hr = keepClient_->Start();
    }
    if (FAILED(hr)) {
        ++st_.keepAliveFailures;
        // Once per capture; the capture thread tries again every second.
        if (!keepFailLogged_) {
            keepFailLogged_ = true;
            char b[160];
            std::snprintf(b, sizeof(b),
                          "audio.keepalive FAIL hr=0x%08lx (tried again every second; until then silence is "
                          "filled while loopback is quiet)",
                          static_cast<unsigned long>(hr));
            log_(b);
        }
        release(keepRender_);
        release(keepClient_);
        keepFrames_ = 0;
        return false;
    }
    return true;
}

// Zeros up to the stream's buffer. An error (the device invalidated the
// stream, the audio service restarted) goes back to pump, which lets the
// stream go (loseKeepAlive) instead of topping up a dead one forever.
long LoopbackSource::topUpKeepAlive() {
    if (!keepRender_ || !keepClient_) return S_OK;
    if (keepFault_) return E_FAIL;
    UINT32 pad = 0;
    HRESULT hr = keepClient_->GetCurrentPadding(&pad);
    if (FAILED(hr) || pad >= keepFrames_) return hr;
    const UINT32 room = keepFrames_ - pad;
    BYTE* p = nullptr;
    hr = keepRender_->GetBuffer(room, &p);
    if (FAILED(hr)) return hr;
    if (!p) return E_POINTER;
    std::memset(p, 0, size_t(room) * keepBlockAlign_);
    return keepRender_->ReleaseBuffer(room, 0);
}

// Pepper's H4 review, item 1: the silent render stream ran and then
// failed. It is let go and pump opens it again a second later, as after a
// failed open; GapFill keeps the packets going meanwhile. One line until
// it is back (a failed reopen is counted, not logged again).
void LoopbackSource::loseKeepAlive(long hr, uint64_t now) {
    if (keepClient_) keepClient_->Stop();
    release(keepRender_);
    release(keepClient_);
    keepFrames_ = 0;
    st_.keepAlive = false;
    ++st_.keepAliveLost;
    nextKeepTryUs_ = now + kKeepRetryUs;
    if (!keepFailLogged_) {
        keepFailLogged_ = true;
        char b[96];
        std::snprintf(b, sizeof(b), "audio.keepalive lost hr=0x%08lx", static_cast<unsigned long>(hr));
        log_(std::string(b) + " device=\"" + devName_ +
             "\" (released; opened again every second; silence filled while loopback is quiet)");
    }
}

bool LoopbackSource::tryOpen(uint64_t now) {
    closeDevice();
    nextTryUs_ = now + kRetryUs;
    IMMDevice* d = nullptr;
    HRESULT hr = enum_->GetDefaultAudioEndpoint(eRender, eConsole, &d);
    if (hr == kNotFound || (SUCCEEDED(hr) && !d)) {
        if (!noDeviceLogged_) {
            noDeviceLogged_ = true;
            ++st_.noDevice;
            log_("audio.no_device: no output device; silence sent, the first one that appears is used");
        }
        devName_.clear();
        devId_.clear();
        return false;
    }
    if (FAILED(hr)) {
        fail("default_endpoint", hr);
        return false;
    }
    dev_ = d;
    devId_.clear();
    LPWSTR id = nullptr;
    if (SUCCEEDED(dev_->GetId(&id)) && id) {
        devId_ = id;
        CoTaskMemFree(id);
    }
    devName_.clear();
    IPropertyStore* ps = nullptr;
    if (SUCCEEDED(dev_->OpenPropertyStore(STGM_READ, &ps)) && ps) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(ps->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR) devName_ = utf8(v.pwszVal);
        PropVariantClear(&v);
        ps->Release();
    }
    if (devName_.empty()) devName_ = "?";

    WAVEFORMATEX* mix = nullptr;
    hr = dev_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&capClient_));
    if (SUCCEEDED(hr)) hr = capClient_->GetMixFormat(&mix);
    if (FAILED(hr)) {
        if (mix) CoTaskMemFree(mix);
        fail("activate", hr);
        closeDevice();
        return false;
    }
    PcmFormat mixFmt;
    unsigned mixRate = 0;
    const bool mixKnown = describe(mix, mixFmt, mixRate);
    // First choice: Windows converts to 48 kHz stereo float.
    WAVEFORMATEX want{};
    want.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    want.nChannels = kChannels;
    want.nSamplesPerSec = kSampleRate;
    want.wBitsPerSample = 32;
    want.nBlockAlign = kChannels * 4;
    want.nAvgBytesPerSec = kSampleRate * want.nBlockAlign;
    hr = capClient_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                kBufferHns, 0, &want, nullptr);
    const bool converted = SUCCEEDED(hr);
    const bool mixUsable = mixKnown && mixRate == unsigned(kSampleRate) && convertible(mixFmt);
    const char* step = "initialize";
    if (converted) {
        fmt_ = PcmFormat{kChannels, 32, true, kChannels * 4};
    } else if (mixUsable) {
        step = "initialize_mix";
        // The mix format itself; channels reduced here. A client that
        // failed Initialize is not used again.
        release(capClient_);
        hr = dev_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&capClient_));
        if (SUCCEEDED(hr))
            hr = capClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, kBufferHns, 0, mix,
                                        nullptr);
        fmt_ = mixFmt;
    }
    const std::string mixText = mixKnown ? formatText(mixFmt, mixRate) : "unknown";
    if (mix) CoTaskMemFree(mix);
    if (FAILED(hr)) {
        fail(step, hr);
        if (!mixUsable)
            log_("audio.capture unsupported mix=" + mixText + " device=\"" + devName_ + "\"");
        closeDevice();
        return false;
    }
    hr = capClient_->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&cap_));
    const bool keep = SUCCEEDED(hr) && openKeepAlive();
    if (SUCCEEDED(hr)) hr = capClient_->Start();
    if (FAILED(hr)) {
        fail("start", hr);
        closeDevice();
        return false;
    }
    open_ = true;
    st_.keepAlive = keep;
    ++st_.opens;
    discontinuity_ = true;
    firstBlock_ = true;
    noDeviceLogged_ = false;
    lastFail_.clear();
    silence_.stop();
    gap_.reset(nowUs());
    fillLogged_ = false;
    nextDefaultCheckUs_ = now + kDefaultCheckUs;
    nextKeepTryUs_ = now + kKeepRetryUs;
    log_("audio.capture open device=\"" + devName_ + "\" mix=" + mixText + " capture=" +
         formatText(fmt_, unsigned(kSampleRate)) + " windows_convert=" + (converted ? "yes" : "no") +
         " keepalive=" + (keep ? "yes" : "no"));
    return true;
}

void LoopbackSource::reopen(const char* reason, uint64_t now) {
    const std::string from = devName_;
    ++st_.deviceChanges;
    closeDevice();
    tryOpen(now);
    log_(std::string("audio.device_changed reason=") + reason + " from=\"" + from + "\" to=\"" +
         (open_ ? devName_ : std::string("none")) + "\"");
}

void LoopbackSource::handOn(const Sink& sink, const int16_t* pcm, size_t frames, uint64_t captureUs) {
    sink(pcm, frames, captureUs, discontinuity_);
    discontinuity_ = false;
}

void LoopbackSource::handOnSilence(const Sink& sink, size_t frames, uint64_t firstUs) {
    zeros_.assign(frames * kChannels, 0);
    handOn(sink, zeros_.data(), frames, firstUs);
}

long LoopbackSource::readAll(const Sink& sink) {
    const uint64_t now = nowUs();
    // At most 64 buffers per pump (200 ms at 3 ms each): the thread comes
    // back for the rest.
    for (int i = 0; i < 64; ++i) {
        UINT32 next = 0;
        HRESULT hr = cap_->GetNextPacketSize(&next);
        if (FAILED(hr)) return hr;
        if (next == 0) return S_OK;
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 devPos = 0, qpc = 0;
        hr = cap_->GetBuffer(&data, &frames, &flags, &devPos, &qpc);
        if (hr == AUDCLNT_S_BUFFER_EMPTY) return S_OK;
        if (FAILED(hr)) return hr;
        const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
        buf_.resize(size_t(frames) * kChannels);
        const bool ok = frames == 0 || toStereoS16(silent ? nullptr : data, frames, fmt_, buf_.data());
        cap_->ReleaseBuffer(frames);
        if (!ok || frames == 0) continue;
        // --audio-probe-keepalive-fault: with its silent stream down, a
        // real card's loopback hands over nothing while nothing plays
        // (VB-CABLE on jenny-win01 still does). Silent buffers are read
        // and dropped, so the probe sees the gap filled and the join.
        if (keepFault_ &&
            (silent || std::all_of(buf_.data(), buf_.data() + size_t(frames) * kChannels,
                                   [](int16_t v) { return v == 0; }))) {
            ++st_.faultDropped;
            continue;
        }
        if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) && !firstBlock_) ++st_.glitches;
        firstBlock_ = false;
        ++st_.blocks;
        if (silent) ++st_.silentBlocks;
        st_.capturedFrames += frames;
        // GetBuffer's QPC position is in 100 ns units.
        const uint64_t us = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) || qpc == 0 ? nowUs() : qpc / 10;
        // After a gap fill the block joins the filled timeline (GapFill).
        const GapFill::Join j = gap_.captured(us, frames, now);
        if (j.restart) discontinuity_ = true;
        if (j.silence) {
            st_.fillFrames += j.silence;
            handOnSilence(sink, j.silence, j.silenceUs);
        }
        st_.joinDropped += j.skip;
        if (j.skip < frames)
            handOn(sink, buf_.data() + j.skip * kChannels, frames - j.skip, us + Chunker::framesToUs(j.skip));
    }
    return S_OK;
}

void LoopbackSource::pump(const Sink& sink) {
    if (!enum_) return;
    const uint64_t now = nowUs();
    const bool defChanged = notify_ && notify_->takeDefaultChanged();
    const bool stateChanged = notify_ && notify_->takeStateChanged();
    if (open_) {
        bool checkDefault = defChanged;
        if (now >= nextDefaultCheckUs_) {
            nextDefaultCheckUs_ = now + kDefaultCheckUs;
            checkDefault = true;
        }
        if (checkDefault && defaultId() != devId_) reopen("default", now);
        else if (stateChanged && !deviceActive()) reopen("state", now);
    } else if (defChanged || stateChanged) {
        nextTryUs_ = 0;  // a device may have appeared: look now
    }
    if (!open_ && now >= nextTryUs_) {
        const bool wasNone = noDeviceLogged_;
        if (tryOpen(now) && wasNone) {
            ++st_.deviceChanges;
            log_("audio.device_changed reason=appeared from=\"none\" to=\"" + devName_ + "\"");
        }
    }
    if (open_) {
        if (!keepClient_ && now >= nextKeepTryUs_) {
            nextKeepTryUs_ = now + kKeepRetryUs;
            if (openKeepAlive()) {
                st_.keepAlive = true;
                keepFailLogged_ = false;
                log_("audio.keepalive open device=\"" + devName_ + "\" (on a later try; lost=" +
                     std::to_string(st_.keepAliveLost) + " failures=" + std::to_string(st_.keepAliveFailures) + ")");
            }
        }
        const HRESULT kh = topUpKeepAlive();
        if (FAILED(kh)) loseKeepAlive(kh, now);
        const HRESULT hr = readAll(sink);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
            reopen("invalidated", nowUs());
        } else if (FAILED(hr)) {
            fail("read", hr);
            closeDevice();
            nextTryUs_ = 0;
        }
    }
    if (open_) {
        // Pepper's H4 review, item 1: open, but loopback handed over
        // nothing for a while (its device's mix stopped: the silent render
        // stream is down and nothing plays).
        uint64_t first = 0;
        bool restart = false;
        const size_t n = gap_.due(nowUs(), first, restart);
        if (gap_.spans() != st_.fillSpans) {
            st_.fillSpans = gap_.spans();
            if (!fillLogged_) {  // later ones: fill_spans in audio.levels
                fillLogged_ = true;
                log_("audio.gap_fill device=\"" + devName_ + "\" keepalive=" + (st_.keepAlive ? "yes" : "no") +
                     " (loopback handed over nothing: silence on this PC's clock until it does)");
            }
        }
        if (n) {
            if (restart) discontinuity_ = true;
            st_.fillFrames += n;
            handOnSilence(sink, n, first);
        }
    }
    if (!open_) {
        const uint64_t t = nowUs();
        if (!silence_.running()) {
            silence_.start(t);
            discontinuity_ = true;
        }
        uint64_t first = 0;
        const size_t n = silence_.due(t, first);
        if (n) {
            st_.silenceFrames += n;
            handOnSilence(sink, n, first);
        }
    }
}

void LoopbackSource::stop() {
    closeDevice();
    silence_.stop();
    discontinuity_ = true;
    noDeviceLogged_ = false;
    lastFail_.clear();
    nextTryUs_ = 0;
}

}  // namespace jlh::audio
