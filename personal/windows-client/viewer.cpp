#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <appmodel.h>
#include <dwmapi.h>
#include <iphlpapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include "control_channel.hpp"
#include "udp_plan.hpp"
#include "wait_status.hpp"
#include "read_only_session.hpp"
#include "auth_ui.hpp"
#include <cstdlib>
#include <utility>
#include "clipboard_channel.hpp"
#include "clipboard_win.hpp"
#include "file_session.hpp"
#include "hardware_video_pipeline.hpp"
#include "present_confirm.hpp"
#include "resource.h"
#include "version.h"
#include "viewer_options.hpp"
#include "video_receiver.hpp"
#include "abr.hpp"
#include "loop_wait.hpp"
#include "loop_accounting.hpp"
#include "viewer_log.hpp"
#include "mouse_buttons.hpp"
#include "video_worker.hpp"
#include "audio_player.hpp"
#include "av_sync.hpp"
#include "ui_theme.hpp"
#include "ui_overlay.hpp"
#include "file_panel.hpp"
#include "send_to_win.hpp"
#include "h264_nal_summary.hpp"
#include "cpu_frame.hpp"
#include "picture_fit.hpp"
#include "picture_scale.hpp"
#include "fullscreen_proto.hpp"
#include "keymap.hpp"
#include "key_holdback.hpp"
#include "udp_tag.hpp"
#include "video_datagram.hpp"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "wmcodecdspuuid.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "dwmapi.lib")

using Microsoft::WRL::ComPtr;

static std::string tempLogPath(const char* filename) {
    char buf[MAX_PATH + 2]{};
    DWORD n = GetTempPathA(static_cast<DWORD>(sizeof(buf)), buf);
    if (n == 0 || n >= sizeof(buf)) return filename;
    return std::string(buf) + filename;
}
static const std::string kLogPath = tempLogPath("jerislink-viewer.log");
static const std::string kHistoryLogPath = tempLogPath("jerislink-viewer-history.log");
// Both logs are written by one background thread through handles kept
// open for the run; each is capped at 10 MB (history keeps one .old).
static jl::ViewerLog gLog;
extern "C" const char* __asan_default_options() {
    return "log_path=shader-asan:abort_on_error=1";
}
class CpuPresenter;
// Set by the presenter (on the video thread after a CPU fallback), read by
// WM_PAINT on the main thread.
static std::atomic<CpuPresenter*> gCpuPresenter{nullptr};
static std::atomic<bool> gHardwarePresenterActive{false};
// WM_PAINT on the hardware path: the main loop re-presents the newest frame
// after pumpMessages() (never from inside the window procedure).
static bool gHardwareRepaintRequested = false;
static void paintCpuFrame(HWND hwnd);
static void logLine(const std::string& s);
static bool debugMode();

class MouseMoveUdpChannel {
public:
    MouseMoveUdpChannel(const std::string& localIp, const std::string& remoteIp, uint16_t port) {
        s_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s_ == INVALID_SOCKET) throw std::runtime_error("mouse UDP socket failed");

        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port = 0;
        if (inet_pton(AF_INET, localIp.c_str(), &local.sin_addr) != 1 ||
            bind(s_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
            closesocket(s_); s_ = INVALID_SOCKET;
            throw std::runtime_error("mouse UDP bind failed");
        }
        // H2: the port the host sees these datagrams come from; 0 if
        // unknown (the host then takes a click's position only).
        sockaddr_in bound{};
        int boundLen = sizeof(bound);
        if (getsockname(s_, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0) localPort_ = ntohs(bound.sin_port);

        remote_.sin_family = AF_INET;
        remote_.sin_port = htons(port);
        if (inet_pton(AF_INET, remoteIp.c_str(), &remote_.sin_addr) != 1) {
            closesocket(s_); s_ = INVALID_SOCKET;
            throw std::runtime_error("mouse UDP remote IP invalid");
        }

        u_long nonBlocking = 1;
        if (ioctlsocket(s_, FIONBIO, &nonBlocking) != 0) {
            closesocket(s_); s_ = INVALID_SOCKET;
            throw std::runtime_error("mouse UDP nonblocking failed");
        }
        // FD_READ event so the receive loop wakes for pongs and cursor
        // shapes as they arrive. If it cannot be set up the channel still
        // works: the loop polls it once per iteration as before.
        event_ = WSACreateEvent();
        if (event_ != WSA_INVALID_EVENT && WSAEventSelect(s_, event_, FD_READ) != 0) {
            WSACloseEvent(event_);
            event_ = WSA_INVALID_EVENT;
        }
    }

    ~MouseMoveUdpChannel() {
        if (s_ != INVALID_SOCKET) closesocket(s_);
        if (event_ != WSA_INVALID_EVENT) WSACloseEvent(event_);
    }

    // PR-C: every MRM1 datagram goes out through here, sealed with the
    // control session's K_s when the host has a password (udp_tag.hpp).
    // Sends come from the window, receive and video threads.
    int sendDatagram(const uint8_t* p, size_t n) {
        std::lock_guard<std::mutex> g(txM_);
        return tx_.send(p, n, [&](const uint8_t* b, int len) {
            return sendto(s_, reinterpret_cast<const char*>(b), len, 0,
                          reinterpret_cast<const sockaddr*>(&remote_), sizeof(remote_));
        });
    }

    // Signalled when an MRM1 datagram (pong, cursor shape) is waiting.
    HANDLE readEvent() const { return event_ == WSA_INVALID_EVENT ? nullptr : event_; }

    // r3 (item 2): a read-only view keeps the channel for video and audio
    // but sends no pointer moves.
    void setInputEnabled(bool on) { inputEnabled_ = on; }
    bool inputEnabled() const { return inputEnabled_; }
    // H2: MRM1 seq of the newest pointer datagram (UI thread), for the
    // POINTER_SYNC in front of a click (control_channel.hpp notePointer).
    uint32_t lastPointerSeq() const { return lastPointerSeq_; }
    // H2 (Pepper's review of 8f8a33b, item 5a): this socket's local port.
    // Its seq starts at 1, so the host needs the port to know which
    // session a POINTER_SYNC's seq belongs to.
    uint16_t localPort() const { return localPort_; }

    bool sendNormalized(uint16_t nx, uint16_t ny) {
        if (s_ == INVALID_SOCKET) return false;
        if (!inputEnabled_) { ++inputBlocked_; return false; }
        const uint32_t seq = ++sequence_;
        lastPointerSeq_ = seq;
        uint8_t p[14]{
            'M','R','M','1', 1, 0x24,
            uint8_t(seq >> 24), uint8_t(seq >> 16), uint8_t(seq >> 8), uint8_t(seq),
            uint8_t(nx >> 8), uint8_t(nx), uint8_t(ny >> 8), uint8_t(ny)
        };
        const int n = sendDatagram(p, sizeof(p));
        if (n == sizeof(p)) { ++sent_; return true; }
        ++dropped_;
        return false;
    }

    bool requestKeyframe() {
        if (s_ == INVALID_SOCKET) return false;
        const auto now = std::chrono::steady_clock::now();
        if (haveKeyframeRequestTime_ &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastKeyframeRequest_).count() < 100) {
            ++keyframeRequestsSuppressed_;
            return true;
        }
        lastKeyframeRequest_ = now;
        haveKeyframeRequestTime_ = true;

        const uint32_t seq = ++sequence_;
        uint8_t p[10]{
            'M','R','M','1', 1, 0x40,
            uint8_t(seq >> 24), uint8_t(seq >> 16), uint8_t(seq >> 8), uint8_t(seq)
        };
        const int n = sendDatagram(p, sizeof(p));
        if (n == sizeof(p)) { ++keyframeRequestsSent_; return true; }
        ++keyframeRequestDrops_;
        return false;
    }

    // MRM1 0x41: ask the host to send these packets of frame fid again.
    bool sendNack(uint64_t fid, const std::vector<jl::NackRange>& ranges) {
        if (s_ == INVALID_SOCKET || ranges.empty()) return false;
        const auto p = jl::encodeNack(++sequence_, fid, ranges);
        const int n = sendDatagram(p.data(), p.size());
        if (n == static_cast<int>(p.size())) { ++nackSent_; return true; }
        ++nackDrops_;
        return false;
    }

    // MRM1 0x43 ping carrying the viewer's send time; the host echoes it as
    // 0x44 and pollCursorShape() turns the echo into an RTT sample.
    bool sendPing() {
        if (s_ == INVALID_SOCKET) return false;
        const uint32_t seq = ++sequence_;
        const uint64_t t = nowUs();
        uint8_t p[18]{'M','R','M','1', 1, 0x43,
                      uint8_t(seq >> 24), uint8_t(seq >> 16), uint8_t(seq >> 8), uint8_t(seq)};
        for (int i = 0; i < 8; ++i) p[10 + i] = uint8_t(t >> (56 - 8 * i));
        const int n = sendDatagram(p, sizeof(p));
        if (n == sizeof(p)) { ++pingSent_; return true; }
        return false;
    }

    // MRM1 0x45 audio request: flags 0x01 = send audio to this viewer's IP at
    // `port` (the player's own socket); 0 = stop now. 0x02 = this viewer
    // decodes Opus (MRA1 v2); an A1 host ignores it and sends PCM (v1). Sent from this socket
    // on purpose: the host keys the MRM1 session on its source port.
    bool sendAudioRequest(bool enable, uint16_t port) {
        if (s_ == INVALID_SOCKET) return false;
        const uint32_t seq = ++sequence_;
        uint8_t p[13]{'M','R','M','1', 1, 0x45,
                      uint8_t(seq >> 24), uint8_t(seq >> 16), uint8_t(seq >> 8), uint8_t(seq),
                      uint8_t(enable ? (jl::audio::kRequestEnable | jl::audio::kRequestOpus) : 0x00),
                      uint8_t(port >> 8), uint8_t(port)};
        const int n = sendDatagram(p, sizeof(p));
        if (n == sizeof(p)) { ++audioRequestsSent_; return true; }
        ++audioRequestDrops_;
        return false;
    }
    uint64_t audioRequestsSent() const { return audioRequestsSent_; }
    uint64_t audioRequestDrops() const { return audioRequestDrops_; }

    // MRM1 0x42 receiver report (ABR), only when the host set ACK flag 0x40.
    bool sendReceiverReport(const jl::ReceiverReport& r) {
        if (s_ == INVALID_SOCKET) return false;
        const auto p = jl::encodeReceiverReport(++sequence_, r);
        const int n = sendDatagram(p.data(), p.size());
        if (n == static_cast<int>(p.size())) { ++reportSent_; return true; }
        ++reportDrops_;
        return false;
    }
    uint64_t reportSent() const { return reportSent_; }
    uint64_t reportDrops() const { return reportDrops_; }

    // Smoothed RTT from 0x44 echoes (EWMA 1/8), 0 until the first echo.
    double rttMs() const { return rtt_.smoothedMs(); }
    double rttMaxMs() const { return rtt_.maxMs(); }
    double rttLastMs() const { return rtt_.lastMs(); }
    // rtt_ms for the 0x42 report: 0 = unknown (no echo yet, or none for
    // 2.5 s), else at least 1 (jl::PingRtt).
    uint16_t rttReportMs() const { return rtt_.reportMs(nowUs()); }
    uint64_t pingSent() const { return pingSent_; }
    uint64_t pongRx() const { return rtt_.echoes(); }
    uint64_t nackSent() const { return nackSent_; }
    uint64_t nackDrops() const { return nackDrops_; }

    bool pollCursorShape(uint8_t& shape) {
        if (s_ == INVALID_SOCKET) return false;
        // Reset before draining: a datagram that arrives after the last
        // read sets the event again.
        if (event_ != WSA_INVALID_EVENT) WSAResetEvent(event_);
        bool updated = false;
        for (;;) {
            uint8_t p[64]{};
            sockaddr_in peer{};
            int plen = sizeof(peer);
            int n = recvfrom(s_, reinterpret_cast<char*>(p), sizeof(p), 0,
                                   reinterpret_cast<sockaddr*>(&peer), &plen);
            if (n == SOCKET_ERROR) {
                const int e = WSAGetLastError();
                if (e == WSAEWOULDBLOCK) break;
                ++cursorRxBad_;
                break;
            }
            if (peer.sin_addr.s_addr == remote_.sin_addr.s_addr && peer.sin_port == remote_.sin_port) {
                // PR-C: tag first; a datagram that fails it is never parsed.
                const auto v = rx_.open(p, n);
                if (v != jl::udptag::Verdict::Ok) {
                    ++udpTagDrops_;
                    dropLog_.note("mrm1", v, [](const std::string& m) { logLine(m); });
                    continue;
                }
            }
            if (peer.sin_addr.s_addr == remote_.sin_addr.s_addr &&
                peer.sin_port == remote_.sin_port &&
                n == 18 && std::memcmp(p, "MRM1", 4) == 0 && p[4] == 1 && p[5] == 0x44) {
                uint64_t sentUs = 0;
                for (int i = 0; i < 8; ++i) sentUs = (sentUs << 8) | p[10 + i];
                const uint64_t now = nowUs();
                if (sentUs <= now && now - sentUs < 10'000'000)
                    rtt_.onEcho(now, double(now - sentUs) / 1000.0);
                continue;
            }
            if (peer.sin_addr.s_addr != remote_.sin_addr.s_addr ||
                peer.sin_port != remote_.sin_port ||
                n != 11 ||
                std::memcmp(p, "MRM1", 4) != 0 || p[4] != 1 || p[5] != 0x31) {
                ++cursorRxBad_;
                continue;
            }
            const uint32_t seq = (uint32_t(p[6]) << 24) |
                                 (uint32_t(p[7]) << 16) |
                                 (uint32_t(p[8]) << 8) |
                                 uint32_t(p[9]);
            if (haveCursorSequence_ && static_cast<int32_t>(seq - cursorSequence_) <= 0) {
                ++cursorRxStale_;
                continue;
            }
            haveCursorSequence_ = true;
            cursorSequence_ = seq;
            shape = p[10];
            ++cursorRx_;
            updated = true;
        }
        return updated;
    }

    uint64_t sent() const { return sent_; }
    uint64_t dropped() const { return dropped_; }
    uint64_t keyframeRequestsSent() const { return keyframeRequestsSent_; }
    uint64_t keyframeRequestsSuppressed() const { return keyframeRequestsSuppressed_; }
    uint64_t keyframeRequestDrops() const { return keyframeRequestDrops_; }
    uint64_t cursorRx() const { return cursorRx_; }
    uint64_t cursorRxBad() const { return cursorRxBad_; }
    uint64_t cursorRxStale() const { return cursorRxStale_; }
    uint64_t udpTagDrops() const { return udpTagDrops_; }
    uint64_t inputBlocked() const { return inputBlocked_; }

private:
    std::mutex txM_;
    jl::udptag::View tx_;  // under txM_
    jl::udptag::View rx_;  // receive loop thread only
    jl::udptag::DropLog dropLog_;
    uint64_t udpTagDrops_ = 0;
    bool inputEnabled_ = true;  // UI thread only
    uint64_t inputBlocked_ = 0;
    SOCKET s_ = INVALID_SOCKET;
    WSAEVENT event_ = WSA_INVALID_EVENT;
    sockaddr_in remote_{};
    uint32_t sequence_ = 0;
    uint32_t lastPointerSeq_ = 0;  // UI thread only
    uint16_t localPort_ = 0;
    uint64_t sent_ = 0;
    uint64_t dropped_ = 0;
    std::chrono::steady_clock::time_point lastKeyframeRequest_{};
    bool haveKeyframeRequestTime_ = false;
    uint64_t keyframeRequestsSent_ = 0;
    uint64_t keyframeRequestsSuppressed_ = 0;
    uint64_t keyframeRequestDrops_ = 0;
    bool haveCursorSequence_ = false;
    uint32_t cursorSequence_ = 0;
    uint64_t cursorRx_ = 0;
    uint64_t cursorRxBad_ = 0;
    uint64_t cursorRxStale_ = 0;
    static uint64_t nowUs() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    uint64_t nackSent_ = 0;
    uint64_t audioRequestsSent_ = 0;
    uint64_t audioRequestDrops_ = 0;
    uint64_t nackDrops_ = 0;
    uint64_t reportSent_ = 0;
    uint64_t reportDrops_ = 0;
    uint64_t pingSent_ = 0;
    jl::PingRtt rtt_;
};

static std::atomic<bool> gWindowClosed{false};  // read by the video thread too
static ControlChannel* gControl = nullptr;
static MouseMoveUdpChannel* gMouseMoveUdp = nullptr;
static double gScrollScale = 1.0 / 3.0;
static bool gViewerFocused = false;
static bool gHaveMouse = false;
static POINT gLastMouse{};
static UINT32 gRemoteWidth = 1760;
static UINT32 gRemoteHeight = 990;
static HWND gViewerHwnd = nullptr;
static HHOOK gKeyboardHook = nullptr;
// Low-level hook state (Win, Win+C, Win+Space, Caps Lock); keymap.hpp.
static jl::keymap::HookFilter gHookFilter;
static bool gLoggedFirstInput = false;
static constexpr UINT WM_MR_WIN_C = WM_APP + 41;
static constexpr UINT WM_MR_WIN_DOWN = WM_APP + 42;
static constexpr UINT WM_MR_WIN_UP = WM_APP + 43;
static constexpr UINT WM_MR_WIN_SPACE = WM_APP + 44;
static constexpr UINT WM_MR_CAPS_LOCK = WM_APP + 45;
static constexpr UINT WM_MR_FILE_UPLOAD_DONE = WM_APP + 46;  // posted by the FileSession thread
static constexpr UINT WM_MR_FILE_PULL_NOTICE = WM_APP + 47;  // F3 r2, wParam = FileSession::PullNotice
static constexpr UINT WM_MR_SEND_TO = WM_APP + 48;           // F5a, lParam = new std::shared_ptr<SendToRequest>
// Not WM_APP + 49: that is kMsgThemeDpiChanged (WM_APP + 0x31) on the dialogs.
static constexpr UINT WM_MR_AUTH_PREFLIGHT = WM_APP + 0x60;  // launch screen, wParam = jl::auth::Outcome
// Remapped-shortcut state: the key owned until its physical key-up and the
// remote modifier released for it; keymap.hpp.
static jl::keymap::Translator gKeys;
// H2 (design D10): the host of this session sent HOST_INFO platform 2. Keys
// then go through as the Windows keys they are (keymap.hpp pass-through) and
// the words say Windows PC. Reset at each session start: no HOST_INFO is a
// Mac.
static bool gHostWindows = false;
static const wchar_t* hostNoun() { return gHostWindows ? L"Windows PC" : L"Mac"; }
// H2 (Pepper's H2 review, item 4): a VIDEO_CONFIG ACK was read this session,
// so gHostWindows is what the host is, not the default. Until then keys are
// held back (holdBack*): a shortcut would go out in the wrong layout. A
// chord held back stays held back after the ACK until its keys are up
// (key_holdback.hpp; Pepper's review of 8f8a33b, item 4a).
static bool gHostPlatformKnown = false;
static jl::holdback::KeyHoldBack gHoldBack;
// The only place the hook's state is reset: the held-back Windows key goes
// with it (key_holdback.hpp, resetHook; Pepper's review of f97ad11, item 2).
static void resetKeyboardHookState() { jl::holdback::resetHook(gHookFilter, gHoldBack); }
static uint8_t gLeftClickCount = 1;
// Buttons sent down to the host and not yet up: every down gets one up.
static RemoteButtons gRemoteButtons;
static uint8_t gRemoteCursorShape = 0;
static HCURSOR gRemoteCursor = nullptr;

struct ConnectionInfoState {
    std::string configuredCodec = "h264";
    uint16_t configuredBitrateMbps = 25;
    std::string effectiveCodec = "h264";
    uint16_t effectiveBitrateMbps = 25;
    UINT32 remoteWidth = 0;
    UINT32 remoteHeight = 0;
    UINT32 fps = 0;
    double rttMs = 0.0;
    bool controlConnected = false;
    std::string backend = "pending";
    std::string decoder = "pending";
    std::string adapter;
    // Addresses in use (read-only here; no longer in Settings).
    std::string hostIp;      // the Mac, from the launch screen or --host
    std::string bindIp;      // this PC, chosen automatically (or --bind-ip)
    std::string bindReason;  // cli | auto-tailnet | auto-tailcat | fallback | none
};

static ConnectionInfoState gConnectionInfo;

// Changes found by the video thread (decoded size, CPU fallback). The main
// thread applies them to gRemoteWidth/Height (input mapping) and
// gConnectionInfo, which only the main thread reads.
struct VideoInfoMailbox {
    std::mutex mu;
    bool sizeChanged = false;
    UINT32 width = 0, height = 0;
    bool backendChanged = false;
    std::string backend, decoder, adapter;
    // Review of #106 r6 (item 1): the video thread moved to the CPU path,
    // which waits for a keyframe; the main thread asks the host for one.
    bool keyframeWanted = false;
};
static VideoInfoMailbox gVideoInfo;

// How long input messages waited in our queue while the main loop was busy
// (jl::splitInputWait: the message's age, GetTickCount - MSG::time, capped
// by the time since the loop was last responsive). A stall of the main
// loop shows up here. Main thread only.
static std::vector<float> gInputQueueWindowMs;
static std::vector<float> gInputQueueSessionMs;
// The rest of the age: the event was already that old when it reached our
// queue (delivery outside the loop, or a stale timestamp).
static double gInputDeliveryWindowMaxMs = 0.0;
static double gInputDeliverySessionMaxMs = 0.0;
static uint64_t gInputDeliveryLateEvents = 0;  // delivery part > 16 ms
// steady ms when the loop last could take a message at once: the pump
// drained the queue, or the loop wait (QS_ALLINPUT) returned.
static double gLoopResponsiveMs = 0.0;
// Any input older than this is logged (input.slow), one line per second.
static constexpr double kInputSlowMs = 16.0;
static double gInputSlowLastLogMs = -1e9;
static uint64_t gInputSlowSuppressed = 0;
static uint64_t gInputSlowEvents = 0;
// Windows modal loops (caption buttons, move/size, menus, our dialogs).
// Their time is not the loop's own stall; reported as loop_modal_*.
static jl::ModalClock gModal;
static UINT gModalMsg = 0;  // message that opened the current modal stretch
// Pump detail of the current loop iteration (keyboard hook, window
// procedure, peek and dispatch time), logged in loop.slow_iter. Main thread.
static jl::PumpDetail gIterPump;
static int gWndProcDepth = 0;
// Input that was queued before the main loop started (it waited behind
// GPU / decoder setup on this thread). Kept out of the numbers above so
// they describe the running loop; reported once as input.startup_queued.
static std::vector<float> gInputQueueStartupMs;
static DWORD gLoopStartTick = 0;
static bool gLoopStarted = false;

// Main thread: one PeekMessage / DispatchMessage call that took this long
// is logged (loop.slow) with the message, so a long loop iteration can be
// tied to the call. Rate-limited to one line per second below 200 ms.
static constexpr double kLoopSlowCallMs = 50.0;
static double gLoopSlowLastLogMs = -1e9;
static uint64_t gLoopSlowSuppressed = 0;
static UINT gLastSizeType = 0xFFFFFFFFu;

static double steadyMsNow() {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

static bool loopSlowShouldLog(double ms) {
    if (ms < kLoopSlowCallMs) return false;
    const double now = steadyMsNow();
    if (ms < 200.0 && now - gLoopSlowLastLogMs < 1000.0) {
        ++gLoopSlowSuppressed;
        return false;
    }
    gLoopSlowLastLogMs = now;
    return true;
}

// Messages whose default handling can run a Windows modal loop (caption
// button tracking, move/size, system and window menus) or that open our own
// modal dialogs. WM_ENTERSIZEMOVE / WM_ENTERMENULOOP arrive inside these.
static bool mayRunModalLoop(UINT msg) {
    switch (msg) {
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONDBLCLK:
    case WM_NCRBUTTONDOWN:
    case WM_NCRBUTTONUP:
    case WM_CONTEXTMENU:
    case WM_SYSCOMMAND:
    case WM_COMMAND:
    case WM_ENTERSIZEMOVE:
    case WM_ENTERMENULOOP:
        return true;
    default:
        return false;
    }
}

// Times one window-procedure call as modal (outermost scope only). While
// Windows runs the modal loop it dispatches our messages itself, so the
// loop counts as responsive again when the stretch ends.
struct ModalScope {
    const bool on;
    explicit ModalScope(UINT msg) : on(mayRunModalLoop(msg)) {
        if (!on) return;
        if (!gModal.active()) gModalMsg = msg;
        gModal.enter(steadyMsNow());
    }
    ~ModalScope() {
        if (!on) return;
        const double now = steadyMsNow();
        const double ms = gModal.exit(now);
        if (gModal.active()) return;
        gLoopResponsiveMs = now;
        if (ms >= kLoopSlowCallMs) {
            char buf[112];
            std::snprintf(buf, sizeof(buf), "loop.modal msg=0x%04x ms=%.1f focused=%d iconic=%d",
                          gModalMsg, ms, gViewerFocused ? 1 : 0,
                          gViewerHwnd && IsIconic(gViewerHwnd) ? 1 : 0);
            logLine(buf);
        }
    }
    ModalScope(const ModalScope&) = delete;
    ModalScope& operator=(const ModalScope&) = delete;
};

static HCURSOR cursorForRemoteShape(uint8_t shape) {
    LPCWSTR id = IDC_ARROW;
    switch (shape) {
    case 1:  id = IDC_IBEAM; break;
    case 2:  id = IDC_HAND; break;
    case 3:  id = IDC_SIZEWE; break;
    case 4:  id = IDC_SIZENS; break;
    case 5:  id = IDC_SIZENWSE; break;
    case 6:  id = IDC_SIZENESW; break;
    case 7:  id = IDC_CROSS; break;
    case 8:  id = IDC_HAND; break;
    case 9:  id = IDC_HAND; break;
    case 10: id = IDC_NO; break;
    case 11: id = IDC_IBEAM; break;
    case 12: id = IDC_WAIT; break;         // H2, Windows host: busy
    case 13: id = IDC_APPSTARTING; break;  // H2: working in background
    case 14: id = IDC_SIZEALL; break;      // H2: move
    default: id = IDC_ARROW; break;
    }
    return LoadCursorW(nullptr, id);
}

static void applyRemoteCursorShape(HWND hwnd, uint8_t shape) {
    if (shape == gRemoteCursorShape && gRemoteCursor) return;
    gRemoteCursorShape = shape;
    gRemoteCursor = cursorForRemoteShape(shape);
    if (hwnd && gRemoteCursor) SetCursor(gRemoteCursor);
}

// Dark caption, border and rounded corners; shared with the settings and
// volume dialogs (ui_theme.hpp).
static void applyModernWindowChrome(HWND hwnd) {
    jl::ui::applyWindowChrome(hwnd);
}

static bool physicalKeyDown(int vk) {
    return (GetKeyState(vk) & 0x8000) != 0;
}

// F2 file upload state (UI thread). The UI itself is further down, after the overlay.
static FileSession* gFileSession = nullptr;  // set while a session runs
static FileSession* gFilePullSession = nullptr;  // F3 Mac->Windows paste, same lifetime
static jl::fileup::PasteGate gPasteGate;
static ClipboardChannel* gClipboard = nullptr;  // text sync, same lifetime as gFileSession
static HWND gFileConfirm = nullptr;
static bool fileConfirmVisible() { return gFileConfirm && IsWindowVisible(gFileConfirm); }
static HWND gFilePanel = nullptr;  // F4 Files panel
static bool filePanelVisible() { return gFilePanel && IsWindowVisible(gFilePanel); }
static bool pasteEligible();
static bool pasteBusy();
static bool pasteTextWhileHeld();
static void pasteRefusedBusy();
static void pasteRefusedFinder();
static void startPasteUpload();

static bool viewerHasInteractiveFocus(HWND hwnd) {
    if (!hwnd) return false;
    // The disconnect confirm and the Files panel own keys and mouse while open.
    if (fileConfirmVisible() || filePanelVisible()) return false;
    return gViewerFocused || GetFocus() == hwnd || GetForegroundWindow() == hwnd;
}

static void logFirstInput(const char* kind) {
    if (gLoggedFirstInput) return;
    gLoggedFirstInput = true;
    logLine(std::string("input.first=") + kind);
}

// keymap.hpp uses its own VK constants so it builds without <windows.h>.
static_assert(jl::keymap::vk::Back == VK_BACK && jl::keymap::vk::Tab == VK_TAB &&
              jl::keymap::vk::Return == VK_RETURN && jl::keymap::vk::Shift == VK_SHIFT &&
              jl::keymap::vk::Control == VK_CONTROL && jl::keymap::vk::Menu == VK_MENU &&
              jl::keymap::vk::Capital == VK_CAPITAL && jl::keymap::vk::Escape == VK_ESCAPE &&
              jl::keymap::vk::Space == VK_SPACE && jl::keymap::vk::Prior == VK_PRIOR &&
              jl::keymap::vk::Next == VK_NEXT && jl::keymap::vk::End == VK_END &&
              jl::keymap::vk::Home == VK_HOME && jl::keymap::vk::Left == VK_LEFT &&
              jl::keymap::vk::Up == VK_UP && jl::keymap::vk::Right == VK_RIGHT &&
              jl::keymap::vk::Down == VK_DOWN && jl::keymap::vk::Insert == VK_INSERT &&
              jl::keymap::vk::Delete == VK_DELETE && jl::keymap::vk::LWin == VK_LWIN &&
              jl::keymap::vk::RWin == VK_RWIN, "keymap.hpp VK constants");
static_assert(jl::keymap::vk::Numpad0 == VK_NUMPAD0 && jl::keymap::vk::Numpad9 == VK_NUMPAD9 &&
              jl::keymap::vk::Multiply == VK_MULTIPLY && jl::keymap::vk::Add == VK_ADD &&
              jl::keymap::vk::Subtract == VK_SUBTRACT && jl::keymap::vk::Decimal == VK_DECIMAL &&
              jl::keymap::vk::Divide == VK_DIVIDE && jl::keymap::vk::F1 == VK_F1 &&
              jl::keymap::vk::F12 == VK_F12 && jl::keymap::vk::LShift == VK_LSHIFT &&
              jl::keymap::vk::RShift == VK_RSHIFT && jl::keymap::vk::LControl == VK_LCONTROL &&
              jl::keymap::vk::RControl == VK_RCONTROL && jl::keymap::vk::LMenu == VK_LMENU &&
              jl::keymap::vk::RMenu == VK_RMENU, "keymap.hpp VK constants");
static_assert(jl::keymap::vk::Oem1 == VK_OEM_1 && jl::keymap::vk::OemPlus == VK_OEM_PLUS &&
              jl::keymap::vk::OemComma == VK_OEM_COMMA && jl::keymap::vk::OemMinus == VK_OEM_MINUS &&
              jl::keymap::vk::OemPeriod == VK_OEM_PERIOD && jl::keymap::vk::Oem2 == VK_OEM_2 &&
              jl::keymap::vk::Oem3 == VK_OEM_3 && jl::keymap::vk::Oem4 == VK_OEM_4 &&
              jl::keymap::vk::Oem5 == VK_OEM_5 && jl::keymap::vk::Oem6 == VK_OEM_6 &&
              jl::keymap::vk::Oem7 == VK_OEM_7, "keymap.hpp VK constants");

static jl::keymap::Held heldModifiers() {
    return {physicalKeyDown(VK_CONTROL), physicalKeyDown(VK_MENU),
            physicalKeyDown(VK_LWIN) || physicalKeyDown(VK_RWIN), physicalKeyDown(VK_SHIFT)};
}

// Sends a keymap result to the host. The shortcut name is logged only with
// JERISLINK_DEBUG=1; ordinary keys are never logged.
// A Cmd+V with copied Windows files is held here while they upload (F2); on
// a Windows host, a Ctrl+V (H5).
static void sendKeyOutput(const jl::keymap::Output& out) {
    if (!gControl) return;
    const auto f = gPasteGate.filter(out.events, steadyMsNow(), pasteEligible, pasteBusy, pasteTextWhileHeld);
    for (const auto& e : f.events) gControl->sendKey(e.down, e.semantic);
    if (f.startUpload) startPasteUpload();
    if (f.refusedBusy) pasteRefusedBusy();
    if (!out.debugTag.empty() && debugMode()) logLine(out.debugTag);
}

static LRESULT viewerKeyboardHookImpl(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && gViewerHwnd && viewerHasInteractiveFocus(gViewerHwnd)) {
        const auto* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (k) {
            const bool keyDown = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
            const bool keyUp = wParam == WM_KEYUP || wParam == WM_SYSKEYUP;
            using Post = jl::keymap::HookFilter::Post;
            const auto d = gHookFilter.onKey(k->vkCode, keyDown, keyUp);
            UINT msg = 0;
            switch (d.post) {
            case Post::CapsLock: msg = WM_MR_CAPS_LOCK; break;
            case Post::WinDown: msg = WM_MR_WIN_DOWN; break;
            case Post::WinUp: msg = WM_MR_WIN_UP; break;
            case Post::WinC: msg = WM_MR_WIN_C; break;
            case Post::WinSpace: msg = WM_MR_WIN_SPACE; break;
            case Post::None: break;
            }
            if (msg) PostMessageW(gViewerHwnd, msg, 0, 0);
            if (d.swallow) return 1;
        }
    }
    return CallNextHookEx(gKeyboardHook, code, wParam, lParam);
}

// Times every hook call (including CallNextHookEx) for loop.slow_iter. The
// hook runs on the main thread inside PeekMessage, so it lands in peek_ms.
static LRESULT CALLBACK ViewerKeyboardHook(int code, WPARAM wParam, LPARAM lParam) {
    const double t0 = steadyMsNow();
    const LRESULT r = viewerKeyboardHookImpl(code, wParam, lParam);
    gIterPump.noteHook(steadyMsNow() - t0);
    return r;
}

// Sends the pointer at picture position (qx, qy), 0x24 units, and notes it
// on the control channel.
static bool sendPicturePointer(uint16_t qx, uint16_t qy) {
    // r3: a read-only view has the MRM1 channel but sends no pointer moves.
    const bool udpInput = gMouseMoveUdp && gMouseMoveUdp->inputEnabled();
    if (!gControl && !udpInput) return false;
    // A click that waits for a control reconnect is queued with this. H2:
    // with the seq of its datagram, for the POINTER_SYNC of a Windows host.
    // H2 r9 (Pepper's review of 0d74abe, item 2): a Windows host takes these
    // moves only from the UDP socket its input owner named, so the channel
    // names it once per control connection (notePointerUdp).
    if (udpInput) {
        const bool ok = gMouseMoveUdp->sendNormalized(qx, qy);
        if (gControl) gControl->notePointerUdp(qx, qy, gMouseMoveUdp->lastPointerSeq(), gMouseMoveUdp->localPort());
        return ok;
    }
    gControl->notePointer(qx, qy);
    return gControl->sendMouseMoveNormalized(qx, qy);
}

static bool sendAbsolutePointer(HWND hwnd, POINT p) {
    const bool udpInput = gMouseMoveUdp && gMouseMoveUdp->inputEnabled();
    if ((!gControl && !udpInput) || gRemoteWidth == 0 || gRemoteHeight == 0) return false;
    RECT client{};
    GetClientRect(hwnd, &client);
    // The rectangle the picture is drawn in (CpuPresenter::paintToDc uses the
    // same jl::fitPicture), with the size the video thread last reported: a
    // host that turns its display mid-session sends a new size, and the
    // pointer follows it (review of #100).
    uint16_t qx = 0, qy = 0;
    if (!jl::pointerToPicture(client.right - client.left, client.bottom - client.top, gRemoteWidth, gRemoteHeight,
                              p.x, p.y, qx, qy))
        return false;
    return sendPicturePointer(qx, qy);
}

// What a new button down or a wheel notch at window point p does
// (jl::pointerGate, #115 review r2), through the same rectangle and picture
// size as sendAbsolutePointer. (qx, qy): the picture position there.
static jl::PointerGate pointerGateAt(HWND hwnd, POINT p, uint16_t& qx, uint16_t& qy) {
    if (!gControl) return jl::PointerGate::Drop;
    RECT client{};
    GetClientRect(hwnd, &client);
    return jl::pointerGate(client.right - client.left, client.bottom - client.top, gRemoteWidth, gRemoteHeight, p.x,
                           p.y, gControl->lastPointer(), qx, qy);
}

// A new button down or wheel notch with no picture under it (a black bar,
// or the picture size not known yet) is not sent: the host would press or
// scroll at the last position on the picture. Logged the first time and
// then every 100th.
static uint64_t gPointerDrops = 0;
static void logPointerDrop(const char* what, POINT p) {
    if (++gPointerDrops % 100 != 1) return;
    logLine(std::string("input.pointer_drop what=") + what + " x=" + std::to_string(p.x) + " y=" +
            std::to_string(p.y) + " picture=" + std::to_string(gRemoteWidth) + "x" + std::to_string(gRemoteHeight) +
            " count=" + std::to_string(gPointerDrops));
}

// Focus left the viewer: keys and clicks still waiting for a control
// reconnect are stale and must not reach the Mac later. r6: a key or button
// whose down already reached the Mac is released by the channel (now, or
// first after the reconnect), so nothing stays held there.
static void discardQueuedInput(const char* reason) {
    if (!gControl) return;
    const auto before = gControl->reconnectStats();
    const size_t n = gControl->discardQueuedInput();
    const auto after = gControl->reconnectStats();
    const uint64_t releasedNow = after.released - before.released;
    if (n || releasedNow)
        logLine(std::string("input.queue_discarded reason=") + reason + " events=" + std::to_string(n) +
                " released=" + std::to_string(releasedNow));
}

static void releaseRemoteModifiers() {
    gPasteGate.modifiersReleased();
    if (!gControl) return;
    for (const auto& e : jl::keymap::releaseAllModifiers()) gControl->sendKey(e.down, e.semantic);
}

static HWND gOverlayTip = nullptr;  // Win32 tooltip on the Force Quit button
// H2: what the host said it is (MRC1 0x06 HOST_INFO), read with the
// VIDEO_CONFIG ACK at start-up or on a renegotiation (a read-only view's, or
// an interactive view's whose start-up exchange failed). Windows: the keymap goes
// to pass-through (the saved preset stays and still applies to Mac hosts).
// A switch mid-session releases remote modifiers first. Logs the platform,
// capabilities and version only.
static void applyHostInfo(const jl::hostinfo::Info& info, const char* via) {
    const bool win = info.windows();
    const bool changed = win != gHostWindows;
    if (changed && via != std::string("startup")) releaseRemoteModifiers();
    gHostWindows = win;
    gHostPlatformKnown = true;
    if (changed) gKeys.setPassthrough(win);
    // H5: files paste on a Windows host with Ctrl+V (keys go through as
    // they are), on a Mac with Cmd+V. A paste held while the host turned out
    // to be the other kind is never sent: the chip says Ready.
    gPasteGate.setPasteModifier(win ? jl::keymap::kCtrl : jl::keymap::kWin);
    // H2 (Pepper's H2 review, item 5): clicks carry their position. The
    // control channel set this from the same ACK, before any queued click
    // went out (Pepper's review of 8f8a33b, item 5b).
    const bool sync = gControl && gControl->pointerSync();
    char caps[16];
    std::snprintf(caps, sizeof(caps), "0x%02x", unsigned(info.caps));
    logLine(std::string("host.info via=") + via +
            " platform=" + (win ? "windows" : info.platform == jl::hostinfo::kPlatformMac ? "macos" : "unknown") +
            " format=" + std::to_string(info.format) + " caps=" + caps +
            " monitors=" + std::to_string(info.monitors) + " version=" + info.version +
            " keymap=" + (gKeys.passthrough() ? "passthrough" : jl::keymap::presetName(gKeys.preset())) +
            " paste_key=" + (gPasteGate.pasteModifier() == jl::keymap::kCtrl ? "ctrl_v" : "cmd_v") +
            " pointer_sync=" + (sync ? "on" : "off") +
            " liveness=" + (gControl && gControl->liveness() ? "on" : "off"));
    if (changed && gOverlayTip) {
        TTTOOLINFOW ti{};
        ti.cbSize = sizeof(ti);
        ti.hwnd = GetParent(gOverlayTip);
        ti.uId = 1;
        ti.lpszText = const_cast<wchar_t*>(jl::overlay::tooltipFor(jl::overlay::Item::ForceQuit, gHostWindows));
        SendMessageW(gOverlayTip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
    }
}

// H2 (Pepper's H2 review, item 4): an ACK (start-up or a renegotiation
// on a new control session) says what the host is: its HOST_INFO, or none
// for a Mac. Keys go out from here on.
static void noteHostPlatform(const std::optional<jl::hostinfo::Info>& info, const char* via) {
    const bool first = !gHostPlatformKnown;
    if (info) {
        applyHostInfo(*info, via);
    } else if (first) {
        gHostPlatformKnown = true;
        logLine(std::string("host.platform via=") + via + " platform=macos reason=no_host_info");
    }
    if (first && gHoldBack.heldBack())
        logLine("input.keys_released_hold held_back=" + std::to_string(gHoldBack.heldBack()) + " via=" + via);
}

// Is this key down now, whatever window got its messages (a held-back key
// whose up went elsewhere does not keep a chord open).
static bool keyDownNow(uint32_t vk) {
    return (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0;
}

// H2 (Pepper's H2 review, item 4): no ACK yet (the start-up exchange
// failed), so the keymap is not known to be the right one: the key is not
// sent (its up neither) and the session is asked for, which renegotiates.
// Item 4a of the review of 8f8a33b: nor is anything pressed while a chord
// held back is still down. Logs the first of each reason in a session.
static bool heldBack(jl::holdback::Reason r, const char* what) {
    using jl::holdback::Reason;
    if (r == Reason::None) return false;
    static bool loggedUnknown = false, loggedChord = false;
    if (gHoldBack.heldBack() <= 1) loggedUnknown = loggedChord = false;  // a new session
    bool& logged = r == Reason::PlatformUnknown ? loggedUnknown : loggedChord;
    if (!logged) {
        logged = true;
        logLine(std::string("input.key_held_back reason=") +
                (r == Reason::PlatformUnknown ? "platform_unknown" : "chord_open") + " first=" + what);
    }
    if (r == Reason::PlatformUnknown) gControl->keepSession();
    return true;
}
static bool holdBackKey(uint32_t vk, bool repeat, const char* what) {
    if (!gControl) return false;
    return heldBack(gHoldBack.keyDown(vk, repeat, gHostPlatformKnown, keyDownNow), what);
}
static bool holdBackWin(const char* what) {
    if (!gControl) return false;
    return heldBack(gHoldBack.winDown(gHostPlatformKnown, keyDownNow), what);
}
static bool holdBackHookTap(const char* what) {
    if (!gControl) return false;
    return heldBack(gHoldBack.hookTap(gHostPlatformKnown, keyDownNow), what);
}
static bool holdBackButton(const char* what) {
    if (!gControl) return false;
    return heldBack(gHoldBack.buttonDown(keyDownNow), what);
}

static void sendRemoteButtonUp(uint8_t button) {
    if (!gControl) return;
    if (button == 0) gControl->sendMouseButtonExtended(0, false, gLeftClickCount);
    else gControl->sendMouseButton(button, false);
}

// Sends an up for every button still held on the host (focus moved, capture
// taken by another window, window closing) and logs which ones.
static void releaseRemoteButtons(const char* reason) {
    const uint8_t mask = gRemoteButtons.releaseAll(sendRemoteButtonUp);
    if (!mask) return;
    gLeftClickCount = 1;
    logLine(std::string("input.buttons_released reason=") + reason + " mask=" + std::to_string(mask));
}

// UTC wall clock with milliseconds, e.g. 2026-11-14T02:47:20.123Z, so viewer
// lines can be matched against host logs.
static std::string logTimestamp() {
    SYSTEMTIME t;
    GetSystemTime(&t);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                  t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    return buf;
}

static void logLine(const std::string& s) {
    // Timestamp taken at the call, not when the background writer runs.
    gLog.line(logTimestamp() + " " + s);
}

static void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char buf[192];
        std::snprintf(buf, sizeof(buf), "%s failed: 0x%08lx", what, static_cast<unsigned long>(hr));
        throw std::runtime_error(buf);
    }
}

static std::optional<std::string> detectTailscaleIPv4() {
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buffer(size);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
    }
    if (rc != NO_ERROR) return std::nullopt;

    for (auto* a = adapters; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            uint32_t host = ntohl(sin->sin_addr.S_un.S_addr);
            if ((host & 0xFFC00000u) != 0x64400000u) continue;
            char ip[32]{};
            std::snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
                          (host >> 24) & 0xff, (host >> 16) & 0xff,
                          (host >> 8) & 0xff, host & 0xff);
            return std::string(ip);
        }
    }
    return std::nullopt;
}

// Tailcat bridge present: jeris-support-transport listens for the viewer's
// control connection on 127.0.0.1:48400 (see bind_choices.hpp).
static bool detectTailcatBridge() {
    ULONG size = 0;
    if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) !=
        ERROR_INSUFFICIENT_BUFFER) {
        return false;
    }
    std::vector<uint8_t> buffer(size + 1024);
    size = static_cast<ULONG>(buffer.size());
    auto* table = reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(buffer.data());
    if (GetExtendedTcpTable(table, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) !=
        NO_ERROR) {
        return false;
    }
    for (DWORD i = 0; i < table->dwNumEntries; ++i) {
        const auto& row = table->table[i];
        const uint32_t addr = ntohl(row.dwLocalAddr);
        const uint16_t port = ntohs(static_cast<u_short>(row.dwLocalPort));
        if (addr == 0x7F000001u && port == jl::kTailcatControlPort) return true;
    }
    return false;
}

#ifdef JERISLINK_UI_SNAPSHOT
// The snapshot build shows fixed, made-up addresses.
static std::optional<jl::BindDetection> gBindDetectionOverride;
#endif

static jl::BindDetection detectBindAddresses() {
#ifdef JERISLINK_UI_SNAPSHOT
    if (gBindDetectionOverride) return *gBindDetectionOverride;
#endif
    return jl::BindDetection{detectTailscaleIPv4(), detectTailcatBridge()};
}

// The viewer has no menu bar and adds nothing to the system menu: every
// action lives on the launch screen, the in-session overlay or a shortcut
// (Win32 menus run a modal loop). The snapshot build checks that the old
// command range 0x1F10-0x1F3F stays out of the system menu.
static constexpr UINT kRemovedMenuIdFirst = 0x1F10;
static constexpr UINT kRemovedMenuIdLast = 0x1F3F;

// Mac audio. The player lives in the session (runViewer); mute is local to
// this viewer, kept across reconnects, and never sent to the Mac.
static jl::audio::AudioPlayer* gAudio = nullptr;
static bool gAudioMuted = false;
// Viewer volume, 0-100, kept across reconnects and saved in HKCU. Mute is a
// separate switch and never changes it.
static int gAudioVolumePct = jl::audio::kDefaultVolumePercent;
static int gSavedAudioVolumePct = jl::audio::kDefaultVolumePercent;
static bool gAudioVolumeLoaded = false;
static HWND gVolumeDlg = nullptr;  // modeless "Volume..." window
static HWND gSettingsDlg = nullptr;  // settings dialog while open (Audio section)
static HWND gInfoDlg = nullptr;      // modeless "Connection info" window
static bool gSettingsNoteError = false;  // its footer note shows a validation error

static void overlayRefresh();  // repaints the in-session overlay, if shown

// Mute shows in the volume window, the settings dialog and the overlay.
static void syncMuteUi() {
    for (HWND dlg : {gVolumeDlg, gSettingsDlg}) {
        if (dlg) jl::ui::setOwnerChecked(dlg, IDC_VOLUME_MUTE, gAudioMuted);
    }
    overlayRefresh();
}

static void toggleAudioMute(const char* source) {
    gAudioMuted = !gAudioMuted;
    if (gAudio) gAudio->setMuted(gAudioMuted);
    syncMuteUi();
    logLine(std::string("audio.mute=") + (gAudioMuted ? "on" : "off") + " source=" + source);
}


static constexpr wchar_t kJerislinkSettingsKey[] = L"Software\\Jeris\\Jerislink";

using SavedSettings = jl::SavedSettings;

static std::string savedCodecName(DWORD value) {
    if (value == 0) return "auto";
    if (value == 2) return "hevc";
    return "h264";
}

static DWORD savedCodecValue(const std::string& codec) {
    if (codec == "auto") return 0;
    if (codec == "hevc") return 2;
    return 1;
}

// IPv4 text is ASCII; anything else is dropped (and then fails jl::isIPv4).
static std::string asciiFromWide(const std::wstring& text) {
    std::string out;
    for (wchar_t c : text) {
        if (c == L' ' || c == L'\t') continue;
        if (c > 0x7f) return {};
        out.push_back(static_cast<char>(c));
    }
    return out;
}

static std::wstring wideFromAscii(const std::string& text) {
    return std::wstring(text.begin(), text.end());
}

static std::string readRegString(HKEY key, const wchar_t* name) {
    wchar_t buffer[64]{};
    DWORD size = sizeof(buffer);
    if (RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, buffer, &size) != ERROR_SUCCESS) {
        return {};
    }
    return asciiFromWide(buffer);
}

static LONG writeRegString(HKEY key, const wchar_t* name, const std::string& value) {
    const std::wstring wide = wideFromAscii(value);
    return RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(wide.c_str()),
                          static_cast<DWORD>((wide.size() + 1) * sizeof(wchar_t)));
}

// Per-user settings in HKCU\Software\Jeris\Jerislink:
//   HostIp (REG_SZ), VideoCodec, VideoBitrateMbps (REG_DWORD). An old BindIp
//   value (manual "This PC's address", removed) is ignored and deleted on save.
static SavedSettings loadSavedSettings() {
    SavedSettings settings;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kJerislinkSettingsKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return settings;
    }

    DWORD codec = 1;
    DWORD bitrate = 25;
    DWORD size = sizeof(DWORD);
    if (RegGetValueW(key, nullptr, L"VideoCodec", RRF_RT_REG_DWORD,
                     nullptr, &codec, &size) != ERROR_SUCCESS || codec > 2) {
        codec = 1;
    }
    size = sizeof(DWORD);
    if (RegGetValueW(key, nullptr, L"VideoBitrateMbps", RRF_RT_REG_DWORD,
                     nullptr, &bitrate, &size) != ERROR_SUCCESS ||
        (bitrate != 0 && (bitrate < 4 || bitrate > 100))) {
        bitrate = 25;
    }
    settings.hostIp = readRegString(key, L"HostIp");
    RegCloseKey(key);
    settings.codec = savedCodecName(codec);
    settings.bitrateMbps = static_cast<uint16_t>(bitrate);
    return settings;
}

static bool saveSettings(const SavedSettings& settings) {
    HKEY key = nullptr;
    DWORD disposition = 0;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kJerislinkSettingsKey, 0, nullptr, 0,
                        KEY_WRITE, nullptr, &key, &disposition) != ERROR_SUCCESS) {
        return false;
    }
    DWORD codec = savedCodecValue(settings.codec);
    DWORD bitrate = settings.bitrateMbps;
    const LONG codecResult = RegSetValueExW(
        key, L"VideoCodec", 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&codec), sizeof(codec));
    const LONG bitrateResult = RegSetValueExW(
        key, L"VideoBitrateMbps", 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&bitrate), sizeof(bitrate));
    const LONG hostResult = writeRegString(key, L"HostIp", settings.hostIp);
    RegDeleteValueW(key, L"BindIp");  // stale manual bind; not-found is fine
    RegCloseKey(key);
    return codecResult == ERROR_SUCCESS && bitrateResult == ERROR_SUCCESS &&
           hostResult == ERROR_SUCCESS;
}

// Viewer volume in HKCU\Software\Jeris\Jerislink\AudioVolumePercent
// (REG_DWORD 0-100). Missing or unreadable means 100%; larger values clamp.
static int loadAudioVolumePercent() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    const bool ok = RegGetValueW(HKEY_CURRENT_USER, kJerislinkSettingsKey, L"AudioVolumePercent",
                                 RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS;
    return jl::audio::volumePercentFromSaved(ok, value);
}

// Dialog accent in HKCU\Software\Jeris\Jerislink\UiAccent (REG_SZ):
// "blue" uses the blue accent; anything else, empty or missing, the icon green.
static void loadUiAccent() {
    const bool blue = [] {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kJerislinkSettingsKey, 0, KEY_READ, &key) !=
            ERROR_SUCCESS) {
            return false;
        }
        const std::string value = readRegString(key, L"UiAccent");
        RegCloseKey(key);
        return value == "blue";
    }();
    jl::ui::setAccent(blue ? jl::ui::Accent::Blue : jl::ui::Accent::Green);
    logLine(std::string("ui.accent=") + (blue ? "blue" : "green"));
}

// The theme picker on the launch screen: applies at once and is saved.
static bool saveUiAccent(bool blue) {
    jl::ui::setAccent(blue ? jl::ui::Accent::Blue : jl::ui::Accent::Green);
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kJerislinkSettingsKey, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) {
        logLine(std::string("ui.accent.save=") + (blue ? "blue" : "green") + " saved=no");
        return false;
    }
    const bool ok = writeRegString(key, L"UiAccent", blue ? "blue" : "green") == ERROR_SUCCESS;
    RegCloseKey(key);
    logLine(std::string("ui.accent.save=") + (blue ? "blue" : "green") +
            " saved=" + (ok ? "yes" : "no"));
    return ok;
}

// Keyboard preset in HKCU\Software\Jeris\Jerislink\KeyboardPreset (REG_SZ):
// "windows" is the Windows layout (Ctrl = Cmd, Win = Control); anything
// else, empty or missing, the Mac layout (Win = Cmd). keymap.hpp.
static jl::keymap::Preset loadKeyboardPreset() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kJerislinkSettingsKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return jl::keymap::Preset::Mac;
    }
    const std::string value = readRegString(key, L"KeyboardPreset");
    RegCloseKey(key);
    return jl::keymap::presetFromSaved(value);
}

// Settings > Keyboard: applies to the next key at once (no reconnect) and is
// saved. Remote modifiers are released so nothing stays held across the
// switch. Logs the preset name only, never keys.
static void applyKeyboardPreset(jl::keymap::Preset preset, const char* source) {
    if (preset == gKeys.preset()) return;
    releaseRemoteModifiers();
    gKeys.setPreset(preset);
    bool saved = false;
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kJerislinkSettingsKey, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) == ERROR_SUCCESS) {
        saved = writeRegString(key, L"KeyboardPreset", jl::keymap::presetName(preset)) == ERROR_SUCCESS;
        RegCloseKey(key);
    }
    logLine(std::string("keymap.preset=") + jl::keymap::presetName(preset) + " source=" + source +
            " saved=" + (saved ? "yes" : "no"));
}

static bool accentIsBlue() { return jl::ui::accent().accent == jl::ui::kBlueAccent.accent; }

static void ensureAudioVolumeLoaded() {
    if (gAudioVolumeLoaded) return;
    gAudioVolumeLoaded = true;
    gAudioVolumePct = gSavedAudioVolumePct = loadAudioVolumePercent();
}

static bool saveAudioVolumePercent(int pct) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kJerislinkSettingsKey, 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const DWORD value = static_cast<DWORD>(jl::audio::clampVolumePercent(pct));
    const LONG result = RegSetValueExW(key, L"AudioVolumePercent", 0, REG_DWORD,
                                       reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

static void setAudioVolume(int pct) {
    gAudioVolumePct = jl::audio::clampVolumePercent(pct);
    if (gAudio) gAudio->setVolumePercent(gAudioVolumePct);
}

// Saves once per gesture (thumb released, key up, window closed), not on
// every slider step.
static void commitAudioVolume(const char* source) {
    if (gAudioVolumePct == gSavedAudioVolumePct) return;
    const bool saved = saveAudioVolumePercent(gAudioVolumePct);
    if (saved) gSavedAudioVolumePct = gAudioVolumePct;
    logLine("audio.volume=" + std::to_string(gAudioVolumePct) + " source=" + source +
            " saved=" + (saved ? "yes" : "no"));
}

// ---- Themed dialogs (settings, volume) ------------------------------------
// Colours and DWM title bar come from ui_theme.hpp, the same helper the
// viewer window uses, so the dialogs match the viewer's title bar.

static constexpr UINT kMsgThemeDpiChanged = WM_APP + 0x31;
static_assert(kMsgThemeDpiChanged != WM_MR_AUTH_PREFLIGHT, "launch dialog message ids must differ");
static constexpr int kSettingsFooterTop = 201;  // dialog units, see jerislink.rc
static constexpr int kVolumeFooterTop = 70;
static constexpr int kLaunchFooterTop = 288;
static constexpr int kInfoFooterTop = 205;

struct ThemedDialog;
using ThemedExtraPaint = void (*)(HWND dlg, HDC dc, const ThemedDialog& td);

struct ThemedDialog {
    jl::ui::DialogTheme theme;
    int titlePt = 15;
    int footerTopDlu = 0;
    ThemedExtraPaint extraPaint = nullptr;  // dialog-specific painting after the base
};

static ThemedDialog* themedDialog(HWND dlg) {
    return reinterpret_cast<ThemedDialog*>(GetWindowLongPtrW(dlg, DWLP_USER));
}

enum class TextRole { Other, Title, Subtitle, Section, Label, Value, Hint, Note, Hero, Brand, Error };

static TextRole textRole(int id) {
    switch (id) {
    case IDC_UI_TITLE: return TextRole::Title;
    case IDC_UI_SUBTITLE:
    case IDC_LAUNCH_TAGLINE: return TextRole::Subtitle;
    case IDC_LAUNCH_HERO: return TextRole::Hero;
    case IDC_LAUNCH_BRAND: return TextRole::Brand;
    case IDC_LAUNCH_ERROR: return TextRole::Error;
    case IDC_LAUNCH_PRIVACY: return TextRole::Note;
    case IDC_LAUNCH_CODE_NOTE: return TextRole::Hint;
    case IDC_UI_SECTION_THEME:
    case IDC_LAUNCH_EYEBROW:
    case IDC_LAUNCH_READY:
    case IDC_INFO_SECTION_CONFIGURED:
    case IDC_INFO_SECTION_EFFECTIVE:
    case IDC_INFO_SECTION_DECODER:
    case IDC_INFO_SECTION_ADDRESS:
    case IDC_UI_SECTION_VIDEO:
    case IDC_UI_SECTION_AUDIO:
    case IDC_UI_SECTION_KEYBOARD: return TextRole::Section;
    case IDC_UI_LABEL_HOST:
    case IDC_UI_LABEL_PASSWORD:
    case IDC_UI_LABEL_CODEC:
    case IDC_UI_LABEL_BITRATE:
    case IDC_UI_LABEL_VOLUME:
    case IDC_UI_LABEL_KEYBOARD: return TextRole::Label;
    case IDC_BITRATE_VALUE:
    case IDC_VOLUME_VALUE: return TextRole::Value;
    case IDC_UI_HINT_HOST:
    case IDC_UI_HINT_BITRATE:
    case IDC_UI_HINT_VOLUME:
    case IDC_UI_HINT_KEYBOARD: return TextRole::Hint;
    case IDC_APPLY_NOTE:
    case IDC_LAUNCH_BUILD:
    case IDC_INFO_BUILD: return TextRole::Note;
    default: return TextRole::Other;
    }
}

static int dialogUnitsY(HWND dlg, int dlu) {
    RECT r{0, 0, 0, dlu};
    MapDialogRect(dlg, &r);
    return r.bottom;
}

// Selection field height for the owner-drawn codec box: the combo box adds
// 3 px of frame above and below, and we want it as tall as an edit field
// (edit 10 DLU + 2 x 3 DLU padding).
static int comboFieldHeight(HWND dlg) {
    return std::max(8, dialogUnitsY(dlg, 16) - 6);
}

static void applyThemeFonts(HWND dlg) {
    ThemedDialog* td = themedDialog(dlg);
    if (!td) return;
    for (HWND c = GetWindow(dlg, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        HFONT font = td->theme.text;
        switch (textRole(GetDlgCtrlID(c))) {
        case TextRole::Title: font = td->theme.title; break;
        case TextRole::Hero: font = td->theme.hero; break;
        case TextRole::Section: font = td->theme.section; break;
        case TextRole::Label:
        case TextRole::Brand:
        case TextRole::Value: font = td->theme.label; break;
        case TextRole::Subtitle:
        case TextRole::Hint:
        case TextRole::Error:
        case TextRole::Note: font = td->theme.smallText; break;
        default: break;
        }
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
    }
    for (int id : {IDC_VIDEO_CODEC, IDC_KEYBOARD_PRESET}) {
        HWND combo = GetDlgItem(dlg, id);
        if (!combo) continue;
        SendMessageW(combo, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), comboFieldHeight(dlg));
        SendMessageW(combo, CB_SETITEMHEIGHT, 0, jl::ui::px(td->theme.dpi, 26));
    }
    RedrawWindow(dlg, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

// The drop-downs (codec, keyboard) paint their own closed state:
// rounded field, text and chevron, like the edit boxes. The list itself is
// owner-drawn items. Disabled: muted text, no chevron (greyed info).
// Classic GWLP_WNDPROC subclass: SetWindowSubclass is a comctl32 v6 API and
// the viewer does not load v6.
static constexpr wchar_t kComboOldProcProp[] = L"JerisLink.ComboProc";

static LRESULT CALLBACK ThemedComboProc(HWND combo, UINT msg, WPARAM wParam, LPARAM lParam) {
    const auto oldProc = reinterpret_cast<WNDPROC>(GetPropW(combo, kComboOldProcProp));
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        ThemedDialog* td = themedDialog(GetParent(combo));
        if (!td) break;
        const auto& t = td->theme;
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(combo, &ps);
        RECT r{};
        GetClientRect(combo, &r);
        jl::ui::fillRect(dc, r, jl::ui::color::kBody);
        const bool focus = GetFocus() == combo;
        const bool enabled = IsWindowEnabled(combo) != FALSE;
        jl::ui::roundRect(dc, r, jl::ui::px(t.dpi, 8),
                          enabled ? jl::ui::color::kField : jl::ui::color::kBody,
                          focus ? jl::ui::accent().accent : jl::ui::color::kBorder,
                          jl::ui::px(t.dpi, 1));
        wchar_t text[64]{};
        const LRESULT sel = SendMessageW(combo, CB_GETCURSEL, 0, 0);
        if (sel != CB_ERR &&
            SendMessageW(combo, CB_GETLBTEXTLEN, sel, 0) < static_cast<LRESULT>(std::size(text))) {
            SendMessageW(combo, CB_GETLBTEXT, sel, reinterpret_cast<LPARAM>(text));
        }
        HGDIOBJ oldFont = SelectObject(dc, t.text);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, enabled ? jl::ui::color::kText : jl::ui::color::kMuted);
        RECT tr = r;
        tr.left += jl::ui::px(t.dpi, 10);
        tr.right -= jl::ui::px(t.dpi, 28);
        DrawTextW(dc, text, -1, &tr,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, oldFont);
        if (!enabled) {
            EndPaint(combo, &ps);
            return 0;
        }
        const int cx = r.right - jl::ui::px(t.dpi, 16);
        const int cy = (r.top + r.bottom) / 2;
        const int a = jl::ui::px(t.dpi, 4);
        const int w = jl::ui::px(t.dpi, 2);
        jl::ui::line(dc, cx - a, cy - a / 2, cx, cy + a / 2, jl::ui::color::kMuted, w);
        jl::ui::line(dc, cx, cy + a / 2, cx + a, cy - a / 2, jl::ui::color::kMuted, w);
        EndPaint(combo, &ps);
        return 0;
    }
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_ENABLE:
        InvalidateRect(combo, nullptr, FALSE);
        break;
    case WM_NCDESTROY:
        if (oldProc) {
            SetWindowLongPtrW(combo, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(oldProc));
            RemovePropW(combo, kComboOldProcProp);
        }
        break;
    default:
        break;
    }
    return oldProc ? CallWindowProcW(oldProc, combo, msg, wParam, lParam)
                   : DefWindowProcW(combo, msg, wParam, lParam);
}

// The drop-down list (a ComboLBox popup) is painted dark from its first
// frame: its class background brush and its erase both use the field colour,
// so the open animation never shows a white cell before the items draw.
static constexpr wchar_t kListOldProcProp[] = L"JerisLink.ListProc";

static HBRUSH fieldBrush() {
    static HBRUSH brush = CreateSolidBrush(jl::ui::color::kField);  // lives for the process
    return brush;
}

static LRESULT CALLBACK ThemedComboListProc(HWND list, UINT msg, WPARAM wParam, LPARAM lParam) {
    const auto oldProc = reinterpret_cast<WNDPROC>(GetPropW(list, kListOldProcProp));
    switch (msg) {
    case WM_ERASEBKGND: {
        RECT r{};
        GetClientRect(list, &r);
        FillRect(reinterpret_cast<HDC>(wParam), &r, fieldBrush());
        return 1;
    }
    case WM_NCDESTROY:
        if (oldProc) {
            SetWindowLongPtrW(list, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(oldProc));
            RemovePropW(list, kListOldProcProp);
        }
        break;
    default:
        break;
    }
    return oldProc ? CallWindowProcW(oldProc, list, msg, wParam, lParam)
                   : DefWindowProcW(list, msg, wParam, lParam);
}

static void themeComboBox(HWND combo) {
    const LONG_PTR old = SetWindowLongPtrW(combo, GWLP_WNDPROC,
                                           reinterpret_cast<LONG_PTR>(ThemedComboProc));
    SetPropW(combo, kComboOldProcProp, reinterpret_cast<HANDLE>(old));
    COMBOBOXINFO info{};
    info.cbSize = sizeof(info);
    if (!GetComboBoxInfo(combo, &info) || !info.hwndList) return;
    SetClassLongPtrW(info.hwndList, GCLP_HBRBACKGROUND, reinterpret_cast<LONG_PTR>(fieldBrush()));
    const LONG_PTR oldList = SetWindowLongPtrW(info.hwndList, GWLP_WNDPROC,
                                               reinterpret_cast<LONG_PTR>(ThemedComboListProc));
    SetPropW(info.hwndList, kListOldProcProp, reinterpret_cast<HANDLE>(oldList));
}

// Drops exactly as many rows as there are items, so the list has no empty
// area below the last item.
static void fitComboDropHeight(HWND combo) {
    COMBOBOXINFO info{};
    info.cbSize = sizeof(info);
    if (!GetComboBoxInfo(combo, &info)) return;
    const int count = std::max<int>(1, static_cast<int>(SendMessageW(combo, CB_GETCOUNT, 0, 0)));
    const int itemHeight = static_cast<int>(SendMessageW(combo, CB_GETITEMHEIGHT, 0, 0));
    const int closedHeight = info.rcItem.bottom + info.rcItem.top;  // frame is symmetric
    RECT r{};
    GetWindowRect(combo, &r);
    SetWindowPos(combo, nullptr, 0, 0, r.right - r.left, closedHeight + count * itemHeight + 2,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static void initThemedDialog(HWND dlg, int titlePt, int footerTopDlu) {
    auto* td = new ThemedDialog;
    td->titlePt = titlePt;
    td->footerTopDlu = footerTopDlu;
    td->theme.build(dlg, titlePt);
    SetWindowLongPtrW(dlg, DWLP_USER, reinterpret_cast<LONG_PTR>(td));
    jl::ui::applyWindowChrome(dlg);
    for (int id : {IDC_VIDEO_CODEC, IDC_KEYBOARD_PRESET}) {
        if (HWND combo = GetDlgItem(dlg, id)) themeComboBox(combo);
    }
    applyThemeFonts(dlg);
}

// A control whose top edge is inside the footer band (below footerTopDlu)
// sits on the footer colour.
static bool isFooterControl(HWND dlg, HWND control) {
    const ThemedDialog* td = themedDialog(dlg);
    if (!td || !control) return false;
    RECT r{};
    GetWindowRect(control, &r);
    MapWindowPoints(nullptr, dlg, reinterpret_cast<POINT*>(&r), 2);
    return r.top >= dialogUnitsY(dlg, td->footerTopDlu);
}

static void paintThemedDialog(HWND dlg, const ThemedDialog& td) {
    const auto& t = td.theme;
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(dlg, &ps);
    RECT client{};
    GetClientRect(dlg, &client);
    const int footerTop = dialogUnitsY(dlg, td.footerTopDlu);
    RECT footer{client.left, footerTop, client.right, client.bottom};
    jl::ui::fillRect(dc, footer, jl::ui::color::kCaption);
    RECT divider{client.left, footerTop, client.right, footerTop + jl::ui::px(t.dpi, 1)};
    jl::ui::fillRect(dc, divider, jl::ui::color::kBorder);
    RECT pad{0, 0, 4, 3};
    MapDialogRect(dlg, &pad);
    for (int fieldId : {IDC_HOST_IP, IDC_LAUNCH_PASSWORD}) {
        HWND edit = GetDlgItem(dlg, fieldId);
        if (!edit || !IsWindowVisible(edit)) continue;
        RECT r = jl::ui::childRect(dlg, fieldId);
        InflateRect(&r, pad.right, pad.bottom);
        jl::ui::roundRect(dc, r, jl::ui::px(t.dpi, 8), jl::ui::color::kField,
                          GetFocus() == edit ? jl::ui::accent().accent : jl::ui::color::kBorder,
                          jl::ui::px(t.dpi, 1));
    }
    if (td.extraPaint) td.extraPaint(dlg, dc, td);
    EndPaint(dlg, &ps);
}

static void invalidateFieldAround(HWND dlg, HWND child) {
    RECT r{};
    GetWindowRect(child, &r);
    MapWindowPoints(nullptr, dlg, reinterpret_cast<POINT*>(&r), 2);
    RECT pad{0, 0, 8, 6};
    MapDialogRect(dlg, &pad);
    InflateRect(&r, pad.right, pad.bottom);
    InvalidateRect(dlg, &r, TRUE);
}

// Shared message handling for both dialogs. Returns true when handled and
// sets `result` to the dialog procedure's return value.
static bool handleThemedDialogMessage(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam,
                                      INT_PTR& result) {
    if (msg == WM_MEASUREITEM) {
        // Arrives while the controls are created, before WM_INITDIALOG.
        auto* mi = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (mi->CtlType != ODT_COMBOBOX) return false;
        mi->itemHeight = mi->itemID == static_cast<UINT>(-1)
            ? static_cast<UINT>(comboFieldHeight(dlg))
            : static_cast<UINT>(jl::ui::px(jl::ui::windowDpi(dlg), 26));
        result = TRUE;
        return true;
    }
    ThemedDialog* td = themedDialog(dlg);
    if (!td) return false;
    const auto& t = td->theme;
    switch (msg) {
    case WM_CTLCOLORDLG:
        result = reinterpret_cast<INT_PTR>(t.body);
        return true;
    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lParam));
        COLORREF fg = jl::ui::color::kText;
        switch (textRole(id)) {
        case TextRole::Section:
        case TextRole::Brand: fg = jl::ui::accent().accent; break;
        case TextRole::Error: fg = jl::ui::color::kError; break;
        case TextRole::Subtitle:
        case TextRole::Hint:
        case TextRole::Note: fg = jl::ui::color::kMuted; break;
        default: break;
        }
        if (id == IDC_APPLY_NOTE && gSettingsNoteError) fg = jl::ui::color::kText;
        if (!IsWindowEnabled(reinterpret_cast<HWND>(lParam))) fg = jl::ui::color::kDisabled;
        const bool footer = isFooterControl(dlg, reinterpret_cast<HWND>(lParam));
        SetTextColor(dc, fg);
        SetBkColor(dc, footer ? jl::ui::color::kCaption : jl::ui::color::kBody);
        SetBkMode(dc, TRANSPARENT);
        result = reinterpret_cast<INT_PTR>(footer ? t.footer : t.body);
        return true;
    }
    case WM_CTLCOLORBTN:
        result = reinterpret_cast<INT_PTR>(
            isFooterControl(dlg, reinterpret_cast<HWND>(lParam)) ? t.footer : t.body);
        return true;
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetTextColor(dc, jl::ui::color::kText);
        SetBkColor(dc, jl::ui::color::kField);
        result = reinterpret_cast<INT_PTR>(t.field);
        return true;
    }
    case WM_PAINT:
        paintThemedDialog(dlg, *td);
        result = TRUE;
        return true;
    case WM_DRAWITEM: {
        const auto& di = *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (di.CtlType == ODT_BUTTON) {
            const int id = static_cast<int>(di.CtlID);
            const COLORREF behind = isFooterControl(dlg, di.hwndItem) ? jl::ui::color::kCaption
                                                                      : jl::ui::color::kBody;
            if (id == IDOK || id == IDCANCEL) {
                // Settings: Save is primary. Volume window: Close is its only button.
                const bool primary = id == IDOK || GetDlgItem(dlg, IDOK) == nullptr;
                jl::ui::drawButton(di, t, primary, behind);
            } else {
                jl::ui::drawCheckBox(di, t, jl::ui::ownerChecked(dlg, id), behind);
            }
            result = TRUE;
            return true;
        }
        if (di.CtlType == ODT_COMBOBOX) {
            if (di.itemState & ODS_COMBOBOXEDIT) {
                // The closed field is painted by ThemedComboProc.
                InvalidateRect(di.hwndItem, nullptr, FALSE);
                result = TRUE;
                return true;
            }
            const bool selected = (di.itemState & ODS_SELECTED) != 0;
            jl::ui::fillRect(di.hDC, di.rcItem,
                             selected ? jl::ui::accent().listSelected : jl::ui::color::kField);
            if (di.itemID != static_cast<UINT>(-1)) {
                wchar_t text[64]{};
                if (SendMessageW(di.hwndItem, CB_GETLBTEXTLEN, di.itemID, 0) <
                    static_cast<LRESULT>(std::size(text))) {
                    SendMessageW(di.hwndItem, CB_GETLBTEXT, di.itemID,
                                 reinterpret_cast<LPARAM>(text));
                }
                HGDIOBJ oldFont = SelectObject(di.hDC, t.text);
                SetBkMode(di.hDC, TRANSPARENT);
                SetTextColor(di.hDC, jl::ui::color::kText);
                RECT tr = di.rcItem;
                tr.left += jl::ui::px(t.dpi, 10);
                DrawTextW(di.hDC, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(di.hDC, oldFont);
            }
            result = TRUE;
            return true;
        }
        return false;
    }
    case WM_NOTIFY: {
        const auto* hdr = reinterpret_cast<const NMHDR*>(lParam);
        if (hdr->code != NM_CUSTOMDRAW ||
            (hdr->idFrom != IDC_VOLUME_SLIDER && hdr->idFrom != IDC_VIDEO_BITRATE)) {
            return false;
        }
        SetWindowLongPtrW(dlg, DWLP_MSGRESULT,
                          jl::ui::drawSlider(*reinterpret_cast<const NMCUSTOMDRAW*>(lParam), t));
        result = TRUE;
        return true;
    }
    case WM_COMMAND: {
        // Repaint the field outline when an edit box gains or loses focus.
        const WORD code = HIWORD(wParam);
        if (code == EN_SETFOCUS || code == EN_KILLFOCUS) {
            invalidateFieldAround(dlg, reinterpret_cast<HWND>(lParam));
        }
        const int fromId = LOWORD(wParam);
        if (code == CBN_DROPDOWN &&
            (fromId == IDC_VIDEO_CODEC || fromId == IDC_KEYBOARD_PRESET)) {
            fitComboDropHeight(reinterpret_cast<HWND>(lParam));
        }
        return false;  // the dialog's own handler still sees the command
    }
    case WM_DPICHANGED:
        // Let the dialog manager rescale the layout first, then rebuild fonts.
        PostMessageW(dlg, kMsgThemeDpiChanged, 0, 0);
        return false;
    case kMsgThemeDpiChanged:
        td->theme.build(dlg, td->titlePt);
        applyThemeFonts(dlg);
        result = TRUE;
        return true;
    case WM_NCDESTROY:
        SetWindowLongPtrW(dlg, DWLP_USER, 0);
        delete td;
        return false;
    default:
        return false;
    }
}

static void updateVolumeLabel(HWND dlg) {
    wchar_t text[16]{};
    swprintf(text, std::size(text), L"%d%%", gAudioVolumePct);
    SetDlgItemTextW(dlg, IDC_VOLUME_VALUE, text);
}

// The volume window and the settings dialog's Audio section show the same
// two values; whichever moves, both follow.
static void syncVolumeControls(HWND dlg) {
    if (!dlg) return;
    if (HWND slider = GetDlgItem(dlg, IDC_VOLUME_SLIDER)) {
        if (SendMessageW(slider, TBM_GETPOS, 0, 0) != gAudioVolumePct) {
            SendMessageW(slider, TBM_SETPOS, TRUE, gAudioVolumePct);
        }
    }
    updateVolumeLabel(dlg);
    jl::ui::setOwnerChecked(dlg, IDC_VOLUME_MUTE, gAudioMuted);
}

static void syncVolumeWindows() {
    syncVolumeControls(gVolumeDlg);
    syncVolumeControls(gSettingsDlg);
    overlayRefresh();
}

static void initVolumeControls(HWND dlg) {
    HWND slider = GetDlgItem(dlg, IDC_VOLUME_SLIDER);
    SendMessageW(slider, TBM_SETRANGE, FALSE, MAKELPARAM(0, 100));
    SendMessageW(slider, TBM_SETLINESIZE, 0, 1);
    SendMessageW(slider, TBM_SETPAGESIZE, 0, 10);
    SendMessageW(slider, TBM_SETPOS, TRUE, gAudioVolumePct);
    syncVolumeControls(dlg);
}

// WM_HSCROLL from a volume slider. Volume applies at once; it is saved once
// per gesture (thumb released, key up), not on every step.
static bool handleVolumeScroll(HWND dlg, WPARAM wParam, LPARAM lParam, const char* source) {
    HWND slider = GetDlgItem(dlg, IDC_VOLUME_SLIDER);
    if (!slider || reinterpret_cast<HWND>(lParam) != slider) return false;
    setAudioVolume(static_cast<int>(SendMessageW(slider, TBM_GETPOS, 0, 0)));
    syncVolumeWindows();
    InvalidateRect(slider, nullptr, FALSE);
    if (LOWORD(wParam) == TB_ENDTRACK) commitAudioVolume(source);
    return true;
}

static void ensureCommonControls() {
    static bool ready = false;
    if (ready) return;
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_BAR_CLASSES;
    ready = InitCommonControlsEx(&icc) != FALSE;
}

static void keepBelowOverlay(HWND w, const char* what);  // below, with the overlay

// Opens at the top-right corner of the viewer window, inside its monitor's
// work area, so it covers the corner of the picture and not the middle.
static void placeVolumeWindow(HWND dlg, HWND owner) {
    RECT o{}, d{};
    if (!owner || !GetWindowRect(owner, &o) || !GetWindowRect(dlg, &d)) return;
    const int w = d.right - d.left;
    const int h = d.bottom - d.top;
    const int margin = GetSystemMetrics(SM_CYCAPTION);
    int x = o.right - w - margin;
    int y = o.top + 2 * margin;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &mi)) {
        const int left = mi.rcWork.left, top = mi.rcWork.top;
        x = std::clamp(x, left, std::max(left, static_cast<int>(mi.rcWork.right) - w));
        y = std::clamp(y, top, std::max(top, static_cast<int>(mi.rcWork.bottom) - h));
    }
    SetWindowPos(dlg, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    keepBelowOverlay(dlg, "dialog");
}

static INT_PTR CALLBACK VolumeDlgProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    INT_PTR themed = 0;
    if (handleThemedDialogMessage(dlg, msg, wParam, lParam, themed)) return themed;
    switch (msg) {
    case WM_INITDIALOG:
        initThemedDialog(dlg, 12, kVolumeFooterTop);
        initVolumeControls(dlg);
        placeVolumeWindow(dlg, reinterpret_cast<HWND>(lParam));
        return TRUE;  // focus on the slider, the first tab stop
    case WM_HSCROLL:
        if (handleVolumeScroll(dlg, wParam, lParam, "slider")) return TRUE;
        break;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_VOLUME_MUTE:
            if (HIWORD(wParam) == BN_CLICKED) toggleAudioMute("volume-window");
            return TRUE;
        case IDOK:
        case IDCANCEL:
            DestroyWindow(dlg);
            return TRUE;
        default:
            break;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(dlg);
        return TRUE;
    case WM_DESTROY:
        commitAudioVolume("close");
        gVolumeDlg = nullptr;
        return TRUE;
    default:
        break;
    }
    return FALSE;
}

// In-session windows (Volume, Settings, Info opened while the viewer runs)
// share the overlay's translucency: a layered window at the one
// jl::overlay::kSessionUiAlpha token. Only the window's composition changes;
// it stays a modeless owned dialog driven by the main loop, so nothing here
// runs a modal loop. Before connecting (owner is not the viewer) they stay
// opaque: there is no video behind them.
static bool isSessionOwner(HWND owner) { return owner != nullptr && owner == gViewerHwnd; }

static void applySessionTranslucency(HWND wnd, HWND owner, const char* what) {
    if (!wnd || !isSessionOwner(owner)) return;
    SetWindowLongPtrW(wnd, GWL_EXSTYLE, GetWindowLongPtrW(wnd, GWL_EXSTYLE) | WS_EX_LAYERED);
    if (!SetLayeredWindowAttributes(wnd, 0, jl::overlay::kSessionUiAlpha, LWA_ALPHA)) {
        logLine(std::string("session_ui.alpha_failed window=") + what +
                " error=" + std::to_string(GetLastError()));
    }
}

// Modeless, so video keeps running while the slider moves; the main loop
// routes its keyboard input through IsDialogMessage.
static void showVolumeWindow(HWND owner, const char* source) {
    ensureAudioVolumeLoaded();
    // One dialog at a time: Settings has the same volume controls.
    if (gSettingsDlg) {
        SetForegroundWindow(gSettingsDlg);
        logLine(std::string("audio.volume.window source=") + source + " focused=settings");
        return;
    }
    if (gVolumeDlg) {
        SetForegroundWindow(gVolumeDlg);
        return;
    }
    ensureCommonControls();
    gVolumeDlg = CreateDialogParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_AUDIO_VOLUME),
                                    owner, VolumeDlgProc, reinterpret_cast<LPARAM>(owner));
    if (!gVolumeDlg) {
        logLine("audio.volume_window_failed error=" + std::to_string(GetLastError()));
        return;
    }
    applySessionTranslucency(gVolumeDlg, owner, "volume");
    ShowWindow(gVolumeDlg, SW_SHOW);
    logLine(std::string("audio.volume.window source=") + source +
            " volume=" + std::to_string(gAudioVolumePct));
}

// lParam of the dialog: kSettingsDialogConnect when shown before connecting
// (button says "Connect"), kSettingsDialogSave from the running viewer.
static constexpr LPARAM kSettingsDialogSave = 0;
static constexpr LPARAM kSettingsDialogConnect = 1;

// Manual bitrate range on the slider; 0 (saved) means Auto.
static constexpr int kBitrateSliderMin = 4;
static constexpr int kBitrateSliderMax = 100;
static constexpr int kBitrateSliderDefault = 25;

static void updateBitrateControls(HWND dlg) {
    const bool autoRate = jl::ui::ownerChecked(dlg, IDC_BITRATE_AUTO);
    HWND slider = GetDlgItem(dlg, IDC_VIDEO_BITRATE);
    EnableWindow(slider, autoRate ? FALSE : TRUE);
    InvalidateRect(slider, nullptr, FALSE);
    const int value = static_cast<int>(SendMessageW(slider, TBM_GETPOS, 0, 0));
    const std::wstring text = autoRate ? std::wstring(L"Auto") : std::to_wstring(value) + L" Mbps";
    SetDlgItemTextW(dlg, IDC_BITRATE_VALUE, text.c_str());
}

// The modal copy runs before connecting (Connect); from the running viewer
// the dialog is modeless, so video and audio keep running while it is open.
static bool gSettingsModal = false;

// Says what applies now and what needs a reconnect (Disconnect in the
// overlay, then Connect on the launch screen).
static std::wstring settingsApplyNote(bool connect) {
    return connect ? L"Used for your next connection. Volume and keyboard apply now."
                   : L"Volume and keyboard apply now. Video applies when you reconnect.";
}

// Validation errors show in the footer note (no message box: it would stop
// the viewer's main loop like a modal dialog does).
static void showSettingsError(HWND dlg, const wchar_t* text, int focusId) {
    gSettingsNoteError = true;
    SetDlgItemTextW(dlg, IDC_APPLY_NOTE, text);
    MessageBeep(MB_ICONWARNING);
    if (focusId) SetFocus(GetDlgItem(dlg, focusId));
}

static void closeSettingsDialog(HWND dlg, INT_PTR result) {
    if (gSettingsModal) EndDialog(dlg, result);
    else DestroyWindow(dlg);
}

static INT_PTR CALLBACK SettingsDlgProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    INT_PTR themed = 0;
    if (handleThemedDialogMessage(dlg, msg, wParam, lParam, themed)) return themed;
    switch (msg) {
    case WM_INITDIALOG: {
        gSettingsDlg = dlg;
        gSettingsModal = lParam == kSettingsDialogConnect;
        gSettingsNoteError = false;
        initThemedDialog(dlg, 15, kSettingsFooterTop);
        SendDlgItemMessageW(dlg, IDC_VIDEO_CODEC, CB_ADDSTRING, 0,
                            reinterpret_cast<LPARAM>(L"Auto"));
        SendDlgItemMessageW(dlg, IDC_VIDEO_CODEC, CB_ADDSTRING, 0,
                            reinterpret_cast<LPARAM>(L"H.264"));
        SendDlgItemMessageW(dlg, IDC_VIDEO_CODEC, CB_ADDSTRING, 0,
                            reinterpret_cast<LPARAM>(L"HEVC (H.265)"));
        const auto settings = loadSavedSettings();
        int index = 1;
        if (settings.codec == "auto") index = 0;
        else if (settings.codec == "hevc") index = 2;
        SendDlgItemMessageW(dlg, IDC_VIDEO_CODEC, CB_SETCURSEL, index, 0);

        HWND bitrate = GetDlgItem(dlg, IDC_VIDEO_BITRATE);
        SendMessageW(bitrate, TBM_SETRANGE, FALSE, MAKELPARAM(kBitrateSliderMin, kBitrateSliderMax));
        SendMessageW(bitrate, TBM_SETLINESIZE, 0, 1);
        SendMessageW(bitrate, TBM_SETPAGESIZE, 0, 5);
        const bool autoRate = settings.bitrateMbps == 0;
        SendMessageW(bitrate, TBM_SETPOS, TRUE,
                     autoRate ? kBitrateSliderDefault
                              : std::clamp<int>(settings.bitrateMbps, kBitrateSliderMin,
                                                kBitrateSliderMax));
        jl::ui::setOwnerChecked(dlg, IDC_BITRATE_AUTO, autoRate);
        updateBitrateControls(dlg);

        ensureAudioVolumeLoaded();
        initVolumeControls(dlg);

        // Same order as jl::keymap::Preset.
        SendDlgItemMessageW(dlg, IDC_KEYBOARD_PRESET, CB_ADDSTRING, 0,
                            reinterpret_cast<LPARAM>(L"Mac layout (Win = Cmd)"));
        SendDlgItemMessageW(dlg, IDC_KEYBOARD_PRESET, CB_ADDSTRING, 0,
                            reinterpret_cast<LPARAM>(L"Windows layout (Ctrl = Cmd)"));
        SendDlgItemMessageW(dlg, IDC_KEYBOARD_PRESET, CB_SETCURSEL,
                            gKeys.preset() == jl::keymap::Preset::Windows ? 1 : 0, 0);

        SetDlgItemTextW(dlg, IDC_APPLY_NOTE, settingsApplyNote(gSettingsModal).c_str());
        // Owner-drawn buttons cannot be BS_DEFPUSHBUTTON; Enter still means Save.
        SendMessageW(dlg, DM_SETDEFID, IDOK, 0);
        SetForegroundWindow(dlg);
        return TRUE;
    }
    case WM_HSCROLL:
        if (handleVolumeScroll(dlg, wParam, lParam, "settings")) return TRUE;
        if (reinterpret_cast<HWND>(lParam) == GetDlgItem(dlg, IDC_VIDEO_BITRATE)) {
            updateBitrateControls(dlg);
            return TRUE;
        }
        break;
    case WM_DESTROY:
        commitAudioVolume("settings");
        if (gSettingsDlg == dlg) gSettingsDlg = nullptr;
        break;
    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_BITRATE_AUTO && HIWORD(wParam) == BN_CLICKED) {
            jl::ui::setOwnerChecked(dlg, IDC_BITRATE_AUTO,
                                    !jl::ui::ownerChecked(dlg, IDC_BITRATE_AUTO));
            updateBitrateControls(dlg);
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_VOLUME_MUTE && HIWORD(wParam) == BN_CLICKED) {
            toggleAudioMute("settings");
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_KEYBOARD_PRESET && HIWORD(wParam) == CBN_SELCHANGE) {
            const LRESULT sel = SendDlgItemMessageW(dlg, IDC_KEYBOARD_PRESET, CB_GETCURSEL, 0, 0);
            applyKeyboardPreset(sel == 1 ? jl::keymap::Preset::Windows : jl::keymap::Preset::Mac,
                                "settings");
            return TRUE;
        }
        if (LOWORD(wParam) == IDCANCEL) {
            // Volume and mute already applied and stay; nothing else was saved.
            closeSettingsDialog(dlg, IDCANCEL);
            return TRUE;
        }
        if (LOWORD(wParam) == IDOK) {
            const LRESULT selected = SendDlgItemMessageW(
                dlg, IDC_VIDEO_CODEC, CB_GETCURSEL, 0, 0);
            const bool autoRate = jl::ui::ownerChecked(dlg, IDC_BITRATE_AUTO);
            const int sliderValue = static_cast<int>(
                SendDlgItemMessageW(dlg, IDC_VIDEO_BITRATE, TBM_GETPOS, 0, 0));
            const UINT bitrate = autoRate
                ? 0u
                : static_cast<UINT>(std::clamp(sliderValue, kBitrateSliderMin, kBitrateSliderMax));
            logLine("settings.save_attempt selected=" + std::to_string(selected) +
                    " bitrate_auto=" + (autoRate ? "yes" : "no") +
                    " bitrate=" + std::to_string(bitrate));
            if (selected == CB_ERR) {
                showSettingsError(dlg, L"Choose a codec.", IDC_VIDEO_CODEC);
                return TRUE;
            }
            // The Mac address is entered on the launch screen; keep the saved one.
            SavedSettings settings;
            settings.hostIp = loadSavedSettings().hostIp;
            settings.codec = selected == 0 ? "auto" : (selected == 2 ? "hevc" : "h264");
            settings.bitrateMbps = static_cast<uint16_t>(bitrate);
            if (!saveSettings(settings)) {
                logLine("settings.save_failed");
                showSettingsError(dlg, L"Could not save the settings.", 0);
                return TRUE;
            }
            logLine("settings.saved codec=" + settings.codec +
                    " bitrate_mbps=" + std::to_string(settings.bitrateMbps));
            closeSettingsDialog(dlg, IDOK);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

// Before connecting: modal, the caller waits for Connect or Cancel.
static INT_PTR runSettingsDialog(HWND owner, LPARAM mode) {
    ensureCommonControls();
    const INT_PTR result = DialogBoxParamW(
        GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_VIDEO_SETTINGS),
        owner, SettingsDlgProc, mode);
    if (result == -1) {
        logLine("settings.dialog_create_failed error=" + std::to_string(GetLastError()));
    }
    return result;
}

// From the running viewer: modeless, like the volume window, so the main
// loop keeps presenting video and keeping audio alive. One dialog at a time:
// opening Settings closes the volume window (Settings has the same controls).
static void showVideoSettings(HWND owner) {
    if (gSettingsDlg) {
        SetForegroundWindow(gSettingsDlg);
        return;
    }
    if (gVolumeDlg) DestroyWindow(gVolumeDlg);
    ensureCommonControls();
    HWND dlg = CreateDialogParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_VIDEO_SETTINGS),
                                  owner, SettingsDlgProc, kSettingsDialogSave);
    if (!dlg) {
        logLine("settings.dialog_create_failed error=" + std::to_string(GetLastError()));
        return;
    }
    applySessionTranslucency(dlg, owner, "settings");
    keepBelowOverlay(dlg, "settings");
    ShowWindow(dlg, SW_SHOW);
    logLine("settings.window open=modeless");
}

static std::wstring utf8ToWide(const std::string& text) {
    if (text.empty()) return {};
    const int chars = MultiByteToWideChar(
        CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (chars <= 0) return {};
    std::wstring out(static_cast<size_t>(chars), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), chars);
    return out;
}

static std::wstring codecDisplayName(const std::string& codec) {
    if (codec == "hevc") return L"HEVC";
    if (codec == "h264") return L"H.264";
    if (codec == "auto") return L"Auto";
    return utf8ToWide(codec);
}

// Until the first picture: what the viewer waits for (see the waiting card).
namespace vw = jl::viewer;
static vw::WaitStatus gWaitStatus = vw::WaitStatus::none;
static bool gWaitDone = false;  // the first frame was presented: never again
static std::wstring gWaitHost;

static std::wstring waitHeadline() {
    switch (gWaitStatus) {
    case vw::WaitStatus::connecting: return L"Connecting to " + gWaitHost + L"\u2026";
    case vw::WaitStatus::unreachable: return L"Can't reach " + gWaitHost;
    case vw::WaitStatus::waiting_picture: return L"Connected. Waiting for the picture\u2026";
    default: return L"";
    }
}

static void updateViewerTitle(HWND hwnd) {
    if (!hwnd) return;
    std::wostringstream title;
    title << L"JerisLink \u2014 ";
    if (gWaitStatus != vw::WaitStatus::none) {
        title << waitHeadline();
    } else {
        title << codecDisplayName(gConnectionInfo.effectiveCodec) << L" \u00b7 "
              << gConnectionInfo.effectiveBitrateMbps << L" Mbps";
    }
    SetWindowTextW(hwnd, title.str().c_str());
}

// ---- Connection info (modeless) -------------------------------------------
// Replaces the old message box, which ran a modal loop and stopped the
// viewer's main loop. Refreshes every second while open.

static constexpr UINT_PTR kInfoRefreshTimer = 1;

// How this PC's address was chosen, for the read-only Addresses section.
static std::wstring bindReasonLabel(const std::string& reason) {
    if (reason == "auto-tailnet") return L"automatic, Tailscale";
    if (reason == "auto-tailcat") return L"automatic, Tailcat";
    if (reason == "fallback") return L"automatic, Tailscale fallback";
    if (reason == "cli") return L"set by --bind-ip";
    return L"none found";
}

static std::wstring addressText(const std::string& hostIp, const std::string& bindIp,
                                const std::string& reason) {
    std::wostringstream s;
    s << L"Mac: " << (hostIp.empty() ? std::wstring(L"not set") : wideFromAscii(hostIp))
      << L"\r\nThis PC: " << (bindIp.empty() ? std::wstring(L"none") : wideFromAscii(bindIp))
      << L" (" << bindReasonLabel(reason) << L")";
    return s.str();
}

static std::wstring connectionInfoText(int id) {
    const auto& c = gConnectionInfo;
    std::wostringstream s;
    if (id == IDC_INFO_ADDRESS) {
        return addressText(c.hostIp, c.bindIp, c.bindReason);
    } else if (id == IDC_INFO_CONFIGURED) {
        s << L"Codec: " << codecDisplayName(c.configuredCodec) << L"\r\nBandwidth: "
          << (c.configuredBitrateMbps == 0 ? std::wstring(L"Auto")
                                           : std::to_wstring(c.configuredBitrateMbps) + L" Mbps");
    } else if (id == IDC_INFO_EFFECTIVE) {
        s << L"Codec: " << codecDisplayName(c.effectiveCodec) << L"\r\nBandwidth: "
          << c.effectiveBitrateMbps << L" Mbps\r\nRemote: " << c.remoteWidth << L" x "
          << c.remoteHeight << L" @ " << c.fps << L" fps\r\nControl RTT: ";
        if (c.controlConnected) {
            s << std::fixed << std::setprecision(1) << c.rttMs << L" ms";
        } else {
            s << L"unavailable";
        }
    } else {
        s << L"Backend: " << utf8ToWide(c.backend) << L"\r\nDecoder: " << utf8ToWide(c.decoder)
          << L"\r\nGPU: "
          << (c.adapter.empty() ? std::wstring(L"CPU / unavailable") : utf8ToWide(c.adapter));
    }
    return s.str();
}

static std::wstring windowText(HWND hwnd) {
    const int n = hwnd ? GetWindowTextLengthW(hwnd) : 0;
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n) + 1, L'\0');
    out.resize(static_cast<size_t>(GetWindowTextW(hwnd, out.data(), n + 1)));
    return out;
}

// Only changed text is set, so the window does not flicker every second.
static void fillConnectionInfo(HWND dlg) {
    for (int id : {IDC_INFO_ADDRESS, IDC_INFO_CONFIGURED, IDC_INFO_EFFECTIVE, IDC_INFO_DECODER}) {
        HWND item = GetDlgItem(dlg, id);
        const std::wstring next = connectionInfoText(id);
        if (item && windowText(item) != next) SetWindowTextW(item, next.c_str());
    }
}

static INT_PTR CALLBACK InfoDlgProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    INT_PTR themed = 0;
    if (handleThemedDialogMessage(dlg, msg, wParam, lParam, themed)) return themed;
    switch (msg) {
    case WM_INITDIALOG:
        initThemedDialog(dlg, 13, kInfoFooterTop);
        SetDlgItemTextW(dlg, IDC_INFO_BUILD, L"Build " JERISLINK_BUILD_ID_WSTR);
        fillConnectionInfo(dlg);
        placeVolumeWindow(dlg, reinterpret_cast<HWND>(lParam));
        SetTimer(dlg, kInfoRefreshTimer, 1000, nullptr);
        return TRUE;
    case WM_TIMER:
        if (wParam == kInfoRefreshTimer) {
            fillConnectionInfo(dlg);
            return TRUE;
        }
        break;
    case WM_COMMAND:
        if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL) {
            DestroyWindow(dlg);
            return TRUE;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(dlg);
        return TRUE;
    case WM_DESTROY:
        KillTimer(dlg, kInfoRefreshTimer);
        if (gInfoDlg == dlg) gInfoDlg = nullptr;
        return TRUE;
    default:
        break;
    }
    return FALSE;
}

static void showConnectionInfo(HWND owner, const char* source) {
    if (gInfoDlg) {
        SetForegroundWindow(gInfoDlg);
        return;
    }
    gInfoDlg = CreateDialogParamW(GetModuleHandleW(nullptr),
                                  MAKEINTRESOURCEW(IDD_CONNECTION_INFO), owner, InfoDlgProc,
                                  reinterpret_cast<LPARAM>(owner));
    if (!gInfoDlg) {
        logLine("connection.info_failed error=" + std::to_string(GetLastError()));
        return;
    }
    applySessionTranslucency(gInfoDlg, owner, "info");
    ShowWindow(gInfoDlg, SW_SHOW);
    logLine(std::string("connection.info.opened source=") + source + " window=modeless");
}

using jl::Options;

static std::string envValue(const char* name) {
    char* value = nullptr;
    size_t len = 0;
    if (_dupenv_s(&value, &len, name) != 0 || value == nullptr) return {};
    std::string out(value);
    free(value);
    return out;
}

// JERISLINK_DEBUG=1: debug-only diagnostics (first-frame BMP). Read once.
static bool debugMode() {
    static const bool on = jl::debugModeEnabled(envValue("JERISLINK_DEBUG"));
    return on;
}

// ---- Session timers, disconnect and relaunch ------------------------------
// Windows runs its own modal loop while the caption is dragged, the window
// is sized or the system menu is open; the main loop is stopped then, but
// WM_TIMER is still dispatched. The session timer drains the socket and
// sends the keep-alives from there, so video and audio keep flowing. While
// the main loop runs it reads the socket itself and the tick does nothing.
static constexpr UINT_PTR kSessionTickTimer = 0x4A4C;
static constexpr UINT_PTR kOverlayHoverTimer = 0x4A4D;
static constexpr UINT kSessionTickMs = 10;
static constexpr UINT kOverlayHoverMs = 100;
static std::function<void()> gSessionModalTick;
static bool gInSessionTick = false;
static double gMainLoopRecvMs = 0.0;  // last time the main loop read the socket
static uint64_t gSessionTicks = 0;
// Disconnect, a timeout or an error ends the session and starts JerisLink
// again on the launch screen, which shows gRelaunchNote.
static bool gRelaunch = false;
static std::wstring gRelaunchNote;
// A connection-password answer that ended the session, for the relaunched
// launch screen (auth_ui.hpp encodeHandoff), in JERISLINK_LAUNCH_AUTH.
static std::wstring gRelaunchAuth;

static void runSessionModalTick() {
    if (!gSessionModalTick || gInSessionTick) return;
    if (steadyMsNow() - gMainLoopRecvMs < 20.0) return;  // the main loop is running
    gInSessionTick = true;
    ++gSessionTicks;
    try {
        gSessionModalTick();
    } catch (const std::exception& e) {
        logLine(std::string("session.tick_error ") + e.what());
    }
    gInSessionTick = false;
}

// ---- In-session overlay (B1) ----------------------------------------------
// A thin bar at the top centre of the viewer: status, mute, volume, Info,
// Settings, Disconnect. A non-activating owned popup: it never takes the
// keyboard from the viewer and never runs a modal loop. It is a layered
// window at ov::kSessionUiAlpha opacity, so the video shows through. Ctrl+Alt+O
// opens it for the keyboard; holding the pointer in the bottom-left corner of
// the viewer for 2 s opens it for the mouse (the bar still opens at the top).
namespace ov = jl::overlay;

static HWND gOverlay = nullptr;
static bool gOverlayKeyboard = false;  // opened with Ctrl+Alt+O: focus ring, keys
static ov::Item gOverlayFocus = ov::Item::Mute;
static ov::Item gOverlayHot = ov::Item::None;
static ov::Item gOverlayPressed = ov::Item::None;
static bool gOverlayDragging = false;
static bool gOverlayTracking = false;
static double gOverlayHideAtMs = 0.0;  // 0: no pending auto-hide
static ov::Dwell gOverlayDwell(2000.0);
static std::bitset<256> gOverlaySwallowUp;  // key-ups of keys the overlay used
static std::string gSessionHostLabel;
static jl::ui::DialogTheme gOverlayTheme;
static UINT gOverlayThemeDpi = 0;

static const char* overlayItemName(ov::Item item) {
    switch (item) {
    case ov::Item::Status: return "status";
    case ov::Item::Mute: return "mute";
    case ov::Item::Volume: return "volume";
    case ov::Item::Info: return "info";
    case ov::Item::Settings: return "settings";
    case ov::Item::Files: return "files";
    case ov::Item::ForceQuit: return "force_quit";
    case ov::Item::Disconnect: return "disconnect";
    default: return "none";
    }
}

static bool overlayVisible() { return gOverlay && IsWindowVisible(gOverlay); }

static void overlayRefresh() {
    if (gOverlay) InvalidateRect(gOverlay, nullptr, FALSE);
}

static UINT overlayDpi() {
    return jl::ui::windowDpi(gOverlay ? gOverlay : gViewerHwnd);
}

// Where the overlay is, or would be when shown, in screen coordinates.
static ov::Rect overlayScreenRect() {
    if (!gViewerHwnd) return {};
    const UINT dpi = overlayDpi();
    const ov::Layout l = ov::layoutFor(dpi);
    RECT c{};
    GetClientRect(gViewerHwnd, &c);
    // Just below the remote Mac menu bar as drawn now (stream size, client
    // size and letterboxing), so the bar never covers it.
    const int top = ov::overlayTopOffset(c.right - c.left, c.bottom - c.top, gRemoteWidth,
                                         gRemoteHeight, ov::scale(ov::kMenuBarGap, dpi));
    MapWindowPoints(gViewerHwnd, nullptr, reinterpret_cast<POINT*>(&c), 2);
    const ov::Point p = ov::placeInClient({c.left, c.top, c.right, c.bottom}, l.size.width(),
                                          l.size.height(), top);
    return {p.x, p.y, p.x + l.size.width(), p.y + l.size.height()};
}

// Info, Volume and Settings open where the overlay can be: never on top of it,
// so its buttons stay in reach while they are open.
static void keepBelowOverlay(HWND w, const char* what) {
    if (!w || !gOverlay || !gViewerHwnd) return;
    RECT r{};
    if (!GetWindowRect(w, &r)) return;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    LONG maxBottom = r.bottom + 100000;
    if (GetMonitorInfoW(MonitorFromWindow(gViewerHwnd, MONITOR_DEFAULTTONEAREST), &mi)) maxBottom = mi.rcWork.bottom;
    const ov::Rect o = overlayScreenRect();
    const int top = ov::topBelowOverlay({r.left, r.top, r.right, r.bottom}, o,
                                        ov::scale(8, overlayDpi()), static_cast<int>(maxBottom));
    if (top == r.top) return;
    SetWindowPos(w, nullptr, r.left, top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    logLine(std::string("overlay.below what=") + what + " dy=" + std::to_string(top - r.top));
}

static void overlayReposition() {
    if (!gOverlay || !gViewerHwnd) return;
    const UINT dpi = overlayDpi();
    const ov::Rect r = overlayScreenRect();
    SetWindowPos(gOverlay, nullptr, r.left, r.top, r.width(), r.height(), SWP_NOZORDER | SWP_NOACTIVATE);
    const ov::Layout l = ov::layoutFor(dpi);
    if (gOverlayTip) {  // the button moves with the dpi
        TTTOOLINFOW ti{};
        ti.cbSize = sizeof(ti);
        ti.hwnd = gOverlay;
        ti.uId = 1;
        ti.rect = RECT{l.forceQuit.left, l.forceQuit.top, l.forceQuit.right, l.forceQuit.bottom};
        SendMessageW(gOverlayTip, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
    }
}

static void overlayShow(bool keyboard, const char* source, double autoHideMs) {
    if (!gOverlay || !gViewerHwnd || IsIconic(gViewerHwnd)) return;
    const bool wasVisible = overlayVisible();
    gOverlayKeyboard = keyboard;
    if (keyboard && gOverlayFocus == ov::Item::None) gOverlayFocus = ov::Item::Mute;
    gOverlayHideAtMs = autoHideMs > 0 ? steadyMsNow() + autoHideMs : 0.0;
    overlayReposition();
    if (!wasVisible) ShowWindow(gOverlay, SW_SHOWNOACTIVATE);
    // Above the Files panel and the chip (both HWND_TOP popups of the viewer).
    SetWindowPos(gOverlay, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    overlayRefresh();
    logLine(std::string("overlay.show source=") + source + " keyboard=" + (keyboard ? "1" : "0"));
}

static void overlayHide(const char* source) {
    if (!overlayVisible()) return;
    if (gOverlayDragging) {
        gOverlayDragging = false;
        if (GetCapture() == gOverlay) ReleaseCapture();
        commitAudioVolume("overlay");
    }
    ShowWindow(gOverlay, SW_HIDE);
    gOverlayKeyboard = false;
    gOverlayHot = ov::Item::None;
    gOverlayPressed = ov::Item::None;
    gOverlayHideAtMs = 0.0;
    logLine(std::string("overlay.hide source=") + source);
}

// Ends the session from the overlay: the main loop stops, the session is
// torn down as on close, and JerisLink starts again on the launch screen.
static bool fileTransferRunning();
static void fileConfirmShow(const char* source);

static void disconnectNow(const char* source) {
    logLine(std::string("session.disconnect source=") + source);
    gRelaunch = true;
    overlayHide("disconnect");
    releaseRemoteButtons("disconnect");
    releaseRemoteModifiers();
    if (gViewerHwnd) ShowWindow(gViewerHwnd, SW_HIDE);
    gWindowClosed = true;
}

// Overlay Disconnect: asks first while a file transfer runs (D9).
static void requestDisconnect(const char* source) {
    if (fileTransferRunning()) {
        overlayHide("file_confirm");
        fileConfirmShow("overlay");
        return;
    }
    disconnectNow(source);
}

static void filePanelToggle(const char* source);  // F4, below

// Overlay Force Quit: asks the Mac host to open its Force Quit Applications
// window (MRC1 0x60 FORCE_QUIT_OPEN). A synthetic Command+Option+Escape does
// not work: the Mac log showed WindowServer handing loginwindow the hot key,
// held or not, and loginwindow never opening the window (hand tests r1/r2,
// 2026-11-17). The host presses Apple menu > Force Quit through
// Accessibility instead. Every remote modifier is released first and the
// local shortcut state is reset like on focus loss, so nothing stays held on
// either side. A host without 0x60 logs it as unknown and does nothing.
// H2: a Windows host answers the same 0x60 by pressing Ctrl+Shift+Esc there
// (Task Manager); the button says so (gHostWindows).
// overlay.action item=force_quit records that the button was used.
static void forceQuitMac() {
    gKeys.reset();
    gPasteGate.modifiersReleased();
    if (!gControl) return;
    for (const auto& e : jl::keymap::releaseAllModifiers()) gControl->sendKey(e.down, e.semantic);
    gControl->sendForceQuitOpen();
}

static void overlayActivate(ov::Item item, const char* source) {
    logLine(std::string("overlay.action item=") + overlayItemName(item) + " source=" + source);
    switch (item) {
    case ov::Item::Mute:
        toggleAudioMute("overlay");
        break;
    case ov::Item::Volume:
        overlayHide("action");
        showVolumeWindow(gViewerHwnd, "overlay");
        break;
    case ov::Item::Info:
        overlayHide("action");
        showConnectionInfo(gViewerHwnd, "overlay");
        break;
    case ov::Item::Settings:
        overlayHide("action");
        logLine("video.settings.command source=overlay");
        showVideoSettings(gViewerHwnd);
        break;
    case ov::Item::Files:
        // The panel opens under the overlay, which stays up (mouse mode, so
        // keys go to the panel): Volume, Settings and the rest stay in reach.
        if (gOverlayKeyboard) {
            gOverlayKeyboard = false;
            overlayRefresh();
        }
        filePanelToggle(source);
        break;
    case ov::Item::ForceQuit:
        overlayHide("action");  // so the Force Quit window (Task Manager) is in view
        forceQuitMac();
        break;
    case ov::Item::Disconnect:
        requestDisconnect("overlay");
        break;
    default:
        break;
    }
}

// Viewer-only shortcuts (Ctrl+Alt+letter); the letter never reaches the Mac.
static bool viewerHotkey(WPARAM vk, const char* source) {
    switch (vk) {
    case 'O':
        if (overlayVisible()) overlayHide(source);
        else overlayShow(true, source, 0);
        return true;
    case 'M':
        toggleAudioMute(source);
        return true;
    case 'V':
        showVolumeWindow(gViewerHwnd, source);
        return true;
    default:
        return false;
    }
}

static bool isViewerHotkey(WPARAM vk) {
    return jl::keymap::isViewerHotkey(static_cast<uint32_t>(vk), heldModifiers());
}

static void overlaySetVolume(int pct) {
    if (pct == gAudioVolumePct) return;
    setAudioVolume(pct);
    syncVolumeWindows();
}

// Keys while the overlay is open for the keyboard.
static void overlayKey(WPARAM vk, bool repeat) {
    gOverlayHideAtMs = 0.0;
    switch (vk) {
    case VK_TAB:
        gOverlayFocus = ov::nextFocus(gOverlayFocus, physicalKeyDown(VK_SHIFT) ? -1 : 1);
        break;
    case VK_UP:
        gOverlayFocus = ov::nextFocus(gOverlayFocus, -1);
        break;
    case VK_DOWN:
        gOverlayFocus = ov::nextFocus(gOverlayFocus, 1);
        break;
    case VK_LEFT:
    case VK_RIGHT: {
        const int dir = vk == VK_RIGHT ? 1 : -1;
        if (gOverlayFocus == ov::Item::Volume) {
            overlaySetVolume(ov::volumeStep(gAudioVolumePct, dir));
            commitAudioVolume("overlay-key");
        } else {
            gOverlayFocus = ov::nextFocus(gOverlayFocus, dir);
        }
        break;
    }
    case VK_RETURN:
    case VK_SPACE:
        if (!repeat) overlayActivate(gOverlayFocus, "overlay-key");
        return;
    case VK_ESCAPE:
        overlayHide("escape");
        return;
    default:
        return;
    }
    overlayRefresh();
}

// WM_KEYDOWN / WM_SYSKEYDOWN on the viewer, before anything is forwarded.
// Returns true when the key belongs to the viewer and must not reach the Mac.
static bool overlayHandleKeyDown(WPARAM vk, LPARAM lParam) {
    const bool repeat = (lParam & (1LL << 30)) != 0;
    if (isViewerHotkey(vk)) {
        // The key-up is swallowed by the keymap. Ctrl and Alt were already
        // sent as plain modifier downs and are released normally.
        if (!repeat) viewerHotkey(vk, "shortcut");
        gKeys.suppressUntilUp(static_cast<uint32_t>(vk));
        return true;
    }
    if (!gOverlayKeyboard || !overlayVisible()) return false;
    switch (vk) {
    case VK_TAB:
    case VK_LEFT:
    case VK_RIGHT:
    case VK_UP:
    case VK_DOWN:
    case VK_RETURN:
    case VK_SPACE:
    case VK_ESCAPE:
        gOverlaySwallowUp.set(static_cast<size_t>(vk));
        overlayKey(vk, repeat);
        return true;
    default:
        return false;
    }
}

static RECT toRECT(const ov::Rect& r) { return RECT{r.left, r.top, r.right, r.bottom}; }

static void overlayFocusFrame(HDC dc, const RECT& r, UINT dpi) {
    HPEN pen = CreatePen(PS_INSIDEFRAME, std::max(1, ov::scale(2, dpi)),
                         jl::ui::accent().focusRing);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    const int radius = ov::scale(8, dpi);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

static void overlayText(HDC dc, const std::wstring& text, RECT r, HFONT font, COLORREF color,
                        UINT format) {
    HGDIOBJ old = SelectObject(dc, font);
    SetTextColor(dc, color);
    DrawTextW(dc, text.c_str(), -1, &r, format | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, old);
}

// Speaker drawn with GDI (no icon font): body, cone, then two waves or an X.
static void drawSpeaker(HDC dc, const RECT& r, bool muted, COLORREF color, UINT dpi) {
    const auto s = [dpi](int v) { return ov::scale(v, dpi); };
    const int cx = (r.left + r.right) / 2 - s(2);
    const int cy = (r.top + r.bottom) / 2;
    POINT body[6] = {{cx - s(7), cy - s(3)}, {cx - s(3), cy - s(3)}, {cx + s(2), cy - s(7)},
                     {cx + s(2), cy + s(7)}, {cx - s(3), cy + s(3)}, {cx - s(7), cy + s(3)}};
    SetDCBrushColor(dc, color);
    SetDCPenColor(dc, color);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(DC_BRUSH));
    HGDIOBJ oldPen = SelectObject(dc, GetStockObject(DC_PEN));
    Polygon(dc, body, 6);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    const int w = std::max(1, s(2));
    if (muted) {
        jl::ui::line(dc, cx + s(5), cy - s(4), cx + s(11), cy + s(4), color, w);
        jl::ui::line(dc, cx + s(11), cy - s(4), cx + s(5), cy + s(4), color, w);
        return;
    }
    HPEN pen = CreatePen(PS_SOLID, w, color);
    HGDIOBJ penWas = SelectObject(dc, pen);
    HGDIOBJ brushWas = SelectObject(dc, GetStockObject(NULL_BRUSH));
    for (int radius : {s(5), s(9)}) {
        const int ax = cx + s(2);
        Arc(dc, ax - radius, cy - radius, ax + radius, cy + radius, ax + radius, cy + radius,
            ax + radius, cy - radius);
    }
    SelectObject(dc, brushWas);
    SelectObject(dc, penWas);
    DeleteObject(pen);
}

static void overlayButton(HDC dc, const RECT& r, const wchar_t* text, ov::Item item,
                          COLORREF textColor, UINT dpi) {
    namespace c = jl::ui::color;
    const bool hot = gOverlayHot == item || gOverlayPressed == item;
    jl::ui::roundRect(dc, r, ov::scale(8, dpi), hot ? c::kSecondaryDown : c::kSecondary,
                      c::kBorder, 1);
    overlayText(dc, text, r, gOverlayTheme.text, textColor, DT_CENTER | DT_VCENTER);
}

static void paintOverlay(HWND hwnd) {
    namespace c = jl::ui::color;
    PAINTSTRUCT ps{};
    HDC wdc = BeginPaint(hwnd, &ps);
    RECT client{};
    GetClientRect(hwnd, &client);
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, std::max<LONG>(1, client.right),
                                         std::max<LONG>(1, client.bottom));
    HGDIOBJ oldBmp = SelectObject(dc, bmp);

    const UINT dpi = overlayDpi();
    if (gOverlayThemeDpi != dpi || !gOverlayTheme.text) {
        gOverlayTheme.build(hwnd, 9);
        gOverlayThemeDpi = dpi;
    }
    const auto& t = gOverlayTheme;
    const auto& a = jl::ui::accent();
    const auto s = [dpi](int v) { return ov::scale(v, dpi); };
    const ov::Layout l = ov::layoutFor(dpi);
    SetBkMode(dc, TRANSPARENT);

    jl::ui::fillRect(dc, client, c::kBody);
    jl::ui::roundRect(dc, client, s(12), c::kBody, c::kBorder, 1);

    // Status: accent dot, "Connected", and the Mac's address.
    const RECT st = toRECT(l.status);
    const int mid = (st.top + st.bottom) / 2;
    const int dot = s(8);
    const RECT dotR{st.left, mid - s(10) - dot / 2, st.left + dot, mid - s(10) - dot / 2 + dot};
    jl::ui::ellipse(dc, dotR, a.accent, a.accent);
    overlayText(dc, L"Connected", RECT{st.left + dot + s(8), st.top, st.right, mid}, t.label,
                c::kText, DT_LEFT | DT_VCENTER);
    const std::wstring host = gSessionHostLabel.empty()
        ? std::wstring(hostNoun()) : std::wstring(hostNoun()) + L" " + wideFromAscii(gSessionHostLabel);
    overlayText(dc, host, RECT{st.left, mid, st.right, st.bottom}, t.smallText, c::kMuted,
                DT_LEFT | DT_VCENTER);

    for (int x : {l.sep1, l.sep2}) {
        jl::ui::fillRect(dc, RECT{x, l.bar.top + s(12), x + std::max(1, s(1)),
                                  l.bar.bottom - s(12)}, c::kBorder);
    }

    // Mute.
    const RECT mute = toRECT(l.mute);
    jl::ui::roundRect(dc, mute, s(8),
                      gOverlayHot == ov::Item::Mute || gOverlayPressed == ov::Item::Mute
                          ? c::kSecondaryDown : c::kSecondary,
                      c::kBorder, 1);
    drawSpeaker(dc, mute, gAudioMuted, gAudioMuted ? c::kError : c::kText, dpi);

    // Volume label and slider.
    const RECT vl = toRECT(l.volumeLabel);
    const int vmid = (vl.top + vl.bottom) / 2;
    overlayText(dc, L"Volume", RECT{vl.left, vl.top, vl.right, vmid}, t.smallText, c::kMuted,
                DT_LEFT | DT_VCENTER);
    overlayText(dc, gAudioMuted ? std::wstring(L"Muted") : std::to_wstring(gAudioVolumePct) + L"%",
                RECT{vl.left, vmid, vl.right, vl.bottom}, t.label,
                gAudioMuted ? c::kMuted : c::kText, DT_LEFT | DT_VCENTER);
    const RECT sl = toRECT(l.slider);
    const int scy = (sl.top + sl.bottom) / 2;
    const int th = std::max(2, s(4));
    const int r = ov::sliderKnobRadius(dpi);
    const int knobX = ov::sliderKnobX(l.slider, gAudioVolumePct, dpi);
    const COLORREF fill = gAudioMuted ? c::kDisabled : a.accent;
    jl::ui::roundRect(dc, RECT{sl.left + r, scy - th / 2, sl.right - r, scy - th / 2 + th}, th,
                      c::kBorder, c::kBorder);
    if (knobX > sl.left + r) {
        jl::ui::roundRect(dc, RECT{sl.left + r, scy - th / 2, knobX, scy - th / 2 + th}, th,
                          fill, fill);
    }
    jl::ui::ellipse(dc, RECT{knobX - r, scy - r, knobX + r, scy + r}, fill,
                    gOverlayHot == ov::Item::Volume || gOverlayDragging ? c::kText : fill);

    overlayButton(dc, toRECT(l.info), L"Info", ov::Item::Info, c::kText, dpi);
    overlayButton(dc, toRECT(l.settings), L"Settings", ov::Item::Settings, c::kText, dpi);
    overlayButton(dc, toRECT(l.files), L"Files", ov::Item::Files, c::kText, dpi);
    overlayButton(dc, toRECT(l.forceQuit), gHostWindows ? L"Task Manager" : L"Force Quit", ov::Item::ForceQuit,
                  c::kText, dpi);
    overlayButton(dc, toRECT(l.disconnect), L"Disconnect", ov::Item::Disconnect, c::kError, dpi);

    if (gOverlayKeyboard) {
        RECT f{};
        switch (gOverlayFocus) {
        case ov::Item::Mute: f = mute; break;
        case ov::Item::Volume: f = RECT{vl.left - s(4), vl.top, sl.right + s(2), sl.bottom}; break;
        case ov::Item::Info: f = toRECT(l.info); break;
        case ov::Item::Settings: f = toRECT(l.settings); break;
        case ov::Item::Files: f = toRECT(l.files); break;
        case ov::Item::ForceQuit: f = toRECT(l.forceQuit); break;
        case ov::Item::Disconnect: f = toRECT(l.disconnect); break;
        default: break;
        }
        if (f.right > f.left) overlayFocusFrame(dc, f, dpi);
    }

    jl::ui::fillRect(dc, RECT{l.hint.left, l.bar.bottom - 1, l.hint.right, l.bar.bottom},
                     c::kBorder);
    // The hovered (or keyboard-focused) item's tooltip replaces the hint.
    const wchar_t* tip = ov::tooltipFor(gOverlayHot, gHostWindows);
    if (!tip && gOverlayKeyboard) tip = ov::tooltipFor(gOverlayFocus, gHostWindows);
    // Host in transition mode (design §8): the idle hint becomes a yellow
    // warning that anyone on the allowed IP can connect without a password.
    const auto authNow = jl::auth::current();
    if (!tip && authNow && authNow->transition()) {
        overlayText(dc, gHostWindows ? L"No connection password set on this PC (IP check only)"
                                     : L"No connection password set on this Mac (IP check only)",
                    toRECT(l.hint), t.smallText, c::kWarning, DT_LEFT | DT_VCENTER);
    } else {
        overlayText(dc,
                    tip ? tip
                    : gOverlayKeyboard
                        ? L"Tab or arrows to move \u00b7 Enter to choose \u00b7 Esc to close"
                        : L"Ctrl+Alt+O, or hold the pointer bottom-left for 2 s",
                    toRECT(l.hint), t.smallText, c::kMuted, DT_LEFT | DT_VCENTER);
    }

    BitBlt(wdc, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const int x = static_cast<short>(LOWORD(lParam));
    const int y = static_cast<short>(HIWORD(lParam));
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;  // the viewer keeps the keyboard
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintOverlay(hwnd);
        return 0;
    case WM_MOUSEMOVE: {
        if (!gOverlayTracking) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            gOverlayTracking = TrackMouseEvent(&tme) != FALSE;
        }
        gOverlayHideAtMs = 0.0;
        const UINT dpi = overlayDpi();
        if (gOverlayDragging) {
            overlaySetVolume(ov::sliderValueAt(ov::layoutFor(dpi).slider, x, dpi));
            return 0;
        }
        const ov::Item hot = ov::hitTest(ov::layoutFor(dpi), x, y);
        if (hot != gOverlayHot) {
            gOverlayHot = hot;
            overlayRefresh();
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        gOverlayTracking = false;
        if (gOverlayHot != ov::Item::None) {
            gOverlayHot = ov::Item::None;
            overlayRefresh();
        }
        return 0;
    case WM_LBUTTONDOWN: {
        const UINT dpi = overlayDpi();
        const ov::Layout l = ov::layoutFor(dpi);
        gOverlayPressed = ov::hitTest(l, x, y);
        if (gOverlayPressed == ov::Item::None) return 0;
        SetCapture(hwnd);
        if (gOverlayPressed == ov::Item::Volume) {
            gOverlayDragging = true;
            overlaySetVolume(ov::sliderValueAt(l.slider, x, dpi));
        }
        overlayRefresh();
        return 0;
    }
    case WM_LBUTTONUP: {
        const ov::Item pressed = gOverlayPressed;
        gOverlayPressed = ov::Item::None;
        if (gOverlayDragging) {
            gOverlayDragging = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            commitAudioVolume("overlay");
            overlayRefresh();
            return 0;
        }
        if (GetCapture() == hwnd) ReleaseCapture();
        if (pressed != ov::Item::None && pressed == ov::hitTest(ov::layoutFor(overlayDpi()), x, y)) {
            overlayActivate(pressed, "overlay-click");
        }
        overlayRefresh();
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (gOverlayDragging) {
            gOverlayDragging = false;
            commitAudioVolume("overlay");
        }
        gOverlayPressed = ov::Item::None;
        overlayRefresh();
        return 0;
    case WM_DESTROY:
        if (gOverlay == hwnd) {
            gOverlay = nullptr;
            gOverlayTip = nullptr;
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void overlayCreate(HWND viewer) {
    if (gOverlay || !viewer) return;
    HINSTANCE hi = GetModuleHandleW(nullptr);
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = OverlayWndProc;
        wc.hInstance = hi;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"JerislinkOverlay";
        registered = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
    gOverlay = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
                               L"JerislinkOverlay",
                               L"JerisLink controls", WS_POPUP, 0, 0, 1, 1, viewer, nullptr, hi,
                               nullptr);
    if (!gOverlay) {
        logLine("overlay.create_failed error=" + std::to_string(GetLastError()));
        return;
    }
    // Whole-window alpha: GDI painting stays as it is (no per-pixel alpha).
    if (!SetLayeredWindowAttributes(gOverlay, 0, ov::kSessionUiAlpha, LWA_ALPHA)) {
        logLine("overlay.alpha_failed error=" + std::to_string(GetLastError()));
    }
    // Rounded on Windows 11; Windows 10 keeps square corners.
    DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    DwmSetWindowAttribute(gOverlay, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    ensureAudioVolumeLoaded();
    // Hover tooltip on Force Quit. Not activating, owned by the overlay (gone
    // with it); TTF_SUBCLASS relays the overlay's mouse moves to it.
    gOverlayTip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                                  WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT,
                                  CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, gOverlay, nullptr,
                                  hi, nullptr);
    if (gOverlayTip) {
        TTTOOLINFOW ti{};
        ti.cbSize = sizeof(ti);
        ti.uFlags = TTF_SUBCLASS;
        ti.hwnd = gOverlay;
        ti.uId = 1;
        ti.lpszText = const_cast<wchar_t*>(ov::tooltipFor(ov::Item::ForceQuit, gHostWindows));
        SendMessageW(gOverlayTip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    } else {
        logLine("overlay.tooltip_failed error=" + std::to_string(GetLastError()));
    }
    gOverlayFocus = ov::Item::Mute;
    gOverlayDwell.reset();
    gOverlaySwallowUp.reset();
    overlayReposition();
    logLine("overlay.created");
}

static void overlayDestroy() {
    if (gOverlay && IsWindow(gOverlay)) DestroyWindow(gOverlay);
    gOverlay = nullptr;
    gOverlayTip = nullptr;  // owned by the overlay, destroyed with it
    gOverlayKeyboard = false;
    gOverlayDragging = false;
    gOverlayTracking = false;
    gOverlayHot = ov::Item::None;
    gOverlayPressed = ov::Item::None;
    gOverlaySwallowUp.reset();
}

// ---- Waiting card -----------------------------------------------------------
//
// Until the first picture is on screen, a card in the middle of the viewer
// says what it waits for: the host to answer, that the host cannot be
// reached (at once when the start-up exchange failed, else after
// vw::kUnreachableAfterMs), or the first picture once the host answered.
// The video presenter owns the client area, so this is a layered,
// non-activating, click-through popup owned by the viewer, drawn with GDI
// like the overlay. It goes for good with the first presented frame.

static HWND gWaitCard = nullptr;

static const wchar_t* waitDetail() {
    switch (gWaitStatus) {
    case vw::WaitStatus::connecting: return L"Waiting for the JerisLink host to answer.";
    case vw::WaitStatus::unreachable:
        return L"Check that the JerisLink host is running on that computer and that this PC can "
               L"reach it (Tailscale on, same tailnet). Still trying\u2026";
    case vw::WaitStatus::waiting_picture: return L"The host answered; the first picture is on its way.";
    default: return L"";
    }
}

static void waitCardReposition() {
    if (!gWaitCard || !gViewerHwnd || IsIconic(gViewerHwnd)) return;
    const UINT dpi = jl::ui::windowDpi(gViewerHwnd);
    RECT c{};
    GetClientRect(gViewerHwnd, &c);
    const int cw = c.right - c.left, ch = c.bottom - c.top;
    MapWindowPoints(gViewerHwnd, nullptr, reinterpret_cast<POINT*>(&c), 2);
    const int w = std::max(1, std::min(ov::scale(460, dpi), cw - ov::scale(32, dpi)));
    const int h = ov::scale(120, dpi);
    SetWindowPos(gWaitCard, nullptr, c.left + (cw - w) / 2, c.top + (ch - h) / 2, w, h,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    // Also after a restore: a card made while minimised was never shown.
    if (gWaitStatus != vw::WaitStatus::none && !IsWindowVisible(gWaitCard)) {
        ShowWindow(gWaitCard, SW_SHOWNOACTIVATE);
    }
}

static void paintWaitCard(HWND hwnd) {
    namespace c = jl::ui::color;
    PAINTSTRUCT ps{};
    HDC wdc = BeginPaint(hwnd, &ps);
    RECT client{};
    GetClientRect(hwnd, &client);
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, std::max<LONG>(1, client.right), std::max<LONG>(1, client.bottom));
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    const UINT dpi = jl::ui::windowDpi(hwnd);
    if (gOverlayThemeDpi != dpi || !gOverlayTheme.text) {
        gOverlayTheme.build(hwnd, 9);
        gOverlayThemeDpi = dpi;
    }
    SetBkMode(dc, TRANSPARENT);
    jl::ui::fillRect(dc, client, c::kBody);
    jl::ui::roundRect(dc, client, ov::scale(10, dpi), c::kBody, c::kBorder, 1);
    const int pad = ov::scale(16, dpi);
    RECT head{client.left + pad, client.top + pad, client.right - pad, client.top + pad + ov::scale(24, dpi)};
    const COLORREF fg = gWaitStatus == vw::WaitStatus::unreachable ? c::kError : c::kText;
    overlayText(dc, waitHeadline(), head, gOverlayTheme.label, fg, DT_LEFT | DT_VCENTER);
    RECT body{head.left, head.bottom + ov::scale(6, dpi), head.right, client.bottom - pad};
    HGDIOBJ oldFont = SelectObject(dc, gOverlayTheme.smallText);
    SetTextColor(dc, c::kMuted);
    DrawTextW(dc, waitDetail(), -1, &body, DT_LEFT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX);
    SelectObject(dc, oldFont);
    BitBlt(wdc, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK WaitCardWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_WINDOWPOSCHANGING: {
        // Owned by the viewer, so Windows shows it again when the viewer is
        // restored (see FileChipWndProc); never once the wait is over.
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        if (gWaitStatus == vw::WaitStatus::none && (wp->flags & SWP_SHOWWINDOW)) {
            wp->flags &= ~UINT(SWP_SHOWWINDOW);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintWaitCard(hwnd);
        return 0;
    case WM_DESTROY:
        if (gWaitCard == hwnd) gWaitCard = nullptr;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void waitCardCreate(HWND viewer) {
    if (gWaitCard || !viewer) return;
    HINSTANCE hi = GetModuleHandleW(nullptr);
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WaitCardWndProc;
        wc.hInstance = hi;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"JerislinkWaitCard";
        registered = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }
    gWaitCard = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                L"JerislinkWaitCard", L"JerisLink status", WS_POPUP, 0, 0, 1, 1, viewer,
                                nullptr, hi, nullptr);
    if (!gWaitCard) {
        logLine("viewer.wait_card_create_failed error=" + std::to_string(GetLastError()));
        return;
    }
    if (!SetLayeredWindowAttributes(gWaitCard, 0, 235, LWA_ALPHA)) {
        logLine("viewer.wait_card_alpha_failed error=" + std::to_string(GetLastError()));
    }
    DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    DwmSetWindowAttribute(gWaitCard, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
}

// A new viewer window: wait again.
static void waitStatusReset(const std::string& hostIp) {
    if (gWaitCard && IsWindow(gWaitCard)) DestroyWindow(gWaitCard);
    gWaitCard = nullptr;
    gWaitStatus = vw::WaitStatus::none;
    gWaitDone = false;
    gWaitHost = wideFromAscii(hostIp);
}

// UI thread, at start and every 250 ms until the first presented frame.
static void waitStatusTick(HWND viewer, uint64_t presentedFrames, bool controlUp, bool startupFailed,
                           double waitedMs) {
    if (gWaitDone) return;
    const vw::WaitStatus s = vw::waitStatusFor(presentedFrames, controlUp, startupFailed, waitedMs);
    if (s == vw::WaitStatus::none) gWaitDone = true;
    if (s == gWaitStatus) return;
    logLine(std::string("viewer.wait_status=") + vw::waitStatusName(s) + " was=" +
            vw::waitStatusName(gWaitStatus) + " waited_ms=" + std::to_string(static_cast<long long>(waitedMs)) +
            " frames=" + std::to_string(presentedFrames));
    gWaitStatus = s;
    if (s == vw::WaitStatus::none) {
        if (gWaitCard && IsWindow(gWaitCard)) DestroyWindow(gWaitCard);
        gWaitCard = nullptr;
    } else {
        waitCardCreate(viewer);
        if (gWaitCard) {
            InvalidateRect(gWaitCard, nullptr, FALSE);
            waitCardReposition();
        }
    }
    updateViewerTitle(viewer);
}

// ---- F2 Windows->Mac paste: Cmd+V hold, progress chip, disconnect confirm ----
//
// Cmd+V with files on the Windows clipboard (newer than the last upload)
// is held by gPasteGate while FileSession uploads them; the Mac pasteboard
// then holds the files and the held Cmd+V is sent (within 3 s), or the chip
// says "Ready, press Cmd+V again". H5: on a Windows host the same with
// Ctrl+V, the host's clipboard (CF_HDROP) and "Windows PC" in the texts
// (gHostWindows); Shift+Insert and right-click Paste are not held. The
// chip (top right, under the remote menu bar) shows progress with Cancel.
// X, Alt+F4 and overlay Disconnect ask first while an upload runs. Both
// windows are layered, non-activating popups drawn with GDI like the
// overlay: no modal loop on the UI thread.
// Nothing here logs file names.

namespace fu = jl::fileup;

// Notice: a one-line message about a Mac copy pasted here (F3 r2), shown
// even when Explorer covers the viewer.
// Receiving: a Finder "Send to JerisLink" push into Downloads\JerisLink (F5b).
enum class ChipMode { Hidden, Running, Pasted, Ready, Failed, Cancelled, Notice, Receiving };
static HWND gFileChip = nullptr;
static ChipMode gChipMode = ChipMode::Hidden;
static double gChipHideAtMs = 0.0;
static bool gChipCancelHot = false;
static uint64_t gChipPastedFiles = 0;
static std::wstring gChipNotice;
static bool gChipNoticeError = false;
static DWORD gLastUploadClipSeq = 0;  // clipboard sequence of the last good upload
static DWORD gPendingClipSeq = 0;
static std::vector<std::wstring> gPendingRoots;
static const char* gConfirmSource = "close";
static fu::ConfirmKeys gConfirmKeys;
static int gConfirmHot = -1;  // 0 keep, 1 disconnect
static bool gConfirmKeyboard = false;
static bool gFileUiSample = false;  // UI snapshot: made-up progress, no session
static constexpr UINT_PTR kFileChipTimer = 1;

static FileSession::UploadProgress currentUpload() {
    if (gFileUiSample) {
        FileSession::UploadProgress p;
        p.state = FileSession::UploadState::Running;
        p.files = 3;
        p.filesDone = 1;
        p.total = 4000000000ull;
        p.committed = 1200000000ull;
        p.bytesPerSec = 85000000ull;
        return p;
    }
    return gFileSession ? gFileSession->uploadProgress() : FileSession::UploadProgress{};
}

static bool fileTransferRunning() {
    return gFileUiSample || (gFileSession && gFileSession->uploadRunning()) ||
           (gFilePullSession && (gFilePullSession->pullRunning() || gFilePullSession->pushRunning()));
}

static uint32_t readFileTransferMaxMbps() {
    DWORD v = fu::kDefaultMaxMbps;
    DWORD size = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, kJerislinkSettingsKey, L"FileTransferMaxMbps", RRF_RT_REG_DWORD,
                     nullptr, &v, &size) != ERROR_SUCCESS) {
        return fu::kDefaultMaxMbps;
    }
    return std::min<DWORD>(v, 10000);
}

// Asked by the gate only when a Cmd+V is about to go out. Reads the copied
// paths (CF_HDROP) now, so a clipboard that cannot be opened lets the key
// pass through instead of eating it. True even while a transfer runs: the
// gate then asks pasteBusy() and refuses, instead of letting the Mac paste
// whatever stale thing its pasteboard holds.
static bool pasteEligible() {
    if (!gFileSession || !gFileSession->canReceiveUploads()) return false;
    if (!IsClipboardFormatAvailable(CF_HDROP)) return false;
    const DWORD seq = GetClipboardSequenceNumber();
    if (seq == gLastUploadClipSeq) return false;
    if (!OpenClipboard(gViewerHwnd)) return false;
    std::vector<std::wstring> roots;
    if (HANDLE h = GetClipboardData(CF_HDROP)) {
        HDROP drop = static_cast<HDROP>(h);
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            const UINT len = DragQueryFileW(drop, i, nullptr, 0);
            if (len == 0) continue;
            std::wstring path(len + 1, L'\0');
            if (DragQueryFileW(drop, i, path.data(), len + 1) == len) {
                path.resize(len);
                roots.push_back(std::move(path));
            }
        }
    }
    CloseClipboard();
    if (roots.empty()) return false;
    gPendingRoots = std::move(roots);
    gPendingClipSeq = seq;
    return true;
}

// Any transfer at all: a paste or Send to upload, or a Mac->Windows pull.
static bool pasteBusy() { return fileTransferRunning(); }

// Asked by the gate for a new Cmd+V while a file paste upload is held:
// something other than files (text) was copied since that Cmd+V. The key then
// goes to the Mac, whose pasteboard already holds that text (clipboard sync
// runs during the upload), instead of being eaten until the upload ends.
static bool pasteTextWhileHeld() {
    if (GetClipboardSequenceNumber() == gPendingClipSeq) return false;
    if (IsClipboardFormatAvailable(CF_HDROP)) return false;
    logLine("file.paste=text_passed_while_held");
    return true;
}

static UINT fileUiDpi() { return jl::ui::windowDpi(gViewerHwnd); }

struct ChipLayout {
    int width = 0, height = 0;
    RECT text{}, cancel{};
};

static ChipLayout chipLayout(UINT dpi) {
    const auto s = [dpi](int v) { return ov::scale(v, dpi); };
    ChipLayout l;
    l.width = s(gChipMode == ChipMode::Notice ? 500 : 360);
    l.height = s(36);
    const bool cancel = gChipMode == ChipMode::Running || gChipMode == ChipMode::Receiving;
    l.cancel = cancel ? RECT{l.width - s(84), s(5), l.width - s(6), l.height - s(5)} : RECT{0, 0, 0, 0};
    l.text = RECT{s(12), 0, cancel ? l.cancel.left - s(8) : l.width - s(12), l.height};
    return l;
}

static std::wstring chipLabel() {
    switch (gChipMode) {
    case ChipMode::Running: {
        const auto p = currentUpload();
        return utf8ToWide(fu::chipText(p.files, p.committed, p.total, p.bytesPerSec));
    }
    case ChipMode::Pasted: return utf8ToWide(fu::pastedText(gChipPastedFiles, gHostWindows));
    case ChipMode::Ready: return utf8ToWide(fu::pasteReadyText(gHostWindows));
    case ChipMode::Failed: return utf8ToWide(fu::pasteFailedText(gHostWindows));
    case ChipMode::Cancelled: return L"Upload cancelled";
    case ChipMode::Notice: return gChipNotice;
    case ChipMode::Receiving: {
        const auto q = gFilePullSession ? gFilePullSession->pushProgress() : jl::filepush::Progress{};
        return utf8ToWide(fu::chipTextReceive(q.files, q.received, q.total, gHostWindows));
    }
    default: return L"";
    }
}

// A Mac-copy notice while the viewer is minimised or not in front.
static bool fileChipFloats() {
    if (gChipMode != ChipMode::Notice || !gViewerHwnd) return false;
    return IsIconic(gViewerHwnd) || GetForegroundWindow() != gViewerHwnd;
}

static void filePanelPlace();  // F4, below

static void fileUiReposition() {
    if (!gViewerHwnd) return;
    const UINT dpi = fileUiDpi();
    RECT c{};
    GetClientRect(gViewerHwnd, &c);
    const int cw = c.right - c.left, ch = c.bottom - c.top;
    MapWindowPoints(gViewerHwnd, nullptr, reinterpret_cast<POINT*>(&c), 2);
    if (gFileChip) {
        const ChipLayout l = chipLayout(dpi);
        if (fileChipFloats()) {
            // Explorer (or anything) is in front of the viewer: show the
            // notice on top, bottom right of the screen the mouse is on.
            POINT pt{};
            GetCursorPos(&pt);
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
            const int gap = ov::scale(16, dpi);
            SetWindowPos(gFileChip, HWND_TOPMOST, mi.rcWork.right - l.width - gap, mi.rcWork.bottom - l.height - gap,
                         l.width, l.height, SWP_NOACTIVATE);
        } else {
            const int top = ov::overlayTopOffset(cw, ch, gRemoteWidth, gRemoteHeight, ov::scale(ov::kMenuBarGap, dpi));
            SetWindowPos(gFileChip, HWND_NOTOPMOST, c.right - l.width - ov::scale(16, dpi), c.top + top, l.width,
                         l.height, SWP_NOACTIVATE);
        }
        // Restored after a transfer began while minimised: bring the chip up.
        if (!IsWindowVisible(gFileChip) &&
            jl::filepanel::chipOnScreen(gChipMode != ChipMode::Hidden, IsIconic(gViewerHwnd) != FALSE,
                                        fileChipFloats())) {
            ShowWindow(gFileChip, SW_SHOWNOACTIVATE);
        }
    }
    filePanelPlace();
    if (gFileConfirm) {
        const int w = ov::scale(460, dpi), h = ov::scale(200, dpi);
        SetWindowPos(gFileConfirm, HWND_TOP, c.left + (cw - w) / 2, c.top + (ch - h) / 2, w, h, SWP_NOACTIVATE);
    }
}

static void paintFileChip(HWND hwnd) {
    namespace c = jl::ui::color;
    PAINTSTRUCT ps{};
    HDC wdc = BeginPaint(hwnd, &ps);
    RECT client{};
    GetClientRect(hwnd, &client);
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, std::max<LONG>(1, client.right), std::max<LONG>(1, client.bottom));
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    const UINT dpi = fileUiDpi();
    if (gOverlayThemeDpi != dpi || !gOverlayTheme.text) {
        gOverlayTheme.build(hwnd, 9);
        gOverlayThemeDpi = dpi;
    }
    SetBkMode(dc, TRANSPARENT);
    jl::ui::fillRect(dc, client, c::kBody);
    jl::ui::roundRect(dc, client, ov::scale(10, dpi), c::kBody, c::kBorder, 1);
    const ChipLayout l = chipLayout(dpi);
    const COLORREF fg =
        gChipMode == ChipMode::Failed || (gChipMode == ChipMode::Notice && gChipNoticeError) ? c::kError : c::kText;
    overlayText(dc, chipLabel(), l.text, gOverlayTheme.label, fg, DT_LEFT | DT_VCENTER);
    if (gChipMode == ChipMode::Running || gChipMode == ChipMode::Receiving) {
        jl::ui::roundRect(dc, l.cancel, ov::scale(8, dpi), gChipCancelHot ? c::kSecondaryDown : c::kSecondary,
                          c::kBorder, 1);
        overlayText(dc, L"Cancel", l.cancel, gOverlayTheme.text, c::kText, DT_CENTER | DT_VCENTER);
    }
    BitBlt(wdc, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    EndPaint(hwnd, &ps);
}

static void fileChipHide() {
    gChipMode = ChipMode::Hidden;
    gChipHideAtMs = 0.0;
    if (gFileChip) ShowWindow(gFileChip, SW_HIDE);
    filePanelPlace();
}

static void fileConfirmHide();

static void fileChipTick() {
    if ((gChipMode == ChipMode::Running || gChipMode == ChipMode::Receiving) && gFileChip)
        InvalidateRect(gFileChip, nullptr, FALSE);
    // A notice follows the viewer coming to the front or going behind.
    if (gChipMode == ChipMode::Notice && gFileChip) fileUiReposition();
    if (fileConfirmVisible()) InvalidateRect(gFileConfirm, nullptr, FALSE);
    if (gChipHideAtMs > 0.0 && steadyMsNow() >= gChipHideAtMs) fileChipHide();
    // Belt and braces for the guard in FileChipWndProc: a Hidden chip that
    // is on screen anyway goes away within one tick.
    if (gChipMode == ChipMode::Hidden && gFileChip && IsWindowVisible(gFileChip)) {
        ShowWindow(gFileChip, SW_HIDE);
        logLine("file.chip_stray_hidden");
    }
}

static LRESULT CALLBACK FileChipWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_WINDOWPOSCHANGING: {
        // F5b r3 (hand test: an empty chip stayed under the Mac menu bar).
        // The chip is owned by the viewer, so Windows itself shows it again
        // when the viewer is restored (SW_PARENTOPENING), even after
        // fileChipHide(); with no transfer its label is "". Nothing may
        // show it while it is Hidden: fileChipShow() sets the mode first.
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        if (gChipMode == ChipMode::Hidden && (wp->flags & SWP_SHOWWINDOW)) {
            wp->flags &= ~UINT(SWP_SHOWWINDOW);
            logLine("file.chip_show_blocked");
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintFileChip(hwnd);
        return 0;
    case WM_TIMER:
        if (wParam == kFileChipTimer) fileChipTick();
        return 0;
    case WM_MOUSEMOVE: {
        const ChipLayout l = chipLayout(fileUiDpi());
        const bool hot = (gChipMode == ChipMode::Running || gChipMode == ChipMode::Receiving) && PtInRect(&l.cancel, pt);
        if (hot != gChipCancelHot) {
            gChipCancelHot = hot;
            if (hot) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        gChipCancelHot = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP: {
        const ChipLayout l = chipLayout(fileUiDpi());
        if (gChipMode == ChipMode::Running && PtInRect(&l.cancel, pt) && gFileSession) {
            gFileSession->cancelUpload();
            logLine("file.upload_cancel source=chip");
        } else if (gChipMode == ChipMode::Receiving && PtInRect(&l.cancel, pt) && gFilePullSession) {
            gFilePullSession->cancelPush();
            logLine("file.push_cancel source=chip");
        } else if ((gChipMode == ChipMode::Running || gChipMode == ChipMode::Receiving) && PtInRect(&l.text, pt)) {
            filePanelToggle("chip");  // F4: the chip opens the Files panel
        }
        return 0;
    }
    case WM_DESTROY:
        KillTimer(hwnd, kFileChipTimer);
        if (gFileChip == hwnd) gFileChip = nullptr;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static HWND createFilePopup(const wchar_t* cls, WNDPROC proc, const wchar_t* title) {
    if (!gViewerHwnd) return nullptr;
    HINSTANCE hi = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = hi;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = cls;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return nullptr;
    HWND w = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, cls, title, WS_POPUP,
                             0, 0, 1, 1, gViewerHwnd, nullptr, hi, nullptr);
    if (!w) {
        logLine("file.ui_create_failed error=" + std::to_string(GetLastError()));
        return nullptr;
    }
    SetLayeredWindowAttributes(w, 0, ov::kSessionUiAlpha, LWA_ALPHA);
    DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    DwmSetWindowAttribute(w, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    return w;
}

static void fileChipShow(ChipMode mode, double hideAfterMs) {
    if (!gFileChip) {
        gFileChip = createFilePopup(L"JerislinkFileChip", FileChipWndProc, L"JerisLink file transfer");
        if (!gFileChip) return;
        SetTimer(gFileChip, kFileChipTimer, 250, nullptr);
    }
    gChipMode = mode;
    gChipCancelHot = false;
    gChipHideAtMs = hideAfterMs > 0 ? steadyMsNow() + hideAfterMs : 0.0;
    fileUiReposition();
    if (gViewerHwnd && jl::filepanel::chipOnScreen(true, IsIconic(gViewerHwnd) != FALSE, fileChipFloats())) {
        ShowWindow(gFileChip, SW_SHOWNOACTIVATE);
    }
    filePanelPlace();  // now that the chip is up, keep the panel clear of it
    InvalidateRect(gFileChip, nullptr, FALSE);
}

// F5b: a Finder "Send to JerisLink" push started or ended. An upload's
// chip keeps the chip; the Files panel still shows the push.
static void onFilePushNotice(FileSession::PullNotice kind) {
    using N = FileSession::PullNotice;
    if (gChipMode == ChipMode::Running || !gFilePullSession) return;
    const auto q = gFilePullSession->pushProgress();
    switch (kind) {
    case N::PushStarted:
        fileChipShow(ChipMode::Receiving, 0);
        return;
    case N::PushDone:
        gChipNotice = utf8ToWide(fu::receivedText(q.lastFiles));
        gChipNoticeError = false;
        break;
    case N::PushCancelled:
        gChipNotice = std::wstring(L"Receiving from the ") + hostNoun() + L" cancelled";
        gChipNoticeError = false;
        break;
    case N::PushFailed:
        gChipNotice = utf8ToWide(fu::receiveFailedText(gHostWindows));
        gChipNoticeError = true;
        break;
    default: return;
    }
    fileChipShow(ChipMode::Notice, kind == N::PushFailed ? 8000 : 5000);
}

// The pull session saw something about a Mac copy the user must know (F3 r2).
static void onFilePullNotice(WPARAM kind) {
    using N = FileSession::PullNotice;
    if (static_cast<N>(kind) == N::PasteBusy) {
        pasteRefusedFinder();  // shown over a running upload's chip, like a refused file paste
        return;
    }
    if (static_cast<N>(kind) >= N::PushStarted) {
        onFilePushNotice(static_cast<N>(kind));
        return;
    }
    // An upload's own chip wins; its result follows shortly anyway.
    if (gChipMode == ChipMode::Running) return;
    switch (static_cast<N>(kind)) {
    case N::MacPermission:
        gChipNotice = L"Mac blocked file access \u2014 click Allow on the Mac and copy again";
        logLine("file.pull_notice=mac_permission");
        break;
    case N::PullFailed:
        gChipNotice = utf8ToWide(fu::pullFailedText(gHostWindows));
        logLine("file.pull_notice=failed");
        break;
    case N::NotOffered:
        gChipNotice = gHostWindows ? L"This copy from the Windows PC can't be pasted here"
                                   : L"This Mac copy can't be pasted on Windows";
        logLine("file.pull_notice=not_offered");
        break;
    default: return;
    }
    gChipNoticeError = true;
    fileChipShow(ChipMode::Notice, 8000);
}

static void startPasteUpload() {
    std::vector<std::wstring> roots = std::move(gPendingRoots);
    gPendingRoots.clear();
    if (!gFileSession || !gFileSession->startUpload(std::move(roots), readFileTransferMaxMbps())) {
        gPasteGate.finish(false, steadyMsNow());
        logLine("file.paste=not_started");
        return;
    }
    logLine("file.paste=held");
    fileChipShow(ChipMode::Running, 0);
}

// ---- disconnect confirm ----

struct ConfirmLayout {
    RECT title{}, body{}, keep{}, disconnect{};
};

static ConfirmLayout confirmLayout(UINT dpi, const RECT& client) {
    const auto s = [dpi](int v) { return ov::scale(v, dpi); };
    ConfirmLayout l;
    l.title = RECT{s(20), s(16), client.right - s(20), s(40)};
    l.body = RECT{s(20), s(46), client.right - s(20), client.bottom - s(60)};
    const int bh = s(32), by = client.bottom - s(16) - bh;
    l.disconnect = RECT{client.right - s(20) - s(190), by, client.right - s(20), by + bh};
    l.keep = RECT{l.disconnect.left - s(10) - s(160), by, l.disconnect.left - s(10), by + bh};
    return l;
}

static void paintFileConfirm(HWND hwnd) {
    namespace c = jl::ui::color;
    PAINTSTRUCT ps{};
    HDC wdc = BeginPaint(hwnd, &ps);
    RECT client{};
    GetClientRect(hwnd, &client);
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, std::max<LONG>(1, client.right), std::max<LONG>(1, client.bottom));
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    const UINT dpi = fileUiDpi();
    if (gOverlayThemeDpi != dpi || !gOverlayTheme.text) {
        gOverlayTheme.build(hwnd, 9);
        gOverlayThemeDpi = dpi;
    }
    const auto& t = gOverlayTheme;
    SetBkMode(dc, TRANSPARENT);
    jl::ui::fillRect(dc, client, c::kBody);
    jl::ui::roundRect(dc, client, ov::scale(12, dpi), c::kBody, c::kBorder, 1);
    const ConfirmLayout l = confirmLayout(dpi, client);
    overlayText(dc, utf8ToWide(fu::confirmTitle()), l.title, t.label, c::kText, DT_LEFT | DT_VCENTER);
    const auto p = currentUpload();
    // Explorer pasting Mac files into this PC, with no upload running (F3).
    const bool uploading = gFileSession && gFileSession->uploadRunning();
    const bool pulling = !uploading && gFilePullSession && gFilePullSession->pullRunning();
    // F5b: a Finder push is all that runs.
    const bool pushing = !uploading && !pulling && gFilePullSession && gFilePullSession->pushRunning();
    {
        RECT body = l.body;
        HGDIOBJ old = SelectObject(dc, t.text);
        SetTextColor(dc, c::kMuted);
        std::string bodyText;
        if (pulling) {
            const auto q = gFilePullSession->pullProgress();
            bodyText = fu::confirmBodyPull(q.files > q.filesDone ? q.files - q.filesDone : 0, q.received, q.total);
        } else if (pushing) {
            const auto q = gFilePullSession->pushProgress();
            bodyText = fu::confirmBodyPush(q.files > q.filesDone ? q.files - q.filesDone : 0, q.received, q.total,
                                           gHostWindows);
        } else {
            const uint64_t left = p.files > p.filesDone ? p.files - p.filesDone : 0;
            bodyText = fu::confirmBody(left, p.committed, p.total, gHostWindows);
        }
        const std::wstring text = utf8ToWide(bodyText);
        DrawTextW(dc, text.c_str(), -1, &body, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
    }
    const bool focusKeep = gConfirmKeys.focus() == fu::ConfirmKeys::Button::Keep;
    jl::ui::roundRect(dc, l.keep, ov::scale(8, dpi), gConfirmHot == 0 ? c::kSecondaryDown : c::kSecondary,
                      c::kBorder, 1);
    overlayText(dc, L"Keep transferring", l.keep, t.text, c::kText, DT_CENTER | DT_VCENTER);
    jl::ui::roundRect(dc, l.disconnect, ov::scale(8, dpi), gConfirmHot == 1 ? c::kSecondaryDown : c::kSecondary,
                      c::kBorder, 1);
    overlayText(dc, pulling || pushing ? L"Disconnect" : L"Disconnect and remove", l.disconnect, t.text, c::kError,
                DT_CENTER | DT_VCENTER);
    // Keep shows as the default; the ring follows Tab.
    overlayFocusFrame(dc, focusKeep ? l.keep : l.disconnect, dpi);
    BitBlt(wdc, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    EndPaint(hwnd, &ps);
}

static void closeViewerNow(HWND hwnd) {
    gWindowClosed = true;
    releaseRemoteButtons("close");
    releaseRemoteModifiers();
    DestroyWindow(hwnd);
}

static void fileConfirmHide() {
    if (gFileConfirm) ShowWindow(gFileConfirm, SW_HIDE);
    gConfirmHot = -1;
}

static void fileConfirmChoose(fu::ConfirmKeys::Action action) {
    if (action == fu::ConfirmKeys::Action::None) return;
    fileConfirmHide();
    if (action == fu::ConfirmKeys::Action::Keep) {
        logLine(std::string("file.disconnect_confirm=kept source=") + gConfirmSource);
        return;
    }
    logLine(std::string("file.disconnect_confirm=disconnected source=") + gConfirmSource);
    // The session teardown stops FileSession, which sends CANCEL: the Mac
    // removes the unfinished files.
    if (gFileSession) gFileSession->cancelUpload();
    if (std::strcmp(gConfirmSource, "overlay") == 0) disconnectNow("overlay");
    else if (gViewerHwnd) closeViewerNow(gViewerHwnd);
}

static LRESULT CALLBACK FileConfirmWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
    auto hit = [&]() -> int {
        RECT client{};
        GetClientRect(hwnd, &client);
        const ConfirmLayout l = confirmLayout(fileUiDpi(), client);
        if (PtInRect(&l.keep, pt)) return 0;
        if (PtInRect(&l.disconnect, pt)) return 1;
        return -1;
    };
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;  // keys keep going to the viewer, which routes them here
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintFileConfirm(hwnd);
        return 0;
    case WM_MOUSEMOVE: {
        const int h = hit();
        if (h != gConfirmHot) {
            gConfirmHot = h;
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        gConfirmHot = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP: {
        const int h = hit();
        if (h == 0) fileConfirmChoose(fu::ConfirmKeys::Action::Keep);
        else if (h == 1) fileConfirmChoose(fu::ConfirmKeys::Action::Disconnect);
        return 0;
    }
    case WM_DESTROY:
        if (gFileConfirm == hwnd) gFileConfirm = nullptr;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void fileConfirmShow(const char* source) {
    if (!gFileConfirm) {
        gFileConfirm = createFilePopup(L"JerislinkFileConfirm", FileConfirmWndProc, L"File transfer in progress");
        if (!gFileConfirm) return;
    }
    gConfirmSource = source;
    gConfirmKeys.reset();
    gConfirmHot = -1;
    // Nothing goes to the Mac while it is open: lift what is held there now.
    resetKeyboardHookState();
    gKeys.reset();
    releaseRemoteButtons("file_confirm");
    releaseRemoteModifiers();
    if (GetCapture() == gViewerHwnd) ReleaseCapture();
    fileUiReposition();
    if (gViewerHwnd && IsIconic(gViewerHwnd)) ShowWindow(gViewerHwnd, SW_RESTORE);
    ShowWindow(gFileConfirm, SW_SHOWNOACTIVATE);
    InvalidateRect(gFileConfirm, nullptr, FALSE);
    logLine(std::string("file.disconnect_confirm=shown source=") + source);
}

// WM_KEYDOWN / WM_SYSKEYDOWN while the confirm is open. Every key stays here.
static void fileConfirmKey(WPARAM vk, LPARAM lParam) {
    if (vk < 256) gOverlaySwallowUp.set(static_cast<size_t>(vk));
    if ((lParam & (1LL << 30)) != 0) return;  // auto-repeat
    const auto action = gConfirmKeys.key(static_cast<uint32_t>(vk));
    if (action == fu::ConfirmKeys::Action::None) {
        InvalidateRect(gFileConfirm, nullptr, FALSE);
        return;
    }
    fileConfirmChoose(action);
}

// ---- F4 Files panel and drop ----
//
// The overlay's Files button opens a small panel (non-activating popup like
// the chip): how copy & paste works, the running transfer with Cancel, and
// the last transfer with Open folder (REVEAL). It owns keys and clicks while
// open (nothing goes to the Mac); Esc, a click outside or Files again closes
// it. Files dropped on the viewer are sent to the Mac (purpose=send) when
// the host has caps reveal. Texts and layout: file_panel.hpp.

namespace fp = jl::filepanel;

static fp::Keys gPanelKeys;
static fp::Button gPanelHot = fp::Button::None;
static fp::Last gLastUpload;  // this session's last Windows->Mac transfer

// Card (2) of the Files panel: is "Send to > JerisLink" on this PC?
static fp::SendToSetup gSendToSetup = fp::SendToSetup::NotInstalled;

// Windows build number from ntdll (GetVersionEx is capped by the manifest).
static DWORD windowsBuild() {
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto fn = ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    OSVERSIONINFOW v{sizeof(v)};
    return fn && fn(&v) == 0 ? v.dwBuildNumber : 0;
}

static fp::SendToSetup detectSendToSetup() {
    UINT32 len = 0;
    if (GetCurrentPackageFullName(&len, nullptr) != APPMODEL_ERROR_NO_PACKAGE) {
        // The package's Explorer command (desktop4/desktop5 manifest entries
        // and JerisLinkSendTo.dll next to the exe) needs Windows 10 1809
        // (build 17763): desktop5:ItemType and desktop5:Verb need 1809,
        // desktop4:FileExplorerContextMenus 1803, com:SurrogateServer 1703
        // (Microsoft's manifest schema docs). Tested on Windows 11 only.
        wchar_t exe[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dll(exe, n > 0 && n < MAX_PATH ? n : 0);
        const size_t slash = dll.find_last_of(L'\\');
        dll = slash == std::wstring::npos ? std::wstring() : dll.substr(0, slash + 1) + L"JerisLinkSendTo.dll";
        const bool hasDll = !dll.empty() && GetFileAttributesW(dll.c_str()) != INVALID_FILE_ATTRIBUTES;
        return hasDll && windowsBuild() >= 17763 ? fp::SendToSetup::StoreMenu : fp::SendToSetup::StorePackage;
    }
    PWSTR dir = nullptr;
    fp::SendToSetup s = fp::SendToSetup::NotInstalled;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_SendTo, 0, nullptr, &dir)) && dir) {
        const std::wstring lnk = std::wstring(dir) + L"\\JerisLink.lnk";
        if (GetFileAttributesW(lnk.c_str()) != INVALID_FILE_ATTRIBUTES) s = fp::SendToSetup::Installed;
    }
    if (dir) CoTaskMemFree(dir);
    return s;
}

static constexpr UINT_PTR kFilePanelTimer = 2;

static fp::Host currentHost() {
    if (!gFileSession) return fp::Host::None;
    const auto cap = gFileSession->capability();
    return fp::hostFromCaps(cap != FileSession::Capability::Unknown, cap == FileSession::Capability::Yes,
                            gFileSession->hostCaps());
}

static fp::State panelState() {
    fp::State s;
    s.host = gFileUiSample ? fp::Host::Full : currentHost();
    s.uploadRunning = gFileUiSample || (gFileSession && gFileSession->uploadRunning());
    s.pullRunning = gFilePullSession && gFilePullSession->pullRunning();
    s.last = gFileUiSample ? fp::lastFrom(2, true, 0, 3) : gLastUpload;
    return s;
}

static void filePanelPlace() {
    if (!gFilePanel || !gViewerHwnd) return;
    const UINT dpi = fileUiDpi();
    const fp::Layout l = fp::layoutFor(dpi);
    RECT c{};
    GetClientRect(gViewerHwnd, &c);
    const int cw = c.right - c.left;
    MapWindowPoints(gViewerHwnd, nullptr, reinterpret_cast<POINT*>(&c), 2);
    // Under the overlay (shown or not), never over it: its buttons stay
    // clickable while the panel is open.
    const ov::Rect o = overlayScreenRect();
    int y = o.bottom + ov::scale(8, dpi);
    // The chip docks top right at the overlay's height: on a narrow viewer it
    // would cover the panel, so the panel goes below it.
    if (gFileChip && IsWindowVisible(gFileChip) && !fileChipFloats()) {
        RECT chip{};
        if (GetWindowRect(gFileChip, &chip)) y = std::max(y, static_cast<int>(chip.bottom) + ov::scale(8, dpi));
    }
    SetWindowPos(gFilePanel, HWND_TOP, c.left + (cw - l.width) / 2, y, l.width, l.height, SWP_NOACTIVATE);
    if (overlayVisible()) SetWindowPos(gOverlay, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void panelButton(HDC dc, const RECT& r, const wchar_t* text, bool hot, bool focus, UINT dpi) {
    namespace c = jl::ui::color;
    jl::ui::roundRect(dc, r, ov::scale(8, dpi), hot ? c::kSecondaryDown : c::kSecondary, c::kBorder, 1);
    overlayText(dc, text, r, gOverlayTheme.text, c::kText, DT_CENTER | DT_VCENTER);
    if (focus) overlayFocusFrame(dc, r, dpi);
}

static void paintFilePanel(HWND hwnd) {
    namespace c = jl::ui::color;
    PAINTSTRUCT ps{};
    HDC wdc = BeginPaint(hwnd, &ps);
    RECT client{};
    GetClientRect(hwnd, &client);
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, std::max<LONG>(1, client.right), std::max<LONG>(1, client.bottom));
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    const UINT dpi = fileUiDpi();
    if (gOverlayThemeDpi != dpi || !gOverlayTheme.text) {
        gOverlayTheme.build(hwnd, 9);
        gOverlayThemeDpi = dpi;
    }
    const auto& t = gOverlayTheme;
    const auto& a = jl::ui::accent();
    const fp::Layout l = fp::layoutFor(dpi);
    const fp::State s = panelState();
    SetBkMode(dc, TRANSPARENT);
    jl::ui::fillRect(dc, client, c::kBody);
    jl::ui::roundRect(dc, client, ov::scale(12, dpi), c::kBody, c::kBorder, 1);

    overlayText(dc, utf8ToWide(fp::title()), toRECT(l.title), t.label, c::kText, DT_LEFT | DT_VCENTER);
    overlayText(dc, L"Esc to close", toRECT(l.title), t.smallText, c::kMuted, DT_RIGHT | DT_VCENTER);
    const auto block = [&](const std::string& text, const ov::Rect& r, HFONT font, COLORREF color) {
        RECT rr = toRECT(r);
        HGDIOBJ old = SelectObject(dc, font);
        SetTextColor(dc, color);
        const std::wstring w = utf8ToWide(text);
        DrawTextW(dc, w.c_str(), -1, &rr, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
    };
    // Two cards side by side: (1) copy & paste, (2) right-click Send to.
    const auto card = [&](const fp::Card& k, const char* heading, const std::vector<fp::CardRow>& rows) {
        jl::ui::roundRect(dc, toRECT(k.box), ov::scale(8, dpi), c::kBody, c::kBorder, 1);
        overlayText(dc, utf8ToWide(heading), toRECT(k.heading), t.label, a.accent, DT_LEFT | DT_VCENTER | DT_NOPREFIX);
        for (size_t i = 0; i < rows.size() && i < 2; ++i) {
            const COLORREF color = rows[i].muted ? c::kMuted : c::kText;
            overlayText(dc, utf8ToWide(rows[i].label), toRECT(k.label[i]), t.label, color,
                        DT_LEFT | DT_VCENTER | DT_NOPREFIX);
            block(rows[i].text, k.text[i], t.smallText, color);
        }
    };
    card(l.copyPaste, fp::guideHeading(), fp::copyPasteRows(gHostWindows));
    card(l.sendTo, fp::sendToHeading(),
         fp::sendToRows(gSendToSetup, gFileUiSample || (gFilePullSession && gFilePullSession->hostPushes()),
                        gHostWindows));
    block(fp::tipLine(s.host, gHostWindows), l.tip, t.smallText, s.host == fp::Host::Full ? c::kMuted : c::kError);

    // Progress: the running upload (with Cancel), else a running Mac paste.
    std::string progress = "No transfer running";
    COLORREF progressColor = c::kMuted;
    if (s.uploadRunning) {
        const auto p = currentUpload();
        progress = fu::chipText(p.files, p.committed, p.total, p.bytesPerSec);
        progressColor = c::kText;
    } else if (s.pullRunning) {
        const auto q = gFilePullSession->pullProgress();
        progress = "Pasting into this PC: " + fu::formatPair(q.received, q.total);
        progressColor = c::kText;
    } else if (gFilePullSession && gFilePullSession->pushRunning()) {
        const auto q = gFilePullSession->pushProgress();
        progress = fu::chipTextReceive(q.files, q.received, q.total, gHostWindows) + " to Downloads\\JerisLink";
        progressColor = c::kText;
    }
    overlayText(dc, utf8ToWide(progress), toRECT(l.progress), t.label, progressColor, DT_LEFT | DT_VCENTER);
    const fp::Button focus = gPanelKeys.focus(s);
    for (fp::Button b : fp::buttons(s)) {
        if (b == fp::Button::Cancel)
            panelButton(dc, toRECT(l.cancel), L"Cancel", gPanelHot == b, focus == b, dpi);
        if (b == fp::Button::OpenFolder)
            panelButton(dc, toRECT(l.openFolder), L"Open folder", gPanelHot == b, focus == b, dpi);
    }
    const std::string last = fp::lastLine(s.last, gHostWindows);
    const bool lastBad = s.last.kind == fp::LastKind::Failed || s.last.kind == fp::LastKind::MacPermission;
    overlayText(dc, utf8ToWide(last.empty() ? "Nothing sent from this PC yet" : last), toRECT(l.last), t.label,
                last.empty() ? c::kMuted : (lastBad ? c::kError : c::kText), DT_LEFT | DT_VCENTER);

    BitBlt(wdc, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    EndPaint(hwnd, &ps);
}

static void filePanelHide(const char* source) {
    if (!filePanelVisible()) return;
    ShowWindow(gFilePanel, SW_HIDE);
    gPanelHot = fp::Button::None;
    logLine(std::string("file.panel=closed source=") + source);
}

static void filePanelPress(fp::Button b, const char* source) {
    if (b == fp::Button::Cancel && gFileSession && gFileSession->uploadRunning()) {
        gFileSession->cancelUpload();
        logLine(std::string("file.upload_cancel source=panel_") + source);
    } else if (b == fp::Button::OpenFolder && gFileSession) {
        const bool sent = gFileSession->requestReveal();
        logLine(std::string("file.reveal_request=") + (sent ? "sent" : "unavailable") + " source=" + source);
    }
    if (gFilePanel) InvalidateRect(gFilePanel, nullptr, FALSE);
}

static LRESULT CALLBACK FilePanelWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;  // keys keep going to the viewer, which routes them here
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintFilePanel(hwnd);
        return 0;
    case WM_TIMER:
        if (wParam == kFilePanelTimer && IsWindowVisible(hwnd)) InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        const fp::Button h = fp::hit(fp::layoutFor(fileUiDpi()), panelState(), pt.x, pt.y);
        if (h != gPanelHot) {
            gPanelHot = h;
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        gPanelHot = fp::Button::None;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP: {
        const fp::Button h = fp::hit(fp::layoutFor(fileUiDpi()), panelState(), pt.x, pt.y);
        if (h != fp::Button::None) filePanelPress(h, "mouse");
        return 0;
    }
    case WM_DESTROY:
        KillTimer(hwnd, kFilePanelTimer);
        if (gFilePanel == hwnd) gFilePanel = nullptr;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void filePanelShow(const char* source) {
    if (!gFilePanel) {
        gFilePanel = createFilePopup(L"JerislinkFilePanel", FilePanelWndProc, L"JerisLink files");
        if (!gFilePanel) return;
        SetTimer(gFilePanel, kFilePanelTimer, 250, nullptr);
    }
    // Looked up each time: the installer may have run since the viewer started.
    if (!gFileUiSample) gSendToSetup = detectSendToSetup();
    gPanelKeys.reset();
    gPanelHot = fp::Button::None;
    // Nothing goes to the Mac while it is open: lift what is held there now.
    resetKeyboardHookState();
    gKeys.reset();
    releaseRemoteButtons("file_panel");
    releaseRemoteModifiers();
    if (GetCapture() == gViewerHwnd) ReleaseCapture();
    filePanelPlace();
    ShowWindow(gFilePanel, SW_SHOWNOACTIVATE);
    InvalidateRect(gFilePanel, nullptr, FALSE);
    const char* host = "unknown";
    switch (currentHost()) {
    case fp::Host::Full: host = "full"; break;
    case fp::Host::PasteOnly: host = "paste_only"; break;
    case fp::Host::None: host = "none"; break;
    default: break;
    }
    logLine(std::string("file.panel=shown source=") + source + " host=" + host +
            " send_to=" + (gSendToSetup == fp::SendToSetup::Installed      ? "installed"
                           : gSendToSetup == fp::SendToSetup::StoreMenu    ? "store_menu"
                           : gSendToSetup == fp::SendToSetup::StorePackage ? "store"
                                                                           : "not_installed"));
}

static void filePanelToggle(const char* source) {
    if (filePanelVisible()) filePanelHide(source);
    else filePanelShow(source);
}

// WM_KEYDOWN / WM_SYSKEYDOWN while the panel is open. Every key stays here.
static void filePanelKey(WPARAM vk, LPARAM lParam) {
    if (vk < 256) gOverlaySwallowUp.set(static_cast<size_t>(vk));
    if ((lParam & (1LL << 30)) != 0) return;  // auto-repeat
    const auto r = gPanelKeys.key(static_cast<uint32_t>(vk), panelState(), (GetKeyState(VK_SHIFT) & 0x8000) != 0);
    if (r.action == fp::Keys::Action::Close) filePanelHide("key");
    else if (r.action == fp::Keys::Action::Press) filePanelPress(r.button, "key");
    else if (gFilePanel) InvalidateRect(gFilePanel, nullptr, FALSE);
}

static void fileChipNotice(const std::string& text, bool error, double ms) {
    gChipNotice = utf8ToWide(text);
    gChipNoticeError = error;
    fileChipShow(ChipMode::Notice, ms);
}

// r5: background channels (bit per jl::auth::Channel) that stopped after
// their NoChallenge retries ran out. One notice; the session goes on.
static void showChannelPaused(uint32_t paused) {
    using jl::auth::Channel;
    const auto bit = [](Channel c) { return 1u << unsigned(c); };
    for (Channel c : {Channel::Control, Channel::Clipboard, Channel::File}) {
        if (paused & bit(c))
            logLine(std::string("session.channel_paused chan=") + jl::auth::channelName(c) + " reason=no_challenge");
    }
    const std::string text = jl::auth::ui::channelPausedText((paused & bit(Channel::Control)) != 0,
                                                             (paused & bit(Channel::Clipboard)) != 0,
                                                             (paused & bit(Channel::File)) != 0);
    if (text.empty()) return;
    fileChipNotice(text, true, 8000);
}

// Cmd+V with new copied files while a transfer runs: the V was eaten, so the
// Mac pastes nothing. The clipboard stays unclaimed (the next Cmd+V after
// the transfer pastes it).
static void pasteRefusedBusy() {
    gPendingRoots.clear();
    logLine("file.paste=refused reason=busy");
    fileChipNotice(fu::pasteBusy(gHostWindows), true, 6000);
}

// The Mac did not pass Cmd+V to Finder while a transfer runs (NOTICE 0x5D):
// Finder would have saved the text clipboard as a .textClipping file. Same
// notice as a refused file paste, so the V is never eaten silently.
static void pasteRefusedFinder() {
    logLine("file.paste=refused reason=busy_finder source=mac");
    fileChipNotice(fu::pasteBusy(gHostWindows), true, 6000);
}

// Files dropped on the viewer (WM_DROPFILES): send them to the Mac.
static void onFileDrop(HDROP drop) {
    std::vector<std::wstring> roots;
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    for (UINT i = 0; i < count; ++i) {
        const UINT len = DragQueryFileW(drop, i, nullptr, 0);
        if (len == 0) continue;
        std::wstring path(len + 1, L'\0');
        if (DragQueryFileW(drop, i, path.data(), len + 1) == len) {
            path.resize(len);
            roots.push_back(std::move(path));
        }
    }
    DragFinish(drop);
    if (roots.empty()) return;
    const fp::Host host = currentHost();
    const bool busy = fileTransferRunning();
    if (host != fp::Host::Full || busy || !gFileSession || !gFileSession->canSend()) {
        logLine(std::string("file.drop=refused reason=") + (busy ? "busy" : "host") +
                " items=" + std::to_string(roots.size()));
        fileChipNotice(fp::dropRefused(host, busy, gHostWindows), true, 6000);
        return;
    }
    if (!gFileSession->startUpload(std::move(roots), readFileTransferMaxMbps(), FileSession::Purpose::Send)) {
        logLine("file.drop=not_started");
        fileChipNotice(fp::dropFailed(gHostWindows), true, 6000);
        return;
    }
    logLine("file.drop=started items=" + std::to_string(count));
    fileChipShow(ChipMode::Running, 0);
}

// ---- F5a: Explorer > Send to > JerisLink ----
//
// "Jerislink.exe --send-to <paths>" (send_to_win.cpp) hands the paths over
// this viewer's named pipe. The pipe thread posts them here and waits
// (bounded) for the answer; the send itself is a drop (purpose=send), so the
// Mac needs nothing new. No file names are logged.

namespace st = jl::sendto;

struct SendToRequest {
    std::mutex m;
    std::condition_variable cv;
    std::vector<std::wstring> items;
    bool done = false;
    bool abandoned = false;  // the pipe thread gave up waiting
    st::Reply reply = st::Reply::Failed;
};

static st::Server gSendToServer;
static std::atomic<HWND> gSendToHwnd{nullptr};
static std::atomic<bool> gSendToStopping{false};

// UI thread: the same checks and start as a drop.
static st::Reply startSendTo(std::vector<std::wstring>&& items) {
    const size_t n = items.size();
    const bool busy = fileTransferRunning();
    st::Reply r = st::decide(gFileSession != nullptr, currentHost(), busy, gFileSession && gFileSession->canSend());
    if (r == st::Reply::Started &&
        !gFileSession->startUpload(std::move(items), readFileTransferMaxMbps(), FileSession::Purpose::Send)) {
        r = st::Reply::Failed;
    }
    logLine(std::string("file.send_to=") + st::name(r) + " items=" + std::to_string(n));
    if (r == st::Reply::Started) fileChipShow(ChipMode::Running, 0);
    return r;
}

static void onSendTo(LPARAM lParam) {
    std::unique_ptr<std::shared_ptr<SendToRequest>> holder(reinterpret_cast<std::shared_ptr<SendToRequest>*>(lParam));
    if (!holder || !*holder) return;
    SendToRequest& req = **holder;
    std::lock_guard<std::mutex> lock(req.m);
    if (req.abandoned) {
        logLine("file.send_to=late");  // the client was already told it failed: do not send
        return;
    }
    req.reply = startSendTo(std::move(req.items));
    req.done = true;
    req.cv.notify_all();
}

// Pipe thread.
static st::Reply sendToFromPipe(std::vector<std::wstring>&& items) {
    const HWND w = gSendToHwnd.load();
    if (!w || gSendToStopping.load()) return st::Reply::NotConnected;
    auto req = std::make_shared<SendToRequest>();
    req->items = std::move(items);
    auto* holder = new std::shared_ptr<SendToRequest>(req);
    if (!PostMessageW(w, WM_MR_SEND_TO, 0, reinterpret_cast<LPARAM>(holder))) {
        delete holder;
        return st::Reply::Failed;
    }
    std::unique_lock<std::mutex> lock(req->m);
    for (int i = 0; i < 100 && !req->done && !gSendToStopping.load(); ++i) {  // about 5 s
        req->cv.wait_for(lock, std::chrono::milliseconds(50));
    }
    if (!req->done) {
        req->abandoned = true;
        return st::Reply::Failed;
    }
    return req->reply;
}

static void sendToServerStart(HWND hwnd) {
    gSendToStopping = false;
    gSendToHwnd = hwnd;
    const std::wstring name = st::currentPipeName();
    const bool ok = !name.empty() && gSendToServer.start(name, sendToFromPipe);
    // Taken: another JerisLink viewer of this build and user already gets
    // Send to. The Store and installer builds have their own pipes.
    std::wstring family;
    const bool packaged = st::currentPackageFamily(family) && !family.empty();
    logLine(std::string("file.send_to_pipe=") + (ok ? "listening" : "unavailable") +
            " build=" + (packaged ? "store" : "installer") + " error=" + std::to_string(ok ? 0 : gSendToServer.error()));
}

static void sendToServerStop() {
    gSendToStopping = true;
    gSendToHwnd = nullptr;
    gSendToServer.stop();
}

// A send (drop) ended: the chip says how, and Finder on the Mac shows it.
static void onFileSendDone(const FileSession::UploadProgress& p) {
    using S = FileSession::UploadState;
    if (p.state == S::Done) {
        fileChipNotice(fp::dropDone(p.filesOk ? p.filesOk : p.files, gHostWindows), false, 4000);
        logLine("file.drop=done");
    } else if (p.state == S::Cancelled) {
        fileChipShow(ChipMode::Cancelled, 3000);
        logLine("file.drop=cancelled");
    } else if (p.hostStatus == jl::file::status::kMacPermission) {
        fileChipNotice(fp::dropMacPermission(), true, 10000);
        logLine("file.drop=mac_permission");
    } else {
        fileChipNotice(fp::dropFailed(gHostWindows), true, 6000);
        logLine("file.drop=failed status=" + std::to_string(p.hostStatus));
    }
}

// The upload ended (FileSession thread posted WM_MR_FILE_UPLOAD_DONE).
static void onFileUploadDone() {
    const auto p = gFileSession ? gFileSession->uploadProgress() : FileSession::UploadProgress{};
    const bool send = p.purpose == FileSession::Purpose::Send;
    gLastUpload = fp::lastFrom(static_cast<int>(p.state), send, p.hostStatus, p.filesOk ? p.filesOk : p.files);
    if (gFilePanel) InvalidateRect(gFilePanel, nullptr, FALSE);
    if (send) {
        onFileSendDone(p);
        if (fileConfirmVisible()) fileConfirmHide();
        return;
    }
    const bool ok = p.state == FileSession::UploadState::Done;
    if (ok) gLastUploadClipSeq = gPendingClipSeq;
    auto f = gPasteGate.finish(ok, steadyMsNow());
    using O = fu::PasteGate::Outcome;
    // Paste only into a viewer that still has the keyboard.
    if (f.outcome == O::Paste && !(gControl && gViewerHwnd && viewerHasInteractiveFocus(gViewerHwnd))) {
        f.outcome = O::Late;
    }
    if (f.outcome == O::Paste) {
        for (const auto& e : f.events) gControl->sendKey(e.down, e.semantic);
        gChipPastedFiles = p.files;
        fileChipShow(ChipMode::Pasted, 2500);
        logLine("file.paste=pasted");
    } else if (ok && f.superseded) {
        // The host put the files on the Mac pasteboard when the upload ended,
        // over the newer text: send that text again so the next Cmd+V pastes it.
        if (gClipboard) gClipboard->resendCurrent();
        fileChipNotice(fu::pasteSuperseded(), false, 6000);
        logLine("file.paste=superseded resend_text=1");
    } else if (ok) {
        fileChipShow(ChipMode::Ready, 10000);
        logLine("file.paste=ready");
    } else if (p.state == FileSession::UploadState::Cancelled) {
        fileChipShow(ChipMode::Cancelled, 3000);
        logLine("file.paste=cancelled");
    } else {
        fileChipShow(ChipMode::Failed, 6000);
        logLine("file.paste=failed");
    }
    // The transfer is over: the confirm closes by itself, nothing is disconnected.
    if (fileConfirmVisible()) fileConfirmHide();
}

static void fileUiDestroy() {
    if (gFileChip && IsWindow(gFileChip)) DestroyWindow(gFileChip);
    if (gFilePanel && IsWindow(gFilePanel)) DestroyWindow(gFilePanel);
    if (gFileConfirm && IsWindow(gFileConfirm)) DestroyWindow(gFileConfirm);
    gFileChip = nullptr;
    gFileConfirm = nullptr;
    gFilePanel = nullptr;
    gChipMode = ChipMode::Hidden;
    gChipHideAtMs = 0.0;
}

static void fileUiEndSession() {
    gFileSession = nullptr;
    gFilePullSession = nullptr;
    gPasteGate = fu::PasteGate{gHostWindows ? jl::keymap::kCtrl : jl::keymap::kWin};
    gPendingRoots.clear();
    gLastUploadClipSeq = 0;
    gLastUpload = fp::Last{};
    fileUiDestroy();
}

// The bottom-left hover zone in screen coordinates, on whatever monitor the
// viewer is: the bottom-left corner of the remote picture (the drawn video,
// not the black bars) that is on that monitor's work area (not off-screen,
// not behind the taskbar), sized for the viewer's dpi. Computed every tick,
// so resizes and stream size changes apply at once.
static ov::Rect gOverlayLastZone;

static ov::Rect overlayHoverZone() {
    RECT c{};
    GetClientRect(gViewerHwnd, &c);
    MapWindowPoints(gViewerHwnd, nullptr, reinterpret_cast<POINT*>(&c), 2);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work = c;
    if (GetMonitorInfoW(MonitorFromWindow(gViewerHwnd, MONITOR_DEFAULTTONEAREST), &mi))
        work = mi.rcWork;
    const ov::Rect zone =
        ov::videoHoverZone({c.left, c.top, c.right, c.bottom}, gRemoteWidth, gRemoteHeight,
                           {work.left, work.top, work.right, work.bottom},
                           ov::scale(ov::kHoverZone, jl::ui::windowDpi(gViewerHwnd)));
    // Geometry only (never the pointer), once per change, debug runs only.
    if (debugMode() && (zone.left != gOverlayLastZone.left || zone.top != gOverlayLastZone.top ||
                        zone.right != gOverlayLastZone.right ||
                        zone.bottom != gOverlayLastZone.bottom)) {
        gOverlayLastZone = zone;
        char buf[160];
        std::snprintf(buf, sizeof(buf), "overlay.hover_zone=%d,%d,%d,%d work=%ld,%ld,%ld,%ld",
                      zone.left, zone.top, zone.right, zone.bottom, work.left, work.top,
                      work.right, work.bottom);
        logLine(buf);
    }
    return zone;
}

// Every 100 ms: the bottom-left hover fallback and the auto-hide.
static void overlayHoverTick() {
    if (!gOverlay || !gViewerHwnd) return;
    const double now = steadyMsNow();
    if (IsIconic(gViewerHwnd) || !IsWindowVisible(gViewerHwnd)) {
        gOverlayDwell.reset();
        overlayHide("minimized");
        return;
    }
    POINT pt{};
    bool inZone = false;
    bool overOverlay = false;
    if (GetCursorPos(&pt)) {
        HWND under = WindowFromPoint(pt);
        overOverlay = under == gOverlay;
        if (under == gViewerHwnd) {
            const ov::Rect zone = overlayHoverZone();
            inZone = zone.contains(pt.x, pt.y);
        }
    }
    if (gOverlayDwell.update(inZone, now) && !overlayVisible()) overlayShow(false, "hover", 0);
    if (!overlayVisible() || gOverlayKeyboard || gOverlayDragging) return;
    if (overOverlay || inZone || filePanelVisible()) {  // stays up above the open Files panel
        gOverlayHideAtMs = 0.0;
        return;
    }
    if (gOverlayHideAtMs == 0.0) gOverlayHideAtMs = now + 3000.0;
    else if (now >= gOverlayHideAtMs) overlayHide("auto");
}

// --fullscreen-proto (prototype, off by default). The usual window is
// maximized with a caption, so DWM composes its swap chain with the rest of
// the desktop before the picture reaches the screen. A borderless window
// over its whole monitor is what DWM needs before it can hand the swap chain
// to the display directly instead (independent flip). Nothing more is asked
// for: no exclusive fullscreen, no display mode change. DWM decides, frame by
// frame, and anything drawn over the window (the overlay, the waiting card,
// another window, a notification) can make it compose again. PresentMon's
// PresentMon's PresentMode column says which one each present got. The
// window rules (a fit never raises or activates the window, a display or DPI
// change while minimized is fitted on restore, every Win32 call is checked
// and a failed fit puts the window back) are in fullscreen_proto.hpp, from
// the review of #120 r1.
static jl::fsproto::Window gFsProto([](const std::string& line) { logLine(line); });

// After enter(): applyModernWindowChrome asked DWM for rounded corners and a
// coloured border; neither may be drawn over a window meant to skip
// composition.
static void fullscreenProtoChrome(HWND hwnd) {
    const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_DONOTROUND;
    (void)DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    const COLORREF border = DWMWA_COLOR_NONE;
    (void)DwmSetWindowAttribute(hwnd, DWMWA_BORDER_COLOR, &border, sizeof(border));
}

// One prototype window event. When it put the window back (a fit failed),
// the usual chrome comes back with it. A window that only stopped covering
// its monitor (active() false, on() still true) keeps the prototype chrome.
template <class F>
static void fullscreenProtoEvent(HWND hwnd, F&& event) {
    const bool was = gFsProto.on();
    event();
    if (was && !gFsProto.on()) applyModernWindowChrome(hwnd);
}

static LRESULT viewerWndProcImpl(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const ModalScope modal(msg);
    switch (msg) {
    case WM_SYSCOMMAND:
        // Alt or F10 on its own would enter the menu loop (a modal loop) and
        // Alt is a Mac key here: never start it.
        if ((wParam & 0xFFF0u) == SC_KEYMENU) return 0;
        break;
    case WM_TIMER:
        if (wParam == kSessionTickTimer) {
            runSessionModalTick();
            return 0;
        }
        if (wParam == kOverlayHoverTimer) {
            overlayHoverTick();
            return 0;
        }
        break;
    case WM_WINDOWPOSCHANGED:
        // Prototype (review of #120 r2): a move, a resize or a minimize can
        // leave the monitor uncovered: tearing stops at once and the log
        // says so. DefWindowProc still sends WM_SIZE and WM_MOVE.
        if (gFsProto.on()) gFsProto.onPositionChanged(hwnd);
        break;
    case WM_MOVE:
        overlayReposition();
        fileUiReposition();
        waitCardReposition();
        break;
    case WM_DISPLAYCHANGE:
        // Prototype: a new resolution or monitor layout. Cover the monitor
        // again now, or on restore when the window is minimized.
        if (gFsProto.on())
            fullscreenProtoEvent(hwnd, [&] { gFsProto.onDisplayChange(hwnd, "display_change"); });
        break;
    case WM_DPICHANGED:
        // Prototype: a new DPI (a scale change, or another monitor). The
        // window covers its monitor, not the rectangle Windows suggests.
        // Without the prototype nothing changes: DefWindowProc, as before.
        if (gFsProto.on()) {
            fullscreenProtoEvent(hwnd, [&] { gFsProto.onDisplayChange(hwnd, "dpi_changed"); });
            return 0;
        }
        break;
    case WM_MR_FILE_UPLOAD_DONE:
        onFileUploadDone();
        return 0;
    case WM_MR_FILE_PULL_NOTICE:
        onFilePullNotice(wParam);
        return 0;
    case WM_MR_SEND_TO:
        onSendTo(lParam);
        return 0;
    case WM_QUERYENDSESSION:
        // Logoff or shutdown: no confirm; cancel so the Mac cleans up.
        if (gFileSession && gFileSession->uploadRunning()) {
            gFileSession->cancelUpload();
            logLine("file.upload_cancel source=endsession");
        }
        break;
    case WM_SETFOCUS:
        gViewerFocused = true;
        gHaveMouse = false;
        logLine("focus.set");
        return 0;
    case WM_KILLFOCUS:
        gViewerFocused = false;
        gHaveMouse = false;
        gPasteGate.abandon();  // a held paste never lands after focus left
        resetKeyboardHookState();  // H2: the hook will not send the Windows key's up now
        gKeys.reset();
        discardQueuedInput("focus_kill");
        releaseRemoteButtons("focus_kill");
        releaseRemoteModifiers();
        logLine("focus.kill");
        return 0;
    case WM_CAPTURECHANGED:
        // Another window took the mouse capture while a button was held: the
        // WM_*BUTTONUP will not come here, so send the ups now.
        if (reinterpret_cast<HWND>(lParam) != hwnd) releaseRemoteButtons("capture_changed");
        return 0;
    case WM_ACTIVATE:
        gViewerFocused = LOWORD(wParam) != WA_INACTIVE;
        if (!gViewerFocused) discardQueuedInput("deactivate");
        logLine(std::string(gViewerFocused ? "focus.activate" : "focus.deactivate") +
                " minimized=" + (HIWORD(wParam) ? "1" : "0") +
                " click=" + (LOWORD(wParam) == WA_CLICKACTIVE ? "1" : "0"));
        return 0;
    case WM_MOUSEACTIVATE:
        gViewerFocused = true;
        logLine("focus.mouse_activate");
        return MA_ACTIVATE;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        // The disconnect confirm takes every key while it is open.
        if (fileConfirmVisible()) {
            fileConfirmKey(wParam, lParam);
            return 0;
        }
        if (filePanelVisible()) {
            // Ctrl+Alt+O still brings the overlay (mouse mode) above the panel.
            if (wParam == 'O' && physicalKeyDown(VK_CONTROL) && physicalKeyDown(VK_MENU) && !physicalKeyDown(VK_SHIFT)) {
                if (wParam < 256) gOverlaySwallowUp.set(static_cast<size_t>(wParam));
                if ((lParam & (1LL << 30)) == 0) {
                    if (overlayVisible()) overlayHide("hotkey_panel");
                    else overlayShow(false, "hotkey_panel", 0);
                }
                return 0;
            }
            filePanelKey(wParam, lParam);
            return 0;
        }
        // Viewer shortcuts (Ctrl+Alt+O/M/V) and the keyboard-driven overlay
        // are handled before anything is forwarded to the Mac.
        if (viewerHasInteractiveFocus(hwnd) && overlayHandleKeyDown(wParam, lParam)) return 0;
        if (!viewerHasInteractiveFocus(hwnd) || !gControl) break;
        logFirstInput("keyboard");
        const bool repeat = (lParam & (1LL << 30)) != 0;
        // r6: control paused after its retries ran out: only a fresh press
        // (not auto-repeat, not the pointer) starts a new round.
        if (ControlChannel::isFreshKeyDown(static_cast<uint64_t>(lParam)) && gControl->resumeOnUserKey())
            logLine("control.resume reason=fresh_key");
        // H2 (item 4): a key held back stays held back until its up, auto-
        // repeat included, so the host never gets a down without its up;
        // and so does a key pressed while a held-back chord is still down
        // (item 4a of the review of 8f8a33b).
        if (holdBackKey(static_cast<uint32_t>(wParam), repeat, "key")) return 0;
        // Keyboard preset, Win+Space, Win+C, Ctrl compat shortcuts, Ctrl+Y and
        // plain keys: keymap.hpp.
        const auto out = gKeys.keyDown(static_cast<uint32_t>(wParam), repeat, heldModifiers());
        if (!out.handled) break;
        sendKeyOutput(out);
        return 0;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        if (wParam < 256 && gOverlaySwallowUp.test(static_cast<size_t>(wParam))) {
            gOverlaySwallowUp.reset(static_cast<size_t>(wParam));
            return 0;
        }
        if (gHoldBack.keyUp(static_cast<uint32_t>(wParam))) return 0;  // H2: its down was held back
        if (!viewerHasInteractiveFocus(hwnd) || !gControl) break;
        const auto out = gKeys.keyUp(static_cast<uint32_t>(wParam), heldModifiers());
        if (!out.handled) break;
        sendKeyOutput(out);
        return 0;
    }
    // Posted by the low-level hook, which owns the Windows key and Caps Lock
    // while the viewer is focused.
    case WM_MR_WIN_DOWN:
        if (viewerHasInteractiveFocus(hwnd)) {
            if (!holdBackWin("win")) sendKeyOutput(gKeys.hookWinDown());  // H2 (item 4)
        }
        return 0;
    case WM_MR_WIN_UP:
        if (gHoldBack.winUp()) return 0;
        sendKeyOutput(gKeys.hookWinUp());
        return 0;
    case WM_MR_WIN_C:
        if (holdBackHookTap("win_c")) return 0;
        if (viewerHasInteractiveFocus(hwnd)) {
            sendKeyOutput(gKeys.hookWinC(gHookFilter.winDown()));
        }
        return 0;
    case WM_MR_WIN_SPACE:
        // Windows+Space becomes native macOS Control+Space for switching
        // input sources (Parsec muscle memory), in both keyboard presets.
        if (holdBackHookTap("win_space")) return 0;
        if (viewerHasInteractiveFocus(hwnd)) {
            sendKeyOutput(gKeys.hookWinSpace(gHookFilter.winDown()));
        }
        return 0;
    case WM_MR_CAPS_LOCK:
        if (holdBackHookTap("caps_lock")) return 0;
        if (viewerHasInteractiveFocus(hwnd)) sendKeyOutput(jl::keymap::Translator::hookCapsLock());
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT && gRemoteCursor) {
            SetCursor(gRemoteCursor);
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE: {
        if (!viewerHasInteractiveFocus(hwnd) || !gControl) break;
        logFirstInput("mouse");
        POINT p{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
        sendAbsolutePointer(hwnd, p);
        gLastMouse = p;
        gHaveMouse = true;
        return 0;
    }
    case WM_DROPFILES:
        onFileDrop(reinterpret_cast<HDROP>(wParam));
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        // A click on the picture closes the Files panel; it does not reach the Mac.
        if (filePanelVisible()) {
            filePanelHide("outside");
            return 0;
        }
        if (viewerHasInteractiveFocus(hwnd) && gControl) {
            POINT p{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            // #115 review r2, item 2: no picture under it, no down (and so
            // no up). A button already held is released as before.
            uint16_t qx = 0, qy = 0;
            if (pointerGateAt(hwnd, p, qx, qy) == jl::PointerGate::Drop) {
                logPointerDrop("left", p);
                return 0;
            }
            sendPicturePointer(qx, qy);
            if (holdBackButton("button")) return 0;  // H2 (item 4a): its up is not sent either
            gLeftClickCount = msg == WM_LBUTTONDBLCLK ? 2 : 1;
            SetCapture(hwnd);
            gControl->sendMouseButtonExtended(0, true, gLeftClickCount);
            gRemoteButtons.down(0);
            return 0;
        }
        break;
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        if (filePanelVisible()) {
            filePanelHide("outside");
            return 0;
        }
        if (viewerHasInteractiveFocus(hwnd) && gControl) {
            const uint8_t button = msg == WM_RBUTTONDOWN ? 1 : 2;
            POINT p{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            uint16_t qx = 0, qy = 0;
            if (pointerGateAt(hwnd, p, qx, qy) == jl::PointerGate::Drop) {  // as the left button
                logPointerDrop(button == 1 ? "right" : "middle", p);
                return 0;
            }
            sendPicturePointer(qx, qy);
            if (holdBackButton("button")) return 0;  // H2 (item 4a): its up is not sent either
            SetCapture(hwnd);
            gControl->sendMouseButton(button, true);
            gRemoteButtons.down(button);
            return 0;
        }
        break;
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP: {
        // No focus gate: a down that was sent always gets its up, even when
        // focus moved while the button was held.
        const uint8_t button = msg == WM_LBUTTONUP ? 0 : (msg == WM_RBUTTONUP ? 1 : 2);
        if (!gRemoteButtons.up(button)) break;
        if (gControl) {
            if (viewerHasInteractiveFocus(hwnd)) {
                POINT p{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
                sendAbsolutePointer(hwnd, p);
            }
            sendRemoteButtonUp(button);
        }
        if (button == 0 && gLeftClickCount >= 2) gLeftClickCount = 1;
        // Keep the capture while another button is still held.
        if (!gRemoteButtons.anyHeld() && GetCapture() == hwnd) ReleaseCapture();
        return 0;
    }
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL: {
        if (viewerHasInteractiveFocus(hwnd) && gControl) {
            // #115 review r2, item 1: each notch goes where the wheel turned
            // (its own point, in screen coordinates): nowhere off the
            // picture, and after a move there when the last position sent
            // is elsewhere. The channel puts that position in front of the
            // notch for a Mac host.
            POINT p{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            ScreenToClient(hwnd, &p);
            uint16_t qx = 0, qy = 0;
            const jl::PointerGate gate = pointerGateAt(hwnd, p, qx, qy);
            if (gate == jl::PointerGate::Drop) {
                logPointerDrop("wheel", p);
                return 0;
            }
            if (gate == jl::PointerGate::Move) sendPicturePointer(qx, qy);
            int delta = static_cast<short>(HIWORD(wParam));
            delta = std::clamp(static_cast<int>(std::lround(delta * gScrollScale)), -32767, 32767);
            if (msg == WM_MOUSEWHEEL) gControl->sendScroll(0, static_cast<int16_t>(delta));
            else gControl->sendScroll(static_cast<int16_t>(delta), 0);
            return 0;
        }
        break;
    }
    case WM_SIZE: {
        gHaveMouse = false;
        // Minimize / restore / maximize (not every step of a drag resize).
        const UINT type = static_cast<UINT>(wParam);
        if (type != gLastSizeType) {
            gLastSizeType = type;
            const char* name = type == SIZE_MINIMIZED ? "minimized"
                             : type == SIZE_MAXIMIZED ? "maximized"
                             : type == SIZE_RESTORED ? "restored" : "other";
            logLine(std::string("window.size type=") + name + " client=" +
                    std::to_string(LOWORD(lParam)) + "x" + std::to_string(HIWORD(lParam)));
        }
        if (type == SIZE_MINIMIZED) overlayHide("minimized");
        else overlayReposition();
        fileUiReposition();
        waitCardReposition();
        InvalidateRect(hwnd, nullptr, FALSE);
        // Prototype: back from minimized, fit a display or DPI change that
        // came meanwhile, or a window that no longer covers its monitor.
        if (gFsProto.requested() != jl::fsproto::Mode::Off)
            fullscreenProtoEvent(hwnd, [&] { gFsProto.onSize(hwnd, type); });
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintCpuFrame(hwnd);
        return 0;
    case WM_CLOSE:
        // X or Alt+F4 while a file transfer runs: ask first (D9).
        if (fileTransferRunning()) {
            fileConfirmShow("close");
            return 0;
        }
        closeViewerNow(hwnd);
        return 0;
    case WM_DESTROY:
        gWindowClosed = true;
        sendToServerStop();
        if (gKeyboardHook) {
            UnhookWindowsHookEx(gKeyboardHook);
            gKeyboardHook = nullptr;
        }
        gViewerHwnd = nullptr;
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

// Times outermost window-procedure calls (posted, or sent by Windows or by
// our own calls such as SetWindowPos) for loop.slow_iter. Nested calls are
// part of the outer one.
static LRESULT CALLBACK ViewerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (gWndProcDepth > 0) return viewerWndProcImpl(hwnd, msg, wParam, lParam);
    struct Depth {
        Depth() { ++gWndProcDepth; }
        ~Depth() { --gWndProcDepth; }
    } depth;
    const double t0 = steadyMsNow();
    const LRESULT r = viewerWndProcImpl(hwnd, msg, wParam, lParam);
    gIterPump.noteWndProc(msg, steadyMsNow() - t0);
    return r;
}

static HWND createViewerWindow(UINT32 clientW, UINT32 clientH) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HINSTANCE hi = GetModuleHandleW(nullptr);
    const wchar_t* cls = L"JerislinkViewerClass";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = ViewerWndProc;
    wc.hInstance = hi;
    wc.hIcon = static_cast<HICON>(LoadImageW(hi, MAKEINTRESOURCEW(IDI_JERISLINK), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hi, MAKEINTRESOURCEW(IDI_JERISLINK), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = cls;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        throw std::runtime_error("RegisterClassExW failed");
    }

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX |
                  WS_MAXIMIZEBOX | WS_THICKFRAME;
    RECT r{0, 0, static_cast<LONG>(clientW), static_cast<LONG>(clientH)};
    AdjustWindowRect(&r, style, FALSE);
    HWND hwnd = CreateWindowExW(0, cls, L"JerisLink \u2014 Connecting...",
                                style, CW_USEDEFAULT, CW_USEDEFAULT,
                                r.right - r.left, r.bottom - r.top,
                                nullptr, nullptr, hi, nullptr);
    if (!hwnd) throw std::runtime_error("CreateWindowExW failed");
    // No menu bar and nothing added to the system menu (see kRemovedMenuIdFirst).
    logLine("viewer.menu none");
    applyModernWindowChrome(hwnd);
    SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(wc.hIcon));
    SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(wc.hIconSm));
    gViewerHwnd = hwnd;
    gRemoteCursorShape = 0;
    // F4: files dropped on the picture are sent to the Mac.
    DragAcceptFiles(hwnd, TRUE);
    // F5a: Explorer Send to > JerisLink reaches this viewer over its pipe.
    sendToServerStart(hwnd);
    gRemoteCursor = LoadCursorW(nullptr, IDC_ARROW);
    gKeyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, ViewerKeyboardHook, hi, 0);
    if (gKeyboardHook) logLine("keyboard_hook=installed");
    else logLine("keyboard_hook=failed error=" + std::to_string(GetLastError()));
    return hwnd;
}

static void logLoopSlowCall(const char* step, UINT msg, double ms) {
    if (!loopSlowShouldLog(ms)) return;
    char buf[160];
    std::snprintf(buf, sizeof(buf), "loop.slow step=%s msg=0x%04x ms=%.1f focused=%d iconic=%d suppressed=%llu",
                  step, msg, ms, gViewerFocused ? 1 : 0,
                  gViewerHwnd && IsIconic(gViewerHwnd) ? 1 : 0,
                  static_cast<unsigned long long>(gLoopSlowSuppressed));
    gLoopSlowSuppressed = 0;
    logLine(buf);
}

// Classifies where an input message came from, for input.slow. Pen and touch
// promoted mouse messages carry the 0xFF5157xx signature in their extra info.
static const char* inputSourceName(UINT msg) {
    if (msg >= WM_MR_WIN_C && msg <= WM_MR_CAPS_LOCK) return "posted";
    const LPARAM extra = GetMessageExtraInfo();
    if ((static_cast<ULONG_PTR>(extra) & 0xFFFFFF00u) == 0xFF515700u) return "pen_touch";
    return "hw";
}

// Splits an input message's age into the part our loop could have caused
// (time since the loop last drained its queue or woke from its wait) and the
// part that happened before the message reached our queue. The queue is
// drained to empty every pump and the wait wakes on QS_ALLINPUT, so a message
// cannot sit with us longer than the time since we were last responsive.
static void noteInputAge(const MSG& m) {
    const DWORD nowTick = GetTickCount();
    const double age = static_cast<double>(static_cast<DWORD>(nowTick - m.time));
    const double now = steadyMsNow();
    const double sinceResponsive = now - gLoopResponsiveMs;
    const jl::InputWaitSplit split = jl::splitInputWait(age, sinceResponsive);
    const float loopMs = static_cast<float>(split.loopMs);
    // Posted before the receive loop started: startup wait, not loop latency.
    const bool startup = !gLoopStarted ||
                         static_cast<LONG>(m.time - gLoopStartTick) < 0;
    if (startup) {
        if (gInputQueueStartupMs.size() < (1u << 12)) gInputQueueStartupMs.push_back(static_cast<float>(age));
        return;
    }
    if (gInputQueueWindowMs.size() < (1u << 16)) gInputQueueWindowMs.push_back(loopMs);
    if (gInputQueueSessionMs.size() < (1u << 20)) gInputQueueSessionMs.push_back(loopMs);
    gInputDeliveryWindowMaxMs = std::max(gInputDeliveryWindowMaxMs, split.deliveryMs);
    gInputDeliverySessionMaxMs = std::max(gInputDeliverySessionMaxMs, split.deliveryMs);
    if (split.deliveryMs > kInputSlowMs) ++gInputDeliveryLateEvents;
    if (age <= kInputSlowMs) return;
    ++gInputSlowEvents;
    if (now - gInputSlowLastLogMs < 1000.0) {
        ++gInputSlowSuppressed;
        return;
    }
    gInputSlowLastLogMs = now;
    char buf[320];
    std::snprintf(buf, sizeof(buf),
                  "input.slow msg=0x%04x src=%s age_ms=%.0f loop_ms=%.1f delivery_ms=%.1f "
                  "since_responsive_ms=%.1f event_tick=%lu now_tick=%lu modal=%d focused=%d iconic=%d "
                  "suppressed=%llu",
                  m.message, inputSourceName(m.message), age, split.loopMs, split.deliveryMs,
                  sinceResponsive, static_cast<unsigned long>(m.time),
                  static_cast<unsigned long>(nowTick), gModal.active() ? 1 : 0,
                  gViewerFocused ? 1 : 0, gViewerHwnd && IsIconic(gViewerHwnd) ? 1 : 0,
                  static_cast<unsigned long long>(gInputSlowSuppressed));
    gInputSlowSuppressed = 0;
    logLine(buf);
}

static void pumpMessages() {
    MSG m{};
    for (;;) {
        // PeekMessage also runs the low-level keyboard hook and sent
        // (cross-thread) messages, so it is timed on its own.
        const double peekStart = steadyMsNow();
        const BOOL got = PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);
        const double peekMs = steadyMsNow() - peekStart;
        gIterPump.peekMs += peekMs;
        logLoopSlowCall("peek", got ? m.message : 0, peekMs);
        if (!got) {
            gLoopResponsiveMs = steadyMsNow();  // queue drained
            break;
        }
        if (m.message == WM_QUIT) gWindowClosed = true;
        ++gIterPump.msgs;
        const bool input = (m.message >= WM_KEYFIRST && m.message <= WM_KEYLAST) ||
                           (m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST) ||
                           (m.message >= WM_MR_WIN_C && m.message <= WM_MR_CAPS_LOCK);
        if (input) noteInputAge(m);
        // Tab, arrows and Esc for the modeless volume, settings and info windows.
        if (gVolumeDlg && IsDialogMessageW(gVolumeDlg, &m)) continue;
        if (gSettingsDlg && IsDialogMessageW(gSettingsDlg, &m)) continue;
        if (gInfoDlg && IsDialogMessageW(gInfoDlg, &m)) continue;
        const double dispatchStart = steadyMsNow();
        const uint64_t modalEventsBefore = gModal.events();
        TranslateMessage(&m);
        DispatchMessageW(&m);
        const double dispatchMs = steadyMsNow() - dispatchStart;
        gIterPump.dispatchMs += dispatchMs;
        // A dispatch that ran the system modal loop is logged as loop.modal.
        if (gModal.events() == modalEventsBefore)
            logLoopSlowCall("dispatch", m.message, dispatchMs);
    }
}

// H7b r1 (review item 5): the start-up pings (up to three attempts, 4 s
// timeout each) run on a worker so the window and its waiting card stay live
// meanwhile. This thread pumps messages and ticks the card, which says
// "Can't reach" after 5 s as it does before the first frame. A window closed
// in that time stops further attempts; the one in flight finishes first.
struct StartupPings {
    bool ready = false;
    double rttMs = 0.0;
    bool windowClosed = false;
};

static StartupPings startupPings(ControlChannel& control, HWND hwnd, double waitStartMs) {
    StartupPings r;
    std::atomic<bool> done{false};
    std::atomic<bool> stop{false};
    std::thread worker([&] {
        try {
            for (int attempt = 1; attempt <= 3 && !stop.load(); ++attempt) {
                double rtt = 0.0;
                if (control.ping(&rtt)) {
                    r.ready = true;
                    r.rttMs = rtt;
                    break;
                }
                logLine("control.startup_retry attempt=" + std::to_string(attempt));
                if (attempt < 3 && !stop.load()) Sleep(250);
            }
        } catch (const std::exception& e) {
            logLine(std::string("control.startup_ping_failed reason=") + e.what());
        }
        done.store(true);
    });
    while (!done.load()) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        if (r.windowClosed) continue;
        pumpMessages();
        if (gWindowClosed) {
            r.windowClosed = true;
            stop.store(true);
        } else {
            waitStatusTick(hwnd, 0, false, false, steadyMsNow() - waitStartMs);
        }
    }
    worker.join();  // r.ready and r.rttMs are read only after this
    return r;
}

// Windows 11 may slow a process whose window is in the background
// (EcoQoS) and ignore its 1 ms timer request while the window is occluded.
// The viewer keeps receiving video and NACK timing in the background, so
// opt out of both. Best effort: older Windows lacks the API.
static void optOutOfPowerThrottling() {
    struct ThrottlingState { ULONG Version, ControlMask, StateMask; };
    using SetInfoFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    const HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    const auto fn = k32 ? reinterpret_cast<SetInfoFn>(GetProcAddress(k32, "SetProcessInformation")) : nullptr;
    if (!fn) {
        logLine("process.power_throttling=unsupported");
        return;
    }
    constexpr int kProcessPowerThrottling = 4;      // PROCESS_INFORMATION_CLASS
    constexpr ULONG kExecutionSpeed = 0x1;           // PROCESS_POWER_THROTTLING_EXECUTION_SPEED
    constexpr ULONG kIgnoreTimerResolution = 0x4;    // PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
    ThrottlingState st{1, kExecutionSpeed | kIgnoreTimerResolution, 0};  // StateMask 0 = never throttle
    BOOL ok = fn(GetCurrentProcess(), kProcessPowerThrottling, &st, sizeof(st));
    if (!ok) {
        // Windows 10 knows only the execution-speed bit.
        st.ControlMask = kExecutionSpeed;
        ok = fn(GetCurrentProcess(), kProcessPowerThrottling, &st, sizeof(st));
    }
    logLine(std::string("process.power_throttling=opt_out ok=") + (ok ? "1" : "0") +
            " timer_bit=" + (ok && st.ControlMask != kExecutionSpeed ? "1" : "0") +
            (ok ? "" : " error=" + std::to_string(GetLastError())));
}

// How the CPU presenter draws the picture smaller than it is (--cpu-scale,
// review of #106 r5, item 3). Area: averaged on the video thread into a
// picture the drawn size (jl::AreaScaler), which WM_PAINT copies 1:1.
// Halftone: StretchDIBits HALFTONE inside WM_PAINT with frameMu_ held, as r4
// did (26.7 ms for 1920x1080 -> 1793x1008 in the lab, on the UI thread).
// Nearest: COLORONCOLOR, cheap but drops 1-pixel strokes (a '+' read as '-').
// At its own size or larger every mode draws nearest pixel in WM_PAINT.
enum class CpuScaleMode { Area, Halftone, Nearest };

static CpuScaleMode cpuScaleModeFromString(const std::string& s) {
    if (s == "halftone") return CpuScaleMode::Halftone;
    if (s == "nearest") return CpuScaleMode::Nearest;
    return CpuScaleMode::Area;
}

static const char* cpuScaleModeName(CpuScaleMode m) {
    switch (m) {
    case CpuScaleMode::Halftone: return "halftone";
    case CpuScaleMode::Nearest: return "nearest";
    default: return "area";
    }
}

// The CPU presenter's timings for the stats line and SUMMARY: pictures
// WM_PAINT put on the window (each converted frame once), the longest
// WM_PAINT and the longest video-thread scale, in microseconds. The *Win
// maxima are reset by each stats line.
struct CpuPaintStats {
    std::atomic<uint64_t> painted{0};
    std::atomic<uint32_t> paintUsWin{0}, paintUsAll{0};
    std::atomic<uint32_t> scaleUsWin{0}, scaleUsAll{0};
};
static CpuPaintStats gCpuStats;

static void raiseMaxUs(std::atomic<uint32_t>& m, double ms) {
    const uint32_t v = static_cast<uint32_t>(std::min(ms * 1000.0, 4.0e9));
    uint32_t cur = m.load(std::memory_order_relaxed);
    while (v > cur && !m.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}

// Area mode: WM_PAINT found no picture scaled to the window's size (the
// window was resized since). Main thread only; the main loop asks the video
// thread for one (CpuPresenter::rescale) and WM_PAINT draws nearest pixel
// until it is there.
static bool gCpuRescaleRequested = false;

class CpuPresenter {
public:
    // srcW x srcH is only the starting size (the default or negotiated one).
    // The decoder's output type sets the real picture through setLayout().
    CpuPresenter(HWND hwnd, UINT32 srcW, UINT32 srcH, UINT32 outW, UINT32 outH, CpuScaleMode mode)
        : hwnd_(hwnd), outW_(outW), outH_(outH), mode_(mode) {
        std::memset(&bmi_, 0, sizeof(bmi_));
        bmi_.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi_.bmiHeader.biPlanes = 1;
        bmi_.bmiHeader.biBitCount = 32;
        bmi_.bmiHeader.biCompression = BI_RGB;
        scaledBmi_ = bmi_;
        applyLayout(jl::Nv12Layout{srcW, srcH, srcW, srcH});
        gCpuPresenter = this;
        ensureBackBuffer(static_cast<int>(outW_), static_cast<int>(outH_));
        logLine("present.path=cpu-nv12-gdi-doublebuffer");
        logLine(std::string("present.cpu_scale=") + cpuScaleModeName(mode_) +
                (mode_ == CpuScaleMode::Area
                     ? std::string(" simd=") + (jl::AreaScaler::simdAvailable() ? "sse2" : "none")
                     : std::string()));
    }

    ~CpuPresenter() {
        if (memDC_) {
            if (oldBitmap_) SelectObject(memDC_, oldBitmap_);
            if (memBitmap_) DeleteObject(memBitmap_);
            DeleteDC(memDC_);
        }
        if (gCpuPresenter == this) gCpuPresenter = nullptr;
    }

    // Video thread, from the decoder's output type (start and every stream
    // change). The picture follows the stream size: issue #93.
    void setLayout(const jl::Nv12Layout& layout) {
        bool resized = false;
        {
            std::lock_guard<std::mutex> lk(frameMu_);
            resized = applyLayout(layout);
        }
        // The old picture is gone (nothing drawn until the next convert):
        // hands over "not scaled" so WM_PAINT stops drawing it too.
        if (resized && mode_ == CpuScaleMode::Area) scaleForWindow();
        std::ostringstream os;
        os << "cpu.nv12_layout stride=" << layout.stride << " storageHeight=" << layout.storageHeight
           << " picture=" << layout.width << "x" << layout.height << "+" << layout.offsetX << "+"
           << layout.offsetY << (jl::nv12LayoutUsable(layout) ? "" : " usable=0");
        logLine(os.str());
        if (resized) {
            std::ostringstream src;
            src << "present.source_active=" << layout.width << "x" << layout.height
                << " surface=" << layout.stride << "x" << layout.storageHeight;
            logLine(src.str());
        }
    }

    // Video thread only (the same thread calls setLayout).
    UINT32 pictureWidth() const { return frame_.width(); }
    UINT32 pictureHeight() const { return frame_.height(); }

    uint64_t presented() const { return presented_; }
    uint64_t busyDrops() const { return 0; }
    // H7b: the MR02 frame id and stream generation of the newest frame
    // WM_PAINT drew (fid 0: none).
    jl::StreamFrame presentedFrame() const {
        std::lock_guard<std::mutex> lk(paintedMu_);
        return paintedFrame_;
    }
    uint64_t nonDxgiDrops() const { return bufferDrops_; }
    double avgPresentMs() const { return presented_ ? totalMs_ / double(presented_) : 0.0; }
    double maxPresentMs() const { return maxMs_; }

    // frame: the MR02 frame id (0: unknown) and stream generation of the
    // picture, for FRAME_SHOWN once paintToDc has put it on screen.
    void present(IMFSample* sample, jl::StreamFrame frame) {
        if (!sample || gWindowClosed) return;
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) {
            ++bufferDrops_;
            return;
        }

        BYTE* data = nullptr;
        DWORD maxLen = 0, curLen = 0;
        if (FAILED(buffer->Lock(&data, &maxLen, &curLen))) {
            ++bufferDrops_;
            return;
        }
        const auto t0 = std::chrono::steady_clock::now();
        {
            // present() runs on the video thread, paintToDc() on the main
            // thread (WM_PAINT): frame_ and bmi_ are shared.
            std::lock_guard<std::mutex> lk(frameMu_);
            // Refuses a buffer shorter than the layout needs, so no read
            // goes past curLen.
            if (!frame_.convert(data, curLen)) {
                buffer->Unlock();
                ++bufferDrops_;
                return;
            }
            pendingFrame_ = frame;
            pendingSeq_ = ++convertedSeq_;
            if (presented_ == 0) logFirstFrameStats(data, curLen);
            // The BMP is a picture of the Mac screen: debug mode only.
            if (presented_ == 0 && debugMode()) dumpFirstFrameBmp();
        }
        buffer->Unlock();
        if (mode_ == CpuScaleMode::Area) scaleForWindow();
        drawFrame();
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        ++presented_;
        totalMs_ += ms;
        maxMs_ = std::max(maxMs_, ms);

        if (presented_ == 1) {
            std::ostringstream os;
            os << "FIRST_PRESENT cpu-nv12-gdi size=" << frame_.width() << "x" << frame_.height();
            logLine(os.str());
        }
    }

    // Video thread (VideoPipeline::repaint): area mode, WM_PAINT found no
    // picture scaled to the window's size. Scales the newest frame again.
    void rescale() {
        if (mode_ != CpuScaleMode::Area || gWindowClosed) return;
        scaleForWindow();
        drawFrame();
    }

    void paintToDc(HDC dc) {
        const auto paintStart = std::chrono::steady_clock::now();
        RECT client{};
        GetClientRect(hwnd_, &client);
        const int cw = std::max<LONG>(1, client.right - client.left);
        const int ch = std::max<LONG>(1, client.bottom - client.top);
        ensureBackBuffer(cw, ch);
        if (!memDC_) return;

        RECT fill{0, 0, cw, ch};
        FillRect(memDC_, &fill, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        // H7b: FRAME_SHOWN. Review of #106 r2 (item 2): the frame counts as
        // shown only once it was drawn into the back buffer and that went
        // to the window, both without error; not when the paint began.
        jl::StreamFrame drawn;
        uint64_t drawnSeq = 0;
        if (!drawScaled(cw, ch, drawn, drawnSeq)) {
            std::lock_guard<std::mutex> lk(frameMu_);
            drawFromFrame(cw, ch, drawn, drawnSeq);
        }
        if (BitBlt(dc, 0, 0, cw, ch, memDC_, 0, 0, SRCCOPY) && drawnSeq != 0) {
            if (drawn.fid != 0) {
                std::lock_guard<std::mutex> lk(paintedMu_);
                paintedFrame_ = drawn;
            }
            if (drawnSeq != paintedSeq_) {
                paintedSeq_ = drawnSeq;
                gCpuStats.painted.fetch_add(1, std::memory_order_relaxed);
            }
        }
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - paintStart).count();
        raiseMaxUs(gCpuStats.paintUsWin, ms);
        raiseMaxUs(gCpuStats.paintUsAll, ms);
    }

private:
    // Caller holds frameMu_ (or is the constructor). True when resized.
    bool applyLayout(const jl::Nv12Layout& layout) {
        const bool resized = frame_.setLayout(layout);
        bmi_.bmiHeader.biWidth = static_cast<LONG>(layout.width);
        bmi_.bmiHeader.biHeight = -static_cast<LONG>(layout.height);
        return resized;
    }

    // Video thread, area mode: scales the newest frame to the size WM_PAINT
    // draws it in and hands it over. frame_ is written on this thread only,
    // so it is read here without frameMu_ (WM_PAINT only reads it as well).
    // Drawn at its own size or larger, or with no picture, it hands over
    // "not scaled" and WM_PAINT draws frame_ itself.
    void scaleForWindow() {
        work_.scaled = false;
        RECT client{};
        if (frame_.hasPicture() && GetClientRect(hwnd_, &client)) {
            const int cw = std::max<LONG>(1, client.right - client.left);
            const int ch = std::max<LONG>(1, client.bottom - client.top);
            const int srcW = static_cast<int>(frame_.width());
            const int srcH = static_cast<int>(frame_.height());
            // The rectangle WM_PAINT and the pointer use (sendAbsolutePointer).
            const jl::FitRect r = jl::fitPicture(cw, ch, srcW, srcH);
            if (jl::pictureScale(r, srcW, srcH) == jl::PictureScale::Average &&
                scaler_.prepare(srcW, srcH, r.w, r.h)) {
                const auto t0 = std::chrono::steady_clock::now();
                work_.px.resize(static_cast<size_t>(r.w) * static_cast<size_t>(r.h) * 4);
                scaler_.scale(frame_.bgra().data(), static_cast<size_t>(srcW) * 4, work_.px.data(),
                              static_cast<size_t>(r.w) * 4);
                const double ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
                raiseMaxUs(gCpuStats.scaleUsWin, ms);
                raiseMaxUs(gCpuStats.scaleUsAll, ms);
                work_.scaled = true;
                work_.w = r.w;
                work_.h = r.h;
                work_.srcW = srcW;
                work_.srcH = srcH;
                work_.frame = pendingFrame_;
                work_.seq = pendingSeq_;
                if (r.w != scaleLoggedW_ || r.h != scaleLoggedH_ || srcW != scaleLoggedSrcW_ ||
                    srcH != scaleLoggedSrcH_) {
                    scaleLoggedW_ = r.w;
                    scaleLoggedH_ = r.h;
                    scaleLoggedSrcW_ = srcW;
                    scaleLoggedSrcH_ = srcH;
                    std::ostringstream os;
                    os << "present.scale=area picture=" << srcW << "x" << srcH << " drawn=" << r.w << "x"
                       << r.h << " scale_ms=" << ms << " thread=video";
                    logLine(os.str());
                }
            }
        }
        std::lock_guard<std::mutex> lk(scaledMu_);
        std::swap(work_, ready_);
        readyFresh_ = true;
    }

    // Paint thread, area mode: takes the newest picture the video thread
    // handed over and copies it 1:1 when it was made for this window size.
    // False: the caller draws from frame_.
    bool drawScaled(int cw, int ch, jl::StreamFrame& drawn, uint64_t& drawnSeq) {
        if (mode_ != CpuScaleMode::Area) return false;
        {
            std::lock_guard<std::mutex> lk(scaledMu_);
            if (readyFresh_) {
                std::swap(ready_, ui_);
                readyFresh_ = false;
            }
        }
        if (!ui_.scaled) return false;
        const jl::FitRect r = jl::fitPicture(cw, ch, ui_.srcW, ui_.srcH);
        if (r.w != ui_.w || r.h != ui_.h) return false;  // resized since; drawFromFrame asks again
        scaledBmi_.bmiHeader.biWidth = static_cast<LONG>(ui_.w);
        scaledBmi_.bmiHeader.biHeight = -static_cast<LONG>(ui_.h);
        SetStretchBltMode(memDC_, COLORONCOLOR);
        const int lines = StretchDIBits(memDC_, r.x, r.y, r.w, r.h, 0, 0, ui_.w, ui_.h, ui_.px.data(),
                                        &scaledBmi_, DIB_RGB_COLORS, SRCCOPY);
        if (lines != 0 && lines != static_cast<int>(GDI_ERROR)) {
            drawn = ui_.frame;
            drawnSeq = ui_.seq;
        }
        return true;
    }

    // Paint thread, frameMu_ held: draws frame_ itself. Halftone mode
    // averages here, as r4 did. Otherwise nearest pixel: exact at the
    // picture's own size or larger, and in area mode drawn smaller only
    // until the video thread has a picture of the new size.
    void drawFromFrame(int cw, int ch, jl::StreamFrame& drawn, uint64_t& drawnSeq) {
        if (!frame_.hasPicture()) return;
        const int srcW = static_cast<int>(frame_.width());
        const int srcH = static_cast<int>(frame_.height());
        // The pointer maps through the same rectangle (sendAbsolutePointer).
        const jl::FitRect r = jl::fitPicture(cw, ch, srcW, srcH);
        // Drawn smaller than it is, nearest pixel (COLORONCOLOR) drops
        // whole picture columns and a 1-pixel stroke with them (a '+'
        // read as '-'); HALFTONE averages the pixels each one covers.
        const bool smaller = jl::pictureScale(r, srcW, srcH) == jl::PictureScale::Average;
        const bool halftone = smaller && mode_ == CpuScaleMode::Halftone;
        const bool stopgap = smaller && mode_ == CpuScaleMode::Area;
        if (stopgap) gCpuRescaleRequested = true;
        if (halftone) {
            SetStretchBltMode(memDC_, HALFTONE);
            SetBrushOrgEx(memDC_, 0, 0, nullptr);  // required after setting HALFTONE
        } else {
            SetStretchBltMode(memDC_, COLORONCOLOR);
        }
        const auto t0 = std::chrono::steady_clock::now();
        const int lines = StretchDIBits(memDC_, r.x, r.y, r.w, r.h,
            0, 0, srcW, srcH,
            frame_.bgra().data(), &bmi_, DIB_RGB_COLORS, SRCCOPY);
        // 0 (or GDI_ERROR): nothing drawn; a count, negative for a
        // mirrored picture, otherwise.
        if (lines != 0 && lines != static_cast<int>(GDI_ERROR)) {
            drawn = pendingFrame_;
            drawnSeq = pendingSeq_;
        }
        const char* name = halftone ? "halftone" : "nearest";
        if (name != loggedName_ || stopgap != loggedStopgap_ || r.w != loggedW_ || r.h != loggedH_ ||
            srcW != loggedSrcW_ || srcH != loggedSrcH_) {
            loggedName_ = name;
            loggedStopgap_ = stopgap;
            loggedW_ = r.w;
            loggedH_ = r.h;
            loggedSrcW_ = srcW;
            loggedSrcH_ = srcH;
            const double ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
            std::ostringstream os;
            os << "present.scale=" << name << " picture=" << srcW << "x" << srcH << " drawn=" << r.w << "x"
               << r.h << " stretch_ms=" << ms << " thread=paint" << (stopgap ? " until=rescaled" : "");
            logLine(os.str());
        }
    }

    void ensureBackBuffer(int width, int height) {
        if (memDC_ && memBitmap_ && width == backW_ && height == backH_) return;
        if (memDC_) {
            if (oldBitmap_) SelectObject(memDC_, oldBitmap_);
            if (memBitmap_) DeleteObject(memBitmap_);
            DeleteDC(memDC_);
            memDC_ = nullptr;
            memBitmap_ = nullptr;
            oldBitmap_ = nullptr;
        }
        HDC windowDC = GetDC(hwnd_);
        if (!windowDC) return;
        memDC_ = CreateCompatibleDC(windowDC);
        memBitmap_ = CreateCompatibleBitmap(windowDC, width, height);
        ReleaseDC(hwnd_, windowDC);
        if (!memDC_ || !memBitmap_) {
            if (memBitmap_) DeleteObject(memBitmap_);
            if (memDC_) DeleteDC(memDC_);
            memDC_ = nullptr;
            memBitmap_ = nullptr;
            return;
        }
        oldBitmap_ = static_cast<HBITMAP>(SelectObject(memDC_, memBitmap_));
        backW_ = width;
        backH_ = height;
    }

    void logFirstFrameStats(const uint8_t* nv12, size_t curLen) {
        uint8_t ymin = 255, ymax = 0, umin = 255, umax = 0, vmin = 255, vmax = 0;
        uint64_t ysum = 0, usum = 0, vsum = 0, yc = 0, uvc = 0;
        // Called after a successful convert(): the layout fits in curLen.
        // Samples the picture area only (from its offset).
        const jl::Nv12Layout& l = frame_.layout();
        const uint8_t* uv = nv12 + static_cast<size_t>(l.stride) * l.storageHeight;
        for (UINT y = 0; y < l.height; y += 4) {
            const uint8_t* row = nv12 + static_cast<size_t>(l.offsetY + y) * l.stride + l.offsetX;
            for (UINT x = 0; x < l.width; x += 4) { ymin = std::min(ymin, row[x]); ymax = std::max(ymax, row[x]); ysum += row[x]; ++yc; }
        }
        for (UINT y = 0; y < l.height / 2; y += 2) {
            const uint8_t* row = uv + static_cast<size_t>(l.offsetY / 2 + y) * l.stride + (l.offsetX & ~1u);
            for (UINT x = 0; x + 1 < l.width; x += 4) {
                umin = std::min(umin, row[x]); umax = std::max(umax, row[x]); usum += row[x];
                vmin = std::min(vmin, row[x + 1]); vmax = std::max(vmax, row[x + 1]); vsum += row[x + 1]; ++uvc;
            }
        }
        std::ostringstream os;
        os << "firstframe.nv12 len=" << curLen
           << " Y=" << int(ymin) << ".." << int(ymax) << " avg=" << (yc ? double(ysum)/yc : 0)
           << " U=" << int(umin) << ".." << int(umax) << " avg=" << (uvc ? double(usum)/uvc : 0)
           << " V=" << int(vmin) << ".." << int(vmax) << " avg=" << (uvc ? double(vsum)/uvc : 0);
        logLine(os.str());
    }

    void dumpFirstFrameBmp() {
        const std::string path = tempLogPath("jerislink-first-frame.bmp");
        BITMAPFILEHEADER fh{};
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        const std::vector<uint8_t>& bgra = frame_.bgra();
        fh.bfSize = fh.bfOffBits + static_cast<DWORD>(bgra.size());
        BITMAPINFOHEADER ih = bmi_.bmiHeader;
        ih.biSizeImage = static_cast<DWORD>(bgra.size());
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
        f.write(reinterpret_cast<const char*>(&ih), sizeof(ih));
        f.write(reinterpret_cast<const char*>(bgra.data()), static_cast<std::streamsize>(bgra.size()));
        f.flush();
        logLine("firstframe.bmp=" + std::string(path));
    }

    // Called on the video thread: only invalidate. The main thread paints on
    // its next message pump (UpdateWindow from here would block this thread
    // on the main thread).
    void drawFrame() {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    HWND hwnd_ = nullptr;
    UINT32 outW_, outH_;
    BITMAPINFO bmi_{};
    HDC memDC_ = nullptr;
    HBITMAP memBitmap_ = nullptr;
    HBITMAP oldBitmap_ = nullptr;
    int backW_ = 0;
    int backH_ = 0;
    std::mutex frameMu_;  // frame_, bmi_, pendingFrame_ and pendingSeq_ (written on the video thread)
    jl::Nv12ToBgra frame_;
    jl::StreamFrame pendingFrame_;            // the frame id and stream generation of frame_
    uint64_t pendingSeq_ = 0;                 // frame_'s convert (1, 2, ...; 0: none)
    uint64_t convertedSeq_ = 0;               // video thread
    mutable std::mutex paintedMu_;           // paintedFrame_: the paint thread writes, the UI thread reads
    jl::StreamFrame paintedFrame_;            // H7b: of the newest frame painted to the window
    uint64_t paintedSeq_ = 0;                 // paint thread: the convert last counted as painted
    uint64_t presented_ = 0;
    uint64_t bufferDrops_ = 0;
    double totalMs_ = 0.0;
    double maxMs_ = 0.0;
    // The draw and sizes last logged as present.scale (paint thread only).
    const char* loggedName_ = nullptr;
    bool loggedStopgap_ = false;
    int loggedW_ = -1, loggedH_ = -1, loggedSrcW_ = -1, loggedSrcH_ = -1;

    // Area mode. The video thread scales into work_ and swaps it with
    // ready_; WM_PAINT swaps the newest ready_ into ui_ and copies that.
    // scaledMu_ guards ready_ and readyFresh_ only (pointer swaps), so
    // WM_PAINT never waits for a convert or a scale.
    struct Scaled {
        std::vector<uint8_t> px;  // w x h top-down BGRA
        bool scaled = false;      // false: WM_PAINT draws frame_ itself
        int w = 0, h = 0;
        int srcW = 0, srcH = 0;   // the picture it was made from
        jl::StreamFrame frame;
        uint64_t seq = 0;
    };
    CpuScaleMode mode_ = CpuScaleMode::Area;
    jl::AreaScaler scaler_;  // video thread
    Scaled work_;            // video thread
    Scaled ready_;           // scaledMu_
    bool readyFresh_ = false;  // scaledMu_
    std::mutex scaledMu_;
    Scaled ui_;              // paint thread
    BITMAPINFO scaledBmi_{};  // paint thread
    int scaleLoggedW_ = -1, scaleLoggedH_ = -1, scaleLoggedSrcW_ = -1, scaleLoggedSrcH_ = -1;  // video thread
};

static void paintCpuFrame(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    if (dc) {
        if (gHardwarePresenterActive) {
            // DXGI owns the client area while the hardware presenter is
            // active. Validate WM_PAINT without painting over the swapchain
            // and ask the main loop to present the newest frame again.
            gHardwareRepaintRequested = true;
        } else if (CpuPresenter* cpu = gCpuPresenter.load()) {
            cpu->paintToDc(dc);
        } else {
            RECT r{};
            GetClientRect(hwnd, &r);
#ifdef JERISLINK_UI_SNAPSHOT
            // CI snapshots: coloured bars stand in for video, so the
            // overlay's translucency shows in the PNGs.
            static const COLORREF kBars[] = {RGB(200, 200, 200), RGB(200, 200, 0),
                                             RGB(0, 200, 200),   RGB(0, 200, 0),
                                             RGB(200, 0, 200),   RGB(200, 0, 0),
                                             RGB(0, 0, 200),     RGB(16, 16, 16)};
            const LONG n = static_cast<LONG>(sizeof(kBars) / sizeof(kBars[0]));
            for (LONG i = 0; i < n; ++i) {
                RECT b{r.left + (r.right - r.left) * i / n, r.top,
                       r.left + (r.right - r.left) * (i + 1) / n, r.bottom};
                HBRUSH br = CreateSolidBrush(kBars[i]);
                FillRect(dc, &b, br);
                DeleteObject(br);
            }
#else
            FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
#endif
        }
        EndPaint(hwnd, &ps);
    }
}

class MfCpuDecoder {
public:
    MfCpuDecoder(CpuPresenter& presenter, UINT32 width, UINT32 height, UINT32 fps,
                 JerisVideoCodec codec)
        : presenter_(presenter), width_(width), height_(height), fps_(fps), codec_(codec) {
        createDecoder();
    }
    ~MfCpuDecoder() {
        if (decoder_ && !finished_) {
            decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        }
    }

    bool hardwarePath() const { return false; }
    uint64_t decodedFrames() const { return decodedFrames_; }
    uint64_t streamChanges() const { return streamChanges_; }
    uint64_t inputBackpressure() const { return inputBackpressure_; }

    // The picture size from the stream's SPS (after cropping). Used to trim
    // the alignment rows when the output type has no display aperture.
    void setSizeHint(UINT32 w, UINT32 h) {
        if (w == hintW_ && h == hintH_) return;
        hintW_ = w;
        hintH_ = h;
        if (haveOutput_) applyLayout();
    }

    void resetForNewStream() {
        if (!decoder_) return;
        check(decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0), "decoder flush");
        check(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "decoder restart stream");
        logLine("decoder.stream_reset");
    }

    // streamGen: the control connection generation of the frame's first
    // packet (Review of #106 r13, item 1).
    void submit(uint64_t frameId, uint64_t streamGen, const std::vector<uint8_t>& annexB, bool discontinuity) {
        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        check(MFCreateSample(&sample), "MFCreateSample");
        check(MFCreateMemoryBuffer(static_cast<DWORD>(annexB.size()), &buffer), "MFCreateMemoryBuffer");
        BYTE* dst = nullptr;
        DWORD maxLen = 0, curLen = 0;
        check(buffer->Lock(&dst, &maxLen, &curLen), "buffer Lock");
        std::memcpy(dst, annexB.data(), annexB.size());
        buffer->Unlock();
        check(buffer->SetCurrentLength(static_cast<DWORD>(annexB.size())), "SetCurrentLength");
        check(sample->AddBuffer(buffer.Get()), "AddBuffer");

        // The decoder keeps only the sample time: it carries a decode
        // number, which finds the frame id and stream generation again on
        // output (FrameTags). Review of #106 r13 (item 1).
        const LONGLONG t = static_cast<LONGLONG>(
            jl::hostinfo::frameSampleTime(tags_.submit(jl::StreamFrame{frameId, streamGen}), fps_));
        const LONGLONG d = static_cast<LONGLONG>(10000000ULL / fps_);
        sample->SetSampleTime(t);
        sample->SetSampleDuration(d);
        if (discontinuity) sample->SetUINT32(MFSampleExtension_Discontinuity, TRUE);

        HRESULT hr = decoder_->ProcessInput(0, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            ++inputBackpressure_;
            drain();
            hr = decoder_->ProcessInput(0, sample.Get(), 0);
        }
        check(hr, "decoder ProcessInput");
        drain();
    }

    void finish() {
        if (finished_) return;
        check(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0), "NOTIFY_END_OF_STREAM");
        check(decoder_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "COMMAND_DRAIN");
        drain();
        check(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0), "NOTIFY_END_STREAMING");
        finished_ = true;
    }

private:
    void drain() {
        for (;;) {
            MFT_OUTPUT_STREAM_INFO osi{};
            check(decoder_->GetOutputStreamInfo(0, &osi), "GetOutputStreamInfo");
            ComPtr<IMFSample> clientSample;
            ComPtr<IMFMediaBuffer> clientBuffer;
            MFT_OUTPUT_DATA_BUFFER odb{};
            if ((osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) == 0 &&
                (osi.dwFlags & MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES) == 0) {
                check(MFCreateSample(&clientSample), "MFCreateSample output");
                const DWORD cb = std::max<DWORD>(osi.cbSize, width_ * height_ * 3 / 2);
                check(MFCreateMemoryBuffer(cb, &clientBuffer), "MFCreateMemoryBuffer output");
                check(clientSample->AddBuffer(clientBuffer.Get()), "AddBuffer output");
                odb.pSample = clientSample.Get();
            }
            DWORD status = 0;
            HRESULT hr = decoder_->ProcessOutput(0, 1, &odb, &status);
            if (odb.pEvents) odb.pEvents->Release();
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return;
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                ++streamChanges_;
                setOutputType();
                continue;
            }
            check(hr, "decoder ProcessOutput");
            if (odb.pSample) {
                ++decodedFrames_;
                LONGLONG sampleTime = 0;
                const jl::StreamFrame frame =
                    SUCCEEDED(odb.pSample->GetSampleTime(&sampleTime))
                        ? tags_.find(jl::hostinfo::frameIdFromSampleTime(sampleTime, fps_))
                        : jl::StreamFrame{};
                presenter_.present(odb.pSample, frame);
            }
            if (odb.pSample && odb.pSample != clientSample.Get()) odb.pSample->Release();
        }
    }

    void createDecoder() {
        std::string decoderName;
        decoder_ = createJerisMfDecoder(codec_, false, &decoderName);
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(decoder_->GetAttributes(&attrs))) {
            attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        }

        ComPtr<IMFMediaType> input;
        check(MFCreateMediaType(&input), "MFCreateMediaType input");
        check(input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "input major type");
        check(input->SetGUID(MF_MT_SUBTYPE, jerisVideoCodecInputSubtype(codec_)), "input subtype");
        check(MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE, width_, height_), "input frame size");
        check(MFSetAttributeRatio(input.Get(), MF_MT_FRAME_RATE, fps_, 1), "input frame rate");
        check(input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive), "input interlace");
        check(decoder_->SetInputType(0, input.Get(), 0), "SetInputType");
        setOutputType();
        check(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "BEGIN_STREAMING");
        check(decoder_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "START_OF_STREAM");
        logLine("decoder.mft=" + decoderName);
        logLine(std::string("decoder.backend=cpu-mf-") + jerisVideoCodecName(codec_) + "-nv12");
    }

    void setOutputType() {
        ComPtr<IMFMediaType> chosen;
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> t;
            HRESULT hr = decoder_->GetOutputAvailableType(0, i, &t);
            if (hr == MF_E_NO_MORE_TYPES) break;
            check(hr, "GetOutputAvailableType");
            GUID subtype{};
            if (SUCCEEDED(t->GetGUID(MF_MT_SUBTYPE, &subtype)) && subtype == MFVideoFormat_NV12) {
                chosen = t;
                break;
            }
        }
        if (!chosen) throw std::runtime_error("decoder did not offer NV12 output");
        check(decoder_->SetOutputType(0, chosen.Get(), 0), "SetOutputType NV12");

        UINT32 mtW = 0, mtH = 0;
        (void)MFGetAttributeSize(chosen.Get(), MF_MT_FRAME_SIZE, &mtW, &mtH);
        if (!mtW || !mtH) {
            mtW = width_;
            mtH = height_;
        }
        UINT32 strideValue = 0;
        if (FAILED(chosen->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideValue)) || strideValue == 0) {
            LONG computedStride = 0;
            if (SUCCEEDED(MFGetStrideForBitmapInfoHeader(MFVideoFormat_NV12.Data1, mtW, &computedStride))) {
                strideValue = static_cast<UINT32>(computedStride < 0 ? -computedStride : computedStride);
            } else {
                strideValue = mtW;
            }
        }
        // MF_MT_DEFAULT_STRIDE is a signed value stored as UINT32.
        if (static_cast<INT32>(strideValue) < 0) strideValue = static_cast<UINT32>(-static_cast<INT32>(strideValue));
        // All display areas with their offsets; cpu_frame.hpp picks one by
        // the Media Foundation rule (pan/scan only when enabled).
        auto readArea = [&](const GUID& key) {
            jl::Nv12Area a;
            MFVideoArea area{};
            UINT32 bytes = 0;
            if (SUCCEEDED(chosen->GetBlob(key, reinterpret_cast<UINT8*>(&area), sizeof(area), &bytes)) &&
                bytes == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
                a.present = true;
                a.x = area.OffsetX.value;
                a.y = area.OffsetY.value;
                a.w = static_cast<int32_t>(area.Area.cx);
                a.h = static_cast<int32_t>(area.Area.cy);
            }
            return a;
        };
        jl::Nv12Apertures apertures;
        apertures.panScanEnabled = MFGetAttributeUINT32(chosen.Get(), MF_MT_PAN_SCAN_ENABLED, FALSE) != FALSE;
        apertures.panScan = readArea(MF_MT_PAN_SCAN_APERTURE);
        apertures.minimumDisplay = readArea(MF_MT_MINIMUM_DISPLAY_APERTURE);
        apertures.geometric = readArea(MF_MT_GEOMETRIC_APERTURE);
        jl::Nv12Area area;
        const jl::Nv12AreaSource source = jl::pickNv12Area(apertures, &area);
        outW_ = mtW;
        outH_ = mtH;
        outStride_ = strideValue;
        area_ = area;
        haveOutput_ = true;
        std::ostringstream os;
        os << "decoder.output=NV12 " << mtW << "x" << mtH << " stride=" << strideValue
           << " aperture=" << area.w << "x" << area.h << "+" << area.x << "+" << area.y
           << " aperture_source=" << jl::nv12AreaSourceName(source)
           << " pan_scan_enabled=" << (apertures.panScanEnabled ? 1 : 0);
        logLine(os.str());
        applyLayout();
    }

    void applyLayout() {
        presenter_.setLayout(jl::cpuNv12Layout(outW_, outH_, outStride_, area_, hintW_, hintH_));
    }

    CpuPresenter& presenter_;
    UINT32 width_, height_, fps_;
    jl::FrameTags tags_;  // decode number -> frame id and stream generation
    // The current output type (setOutputType) and the SPS size hint.
    bool haveOutput_ = false;
    UINT32 outW_ = 0, outH_ = 0, outStride_ = 0;
    jl::Nv12Area area_;
    UINT32 hintW_ = 0, hintH_ = 0;
    JerisVideoCodec codec_ = JerisVideoCodec::H264;
    ComPtr<IMFTransform> decoder_;
    bool finished_ = false;
    uint64_t decodedFrames_ = 0;
    uint64_t streamChanges_ = 0;
    uint64_t inputBackpressure_ = 0;
};

class VideoPipeline {
public:
    VideoPipeline(HWND hwnd, UINT32 width, UINT32 height, UINT32 fps,
                  const std::string& requestedBackend, const std::string& codecName,
                  const std::string& presentMode,
                  const std::string& cpuScale = "area",
                  bool allowTearing = false,
                  const std::atomic<bool>* tearingWindow = nullptr)
        : hwnd_(hwnd), width_(width), height_(height), fps_(fps), cpuScale_(cpuScaleModeFromString(cpuScale)),
          requestedBackend_(requestedBackend), codec_(jerisVideoCodecFromString(codecName)) {
        logLine("video.backend.requested=" + requestedBackend_);
        logLine(std::string("video.codec=") + jerisVideoCodecName(codec_));
        if (requestedBackend_ != "cpu") {
            try {
                logLine("gpu.init=attempt");
                hardware_ = std::make_unique<HardwareVideoPipeline>(
                    hwnd_, width_, height_, fps_, codec_,
                    [](const std::string& message) { logLine(message); }, presentMode, allowTearing,
                    tearingWindow);
                adapterName_ = hardware_->adapterName();
                tearingSwapChain_.store(hardware_->tearingSwapChain(), std::memory_order_relaxed);
                gHardwarePresenterActive = true;
                logLine("video.backend.active=hardware-d3d11-video-processor");
                return;
            } catch (const std::exception& e) {
                ++fallbacks_;
                logLine(std::string("gpu.init_failed reason=") + e.what());
                if (codec_ == JerisVideoCodec::HEVC) {
                    logLine("gpu.fallback=blocked reason=hevc-requires-hardware");
                    throw;
                }
                logLine("gpu.fallback=cpu-gdi reason=initialization");
            }
        }
        startCpu();
    }

    ~VideoPipeline() {
        gHardwarePresenterActive = false;
    }

    void submit(uint64_t frameId, uint64_t streamGen, const std::vector<uint8_t>& annexB,
                bool discontinuity, bool keyFrame) {
        noteH264Frame(frameId, annexB, discontinuity, keyFrame);
        if (hardware_) {
            try {
                hardware_->submit(frameId, streamGen, annexB, discontinuity);
                reportActiveSize(hardware_->activeWidth(), hardware_->activeHeight());
                return;
            } catch (const std::exception& e) {
                noteDecodeError("gpu", frameId, annexB, e.what());
                logLine(std::string("gpu.runtime_failure reason=") + e.what());
                fallbackToCpu();
            }
        }

        if (waitingForCpuKeyframe_) {
            if (!keyFrame) {
                // Review of #106 r6 (item 1): ask again now and then (the
                // request is a datagram).
                if (++keyframeWaitDrops_ % 30 == 0) {
                    std::lock_guard<std::mutex> lk(gVideoInfo.mu);
                    gVideoInfo.keyframeWanted = true;
                }
                return;
            }
            waitingForCpuKeyframe_ = false;
            discontinuity = true;
            logLine("gpu.fallback_keyframe_reacquired fid=" + std::to_string(frameId));
        }
        try {
            cpuDecoder_->setSizeHint(spsW_, spsH_);
            cpuDecoder_->submit(frameId, streamGen, annexB, discontinuity);
        } catch (const std::exception& e) {
            noteDecodeError("cpu", frameId, annexB, e.what());
            throw;
        }
        // The CPU picture follows the decoder too: mouse mapping uses it.
        reportActiveSize(cpuPresenter_->pictureWidth(), cpuPresenter_->pictureHeight());
    }

    // Video thread: the decoded picture size, sent once per change to the
    // main thread (input mapping, connection info).
    void reportActiveSize(UINT32 activeW, UINT32 activeH) {
        if (!activeW || !activeH || (activeW == reportedW_ && activeH == reportedH_)) return;
        reportedW_ = activeW;
        reportedH_ = activeH;
        {
            // Applied to gRemoteWidth/Height on the main thread.
            std::lock_guard<std::mutex> lk(gVideoInfo.mu);
            gVideoInfo.sizeChanged = true;
            gVideoInfo.width = activeW;
            gVideoInfo.height = activeH;
        }
        logLine("input.remote_size=" + std::to_string(activeW) + "x" + std::to_string(activeH));
    }

    // H.264 diagnostics for the green-line investigation. Slice summaries only
    // with JERISLINK_DEBUG=1 and within a line budget (first frames, keyframes,
    // discontinuities, layout changes, else once per second, 600 lines max).
    // A discontinuity that does not start on an IDR is logged always, capped.
    void noteH264Frame(uint64_t frameId, const std::vector<uint8_t>& annexB,
                       bool discontinuity, bool keyFrame) {
        if (codec_ != JerisVideoCodec::H264) return;
        const bool debug = debugMode();
        if (!debug && !discontinuity && !keyFrame) return;
        const jl::h264::FrameSummary summary = jl::h264::summarizeAnnexB(annexB);
        if (summary.spsWidth > 0 && summary.spsHeight > 0) {
            spsW_ = static_cast<UINT32>(summary.spsWidth);
            spsH_ = static_cast<UINT32>(summary.spsHeight);
        }
        // The decoder starts at width_ x height_ (from the host ACK or --width/
        // --height). A different SPS size made the H.264 MFT present undecoded
        // (green) rows when the host capped 4352x2448 to 3840x2160. Always on, capped.
        if (summary.spsWidth > 0 && spsMismatchLines_ < kCappedLines &&
            (static_cast<UINT32>(summary.spsWidth) != width_ || static_cast<UINT32>(summary.spsHeight) != height_)) {
            ++spsMismatchLines_;
            logLine("decoder.sps_size_mismatch fid=" + std::to_string(frameId) + " sps=" +
                    std::to_string(summary.spsWidth) + "x" + std::to_string(summary.spsHeight) +
                    " init=" + std::to_string(width_) + "x" + std::to_string(height_));
        }
        if (!debug && !discontinuity) return;
        if (discontinuity && !summary.idr() && nonIdrDiscontinuityLines_ < kCappedLines) {
            ++nonIdrDiscontinuityLines_;
            logLine("decoder.discontinuity_non_idr fid=" + std::to_string(frameId) + " " + summary.line());
        }
        if (!debug) return;
        const double nowMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        bool layoutChanged = false;
        if (!sliceLog_.take(summary.layout(), keyFrame, discontinuity, nowMs, &layoutChanged)) return;
        std::string line = "h264.slices fid=" + std::to_string(frameId) +
                           " disc=" + (discontinuity ? "1" : "0") +
                           " key=" + (keyFrame ? "1" : "0") + " " + summary.line();
        if (layoutChanged) line += " layout_changed=1";
        if (sliceLog_.lastSkipped()) line += " skipped=" + std::to_string(sliceLog_.lastSkipped());
        logLine(line);
    }

    // Always on, capped: what the failing access unit looked like.
    void noteDecodeError(const char* path, uint64_t frameId, const std::vector<uint8_t>& annexB,
                         const char* reason) {
        if (decodeErrorLines_ >= kCappedLines) return;
        ++decodeErrorLines_;
        std::string line = std::string("decoder.error path=") + path + " fid=" + std::to_string(frameId) +
                           " codec=" + jerisVideoCodecName(codec_) + " reason=" + reason;
        if (codec_ == JerisVideoCodec::H264) line += " " + jl::h264::summarizeAnnexB(annexB).line();
        else line += " bytes=" + std::to_string(annexB.size());
        logLine(line);
    }

    // Hardware path only (the CPU path paints synchronously). Non-blocking.
    // hostReadsFrameShown: the host lets input onto a new desktop only after
    // FRAME_SHOWN (review of #106 r6, item 1: a stalled confirmation is
    // bounded, recoverConfirm()).
    void servicePresent(bool hostReadsFrameShown) {
        if (!hardware_) return;
        try {
            hardware_->servicePresent();
        } catch (const std::exception& e) {
            logLine(std::string("gpu.runtime_failure reason=") + e.what());
            fallbackToCpu();
            return;
        }
        recoverConfirm(hostReadsFrameShown);
    }
    void repaint() {
        if (!hardware_) {
            if (cpuPresenter_) cpuPresenter_->rescale();
            return;
        }
        try {
            hardware_->repaint();
        } catch (const std::exception& e) {
            logLine(std::string("gpu.runtime_failure reason=") + e.what());
            fallbackToCpu();
        }
    }
    bool presentPending() const { return hardware_ && hardware_->presentPending(); }
    HANDLE presentWaitHandle() const { return hardware_ ? hardware_->presentWaitHandle() : nullptr; }
    void onPresentWaitSignaled() {
        if (!hardware_) return;
        try {
            hardware_->onPresentWaitSignaled();
        } catch (const std::exception& e) {
            logLine(std::string("gpu.runtime_failure reason=") + e.what());
            fallbackToCpu();
        }
    }

    void resetForNewStream() {
        // The Windows HEVCVideoExtension can accept a new IDR after a discontinuity,
        // but FLUSH + START_OF_STREAM during loss recovery can leave ProcessInput
        // blocked on the next complete HEVC IDR. Keep the HEVC MFT alive and let
        // strict recovery wait for a complete forced IDR instead. H.264 retains
        // the existing explicit decoder reset path.
        if (codec_ == JerisVideoCodec::HEVC) {
            logLine("decoder.stream_reset_skipped codec=hevc");
            return;
        }
        if (hardware_) {
            try {
                hardware_->resetForNewStream();
                return;
            } catch (const std::exception& e) {
                logLine(std::string("gpu.reset_failure reason=") + e.what());
                fallbackToCpu();
                return;
            }
        }
        if (cpuDecoder_) cpuDecoder_->resetForNewStream();
    }

    void finish() {
        if (hardware_) {
            try {
                hardware_->finish();
            } catch (const std::exception& e) {
                logLine(std::string("gpu.finish_failure reason=") + e.what());
                snapshotHardware();
                gHardwarePresenterActive = false;
                tearingSwapChain_.store(false, std::memory_order_relaxed);
                hardware_->abandon();
                hardware_.reset();
                ++fallbacks_;
            }
            return;
        }
        if (cpuDecoder_) cpuDecoder_->finish();
    }

    // --fullscreen-proto: the GPU presenter is up and its swap chain may tear.
    bool tearingSwapChain() const { return tearingSwapChain_.load(std::memory_order_relaxed); }

    uint64_t decodedFrames() const {
        return hardwareDecodedSaved_ + (hardware_ ? hardware_->decodedFrames() : 0) +
               (cpuDecoder_ ? cpuDecoder_->decodedFrames() : 0);
    }
    uint64_t presented() const {
        return hardwarePresentedSaved_ + (hardware_ ? hardware_->presented() : 0) +
               (cpuPresenter_ ? cpuPresenter_->presented() : 0);
    }
    uint64_t busyDrops() const {
        return hardwareBusySaved_ + (hardware_ ? hardware_->busyDrops() : 0) +
               (cpuPresenter_ ? cpuPresenter_->busyDrops() : 0);
    }
    uint64_t busyRetries() const {
        return hardwareRetriesSaved_ + (hardware_ ? hardware_->busyRetries() : 0);
    }
    uint64_t repaints() const {
        return hardwareRepaintsSaved_ + (hardware_ ? hardware_->repaints() : 0);
    }
    uint64_t latencyTimeouts() const {
        return hardwareLatencyTimeoutsSaved_ + (hardware_ ? hardware_->latencyTimeouts() : 0);
    }
    uint64_t hiddenDrops() const {
        return hardwareHiddenDropsSaved_ + (hardware_ ? hardware_->hiddenDrops() : 0);
    }
    uint64_t occludedPresents() const {
        return hardwareOccludedSaved_ + (hardware_ ? hardware_->occludedPresents() : 0);
    }
    // H7b: the MR02 frame id and stream generation of the newest frame on
    // screen (fid 0: none yet), for FRAME_SHOWN. Video thread.
    jl::StreamFrame presentedFrame() const {
        if (hardware_) return hardware_->presentedFrame();
        return cpuPresenter_ ? cpuPresenter_->presentedFrame() : jl::StreamFrame{};
    }
    uint64_t hiddenPeriods() const {
        return hardwareHiddenPeriodsSaved_ + (hardware_ ? hardware_->hiddenPeriods() : 0);
    }
    UINT maxFrameLatency() const { return hardware_ ? hardware_->maxFrameLatency() : 0; }
    // Worker thread (same thread as servicePresent).
    void takeDisplayLatencyMs(std::vector<float>& out) {
        if (hardware_) hardware_->takeDisplayLatencyMs(out);
    }
    uint64_t nonDxgiDrops() const {
        return hardwareNonDxgiSaved_ + (hardware_ ? hardware_->nonDxgiDrops() : 0) +
               (cpuPresenter_ ? cpuPresenter_->nonDxgiDrops() : 0);
    }
    uint64_t streamChanges() const {
        return hardwareStreamChangesSaved_ + (hardware_ ? hardware_->streamChanges() : 0) +
               (cpuDecoder_ ? cpuDecoder_->streamChanges() : 0);
    }
    uint64_t inputBackpressure() const {
        return hardwareBackpressureSaved_ + (hardware_ ? hardware_->inputBackpressure() : 0) +
               (cpuDecoder_ ? cpuDecoder_->inputBackpressure() : 0);
    }
    double avgPresentMs() const {
        const uint64_t hwLiveFrames = hardware_ ? hardware_->presented() : 0;
        const uint64_t cpuFrames = cpuPresenter_ ? cpuPresenter_->presented() : 0;
        const uint64_t count = hardwarePresentedSaved_ + hwLiveFrames + cpuFrames;
        if (!count) return 0.0;
        double total = hardwarePresentMsSaved_;
        if (hardware_) total += hardware_->avgPresentMs() * static_cast<double>(hwLiveFrames);
        if (cpuPresenter_) total += cpuPresenter_->avgPresentMs() * static_cast<double>(cpuFrames);
        return total / static_cast<double>(count);
    }
    double maxPresentMs() const {
        double value = hardwarePresentMaxSaved_;
        if (hardware_) value = std::max(value, hardware_->maxPresentMs());
        if (cpuPresenter_) value = std::max(value, cpuPresenter_->maxPresentMs());
        return value;
    }
    uint64_t fallbackCount() const { return fallbacks_; }
    uint64_t keyframeWaitDrops() const { return keyframeWaitDrops_; }
    std::string activeBackend() const {
        return hardware_ ? "hardware-d3d11-video-processor" : "cpu-gdi";
    }
    const std::string& adapterName() const { return adapterName_; }
    std::string decoderName() const {
        if (hardware_) return hardware_->decoderName();
        return codec_ == JerisVideoCodec::HEVC
            ? "Media Foundation HEVC decoder"
            : "CMSH264DecoderMFT";
    }

private:
    void startCpu() {
        gHardwarePresenterActive = false;
        cpuPresenter_ = std::make_unique<CpuPresenter>(
            hwnd_, width_, height_, width_, height_, cpuScale_);
        cpuDecoder_ = std::make_unique<MfCpuDecoder>(*cpuPresenter_, width_, height_, fps_, codec_);
        logLine("decoder.d3d11_aware=NO");
        logLine("video.backend.active=cpu-gdi");
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void snapshotHardware() {
        if (!hardware_) return;
        const uint64_t frames = hardware_->presented();
        hardwareDecodedSaved_ += hardware_->decodedFrames();
        hardwarePresentedSaved_ += frames;
        hardwareBusySaved_ += hardware_->busyDrops();
        hardwareRetriesSaved_ += hardware_->busyRetries();
        hardwareRepaintsSaved_ += hardware_->repaints();
        hardwareLatencyTimeoutsSaved_ += hardware_->latencyTimeouts();
        hardwareHiddenDropsSaved_ += hardware_->hiddenDrops();
        hardwareOccludedSaved_ += hardware_->occludedPresents();
        hardwareHiddenPeriodsSaved_ += hardware_->hiddenPeriods();
        hardwareNonDxgiSaved_ += hardware_->nonDxgiDrops();
        hardwareStreamChangesSaved_ += hardware_->streamChanges();
        hardwareBackpressureSaved_ += hardware_->inputBackpressure();
        hardwarePresentMsSaved_ += hardware_->avgPresentMs() * static_cast<double>(frames);
        hardwarePresentMaxSaved_ = std::max(hardwarePresentMaxSaved_, hardware_->maxPresentMs());
    }

    // Review of #106 r6 (item 1): the frame statistics named none of the
    // frames presented, while the viewer was in front, for
    // jl::ConfirmStall::kStallMs, so FRAME_SHOWN cannot move on and a host
    // in follow mode would refuse input for good, on the user's own desktop
    // too. The host's rule stays: input onto a new desktop waits for a
    // confirmed frame of it. Hand test of #106 at b3e19f5: the CPU presenter
    // cannot take over a window the GPU presenter presented on (GDI shows
    // nothing there, present_confirm.hpp), so such a stall ends the session
    // (end_session) and says why; fallbackToCpu() decides. Once per
    // pipeline: the CPU path does not come back here.
    void recoverConfirm(bool hostReadsFrameShown) {
        const jl::ConfirmRecovery r =
            jl::confirmRecovery(hostReadsFrameShown, hardware_->confirmStalled(),
                                codec_ != JerisVideoCodec::HEVC, hardware_->flipPresented());
        if (r == jl::ConfirmRecovery::none) return;
        if (r == jl::ConfirmRecovery::unavailable) {
            if (confirmStallLogged_) return;
            confirmStallLogged_ = true;
            logLine("present.confirm=stalled " + hardware_->confirmStallNote() + " recovery=none codec=hevc");
            return;
        }
        logLine("present.confirm=stalled " + hardware_->confirmStallNote() +
                (r == jl::ConfirmRecovery::cpu ? " recovery=cpu-gdi" : " recovery=end_session"));
        fallbackToCpu("present_confirm");
    }

    void fallbackToCpu(const char* reason = "runtime") {
        if (codec_ == JerisVideoCodec::HEVC) {
            throw std::runtime_error("HEVC hardware pipeline failed; CPU HEVC fallback is disabled");
        }
        // Hand test of #106 at b3e19f5: after a successful flip model
        // present, GDI no longer shows on this window, even once the swap
        // chain is gone (present_confirm.hpp, ConfirmRecovery). A CPU
        // presenter here would leave the picture as it was while it
        // reported each frame it drew as shown (FRAME_SHOWN). End the
        // session instead: the video thread's error goes to the launch
        // screen ("JerisLink stopped: ..."), and the next session has a new
        // window.
        if (hardware_ && hardware_->flipPresented()) {
            logLine(std::string("gpu.fallback=none reason=") + reason + " flip_presented=yes action=end_session");
            throw std::runtime_error(std::string("the GPU video presenter stopped (") + reason +
                                     ") and the CPU presenter cannot draw on this window after it; connect again");
        }
        snapshotHardware();
        gHardwarePresenterActive = false;
        tearingSwapChain_.store(false, std::memory_order_relaxed);
        hardware_->abandon();
        hardware_.reset();
        ++fallbacks_;
        logLine(std::string("gpu.fallback=cpu-gdi reason=") + reason);
        startCpu();
        {
            // Applied to gConnectionInfo on the main thread.
            std::lock_guard<std::mutex> lk(gVideoInfo.mu);
            gVideoInfo.backendChanged = true;
            gVideoInfo.keyframeWanted = true;
            gVideoInfo.backend = activeBackend();
            gVideoInfo.decoder = decoderName();
            gVideoInfo.adapter.clear();
        }
        waitingForCpuKeyframe_ = true;
    }

    HWND hwnd_ = nullptr;
    UINT32 width_ = 0;
    UINT32 height_ = 0;
    UINT32 fps_ = 0;
    CpuScaleMode cpuScale_ = CpuScaleMode::Area;
    UINT32 reportedW_ = width_, reportedH_ = height_;  // last size sent to the main thread
    UINT32 spsW_ = 0, spsH_ = 0;  // newest SPS picture size (H.264), the CPU path's crop hint
    std::string requestedBackend_;
    JerisVideoCodec codec_ = JerisVideoCodec::H264;
    std::string adapterName_;
    std::unique_ptr<HardwareVideoPipeline> hardware_;
    // --fullscreen-proto: the GPU presenter's swap chain may tear (review
    // of #120 r1, item 3). Read by the main thread for the log.
    std::atomic<bool> tearingSwapChain_{false};
    std::unique_ptr<CpuPresenter> cpuPresenter_;
    std::unique_ptr<MfCpuDecoder> cpuDecoder_;
    bool waitingForCpuKeyframe_ = false;
    bool confirmStallLogged_ = false;
    static constexpr int kCappedLines = 20;
    jl::h264::SliceLogBudget sliceLog_;
    int decodeErrorLines_ = 0;
    int nonIdrDiscontinuityLines_ = 0;
    int spsMismatchLines_ = 0;
    uint64_t fallbacks_ = 0;
    uint64_t keyframeWaitDrops_ = 0;
    uint64_t hardwareDecodedSaved_ = 0;
    uint64_t hardwarePresentedSaved_ = 0;
    uint64_t hardwareBusySaved_ = 0;
    uint64_t hardwareRetriesSaved_ = 0;
    uint64_t hardwareRepaintsSaved_ = 0;
    uint64_t hardwareLatencyTimeoutsSaved_ = 0;
    uint64_t hardwareHiddenDropsSaved_ = 0;
    uint64_t hardwareOccludedSaved_ = 0;
    uint64_t hardwareHiddenPeriodsSaved_ = 0;
    uint64_t hardwareNonDxgiSaved_ = 0;
    uint64_t hardwareStreamChangesSaved_ = 0;
    uint64_t hardwareBackpressureSaved_ = 0;
    double hardwarePresentMsSaved_ = 0.0;
    double hardwarePresentMaxSaved_ = 0.0;
};

// The video thread drives the pipeline through this; the main thread reads
// the published counters for the 5 s stats line while the thread runs.
class PipelineSink : public jl::VideoWorkerSink {
public:
    explicit PipelineSink(VideoPipeline& video) : video_(video) {}
    void submit(uint64_t fid, uint64_t streamGen, const std::vector<uint8_t>& frame, bool discontinuity,
                bool keyFrame) override {
        video_.submit(fid, streamGen, frame, discontinuity, keyFrame);
    }
    void resetForNewStream() override { video_.resetForNewStream(); }
    void repaint() override { video_.repaint(); }
    void servicePresent() override { video_.servicePresent(hostReadsFrameShown.load(std::memory_order_relaxed)); }
    bool presentPending() override { return video_.presentPending(); }
    HANDLE presentWaitHandle() override { return video_.presentWaitHandle(); }
    void onPresentWaitSignaled() override { video_.onPresentWaitSignaled(); }
    void finish() override { video_.finish(); }
    void published() override {
        decoded.store(video_.decodedFrames(), std::memory_order_relaxed);
        presented.store(video_.presented(), std::memory_order_relaxed);
        busyDrops.store(video_.busyDrops(), std::memory_order_relaxed);
        busyRetries.store(video_.busyRetries(), std::memory_order_relaxed);
        hiddenDrops.store(video_.hiddenDrops(), std::memory_order_relaxed);
        occludedPresents.store(video_.occludedPresents(), std::memory_order_relaxed);
        {
            const jl::StreamFrame shown = video_.presentedFrame();
            std::lock_guard<std::mutex> lk(shownMu_);
            shown_ = shown;
        }
        scratch_.clear();
        video_.takeDisplayLatencyMs(scratch_);
        if (!scratch_.empty()) {
            std::lock_guard<std::mutex> lk(displayMu_);
            for (float v : scratch_) {
                if (displayLatencyMs_.size() >= (1u << 14)) break;
                displayLatencyMs_.push_back(v);
            }
        }
    }
    // Main thread: present -> vblank samples since the last take.
    void takeDisplayLatencyMs(std::vector<float>& out) {
        std::lock_guard<std::mutex> lk(displayMu_);
        out.insert(out.end(), displayLatencyMs_.begin(), displayLatencyMs_.end());
        displayLatencyMs_.clear();
    }

    std::atomic<uint64_t> decoded{0}, presented{0}, busyDrops{0}, busyRetries{0};
    std::atomic<uint64_t> hiddenDrops{0}, occludedPresents{0};
    // H7b: the MR02 frame id and stream generation of the newest frame on
    // screen; the main loop tells the host (ControlChannel::frameShownTick).
    jl::StreamFrame shownFrame() const {
        std::lock_guard<std::mutex> lk(shownMu_);
        return shown_;
    }
    // Review of #106 r6 (item 1): the host reads FRAME_SHOWN (set by the
    // main loop from ControlChannel::frameShown()); a stalled confirmation
    // then moves the video thread to the CPU presenter.
    std::atomic<bool> hostReadsFrameShown{false};

private:
    VideoPipeline& video_;
    mutable std::mutex shownMu_;
    jl::StreamFrame shown_;  // shownMu_
    std::vector<float> scratch_;  // worker thread only
    std::mutex displayMu_;
    std::vector<float> displayLatencyMs_;
};

// Main thread: take what the video thread found (decoded size, CPU fallback).
static void applyVideoInfo(HWND hwnd) {
    bool size = false, backend = false, keyframe = false;
    UINT32 w = 0, h = 0;
    std::string be, dec, ad;
    {
        std::lock_guard<std::mutex> lk(gVideoInfo.mu);
        if (gVideoInfo.sizeChanged) {
            size = true;
            w = gVideoInfo.width;
            h = gVideoInfo.height;
            gVideoInfo.sizeChanged = false;
        }
        if (gVideoInfo.backendChanged) {
            backend = true;
            be = gVideoInfo.backend;
            dec = gVideoInfo.decoder;
            ad = gVideoInfo.adapter;
            gVideoInfo.backendChanged = false;
        }
        keyframe = std::exchange(gVideoInfo.keyframeWanted, false);
    }
    if (size) {
        gRemoteWidth = w;
        gRemoteHeight = h;
        gConnectionInfo.remoteWidth = w;
        gConnectionInfo.remoteHeight = h;
    }
    if (backend) {
        gConnectionInfo.backend = be;
        gConnectionInfo.decoder = dec;
        gConnectionInfo.adapter = ad;
    }
    if (size || backend) updateViewerTitle(hwnd);
    if (size) overlayReposition();  // the menu bar offset follows the stream size
    // Review of #106 r6 (item 1): the CPU path the video thread moved to
    // waits for a keyframe; asked for from this thread, as the receiver's
    // own requests are (hooks.requestKeyframe).
    if (keyframe && gMouseMoveUdp) {
        gMouseMoveUdp->requestKeyframe();
        logLine("gpu.fallback_keyframe_request");
    }
}

static std::vector<std::string> commandArgs(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    return args;
}

static jl::LaunchRequest resolveLaunchArgs(const std::vector<std::string>& args) {
    return jl::resolveLaunch(args, loadSavedSettings(), envValue("JERISLINK_SOURCE_IP"),
                             detectBindAddresses());
}

// ---- Launch screen ---------------------------------------------------------
// Shown before every connection (unless --source-ip came on the command
// line) and again after a session ends. Left: brand, theme picker. Right:
// tabs, the Mac's address, Connect, Advanced settings. Nothing here runs
// while video is playing, so the modal dialog cannot stall a session.

static const wchar_t* const kNoTailnetNote =
    L"No Tailscale or Tailcat address on this PC. Connect Tailscale, or start "
    L"the Tailcat bridge, then try again.";

struct LaunchContext {
    std::wstring note;              // why we are here (shown in the error line)
    std::vector<std::string> args;  // command-line arguments after argv[0]
    bool codeTab = false;
    bool checking = false;          // connection password check running
    bool quietEdit = false;         // the dialog itself is changing a field
    bool showPassword = false;
    // "Retry without password" was clicked: this Connect forgets that the
    // host wants a password, so it is probed again (the user's call only).
    bool retryWithoutPassword = false;
    wchar_t passwordChar = 0x25CF;
    jl::auth::ui::LaunchState auth;
    // A terminal answer from before this screen (command-line start, or a
    // channel that ended the session): shown with the same countdown and
    // focus as one the screen got itself.
    std::optional<jl::auth::Report> authAnswer;
    std::string authAnswerHost;  // r5: ip:port that gave authAnswer (empty: unknown)
    const char* authAnswerSource = "handoff";  // "handoff" (relaunch) or "cli" (command-line preflight)
    std::string pendingHost;     // r5: ip:port the running check is for
};
static LaunchContext* gLaunch = nullptr;
// The launch screen checked the connection password for this attempt (or
// found the Mac unreachable and left that to the session as before).
static bool gLaunchPreflightDone = false;
static constexpr UINT_PTR kLaunchAuthTimer = 0x4A41;

// ---- Connection password (v0.4.0) ------------------------------------------
// Before a session: AUTH on the ping channel, then one PING (design §7). The
// Client stays current for the session, so every channel reuses K without
// running PBKDF2 again. A typed password is wiped once K is derived.
// r15 (Pepper's r14 review, item 1): `intent` says who asked for this
// attempt. Both callers are the user's own Connect (the launch screen's
// button, or the user starting the viewer with an address; a relaunch always
// goes back to the launch screen). That allows one control AUTH without the
// "auto" flag; every control AUTH after it, the startup retries below and
// the background reconnects included, carries the flag and never takes over.
static jl::auth::Report authPreflight(const Options& o, std::wstring password, bool remember,
                                      jl::auth::LoginIntent intent) {
    jl::auth::Client::Options co;
    co.password = std::move(password);
    co.remember = remember;
    co.intent = intent;
    // What this host answered before (password or not) carries over to
    // this attempt: a host known to want a password is not probed again.
    co.hostKey = o.sourceIp + ":" + std::to_string(o.controlPort);
    co.log = [](const std::string& m) { logLine(m); };
    auto client = std::make_shared<jl::auth::Client>(std::move(co));
    jl::auth::wipe(password);
    jl::auth::setCurrent(client);
    // PR-C: UDP tags follow this attempt. A host known to want a password
    // takes no untagged UDP until the control channel brings K_s.
    if (client->mode() == jl::auth::HostMode::Password) jl::udptag::publishPending();
    else jl::udptag::publishOpen();
    jl::auth::Report rep;
    rep.outcome = jl::auth::Outcome::Network;
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
        // Twice at most, and the second only when the host's answer asked
        // for it (Retry: a probe crossed a late challenge with 2+ tries
        // left; that reconnect never probes). A host known to want a
        // password that sends no challenge is not retried or probed:
        // NoChallenge goes to the user. A connection that failed without
        // an answer is not retried here.
        for (int attempt = 1; attempt <= 2; ++attempt) {
            if (attempt == 2 && client->lastOutcome() != jl::auth::Outcome::Retry) break;
            ControlChannel ch(o.bindIp, o.sourceIp, o.controlPort);
            ch.setAuthChannel(jl::auth::Channel::Ping);
            ch.setIoTimeoutMs(4000);
            double rtt = 0.0;
            const bool ok = ch.ping(&rtt);
            if (client->halted()) { rep = client->lastTerminal(); break; }
            if (ok) {
                rep.outcome = client->transition() ? jl::auth::Outcome::Open : jl::auth::Outcome::Ok;
                break;
            }
        }
        WSACleanup();
    }
    logLine(std::string("auth.preflight outcome=") + jl::auth::outcomeName(rep.outcome) +
            " remember=" + (remember ? "on" : "off"));
    return rep;
}

// The launch-screen text for an answer that ended a session or a
// command-line start.
static std::wstring authNoteFor(const jl::auth::Report& r) {
    jl::auth::ui::LaunchState st;
    st.apply(r, std::chrono::steady_clock::now());
    return st.view(std::chrono::steady_clock::now()).text;
}

// A channel got such an answer mid-session (any thread): the main loop
// ends the session and JerisLink returns to the launch screen with it.
static std::atomic<bool> gAuthHalt{false};
static std::mutex gAuthHaltMutex;
static std::wstring gAuthHaltNote;
static std::wstring gAuthHaltHandoff;  // encodeHandoff at the time it arrived

static RECT dluRect(HWND dlg, int x, int y, int w, int h) {
    RECT r{x, y, x + w, y + h};
    MapDialogRect(dlg, &r);
    return r;
}

static void paintLaunchExtras(HWND dlg, HDC dc, const ThemedDialog& td) {
    const UINT dpi = td.theme.dpi;
    const auto s = [dpi](int v) { return jl::ui::px(dpi, v); };
    const COLORREF accent = jl::ui::accent().accent;
    // App icon above the headline.
    const RECT iconAt = dluRect(dlg, 18, 18, 1, 1);
    const int iconSize = s(40);
    if (HICON icon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr),
                                                   MAKEINTRESOURCEW(IDI_JERISLINK), IMAGE_ICON,
                                                   iconSize, iconSize, LR_DEFAULTCOLOR))) {
        DrawIconEx(dc, iconAt.left, iconAt.top, icon, iconSize, iconSize, 0, nullptr, DI_NORMAL);
        DestroyIcon(icon);
    }
    // Column divider, stopping above the footer band.
    const int footerTop = dialogUnitsY(dlg, td.footerTopDlu);
    const RECT col = dluRect(dlg, 180, 12, 1, 1);
    RECT divider{col.left, col.top, col.left + s(1), footerTop - col.top};
    jl::ui::fillRect(dc, divider, jl::ui::color::kBorder);
    // Tab row: a hairline under both tabs, an accent bar under the active one.
    const RECT host = jl::ui::childRect(dlg, IDC_TAB_HOST);
    const RECT code = jl::ui::childRect(dlg, IDC_TAB_CODE);
    const RECT rightEdge = dluRect(dlg, 446, 0, 1, 1);
    RECT hair{host.left, host.bottom + s(2), rightEdge.left, host.bottom + s(3)};
    jl::ui::fillRect(dc, hair, jl::ui::color::kBorder);
    const RECT& active = gLaunch && gLaunch->codeTab ? code : host;
    RECT bar{active.left, host.bottom + s(1), active.right, host.bottom + s(3)};
    jl::ui::fillRect(dc, bar, accent);
    // Divider above Advanced settings.
    const RECT adv = jl::ui::childRect(dlg, IDC_LAUNCH_ADVANCED);
    const RECT gap = dluRect(dlg, 0, 0, 1, 8);
    RECT advLine{adv.left, adv.top - gap.bottom, adv.right, adv.top - gap.bottom + s(1)};
    jl::ui::fillRect(dc, advLine, jl::ui::color::kBorder);
    // Ready dot next to READY TO CONNECT.
    const RECT ready = jl::ui::childRect(dlg, IDC_LAUNCH_READY);
    const int d = s(7);
    const RECT dotAt = dluRect(dlg, 18, 0, 1, 1);
    const int cy = (ready.top + ready.bottom) / 2;
    RECT dot{dotAt.left, cy - d / 2, dotAt.left + d, cy - d / 2 + d};
    jl::ui::ellipse(dc, dot, accent, accent);
}

static void launchText(HDC dc, const wchar_t* text, RECT r, HFONT font, COLORREF color,
                       UINT format) {
    HGDIOBJ old = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, text, -1, &r, format | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, old);
}

// Owner-drawn launch buttons: theme pills, tabs, Advanced and Connect.
static bool drawLaunchButton(HWND dlg, const DRAWITEMSTRUCT& di) {
    const ThemedDialog* td = themedDialog(dlg);
    if (!td || di.CtlType != ODT_BUTTON) return false;
    const auto& t = td->theme;
    const auto s = [&t](int v) { return jl::ui::px(t.dpi, v); };
    const auto& a = jl::ui::accent();
    HDC dc = di.hDC;
    const RECT r = di.rcItem;
    const bool focus = (di.itemState & ODS_FOCUS) && !(di.itemState & ODS_NOFOCUSRECT);
    const bool down = (di.itemState & ODS_SELECTED) != 0;
    const int id = static_cast<int>(di.CtlID);
    wchar_t text[96]{};
    GetWindowTextW(di.hwndItem, text, static_cast<int>(std::size(text)));
    switch (id) {
    case IDC_THEME_GREEN:
    case IDC_THEME_BLUE: {
        jl::ui::fillRect(dc, r, jl::ui::color::kBody);
        const bool blue = id == IDC_THEME_BLUE;
        const bool selected = blue == accentIsBlue();
        jl::ui::roundRect(dc, r, r.bottom - r.top,
                          selected || down ? jl::ui::color::kSecondaryDown
                                           : jl::ui::color::kSecondary,
                          selected ? a.accent : jl::ui::color::kBorder, selected ? s(2) : s(1));
        const int d = s(10);
        const int cy = (r.top + r.bottom) / 2;
        const COLORREF swatch = blue ? jl::ui::kBlueAccent.accent : jl::ui::kGreenAccent.accent;
        RECT sw{r.left + s(10), cy - d / 2, r.left + s(10) + d, cy - d / 2 + d};
        jl::ui::ellipse(dc, sw, swatch, swatch);
        RECT tr = r;
        tr.left = sw.right + s(7);
        launchText(dc, text, tr, selected ? t.label : t.text,
                   selected ? jl::ui::color::kText : jl::ui::color::kMuted, DT_LEFT | DT_VCENTER);
        if (focus) overlayFocusFrame(dc, r, t.dpi);
        return true;
    }
    case IDC_TAB_HOST:
    case IDC_TAB_CODE: {
        jl::ui::fillRect(dc, r, jl::ui::color::kBody);
        const bool active = (id == IDC_TAB_CODE) == (gLaunch && gLaunch->codeTab);
        launchText(dc, text, r, active ? t.label : t.text,
                   active ? jl::ui::color::kText : jl::ui::color::kMuted, DT_LEFT | DT_VCENTER);
        if (focus) {
            RECT f = r;
            f.left -= s(4);
            overlayFocusFrame(dc, f, t.dpi);
        }
        return true;
    }
    case IDC_LAUNCH_ADVANCED: {
        jl::ui::fillRect(dc, r, jl::ui::color::kBody);
        jl::ui::roundRect(dc, r, s(8),
                          down ? jl::ui::color::kSecondaryDown : jl::ui::color::kSecondary,
                          focus ? a.focusRing : jl::ui::color::kBorder, focus ? s(2) : s(1));
        const int mid = (r.top + r.bottom) / 2;
        RECT title{r.left + s(12), r.top, r.right - s(30), mid};
        launchText(dc, L"Advanced settings", title, t.label, jl::ui::color::kText,
                   DT_LEFT | DT_BOTTOM);
        RECT sub{r.left + s(12), mid + s(1), r.right - s(30), r.bottom};
        launchText(dc, L"Bandwidth, codec, audio, keyboard", sub, t.smallText,
                   jl::ui::color::kMuted, DT_LEFT | DT_TOP);
        RECT chevron{r.right - s(30), r.top, r.right - s(8), r.bottom};
        launchText(dc, L"\u203a", chevron, t.title, jl::ui::color::kMuted,
                   DT_CENTER | DT_VCENTER);
        return true;
    }
    case IDC_LAUNCH_SHOW_PW: {
        // Show / Hide for the password field: a small secondary button.
        jl::ui::fillRect(dc, r, jl::ui::color::kBody);
        jl::ui::roundRect(dc, r, s(8),
                          down ? jl::ui::color::kSecondaryDown : jl::ui::color::kSecondary,
                          focus ? a.focusRing : jl::ui::color::kBorder, focus ? s(2) : s(1));
        launchText(dc, text, r, t.label, jl::ui::color::kText, DT_CENTER | DT_VCENTER);
        return true;
    }
    case IDC_LAUNCH_NO_PASSWORD: {
        // A text link under Connect, shown only for NoChallenge.
        jl::ui::fillRect(dc, r, jl::ui::color::kBody);
        launchText(dc, text, r, t.label, down ? a.focusRing : a.accent, DT_LEFT | DT_VCENTER);
        if (focus) overlayFocusFrame(dc, r, t.dpi);
        return true;
    }
    case IDOK:
        if (IsWindowEnabled(di.hwndItem)) {
            jl::ui::drawButton(di, t, true, jl::ui::color::kBody);
        } else {
            jl::ui::fillRect(dc, r, jl::ui::color::kBody);
            jl::ui::roundRect(dc, r, s(8), jl::ui::color::kSecondary, jl::ui::color::kBorder,
                              s(1));
            launchText(dc, text, r, t.label, jl::ui::color::kDisabled, DT_CENTER | DT_VCENTER);
        }
        return true;
    default:
        return false;
    }
}

static void launchSetError(HWND dlg, const std::wstring& text) {
    SetDlgItemTextW(dlg, IDC_LAUNCH_ERROR, text.c_str());
    InvalidateRect(GetDlgItem(dlg, IDC_LAUNCH_ERROR), nullptr, TRUE);
}

static std::string launchHostText(HWND dlg);

// r5: the ip:port the launch screen would connect to now (typed address,
// control port from the arguments). Empty when the address is not IPv4.
static std::string launchCurrentHostKey(HWND dlg) {
    const std::string host = launchHostText(dlg);
    if (!jl::isIPv4(host) || !gLaunch) return {};
    return host + ":" + std::to_string(jl::controlPortArg(jl::argsAfterLaunchScreen(gLaunch->args)));
}

// "Retry without password" follows the last answer (NoChallenge only) on
// the Host tab, and only while the address on screen is the host that
// sent it (r5).
static void launchSyncNoPassword(HWND dlg) {
    const bool show = gLaunch && !gLaunch->codeTab && !gLaunch->checking &&
        gLaunch->auth.view(std::chrono::steady_clock::now(), launchCurrentHostKey(dlg)).offerNoPassword;
    ShowWindow(GetDlgItem(dlg, IDC_LAUNCH_NO_PASSWORD), show ? SW_SHOW : SW_HIDE);
}

// Host tab: address, hint, error line and Connect. Code tab: a note only
// (pairing codes are reserved for jerispair, not built yet).
static void launchSetTab(HWND dlg, bool code) {
    if (gLaunch) gLaunch->codeTab = code;
    for (int id : {IDC_UI_LABEL_HOST, IDC_HOST_IP, IDC_UI_HINT_HOST, IDC_UI_LABEL_PASSWORD,
                   IDC_LAUNCH_PASSWORD, IDC_LAUNCH_SHOW_PW, IDC_LAUNCH_REMEMBER, IDC_LAUNCH_ERROR}) {
        ShowWindow(GetDlgItem(dlg, id), code ? SW_HIDE : SW_SHOW);
    }
    ShowWindow(GetDlgItem(dlg, IDC_LAUNCH_CODE_NOTE), code ? SW_SHOW : SW_HIDE);
    launchSyncNoPassword(dlg);
    const bool authAllows = !gLaunch ||
        (!gLaunch->checking && gLaunch->auth.view(std::chrono::steady_clock::now()).connectEnabled);
    EnableWindow(GetDlgItem(dlg, IDOK), code || !authAllows ? FALSE : TRUE);
    InvalidateRect(dlg, nullptr, TRUE);
}

static std::string launchHostText(HWND dlg) {
    std::string host = asciiFromWide(windowText(GetDlgItem(dlg, IDC_HOST_IP)));
    const auto first = host.find_first_not_of(" \t");
    if (first == std::string::npos) return {};
    const auto last = host.find_last_not_of(" \t");
    return host.substr(first, last - first + 1);
}

// `noPasswordFor`: "Retry without password" was clicked for this ip:port
// (the host that sent the NoChallenge); empty for a normal Connect.
static void launchConnect(HWND dlg, const std::string& noPasswordFor = {}) {
    if (gLaunch && gLaunch->codeTab) return;
    HWND edit = GetDlgItem(dlg, IDC_HOST_IP);
    const std::string host = launchHostText(dlg);
    if (!jl::isIPv4(host)) {
        launchSetError(dlg, L"Enter the Mac's IPv4 address, e.g. 100.64.0.10.");
        SetFocus(edit);
        return;
    }
    auto saved = loadSavedSettings();
    saved.hostIp = host;
    if (!saveSettings(saved)) {
        launchSetError(dlg, L"Could not save the address.");
        return;
    }
    const std::vector<std::string> none;
    const auto request = resolveLaunchArgs(jl::argsAfterLaunchScreen(gLaunch ? gLaunch->args : none));
    if (request.status == jl::LaunchStatus::NoTailnet) {
        logLine("launch.connect_blocked reason=no-tailnet bind_reason=" + request.bindReason);
        launchSetError(dlg, kNoTailnetNote);
        return;
    }
    if (request.status != jl::LaunchStatus::Ok) {
        logLine("launch.connect_blocked status=" + std::to_string(static_cast<int>(request.status)));
        launchSetError(dlg, L"JerisLink cannot start this connection. Check Advanced settings.");
        return;
    }
    logLine("launch.connect host_source=" + request.hostSource +
            " bind_source=" + request.bindSource);
    // Connection password check off the UI thread; the answer comes back as
    // WM_MR_AUTH_PREFLIGHT. Connect stays grey meanwhile; nothing is modal.
    if (!gLaunch) { EndDialog(dlg, IDOK); return; }
    const std::string hostKey = request.options.sourceIp + ":" + std::to_string(request.options.controlPort);
    if (gLaunch->retryWithoutPassword) {
        // The user said the Mac dropped its password: probe it again. Only
        // the host that sent the NoChallenge, and only if this Connect goes
        // to it (r5); anything else is a normal Connect.
        gLaunch->retryWithoutPassword = false;
        if (noPasswordFor.empty() || hostKey != noPasswordFor) {
            logLine("auth.known_mode_kept reason=host_changed");
        } else {
            const bool had = jl::auth::forgetPasswordMode(noPasswordFor);
            logLine(std::string("auth.known_mode_cleared reason=user had_mark=") + (had ? "1" : "0"));
        }
    }
    gLaunch->pendingHost = hostKey;
    gLaunch->checking = true;
    gLaunch->auth.clear();
    launchSyncNoPassword(dlg);
    KillTimer(dlg, kLaunchAuthTimer);
    launchSetError(dlg, L"");
    SetDlgItemTextW(dlg, IDOK, L"Connecting\u2026");
    EnableWindow(GetDlgItem(dlg, IDOK), FALSE);
    HWND pwEdit = GetDlgItem(dlg, IDC_LAUNCH_PASSWORD);
    std::wstring password = windowText(pwEdit);
    // The field does not keep the password once submitted (nor its undo copy).
    gLaunch->quietEdit = true;
    SetWindowTextW(pwEdit, L"");
    SendMessageW(pwEdit, EM_EMPTYUNDOBUFFER, 0, 0);
    gLaunch->quietEdit = false;
    const bool remember = jl::ui::ownerChecked(dlg, IDC_LAUNCH_REMEMBER);
    logLine(std::string("launch.auth_check password=") + (password.empty() ? "empty" : "typed") +
            " remember=" + (remember ? "on" : "off"));
    std::thread([dlg, opts = request.options, password = std::move(password), remember]() mutable {
        const auto rep = authPreflight(opts, std::move(password), remember, jl::auth::LoginIntent::UserConnect);
        jl::auth::wipe(password);
        PostMessageW(dlg, WM_MR_AUTH_PREFLIGHT, static_cast<WPARAM>(rep.outcome), 0);
    }).detach();
}

// Shows the launch-screen state for the last connection password answer.
static void launchApplyAuthView(HWND dlg, bool tick = false) {
    if (!gLaunch) return;
    const auto v = gLaunch->auth.view(std::chrono::steady_clock::now());
    launchSetError(dlg, v.text);
    HWND ok = GetDlgItem(dlg, IDOK);
    EnableWindow(ok, v.connectEnabled && !gLaunch->codeTab ? TRUE : FALSE);
    InvalidateRect(ok, nullptr, TRUE);
    HWND pw = GetDlgItem(dlg, IDC_LAUNCH_PASSWORD);
    launchSyncNoPassword(dlg);
    if (tick) return;  // the countdown only changes the text and the button
    if (v.clearPassword) {
        gLaunch->quietEdit = true;
        SetWindowTextW(pw, L"");
        SendMessageW(pw, EM_EMPTYUNDOBUFFER, 0, 0);
        gLaunch->quietEdit = false;
    }
    if (v.focusPassword) SetFocus(pw);
}

// One path for every terminal answer: red line, countdown, Connect, focus.
// `host`: the ip:port that gave the answer.
static void launchShowAnswer(HWND dlg, const jl::auth::Report& rep, const std::string& host) {
    if (!gLaunch) return;
    const auto now = std::chrono::steady_clock::now();
    gLaunch->auth.apply(rep, now, host);
    launchApplyAuthView(dlg);
    KillTimer(dlg, kLaunchAuthTimer);
    if (gLaunch->auth.counting(now)) SetTimer(dlg, kLaunchAuthTimer, 1000, nullptr);
}

static void launchOnAuthAnswer(HWND dlg, jl::auth::Outcome outcome) {
    if (!gLaunch) return;
    gLaunch->checking = false;
    SetDlgItemTextW(dlg, IDOK, L"Connect to Mac  \u2192");
    EnableWindow(GetDlgItem(dlg, IDOK), TRUE);
    if (!jl::auth::isTerminal(outcome)) {
        // OK, open_ip_only, or the Mac did not answer at all: start the
        // session (an unreachable Mac is reported there, as before).
        gLaunchPreflightDone = true;
        EndDialog(dlg, IDOK);
        return;
    }
    auto client = jl::auth::current();
    jl::auth::Report rep = client ? client->lastTerminal() : jl::auth::Report{};
    rep.outcome = outcome;
    launchShowAnswer(dlg, rep, gLaunch->pendingHost);
    logLine(std::string("launch.auth_answer outcome=") + jl::auth::outcomeName(outcome));
}

static INT_PTR CALLBACK LaunchDlgProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_DRAWITEM &&
        drawLaunchButton(dlg, *reinterpret_cast<const DRAWITEMSTRUCT*>(lParam))) {
        return TRUE;
    }
    INT_PTR themed = 0;
    if (handleThemedDialogMessage(dlg, msg, wParam, lParam, themed)) return themed;
    switch (msg) {
    case WM_INITDIALOG: {
        gLaunch = reinterpret_cast<LaunchContext*>(lParam);
        initThemedDialog(dlg, 15, kLaunchFooterTop);
        if (ThemedDialog* td = themedDialog(dlg)) td->extraPaint = paintLaunchExtras;
        SetDlgItemTextW(dlg, IDC_LAUNCH_HERO, L"Your Mac,\r\nwithin reach.");
        SetDlgItemTextW(dlg, IDOK, L"Connect to Mac  \u2192");
        SetDlgItemTextW(dlg, IDC_LAUNCH_BUILD, JERISLINK_BUILD_ID_WSTR);
        HINSTANCE inst = GetModuleHandleW(nullptr);
        SendMessageW(dlg, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(LoadImageW(
            inst, MAKEINTRESOURCEW(IDI_JERISLINK), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
            GetSystemMetrics(SM_CYICON), LR_SHARED)));
        SendMessageW(dlg, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(LoadImageW(
            inst, MAKEINTRESOURCEW(IDI_JERISLINK), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
            GetSystemMetrics(SM_CYSMICON), LR_SHARED)));
        HWND edit = GetDlgItem(dlg, IDC_HOST_IP);
        SendMessageW(edit, EM_LIMITTEXT, 15, 0);
        const std::string savedHost = loadSavedSettings().hostIp;
        SetWindowTextW(edit, wideFromAscii(savedHost).c_str());
        // Connection password: masked, empty, never prefilled. "Remember"
        // starts unticked on every launch (design §7).
        HWND pw = GetDlgItem(dlg, IDC_LAUNCH_PASSWORD);
        SendMessageW(pw, EM_LIMITTEXT, 256, 0);
        if (gLaunch) {
            const LRESULT ch = SendMessageW(pw, EM_GETPASSWORDCHAR, 0, 0);
            if (ch) gLaunch->passwordChar = static_cast<wchar_t>(ch);
            gLaunch->showPassword = false;
            gLaunch->checking = false;
            gLaunch->auth.clear();
        }
        SetDlgItemTextW(dlg, IDC_LAUNCH_SHOW_PW, L"Show");
        jl::ui::setOwnerChecked(dlg, IDC_LAUNCH_REMEMBER, false);
        launchSetError(dlg, gLaunch ? gLaunch->note : std::wstring());
        launchSetTab(dlg, gLaunch && gLaunch->codeTab);
        SendMessageW(dlg, DM_SETDEFID, IDOK, 0);
        SetFocus(savedHost.empty() ? edit : GetDlgItem(dlg, IDOK));
        if (gLaunch && gLaunch->authAnswer) {
            const jl::auth::Report rep = *gLaunch->authAnswer;
            gLaunch->authAnswer.reset();
            launchShowAnswer(dlg, rep, gLaunch->authAnswerHost);
            logLine(std::string("launch.auth_answer outcome=") + jl::auth::outcomeName(rep.outcome) +
                    " source=" + gLaunch->authAnswerSource + " retry_s=" + std::to_string(rep.retrySeconds) +
                    " host_bound=" + (gLaunch->authAnswerHost.empty() ? "0" : "1"));
        }
        logLine(std::string("launch.screen shown saved_host=") + (savedHost.empty() ? "no" : "yes") +
                " note=" + (gLaunch && !gLaunch->note.empty() ? "yes" : "no"));
        return FALSE;  // focus set above
    }
    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        const WORD code = HIWORD(wParam);
        switch (id) {
        case IDC_TAB_HOST:
        case IDC_TAB_CODE:
            if (code == BN_CLICKED) {
                launchSetTab(dlg, id == IDC_TAB_CODE);
                logLine(std::string("launch.tab=") + (id == IDC_TAB_CODE ? "code" : "host"));
            }
            return TRUE;
        case IDC_THEME_GREEN:
        case IDC_THEME_BLUE:
            if (code == BN_CLICKED) {
                const bool blue = id == IDC_THEME_BLUE;
                if (blue != accentIsBlue()) saveUiAccent(blue);
                RedrawWindow(dlg, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            }
            return TRUE;
        case IDC_LAUNCH_ADVANCED:
            if (code == BN_CLICKED &&
                runSettingsDialog(dlg, kSettingsDialogConnect) == IDOK) {
                // Settings no longer edit the Mac address: keep what is typed here.
                launchSetError(dlg, L"");
            }
            return TRUE;
        case IDC_HOST_IP:
            if (code == EN_CHANGE) {
                launchSetError(dlg, L"");
                // Another Mac: the last answer (and any countdown) was not about it.
                if (gLaunch && !gLaunch->checking) {
                    gLaunch->auth.clear();
                    launchSyncNoPassword(dlg);
                    KillTimer(dlg, kLaunchAuthTimer);
                    EnableWindow(GetDlgItem(dlg, IDOK), gLaunch->codeTab ? FALSE : TRUE);
                }
            }
            return FALSE;
        case IDC_LAUNCH_PASSWORD:
            if (code == EN_CHANGE && gLaunch && !gLaunch->quietEdit && !gLaunch->checking &&
                !gLaunch->auth.counting(std::chrono::steady_clock::now())) {
                gLaunch->auth.clear();
                launchSyncNoPassword(dlg);
                launchSetError(dlg, L"");
            }
            return FALSE;
        case IDC_LAUNCH_SHOW_PW:
            if (code == BN_CLICKED && gLaunch) {
                gLaunch->showPassword = !gLaunch->showPassword;
                HWND pw = GetDlgItem(dlg, IDC_LAUNCH_PASSWORD);
                SendMessageW(pw, EM_SETPASSWORDCHAR,
                             gLaunch->showPassword ? 0 : gLaunch->passwordChar, 0);
                InvalidateRect(pw, nullptr, TRUE);
                SetDlgItemTextW(dlg, IDC_LAUNCH_SHOW_PW, gLaunch->showPassword ? L"Hide" : L"Show");
                SetFocus(pw);
            }
            return TRUE;
        case IDC_LAUNCH_REMEMBER:
            if (code == BN_CLICKED) {
                const bool on = !jl::ui::ownerChecked(dlg, IDC_LAUNCH_REMEMBER);
                jl::ui::setOwnerChecked(dlg, IDC_LAUNCH_REMEMBER, on);
                logLine(std::string("launch.remember=") + (on ? "on" : "off"));
            }
            return TRUE;
        case IDC_LAUNCH_NO_PASSWORD:
            if (code == BN_CLICKED && gLaunch && !gLaunch->checking) {
                // r5: only for the host that sent the NoChallenge, and only
                // while it is the address on screen.
                const std::string target =
                    gLaunch->auth.noPasswordTarget(std::chrono::steady_clock::now(), launchCurrentHostKey(dlg));
                if (target.empty()) {
                    logLine("launch.retry_without_password ignored reason=host_changed");
                    launchSyncNoPassword(dlg);
                    return TRUE;
                }
                logLine("launch.retry_without_password");
                gLaunch->retryWithoutPassword = true;
                launchConnect(dlg, target);
                gLaunch->retryWithoutPassword = false;  // also when launchConnect stopped early
            }
            return TRUE;
        case IDOK:
            if (gLaunch && (gLaunch->checking ||
                            !gLaunch->auth.view(std::chrono::steady_clock::now()).connectEnabled)) {
                return TRUE;  // checking, or counting down a lockout
            }
            launchConnect(dlg);
            return TRUE;
        case IDCANCEL:
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        default:
            break;
        }
        break;
    }
    case WM_MR_AUTH_PREFLIGHT:
        launchOnAuthAnswer(dlg, static_cast<jl::auth::Outcome>(wParam));
        return TRUE;
    case WM_TIMER:
        if (wParam == kLaunchAuthTimer && gLaunch) {
            const auto now = std::chrono::steady_clock::now();
            if (gLaunch->auth.counting(now)) {
                launchApplyAuthView(dlg, true);
            } else {
                KillTimer(dlg, kLaunchAuthTimer);
                gLaunch->auth.expireIfDone(now);
                launchApplyAuthView(dlg);
                logLine("launch.auth_wait_over");
            }
            return TRUE;
        }
        break;
    case WM_DESTROY:
        KillTimer(dlg, kLaunchAuthTimer);
        break;
    case WM_CLOSE:
        EndDialog(dlg, IDCANCEL);
        return TRUE;
    default:
        break;
    }
    return FALSE;
}

static INT_PTR runLaunchScreen(LaunchContext& ctx) {
    ensureCommonControls();
    const INT_PTR result = DialogBoxParamW(GetModuleHandleW(nullptr),
                                           MAKEINTRESOURCEW(IDD_LAUNCH), nullptr, LaunchDlgProc,
                                           reinterpret_cast<LPARAM>(&ctx));
    gLaunch = nullptr;
    if (result == -1) {
        logLine("launch.dialog_create_failed error=" + std::to_string(GetLastError()));
    }
    return result;
}

static int appMain(int argc, char** argv) {
    gLog.start(kLogPath, kHistoryLogPath);
    logLine(std::string("viewer.start version=" JERISLINK_VERSION_STR " build=" JERISLINK_GIT_SHA " pid=") +
            std::to_string(GetCurrentProcessId()));
    loadUiAccent();
    gKeys.setPreset(loadKeyboardPreset());
    const std::vector<std::string> args = commandArgs(argc, argv);
    auto request = resolveLaunchArgs(args);

    // --print-config PATH: write the resolved connection and exit. Never shows UI.
    if (!request.printConfigPath.empty()) {
        std::ofstream out(request.printConfigPath, std::ios::trunc);
        out << jl::describeLaunch(request);
        return out ? (request.status == jl::LaunchStatus::Ok ? 0 : 3) : 4;
    }
    if (request.status == jl::LaunchStatus::InvalidArgs) {
        logLine("usage error: " + request.error);
        const std::wstring message =
            L"JerisLink could not read its command-line arguments (" +
            wideFromAscii(request.error) +
            L").\n\nStart JerisLink without arguments to use the saved settings.";
        MessageBoxW(nullptr, message.c_str(), L"JerisLink", MB_OK | MB_ICONERROR);
        return 2;
    }

    // The launch screen, unless the Mac's address came on the command line.
    // A session that ended (Disconnect, lost stream, error) restarts the
    // process with --settings and the reason in JERISLINK_LAUNCH_NOTE.
    LaunchContext launch;
    launch.args = args;
    {
        wchar_t note[1024]{};
        const DWORD len = GetEnvironmentVariableW(L"JERISLINK_LAUNCH_NOTE", note,
                                                  static_cast<DWORD>(std::size(note)));
        if (len > 0 && len < std::size(note)) launch.note = note;
        SetEnvironmentVariableW(L"JERISLINK_LAUNCH_NOTE", nullptr);
        wchar_t handoff[256]{};
        const DWORD hlen = GetEnvironmentVariableW(L"JERISLINK_LAUNCH_AUTH", handoff,
                                                   static_cast<DWORD>(std::size(handoff)));
        SetEnvironmentVariableW(L"JERISLINK_LAUNCH_AUTH", nullptr);
        // Saved keys the previous process found invalid stay unused.
        char distrusted[64 * 33 + 1]{};
        const DWORD dlen = GetEnvironmentVariableA("JERISLINK_DISTRUSTED_HOSTS", distrusted,
                                                   static_cast<DWORD>(std::size(distrusted)));
        SetEnvironmentVariableA("JERISLINK_DISTRUSTED_HOSTS", nullptr);
        if (dlen > 0 && dlen < std::size(distrusted)) jl::auth::loadDistrusted(distrusted);
        // Hosts the previous process found to want a password: not probed.
        char pwHosts[64 * 22 + 1]{};
        const DWORD plen = GetEnvironmentVariableA("JERISLINK_PASSWORD_HOSTS", pwHosts,
                                                   static_cast<DWORD>(std::size(pwHosts)));
        SetEnvironmentVariableA("JERISLINK_PASSWORD_HOSTS", nullptr);
        if (plen > 0 && plen < std::size(pwHosts)) jl::auth::loadPasswordHosts(pwHosts);
        if (hlen > 0 && hlen < std::size(handoff)) {
            launch.authAnswer = jl::auth::ui::decodeHandoff(handoff, GetTickCount64(), &launch.authAnswerHost);
            if (launch.authAnswer) launch.note.clear();  // the answer brings its own line
            launch.authAnswerSource = "handoff";
            logLine(std::string("launch.auth_handoff ") + (launch.authAnswer ? "ok" : "invalid"));
        }
    }
    const bool shiftHeld = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    bool show = jl::showLaunchScreen(request, shiftHeld);
    if (show) {
        logLine(std::string("launch.screen reason=") +
                (request.openSettings ? "flag" : shiftHeld ? "shift" : "default"));
    }
    for (;;) {
        gLaunchPreflightDone = false;
        if (show) {
            if (runLaunchScreen(launch) != IDOK) {
                logLine("launch.screen closed");
                return 0;
            }
            request = resolveLaunchArgs(jl::argsAfterLaunchScreen(args));
        }
        if (request.status == jl::LaunchStatus::Ok) {
            if (gLaunchPreflightDone) break;
            // Address from the command line: no password typed, so only a
            // remembered one can answer a Mac that wants it.
            const auto rep = authPreflight(request.options, std::wstring(), false, jl::auth::LoginIntent::UserConnect);
            if (!jl::auth::isTerminal(rep.outcome)) break;
            launch.note.clear();
            launch.authAnswer = rep;
            launch.authAnswerHost = request.options.sourceIp + ":" + std::to_string(request.options.controlPort);
            launch.authAnswerSource = "cli";
            show = true;
            continue;
        }
        if (request.status == jl::LaunchStatus::NoTailnet) {
            logLine("launch.blocked reason=no-tailnet bind_reason=" + request.bindReason);
            launch.note = kNoTailnetNote;
        } else {
            logLine("launch.blocked reason=no-host");
            launch.note = L"Enter the Mac's address to connect.";
        }
        show = true;
    }
    logLine("launch.config host=" + request.options.sourceIp +
            " host_source=" + request.hostSource +
            " bind=" + request.options.bindIp +
            " bind_source=" + request.bindSource +
            " bind_reason=" + request.bindReason);
    Options o = request.options;
    gConnectionInfo = ConnectionInfoState{};
    if (auto ac = jl::auth::current()) {
        // A channel that gets an answer the user must act on ends the session.
        // A background NoChallenge does not come here (r5): that channel
        // retries on its own and at most pauses (see the session loop).
        ac->setTerminalHandler([hostKey = o.sourceIp + ":" + std::to_string(o.controlPort)](const jl::auth::Report& r) {
            {
                std::lock_guard<std::mutex> g(gAuthHaltMutex);
                gAuthHaltNote = authNoteFor(r);
                gAuthHaltHandoff = jl::auth::ui::encodeHandoff(r, GetTickCount64(), hostKey);
            }
            gAuthHalt = true;
        });
        logLine(std::string("auth.session mode=") + (ac->transition() ? "open_ip_only" : "password"));
    }
    gConnectionInfo.configuredCodec = o.codec;
    gConnectionInfo.configuredBitrateMbps = o.bitrateMbps;
    gConnectionInfo.remoteWidth = o.width;
    gConnectionInfo.remoteHeight = o.height;
    gConnectionInfo.fps = o.fps;
    gConnectionInfo.hostIp = o.sourceIp;
    gConnectionInfo.bindIp = o.bindIp;
    gConnectionInfo.bindReason = request.bindReason;
    logLine("video.requested codec=" + o.codec +
            " bitrate_mbps=" + std::to_string(o.bitrateMbps));
    std::string effectiveCodec = "h264";
    uint16_t effectiveBitrateMbps = 25;
    bool hostSupportsNack = false;
    bool hostSupportsAbr = false;
    bool hostSupportsAudio = false;
    bool videoNegotiatedAtStart = false;  // r4: a read-only view negotiates later otherwise
    gRemoteWidth = o.width;
    gRemoteHeight = o.height;
    gScrollScale = o.scrollScale;
    {
        std::ostringstream scroll;
        scroll << "scroll.scale=" << gScrollScale;
        logLine(scroll.str());
    }

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(coHr)) return 3;
    bool mfStarted = false;
    bool wsaStarted = false;
    try {
        check(MFStartup(MF_VERSION, MFSTARTUP_FULL), "MFStartup");
        mfStarted = true;
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2,2), &wsa) != 0) throw std::runtime_error("WSAStartup failed");
        wsaStarted = true;

        const bool h264Supported = jerisVideoCodecSupported(JerisVideoCodec::H264, false);
        const bool hevcSupported =
            o.videoBackend != "cpu" &&
            jerisVideoCodecSupported(JerisVideoCodec::HEVC, true);
        logLine(std::string("video.capability.h264=") + (h264Supported ? "yes" : "no"));
        logLine(std::string("video.capability.hevc=") + (hevcSupported ? "yes" : "no"));
        if (!h264Supported) throw std::runtime_error("Media Foundation H.264 decoder unavailable");

        // The video port is bound before anything talks to the Mac. A second
        // viewer on this PC stops here: had it connected first, its control
        // and file sessions would take the Mac's video, audio and Finder
        // "Send to JerisLink" routing from the window that keeps the port.
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) throw std::runtime_error("socket failed");
        // Closes the port on any exception below; the paths that close it
        // themselves reset `s` first.
        struct VideoSocketCloser {
            SOCKET& s;
            ~VideoSocketCloser() { if (s != INVALID_SOCKET) closesocket(s); }
        } videoSocketCloser{s};
        int rcvbuf = 4 * 1024 * 1024;
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));
        DWORD shortTimeout = 16;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&shortTimeout), sizeof(shortTimeout));
        // Without SO_REUSEADDR, but exclusive as well so no other program
        // can bind over this port either.
        BOOL exclusive = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_port = htons(o.port);
        if (inet_pton(AF_INET, o.bindIp.c_str(), &local.sin_addr) != 1) throw std::runtime_error("bad bind IP");
        if (bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
            const int err = WSAGetLastError();
            logLine("video.bind_failed port=" + std::to_string(o.port) + " wsa=" + std::to_string(err));
            if (err == WSAEADDRINUSE || err == WSAEACCES) {
                throw std::runtime_error("another JerisLink window on this PC is already connected. Use that window, or close it first.");
            }
            throw std::runtime_error("bind failed");
        }
        in_addr allowed{};
        if (inet_pton(AF_INET, o.sourceIp.c_str(), &allowed) != 1) throw std::runtime_error("bad source IP");

        std::unique_ptr<ControlChannel> control;
        std::unique_ptr<ClipboardChannel> clipboard;
        std::unique_ptr<FileSession> fileSession;
        std::unique_ptr<FileSession> filePullSession;  // F3: Mac->Windows paste
        std::unique_ptr<MouseMoveUdpChannel> mouseMoveUdp;
        // Declared after mouseMoveUdp so it is destroyed (threads joined) first.
        std::unique_ptr<jl::audio::AudioPlayer> audio;
        // The start-up exchange got no answer: the waiting card says at once
        // that the host cannot be reached.
        bool controlStartupFailed = false;
        // H7b r1 (review item 5): the window, its title and the waiting card
        // are up before the start-up exchange, so "Connecting to <host>..."
        // shows from the first moment, not after up to three 4 s attempts.
        // The attempts run on a worker (startupPings) while this thread keeps
        // the window painting and the keyboard hook answered. Every session
        // global (gControl, gClipboard, gFileSession, gMouseMoveUdp) is still
        // null then, so a key, click, drop or Send to in that time goes
        // nowhere: nothing is queued to land once the session is up.
        HWND hwnd = createViewerWindow(o.windowWidth, o.windowHeight);
        waitStatusReset(o.sourceIp);
        const double waitStartMs = steadyMsNow();
        // Prototype: when the borderless window cannot be made (a Win32 call
        // failed, or the window does not cover its monitor), the window is
        // put back and shown as without the flag.
        const jl::fsproto::Mode fsRequested = jl::fsproto::parseMode(o.fullscreenProto);
        if (fsRequested != jl::fsproto::Mode::Off && gFsProto.enter(hwnd, fsRequested)) fullscreenProtoChrome(hwnd);
        if (gFsProto.on()) {
            ShowWindow(hwnd, SW_SHOW);
            // A shortcut set to start maximized can turn this first show
            // into a maximize: put the window back over the whole monitor.
            if (IsZoomed(hwnd)) {
                ShowWindow(hwnd, SW_RESTORE);
                fullscreenProtoEvent(hwnd, [&] { gFsProto.refit(hwnd, "restore"); });
                if (!gFsProto.on()) ShowWindow(hwnd, o.startMaximized ? SW_MAXIMIZE : SW_SHOW);
            }
        } else {
            ShowWindow(hwnd, o.startMaximized ? SW_MAXIMIZE : SW_SHOW);
        }
        UpdateWindow(hwnd);
        logLine(gFsProto.on() ? "window.start=fullscreen-proto"
                : o.startMaximized ? "window.start=maximized" : "window.start=normal");
        waitStatusTick(hwnd, 0, false, false, 0.0);
        // r2 (Pepper's PR-C review, item 5): --no-control is a read-only
        // view, not a session without control. The control connection is
        // still made, authenticated and kept: the Mac sends video and audio
        // only to the peer of an authenticated control session, and the UDP
        // key K_s comes from its AUTH. What --no-control turns off is input:
        // gControl stays null, so no key, mouse, scroll or force-quit is ever
        // sent, and there is no mouse UDP, clipboard or file transfer.
        {
            control = std::make_unique<ControlChannel>(o.bindIp, o.sourceIp, o.controlPort);
            // gControl is set once the start-up pings are over (below): the
            // window is already up, and nothing on this thread may use the
            // channel while the worker does.
            gControl = nullptr;
            // H2: a Mac until the host says otherwise (HOST_INFO); keys wait
            // until an ACK said which (item 4).
            gHostWindows = false;
            gHostPlatformKnown = false;
            gHoldBack.reset();
            gKeys.setPassthrough(false);
            gPasteGate.setPasteModifier(jl::keymap::kWin);
            control->setPointerSync(false);
            if (!o.controlEnabled) logLine("control.read_only input=off clipboard=off file=off session=kept");
            // Startup negotiation may traverse a degraded Tailscale/DERP path.
            // Give the initial handshake enough headroom, then restore the
            // low-latency 100 ms control timeout immediately afterwards.
            control->setIoTimeoutMs(4000);
            double controlRtt = 0.0;
            bool controlReady = false;
            const StartupPings pings = startupPings(*control, hwnd, waitStartMs);
            controlRtt = pings.rttMs;
            controlReady = pings.ready;
            if (pings.windowClosed) {
                // Closed while connecting: nothing else was started yet.
                logLine(std::string("viewer.closed_during_startup control_ready=") + (controlReady ? "yes" : "no"));
                control->stop();
                control.reset();
                if (wsaStarted) { WSACleanup(); wsaStarted = false; }
                if (mfStarted) { MFShutdown(); mfStarted = false; }
                CoUninitialize();
                return 0;
            }
            gControl = o.controlEnabled ? control.get() : nullptr;
            if (controlReady) {
                std::ostringstream ctl;
                ctl << "control.connected rtt_ms=" << controlRtt;
                logLine(ctl.str());
                logLine(std::string("keymap.preset=") + jl::keymap::presetName(gKeys.preset()));
                gConnectionInfo.controlConnected = true;
                gConnectionInfo.rttMs = controlRtt;

                const auto videoConfig = control->negotiateVideo(
                    o.codec, h264Supported, hevcSupported, o.bitrateMbps, o.audio == "on");
                if (videoConfig.acked) noteHostPlatform(videoConfig.hostInfo, "startup");
                if (videoConfig.negotiated) {
                    videoNegotiatedAtStart = true;
                    effectiveCodec = videoConfig.codec;
                    hostSupportsNack = videoConfig.hostSupportsNack;
                    hostSupportsAbr = videoConfig.hostSupportsAbr;
                    hostSupportsAudio = videoConfig.hostSupportsAudio;
                    effectiveBitrateMbps = videoConfig.bitrateMbps;
                    if (!o.widthExplicit &&
                        videoConfig.remoteWidth > 0 && videoConfig.remoteHeight > 0) {
                        o.width = videoConfig.remoteWidth;
                        o.height = videoConfig.remoteHeight;
                        gRemoteWidth = o.width;
                        gRemoteHeight = o.height;
                    }
                    std::ostringstream cfg;
                    cfg << "video.negotiated codec=" << effectiveCodec
                        << " bitrate_mbps=" << effectiveBitrateMbps
                        << " restarted=" << (videoConfig.streamRestarted ? "yes" : "no")
                        << " host_hevc=" << (videoConfig.hostSupportsHevc ? "yes" : "no")
                        << " fallback=" << (videoConfig.codecFallback ? "yes" : "no")
                        << " host_nack=" << (videoConfig.hostSupportsNack ? "yes" : "no")
                        << " host_abr=" << (videoConfig.hostSupportsAbr ? "yes" : "no")
                        << " host_audio=" << (videoConfig.hostSupportsAudio ? "yes" : "no")
                        << " remote_size=" << videoConfig.remoteWidth << "x"
                        << videoConfig.remoteHeight;
                    logLine(cfg.str());
                    if (effectiveCodec == "hevc" && !o.widthExplicit &&
                        (videoConfig.remoteWidth == 0 || videoConfig.remoteHeight == 0)) {
                        logLine("video.hevc_remote_size_missing; requesting h264 fallback");
                        const auto fallbackConfig = control->negotiateVideo(
                            "h264", true, hevcSupported, o.bitrateMbps, o.audio == "on");
                        if (fallbackConfig.negotiated && fallbackConfig.codec == "h264") {
                            effectiveCodec = "h264";
                            effectiveBitrateMbps = fallbackConfig.bitrateMbps;
                            if (fallbackConfig.remoteWidth > 0 && fallbackConfig.remoteHeight > 0) {
                                o.width = fallbackConfig.remoteWidth;
                                o.height = fallbackConfig.remoteHeight;
                                gRemoteWidth = o.width;
                                gRemoteHeight = o.height;
                            }
                            logLine("video.fallback_selected codec=h264 bitrate_mbps=" +
                                    std::to_string(effectiveBitrateMbps));
                        } else {
                            effectiveCodec = "h264";
                            effectiveBitrateMbps = 25;
                            logLine("video.hevc_remote_size_missing fallback=legacy-h264");
                        }
                    }
                } else {
                    effectiveCodec = "h264";
                    effectiveBitrateMbps = 25;
                    logLine("video.negotiation=legacy-fallback codec=h264 bitrate_mbps=25");
                }
            } else {
                gConnectionInfo.controlConnected = false;
                controlStartupFailed = true;
                logLine("control.initial_connect_failed; will reconnect on input");
                effectiveCodec = "h264";
                effectiveBitrateMbps = 25;
                logLine("video.negotiation=control-unavailable codec=h264 bitrate_mbps=25");
            }
            control->setIoTimeoutMs(100);
        }
        // r3 (Pepper's r2 review, item 2): a read-only view (--no-control)
        // opens the MRM1 channel too, for the keep-alive, keyframe requests,
        // NACKs and the audio request; only its pointer moves are off.
        const jl::viewer::UdpPlan chanPlan = jl::viewer::udpPlan(o.controlEnabled, o.mouseMoveTransport, false, false, false, false);
        if (chanPlan.channel) {
            mouseMoveUdp = std::make_unique<MouseMoveUdpChannel>(o.bindIp, o.sourceIp, o.mouseUdpPort);
            mouseMoveUdp->setInputEnabled(chanPlan.input);
            gMouseMoveUdp = mouseMoveUdp.get();
        }
        if (o.controlEnabled) {
            if (chanPlan.input) {
                logLine("mouse.move_transport=udp remote=" + o.sourceIp + ":" + std::to_string(o.mouseUdpPort));
            } else {
                gMouseMoveUdp = nullptr;
                logLine("mouse.move_transport=tcp");
            }

            clipboard = std::make_unique<ClipboardChannel>(
                o.bindIp, o.sourceIp, o.controlPort, std::make_shared<WinTextClipboard>(),
                [](const std::string& message) { logLine(message); });
            clipboard->start();
            gClipboard = clipboard.get();
            logLine("clipboard.enabled mode=unicode-text max_bytes=61440");
            // File transfer: its own TCP connection (F1 probe, F2 paste upload).
            fileSession = std::make_unique<FileSession>(
                o.bindIp, o.sourceIp, o.controlPort,
                [](const std::string& message) { logLine(message); });
            fileSession->setUploadDoneCallback([] {
                if (HWND w = gViewerHwnd) PostMessageW(w, WM_MR_FILE_UPLOAD_DONE, 0, 0);
            });
            fileSession->start();
            gFileSession = fileSession.get();
            // F3: a second file session that receives Finder copies and puts
            // them on the Windows clipboard for Explorer to paste.
            filePullSession = std::make_unique<FileSession>(
                o.bindIp, o.sourceIp, o.controlPort,
                [](const std::string& message) { logLine(message); }, FileSession::Role::Pull);
            filePullSession->setMaxMbps(readFileTransferMaxMbps());
            filePullSession->setPullNoticeCallback([](FileSession::PullNotice n) {
                if (HWND w = gViewerHwnd) PostMessageW(w, WM_MR_FILE_PULL_NOTICE, WPARAM(n), 0);
            });
            filePullSession->start();
            gFilePullSession = filePullSession.get();
        } else {
            logLine("mrm1.read_only remote=" + o.sourceIp + ":" + std::to_string(o.mouseUdpPort) + " input=off");
            logLine("control.disabled");
            logLine("clipboard.disabled");
        }

        logLine("present.mode=" + o.presentMode);
        // --fullscreen-proto tearing (review of #120 r1, item 3, and r2,
        // item 1): a tearing swap chain only when the window really became
        // the borderless window (on(), not the command line), and tearing
        // presents only while it covers its monitor right now (the window
        // gate, cleared by any move, resize or minimize that uncovers it).
        const jl::fsproto::Mode fsMode = gFsProto.requested();
        const bool fsTearing = jl::fsproto::wantTearingSwapChain(fsMode, gFsProto.on());
        const std::atomic<bool>* fsTearingWindow = fsTearing ? gFsProto.activeFlag() : nullptr;
        std::unique_ptr<VideoPipeline> video;
        try {
            video = std::make_unique<VideoPipeline>(
                hwnd, o.width, o.height, o.fps, o.videoBackend, effectiveCodec, o.presentMode, o.cpuScale,
                fsTearing, fsTearingWindow);
        } catch (const std::exception& e) {
            if (effectiveCodec != "hevc" || !control) throw;
            logLine(std::string("video.hevc_init_failed reason=") + e.what());
            logLine("video.fallback_request=h264");
            const auto fallbackConfig = control->negotiateVideo(
                "h264", true, hevcSupported, o.bitrateMbps, o.audio == "on");
            if (!fallbackConfig.negotiated || fallbackConfig.codec != "h264") {
                throw;
            }
            effectiveCodec = "h264";
            effectiveBitrateMbps = fallbackConfig.bitrateMbps;
            logLine("video.fallback_selected codec=h264 bitrate_mbps=" +
                    std::to_string(effectiveBitrateMbps));
            video = std::make_unique<VideoPipeline>(
                hwnd, o.width, o.height, o.fps, o.videoBackend, effectiveCodec, o.presentMode, o.cpuScale,
                fsTearing, fsTearingWindow);
        }
        // The mode the session really runs, for the measurement.
        if (fsMode != jl::fsproto::Mode::Off)
            logLine(jl::fsproto::actualLine(fsMode, gFsProto.active(), video->tearingSwapChain(), "start"));
        jl::fsproto::Mode fsLastActual = jl::fsproto::actualMode(fsMode, gFsProto.active(), video->tearingSwapChain());

        // From here a lost control connection (and its AUTH) is re-made off
        // the UI thread, so input never stalls video presentation.
        if (control) control->setBackgroundReconnect(true);
        // PR-C r5 (Pepper's r4 review, item 3): a read-only view negotiates
        // the video configuration again on every new control session, on the
        // reconnect worker (never the UI thread). It asks for what the
        // session already runs, so the Mac keeps the stream as it is; the
        // loop below applies what the ACK says now (audio).
        // H2 (Pepper's H2 review, item 4): so does an interactive view whose
        // start-up exchange got no ACK, until one says what the host is; the
        // loop below then turns it off.
        // Hand test of #106 at b3e19f5: so does an interactive view whose
        // host reads FRAME_SHOWN, so that a session the viewer makes again
        // on its own says caps 0x20 to the host again (host_info.hpp,
        // renegotiateOnReconnect).
        if (control && jl::hostinfo::renegotiateOnReconnect(o.controlEnabled, gHostPlatformKnown, control->frameShown())) {
            const bool hevcNow = effectiveCodec == "hevc";
            const uint16_t bitrateNow = videoNegotiatedAtStart ? effectiveBitrateMbps : o.bitrateMbps;
            control->setRenegotiateOnReconnect(effectiveCodec, h264Supported, hevcNow, bitrateNow, o.audio == "on");
            logLine("video.renegotiate_on_reconnect codec=" + effectiveCodec +
                    " bitrate_mbps=" + std::to_string(bitrateNow) +
                    (!o.controlEnabled    ? ""
                     : !gHostPlatformKnown ? " reason=host_platform_unknown"
                                           : " reason=frame_shown"));
        }
        // Hand tests only: JERISLINK_TEST_FLUSH_HOLD_MS (1-5000) holds each
        // event the reconnect worker took from the queue for that long
        // before its focus check and send, so a focus loss can be made to
        // land on an event in flight. Unset in normal use.
        if (control) {
            char hold[16]{};
            const DWORD hl = GetEnvironmentVariableA("JERISLINK_TEST_FLUSH_HOLD_MS", hold, DWORD(std::size(hold)));
            const int holdMs = (hl > 0 && hl < std::size(hold)) ? std::atoi(hold) : 0;
            if (holdMs > 0 && holdMs <= 5000) {
                control->setBeforeFlushSendForTest([holdMs] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(holdMs));
                });
                logLine("control.test_flush_hold_ms=" + std::to_string(holdMs));
            }
        }

        gConnectionInfo.effectiveCodec = effectiveCodec;
        gConnectionInfo.effectiveBitrateMbps = effectiveBitrateMbps;
        gConnectionInfo.remoteWidth = o.width;
        gConnectionInfo.remoteHeight = o.height;
        gConnectionInfo.fps = o.fps;
        gConnectionInfo.backend = video->activeBackend();
        gConnectionInfo.decoder = video->decoderName();
        gConnectionInfo.adapter = video->adapterName();
        updateViewerTitle(hwnd);
        logLine("viewer.title_status codec=" + effectiveCodec +
                " bitrate_mbps=" + std::to_string(effectiveBitrateMbps));

        // Before the first frame can come: the waiting card and title.
        waitStatusTick(hwnd, 0, control && control->connected(), controlStartupFailed, steadyMsNow() - waitStartMs);
        logLine("viewer.waiting_for_stream");
        const bool strictLossRecovery = o.lossRecovery == "strict";
        logLine("loss.recovery=" + o.lossRecovery);
        // NACK needs strict recovery, the MRM1 channel and a host that said so.
        const bool nackEnabled = strictLossRecovery && o.nack == "on" && hostSupportsNack && mouseMoveUdp;
        logLine(std::string("loss.nack=") + (nackEnabled ? "on" : "off") +
                " requested=" + o.nack +
                " host_nack=" + (hostSupportsNack ? "yes" : "no"));
        // ABR: the host only adapts when it set ACK flag 0x40 and gets 0x42 reports.
        const bool abrEnabled = o.abr == "on" && hostSupportsAbr && mouseMoveUdp;
        logLine(std::string("abr=") + (abrEnabled ? "on" : "off") +
                " requested=" + o.abr +
                " host_abr=" + (hostSupportsAbr ? "yes" : "no"));
        // Audio: the host said it can (ACK flag 0x80) and the MRM1 channel is
        // up. The player has its own socket and threads; the loop below only
        // repeats the MRM1 0x45 request naming that socket's port every second.
        // r3 (item 2): also in a read-only view (udp_plan.hpp). The ping runs
        // whenever ABR reports do, even with NACK off (viewer RTT r2).
        jl::viewer::UdpPlan mrm1Plan = jl::viewer::udpPlan(o.controlEnabled, o.mouseMoveTransport, hostSupportsNack,
                                                           o.audio == "on", hostSupportsAudio, abrEnabled);
        // A/V sync (2026-11-30, av_sync.hpp): every 250 ms the decode and
        // playout samples go to the controller; every 2 s it may move the
        // extra audio delay. --av-sync off: measured and logged only. The
        // player is told apart by its start and stop below, not its address
        // (#87 r1 item 2). Its start and stop, a stream reset, a new media
        // session (a control AUTH, #87 r3) and an audio device reopen start
        // a new sampling generation: samples of frames and packets from
        // before are not counted (#87 r2).
        jl::avsync::Controller avSync(o.avSync == "on");
        jl::avsync::PlayerSync<jl::audio::AudioPlayer> avSyncLink(avSync);
        // r4 (item 2): also run by a read-only view that negotiates later.
        auto startAudio = [&] {
            if (audio || !mrm1Plan.audio || !mouseMoveUdp) return;
            audio = std::make_unique<jl::audio::AudioPlayer>([](const std::string& m) { logLine(m); });
            std::string audioErr;
            if (audio->start(o.bindIp, o.sourceIp, audioErr)) {
                audio->setMuted(gAudioMuted);
                ensureAudioVolumeLoaded();
                audio->setVolumePercent(gAudioVolumePct);
                gAudio = audio.get();
                avSyncLink.playerStarted(*audio);  // starts with the controller's delay
                mouseMoveUdp->sendAudioRequest(true, audio->port());
            } else {
                logLine("audio.start_failed reason=" + audioErr);
                audio.reset();
            }
        };
        // r5 (item 3): a renegotiation whose ACK no longer offers audio.
        auto stopAudio = [&] {
            if (!audio) return;
            if (mouseMoveUdp) mouseMoveUdp->sendAudioRequest(false, 0);
            audio->stop();
            gAudio = nullptr;
            avSyncLink.playerStopped();
            audio.reset();
            logLine("audio.stopped reason=host_audio_off");
        };
        startAudio();
        logLine(std::string("audio=") + (audio ? "on" : "off") +
                " requested=" + o.audio +
                " host_audio=" + (hostSupportsAudio ? "yes" : "no") +
                " port=" + std::to_string(audio ? audio->port() : 0) +
                " muted=" + (gAudioMuted ? "yes" : "no") +
                " volume=" + std::to_string(gAudioVolumePct));
        if (nackEnabled || abrEnabled) {
            // Wake up often enough for the 2 ms reorder grace and 40 ms hold.
            DWORD nackTimeout = 5;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&nackTimeout), sizeof(nackTimeout));
        }
        // The loop waits on the socket, window messages, the MRM1 socket
        // (pongs, cursor shapes) and (while a decoded frame waits for a free
        // back buffer) the swap chain latency object, so a pending frame is
        // presented as soon as the display frees a buffer instead of after
        // the next packet or receive timeout.
        // WSAEventSelect makes the socket non-blocking.
        const DWORD loopWaitMs = (nackEnabled || abrEnabled) ? 5 : 16;
        WSAEVENT socketEvent = WSACreateEvent();
        if (socketEvent == WSA_INVALID_EVENT || WSAEventSelect(s, socketEvent, FD_READ) != 0) {
            if (socketEvent != WSA_INVALID_EVENT) WSACloseEvent(socketEvent);
            closesocket(std::exchange(s, INVALID_SOCKET));
            throw std::runtime_error("WSAEventSelect failed");
        }
        // 1 ms timer while streaming, so the 1 ms / 5 ms waits below really
        // last 1 ms / 5 ms instead of a default ~15.6 ms tick. Released when
        // this scope ends.
        const jl::ScopedTimerResolution timerPeriod(1);
        logLine(std::string("timer.period_ms=1 active=") + (timerPeriod.active() ? "yes" : "no") +
                " mrm1_wait=" + (mouseMoveUdp && mouseMoveUdp->readEvent() ? "yes" : "no"));
        optOutOfPowerThrottling();

        uint64_t rejected = 0;
        std::vector<float> decodeMs;           // per submitted frame, whole session (capped)
        std::vector<float> decodeWindowMs;     // last 5 s, for the periodic stats line
        std::vector<float> queueWaitMs;        // frame queued -> decode starts, session (capped)
        std::vector<float> queueWaitWindowMs;
        std::vector<float> loopBusyWindowMs;   // main loop work per iteration (not its wait)
        // Busy max and stalls exclude time inside Windows modal loops
        // (caption buttons, move/size, menus), logged as loop.modal.
        jl::LoopStallCounter loopStalls;
        // loop.slow_iter: own time >= 16 ms, one line per second below 100 ms.
        jl::SlowIterLimiter slowIterLog(16.0, 100.0, 1000.0);
        std::vector<float> displayLatencyWindowMs;   // present -> vblank, last 5 s
        std::vector<float> displayLatencyMs;         // whole session (capped)
        constexpr size_t kMaxDecodeSamples = 1u << 20;
        const auto takeVideoSamples = [&](jl::VideoWorker& w) {
            const size_t d0 = decodeWindowMs.size(), q0 = queueWaitWindowMs.size();
            w.takeSamples(decodeWindowMs, queueWaitWindowMs);
            for (size_t i = d0; i < decodeWindowMs.size() && decodeMs.size() < kMaxDecodeSamples; ++i)
                decodeMs.push_back(decodeWindowMs[i]);
            for (size_t i = q0; i < queueWaitWindowMs.size() && queueWaitMs.size() < kMaxDecodeSamples; ++i)
                queueWaitMs.push_back(queueWaitWindowMs[i]);
        };

        // Decode and present run on their own thread from here on: the
        // pipeline is only touched by that thread until stopAndWait().
        PipelineSink videoSink(*video);
        videoSink.published();
        jl::VideoWorker videoWorker(videoSink, jl::VideoWorkerConfig{},
            [] { if (gMouseMoveUdp) gMouseMoveUdp->requestKeyframe(); },
            [](const std::string& line) { logLine(line); });
        videoWorker.start();
        logLine("video.thread=started");

        jl::ReceiverConfig rcfg;
        rcfg.strict = strictLossRecovery;
        rcfg.nack = nackEnabled;
        if (gConnectionInfo.rttMs > 0) rcfg.defaultRttMs = gConnectionInfo.rttMs;
        jl::ReceiverHooks hooks;
        // A/V sync (2026-11-30): the receiver names a frame's capture time
        // (MR02 flag 0x08) right before submitting it; it rides with the
        // frame to the decode thread, with the sampling generation it was
        // queued in. A stream reset (a new encoder) starts a new
        // generation, also when the audio player stays (#87 r2); a
        // reconnect does at the next sync tick even when the frame IDs
        // carry on and the receiver never resets (#87 r3).
        uint64_t submitCaptureUs = 0;
        hooks.captureTime = [&submitCaptureUs](uint64_t, uint64_t captureUs) { submitCaptureUs = captureUs; };
        // Review of #106 r13 (item 1): the control connection generation of
        // the frame's first packet goes with it to the present, so
        // FRAME_SHOWN never confirms a frame from an earlier connection.
        uint64_t submitStreamGen = 0;
        hooks.streamGeneration = [&submitStreamGen](uint64_t, uint64_t gen) { submitStreamGen = gen; };
        hooks.submit = [&](uint64_t fid, const std::vector<uint8_t>& frame, bool discontinuity, bool keyFrame) {
            videoWorker.pushFrame(fid, frame, discontinuity, keyFrame, std::exchange(submitCaptureUs, 0),
                                  avSyncLink.generation(), std::exchange(submitStreamGen, 0));
        };
        hooks.resetForNewStream = [&] {
            videoWorker.pushReset();
            avSyncLink.streamReset();
        };
        hooks.requestKeyframe = [] { if (gMouseMoveUdp) gMouseMoveUdp->requestKeyframe(); };
        hooks.sendNack = [](uint64_t fid, const std::vector<jl::NackRange>& ranges) {
            if (gMouseMoveUdp) gMouseMoveUdp->sendNack(fid, ranges);
        };
        hooks.log = [](const std::string& line) { logLine(line); };
        jl::VideoReceiver receiver(rcfg, std::move(hooks));
        receiver.start();

        std::vector<uint8_t> buf(2048);
        auto start = std::chrono::steady_clock::now();
        auto lastPacket = start;
        auto lastPing = start - std::chrono::seconds(1);
        auto lastAudioRequest = start;
        auto lastAudioStats = start;
        auto lastAvSync = start;
        bool avSyncMeasuredOnce = false;
        uint64_t prevCaptureTimed = 0;
        logLine("av_sync=" + o.avSync + " max_extra_ms=150 window_ms=2000 deadband_ms=15");
        uint64_t lastAudioPayloadBytes = 0;
        auto lastStats = start;
        bool gotAny = false;
        const auto msSince = [&start](std::chrono::steady_clock::time_point t) {
            return std::chrono::duration<double, std::milli>(t - start).count();
        };
        jl::PresentedFpsSampler presentedFps;
        // Present counters at the previous stats line (window deltas).
        uint64_t prevDecoded = 0, prevPresented = 0, prevBusyDrops = 0, prevBusyRetries = 0;
        uint64_t prevCpuPainted = 0;  // gCpuStats.painted at the last stats line
        uint64_t prevHiddenDrops = 0, prevOccluded = 0;
        bool loggedStartupInput = false;
        auto firstPacket = start;
        // Receiver loss counters at the previous stats line (window deltas).
        uint64_t prevLossExpected = 0, prevLossRaw = 0, prevLossAfter = 0;
        // ABR: arrival-delay slope and the loss deltas of each 250 ms report.
        jl::ArrivalSlope arrivalSlope(o.fps > 0 ? 1000.0 / o.fps : 1000.0 / 60);
        auto lastReport = start;
        uint64_t repLossExpected = 0, repLossRaw = 0, repLossAfter = 0;
        double lastSlopeMs = 0.0;
        uint16_t lastRttReportMs = 0;   // rtt_ms of the last 0x42 report
        uint64_t rttReportsStale = 0;   // 0x42 reports sent with rtt_ms 0 after an echo (stale)

        // Main loop work per iteration, up to its wait or its next packet
        // (a stall here delays input).
        auto iterStart = std::chrono::steady_clock::now();
        // Where a long iteration went (logged as loop.slow_iter): each phase
        // runs from the previous mark to markPhase().
        jl::IterPhases iterPhases;
        double phaseMarkMs = 0.0;
        const auto markPhase = [&](jl::IterPhase p) {
            const double t = steadyMsNow();
            iterPhases.add(p, t - phaseMarkMs);
            phaseMarkMs = t;
        };
        const auto noteLoopBusy = [&](std::chrono::steady_clock::time_point end) {
            const double busy = std::chrono::duration<double, std::milli>(end - iterStart).count();
            const double modalMs = gModal.takeIterMs();
            const double own = loopStalls.note(busy, modalMs);
            if (loopBusyWindowMs.size() < (1u << 16)) loopBusyWindowMs.push_back(static_cast<float>(own));
            if (slowIterLog.shouldLog(own, steadyMsNow())) {
                using P = jl::IterPhase;
                const jl::PumpDetail& pd = gIterPump;
                double suppressedMaxMs = 0.0;
                const uint64_t suppressed = slowIterLog.takePending(suppressedMaxMs);
                char lb[640];
                std::snprintf(lb, sizeof(lb),
                              "loop.slow_iter ms=%.1f busy_ms=%.1f modal_ms=%.1f top=%s"
                              " pre_ms=%.1f pump_ms=%.1f video_info_ms=%.1f net_tx_ms=%.1f stats_ms=%.1f"
                              " recv_ms=%.1f packet_ms=%.1f other_ms=%.1f"
                              " peek_ms=%.1f dispatch_ms=%.1f msgs=%u hook_ms=%.1f hook_calls=%u"
                              " wndproc_ms=%.1f wndproc_calls=%u slow_msg=0x%04x slow_msg_ms=%.1f"
                              " focused=%d iconic=%d suppressed=%llu suppressed_max_ms=%.1f",
                              own, busy, modalMs, iterPhases.topName(busy),
                              iterPhases.get(P::Pre), iterPhases.get(P::Pump), iterPhases.get(P::VideoInfo),
                              iterPhases.get(P::NetTx), iterPhases.get(P::Stats), iterPhases.get(P::Recv),
                              iterPhases.get(P::Packet), iterPhases.other(busy),
                              pd.peekMs, pd.dispatchMs, static_cast<unsigned>(pd.msgs), pd.hookMs,
                              static_cast<unsigned>(pd.hookCalls), pd.wndprocMs,
                              static_cast<unsigned>(pd.wndprocCalls), static_cast<unsigned>(pd.slowMsg),
                              pd.slowMsgMs, gViewerFocused ? 1 : 0, IsIconic(hwnd) ? 1 : 0,
                              static_cast<unsigned long long>(suppressed), suppressedMaxMs);
                logLine(lb);
            }
        };
        // Keep-alives and packet handling, shared by the main loop and the
        // session timer that runs while Windows holds a modal loop.
        auto sendKeepAlives = [&](std::chrono::steady_clock::time_point now) {
            // r3 (item 2): a read-only view pings even without NACK support;
            // the ping keeps its presence up on the Mac. So does a viewer
            // sending ABR reports: their rtt_ms comes from the echo.
            if (mrm1Plan.keepAlive && mouseMoveUdp && now - lastPing >= std::chrono::seconds(1)) {
                mouseMoveUdp->sendPing();
                lastPing = now;
            }
            // H2 r9 (Pepper's review of 0d74abe, item 1): to a Windows host,
            // a liveness ping on the control connection every second, from
            // this (the input) thread: a hung viewer stops sending them and
            // the host lets go of its keys and buttons. Not a read-only view
            // (no gControl: it never holds anything).
            if (gControl) gControl->livenessTick(now);
            // H7b (review of #106 r1, item 2): to a Windows host that reads
            // it, the newest frame on screen (MRC1 0x28 FRAME_SHOWN), from
            // this thread, on the connection keys and clicks go on: the
            // host lets input onto a desktop it switched to only after it.
            videoSink.hostReadsFrameShown.store(gControl && gControl->frameShown(), std::memory_order_relaxed);
            // Review of #106 r13 (item 1): only a frame from this connection.
            if (gControl) {
                const jl::StreamFrame shown = videoSink.shownFrame();
                gControl->frameShownTick(now, shown.fid, shown.gen);
            }
            if (audio && now - lastAudioRequest >= std::chrono::seconds(1)) {
                // Keep-alive: the host stops capturing 3 s after the last request.
                mouseMoveUdp->sendAudioRequest(true, audio->port());
                lastAudioRequest = now;
            }
        };
        jl::udptag::View videoTag;
        jl::udptag::DropLog videoTagLog;
        uint64_t videoTagDrops = 0;
        // Returns false for a datagram from another address or with a bad
        // tag (dropped).
        auto onDatagram = [&](int n, const sockaddr_in& peer,
                              std::chrono::steady_clock::time_point now) {
            const auto packetGapMs = gotAny
                ? std::chrono::duration_cast<std::chrono::milliseconds>(now - lastPacket).count()
                : 0;
            // PR-C: a datagram without a good tag is dropped before it counts
            // as a sign of life or reaches the receiver.
            if (peer.sin_addr.s_addr == allowed.s_addr) {
                // Review of #106 r15: the check, and the stream generation
                // the receiver gives the frame: the UDP session that checked
                // it (checkVideoDatagram).
                const auto v = jl::checkVideoDatagram(videoTag, receiver, buf.data(), n);
                if (v != jl::udptag::Verdict::Ok) {
                    ++videoTagDrops;
                    videoTagLog.note("mr02", v, [](const std::string& m) { logLine(m); });
                    return false;
                }
            }
            if (!gotAny) firstPacket = now;
            gotAny = true;
            lastPacket = now;
            if (peer.sin_addr.s_addr != allowed.s_addr) {
                ++rejected;
                return false;
            }
            if (abrEnabled && n >= 20 && std::memcmp(buf.data(), "MR02", 4) == 0) {
                arrivalSlope.onPacket(jl::receiverBe64(buf.data() + 6), (buf[5] & 0x04) != 0, msSince(now));
            }
            receiver.onPacket(buf.data(), static_cast<size_t>(n), msSince(now), packetGapMs);
            receiver.tick(msSince(now));
            return true;
        };
        gSessionModalTick = [&] {
            sendKeepAlives(std::chrono::steady_clock::now());
            for (int i = 0; i < 512; ++i) {
                sockaddr_in peer{};
                int plen = sizeof(peer);
                const int n = recvfrom(s, reinterpret_cast<char*>(buf.data()),
                                       static_cast<int>(buf.size()), 0,
                                       reinterpret_cast<sockaddr*>(&peer), &plen);
                if (n == SOCKET_ERROR) break;
                onDatagram(n, peer, std::chrono::steady_clock::now());
            }
            receiver.tick(msSince(std::chrono::steady_clock::now()));
        };
        // Clears the tick (it refers to this scope), the timers and the
        // overlay on every way out of the session, exceptions included.
        struct SessionTickGuard {
            ~SessionTickGuard() {
                gSessionModalTick = nullptr;
                if (gViewerHwnd) {
                    KillTimer(gViewerHwnd, kSessionTickTimer);
                    KillTimer(gViewerHwnd, kOverlayHoverTimer);
                }
                overlayDestroy();
                fileUiEndSession();
            }
        } sessionTickGuard;
        gMainLoopRecvMs = steadyMsNow();
        SetTimer(hwnd, kSessionTickTimer, kSessionTickMs, nullptr);
        SetTimer(hwnd, kOverlayHoverTimer, kOverlayHoverMs, nullptr);
        gSessionHostLabel = o.sourceIp;
        overlayCreate(hwnd);
        overlayShow(false, "session-start", 4000);

        double nextPausedCheckMs = 0;
        // r4 (item 2): a read-only view gets its session back on its own.
        jl::viewer::ReadOnlyRecovery readOnly;
        uint64_t readOnlyReconnects = 0;
        gLoopStartTick = GetTickCount();
        gLoopStarted = true;
        gLoopResponsiveMs = steadyMsNow();
        gModal.takeIterMs();
        gModal.takeWindowMs();
        while (!gWindowClosed) {
            iterStart = std::chrono::steady_clock::now();
            if (gAuthHalt.exchange(false)) {
                gRelaunch = true;
                {
                    std::lock_guard<std::mutex> g(gAuthHaltMutex);
                    gRelaunchNote = gAuthHaltNote;
                    gRelaunchAuth = gAuthHaltHandoff;
                }
                logLine("session.end reason=auth");
                break;
            }
            // r5: a background channel whose NoChallenge retries ran out.
            // Only that channel is affected; video, audio and the session go on.
            if (steadyMsNow() >= nextPausedCheckMs) {
                nextPausedCheckMs = steadyMsNow() + 250;
                const auto pausedAc = jl::auth::current();
                const uint32_t paused = pausedAc ? pausedAc->takePausedChannels() : 0;
                if (paused) showChannelPaused(paused);
                // Until the first presented frame: the waiting card.
                if (!gWaitDone) {
                    waitStatusTick(hwnd, videoSink.presented.load(std::memory_order_relaxed),
                                   control && control->connected(), controlStartupFailed,
                                   steadyMsNow() - waitStartMs);
                }
                // r2: the Mac said another viewer took the session: halts the
                // attempt (gAuthHalt, next iteration), no reconnect.
                if (control) {
                    control->pollHostNotice();
                    // Read-only: no input ever asks for a reconnect, so the
                    // session is brought back here when it dropped.
                    if (!o.controlEnabled) {
                        // r4 (item 2): also the negotiation the start-up
                        // could not do, and a new round after a pause.
                        const double nowMs = steadyMsNow();
                        const auto rs = control->reconnectStats();
                        if (rs.reconnects != readOnlyReconnects) {
                            readOnlyReconnects = rs.reconnects;
                            readOnly.sessionBack();
                        }
                        // r14 (Pepper's r13 review, item 4): the automatic
                        // retries stop after kAutoRetryCapMs down in total;
                        // the attempt ends and the launch screen says so.
                        if (readOnly.retryExpired(rs.live, nowMs) && jl::auth::mayConnect()) {
                            logLine("control.read_only_retry_stopped down_ms=" + std::to_string(int(readOnly.downMs(nowMs))));
                            if (auto c = jl::auth::current()) c->autoRetryStopped(readOnly.downMs(nowMs));
                        } else {
                            if (readOnly.wantResume(rs.pausedNow, nowMs) && control->resumeOnUserKey()) {
                                logLine("control.read_only_resume round=" + std::to_string(readOnly.resumes()) +
                                        " next_gap_ms=" + std::to_string(int(readOnly.resumeGapMs())));
                            }
                            control->keepSession();
                        }
                        // r5 (Pepper's r4 review, item 3): the worker
                        // renegotiated on a new control session; apply what
                        // the Mac offers now. Nothing here waits.
                        if (const auto vc = control->takeRenegotiated()) {
                            if (vc->acked) noteHostPlatform(vc->hostInfo, "renegotiate");
                            if (vc->negotiated && vc->codec == effectiveCodec) {
                                hostSupportsAudio = vc->hostSupportsAudio;
                                // NACK stays as the start set it: the
                                // receiver was built for that.
                                mrm1Plan = jl::viewer::udpPlan(o.controlEnabled, o.mouseMoveTransport, hostSupportsNack,
                                                               o.audio == "on", hostSupportsAudio, abrEnabled);
                                if (mrm1Plan.audio) startAudio();
                                else stopAudio();
                                logLine(std::string("video.renegotiated codec=") + vc->codec +
                                        " bitrate_mbps=" + std::to_string(vc->bitrateMbps) +
                                        " restarted=" + (vc->streamRestarted ? "yes" : "no") +
                                        " host_audio=" + (vc->hostSupportsAudio ? "yes" : "no") +
                                        " keepalive=" + (mrm1Plan.keepAlive ? "on" : "off") +
                                        " audio=" + (audio ? "on" : "off") +
                                        " reconnects=" + std::to_string(rs.reconnects));
                            } else {
                                logLine(std::string("video.renegotiate_refused negotiated=") + (vc->negotiated ? "yes" : "no") +
                                        " codec=" + vc->codec + " running=" + effectiveCodec + " audio=unchanged");
                            }
                        }
                    } else if (!gHostPlatformKnown) {
                        // H2 (Pepper's H2 review, item 4): the start-up
                        // exchange got no ACK. A new control session
                        // renegotiates (worker) and its ACK says what the
                        // host is; until then keys wait, so the session is
                        // brought back here as for a read-only view.
                        if (const auto vc = control->takeRenegotiated()) {
                            noteHostPlatform(vc->hostInfo, "renegotiate");
                            // Hand test of #106 at b3e19f5: a host that
                            // reads FRAME_SHOWN keeps getting it.
                            if (jl::hostinfo::renegotiateOnReconnect(true, gHostPlatformKnown, control->frameShown())) {
                                logLine(std::string("video.renegotiate_on_reconnect on reason=frame_shown negotiated=") +
                                        (vc->negotiated ? "yes" : "no"));
                            } else {
                                control->clearRenegotiateOnReconnect();
                                logLine(std::string("video.renegotiate_on_reconnect off reason=host_platform_known negotiated=") +
                                        (vc->negotiated ? "yes" : "no"));
                            }
                        } else {
                            control->keepSession();
                        }
                    } else if (const auto vc = control->takeRenegotiated()) {
                        // Hand test of #106 at b3e19f5: the worker sent
                        // VIDEO_CONFIG again on a new control session, for a
                        // host that reads FRAME_SHOWN (caps 0x20 for that
                        // session). Audio and the UDP plan stay as the start
                        // set them; a host that no longer reads FRAME_SHOWN
                        // gets no more.
                        const bool stillReads = control->frameShown();
                        logLine(std::string("video.renegotiated codec=") + vc->codec +
                                " bitrate_mbps=" + std::to_string(vc->bitrateMbps) +
                                " negotiated=" + (vc->negotiated ? "yes" : "no") +
                                " restarted=" + (vc->streamRestarted ? "yes" : "no") +
                                " frame_shown=" + (stillReads ? "yes" : "no") + " reason=frame_shown audio=unchanged");
                        if (!jl::hostinfo::renegotiateOnReconnect(true, true, stillReads)) {
                            control->clearRenegotiateOnReconnect();
                            logLine("video.renegotiate_on_reconnect off reason=frame_shown_off");
                        }
                    }
                }
            }
            phaseMarkMs = steadyMsNow();
            iterPhases.reset();
            gIterPump.reset();
            if (videoWorker.failed()) throw std::runtime_error(videoWorker.error());
            if (mouseMoveUdp) {
                uint8_t cursorShape = gRemoteCursorShape;
                if (mouseMoveUdp->pollCursorShape(cursorShape)) {
                    applyRemoteCursorShape(hwnd, cursorShape);
                }
                if (mouseMoveUdp->pongRx() > 0) receiver.setRttMs(mouseMoveUdp->rttMs());
            }
            markPhase(jl::IterPhase::Pre);
            pumpMessages();
            markPhase(jl::IterPhase::Pump);
            if (gWindowClosed) break;
            if (gHardwareRepaintRequested || gCpuRescaleRequested) {
                gHardwareRepaintRequested = false;
                gCpuRescaleRequested = false;
                videoWorker.requestRepaint();
            }
            applyVideoInfo(hwnd);
            markPhase(jl::IterPhase::VideoInfo);

            auto now = std::chrono::steady_clock::now();
            presentedFps.update(msSince(now), videoSink.presented.load());
            sendKeepAlives(now);
            if (audio && now - lastAudioStats >= std::chrono::seconds(10)) {
                const auto a = audio->stats();
                const double statsSec = std::chrono::duration<double>(now - lastAudioStats).count();
                const double kbps = lastAudioPayloadBytes <= a.jb.payloadBytes && statsSec > 0
                    ? double(a.jb.payloadBytes - lastAudioPayloadBytes) * 8.0 / 1000.0 / statsSec : 0.0;
                lastAudioPayloadBytes = a.jb.payloadBytes;
                std::ostringstream as;
                as << std::fixed << std::setprecision(1)
                   << "audio.stats codec=" << jl::audio::codecName(a.jb.codec) << " bitrate_kbps=" << kbps
                   << " rx=" << a.jb.packetsRx << " lost=" << a.jb.lost
                   << " fec_recovered=" << a.jb.fecRecovered << " plc_frames=" << a.jb.plcFrames
                   << " drift_inserted=" << a.jb.driftInserted << " drift_dropped=" << a.jb.driftDropped
                   << " decode_errors=" << a.jb.decodeErrors
                   << " late=" << a.jb.late << " underruns=" << a.jb.underruns
                   << " overflow_drops=" << a.jb.overflowDrops << " idle_drops=" << a.jb.idleDrops
                   << " target_ms=" << a.jb.targetMs
                   << " jitter_ms=" << a.jb.jitterMs << " buffered_ms=" << a.jb.bufferedMs
                   << " latency_ms=" << a.outputLatencyMs()
                   << " device_ok=" << (a.deviceOk ? "yes" : "no") << " device_errors=" << a.deviceErrors
                   << " device_reopens=" << a.deviceReopens << " device_notify=" << (a.deviceNotify ? "on" : "off")
                   << " device_notifications=" << a.deviceNotifications
                   << " last_reopen=\"" << a.lastReopenReason << "\""
                   << " muted=" << (a.muted ? "yes" : "no")
                   << " volume=" << a.volumePercent
                   << " session_volume=" << (a.sessionVolume ? "yes" : "no")
                   << " sync_ms=" << a.jb.syncMs << " sync_pending_ms=" << a.jb.syncPendingMs
                   << " sync_frames_added=" << a.jb.syncFramesAdded
                   << " sync_frames_removed=" << a.jb.syncFramesRemoved;
                logLine(as.str());
                lastAudioStats = now;
            }
            if (now - lastAvSync >= std::chrono::milliseconds(250)) {
                lastAvSync = now;
                bool windowDone = false;
                // The media session (#87 r3 item 2): the UDP session moves
                // on with every control AUTH (conn_auth.hpp publishes its
                // key, or open), and the host starts its new stream (new
                // IDR, frame IDs carrying on) at that AUTH too. A new one
                // starts a new sampling generation, whatever the frame IDs.
                // Given as a read, not a value (#87 r4): an AUTH can complete
                // while the tick runs, so the player reads it again under its
                // lock with each take and before the delay is set. And held
                // while the delay is set (#87 r5): the check and the write
                // are under the lock an AUTH publishes the session under.
                const jl::udptag::SessionRead mediaSession;
                const auto w = avSyncLink.tick(msSince(now), mediaSession, videoWorker, windowDone);
                if (windowDone && (w.changed || (w.measured && !avSyncMeasuredOnce))) {
                    avSyncMeasuredOnce = true;
                    std::ostringstream vs;
                    vs << std::fixed << std::setprecision(1)
                       << "av_sync." << (w.changed ? "change" : "first")
                       << " skew_ms=" << w.skewMs
                       << " video_ms=" << w.videoMs << " audio_ms=" << w.audioMs  // clock offset included
                       << " extra_ms=" << w.extraMs
                       << " video_samples=" << w.video << " audio_samples=" << w.audio
                       << " apply=" << (avSync.applying() ? "on" : "off");
                    logLine(vs.str());
                }
            }
            if (abrEnabled && now - lastReport >= std::chrono::milliseconds(250)) {
                const auto& st = receiver.stats();
                const auto w = arrivalSlope.take();
                jl::ReceiverReport r;
                r.slopeValid = w.valid;
                r.slope01Ms = w.valid ? jl::abrSlopeTo01Ms(w.slopeMs) : 0;
                if (w.valid) lastSlopeMs = w.slopeMs;
                r.windowMs = uint16_t(std::min<long long>(65535,
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - lastReport).count()));
                const auto clamp32 = [](uint64_t v) { return uint32_t(std::min<uint64_t>(v, 0xFFFFFFFFull)); };
                r.expected = clamp32(st.lossExpected - repLossExpected);
                r.lostRaw = clamp32(st.lossRaw - repLossRaw);
                r.lostAfterNack = clamp32(st.lossAfterNack - repLossAfter);
                r.rttMs = mouseMoveUdp->rttReportMs();
                if (r.rttMs == 0 && mouseMoveUdp->pongRx() > 0) ++rttReportsStale;
                lastRttReportMs = r.rttMs;
                mouseMoveUdp->sendReceiverReport(r);
                repLossExpected = st.lossExpected;
                repLossRaw = st.lossRaw;
                repLossAfter = st.lossAfterNack;
                lastReport = now;
            }
            markPhase(jl::IterPhase::NetTx);
            // --fullscreen-proto: a fit failed (the window went back), the
            // window stopped or started covering its monitor, or the GPU
            // presenter fell back; the log says the mode from here on.
            if (fsMode != jl::fsproto::Mode::Off) {
                const jl::fsproto::Mode fsNow =
                    jl::fsproto::actualMode(fsMode, gFsProto.active(), video->tearingSwapChain());
                if (fsNow != fsLastActual) {
                    fsLastActual = fsNow;
                    logLine(jl::fsproto::actualLine(fsMode, gFsProto.active(), video->tearingSwapChain(), "change"));
                }
            }
            if (now - lastStats >= std::chrono::seconds(5)) {
                const auto& st = receiver.stats();
                const jl::ReceiverLoss wloss = jl::receiverLoss(st.lossExpected - prevLossExpected,
                                                                st.lossRaw - prevLossRaw,
                                                                st.lossAfterNack - prevLossAfter);
                const double windowSec = std::max(0.001,
                    std::chrono::duration<double>(now - lastStats).count());
                takeVideoSamples(videoWorker);
                const uint64_t decodedNow = videoSink.decoded.load();
                const uint64_t presentedNow = videoSink.presented.load();
                const uint64_t cpuPaintedNow = gCpuStats.painted.load();
                const uint64_t busyDropsNow = videoSink.busyDrops.load();
                const uint64_t busyRetriesNow = videoSink.busyRetries.load();
                const uint64_t hiddenDropsNow = videoSink.hiddenDrops.load();
                const uint64_t occludedNow = videoSink.occludedPresents.load();
                {
                    const size_t d0 = displayLatencyWindowMs.size();
                    videoSink.takeDisplayLatencyMs(displayLatencyWindowMs);
                    for (size_t i = d0; i < displayLatencyWindowMs.size() && displayLatencyMs.size() < kMaxDecodeSamples; ++i)
                        displayLatencyMs.push_back(displayLatencyWindowMs[i]);
                }
                if (!loggedStartupInput && !gInputQueueStartupMs.empty()) {
                    loggedStartupInput = true;
                    std::ostringstream su;
                    su << std::fixed << std::setprecision(1)
                       << "input.startup_queued events=" << gInputQueueStartupMs.size()
                       << " max_ms=" << jl::receiverPercentile(gInputQueueStartupMs, 100)
                       << " note=queued_before_receive_loop";
                    logLine(su.str());
                }
                std::ostringstream line;
                line << std::fixed << std::setprecision(1)
                     << "stats.5s rtt_ms=" << (mouseMoveUdp ? mouseMoveUdp->rttMs() : 0.0)
                     << " decode_ms_p50=" << jl::receiverPercentile(decodeWindowMs, 50)
                     << " decode_ms_p95=" << jl::receiverPercentile(decodeWindowMs, 95)
                     << " decode_ms_max=" << jl::receiverPercentile(decodeWindowMs, 100)
                     << " frames=" << decodeWindowMs.size()
                     << " presented_fps_p5=" << jl::receiverPercentile(presentedFps.window(), 5)
                     << " presented_fps_p50=" << jl::receiverPercentile(presentedFps.window(), 50)
                     << " presented_fps_p95=" << jl::receiverPercentile(presentedFps.window(), 95)
                     << " decoded_fps=" << static_cast<double>(decodedNow - prevDecoded) / windowSec
                     << " presented_fps=" << static_cast<double>(presentedNow - prevPresented) / windowSec
                     << " present_busy_drops=" << (busyDropsNow - prevBusyDrops)
                     << " present_busy_retries=" << (busyRetriesNow - prevBusyRetries)
                     << " present_hidden_drops=" << (hiddenDropsNow - prevHiddenDrops)
                     << " present_occluded=" << (occludedNow - prevOccluded)
                     << " present_to_vblank_ms_p50=" << jl::receiverPercentile(displayLatencyWindowMs, 50)
                     << " present_to_vblank_ms_p95=" << jl::receiverPercentile(displayLatencyWindowMs, 95)
                     << " present_to_vblank_ms_max=" << jl::receiverPercentile(displayLatencyWindowMs, 100)
                     << " present_to_vblank_samples=" << displayLatencyWindowMs.size()
                     << " focused=" << (gViewerFocused ? 1 : 0)
                     << " nack_tx=" << st.nackTx
                     << " frames_repaired=" << st.framesRepaired
                     << " nack_deadline_miss=" << st.nackDeadlineMiss
                     << " strict_recovery_events=" << st.strictRecoveryEvents
                     << " nack_paused_rtt=" << st.nackPausedRtt
                     << std::setprecision(3)
                     << " loss_raw_pct=" << wloss.rawPct
                     << " loss_after_nack_pct=" << wloss.afterNackPct
                     << " held_frames=" << receiver.heldFrames()
                     << " abr_reports_tx=" << (mouseMoveUdp ? mouseMoveUdp->reportSent() : 0)
                     << " delay_slope_ms=" << lastSlopeMs
                     << " rtt_report_ms=" << lastRttReportMs
                     << " rtt_report_stale=" << rttReportsStale
                     << std::setprecision(1)
                     << " video_queue_max=" << videoWorker.takeWindowMaxDepth()
                     << " video_queue_wait_ms_p95=" << jl::receiverPercentile(queueWaitWindowMs, 95)
                     << " video_queue_wait_ms_max=" << jl::receiverPercentile(queueWaitWindowMs, 100)
                     << " loop_busy_ms_p99=" << jl::receiverPercentile(loopBusyWindowMs, 99)
                     << " loop_busy_ms_max=" << jl::receiverPercentile(loopBusyWindowMs, 100)
                     << " input_queue_ms_p50=" << jl::receiverPercentile(gInputQueueWindowMs, 50)
                     << " input_queue_ms_p99=" << jl::receiverPercentile(gInputQueueWindowMs, 99)
                     << " input_queue_ms_max=" << jl::receiverPercentile(gInputQueueWindowMs, 100)
                     << " input_events=" << gInputQueueWindowMs.size()
                     << " input_delivery_ms_max=" << gInputDeliveryWindowMaxMs
                     << " loop_modal_ms=" << gModal.takeWindowMs()
                     << " capture_timed_frames=" << (st.framesCaptureTimed - prevCaptureTimed)
                     << " av_sync_skew_ms=" << avSync.lastSkewMs()
                     << " av_sync_extra_ms=" << avSync.extraMs()
                     << " cpu_painted_fps=" << static_cast<double>(cpuPaintedNow - prevCpuPainted) / windowSec
                     << " cpu_paint_ms_max=" << gCpuStats.paintUsWin.exchange(0) / 1000.0
                     << " cpu_scale_ms_max=" << gCpuStats.scaleUsWin.exchange(0) / 1000.0;
                if (fsMode != jl::fsproto::Mode::Off)
                    line << " fsproto=" << jl::fsproto::modeName(fsLastActual);
                prevCaptureTimed = st.framesCaptureTimed;
                prevCpuPainted = cpuPaintedNow;
                logLine(line.str());
                gInputDeliveryWindowMaxMs = 0.0;
                decodeWindowMs.clear();
                queueWaitWindowMs.clear();
                loopBusyWindowMs.clear();
                gInputQueueWindowMs.clear();
                displayLatencyWindowMs.clear();
                prevHiddenDrops = hiddenDropsNow;
                prevOccluded = occludedNow;
                presentedFps.clearWindow();
                prevDecoded = decodedNow;
                prevPresented = presentedNow;
                prevBusyDrops = busyDropsNow;
                prevBusyRetries = busyRetriesNow;
                prevLossExpected = st.lossExpected;
                prevLossRaw = st.lossRaw;
                prevLossAfter = st.lossAfterNack;
                lastStats = now;
            }
            markPhase(jl::IterPhase::Stats);

            sockaddr_in peer{}; int plen = sizeof(peer);
            WSAResetEvent(socketEvent);
            gMainLoopRecvMs = steadyMsNow();
            int n = recvfrom(s, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
                             reinterpret_cast<sockaddr*>(&peer), &plen);
            markPhase(jl::IterPhase::Recv);
            now = std::chrono::steady_clock::now();
            if (n == SOCKET_ERROR) {
                int e = WSAGetLastError();
                if (e == WSAETIMEDOUT || e == WSAEWOULDBLOCK) {
                    // Nothing to read: sleep until a packet, a window message,
                    // an MRM1 pong or cursor shape, or the old receive-timeout
                    // tick. The swap chain latency wait is on the video thread.
                    jl::LoopWait waits;
                    waits.add(socketEvent, jl::LoopWait::Video);
                    waits.add(mouseMoveUdp ? mouseMoveUdp->readEvent() : nullptr, jl::LoopWait::Mrm1);
                    noteLoopBusy(now);
                    waits.wait(loopWaitMs);
                    gLoopResponsiveMs = steadyMsNow();  // woke: input is taken next pump
                    gMainLoopRecvMs = gLoopResponsiveMs;
                    now = std::chrono::steady_clock::now();
                    receiver.tick(msSince(now));
                    auto base = gotAny ? lastPacket : start;
                    const int timeoutMs = gotAny ? o.idleTimeoutMs : o.startupTimeoutMs;
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - base).count() >= timeoutMs) {
                        // Back to the launch screen with the reason.
                        gRelaunch = true;
                        gRelaunchNote = gotAny
                            ? std::wstring(L"The connection was lost: no video from the ") + hostNoun() + L" for a while."
                            : std::wstring(L"The ") + hostNoun() + L" did not answer. Check that the JerisLink host is running.";
                        logLine(gotAny ? "session.end reason=idle-timeout"
                                       : "session.end reason=startup-timeout");
                        break;
                    }
                    continue;
                }
                WSACloseEvent(socketEvent);
                closesocket(std::exchange(s, INVALID_SOCKET));
                throw std::runtime_error("recvfrom failed");
            }
            if (!onDatagram(n, peer, now)) continue;
            markPhase(jl::IterPhase::Packet);
            noteLoopBusy(std::chrono::steady_clock::now());
        }

        const auto loopEnd = std::chrono::steady_clock::now();
        gSessionModalTick = nullptr;  // the session is ending; stopAndWait pumps below
        logLine("session.modal_ticks=" + std::to_string(gSessionTicks));
        // Decode what is queued, finish() on the video thread, keep pumping
        // window messages meanwhile. After this the pipeline is ours again.
        videoWorker.stopAndWait([] { pumpMessages(); });
        if (videoWorker.failed()) throw std::runtime_error(videoWorker.error());
        takeVideoSamples(videoWorker);
        logLine("video.thread=stopped queue_max=" + std::to_string(videoWorker.maxDepth()) +
                " overflows=" + std::to_string(videoWorker.overflows()) +
                " overflow_drops=" + std::to_string(videoWorker.overflowDrops()));
        WSACloseEvent(socketEvent);
        closesocket(std::exchange(s, INVALID_SOCKET));
        pumpMessages();

        receiver.flushLoss();
        const auto& rst = receiver.stats();
        const jl::ReceiverLoss loss = jl::receiverLoss(rst.lossExpected, rst.lossRaw, rst.lossAfterNack);
        const uint64_t packets = rst.packets, complete = rst.complete, bad = rst.bad;
        // Average over the streaming part of the session (first packet to loop end).
        const double streamSec = gotAny
            ? std::chrono::duration<double>(loopEnd - firstPacket).count() : 0.0;
        const auto sessionFps = [streamSec](uint64_t frames) {
            return streamSec > 0.5 ? static_cast<double>(frames) / streamSec : 0.0;
        };
        // Audio: tell the host to stop now (it would also stop 10 s later),
        // join the player threads, then report.
        jl::audio::PlayerStats audioStats;
        if (audio) {
            mouseMoveUdp->sendAudioRequest(false, 0);
            audio->stop();
            audioStats = audio->stats();
            gAudio = nullptr;
            avSyncLink.playerStopped();
        }
        std::ostringstream summary;
        summary << "SUMMARY packets=" << packets
                << " complete_frames=" << complete
                << " decoded_frames=" << video->decodedFrames()
                << " presented_frames=" << video->presented()
                << " presented_fps_p5=" << jl::receiverPercentile(presentedFps.session(), 5)
                << " presented_fps_p50=" << jl::receiverPercentile(presentedFps.session(), 50)
                << " presented_fps_p95=" << jl::receiverPercentile(presentedFps.session(), 95)
                << " present_busy_drops=" << video->busyDrops()
                << " present_busy_retries=" << video->busyRetries()
                << " present_repaints=" << video->repaints()
                << " present_latency_timeouts=" << video->latencyTimeouts()
                << " present_hidden_drops=" << video->hiddenDrops()
                << " present_occluded=" << video->occludedPresents()
                << " present_hidden_periods=" << video->hiddenPeriods()
                << " max_frame_latency=" << video->maxFrameLatency()
                << " present_to_vblank_ms_p50=" << jl::receiverPercentile(displayLatencyMs, 50)
                << " present_to_vblank_ms_p95=" << jl::receiverPercentile(displayLatencyMs, 95)
                << " present_to_vblank_ms_max=" << jl::receiverPercentile(displayLatencyMs, 100)
                << " present_to_vblank_samples=" << displayLatencyMs.size()
                << " decoded_fps_avg=" << sessionFps(video->decodedFrames())
                << " presented_fps_avg=" << sessionFps(video->presented())
                << " present_avg_ms=" << video->avgPresentMs()
                << " present_max_ms=" << video->maxPresentMs()
                << " non_dxgi_drops=" << video->nonDxgiDrops()
                << " cpu_scale=" << o.cpuScale
                << " cpu_painted_frames=" << gCpuStats.painted.load()
                << " cpu_paint_ms_max=" << gCpuStats.paintUsAll.load() / 1000.0
                << " cpu_scale_ms_max=" << gCpuStats.scaleUsAll.load() / 1000.0
                << " stale_incomplete_dropped=" << rst.incompleteDropped
                << " strict_recovery_events=" << rst.strictRecoveryEvents
                << " late_frames_dropped=" << rst.lateFramesDropped
                << " recovery_wait_packet_drops=" << rst.recoveryWaitPacketDrops
                << " stream_restarts=" << rst.streamRestarts
                << " nack=" << (receiver.nackActive() ? "on" : "off")
                << " abr=" << (abrEnabled ? "on" : "off")
                << " abr_reports_tx=" << (mouseMoveUdp ? mouseMoveUdp->reportSent() : 0)
                << " abr_report_drops=" << (mouseMoveUdp ? mouseMoveUdp->reportDrops() : 0)
                << " abr_slope_skipped=" << arrivalSlope.skipped()
                << " nack_tx=" << rst.nackTx
                << " nack_send_drops=" << (mouseMoveUdp ? mouseMoveUdp->nackDrops() : 0)
                << " nack_packets_requested=" << rst.nackPacketsRequested
                << " nack_whole_frames=" << rst.nackWholeFrames
                << " lost_packets_raw=" << rst.lostPacketsRaw
                << " original_packets=" << rst.originalPackets
                << " loss_expected_packets=" << rst.lossExpected
                << " loss_whole_frames=" << rst.lossWholeFrames
                << " loss_raw_pct=" << loss.rawPct
                << " loss_after_nack_pct=" << loss.afterNackPct
                << " nack_paused_rtt=" << rst.nackPausedRtt
                << " retransmit_rx=" << rst.retransmitRx
                << " frames_repaired=" << rst.framesRepaired
                << " nack_deadline_miss=" << rst.nackDeadlineMiss
                << " nack_held_cap_miss=" << rst.heldCapMiss
                << " nack_keyframe_jumps=" << rst.keyframeJumps
                << " held_frames_max=" << rst.heldFramesMax
                << " duplicate_packets=" << rst.duplicatePackets
                << " late_packets_ignored=" << rst.latePacketsIgnored
                << " repair_ms_p50=" << jl::receiverPercentile(rst.repairMs, 50)
                << " repair_ms_p95=" << jl::receiverPercentile(rst.repairMs, 95)
                << " repair_ms_max=" << jl::receiverPercentile(rst.repairMs, 100)
                << " decode_ms_p50=" << jl::receiverPercentile(decodeMs, 50)
                << " decode_ms_p95=" << jl::receiverPercentile(decodeMs, 95)
                << " decode_ms_max=" << jl::receiverPercentile(decodeMs, 100)
                << " video_queue_wait_ms_p50=" << jl::receiverPercentile(queueWaitMs, 50)
                << " video_queue_wait_ms_p99=" << jl::receiverPercentile(queueWaitMs, 99)
                << " video_queue_wait_ms_max=" << jl::receiverPercentile(queueWaitMs, 100)
                << " video_queue_max=" << videoWorker.maxDepth()
                << " video_queue_overflows=" << videoWorker.overflows()
                << " video_queue_overflow_drops=" << videoWorker.overflowDrops()
                << " loop_busy_ms_max=" << loopStalls.ownMaxMs
                << " loop_stalls_16ms=" << loopStalls.stalls16
                << " loop_stalls_100ms=" << loopStalls.stalls100
                << " loop_slow_iter_events=" << slowIterLog.events()
                << " loop_slow_iter_logged=" << slowIterLog.logged()
                << " loop_slow_iter_suppressed=" << slowIterLog.suppressedTotal()
                << " loop_modal_events=" << gModal.events()
                << " loop_modal_ms_total=" << gModal.totalMs()
                << " loop_modal_ms_max=" << gModal.maxMs()
                << " input_queue_ms_p50=" << jl::receiverPercentile(gInputQueueSessionMs, 50)
                << " input_queue_ms_p99=" << jl::receiverPercentile(gInputQueueSessionMs, 99)
                << " input_queue_ms_max=" << jl::receiverPercentile(gInputQueueSessionMs, 100)
                << " input_queue_startup_events=" << gInputQueueStartupMs.size()
                << " input_queue_startup_ms_max=" << jl::receiverPercentile(gInputQueueStartupMs, 100)
                << " input_delivery_ms_max=" << gInputDeliverySessionMaxMs
                << " input_delivery_late_events=" << gInputDeliveryLateEvents
                << " input_slow_events=" << gInputSlowEvents
                << " rtt_ms=" << (mouseMoveUdp ? mouseMoveUdp->rttMs() : 0.0)
                << " rtt_max_ms=" << (mouseMoveUdp ? mouseMoveUdp->rttMaxMs() : 0.0)
                << " rtt_samples=" << (mouseMoveUdp ? mouseMoveUdp->pongRx() : 0)
                << " rtt_report_stale=" << rttReportsStale
                << " connect_rtt_ms=" << gConnectionInfo.rttMs
                << " stream_changes=" << video->streamChanges()
                << " backpressure=" << video->inputBackpressure()
                << " video_backend=" << video->activeBackend()
                << " gpu_fallbacks=" << video->fallbackCount()
                << " gpu_keyframe_wait_drops=" << video->keyframeWaitDrops()
                << " control_events=" << (control ? control->sentEvents() : 0)
                << " control_failures=" << (control ? control->failures() : 0)
                << " control_reconnects=" << (control ? control->reconnectStats().reconnects : 0)
                << " control_queued=" << (control ? control->reconnectStats().queued : 0)
                << " control_flushed=" << (control ? control->reconnectStats().flushed : 0)
                << " control_dropped=" << (control ? control->reconnectStats().dropped : 0)
                << " control_discarded=" << (control ? control->reconnectStats().discarded : 0)
                << " control_positioned=" << (control ? control->reconnectStats().positioned : 0)
                << " control_released=" << (control ? control->reconnectStats().released : 0)
                << " control_swallowed=" << (control ? control->reconnectStats().swallowed : 0)
                << " control_owed_on_drop=" << (control ? control->reconnectStats().owedOnDrop : 0)
                << " control_positions_skipped=" << (control ? control->reconnectStats().positionsSkipped : 0)
                << " control_cancelled_in_flight=" << (control ? control->reconnectStats().cancelledInFlight : 0)
                << " control_owed_before_input=" << (control ? control->reconnectStats().owedBeforeInput : 0)
                << " control_paused_drops=" << (control ? control->reconnectStats().pausedDrops : 0)
                << " control_liveness_pings=" << (control ? control->reconnectStats().livenessPings : 0)
                << " control_pongs=" << (control ? control->reconnectStats().pongs : 0)
                << " control_pointer_binds=" << (control ? control->reconnectStats().pointerBinds : 0)
                << " mouse_udp_tx=" << (mouseMoveUdp ? mouseMoveUdp->sent() : 0)
                << " mouse_udp_drops=" << (mouseMoveUdp ? mouseMoveUdp->dropped() : 0)
                << " mouse_udp_input_blocked=" << (mouseMoveUdp ? mouseMoveUdp->inputBlocked() : 0)
                << " keyframe_req_tx=" << (mouseMoveUdp ? mouseMoveUdp->keyframeRequestsSent() : 0)
                << " keyframe_req_suppressed=" << (mouseMoveUdp ? mouseMoveUdp->keyframeRequestsSuppressed() : 0)
                << " keyframe_req_drops=" << (mouseMoveUdp ? mouseMoveUdp->keyframeRequestDrops() : 0)
                << " cursor_state_rx=" << (mouseMoveUdp ? mouseMoveUdp->cursorRx() : 0)
                << " cursor_state_bad=" << (mouseMoveUdp ? mouseMoveUdp->cursorRxBad() : 0)
                << " cursor_state_stale=" << (mouseMoveUdp ? mouseMoveUdp->cursorRxStale() : 0)
                << " udp_tag_drops_video=" << videoTagDrops
                << " udp_tag_drops_mrm1=" << (mouseMoveUdp ? mouseMoveUdp->udpTagDrops() : 0)
                << " clipboard_tx=" << (clipboard ? clipboard->sent() : 0)
                << " clipboard_rx=" << (clipboard ? clipboard->received() : 0)
                << " clipboard_reconnects=" << (clipboard ? clipboard->reconnects() : 0)
                << " clipboard_oversize=" << (clipboard ? clipboard->skippedOversize() : 0)
                << " file_cap=" << (fileSession ? (fileSession->capability() == FileSession::Capability::Yes ? "yes" : fileSession->capability() == FileSession::Capability::No ? "no" : "unknown") : "off")
                << " file_sessions=" << (fileSession ? fileSession->sessions() : 0)
                << " file_tx_bytes=" << (fileSession ? fileSession->txBytes() : 0)
                << " file_rx_bytes=" << (filePullSession ? filePullSession->rxBytes() : 0)
                << " audio=" << (audio ? "on" : "off")
                << " audio_codec=" << jl::audio::codecName(audioStats.jb.codec)
                << " audio_bitrate_kbps=" << (audioStats.jb.framesPlayed + audioStats.jb.framesSilence > 0
                       ? double(audioStats.jb.payloadBytes) * 8.0 * 48.0
                             / double(audioStats.jb.framesPlayed + audioStats.jb.framesSilence) : 0.0)
                << " audio_packets_rx=" << audioStats.jb.packetsRx
                << " audio_fec_recovered=" << audioStats.jb.fecRecovered
                << " audio_plc_frames=" << audioStats.jb.plcFrames
                << " audio_decode_errors=" << audioStats.jb.decodeErrors
                << " audio_drift_inserted=" << audioStats.jb.driftInserted
                << " audio_drift_dropped=" << audioStats.jb.driftDropped
                << " audio_sync_ms=" << audioStats.jb.syncMs
                << " audio_sync_frames_added=" << audioStats.jb.syncFramesAdded
                << " audio_sync_frames_removed=" << audioStats.jb.syncFramesRemoved
                << " av_sync=" << o.avSync
                << " av_sync_windows_measured=" << avSync.measured()
                << " av_sync_changes=" << avSync.changes()
                << " av_sync_extra_ms=" << avSync.extraMs()
                << " av_sync_last_skew_ms=" << avSync.lastSkewMs()
                << " frames_capture_timed=" << rst.framesCaptureTimed
                << " audio_lost=" << audioStats.jb.lost
                << " audio_late=" << audioStats.jb.late
                << " audio_duplicates=" << audioStats.jb.duplicates
                << " audio_underruns=" << audioStats.jb.underruns
                << " audio_overflow_drops=" << audioStats.jb.overflowDrops
                << " audio_idle_drops=" << audioStats.jb.idleDrops
                << " audio_resets=" << audioStats.jb.resets
                << " audio_target_ms=" << audioStats.jb.targetMs
                << " audio_jitter_ms=" << audioStats.jb.jitterMs
                << " audio_played_ms=" << audioStats.jb.framesPlayed / 48
                << " audio_silence_ms=" << audioStats.jb.framesSilence / 48
                << " audio_rx_bad_peer=" << audioStats.rxBadPeer
                << " audio_rx_bad_tag=" << audioStats.rxBadTag
                << " audio_rx_malformed=" << audioStats.rxMalformed
                << " audio_device_opens=" << audioStats.deviceOpens
                << " audio_device_errors=" << audioStats.deviceErrors
                << " audio_device_reopens=" << audioStats.deviceReopens
                << " audio_device_notifications=" << audioStats.deviceNotifications
                << " audio_latency_ms=" << audioStats.outputLatencyMs()
                << " audio_requests_tx=" << (mouseMoveUdp ? mouseMoveUdp->audioRequestsSent() : 0)
                << " audio_request_drops=" << (mouseMoveUdp ? mouseMoveUdp->audioRequestDrops() : 0)
                << " audio_muted=" << (gAudioMuted ? "yes" : "no")
                << " audio_volume_pct=" << gAudioVolumePct
                << " bad=" << bad << " rejected=" << rejected;
        if (fsMode != jl::fsproto::Mode::Off)
            summary << " fsproto_requested=" << jl::fsproto::modeName(fsMode)
                    << " fsproto_end=" << jl::fsproto::modeName(fsLastActual)
                    << " fsproto_fits=" << gFsProto.fits() << " fsproto_reverts=" << gFsProto.reverts();
        logLine(summary.str());
        gControl = nullptr;
        gMouseMoveUdp = nullptr;

        // Stop the clipboard worker before Winsock shutdown and before the
        // control channel is released. Video/keyboard/mouse paths remain
        // independent from this second TCP session.
        gClipboard = nullptr;
        if (clipboard) clipboard->stop();
        gFileSession = nullptr;
        gFilePullSession = nullptr;
        if (fileSession) fileSession->stop();
        // Also clears Windows clipboard if it still holds a Mac copy.
        if (filePullSession) filePullSession->stop();

        // Release Media Foundation / D3D objects before MFShutdown/CoUninitialize.
        video.reset();
        clipboard.reset();
        fileSession.reset();
        filePullSession.reset();
        mouseMoveUdp.reset();
        if (control) {
            // Cancel a background reconnect still running and join its
            // thread before Winsock goes away.
            const auto rs = control->reconnectStats();
            const double joinMs = control->stop();
            std::ostringstream jl_;
            jl_ << "control.worker_stopped joined=" << (joinMs >= 0.0 ? "yes" : "none")
                << " join_ms=" << std::fixed << std::setprecision(1) << (joinMs >= 0.0 ? joinMs : 0.0)
                << " was_connecting=" << (rs.connecting ? "yes" : "no");
            logLine(jl_.str());
        }
        control.reset();

        if (wsaStarted) { WSACleanup(); wsaStarted = false; }
        if (mfStarted) { MFShutdown(); mfStarted = false; }
        CoUninitialize();
        return 0;
    } catch (const std::exception& e) {
        gControl = nullptr;
        gAudio = nullptr;  // the player itself was destroyed during unwinding
        logLine(std::string("FATAL ") + e.what());
        // No message box (a modal loop): back to the launch screen, which
        // shows the reason.
        gRelaunch = true;
        gRelaunchNote = L"JerisLink stopped: " + utf8ToWide(e.what());
        if (wsaStarted) WSACleanup();
        if (mfStarted) MFShutdown();
        CoUninitialize();
        return 1;
    }
}

static std::string wideArgToUtf8(const wchar_t* text) {
    if (!text) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) return {};
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr, nullptr);
    out.pop_back();
    return out;
}

#ifdef JERISLINK_UI_SNAPSHOT
// CI-only build (JerislinkUiSnapshot.exe, never packaged): opens the real
// settings and volume dialogs from this file's resources and saves each
// window as a BMP, so the look can be reviewed without a Mac host.
static void pumpFor(DWORD ms) {
    const ULONGLONG until = GetTickCount64() + ms;
    while (GetTickCount64() < until) {
        MSG m{};
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        Sleep(15);
    }
}

static bool writeBmp(const std::wstring& path, HDC src, int x, int y, int w, int h,
                     HWND printFrom) {
    HDC mem = CreateCompatibleDC(src);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = h;  // bottom-up
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 24;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(src, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { DeleteDC(mem); return false; }
    HGDIOBJ old = SelectObject(mem, bmp);
    bool ok = printFrom ? PrintWindow(printFrom, mem, 2 /* PW_RENDERFULLCONTENT */) != FALSE
                        : BitBlt(mem, 0, 0, w, h, src, x, y, SRCCOPY | CAPTUREBLT) != FALSE;
    GdiFlush();
    const DWORD stride = (static_cast<DWORD>(w) * 3 + 3) & ~3u;
    const DWORD imageSize = stride * static_cast<DWORD>(h);
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(bi.bmiHeader);
    fh.bfSize = fh.bfOffBits + imageSize;
    bi.bmiHeader.biSizeImage = imageSize;
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    out.write(reinterpret_cast<const char*>(&bi.bmiHeader), sizeof(bi.bmiHeader));
    out.write(static_cast<const char*>(bits), imageSize);
    ok = ok && out.good();
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    return ok;
}

// Saves <name>-screen.bmp (screen pixels: DWM title bar as shown) and
// <name>-print.bmp (PrintWindow, for desktops where the screen is blank).
static void snapshotWindow(HWND hwnd, const std::wstring& dir, const std::wstring& name) {
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd);
    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
    pumpFor(700);
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) {
        GetWindowRect(hwnd, &r);
    }
    RECT wr{};
    GetWindowRect(hwnd, &wr);
    HDC screen = GetDC(nullptr);
    const bool a = writeBmp(dir + L"\\" + name + L"-screen.bmp", screen, r.left, r.top,
                            r.right - r.left, r.bottom - r.top, nullptr);
    const bool b = writeBmp(dir + L"\\" + name + L"-print.bmp", screen, 0, 0,
                            wr.right - wr.left, wr.bottom - wr.top, hwnd);
    ReleaseDC(nullptr, screen);
    std::wcout << name << L" dpi=" << GetDpiForWindow(hwnd) << L" screen=" << a
               << L" print=" << b << L"\n";
}

// Screen pixels of a dialog with one of its drop-downs open. "-early" is
// taken right after the list opens, to catch a first frame that is not dark.
static void snapshotDropDown(HWND dlg, int comboId, const std::wstring& dir,
                             const std::wstring& name) {
    SetForegroundWindow(dlg);
    pumpFor(200);
    HWND combo = GetDlgItem(dlg, comboId);
    SetFocus(combo);
    SendMessageW(combo, CB_SHOWDROPDOWN, TRUE, 0);
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(dlg, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) {
        GetWindowRect(dlg, &r);
    }
    HDC screen = GetDC(nullptr);
    pumpFor(16);
    const bool early = writeBmp(dir + L"\\" + name + L"-early-screen.bmp", screen, r.left, r.top,
                                r.right - r.left, r.bottom - r.top, nullptr);
    pumpFor(700);
    const bool open = SendMessageW(combo, CB_GETDROPPEDSTATE, 0, 0) != 0;
    const bool late = writeBmp(dir + L"\\" + name + L"-screen.bmp", screen, r.left, r.top,
                               r.right - r.left, r.bottom - r.top, nullptr);
    ReleaseDC(nullptr, screen);
    SendMessageW(combo, CB_SHOWDROPDOWN, FALSE, 0);
    pumpFor(200);
    std::wcout << name << L" dropped=" << open << L" early=" << early << L" screen=" << late
               << L"\n";
}

// ---- No-freeze checks ------------------------------------------------------
// Every in-session action (hotkeys, overlay keys, overlay buttons) must
// return at once and must not enter a Win32 modal loop: a WH_MSGFILTER hook
// counts dialog-box and menu loops, and a watchdog thread ends the process
// with exit code 9 if one action takes more than 5 s.
static int gSnapshotModalLoops = 0;
static std::atomic<double> gSnapshotActionStart{0.0};
static std::atomic<bool> gSnapshotDone{false};

static LRESULT CALLBACK snapshotMsgFilter(int code, WPARAM wParam, LPARAM lParam) {
    if (code == MSGF_DIALOGBOX || code == MSGF_MENU) ++gSnapshotModalLoops;
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

static void snapshotWatchdog() {
    while (!gSnapshotDone.load()) {
        const double start = gSnapshotActionStart.load();
        if (start > 0.0 && steadyMsNow() - start > 5000.0) {
            std::wcout << L"no_freeze=FAIL watchdog\n" << std::flush;
            ExitProcess(9);
        }
        Sleep(100);
    }
}

// Opens the launch screen modeless (the app shows it modal before any
// session) so it can be captured and driven.
static HWND snapshotLaunchScreen(LaunchContext& ctx) {
    HWND dlg = CreateDialogParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_LAUNCH),
                                  nullptr, LaunchDlgProc, reinterpret_cast<LPARAM>(&ctx));
    if (dlg) ShowWindow(dlg, SW_SHOW);
    return dlg;
}

static std::string savedUiAccentValue() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kJerislinkSettingsKey, 0, KEY_READ, &key) !=
        ERROR_SUCCESS) {
        return {};
    }
    const std::string value = readRegString(key, L"UiAccent");
    RegCloseKey(key);
    return value;
}

static int runUiSnapshot(const std::wstring& dir, const std::wstring& accentName) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (accentName != L"blue" && accentName != L"green") {
        std::wcout << L"unknown accent " << accentName << L"\n";
        return 12;
    }
    const bool wantBlue = accentName == L"blue";
    jl::ui::setAccent(wantBlue ? jl::ui::Accent::Blue : jl::ui::Accent::Green);
    std::wcout << L"accent=" << accentName << L"\n";
    // Made-up addresses: a tailnet IP and the Tailcat bridge both present.
    gBindDetectionOverride = jl::BindDetection{std::string("100.64.0.25"), true};
    ensureCommonControls();
    ensureAudioVolumeLoaded();
    HINSTANCE inst = GetModuleHandleW(nullptr);

    HWND settings = CreateDialogParamW(inst, MAKEINTRESOURCEW(IDD_VIDEO_SETTINGS), nullptr,
                                       SettingsDlgProc, kSettingsDialogSave);
    if (!settings) return 2;
    ShowWindow(settings, SW_SHOW);
    snapshotWindow(settings, dir, L"settings-auto");
    // Manual bitrate: Auto off, slider enabled; keyboard focus on the slider.
    SendMessageW(settings, WM_COMMAND, MAKEWPARAM(IDC_BITRATE_AUTO, BN_CLICKED), 0);
    SendMessageW(settings, WM_CHANGEUISTATE, MAKEWPARAM(UIS_CLEAR, UISF_HIDEFOCUS), 0);
    SetFocus(GetDlgItem(settings, IDC_VIDEO_BITRATE));
    snapshotWindow(settings, dir, L"settings-manual");
    snapshotDropDown(settings, IDC_VIDEO_CODEC, dir, L"settings-codec-open");
    snapshotDropDown(settings, IDC_KEYBOARD_PRESET, dir, L"settings-keyboard-open");
    // Keyboard preset applies at once (no Save) and is saved; then back.
    const jl::keymap::Preset presetBefore = gKeys.preset();
    SendDlgItemMessageW(settings, IDC_KEYBOARD_PRESET, CB_SETCURSEL, 1, 0);
    SendMessageW(settings, WM_COMMAND, MAKEWPARAM(IDC_KEYBOARD_PRESET, CBN_SELCHANGE),
                 reinterpret_cast<LPARAM>(GetDlgItem(settings, IDC_KEYBOARD_PRESET)));
    snapshotWindow(settings, dir, L"settings-keyboard-windows");
    const bool keymapLive = gKeys.preset() == jl::keymap::Preset::Windows &&
                            loadKeyboardPreset() == jl::keymap::Preset::Windows;
    SendDlgItemMessageW(settings, IDC_KEYBOARD_PRESET, CB_SETCURSEL, 0, 0);
    SendMessageW(settings, WM_COMMAND, MAKEWPARAM(IDC_KEYBOARD_PRESET, CBN_SELCHANGE),
                 reinterpret_cast<LPARAM>(GetDlgItem(settings, IDC_KEYBOARD_PRESET)));
    const bool keymapBack = gKeys.preset() == jl::keymap::Preset::Mac &&
                            loadKeyboardPreset() == jl::keymap::Preset::Mac;
    std::wcout << L"keymap_live=" << (keymapLive && keymapBack ? L"ok" : L"FAIL")
               << L" before=" << jl::keymap::presetName(presetBefore) << L"\n";
    // No address fields in Settings: the Mac address is on the launch screen and
    // this PC's address is automatic (shown read-only in Connection info).
    const bool noAddressFields = GetDlgItem(settings, IDC_HOST_IP) == nullptr &&
                                 GetDlgItem(settings, IDC_UI_LABEL_HOST) == nullptr;
    // Settings Audio section and the volume window open together stay in step.
    SendMessageW(settings, WM_COMMAND, MAKEWPARAM(IDC_VOLUME_MUTE, BN_CLICKED), 0);

    HWND volume = CreateDialogParamW(inst, MAKEINTRESOURCEW(IDD_AUDIO_VOLUME), nullptr,
                                     VolumeDlgProc, 0);
    if (!volume) return 3;
    gVolumeDlg = volume;
    syncVolumeWindows();
    SetWindowPos(volume, nullptr, 40, 40, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    ShowWindow(volume, SW_SHOW);
    snapshotWindow(volume, dir, L"volume-muted");
    SendMessageW(settings, WM_COMMAND, MAKEWPARAM(IDC_VOLUME_MUTE, BN_CLICKED), 0);
    snapshotWindow(volume, dir, L"volume");
    const bool synced =
        SendDlgItemMessageW(volume, IDC_VOLUME_SLIDER, TBM_GETPOS, 0, 0) == gAudioVolumePct &&
        SendDlgItemMessageW(settings, IDC_VOLUME_SLIDER, TBM_GETPOS, 0, 0) == gAudioVolumePct &&
        jl::ui::ownerChecked(volume, IDC_VOLUME_MUTE) == gAudioMuted &&
        jl::ui::ownerChecked(settings, IDC_VOLUME_MUTE) == gAudioMuted;
    std::wcout << L"volume_sync=" << (synced ? L"ok" : L"MISMATCH") << L"\n";
    DestroyWindow(volume);
    // Save keeps the saved Mac address (CI sets HostIp first) and deletes an old
    // manual BindIp value.
    const std::string hostBefore = loadSavedSettings().hostIp;
    HKEY bindKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kJerislinkSettingsKey, 0, nullptr, 0, KEY_ALL_ACCESS,
                        nullptr, &bindKey, nullptr) == ERROR_SUCCESS) {
        writeRegString(bindKey, L"BindIp", "192.0.2.98");
        RegCloseKey(bindKey);
    }
    SendMessageW(settings, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
    pumpFor(100);
    bool staleBindGone = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kJerislinkSettingsKey, 0, KEY_READ, &bindKey) ==
        ERROR_SUCCESS) {
        staleBindGone = RegQueryValueExW(bindKey, L"BindIp", nullptr, nullptr, nullptr,
                                         nullptr) == ERROR_FILE_NOT_FOUND;
        RegCloseKey(bindKey);
    }
    const bool saveKeepsHost = !IsWindow(settings) && !hostBefore.empty() &&
                               loadSavedSettings().hostIp == hostBefore && staleBindGone;
    if (IsWindow(settings)) DestroyWindow(settings);
    pumpFor(100);

    // One dialog at a time, through the same calls as the viewer's menus.
    showVolumeWindow(nullptr, "snapshot");
    const bool volumeFirst = gVolumeDlg != nullptr;
    showVideoSettings(nullptr);  // closes the volume window
    pumpFor(100);
    const bool settingsClosedVolume = gSettingsDlg != nullptr && gVolumeDlg == nullptr;
    showVolumeWindow(nullptr, "snapshot");  // focuses settings instead
    const bool volumeRefused = gVolumeDlg == nullptr;
    const bool modeless = gSettingsDlg && !gSettingsModal;
    if (gSettingsDlg) SendMessageW(gSettingsDlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
    pumpFor(100);
    const bool closed = gSettingsDlg == nullptr;
    const bool oneDialog = volumeFirst && settingsClosedVolume && volumeRefused && modeless && closed;
    std::wcout << L"one_dialog=" << (oneDialog ? L"ok" : L"FAIL")
               << L" settings_no_address=" << noAddressFields
               << L" save_keeps_host=" << saveKeepsHost << L"\n";

    // Launch screen: host tab, code tab, inline error.
    LaunchContext launchCtx;
    HWND launch = snapshotLaunchScreen(launchCtx);
    if (!launch) return 11;
    snapshotWindow(launch, dir, L"launch-host");
    launchSetTab(launch, true);
    snapshotWindow(launch, dir, L"launch-code");
    const bool codeTabBlocks = !IsWindowEnabled(GetDlgItem(launch, IDOK)) &&
                               IsWindowVisible(GetDlgItem(launch, IDC_LAUNCH_CODE_NOTE));
    launchSetTab(launch, false);
    SetDlgItemTextW(launch, IDC_HOST_IP, L"");
    SendMessageW(launch, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
    const bool launchError = IsWindow(launch) &&
                             !windowText(GetDlgItem(launch, IDC_LAUNCH_ERROR)).empty();
    snapshotWindow(launch, dir, L"launch-error");
    // Theme picker: the other theme, then back; each click saves UiAccent.
    SendMessageW(launch, WM_COMMAND,
                 MAKEWPARAM(wantBlue ? IDC_THEME_GREEN : IDC_THEME_BLUE, BN_CLICKED), 0);
    const bool switched = accentIsBlue() == !wantBlue &&
                          savedUiAccentValue() == (wantBlue ? "green" : "blue");
    SendMessageW(launch, WM_COMMAND,
                 MAKEWPARAM(wantBlue ? IDC_THEME_BLUE : IDC_THEME_GREEN, BN_CLICKED), 0);
    const bool restored = accentIsBlue() == wantBlue &&
                          savedUiAccentValue() == (wantBlue ? "blue" : "green");
    const bool accentSaved = switched && restored;
    std::wcout << L"launch code_tab=" << codeTabBlocks << L" error_inline=" << launchError
               << L" accent_saved=" << (accentSaved ? L"ok" : L"FAIL") << L"\n";
    DestroyWindow(launch);
    gLaunch = nullptr;
    pumpFor(100);

    // Viewer window: no menu bar, nothing added to the system menu.
    HWND viewer = createViewerWindow(960, 540);
    ShowWindow(viewer, SW_SHOWNORMAL);
    UpdateWindow(viewer);
    bool sysMenuClean = true;
    if (HMENU sys = GetSystemMenu(viewer, FALSE)) {
        for (int i = 0; i < GetMenuItemCount(sys); ++i) {
            const UINT id = GetMenuItemID(sys, i);
            if (id >= kRemovedMenuIdFirst && id <= kRemovedMenuIdLast) sysMenuClean = false;
        }
    }
    const bool noMenu = GetMenu(viewer) == nullptr && sysMenuClean;
    std::wcout << L"viewer_menu=" << (noMenu ? L"none" : L"PRESENT") << L"\n";

    // Overlay with made-up session values, open for the keyboard, then hidden.
    gSessionHostLabel = "100.64.0.10";
    gConnectionInfo = ConnectionInfoState{};
    gConnectionInfo.configuredCodec = "h265";
    gConnectionInfo.configuredBitrateMbps = 40;
    gConnectionInfo.effectiveCodec = "h265";
    gConnectionInfo.effectiveBitrateMbps = 40;
    gConnectionInfo.remoteWidth = 2560;
    gConnectionInfo.remoteHeight = 1440;
    gConnectionInfo.fps = 60;
    gConnectionInfo.rttMs = 3.2;
    gConnectionInfo.controlConnected = true;
    gConnectionInfo.backend = "d3d11";
    gConnectionInfo.decoder = "hardware";
    gConnectionInfo.adapter = "Sample GPU";
    gConnectionInfo.hostIp = "100.64.0.10";
    gConnectionInfo.bindIp = "100.64.0.25";
    gConnectionInfo.bindReason = "auto-tailnet";
    overlayCreate(viewer);
    overlayShow(false, "snapshot", 0);
    snapshotWindow(viewer, dir, L"overlay-open-mouse");
    overlayShow(true, "snapshot", 0);
    snapshotWindow(viewer, dir, L"overlay-open");
    gOverlayFocus = ov::Item::ForceQuit;  // hint row shows its tooltip
    overlayRefresh();
    snapshotWindow(viewer, dir, L"overlay-force-quit-focus");
    gOverlayFocus = ov::Item::Mute;
    overlayRefresh();
    const bool overlayShown = overlayVisible();
    // Placement and translucency: top centre, below the remote menu bar, a layered
    // window at ov::kSessionUiAlpha.
    bool overlayPlaced = false;
    BYTE overlayAlpha = 0;
    DWORD alphaFlags = 0;
    const bool layered =
        gOverlay && (GetWindowLongPtrW(gOverlay, GWL_EXSTYLE) & WS_EX_LAYERED) != 0 &&
        GetLayeredWindowAttributes(gOverlay, nullptr, &overlayAlpha, &alphaFlags) &&
        (alphaFlags & LWA_ALPHA) != 0 && overlayAlpha == ov::kSessionUiAlpha;
    if (gOverlay) {
        RECT c{}, o{};
        GetClientRect(viewer, &c);
        MapWindowPoints(viewer, nullptr, reinterpret_cast<POINT*>(&c), 2);
        GetWindowRect(gOverlay, &o);
        const LONG gapL = o.left - c.left, gapR = c.right - o.right;
        const LONG topGap = o.top - c.top;
        // Just below the remote menu bar for this stream and client size.
        const int wantTop = ov::overlayTopOffset(c.right - c.left, c.bottom - c.top, gRemoteWidth,
                                                 gRemoteHeight,
                                                 ov::scale(ov::kMenuBarGap, overlayDpi()));
        overlayPlaced = gapL >= 0 && gapR >= 0 && std::abs(gapL - gapR) <= 1 &&
                        topGap == wantTop && topGap > ov::scale(ov::kMenuBarGap, overlayDpi());
        std::wcout << L"overlay_place=" << (overlayPlaced ? L"top-centre" : L"FAIL")
                   << L" gap_l=" << gapL << L" gap_r=" << gapR << L" top=" << topGap
                   << L" layered=" << layered
                   << L" alpha=" << static_cast<int>(overlayAlpha) << L"\n";
    }
    overlayHide("snapshot");
    snapshotWindow(viewer, dir, L"overlay-hidden");

    // F2 file transfer UI with made-up numbers (3 files, 1.2 of 4.0 GB, 85 MB/s).
    gFileUiSample = true;
    fileChipShow(ChipMode::Running, 0);
    snapshotWindow(viewer, dir, L"file-chip");
    fileConfirmShow("snapshot");
    const bool confirmShown = fileConfirmVisible();
    snapshotWindow(viewer, dir, L"file-confirm");
    fileConfirmKey(VK_TAB, 0);
    snapshotWindow(viewer, dir, L"file-confirm-tab");
    fileConfirmKey(VK_ESCAPE, 0);
    const bool confirmKept = !fileConfirmVisible() && IsWindow(viewer) && !gWindowClosed;
    gOverlaySwallowUp.reset();
    std::wcout << L"file_ui chip=" << (gFileChip != nullptr) << L" confirm_shown=" << confirmShown
               << L" esc_keeps=" << confirmKept << L"\n";
    // F4/F5a Files panel: both cards, the sample upload with Cancel, Open folder.
    gSendToSetup = fp::SendToSetup::Installed;
    overlayActivate(ov::Item::Files, "snapshot");
    const bool panelShown = filePanelVisible();
    snapshotWindow(viewer, dir, L"file-panel");
    filePanelKey(VK_TAB, 0);
    snapshotWindow(viewer, dir, L"file-panel-tab");
    filePanelKey(VK_ESCAPE, 0);
    const bool panelClosed = !filePanelVisible() && IsWindow(viewer) && !gWindowClosed;
    gOverlaySwallowUp.reset();
    std::wcout << L"file_panel shown=" << panelShown << L" esc_closes=" << panelClosed << L"\n";
    // Card (2) without the Send to shortcut, and in the Store build.
    for (const auto& [setup, shot] : {std::pair{fp::SendToSetup::NotInstalled, L"file-panel-sendto-missing"},
                                      std::pair{fp::SendToSetup::StoreMenu, L"file-panel-sendto-store-menu"},
                                      std::pair{fp::SendToSetup::StorePackage, L"file-panel-sendto-store"}}) {
        gSendToSetup = setup;
        overlayActivate(ov::Item::Files, "snapshot");
        snapshotWindow(viewer, dir, shot);
        filePanelKey(VK_ESCAPE, 0);
        gOverlaySwallowUp.reset();
    }
    // H5: the panel with a Windows host's words (Explorer, Ctrl+V, Windows PC).
    gHostWindows = true;
    gSendToSetup = fp::SendToSetup::Installed;
    overlayActivate(ov::Item::Files, "snapshot");
    snapshotWindow(viewer, dir, L"file-panel-windows-host");
    filePanelKey(VK_ESCAPE, 0);
    gOverlaySwallowUp.reset();
    gHostWindows = false;
    // Every card text fits its box in the real fonts (no clipped line).
    bool panelTextFits = gFilePanel != nullptr && gOverlayTheme.text != nullptr;
    if (panelTextFits) {
        HDC pdc = GetDC(gFilePanel);
        const fp::Layout pl = fp::layoutFor(fileUiDpi());
        const auto fits = [&](const std::string& text, const ov::Rect& r, HFONT font, bool wrap, const char* what) {
            HGDIOBJ old = SelectObject(pdc, font);
            RECT rr{0, 0, r.width(), 0};
            const std::wstring w = utf8ToWide(text);
            DrawTextW(pdc, w.c_str(), -1, &rr,
                      DT_CALCRECT | DT_NOPREFIX | DT_LEFT | (wrap ? DT_WORDBREAK : DT_SINGLELINE));
            SelectObject(pdc, old);
            const bool ok = rr.right <= r.width() && rr.bottom <= r.height();
            std::wcout << L"panel_text " << what << L" w=" << rr.right << L"/" << r.width() << L" h=" << rr.bottom
                       << L"/" << r.height() << L" ok=" << ok << L"\n";
            if (!ok) panelTextFits = false;
        };
        const auto cardFits = [&](const fp::Card& k, const char* heading, const std::vector<fp::CardRow>& rows,
                                  const char* what) {
            fits(heading, k.heading, gOverlayTheme.label, false, what);
            for (size_t i = 0; i < rows.size() && i < 2; ++i) {
                fits(rows[i].label, k.label[i], gOverlayTheme.label, false, what);
                fits(rows[i].text, k.text[i], gOverlayTheme.smallText, true, what);
            }
        };
        cardFits(pl.copyPaste, fp::guideHeading(), fp::copyPasteRows(), "card1");
        cardFits(pl.sendTo, fp::sendToHeading(), fp::sendToRows(fp::SendToSetup::Installed), "card2_installed");
        cardFits(pl.sendTo, fp::sendToHeading(), fp::sendToRows(fp::SendToSetup::Installed, true), "card2_mac_push");
        cardFits(pl.sendTo, fp::sendToHeading(), fp::sendToRows(fp::SendToSetup::NotInstalled), "card2_missing");
        cardFits(pl.sendTo, fp::sendToHeading(), fp::sendToRows(fp::SendToSetup::StorePackage), "card2_store");
        cardFits(pl.sendTo, fp::sendToHeading(), fp::sendToRows(fp::SendToSetup::StoreMenu, true), "card2_store_menu");
        for (fp::Host h : {fp::Host::Full, fp::Host::PasteOnly, fp::Host::None, fp::Host::Unknown}) {
            fits(fp::tipLine(h), pl.tip, gOverlayTheme.smallText, true, "tip");
        }
        // H5: the same cards and tips with a Windows host's words.
        cardFits(pl.copyPaste, fp::guideHeading(), fp::copyPasteRows(true), "win_card1");
        cardFits(pl.sendTo, fp::sendToHeading(), fp::sendToRows(fp::SendToSetup::Installed, true, true),
                 "win_card2_host_push");
        cardFits(pl.sendTo, fp::sendToHeading(), fp::sendToRows(fp::SendToSetup::StoreMenu, true, true),
                 "win_card2_store_menu");
        cardFits(pl.sendTo, fp::sendToHeading(), fp::sendToRows(fp::SendToSetup::StorePackage, false, true),
                 "win_card2_store");
        for (fp::Host h : {fp::Host::Full, fp::Host::PasteOnly, fp::Host::None, fp::Host::Unknown}) {
            fits(fp::tipLine(h, true), pl.tip, gOverlayTheme.smallText, true, "win_tip");
        }
        // H5: the Windows host's chip texts fit the chip on one line (the
        // chip draws one line and would end them with "...").
        const ChipMode savedChipMode = gChipMode;
        const auto chipFits = [&](ChipMode m, const std::string& text, const char* what) {
            gChipMode = m;
            const ChipLayout cl = chipLayout(fileUiDpi());
            gChipMode = savedChipMode;
            fits(text, ov::Rect{cl.text.left, cl.text.top, cl.text.right, cl.text.bottom}, gOverlayTheme.label,
                 false, what);
        };
        chipFits(ChipMode::Pasted, fu::pastedText(120, true), "win_chip_pasted");
        chipFits(ChipMode::Ready, fu::pasteReadyText(true), "win_chip_ready");
        chipFits(ChipMode::Failed, fu::pasteFailedText(true), "win_chip_failed");
        chipFits(ChipMode::Receiving, fu::chipTextReceive(120, 1200000000ull, 4000000000ull, true),
                 "win_chip_receiving");
        chipFits(ChipMode::Notice, fu::pasteBusy(true), "win_notice_busy");
        chipFits(ChipMode::Notice, fp::dropDone(120, true), "win_notice_drop_done");
        chipFits(ChipMode::Notice, fp::dropFailed(true), "win_notice_drop_failed");
        for (fp::Host h : {fp::Host::PasteOnly, fp::Host::None, fp::Host::Unknown}) {
            chipFits(ChipMode::Notice, fp::dropRefused(h, false, true), "win_notice_drop_refused");
        }
        chipFits(ChipMode::Notice, fu::receiveFailedText(true), "win_notice_push_failed");
        chipFits(ChipMode::Notice, fu::pullFailedText(true), "win_notice_pull_failed");
        // The busy notice is shared with a Mac host (Cmd+V).
        chipFits(ChipMode::Notice, fu::pasteBusy(false), "notice_busy");
        ReleaseDC(gFilePanel, pdc);
    }
    std::wcout << L"file_panel text_fits=" << panelTextFits << L"\n";
    fileChipHide();
    gFileUiSample = false;

    // F5a: the viewer's Send to pipe, end to end through the real handler.
    // There is no Mac session here, so the answer must be "not connected".
    bool sendToPipeOk = false;
    {
        const std::wstring pipe = jl::sendto::currentPipeName();
        jl::sendto::Server second;
        const bool secondRefused = !second.start(pipe, [](std::vector<std::wstring>&&) {
            return jl::sendto::Reply::Started;
        });
        std::atomic<int> answer{-1};
        std::thread client([&] {
            answer = static_cast<int>(jl::sendto::sendItems(pipe, {L"C:\\Windows\\win.ini"}, 8000));
        });
        const double until = steadyMsNow() + 9000.0;
        while (answer.load() < 0 && steadyMsNow() < until) pumpFor(20);
        client.join();
        const auto empty = jl::sendto::sendItems(pipe, {}, 2000);
        sendToPipeOk = gSendToServer.running() && secondRefused &&
                       answer.load() == static_cast<int>(jl::sendto::Reply::NotConnected) &&
                       empty == jl::sendto::Reply::NothingSelected;
        std::wcout << L"send_to pipe_listening=" << gSendToServer.running() << L" second_refused=" << secondRefused
                   << L" answer=" << answer.load() << L" empty=" << static_cast<int>(empty) << L" ok=" << sendToPipeOk
                   << L"\n";
    }

    // Every in-session action, timed, with modal loops counted.
    std::thread watchdog(snapshotWatchdog);
    HHOOK filter = SetWindowsHookExW(WH_MSGFILTER, snapshotMsgFilter, nullptr,
                                     GetCurrentThreadId());
    double worstMs = 0.0;
    bool actionsOk = filter != nullptr;
    const auto timed = [&](const char* name, const std::function<void()>& action,
                           bool expect) {
        const double start = steadyMsNow();
        gSnapshotActionStart = start;
        action();
        const double ms = steadyMsNow() - start;
        gSnapshotActionStart = 0.0;
        pumpFor(60);
        worstMs = std::max(worstMs, ms);
        const bool ok = expect && ms < 1000.0;
        if (!ok) actionsOk = false;
        std::wcout << L"action " << name << L" ms=" << ms << L" ok=" << ok << L"\n";
    };
    const bool mutedBefore = gAudioMuted;
    // Info, Settings and Volume opened from the overlay share its opacity
    // token; checked on the real windows.
    int sessionLayered = 0;
    const auto sessionAlpha = [&sessionLayered](HWND w, const wchar_t* name) {
        BYTE a = 0;
        DWORD flags = 0;
        const bool ok = w && (GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_LAYERED) != 0 &&
                        GetLayeredWindowAttributes(w, nullptr, &a, &flags) &&
                        (flags & LWA_ALPHA) != 0 && a == ov::kSessionUiAlpha;
        if (ok) ++sessionLayered;
        std::wcout << L"session_alpha " << name << L" layered=" << ok
                   << L" alpha=" << static_cast<int>(a) << L"\n";
    };
    timed("hotkey-O-open", [] { viewerHotkey('O', "snapshot"); }, true);
    timed("hotkey-O-check", [] {}, overlayVisible() && gOverlayKeyboard);
    timed("overlay-key-tab", [] { overlayKey(VK_TAB, false); }, true);
    timed("overlay-key-right", [] { overlayKey(VK_RIGHT, false); }, true);
    timed("overlay-key-esc", [] { overlayKey(VK_ESCAPE, false); }, true);
    timed("overlay-hidden-check", [] {}, !overlayVisible());
    timed("hotkey-M", [] { viewerHotkey('M', "snapshot"); }, true);
    timed("hotkey-M-check", [] {}, gAudioMuted != mutedBefore);
    timed("hotkey-M-again", [] { viewerHotkey('M', "snapshot"); }, true);
    timed("hotkey-M-again-check", [] {}, gAudioMuted == mutedBefore);
    timed("hotkey-V", [] { viewerHotkey('V', "snapshot"); }, true);
    timed("hotkey-V-check", [] {}, gVolumeDlg != nullptr);
    if (gVolumeDlg) SendMessageW(gVolumeDlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
    pumpFor(60);
    timed("overlay-mute", [] { overlayActivate(ov::Item::Mute, "snapshot"); }, true);
    timed("overlay-mute-check", [] {}, gAudioMuted != mutedBefore);
    timed("overlay-mute-again", [] { overlayActivate(ov::Item::Mute, "snapshot"); }, true);
    timed("overlay-mute-again-check", [] {}, gAudioMuted == mutedBefore);
    timed("overlay-info", [] { overlayActivate(ov::Item::Info, "snapshot"); }, true);
    timed("overlay-info-check", [] {}, gInfoDlg != nullptr);
    bool infoAddress = false;
    if (gInfoDlg) {
        sessionAlpha(gInfoDlg, L"info");
        snapshotWindow(gInfoDlg, dir, L"connection-info");
        const std::wstring shown = windowText(GetDlgItem(gInfoDlg, IDC_INFO_ADDRESS));
        infoAddress = shown == L"Mac: 100.64.0.10\r\nThis PC: 100.64.0.25 (automatic, Tailscale)";
        std::wcout << L"info_address=" << (infoAddress ? L"ok" : L"FAIL") << L"\n";
        SendMessageW(gInfoDlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
    }
    pumpFor(60);
    timed("overlay-settings", [] { overlayActivate(ov::Item::Settings, "snapshot"); }, true);
    timed("overlay-settings-check", [] {}, gSettingsDlg != nullptr && !gSettingsModal);
    if (gSettingsDlg) {
        sessionAlpha(gSettingsDlg, L"settings");
        snapshotWindow(gSettingsDlg, dir, L"settings-session");
        SendMessageW(gSettingsDlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
    }
    pumpFor(60);
    timed("overlay-volume", [] { overlayActivate(ov::Item::Volume, "snapshot"); }, true);
    timed("overlay-volume-check", [] {}, gVolumeDlg != nullptr);
    if (gVolumeDlg) {
        sessionAlpha(gVolumeDlg, L"volume");
        snapshotWindow(gVolumeDlg, dir, L"volume-session");
        SendMessageW(gVolumeDlg, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
    }
    pumpFor(60);
    overlayShow(false, "snapshot", 0);
    timed("overlay-force-quit", [] { overlayActivate(ov::Item::ForceQuit, "snapshot"); }, true);
    timed("overlay-force-quit-check", [] {}, !overlayVisible() && gOverlayTip != nullptr);
    overlayShow(false, "snapshot", 0);
    timed("overlay-disconnect", [] { overlayActivate(ov::Item::Disconnect, "snapshot"); }, true);
    timed("overlay-disconnect-check", [] {},
          gRelaunch && gWindowClosed && !IsWindowVisible(viewer) && !overlayVisible());
    gRelaunch = false;
    gRelaunchNote.clear();
    gRelaunchAuth.clear();
    gWindowClosed = false;
    if (filter) UnhookWindowsHookEx(filter);
    const bool noModal = gSnapshotModalLoops == 0;
    const bool sessionDialogsLayered = sessionLayered == 3;
    std::wcout << L"no_freeze=" << (actionsOk && noModal ? L"ok" : L"FAIL")
               << L" modal_loops=" << gSnapshotModalLoops << L" worst_ms=" << worstMs << L"\n";

    // While Windows holds a modal loop (here a popup menu, like a caption
    // drag or the system menu) the session timer still runs the tick.
    ShowWindow(viewer, SW_SHOWNORMAL);
    SetForegroundWindow(viewer);
    pumpFor(100);
    int tickCalls = 0;
    gSessionModalTick = [&tickCalls] { ++tickCalls; };
    gMainLoopRecvMs = 0.0;
    SetTimer(viewer, kSessionTickTimer, kSessionTickMs, nullptr);
    SetTimer(nullptr, 0, 800, [](HWND, UINT, UINT_PTR id, DWORD) {
        KillTimer(nullptr, id);
        EndMenu();
    });
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"Modal loop");
    const double menuStart = steadyMsNow();
    gSnapshotActionStart = menuStart;
    TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, 120, 120, 0, viewer, nullptr);
    gSnapshotActionStart = 0.0;
    const double heldMs = steadyMsNow() - menuStart;
    KillTimer(viewer, kSessionTickTimer);
    gSessionModalTick = nullptr;
    DestroyMenu(menu);
    const bool tickOk = heldMs >= 500.0 && tickCalls >= 10;
    std::wcout << L"modal_tick=" << (tickOk ? L"ok" : L"FAIL") << L" held_ms=" << heldMs
               << L" ticks=" << tickCalls << L"\n";
    gSnapshotDone = true;
    watchdog.join();
    overlayDestroy();
    DestroyWindow(viewer);
    pumpFor(100);

    if (!synced) return 4;
    if (!oneDialog) return 5;
    if (!noAddressFields || !saveKeepsHost || !infoAddress) return 6;
    if (!noMenu) return 7;
    if (!actionsOk || !noModal || !overlayShown || !overlayPlaced || !layered ||
        !sessionDialogsLayered)
        return 8;
    if (!tickOk) return 10;
    if (!codeTabBlocks || !launchError) return 11;
    if (!accentSaved) return 12;
    if (!keymapLive || !keymapBack) return 13;
    if (!panelTextFits) return 14;
    if (!sendToPipeOk) return 15;
    return 0;
}
#endif

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* wideArgv = CommandLineToArgvW(GetCommandLineW(), &argc);
    // F5a: Explorer's Send to > JerisLink. No window, no log, no settings:
    // hand the paths (kept wide) to the running viewer and exit.
    if (wideArgv && argc >= 2) {
        const auto sendTo = jl::sendto::parseArgs(std::vector<std::wstring>(wideArgv, wideArgv + argc));
        if (sendTo.sendTo) {
            LocalFree(wideArgv);
            return jl::sendto::runSendTo(sendTo);
        }
    }
#ifdef JERISLINK_UI_SNAPSHOT
    if (wideArgv && argc >= 2) {
        const std::wstring dir = wideArgv[1];
        const std::wstring accentName = argc >= 3 ? std::wstring(wideArgv[2]) : L"green";
        LocalFree(wideArgv);
        return runUiSnapshot(dir, accentName);
    }
#endif
    if (!wideArgv || argc <= 0) {
        if (wideArgv) LocalFree(wideArgv);
        return 2;
    }

    std::vector<std::string> utf8Args;
    utf8Args.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        utf8Args.push_back(wideArgToUtf8(wideArgv[i]));
    }

    std::vector<char*> argv;
    argv.reserve(utf8Args.size());
    for (auto& arg : utf8Args) {
        argv.push_back(arg.empty() ? const_cast<char*>("") : arg.data());
    }

    LocalFree(wideArgv);
    const int rc = appMain(argc, argv.data());
    if (gRelaunch) {
        // Back to the launch screen in a fresh process: the session's
        // threads, sockets and decoder are all gone with this one.
        std::vector<std::string> rest(utf8Args.begin() + 1, utf8Args.end());
        std::wstring cmd;
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        cmd = L"\"" + std::wstring(exe) + L"\"";
        for (const auto& a : jl::argsForRelaunch(rest)) {
            std::wstring w = utf8ToWide(a);
            std::wstring quoted = L" \"";
            for (wchar_t c : w) {
                if (c == L'"') quoted += L'\\';
                quoted += c;
            }
            cmd += quoted + L"\"";
        }
        SetEnvironmentVariableW(L"JERISLINK_LAUNCH_NOTE",
                                gRelaunchNote.empty() ? nullptr : gRelaunchNote.c_str());
        SetEnvironmentVariableW(L"JERISLINK_LAUNCH_AUTH",
                                gRelaunchAuth.empty() ? nullptr : gRelaunchAuth.c_str());
        const std::string distrusted = jl::auth::encodeDistrusted();
        SetEnvironmentVariableA("JERISLINK_DISTRUSTED_HOSTS", distrusted.empty() ? nullptr : distrusted.c_str());
        const std::string pwHosts = jl::auth::encodePasswordHosts();
        SetEnvironmentVariableA("JERISLINK_PASSWORD_HOSTS", pwHosts.empty() ? nullptr : pwHosts.c_str());
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                       nullptr, &si, &pi);
        logLine(std::string("launch.relaunch started=") + (ok ? "yes" : "no") +
                " error=" + std::to_string(ok ? 0 : GetLastError()));
        if (ok) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    gLog.stop();  // write out every queued line before the process exits
    return rc;
}
