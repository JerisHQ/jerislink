#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "present_confirm.hpp"
#include "video_decoder_factory.hpp"

class HardwareVideoPipeline {
public:
    using Logger = std::function<void(const std::string&)>;

    // presentMode: "waitable" (default) uses the swap chain frame-latency
    // waitable object with max frame latency 2; "waitable1" uses latency 1
    // (the G2 behaviour); "nowait" skips the object. All use 3 buffers and
    // keep a busy frame pending instead of dropping it.
    // allowTearing (prototype, --fullscreen-proto tearing): create the swap
    // chain with DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING and present with
    // DXGI_PRESENT_ALLOW_TEARING, when DXGI says the system supports it.
    // tearingWindow (review of #120 r1, item 3): while it reads false (the
    // window is no longer the borderless window over its monitor) presents
    // leave out DXGI_PRESENT_ALLOW_TEARING. nullptr: no window gate.
    HardwareVideoPipeline(HWND hwnd, UINT32 width, UINT32 height, UINT32 fps,
                          JerisVideoCodec codec, Logger logger,
                          const std::string& presentMode = "waitable",
                          bool allowTearing = false,
                          const std::atomic<bool>* tearingWindow = nullptr);
    ~HardwareVideoPipeline();

    HardwareVideoPipeline(const HardwareVideoPipeline&) = delete;
    HardwareVideoPipeline& operator=(const HardwareVideoPipeline&) = delete;

    // streamGen: the stream generation the frame came in (jl::StreamFrame).
    void submit(uint64_t frameId, uint64_t streamGen, const std::vector<uint8_t>& annexB, bool discontinuity);
    void resetForNewStream();
    void finish();
    void abandon() noexcept;

    // Non-blocking. Present the pending newest frame if the swap chain can
    // take it now. Call on every receive-loop pass.
    void servicePresent();
    // Draw the newest frame again (WM_PAINT, resize). Non-blocking.
    void repaint();
    // True while a decoded frame is still waiting to be presented.
    bool presentPending() const;
    // Frame-latency waitable object to wait on, or nullptr when the next
    // servicePresent() does not need it. Do not close it.
    HANDLE presentWaitHandle() const;
    // The caller's wait on presentWaitHandle() succeeded (that consumed it).
    void onPresentWaitSignaled();

    uint64_t decodedFrames() const;
    uint64_t presented() const;
    uint64_t busyDrops() const;
    uint64_t busyRetries() const;
    uint64_t repaints() const;
    uint64_t latencyTimeouts() const;
    // Decoded frames replaced while the window was minimized / occluded.
    uint64_t hiddenDrops() const;
    // Present() calls that returned DXGI_STATUS_OCCLUDED.
    uint64_t occludedPresents() const;
    // H7b: the MR02 frame id of the newest frame DXGI frame statistics
    // say reached the screen (review r5 item 1: a successful Present() is
    // only queued, and a later present can replace it); 0: none yet. For
    // FRAME_SHOWN. Moves on in servicePresent() as the statistics catch up.
    // Review of #106 r13 (item 1): with the stream generation that frame
    // came in, carried with it through the decoder.
    jl::StreamFrame presentedFrame() const;
    // Review of #106 r6 (item 1): frames went to the visible window, while
    // it was the foreground window, for jl::ConfirmStall::kStallMs and the
    // frame statistics named none of them, so presentedFrame() cannot
    // move on (present_confirm.hpp).
    bool confirmStalled() const;
    // Hand test of #106 at b3e19f5: a Present() on this flip model swap
    // chain succeeded at least once, so GDI no longer shows on the window
    // (the CPU presenter cannot take it over; present_confirm.hpp).
    // Review of #106 r13 (item 2): set as Present returns, so also when a
    // check right after it threw (jl::FlipPresentMark).
    bool flipPresented() const;
    // The swap chain was made with DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING.
    bool tearingSwapChain() const;
    // For the log: "waited_ms=.. presents=.. confirmed=..".
    std::string confirmStallNote() const;
    // Times presenting stopped because the window was hidden.
    uint64_t hiddenPeriods() const;
    // Max frame latency in use (0 = no waitable object).
    UINT maxFrameLatency() const;
    // Present -> vblank samples (ms) since the last call. Same thread as
    // servicePresent().
    void takeDisplayLatencyMs(std::vector<float>& out);
    uint64_t nonDxgiDrops() const;
    uint64_t streamChanges() const;
    uint64_t inputBackpressure() const;
    double avgPresentMs() const;
    double maxPresentMs() const;
    UINT32 activeWidth() const;
    UINT32 activeHeight() const;
    const std::string& adapterName() const;
    const std::string& decoderName() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
