// JerisLink Windows host, H5 (design doc 2026-11-27, phases H1 to H5).
//
// H1: captures the screen, encodes H.264 with the Media Foundation software
// encoder and sends it as MR02 to one viewer, so the existing viewer shows
// the picture.
// H2: the viewer's keyboard and mouse (MRC1 0x10, 0x20-0x25, MRM1 0x24) go
// in with SendInput, the Force Quit button (MRC1 0x60) opens Task Manager,
// the cursor shape goes back as MRM1 0x31, and MRC1 0x06 HOST_INFO tells a
// new viewer it talks to Windows.
// H3: the connection password, as the macOS host v0.4.0 (PR-C) does it
// (host_auth.hpp, host_auth_conn.hpp): every TCP connection authenticates
// (0x05 CHALLENGE, 0x03 RESPONSE, 0x04 RESULT), the newest manual control
// login takes over and every older connection is void at once, failures
// lock the address and the 20th blacklists it, and every UDP datagram both
// ways carries an 8-byte tag under the session key. The settings live in
// HKLM\SOFTWARE\Jeris\JerisLinkHost (host_config_win.hpp; the key under
// DPAPI); the connection settings window (settings_window.cpp) sets them.
// There is no mode without a password (D9): with none set the host does not
// listen.
// H4: what this PC plays goes to the viewer as MRA1 v2 (Opus 48 kHz stereo,
// 10 ms, as the macOS host sends it; audio_core.hpp), captured with WASAPI
// loopback on the default output device, which it follows
// (audio_wasapi.hpp): only while the session's viewer asks (MRM1 0x45), to
// the port it names, with silence while nothing plays or there is no
// output device. VIDEO_CONFIG's ACK says so (flag 0x80); --no-audio turns
// it all off.
// H5: the clipboard both ways. Text goes on the clipboard connection (MRC1
// 0x30 first, 0x31 UTF-8 text) as the macOS host does it; files go on the
// file connection (0x50 first, jl::file messages): a paste from the viewer
// stages and lands on this clipboard as CF_HDROP, a copy in Explorer is
// announced and the viewer pulls it, a send from the viewer lands in
// Downloads\JerisLink, and Explorer's Send to > JerisLink (this exe with
// --send-to, over a named pipe) pushes files to the viewer. Every file
// action runs through one user context and never follows a link
// (host_files_win.hpp, host_fs_win.hpp, host_user_context.hpp).
// H6: network quality, as the macOS host does it, on the same wire
// (host_netq.hpp). VIDEO_CONFIG's ACK sets flags 0x20 and 0x40; the
// viewer's MRM1 0x41 NACKs are answered from a 250 ms cache of sent
// packets (resent byte for byte with MR02 flag 0x04, within 20% of the
// bitrate per 100 ms; a NACK the cache or budget cannot serve becomes a
// keyframe), and its MRM1 0x42 receiver reports drive the shared ABR
// controller (../windows-client/abr.hpp): the encoder rate changes live,
// with no IDR, and the retransmit budget and pace rate follow it. The
// encoder gets the bitrate less 170 kbit/s for audio (the Mac's Opus
// reservation). --nack off and --abr off turn each off; --test-drop-pct and
// --test-link-mbps (test only, off by default) lose video packets on
// purpose so both can be seen working.
// GDI pipeline (2026-11-29): with GDI capture the grabs run on their own
// thread and the encode thread takes the newest one (CaptureThread);
// --gdi-captureblt off leaves CAPTUREBLT out of the BitBlt; --video-bench N
// times capture, conversion, encode and pacing on this PC with nothing sent.
// DDA output (2026-11-29, later): --capture-output with --capture dda names
// the output to duplicate (a virtual display, say); DDA runs on the same
// capture thread and hand-off as GDI; after capture fails to open or is lost
// it opens again after 100 ms, doubling to 1 s while it keeps failing.
//
//   JerisLinkHost.exe [--bind <tailnet ip>] [--fps 30] [--bitrate 25]
//                     [--max-size 1920x1080] [--capture auto|dda|gdi]
//                     [--capture-output N|\\.\DISPLAYn] [--gdi-captureblt on|off]
//                     [--log file] [--seconds N] [--snapshot file.bmp]
//                     [--no-audio] [--nack on|off] [--abr on|off]
//                     [--test-drop-pct P] [--test-link-mbps M]
//   JerisLinkHost.exe --connection-settings
//   JerisLinkHost.exe --probe [--capture ...] [--capture-output ...]
//                     [--snapshot file.bmp]
//   JerisLinkHost.exe --video-bench N [--capture ...] [--capture-output ...]
//                     [--gdi-captureblt on|off]
//                     [--fps 30] [--bitrate 25] [--max-size 1920x1080]
//   JerisLinkHost.exe --audio-probe N [--audio-probe-keepalive-fault FROM-TO]
//                     [--log file]
//   JerisLinkHost.exe --send-to <files>     (Explorer's Send to; not elevated)
//   JerisLinkHost.exe --install-send-to     (puts it in the Send to menu)
//   JerisLinkHost.exe --autostart on|off|status  (H8: the service starts with
//                     Windows or not; on and off need administrator rights)
//
// Runs elevated (the key is readable by SYSTEM and Administrators only).
// Ports as the macOS host: control TCP 38400, MRM1 UDP 38412 on the bind
// address (--bind, else the registry's BindIP, else this PC's lowest
// tailnet IPv4; never another interface); video to the session viewer's
// 38402 from the bind address.
// Exit codes: 64 bad arguments, 77 not elevated, 78 no password (or the
// settings do not read, or the registry's listen settings are wrong). With
// no tailnet address up yet the host waits for one.

#include "capture.hpp"
#include "capture_rotation.hpp"
#include "color_convert.hpp"
#include "encoder_mf.hpp"
#include "frame_slot.hpp"
#include "host_netq.hpp"
#include "host_protocol.hpp"
#include "input_win.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include "control_read.hpp"  // after the Winsock headers it uses
#ifndef TCP_MAXRT
#define TCP_MAXRT 5  // ws2ipdef.h, Windows Vista and later
#endif
#include "host_auth_conn.hpp"
#include "host_config_win.hpp"
#include "settings_window.hpp"
#include "audio_wasapi.hpp"  // H4; its windows.h after the Winsock headers
// H5: clipboard text and files, Send to (host_files_win.hpp says how).
#include "host_files_win.hpp"
#include "desktop_gate_win.hpp"    // H7a, review of #102 (item 4)
#include "keep_display.hpp"        // H7b: ES_DISPLAY_REQUIRED while a viewer streams
#include "host_service_win.hpp"  // H7a
#include "service_autostart_win.hpp"  // H8
#include "../windows-client/send_to_win.hpp"
#include <shellapi.h>  // CommandLineToArgvW
// H4: --audio-probe plays what it sends through the viewer's own parser
// and jitter buffer.
#include "../windows-client/audio_jitter.hpp"
#include <avrt.h>
#include <mfapi.h>
#include <objbase.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002  // Windows 10 1803 and later
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifndef JERISLINK_VERSION_STRING
#define JERISLINK_VERSION_STRING "dev"
#endif

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint16_t kControlPort = 38400;
constexpr uint16_t kVideoPort = 38402;
constexpr uint16_t kMrm1Port = 38412;
// TCP limits on control connections (serveControl): keep-alive's first
// probe after this much silence, then one a second, and Windows gives up
// after 10 unanswered probes (about 13 s in all); data the viewer has not
// acknowledged for kMaxRetransmitS seconds closes the connection too.
constexpr ULONG kKeepAliveIdleMs = 3'000;
constexpr ULONG kKeepAliveIntervalMs = 1'000;
constexpr DWORD kMaxRetransmitS = 13;
// How often an up Windows did not take is tried again (InputClaims::retry),
// and how often the input owner's liveness is checked (InputClaims::expire).
constexpr int kUpRetryMs = 250;
constexpr int kKeyframeMinGapMs = 200;    // forced IDRs closer than this are merged
constexpr int kStaticRefreshMs = 1000;    // a static screen is re-sent this often
constexpr int kCursorPollMs = 16;           // cursor shape check
constexpr int kCursorResendMs = 1000;       // unchanged shape re-sent this often (UDP loss repair)
constexpr uint32_t kHostCaps = jlh::kHostCapKeyboard | jlh::kHostCapPointer | jlh::kHostCapCursorShape |
                               jlh::kHostCapTaskManager | jlh::kHostCapPointerSync;
// HOST_INFO's caps for this run: H7b r1 (review of #106, item 2) adds
// FRAME_SHOWN (0x40) when the desktop gate follows the input desktop, the
// one mode whose input waits for the viewer's proof (desktop_gate_win.hpp).
inline uint32_t hostCaps() {
    return kHostCaps | (jlh::desktopgate::following() ? jlh::kHostCapFrameShown : 0u);
}

struct Options {
    bool probe = false;
    bool connectionSettings = false;
    std::string bindIp, logPath, snapshotPath;
    int fps = 30;
    int bitrateMbps = 25;
    int maxW = 1920, maxH = 1080;
    int seconds = 0;
    jlh::CaptureMode capture = jlh::CaptureMode::Auto;
    jlh::OutputSpec captureOutput;  // --capture-output (with --capture dda only)
    bool gdiCaptureBlt = true;  // --gdi-captureblt on|off
    int videoBenchSeconds = 0;  // --video-bench N
    bool audio = true;          // H4: --no-audio turns it off
    int audioProbeSeconds = 0;  // H4: --audio-probe N
    // Pepper's H4 review, item 1: --audio-probe-keepalive-fault FROM-TO,
    // seconds into the probe while the silent render stream acts as broken.
    int audioFaultFrom = -1, audioFaultTo = -1;
    // H6: NACK retransmit and ABR (each on unless turned off), and the
    // test-only lossy link (off unless given; jlh::netq::TestLink).
    bool nack = true, abr = true;
    // H7b: the display stays on while a viewer streams (keep_display.hpp).
    bool keepDisplay = true;
    double testDropPct = 0;
    int testLinkMbps = 0;
    // H7a: started by the service (host_service_win.hpp) in the console
    // session, as SYSTEM: file work runs as that session's user.
    bool agent = false;
};

std::mutex gLogMutex;
FILE* gLogFile = nullptr;
const Clock::time_point gStart = Clock::now();

int64_t msSinceStart() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - gStart).count();
}

// H6: the microsecond clock of the shared pacer, the retransmit cache and
// the test link.
int64_t usSinceStart() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - gStart).count();
}

void logf(const char* fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[2200];
    std::snprintf(line, sizeof(line), "%04d-%02d-%02d %02d:%02d:%02d.%03d %s\n", st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
    std::lock_guard<std::mutex> g(gLogMutex);
    std::fputs(line, stdout);
    std::fflush(stdout);
    if (gLogFile) { std::fputs(line, gLogFile); std::fflush(gLogFile); }
}

bool parseSize(const std::string& s, int& w, int& h) {
    return std::sscanf(s.c_str(), "%dx%d", &w, &h) == 2 && w >= 16 && h >= 16;
}

bool parseIpv4(const std::string& s, in_addr& out) {
    return inet_pton(AF_INET, s.c_str(), &out) == 1;
}

bool parseArgs(int argc, char** argv, Options& o, std::string& err) {
    for (int i = 1; i < argc; ++i) {
        const std::string k = argv[i];
        auto val = [&](std::string& v) {
            if (i + 1 >= argc) { err = "missing value for " + k; return false; }
            v = argv[++i];
            return true;
        };
        std::string v;
        if (k == "--dev-no-password" || k == "--allow") {
            // H3 (D9): no mode without a password, no single allowed IP.
            err = k + " was removed in H3: set a password with --connection-settings";
            return false;
        }
        else if (k == "--probe") o.probe = true;
        else if (k == "--connection-settings") o.connectionSettings = true;
        else if (k == "--agent") o.agent = true;
        else if (k == "--no-audio") o.audio = false;
        else if (k == "--audio-probe") {
            if (!val(v)) return false;
            o.audioProbeSeconds = std::atoi(v.c_str());
            if (o.audioProbeSeconds < 1 || o.audioProbeSeconds > 600) {
                err = "--audio-probe must be 1..600 seconds";
                return false;
            }
        }
        else if (k == "--audio-probe-keepalive-fault") {
            if (!val(v)) return false;
            char tail = 0;
            if (std::sscanf(v.c_str(), "%d-%d%c", &o.audioFaultFrom, &o.audioFaultTo, &tail) != 2 ||
                o.audioFaultFrom < 0 || o.audioFaultTo <= o.audioFaultFrom) {
                err = "--audio-probe-keepalive-fault takes FROM-TO seconds, FROM < TO";
                return false;
            }
        }
        else if (k == "--bind") { if (!val(o.bindIp)) return false; }
        else if (k == "--log") { if (!val(o.logPath)) return false; }
        else if (k == "--snapshot") { if (!val(o.snapshotPath)) return false; }
        else if (k == "--fps") { if (!val(v)) return false; o.fps = std::atoi(v.c_str()); }
        else if (k == "--bitrate") { if (!val(v)) return false; o.bitrateMbps = std::atoi(v.c_str()); }
        else if (k == "--seconds") { if (!val(v)) return false; o.seconds = std::atoi(v.c_str()); }
        else if (k == "--max-size") {
            if (!val(v) || !parseSize(v, o.maxW, o.maxH)) { err = "bad --max-size"; return false; }
        } else if (k == "--capture") {
            if (!val(v)) return false;
            if (v == "auto") o.capture = jlh::CaptureMode::Auto;
            else if (v == "dda") o.capture = jlh::CaptureMode::Dda;
            else if (v == "gdi") o.capture = jlh::CaptureMode::Gdi;
            else { err = "bad --capture"; return false; }
        } else if (k == "--capture-output") {
            if (!val(v)) return false;
            if (!jlh::parseOutputSpec(v, o.captureOutput)) {
                err = "--capture-output takes an output index (0 to 63) or a device name (\\\\.\\DISPLAY2)";
                return false;
            }
        } else if (k == "--gdi-captureblt") {
            if (!val(v)) return false;
            if (v == "on") o.gdiCaptureBlt = true;
            else if (v == "off") o.gdiCaptureBlt = false;
            else { err = "--gdi-captureblt takes on or off"; return false; }
        } else if (k == "--video-bench") {
            if (!val(v)) return false;
            o.videoBenchSeconds = std::atoi(v.c_str());
            if (o.videoBenchSeconds < 1 || o.videoBenchSeconds > 120) {
                err = "--video-bench must be 1..120 seconds";
                return false;
            }
        } else if (k == "--nack" || k == "--abr" || k == "--keep-display") {
            if (!val(v)) return false;
            bool& on = k == "--nack" ? o.nack : k == "--abr" ? o.abr : o.keepDisplay;
            if (v == "on") on = true;
            else if (v == "off") on = false;
            else { err = k + " takes on or off"; return false; }
        } else if (k == "--test-drop-pct") {
            if (!val(v)) return false;
            char* end = nullptr;
            o.testDropPct = std::strtod(v.c_str(), &end);
            if (!end || *end || !(o.testDropPct > 0 && o.testDropPct <= 50)) {
                err = "--test-drop-pct must be above 0 and at most 50";
                return false;
            }
        } else if (k == "--test-link-mbps") {
            if (!val(v)) return false;
            o.testLinkMbps = std::atoi(v.c_str());
            if (o.testLinkMbps < 1 || o.testLinkMbps > 1000) {
                err = "--test-link-mbps must be 1..1000";
                return false;
            }
        } else { err = "unknown option " + k; return false; }
    }
    if (o.fps < 1 || o.fps > 240) { err = "--fps must be 1..240"; return false; }
    if (o.bitrateMbps < 4 || o.bitrateMbps > 100) { err = "--bitrate must be 4..100"; return false; }
    if (int(o.probe) + int(o.connectionSettings) + int(o.audioProbeSeconds > 0) +
        int(o.videoBenchSeconds > 0) > 1) {
        err = "--probe, --audio-probe, --video-bench and --connection-settings do not go together";
        return false;
    }
    if (o.agent && (o.probe || o.connectionSettings || o.audioProbeSeconds > 0 || o.videoBenchSeconds > 0 ||
                    !o.snapshotPath.empty() || o.seconds != 0)) {
        err = "--agent serves only: no --probe, --audio-probe, --video-bench, --connection-settings, --snapshot or "
              "--seconds";
        return false;
    }
    if (o.audioProbeSeconds > 0 && !o.audio) {
        err = "--audio-probe and --no-audio do not go together";
        return false;
    }
    if (o.audioFaultTo > 0 && (o.audioProbeSeconds == 0 || o.audioFaultTo > o.audioProbeSeconds)) {
        err = "--audio-probe-keepalive-fault goes only with --audio-probe N, TO at most N";
        return false;
    }
    // Auto would capture the primary screen with GDI when the output cannot
    // be duplicated, and GDI captures nothing else: not the screen asked for.
    if (o.captureOutput.kind != jlh::OutputSpec::Kind::First && o.capture != jlh::CaptureMode::Dda) {
        err = "--capture-output goes only with --capture dda";
        return false;
    }
    if (o.probe || o.connectionSettings || o.audioProbeSeconds > 0 || o.videoBenchSeconds > 0) return true;
    // D11: only a tailnet address, never 0.0.0.0 or another interface.
    if (!o.bindIp.empty() && !jlh::auth::isTailnetIpv4(o.bindIp)) {
        err = "--bind must be a tailnet IPv4 on this PC (100.64.0.0/10), got " + o.bindIp;
        return false;
    }
    return true;
}

bool writeBmp(const std::string& path, const jlh::CapturedFrame& f) {
    std::ofstream o(path, std::ios::binary);
    if (!o) return false;
    const uint32_t row = uint32_t(f.width) * 4, img = row * uint32_t(f.height);
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    fh.bfSize = fh.bfOffBits + img;
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(ih);
    ih.biWidth = f.width;
    ih.biHeight = -f.height;  // top-down
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = img;
    o.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    o.write(reinterpret_cast<const char*>(&ih), sizeof(ih));
    for (int y = 0; y < f.height; ++y) o.write(reinterpret_cast<const char*>(f.bgra + size_t(y) * f.stride), row);
    return bool(o);
}

// ------------------------------------------------------------- shared state

// H6 (the Mac UDPFrameSender's one Pacer): the pacer the encode thread
// (frame packets) and the resend thread (NACK repairs) share, so a repair
// never adds a burst of its own. Its rate follows ABR (paceBitrateMbps).
class SharedPacer {
public:
    explicit SharedPacer(int bitrateMbps) : p_(bitrateMbps) {}
    void setBitrate(int bitrateMbps) {
        std::lock_guard<std::mutex> g(m_);
        p_.setBitrate(bitrateMbps);
    }
    double mbps() {
        std::lock_guard<std::mutex> g(m_);
        return p_.mbps();
    }
    // Waits until `bytes` may leave, then spends them and the tag. True
    // when it had to wait.
    bool take(size_t bytes) {
        bool waited = false;
        for (;;) {
            int64_t until;
            {
                std::lock_guard<std::mutex> g(m_);
                const int64_t now = usSinceStart();
                const int64_t wait = p_.waitUs(now, bytes);
                if (wait <= 0) {
                    p_.spend(now, bytes + jlh::auth::kTagBytes);
                    return waited;
                }
                until = now + wait;
            }
            waited = true;
            while (usSinceStart() < until) {
                if (until - usSinceStart() > 2000) Sleep(1);
                else std::this_thread::yield();
            }
        }
    }

private:
    std::mutex m_;
    jlh::Pacer p_;
};

struct State {
    Options opt;
    in_addr bindAddr{};
    std::string bindIp;
    // H3: the password (main() builds these before anything listens). The
    // broker says which viewer the UDP paths serve and under which key
    // (SessionBroker::current); nobody else is sent to or heard.
    jlh::auth::AuthEnv* auth = nullptr;
    jlh::auth::SessionBroker* broker = nullptr;
    jlh::auth::AuthGuard* guard = nullptr;
    jlh::auth::BadTagLog* mrm1BadTag = nullptr;
    // H3 r3: datagrams dropped for a full send buffer (one line per 10 s).
    jlh::auth::SendDropLog* sendDrops = nullptr;
    // UDP counters (the Mac's mouse_udp_* names, in the stats line).
    std::atomic<uint64_t> udpNoSession{0}, udpRejected{0}, udpBad{0}, udpReplay{0}, udpStale{0}, udpLateOk{0};
    std::atomic<uint64_t> pongDrops{0};
    std::atomic<bool> running{true};
    std::atomic<int> controlConnections{0};  // past the handshake: these keep the stream active
    jlh::ConnectionSlots controlSlots;  // H3 r2: handshakes capped in all and per address
    std::atomic<bool> keyframeRequested{false};
    std::atomic<int> bitrateMbps{25};
    std::atomic<int> streamW{0}, streamH{0};
    // 2026-11-30: whether the viewer of the session now announced asked for
    // MR02 capture times (VIDEO_CONFIG caps 0x10), by session generation.
    jlh::CaptureTimeOptIn captureTimeOptIn;
    // counters, read by the stats line
    std::atomic<uint64_t> keyframeRequests{0}, pings{0};
    // H2 input. One injector for every connection. More than one control
    // connection can be open at a time (a reconnect, a takeover in flight),
    // so each gets its own owner number, H3: its broker token
    // (InputClaims::openAs), and only the input owner's frames go in (r8).
    jlh::InputInjector input;
    // Who the input owner is and what it holds down. Its lock comes first:
    // then pointerMutex, then the injector's own.
    jlh::InputClaims claims;
    std::atomic<uint64_t> inputTakeovers{0}, inputDropped{0}, inputUpRetried{0};
    // H3: input owners retired because the broker voided them.
    std::atomic<uint64_t> inputOwnerVoided{0};
    // Review of #106 r6 (item 3): a viewer's clipboard write lands only
    // while its connection is live, checked under this fence, and every
    // void waits for one already past that check (SessionBroker::onVoid).
    jlh::auth::VoidFence clipboardFence;
    // r9: owners that went quiet (expire), frames dropped while an up was
    // owed, UDP moves from another socket than the owner's or while an up
    // was owed.
    std::atomic<uint64_t> inputSilenced{0}, inputUpPending{0}, pointerUdpNotOwner{0}, pointerUdpUpPending{0};
    // r14: UDP moves dropped because the owner named no socket (a 0.4.x
    // viewer run without --mouse-move-transport tcp).
    std::atomic<uint64_t> pointerUdpLegacyOff{0};
    // MRM1 pointer order. A UDP move and a POINTER_SYNC (control thread) both
    // take this, then the injector's own lock, in that order.
    std::mutex pointerMutex;
    jlh::Mrm1Session pointer;  // guarded by pointerMutex
    std::atomic<uint64_t> inputMalformed{0}, pointerUdp{0}, pointerUdpStale{0}, pointerSyncs{0};
    std::atomic<uint64_t> cursorSent{0}, cursorSendFail{0}, cursorChanges{0};
    // The MRM1 socket. The cursor shape goes from it (port 38412, the
    // viewer checks both) to the viewer socket the host takes pointer
    // moves from (r10: InputClaims::cursorPeer, Pepper's review of
    // f919167, item 3), never to whichever socket was heard from last.
    SOCKET mrm1Sock = INVALID_SOCKET;
    // H3 r3: the video socket (bound to bindAddr, any port), opened by
    // main() with the others. Both UDP sockets are non-blocking. H4: audio
    // goes from it too, as the Mac sends MRA1 from its video sender.
    SOCKET videoSock = INVALID_SOCKET;
    // H4: the viewer's audio request (MRM1 0x45: the MRM1 thread notes it,
    // the audio thread acts on it) and the audio counters.
    std::mutex audioMutex;
    jlh::audio::RequestState audioRequest;  // guarded by audioMutex
    // Pepper's H4 review, item 2: what the MRM1 thread noted, logged by the
    // audio thread (one line a second at most). Guarded by audioMutex.
    jlh::audio::RequestLog audioRequestLog;
    std::atomic<uint64_t> audioRequests{0}, audioIgnored{0}, audioPackets{0}, audioSendFail{0},
        audioSessionDrops{0}, audioEncodeErr{0}, audioDeviceChanges{0};
    // H5: clipboard and file connections (serveSideChannel). main() makes
    // these before anything listens. Every file action goes through
    // `user`, the logged-on user's context (host_user_context.hpp).
    jlh::files::Shared* files = nullptr;
    jlh::files::PushBroker* pushBroker = nullptr;
    jlh::fileswin::Memory* fileMemory = nullptr;
    jlh::UserContext* user = nullptr;
    std::atomic<uint32_t> pushCounter{0};
    std::atomic<uint64_t> fileSessions{0}, fileRefused{0}, clipboardSessions{0};
    // H6 (host_netq.hpp): main() makes these before anything listens. The
    // retransmitter is shared by the encode thread (cache, cadence), the
    // MRM1 thread (NACKs, ABR windows) and the resend thread; testLink is
    // null unless a --test-* flag asked for it.
    jlh::netq::Retransmitter* netq = nullptr;
    jlh::netq::AbrHost* abr = nullptr;
    jlh::netq::TestLink* testLink = nullptr;
    SharedPacer* pacer = nullptr;
    std::atomic<uint64_t> nackRejected{0}, nackKeyframes{0}, abrReportsRejected{0}, abrReportsIgnored{0};
    std::atomic<uint64_t> resendSent{0}, resendFail{0}, resendPaceWaits{0};
    std::atomic<uint64_t> resendRefused{0};  // H6 r2: refusals right before a repair left (log rate)
    // H7b r3 (review of #106 r3, items 1 and 2): which frames went out
    // whole (each packet at least once, in its frame or a repair); only
    // those count as sent for the desktop gate (frameSent). And the frames
    // and repairs dropped because their desktop visit was over (log rate).
    jlh::netq::SentFrames sentFrames;
    std::atomic<uint64_t> oldVisitFrames{0}, oldVisitResends{0};
};
State* gState = nullptr;

BOOL WINAPI onConsoleCtrl(DWORD) {
    if (gState) gState->running = false;
    return TRUE;
}

std::string ipString(const in_addr& a) {
    char b[INET_ADDRSTRLEN]{};
    inet_ntop(AF_INET, &a, b, sizeof(b));
    return b;
}

// ---------------------------------------------------------- control channel

// POINTER_SYNC (Pepper's H2 review, item 5): the viewer's pointer position
// and MRM1 seq when a button went down or up, sent on the control
// connection just before that button. Under the pointer lock the pointer is
// put there, every UDP move up to that seq becomes stale, and the button is
// injected, with no UDP move in between: the press lands where the viewer
// clicked whether the move before it came late, never came, or came first.
// The seq belongs to the viewer's MRM1 socket (peerAddr, sync.port), which
// the host may not have heard from yet (Pepper's review of 8f8a33b, item
// 5a; Mrm1Session::syncPointer).
// button == nullptr: a sync not followed by a button, applied alone. Runs
// inside InputClaims::frame (its lock, then this one).
bool applyPointerSync(State& st, uint32_t peerAddr, const jlh::InputEvent& sync, const jlh::InputEvent* button,
                      jlh::HeldInput::Owner owner, jlh::HeldInput& held) {
    std::lock_guard<std::mutex> g(st.pointerMutex);
    st.pointer.syncPointer(peerAddr, sync.port, sync.seq, msSinceStart());
    ++st.pointerSyncs;
    st.input.moveNormalized(sync.x, sync.y);
    return button ? st.input.apply(*button, owner, held) : true;
}

// ------------------------------------------------- H5: clipboard and files

// A clipboard or file session is looked at every kSideTurnMs (the Mac's
// 100 ms poll): the clipboard's sequence number, a Send to job, the
// policy. One frame may take at most kIdleTimeoutMs to arrive whole.
constexpr int kSideTurnMs = 100;
// A file frame the viewer does not take within this long ends the session.
constexpr int kFileSendMs = int(jlh::files::kIdleTimeoutMs);
// The clipboard busy (another program has it open): read again on the
// next turns, at most this many, before the change is let go.
constexpr int kClipboardRetries = 10;

enum class Turn { Frame, Quiet, Closed, Stopped };

// One turn: a whole frame, or nothing within kSideTurnMs.
Turn nextFrame(State& st, SOCKET c, const jlh::auth::ConnLife& life, jlh::Mrc1Header& hdr,
               std::vector<uint8_t>& payload) {
    fd_set r;
    FD_ZERO(&r);
    FD_SET(c, &r);
    timeval tv{0, kSideTurnMs * 1000};
    const int n = select(0, &r, nullptr, nullptr, &tv);
    if (n < 0) return Turn::Closed;
    if (n == 0) return Turn::Quiet;
    const int64_t until = msSinceStart() + jlh::files::kIdleTimeoutMs;
    const auto rr = jlh::readMrc1FrameUntil(c, hdr, payload, jlh::kReadSliceMs, [&] {
        return !st.running.load() || life.revoked() || msSinceStart() > until;
    });
    if (rr == jlh::ReadResult::Ok) return Turn::Frame;
    return rr == jlh::ReadResult::Stopped ? Turn::Stopped : Turn::Closed;
}

const char* stoppedWhy(State& st, const jlh::auth::ConnLife& life) {
    if (!st.running) return "stopping";
    return life.revoked() ? "voided" : "slow_frame";
}

// A clipboard connection (the Mac's handleClipboardSession): CLIPBOARD_TEXT
// 0x31 both ways, UTF-8, at most kMaxClipboardBytes, PING echoed. Each turn
// reads the clipboard's sequence number only; the text is read when it
// moved. Text this host wrote for the viewer is not sent back, nor this
// host's own file paste, nor a copy of files while a file session announces
// them, nor anything while a paste pulls (the Mac's rules). The text at the
// start is not sent. Logs carry sizes, never text. Returns why it ended.
// H7b r1 (review of #106, item 4): every read and write of the clipboard
// waits for the user's own desktop, unlocked (desktopgate::userDesktop),
// the read of the text at the start too (it is read once that holds), and
// right before the text lands or is sent the gate is asked again that it
// is still the same stretch of it (stillUserDesktop): a switch, a lock or
// a closing of the gate since drops the step (a text from the viewer is
// not written; a copy is read again once the user's desktop is back).
// Review of #106 r2 (item 3): the write of a text from the viewer and the
// send of a copy are themselves done under the desktop gate's lock, right
// after that check (desktopgate::commitOnUserDesktop): nothing can move
// between the check and the step. A switch Windows made meanwhile that
// the gate hears of only after the write takes the write back (the text
// there before, or an empty clipboard). Review of #106 r6 (items 2 and
// 3): for a write that step is the setting of the text, on the clipboard's
// thread; emptying the clipboard comes just before it with no lock held,
// and a switch, a lock or a void in between puts what the clipboard held
// back in the same open (review of #106 r7, item 1: every format of it). The connection is asked again at that step, under the
// clipboard fence a takeover waits on (State::clipboardFence).
const char* serveClipboard(State& st, jlh::auth::AuthConn& ac, const jlh::auth::AuthOK& ok,
                           const std::shared_ptr<jlh::auth::ConnLife>& life, SOCKET c,
                           const std::vector<uint8_t>& hello) {
    namespace clip = jlh::fileswin::clip;
    if (!hello.empty()) return "bad_hello";
    ++st.clipboardSessions;
    DWORD lastSeq = clip::sequence();
    std::optional<std::string> lastSent, lastRemote;
    // The text at the start, read only on the user's own desktop (it is
    // not sent; a later copy of the same text is not sent either).
    bool startRead = false;
    const auto readStart = [&] {
        jlh::desktopgate::Stretch held;
        if (startRead || !jlh::desktopgate::userDesktop(&held)) return;
        if (clip::sequence() != lastSeq) {
            startRead = true;  // a copy since the start: it goes as a change
            return;
        }
        auto text = clip::readText();
        if (!jlh::desktopgate::stillUserDesktop(held)) return;
        lastSent = std::move(text);
        startRead = true;
    };
    readStart();
    int retries = 0;
    jlh::Mrc1Header hdr;
    std::vector<uint8_t> payload;
    for (;;) {
        if (!st.running) return "stopping";
        // The Mac r5/r10: no clipboard read or write once the policy moved
        // or the connection was voided; such a connection is reset.
        if (!ac.stillAdmitted(*life, "clipboard")) {
            ac.resetPeer();
            return "voided";
        }
        const Turn t = nextFrame(st, c, *life, hdr, payload);
        if (t == Turn::Closed) return "peer_closed";
        if (t == Turn::Stopped) {
            if (life->revoked()) ac.resetPeer();
            return stoppedWhy(st, *life);
        }
        if (t == Turn::Frame) {
            if (payload.size() > jlh::files::kMaxClipboardBytes) return "too_long";
            if (!ac.admitMessage(ok, *life, hdr.type, false)) {
                ac.resetPeer();
                return "voided";
            }
            if (hdr.type == jlh::kMsgClipboardText) {
                const std::string text(payload.begin(), payload.end());
                if (!text.empty() && jlh::fsw::widen(text).empty()) {
                    logf("clipboard.rx_rejected reason=invalid_utf8 bytes=%zu", payload.size());
                    continue;
                }
                // Voided since the frame was admitted: nothing lands.
                if (life->revoked()) {
                    ac.resetPeer();
                    return "voided";
                }
                // H7b: nothing lands while the session is locked or another
                // desktop takes the input (desktop_gate_win.hpp, userDesktop),
                // and (review of #106 r1, item 4) the gate is asked again
                // that nothing moved since; review of #106 r2 (item 3): as
                // the write itself, under the gate's lock.
                jlh::desktopgate::Stretch held;
                if (!jlh::desktopgate::userDesktop(&held)) {
                    logf("clipboard.rx_paused bytes=%zu reason=not_user_desktop", payload.size());
                    continue;
                }
                // Review of #106 r4 (item 3): the text the clipboard held
                // before (put back by an undo), the check that it holds
                // this text already, the write and the write's sequence
                // number belong to one clipboard state, so a program's
                // copy just before or after it is never taken for the
                // host's. Review of #106 r5 (item 2): the text before is
                // read with no gate lock (GetClipboardData can wait on a
                // program that renders late, and frames and input waited
                // with it); the write lands only while the clipboard's
                // sequence number is still the one read with that text
                // (clip::landText, replaceTextIfUnchanged). Review of #106
                // r6 (items 2 and 3): the checks are made at the write
                // itself, on the clipboard's thread with the clipboard
                // open, and only around steps that wait on nothing
                // (clip::Landing), so no gate lock is held while the write
                // waits its turn, the clipboard or the old owner. Before
                // EmptyClipboard and again around the text being set: the
                // connection still live (a viewer that took over during
                // the read leaves this one's text out), then the desktop.
                // The second is made under the clipboard fence, which every
                // void takes before it returns (State::clipboardFence): a
                // write past it lands before a takeover's AUTH_OK, and none
                // starts after. Review of #106 r8: the backup of what the
                // clipboard holds is whole before anything is emptied, or
                // the text is refused (item 1); the checks are made again
                // after it, since it may wait on a program (item 2); a
                // desktop change found once the text was set takes it back
                // in that same open, the clipboard as it was, every format
                // (item 3), so the text is never seen there.
                bool voided = false;
                clip::TextWrite w;
                clip::landText(
                    text, w,
                    [&] {
                        if (life->revoked()) {
                            voided = true;
                            return false;
                        }
                        return jlh::desktopgate::stillUserDesktop(held);
                    },
                    [&](const std::function<void()>& set) {
                        auto gate = jlh::desktopgate::Commit::withheld;
                        const bool live = st.clipboardFence.whileLive([&] { return !life->revoked(); }, [&] {
                            gate = jlh::desktopgate::commitOnUserDesktop(&held, set);
                        });
                        if (!live) voided = true;
                        return clip::landedOf(gate);
                    });
                // Put back after an empty: the host's own number (r4, item
                // 3), not a copy to send.
                if (w.restored != 0) lastSeq = w.restored;
                if (w.refused) {
                    logf("clipboard.rx_refused bytes=%zu reason=backup_incomplete format=0x%x", payload.size(),
                         w.uncopied);
                    continue;
                }
                if (w.withheld || w.changed) {
                    const char* why = voided ? "voided" : "desktop_changed";
                    if (w.restored != 0) {
                        logf("clipboard.rx_undone bytes=%zu reason=%s wrote=%d restored=1 formats=%zu lost=%zu",
                             payload.size(), why, w.wrote ? 1 : 0, w.formats, w.lost);
                    } else if (w.changed && w.wrote) {
                        // Not emptied again: the text is still there, the
                        // host's own write (r4, item 3).
                        lastSeq = w.seq;
                        logf("clipboard.rx_undo_failed bytes=%zu err=%lu", payload.size(), (unsigned long)w.err);
                    } else if (w.changed) {
                        logf("clipboard.rx_undone bytes=%zu reason=desktop_changed wrote=0 restored=0",
                             payload.size());
                    }
                    if (voided) {
                        ac.resetPeer();
                        return "voided";
                    }
                    if (w.withheld && w.restored == 0)
                        logf("clipboard.rx_paused bytes=%zu reason=desktop_changed", payload.size());
                    continue;
                }
                if (w.stale) {
                    // Copied again between each read and its write: that
                    // copy stays, and this text does not land.
                    logf("clipboard.rx_failed bytes=%zu reason=clipboard_changed", payload.size());
                    continue;
                }
                if (!w.ok) {
                    logf("clipboard.rx_failed bytes=%zu err=%lu restored=%d lost=%zu", payload.size(),
                         (unsigned long)w.err, w.restored != 0 ? 1 : 0, w.lost);
                    continue;
                }
                lastSeq = w.seq;
                lastRemote = text;
                lastSent = text;
                startRead = true;
                st.files->update([](jlh::files::Shared::Stats& s) { ++s.clipReceived; });
                logf("clipboard.rx bytes=%zu", payload.size());
            } else if (hdr.type == jlh::kMsgPing && payload.size() == 4) {
                if (ac.sendChecked(life.get(), "clipboard", jlh::kMsgPong, payload) != jlh::auth::CheckedSend::Sent)
                    return "send_failed";
            }
        }

        readStart();
        const DWORD seq = clip::sequence();
        if (seq == lastSeq) continue;
        const DWORD seqBefore = lastSeq;
        // H7b: a change waits (lastSeq stays) while the session is locked or
        // another desktop takes the input; it goes once the user's own
        // desktop is back.
        jlh::desktopgate::Stretch held;
        if (!jlh::desktopgate::userDesktop(&held)) continue;
        // Mid-paste the change waits: the files Explorer reads stay put.
        if (st.files->pullHeld()) continue;
        // This host's own file paste: the viewer already has those files.
        if (st.fileMemory->ownWrite(seq)) {
            lastSeq = seq;
            continue;
        }
        // Copied files go to the viewer on its file session (announce);
        // their names as text must not replace them there.
        if (st.files->announceSessionsOpen() && clip::hasFiles()) {
            lastSeq = seq;
            continue;
        }
        const auto text = clip::readText();
        const DWORD settled = clip::sequence();
        // Review of #106 r1 (item 4): read on the same stretch of the
        // user's desktop, asked again now; if not, it waits (lastSeq
        // stays) and is read again once the user's desktop is back.
        if (!jlh::desktopgate::stillUserDesktop(held)) continue;
        if (st.fileMemory->ownWrite(settled)) {
            lastSeq = settled;
            continue;
        }
        if (!text) {
            // Text there but not readable (the clipboard busy): next turn.
            if (IsClipboardFormatAvailable(CF_UNICODETEXT) && ++retries <= kClipboardRetries) continue;
            retries = 0;
            lastSeq = seq;
            continue;
        }
        retries = 0;
        lastSeq = seq;
        if (text->size() > jlh::files::kMaxClipboardBytes) {
            logf("clipboard.tx_skipped reason=oversize bytes=%zu", text->size());
            continue;
        }
        if (lastRemote && *text == *lastRemote) {
            lastRemote.reset();
            lastSent = text;
            continue;
        }
        if (lastSent && *text == *lastSent) continue;
        // Still the same stretch of the user's desktop as it goes: review
        // of #106 r2 (item 3), each write of the frame to the socket is
        // done under the gate's lock right after that check
        // (sendCheckedUnder, commitOnUserDesktop). Held back before any of
        // it went: read again once the user's desktop is back. Once a write
        // went it cannot be taken back, so a switch seen only after it
        // counts as after the send.
        const std::vector<uint8_t> out(text->begin(), text->end());
        const auto sent = ac.sendCheckedUnder(
            life.get(), "clipboard", jlh::kMsgClipboardText, out, [&](const std::function<void()>& write) {
                return jlh::desktopgate::commitOnUserDesktop(&held, write) != jlh::desktopgate::Commit::withheld;
            });
        if (sent == jlh::auth::CheckedSend::Withheld) {
            lastSeq = seqBefore;  // read again once the user's desktop is back
            continue;
        }
        if (sent != jlh::auth::CheckedSend::Sent) return "send_failed";
        lastSent = text;
        st.files->update([](jlh::files::Shared::Stats& s) { ++s.clipSent; });
        logf("clipboard.tx bytes=%zu", out.size());
    }
}

// The first announce id of a file session: random, as the Mac's.
uint32_t firstAnnounceId(State& st) {
    uint32_t v = 0;
    if (!st.auth->random || !st.auth->random(reinterpret_cast<uint8_t*>(&v), sizeof(v)))
        v = uint32_t(GetTickCount64());
    v &= 0x3FFFFFFFu;
    return v ? v : 1;
}

// A file connection (the Mac's handleFileSession): HELLO_ACK with this
// host's caps (upload, push_service, reveal, announce), PING echoed,
// paste and send uploads (UploadReceiver: pastes land on the clipboard,
// sends in Downloads\JerisLink), REVEAL (no reply), Explorer copies
// announced to a viewer with caps announce and served on REQUEST, and
// Send to jobs pushed to a viewer with caps push_service, one at a time on
// the whole host (PushBroker). Every file action runs as the logged-on user
// (State::user). Anything malformed or unexpected closes the session; an
// upload cut short leaves nothing behind. Logs carry no names, only counts.
const char* serveFiles(State& st, jlh::auth::AuthConn& ac, const jlh::auth::AuthOK& ok,
                       const std::shared_ptr<jlh::auth::ConnLife>& life, SOCKET c, const std::string& peer,
                       const std::vector<uint8_t>& helloPayload) {
    namespace jf = jlh::files;
    namespace wire = jlh::files::wire;
    namespace fw = jlh::fileswin;
    const auto hello = wire::decode(wire::type::kHello, helloPayload);
    const auto* h = hello ? std::get_if<wire::Hello>(&*hello) : nullptr;
    if (!h || h->proto < 1) {
        ++st.fileRefused;
        logf("file.session=refused peer=%s", peer.c_str());
        return "bad_hello";
    }
    const uint16_t peerCaps = h->caps;
    ++st.fileSessions;
    const std::function<bool()> live = [life] { return !life->revoked(); };
    const jf::LogFn log = [](const std::string& s) { logf("%s", s.c_str()); };
    // H7b: while the session is locked or another desktop takes the input
    // (desktop_gate_win.hpp, userDesktop), a paste does not land on the
    // clipboard (the viewer is told it failed) and no folder is opened for
    // a send or REVEAL (the files stay where they landed).
    fw::DiskConfig diskCfg;
    // Review of #106 r2 (item 3): the paste's clipboard write and the step
    // that lets Explorer open the folder run under the gate's lock, right
    // after it is asked (desktopgate::commitOnUserDesktop); a switch it
    // hears of only after the step takes it back (the clipboard emptied,
    // Explorer ended). Review of #106 r6 (item 2): as the clipboard's text,
    // the write is checked at the write itself, on the clipboard's thread
    // (clip::Landing), and the gate's lock is taken there only around the
    // files being set: never held while the write waits its turn (that
    // thread may be waiting on a program that renders late, for another
    // session) or while the old owner hears of EmptyClipboard. The
    // clipboard's thread takes the gate's lock; nothing that holds it
    // waits on that thread. Review of #106 r7 (item 2): the paste's
    // connection is asked again at the write, as the text's is: before
    // EmptyClipboard, and around the files being set under the clipboard
    // fence a takeover waits on (clip::viewerLanding, State::clipboardFence).
    // A viewer that took over while the paste waited its turn on the
    // clipboard's thread leaves this one's files out. Review of #106 r7
    // (item 1): held back after the empty, what the clipboard held goes
    // back, every format, and its number is the host's own (not announced).
    // Review of #106 r8: as the text: a whole backup or nothing touched
    // (item 1), the checks again after it (item 2), and a desktop change
    // found once the files were set takes them back in that same open, the
    // clipboard as it was (item 3).
    diskCfg.setClipboardFiles = [&st, life](const std::vector<std::wstring>& paths) -> DWORD {
        if (life->revoked()) {
            logf("file.paste_clipboard=paused items=%zu reason=voided", paths.size());
            return 0;
        }
        if (!jlh::desktopgate::userDesktop()) {
            logf("file.paste_clipboard=paused items=%zu reason=not_user_desktop", paths.size());
            return 0;
        }
        DWORD seq = 0;
        bool voided = false;
        fw::clip::HeldBack held;
        const fw::clip::Landing landing = fw::clip::viewerLanding(
            st.clipboardFence, [life] { return !life->revoked(); }, [] { return jlh::desktopgate::userDesktop(); },
            [](const std::function<void()>& set) {
                return fw::clip::landedOf(jlh::desktopgate::commitOnUserDesktop(nullptr, set));
            },
            &voided);
        const bool wrote = fw::clip::writeFiles(paths, &seq, landing, &held);
        // Put back after an empty: the host's own number, not announced.
        if (held.restored != 0) st.fileMemory->noteOwnWrite(held.restored);
        if (held.refused) {
            logf("file.paste_clipboard=refused items=%zu reason=backup_incomplete format=0x%x", paths.size(),
                 held.uncopied);
            return 0;
        }
        if (held.withheld || held.changed) {
            const char* why = voided ? "voided" : "desktop_changed";
            if (held.restored != 0) {
                logf("file.paste_clipboard=undone items=%zu reason=%s wrote=%d restored=1 formats=%zu lost=%zu",
                     paths.size(), why, held.wrote ? 1 : 0, held.formats, held.lost);
            } else if (held.changed) {
                // Not emptied again: the files are still there, the host's
                // own write.
                if (seq != 0) st.fileMemory->noteOwnWrite(seq);
                logf("file.paste_clipboard=undo_failed items=%zu", paths.size());
            } else {
                logf("file.paste_clipboard=paused items=%zu reason=%s", paths.size(), why);
            }
            return 0;
        }
        if (!wrote && held.restored != 0)
            logf("file.paste_clipboard=failed items=%zu restored=1 lost=%zu", paths.size(), held.lost);
        return wrote ? seq : 0;
    };
    // The stretch of the user's desktop the shell was checked in: the
    // folder is opened only in that same one.
    const auto shellHeld = std::make_shared<jlh::desktopgate::Stretch>();
    diskCfg.shellCheck = [&st, shellHeld](DWORD& pid) -> const char* {
        if (!jlh::desktopgate::userDesktop(shellHeld.get())) return "shell_not_user_desktop";
        return fw::desktopShellVerdict(pid, *st.user);
    };
    diskCfg.openUnder = [shellHeld](const std::function<void()>& open,
                                    const std::function<void()>& undo) -> const char* {
        const auto step = jlh::desktopgate::commitOnUserDesktop(shellHeld.get(), open);
        if (step == jlh::desktopgate::Commit::committed) return nullptr;
        if (step == jlh::desktopgate::Commit::withheld) return "shell_not_user_desktop";
        undo();
        logf("file.open_folder=undone reason=desktop_changed");
        return "shell_desktop_changed";
    };
    fw::Disk disk(*st.user, *st.fileMemory, std::move(diskCfg), live, log);
    jf::UploadReceiver receiver(disk, fw::sha256(), live, log);
    std::optional<jf::Announcer> announcer;
    if (peerCaps & wire::caps::kAnnounce) {
        announcer.emplace(firstAnnounceId(st), fw::announceOpener(*st.user), fw::sha256(), log);
        st.files->announceSession(+1);
    }
    // A copy made before the session opened is not announced (the Mac):
    // the viewer connecting must not replace what its clipboard holds.
    DWORD lastSeq = fw::clip::sequence();
    int retries = 0;
    bool refusedSend = false;
    const auto sendRaw = [&](uint8_t type, const std::vector<uint8_t>& p) {
        const auto r = ac.sendChecked(life.get(), "file", type, p, kFileSendMs);
        if (r == jlh::auth::CheckedSend::Refused) refusedSend = true;
        return r == jlh::auth::CheckedSend::Sent;
    };
    const auto sendMsg = [&](const wire::Message& m) {
        const auto bytes = wire::encode(m);
        return bytes && sendRaw(wire::typeOf(m), *bytes);
    };
    const auto sendAll = [&](const std::vector<wire::Message>& ms) {
        for (const auto& m : ms)
            if (!sendMsg(m)) return false;
        return true;
    };
    // Review of #106 r3 (item 4): an Explorer copy's announce and a Send to
    // push's OFFER and ENTRYs go message by message, each write under the
    // gate's lock right after it is asked (sendCheckedUnder,
    // commitOnUserDesktop), as the clipboard's text does. Held back before
    // any byte of a message went: jf::Put::Held, the connection as it was.
    // A write that went cannot be taken back: a switch heard only after it
    // counts as after the send.
    const auto putGated = [&](jlh::desktopgate::Stretch& held, const wire::Message& m) -> jf::Put {
        const auto bytes = wire::encode(m);
        if (!bytes) return jf::Put::Failed;
        const auto r = ac.sendCheckedUnder(
            life.get(), "file", wire::typeOf(m), *bytes,
            [&](const std::function<void()>& write) {
                return jlh::desktopgate::commitOnUserDesktop(&held, write) != jlh::desktopgate::Commit::withheld;
            },
            kFileSendMs);
        if (r == jlh::auth::CheckedSend::Withheld) return jf::Put::Held;
        if (r == jlh::auth::CheckedSend::Refused) refusedSend = true;
        return r == jlh::auth::CheckedSend::Sent ? jf::Put::Sent : jf::Put::Failed;
    };
    const auto sendGated = [&](const std::vector<wire::Message>& ms, jlh::desktopgate::Stretch& held) {
        return jf::sendBatch(ms, [&](const wire::Message& m) { return putGated(held, m); });
    };
    if (!sendMsg(wire::HelloAck{wire::kVersion, jf::kHostCaps, wire::kMaxChunk, wire::kMaxTotalBytes})) {
        if (announcer) st.files->announceSession(-1);
        return "send_failed";
    }
    logf("file.session=open peer=%s caps=0x%x peer_caps=0x%x", peer.c_str(), unsigned(jf::kHostCaps),
         unsigned(peerCaps));
    const uint64_t pushSession = st.pushBroker->registerSession(peerCaps);
    std::unique_ptr<jf::PushSender> push;
    uint64_t received = 0, refused = 0;
    const auto endPush = [&] {
        if (!push) return;
        push->close();
        const uint64_t out = push->bytesOut();
        st.files->update([out](jf::Shared::Stats& s) {
            ++s.pushes;
            s.txBytes += out;
        });
        st.pushBroker->finished(push->job());
        push.reset();
    };
    jlh::Mrc1Header hdr;
    std::vector<uint8_t> payload;
    int64_t lastMessage = msSinceStart();

    const char* reason = [&]() -> const char* {
        for (;;) {
            if (!st.running) return "stopping";
            if (!ac.stillAdmitted(*life, "file")) return "voided";
            if (msSinceStart() - lastMessage > jf::kIdleTimeoutMs) return "idle";
            if (push && push->ended()) endPush();
            if (push && !push->accepted() && push->job()->abandoned()) {
                // The Send to client stopped waiting before the viewer said.
                if (!sendAll(push->abandon())) return "send_failed";
                endPush();
            }
            // H7b: while the session is locked or another desktop takes the
            // input, no Send to job starts and no Explorer copy is announced
            // (they wait); REVEAL is skipped below. Review of #106 r1 (item
            // 4): each asks the gate again, right before it starts or is
            // sent, that it is still the same stretch of the user's desktop.
            jlh::desktopgate::Stretch held;
            const bool userDesk = jlh::desktopgate::userDesktop(&held);
            if (!push && userDesk && jlh::desktopgate::stillUserDesktop(held)) {
                if (auto job = st.pushBroker->take(pushSession, live)) {
                    push = std::make_unique<jf::PushSender>(job, jf::pushTransferId(++st.pushCounter), fw::sha256(),
                                                            live, log);
                    const jf::BatchSend b = sendGated(push->start(), held);
                    if (b.result == jf::BatchSend::Failed) return "send_failed";
                    if (b.result == jf::BatchSend::HeldNone) {
                        // Nothing of it went: the job waits for the user's
                        // desktop again (the Send to client still waits).
                        const uint32_t t = push->transfer();
                        if (st.pushBroker->putBack(pushSession, push->job())) {
                            push.reset();
                            logf("file.push=held transfer=%u reason=desktop_changed", t);
                        } else {
                            endPush();
                        }
                    } else if (b.result == jf::BatchSend::HeldPart) {
                        // Part of it went: the push is aborted (CANCEL, no
                        // file data; the Send to client hears failed).
                        logf("file.push=aborted transfer=%u reason=desktop_changed sent=%zu", push->transfer(),
                             b.sent);
                        if (!sendAll(push->abandon())) return "send_failed";
                        endPush();
                    }
                }
            }
            if (announcer && userDesk) {
                const DWORD seq = fw::clip::sequence();
                // Mid-paste the change waits (lastSeq stays), so the
                // announce Explorer is reading stays served.
                if (seq != lastSeq && !st.files->pullHeld()) {
                    // This host's own paste holds staging files the viewer
                    // already has: never announced back.
                    const bool own = st.fileMemory->ownWrite(seq);
                    std::vector<std::wstring> paths;
                    if (!own && fw::clip::hasFiles()) paths = fw::clip::readFiles();
                    if (!own && paths.empty() && fw::clip::hasFiles() && ++retries <= kClipboardRetries) {
                        // The clipboard busy: next turn.
                    } else {
                        retries = 0;
                        std::optional<jf::Manifest> m;
                        if (!paths.empty()) m = fw::buildManifest(*st.user, paths);
                        if (life->revoked()) return "voided";
                        // The copy was read and listed on the same stretch
                        // of the user's desktop, asked again now; if not, it
                        // waits (lastSeq stays) for the user's desktop.
                        // Review of #106 r3 (item 4): sent under the gate
                        // (sendGated) before the announce counts. Held
                        // before any of it went: nothing changed, the copy
                        // waits (lastSeq stays). Held part way: the new
                        // announce is aborted (CANCEL if its OFFER went) and
                        // the copy waits too, announced again later.
                        if (jlh::desktopgate::stillUserDesktop(held)) {
                            const jf::Manifest* mp = m ? &*m : nullptr;
                            const std::vector<wire::Message> planned = announcer->plan(mp);
                            const jf::BatchSend b = sendGated(planned, held);
                            if (b.result == jf::BatchSend::Failed) return "send_failed";
                            if (b.result == jf::BatchSend::HeldNone) {
                                logf("file.announce=held reason=desktop_changed");
                            } else {
                                const bool cancels = announcer->current().has_value();
                                announcer->announce(mp);
                                if (b.result == jf::BatchSend::Sent) {
                                    lastSeq = seq;
                                } else {
                                    const std::optional<uint32_t> id = announcer->current();
                                    const bool offerWent = id && b.sent > (cancels ? 1u : 0u);
                                    if (id) announcer->cancel(*id);
                                    logf("file.announce=aborted transfer=%u reason=desktop_changed sent=%zu",
                                         id ? *id : 0u, b.sent);
                                    if (offerWent &&
                                        !sendMsg(wire::Cancel{*id, wire::status::kCancelled}))
                                        return "send_failed";
                                }
                            }
                        }
                    }
                }
            }

            const Turn t = nextFrame(st, c, *life, hdr, payload);
            if (t == Turn::Closed) return "peer_closed";
            if (t == Turn::Stopped) return stoppedWhy(st, *life);
            if (t == Turn::Quiet) continue;
            if (payload.size() > wire::kMaxPayload) return "too_long";
            if (!ac.admitMessage(ok, *life, hdr.type, false)) return "voided";
            ++received;
            lastMessage = msSinceStart();
            st.pushBroker->heard(pushSession);
            const auto msg = wire::decode(hdr.type, payload);
            if (!msg) return "malformed";

            if (std::holds_alternative<wire::Ping>(*msg)) {
                if (!sendRaw(hdr.type, payload)) return "send_failed";
                continue;
            }
            if (const auto* q = std::get_if<wire::Request>(&*msg)) {
                if (push && q->transfer == push->transfer()) {
                    if (!push->serve(q->index, q->offset, q->length, sendMsg))
                        return life->revoked() ? "voided" : "send_failed";
                } else if (!announcer) {
                    ++refused;
                    if (!sendMsg(wire::Reply{q->transfer, wire::status::kDenied})) return "send_failed";
                    continue;
                } else {
                    if (announcer->current() == q->transfer) st.files->notePullServe();
                    if (!announcer->serve(q->transfer, q->index, q->offset, q->length, sendMsg))
                        return life->revoked() ? "voided" : "send_failed";
                }
                // Serving can take a while on a slow link; it is activity.
                lastMessage = msSinceStart();
                continue;
            }
            if (const auto* r = std::get_if<wire::Reply>(&*msg)) {
                if (push && r->transfer == push->transfer()) push->reply(r->status);
                // The viewer dropped the announce (cleared, or names it
                // cannot take).
                else if (announcer && announcer->current() == r->transfer) announcer->cancel(r->transfer);
                continue;
            }
            if (const auto* r = std::get_if<wire::Result>(&*msg)) {
                if (push && r->transfer == push->transfer()) push->result(r->status, r->filesOk);
                continue;
            }
            if (const auto* x = std::get_if<wire::Cancel>(&*msg)) {
                if (push && x->transfer == push->transfer()) {
                    push->cancelled();
                    continue;
                }
                if (announcer && announcer->current() == x->transfer) {
                    announcer->cancel(x->transfer);
                    continue;
                }
                // Otherwise an upload's: the receiver below.
            }
            const auto* offer = std::get_if<wire::Offer>(&*msg);
            const bool upload =
                (offer && (offer->purpose == wire::purpose::kPaste || offer->purpose == wire::purpose::kSend)) ||
                std::holds_alternative<wire::Entry>(*msg) || std::holds_alternative<wire::Data>(*msg) ||
                std::holds_alternative<wire::FileEnd>(*msg) || std::holds_alternative<wire::Cancel>(*msg);
            // H7b r1 (review of #106, item 4): no new upload at the lock or
            // sign-in screen, nor while another desktop takes the input: the
            // offer is refused (the viewer is told), nothing is written.
            if (offer && upload && !jlh::desktopgate::userDesktop()) {
                ++refused;
                logf("file.offer=refused reason=not_user_desktop");
                if (!sendMsg(wire::Reply{offer->transfer, wire::status::kDenied})) return "send_failed";
                continue;
            }
            if (upload) {
                // The Mac r11/r13: the step (staging write, send-folder move,
                // clipboard write) runs only while this connection counts,
                // and nothing of it is sent once a takeover voided it. The
                // landing points ask `live` themselves too.
                if (life->revoked()) return "voided";
                const auto step = receiver.handle(*msg);
                if (life->revoked()) return "voided";
                if (!sendAll(step.send)) return "send_failed";
                if (step.close) return step.close;
                continue;
            }
            if (const auto* rv = std::get_if<wire::Reveal>(&*msg)) {
                // Explorer opens the folder that send went to. No reply.
                if (life->revoked()) return "voided";
                receiver.reveal(rv->transfer);
                continue;
            }
            if (offer) {
                ++refused;
                if (!sendMsg(wire::Reply{offer->transfer, wire::status::kDenied})) return "send_failed";
                continue;
            }
            if (std::holds_alternative<wire::Hello>(*msg) || std::holds_alternative<wire::HelloAck>(*msg) ||
                std::holds_alternative<wire::Notice>(*msg))
                return "unexpected";
            // PROGRESS: host-to-viewer, nothing to answer.
        }
    }();

    // A session voided (takeover, policy, block) or refused mid-send is
    // reset, not drained; its push job is aborted at once and the upload in
    // flight dropped (staging removed, nothing lands).
    const bool voided = life->revoked();
    if (voided) st.pushBroker->abort(pushSession);
    if (voided || refusedSend) ac.resetPeer();
    endPush();
    st.pushBroker->unregister(pushSession);
    receiver.abort(reason);
    if (announcer) {
        announcer->close();
        st.files->announceSession(-1);
    }
    const uint64_t up = receiver.completed(), upFailed = receiver.failed(), rx = receiver.bytesIn();
    const uint64_t ann = announcer ? announcer->announces() : 0, pulls = announcer ? announcer->filesServed() : 0,
                   tx = announcer ? announcer->bytesOut() : 0;
    st.files->update([&](jf::Shared::Stats& s) {
        s.uploads += up;
        s.uploadFailed += upFailed;
        s.rxBytes += rx;
        s.announces += ann;
        s.pulls += pulls;
        s.txBytes += tx;
    });
    logf("file.session=closed peer=%s reason=%s messages=%llu refused=%llu", peer.c_str(), reason,
         (unsigned long long)received, (unsigned long long)refused);
    return reason;
}

// H5: a clipboard or file connection past AUTH. Its first frame opens the
// session (CLIPBOARD_HELLO 0x30 with nothing in it, FILE_HELLO 0x50 with
// proto 1 or later); it never opens input claims, sends no input and gets
// no VIDEO_CONFIG. It counts among the viewer's connections while open.
// Every frame goes through admitMessage, every turn through stillAdmitted,
// every frame back through sendChecked.
void serveSideChannel(State& st, jlh::auth::AuthConn& ac, const jlh::auth::AuthOK& ok,
                      const std::shared_ptr<jlh::auth::ConnLife>& life, uint64_t token, SOCKET c,
                      const std::string& peer) {
    const char* role = jlh::auth::channelName(ok.channel);
    logf("control.open peer=%s channel=%s auth=password session=-", peer.c_str(), role);
    jlh::Mrc1Header hdr;
    std::vector<uint8_t> payload;
    const char* reason = "peer_closed";
    const int64_t until = msSinceStart() + jlh::files::kIdleTimeoutMs;
    const auto rr = jlh::readMrc1FrameUntil(c, hdr, payload, jlh::kReadSliceMs, [&] {
        return !st.running.load() || life->revoked() || msSinceStart() > until;
    });
    if (rr == jlh::ReadResult::Stopped) {
        reason = stoppedWhy(st, *life);
    } else if (rr == jlh::ReadResult::Ok) {
        if (!ac.admitMessage(ok, *life, hdr.type, true)) {
            reason = "refused";
        } else if (ok.channel == jlh::auth::Channel::Clipboard) {
            logf("clipboard.session=open peer=%s", peer.c_str());
            reason = serveClipboard(st, ac, ok, life, c, payload);
            logf("clipboard.session=closed peer=%s reason=%s", peer.c_str(), reason);
        } else {
            reason = serveFiles(st, ac, ok, life, c, peer, payload);
        }
    }
    const auto why = life->kickReason();
    ac.finish(ok, token, *life);
    logf("control.closed peer=%s channel=%s reason=%s", peer.c_str(), role,
         why ? jlh::auth::closeReasonName(*why) : reason);
}

// Runs on its own thread holding one of st.controlSlots, taken by the
// listener; every return path closes the socket and gives the place back.
// H3 r2: the handshake place goes back as soon as the password matched.
// H3: the connection authenticates first (AuthConn, the Mac's
// ControlServer). Only an admitted connection opens its owner in
// InputClaims, numbered by its broker token (InputClaims::openAs), counts
// as a viewer and is read from; every frame goes through admitMessage (the
// policy, the blacklist, the channel) and every frame back through
// sendChecked. A takeover, a password or whitelist change, a block or the
// journal lockdown voids it in the broker; its reader stops within one
// read slice, and a control line replaced by a newer login gets REPLACED
// (AuthConn::finish).
void serveControl(State& st, SOCKET c, std::string peer, uint32_t peerAddr) {
    auto upKey = [&st](uint16_t v) { return st.input.upKey(v); };
    auto upButton = [&st](uint8_t b) { return st.input.upButton(b); };
    jlh::auth::AuthConn ac(*st.auth, c, peer);
    struct Release {
        State& st;
        SOCKET c;
        const jlh::auth::AuthConn& ac;
        uint32_t source;
        jlh::HeldInput::Owner owner = 0;  // 0: never admitted, no claims opened
        bool established = false;
        bool claimsClosed = false;
        bool inHandshake = true;
        ~Release() {
            if (owner && !claimsClosed)  // before its first frame: it holds nothing
                st.claims.close(owner, [this](uint16_t v) { return st.input.upKey(v); },
                                [this](uint8_t b) { return st.input.upButton(b); });
            if (established) --st.controlConnections;
            jlh::auth::finishSocket(c, ac.resetRequested());
            st.controlSlots.release(source, inHandshake);
        }
    } guard{st, c, ac, peerAddr};
    // H3 (the Mac r12): the listener made the socket non-blocking
    // (acceptStep); every wait is a select() slice that asks whether the
    // connection was voided first.
    BOOL nodelay = TRUE;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    // Limits on a dead connection. The host writes to an idle control
    // connection only to answer a ping, so without them a dropped network
    // would keep the connection and its slot open, and for the input owner
    // what it holds down, until a newer connection takes over or the host
    // restarts. (r9: an owner that pings loses what it holds about 5 s
    // after its pings stop, InputClaims::expire; these limits still close
    // the connection.)
    // - TCP keep-alive: a connection the host has heard nothing on for 3 s
    //   is probed once a second, and closed after 10 unanswered probes,
    //   about 13 s after the last thing the host got from it, or at once
    //   when the viewer's side answers with a reset (its socket is gone).
    // - TCP_MAXRT: while something the host sent (a pong, a VIDEO_CONFIG
    //   ACK) is not acknowledged, keep-alive does not probe; that data going
    //   unacknowledged for 13 s closes the connection instead of Windows'
    //   own, longer retransmission limit.
    // r8 (InputClaims): a connection where either cannot be set is closed
    // here, before it can send anything, so it is never the input owner and
    // every owner has both limits. H3: set before the password, so nothing
    // after it can fail this way.
    tcp_keepalive ka{1, kKeepAliveIdleMs, kKeepAliveIntervalMs};
    DWORD kaBytes = 0;
    if (WSAIoctl(c, SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0, &kaBytes, nullptr, nullptr) != 0) {
        logf("control.closed peer=%s reason=keepalive err=%d", peer.c_str(), WSAGetLastError());
        return;
    }
    const DWORD maxRt = kMaxRetransmitS;
    if (setsockopt(c, IPPROTO_TCP, TCP_MAXRT, reinterpret_cast<const char*>(&maxRt), sizeof(maxRt)) != 0) {
        logf("control.closed peer=%s reason=maxrt err=%d", peer.c_str(), WSAGetLastError());
        return;
    }

    const auto ok = ac.authenticate();  // refusals are answered and logged there
    if (!ok) return;
    st.controlSlots.authenticated(peerAddr);
    guard.inHandshake = false;
    const auto life = std::make_shared<jlh::auth::ConnLife>();
    const auto token = ac.admit(*ok, life);  // a control login takes over here
    if (!token) return;
    if (ok->channel == jlh::auth::Channel::Clipboard || ok->channel == jlh::auth::Channel::File) {
        // H5: served on their own; they never open input claims (no owner).
        ++st.controlConnections;
        guard.established = true;
        serveSideChannel(st, ac, *ok, life, *token, c, peer);
        return;
    }
    const jlh::HeldInput::Owner owner = *token;
    st.claims.openAs(owner);
    guard.owner = owner;
    // 2026-11-30: a control login starts without MR02 capture times, even
    // in a session generation an earlier connection asked for them in,
    // until its own VIDEO_CONFIG asks.
    // H7b r1 (review of #106, item 2): and its input waits, in follow mode,
    // for a frame shown on this connection (the session's viewer as its
    // VIDEO_CONFIG says; a new session as an older viewer until then).
    // Review of #106 r2 (item 1): a control login only (a ping line sends
    // no FRAME_SHOWN), and the gate keeps this connection's token: only
    // FRAME_SHOWN on it, for a frame sent from now on, counts.
    const bool isControl = ok->channel == jlh::auth::Channel::Control;
    if (const auto gen = st.broker->announcedGeneration(owner)) {
        st.captureTimeOptIn.note(*gen, false);
        if (isControl) jlh::desktopgate::viewerLogin(*gen, owner);
    }
    const char* role = jlh::auth::channelName(ok->channel);
    ++st.controlConnections;
    guard.established = true;
    logf("control.open peer=%s channel=%s auth=password session=%s", peer.c_str(), role,
         isControl ? jlh::auth::hex(ok->sessionId).c_str() : "-");

    jlh::Mrc1Header hdr;
    std::vector<uint8_t> payload;
    bool first = true;
    bool hostInfoLogged = false, inputSeen = false, droppedLogged = false, upPending = false;
    std::optional<jlh::InputEvent> pendingSync;  // a POINTER_SYNC waiting for its button
    // r10 (Pepper's review of f919167, item 1): the connection is read in
    // short slices (control_read.hpp), and reading stops as soon as it
    // loses ownership for going quiet (InputClaims::expire, run by
    // inputRetryLoop): it is closed then, its slot comes back, and nothing
    // it sends afterwards is read. Not only at its next frame, which a hung
    // viewer never sends. H3: also as soon as the broker voided it.
    const auto stopReading = [&] {
        return life->revoked() || jlh::stopLiveRead(st.running.load(), st.claims, owner);
    };
    // A pong or a VIDEO_CONFIG reply. A control line voided by a takeover is
    // kept for its REPLACED notice; anything else refused is reset.
    const auto reply = [&](const char* kind, const std::vector<uint8_t>& framed) {
        return ac.sendCheckedFramed(life.get(), kind, framed, -1, isControl) == jlh::auth::CheckedSend::Sent;
    };
    for (;;) {
        const jlh::ReadResult rr = jlh::readMrc1FrameUntil(c, hdr, payload, jlh::kReadSliceMs, stopReading);
        if (rr == jlh::ReadResult::Stopped && st.running && !life->revoked()) {
            logf("control.silenced_closed peer=%s channel=%s reason=liveness_timeout", peer.c_str(), role);
            goto done;
        }
        if (rr != jlh::ReadResult::Ok) break;
        // H3 (the Mac serveAdmitted): nothing a voided connection read is
        // acted on, a blocked peer is reset, and a channel takes only the
        // messages it authenticated for.
        if (!ac.admitMessage(*ok, *life, hdr.type, first)) break;
        // r11 (InputClaims::heard, Pepper's review of 5880264, item 1): a
        // ping after the first frame is a liveness ping.
        const jlh::InputClaims::Heard heard = st.claims.heard(owner, hdr, msSinceStart());
        first = false;
        // H3: input and VIDEO_CONFIG only on the control channel.
        switch (hdr.type) {
        case jlh::kMsgPing:
            if (!jlh::isValidPing(hdr)) break;  // like the Mac host: no reply to other sizes
            ++st.pings;
            // r9 (InputClaims): a ping after the first frame is the viewer
            // UI's liveness signal; the first one arms this connection (r11:
            // nothing else does). One that lost ownership for going quiet is
            // closed, with no pong.
            if (heard.silenced) {
                logf("control.silenced_closed peer=%s channel=%s", peer.c_str(), role);
                goto done;
            }
            if (heard.armed)
                logf("input.liveness peer=%s channel=%s timeout_ms=%lld from=ping input_seen=%s", peer.c_str(), role,
                     (long long)jlh::kLivenessTimeoutMs, inputSeen ? "yes" : "no");
            if (!reply("ping", jlh::mrc1Frame(jlh::kMsgPong, payload))) goto done;
            break;
        case jlh::kMsgVideoConfig: {
            if (!isControl) break;
            // H4: flag 0x80 tells the viewer it may ask for audio (0x45).
            // H6: flags 0x20 (NACK) and 0x40 (ABR) unless turned off.
            const auto d = jlh::decideVideoConfig(payload.data(), payload.size(), st.bitrateMbps.load(),
                                                  st.streamW.load(), st.streamH.load(), st.opt.audio, st.opt.nack,
                                                  st.opt.abr);
            if (d.accepted && d.bitrateChanged) st.bitrateMbps = d.bitrateMbps;
            // HOST_INFO rides behind the ACK, in the same send, only when this
            // VIDEO_CONFIG said the viewer reads it (host_protocol.hpp says
            // why): an older viewer gets the ACK alone, as from H1.
            const int monitors = std::clamp(GetSystemMetrics(SM_CMONITORS), 0, 255);
            const auto out = jlh::videoConfigReply(
                d, jlh::hostInfoPayload(jlh::kPlatformWindows, hostCaps(), uint8_t(monitors), JERISLINK_VERSION_STRING));
            if (!reply("video_config", out)) goto done;
            // 2026-11-30: MR02 capture times (caps 0x10) for the session this
            // connection announces, never one that took over meanwhile.
            // H7b r1 (review of #106, item 2): whether this viewer sends
            // FRAME_SHOWN (caps 0x20, read only when HOST_INFO said 0x40).
            bool captureTime = false, frameShown = false;
            std::optional<uint64_t> configGen;
            if (d.accepted) {
                if ((configGen = st.broker->announcedGeneration(owner))) {
                    st.captureTimeOptIn.note(*configGen, d.captureTime);
                    captureTime = d.captureTime;
                    frameShown = d.frameShown && (hostCaps() & jlh::kHostCapFrameShown) != 0;
                    if (isControl) jlh::desktopgate::viewerShowsFrames(*configGen, owner, frameShown);
                }
            }
            // #107 hand test (2026-12-14): the caps byte as the viewer sent it,
            // and the session it applied to ("none" when this connection no
            // longer announces one, "-" when refused), so a log says which
            // viewer was on the other end.
            const std::string configGenText =
                !d.accepted ? std::string("-") : configGen ? std::to_string(*configGen) : std::string("none");
            logf("video.config peer=%s status=%u codec=h264 bitrate_mbps=%d flags=0x%02x size=%dx%d host_info=%s "
                 "capture_time=%s frame_shown=%s viewer_caps=0x%02x gen=%s",
                 peer.c_str(), unsigned(d.ack[1]), d.bitrateMbps, unsigned(d.ack[3]), st.streamW.load(),
                 st.streamH.load(), d.hostInfo ? "sent" : "not_asked", captureTime ? "on" : "off",
                 frameShown ? "on" : "off", unsigned(d.viewerCaps), configGenText.c_str());
            // The follow-mode gate keeps a viewer's input off the lock, sign-in
            // and UAC screens until it proves it showed a frame of them
            // (FRAME_SHOWN, H7b). A viewer from before H7b cannot, so say so
            // here, once per VIDEO_CONFIG, rather than leave only
            // gate_refused counts behind.
            if (configGen && !d.frameShown && (hostCaps() & jlh::kHostCapFrameShown) != 0)
                logf("desktop.gate viewer_no_frame_shown gen=%llu peer=%s viewer_caps=0x%02x: this viewer does not "
                     "send FRAME_SHOWN (caps 0x20), so its input stays off on the lock, sign-in and UAC screens; a "
                     "viewer from H7b on can",
                     (unsigned long long)*configGen, peer.c_str(), unsigned(d.viewerCaps));
            if (d.hostInfo && !hostInfoLogged) {
                hostInfoLogged = true;
                logf("host.info peer=%s platform=windows caps=0x%02x monitors=%d version=%s", peer.c_str(),
                     unsigned(hostCaps()), monitors, JERISLINK_VERSION_STRING);
            }
            // r11 (Pepper's review of 5880264, item 1): asking for HOST_INFO
            // no longer arms the connection (r10 did): H2 r1 to r8 viewers
            // ask and never ping. Only a liveness ping does (above).
            break;
        }
        case jlh::kMsgFrameShown: {
            // H7b r1 (review of #106, item 2): the viewer presented frame
            // `fid` (MRC1 0x28, 8 bytes). Not input: it neither arms nor
            // takes ownership, and is never injected. It reaches the gate
            // after every key and click this connection sent before it (one
            // TCP stream), so those were refused if they came before the
            // proof. For the session this connection announces only.
            if (!isControl) break;
            const auto fid = jlh::frameShownId(payload.data(), payload.size());
            if (!fid) break;
            if (const auto gen = st.broker->announcedGeneration(owner))
                jlh::desktopgate::frameShown(*gen, owner, *fid);
            break;
        }
        case jlh::kMsgKey:
        case jlh::kMsgMouseMoveRel:
        case jlh::kMsgMouseButton:
        case jlh::kMsgMouseScroll:
        case jlh::kMsgMouseMoveAbs:
        case jlh::kMsgMouseMoveNorm:
        case jlh::kMsgMouseButtonExt:
        case jlh::kMsgPointerSync:
        case jlh::kMsgForceQuitOpen: {
            if (!isControl) break;
            const auto e = jlh::decodeInput(hdr, payload.data());
            if (!e) {
                ++st.inputMalformed;  // wrong length or button: dropped whole, like the Mac host
                break;
            }
            if (!inputSeen) {
                inputSeen = true;
                // r11: liveness=on: this connection pinged before its first
                // input (this viewer always does with a Windows host).
                logf("input.open peer=%s channel=%s liveness=%s", peer.c_str(), role,
                     st.claims.armed(owner) ? "on" : "off");
            }
            // r8 (InputClaims): only the input owner's frames go in. This
            // connection's first input makes it the owner when it opened
            // after every owner before it; the old owner's claims end first,
            // and its frames are dropped from then on. Admission, takeover
            // and injection are one step under the claims lock (Pepper's
            // review of 6175b5e, item 3). What was typed is never logged;
            // only counts, in the stats line.
            // r9: an owner that went quiet is closed; while an up is owed
            // only ups go in; a POINTER_SYNC names the owner's MRM1 socket.
            // H3: the epoch is asked again under the claims lock, which a
            // void takes (SessionBroker::onVoid, InputClaims::retire): a
            // frame read before a takeover goes in before the new viewer's
            // AUTH_OK, or not at all (the Mac r11 whileLive rule).
            const auto f = st.claims.frameIfLive(
                owner, peerAddr, *e, [&] { return !life->revoked(); },
                [&](jlh::HeldInput& held) {
                    return jlh::stepInput(
                        pendingSync, *e,
                        [&](const jlh::InputEvent& s, const jlh::InputEvent* button) {
                            return applyPointerSync(st, peerAddr, s, button, owner, held);
                        },
                        [&](const jlh::InputEvent& ev) { return st.input.apply(ev, owner, held); });
                },
                upKey, upButton);
            if (f.revoked) {
                ++st.inputDropped;
                logf("input.dropped peer=%s channel=%s reason=voided; connection closing", peer.c_str(), role);
                goto done;
            }
            if (f.tookOver) {
                st.inputTakeovers += f.replaced;
                logf("input.owner peer=%s channel=%s replaced=%zu released=%zu still_held=%s", peer.c_str(), role,
                     f.replaced, f.released, st.claims.anyHeld() ? "yes" : "no");
            }
            if (f.silenced) {
                ++st.inputDropped;
                logf("control.silenced_closed peer=%s channel=%s", peer.c_str(), role);
                goto done;
            }
            if (!f.admitted) {
                ++st.inputDropped;
                if (!droppedLogged) {
                    droppedLogged = true;
                    logf("input.dropped peer=%s channel=%s reason=not_owner", peer.c_str(), role);
                }
                break;
            }
            if (f.blocked) {
                // Never kept: a POINTER_SYNC waiting for its button goes too.
                pendingSync.reset();
                ++st.inputUpPending;
                if (!upPending) {
                    upPending = true;
                    logf("input.dropped peer=%s channel=%s reason=up_pending", peer.c_str(), role);
                }
                break;
            }
            upPending = false;
            if (e->kind == jlh::InputEvent::Kind::TaskManager)
                logf("input.task_manager peer=%s sent=%s err=%lu", peer.c_str(), f.injected ? "yes" : "no",
                     f.injected ? 0ul : st.input.lastError());
            break;
        }
        default:
            break;  // anything else: ignored, as the Mac does
        }
    }
done:
    {
        // This connection went away: nothing it pressed stays down on this
        // PC (Pepper's H2 review, item 2). It lets go of its own claims only
        // (review of f97ad11, item 1); a replaced connection has none left.
        // An up Windows refused earlier is tried again.
        const size_t n = st.claims.close(owner, upKey, upButton);
        guard.claimsClosed = true;
        if (inputSeen || n)
            logf("input.released peer=%s channel=%s released=%zu still_held=%s", peer.c_str(), role, n,
                 st.claims.anyHeld() ? "yes" : "no");
    }
    // REPLACED for a control line a newer login took over; then it leaves
    // the broker.
    const auto why = life->kickReason();
    ac.finish(*ok, *token, *life);
    logf("control.closed peer=%s channel=%s reason=%s", peer.c_str(), role,
         why ? jlh::auth::closeReasonName(*why) : "closed");
}

void controlListener(State& st, SOCKET ls) {
    while (st.running) {
        sockaddr_in from{};
        int len = sizeof(from);
        SOCKET c = accept(ls, reinterpret_cast<sockaddr*>(&from), &len);
        if (c == INVALID_SOCKET) {
            if (!st.running) break;
            continue;
        }
        // H3 r2 (Pepper's review r1, item 1): an address the guard refuses
        // (blacklist, whitelist, its wait, the host-wide wait, a lockdown)
        // is answered and closed here, before a worker or a place; the
        // rest take a place, with handshakes capped in all and per address
        // (the AUTH timeout, 5 s, bounds each, and counts as a failure).
        const std::string peer = ipString(from.sin_addr);
        const uint32_t source = uint32_t(from.sin_addr.s_addr);
        if (jlh::auth::acceptStep(*st.auth, st.controlSlots, c, peer, source) != jlh::auth::AcceptVerdict::Serve) {
            closesocket(c);
            continue;
        }
        try {
            std::thread(serveControl, std::ref(st), c, peer, source).detach();
        } catch (const std::exception&) {
            logf("control.rejected peer=%s reason=no_thread", peer.c_str());
            closesocket(c);
            st.controlSlots.release(source, true);
        }
    }
}

// --------------------------------------------------------------------- MRM1

// The viewer the UDP paths serve (SessionBroker::current), looked up again
// only when the broker's generation moved: one atomic load per datagram
// while it holds.
struct SessionView {
    uint64_t gen = UINT64_MAX;  // never a real generation: the first look fetches
    std::shared_ptr<const jlh::auth::UdpSession> s;  // nullptr: no viewer
    in_addr addr{};

    void refresh(jlh::auth::SessionBroker& b) {
        const uint64_t g = b.generation();
        if (g == gen) return;
        s = b.current();
        gen = s ? s->generation : g;
        addr = in_addr{};
        if (s && !parseIpv4(s->peerIp, addr)) s.reset();
    }
};

// One datagram to `to`, sealed with the session's h2v tag (flag 0x80 on
// byte 4, 8 bytes appended). Failed: not sent (no taggers, too long, or the
// socket refused it). H3 r2: callers send under the broker's send gate
// (SessionBroker::sendIfCurrent), so no datagram goes out under a session
// that was voided before it started. H3 r3 (Pepper's review r2): the socket
// is non-blocking, so nothing waits in the kernel under the gate; with the
// send buffer full the datagram is dropped (Dropped, *err the socket
// error), never retried. Callers log drops after the gate (SendDropLog).
jlh::auth::DatagramSend sendSealed(SOCKET s, const jlh::auth::UdpSession& sess, const uint8_t* p, size_t n,
                                   const sockaddr_in& to, int* err = nullptr) {
    if (!sess.tags) return jlh::auth::DatagramSend::Failed;
    uint8_t out[2048];
    if (n + jlh::auth::kTagBytes > sizeof(out)) return jlh::auth::DatagramSend::Failed;
    const size_t m = sess.tags->seal(p, n, out);
    if (!m) return jlh::auth::DatagramSend::Failed;
    return jlh::auth::sendDatagramNow(s, out, m, reinterpret_cast<const sockaddr*>(&to), int(sizeof(to)), err);
}

// H3 (the Mac MouseMoveUDPServer, PR-C): a datagram counts only when it
// comes from the session's viewer address with a good v2h tag; then the tag
// comes off and the datagram is checked for format and against a 64-packet
// anti-replay window, fresh for each session generation (a new AUTH). Only
// after all three does anything move: the pointer, the socket, keyframe
// requests, pongs. A forged, replayed or malformed datagram changes nothing
// and is never answered (bad tags: one log line per 10 s, BadTagLog).
// A port change within one generation (NAT rebinding) keeps the window, so
// a recorded datagram cannot be replayed from another port.
void mrm1Listener(State& st, SOCKET u) {
    uint8_t b[2048];
    uint64_t lastLoggedKfr = 0, nacksLogged = 0;
    SessionView sv;
    uint64_t windowGen = 0;  // the generation `window` belongs to (0: none yet)
    jlh::auth::SeqReplayWindow window;
    while (st.running) {
        // H3 r3: the socket is non-blocking (pongs and the cursor go out of
        // it under the send gate), so wait for a datagram in slices.
        const int ready = jlh::auth::waitSocket(u, false, 200);
        if (ready < 0) Sleep(10);
        if (ready != 1) continue;
        sockaddr_in from{};
        int len = sizeof(from);
        int n = recvfrom(u, reinterpret_cast<char*>(b), sizeof(b), 0, reinterpret_cast<sockaddr*>(&from), &len);
        if (n <= 0) continue;
        sv.refresh(*st.broker);
        if (!sv.s) {
            ++st.udpNoSession;
            continue;
        }
        if (from.sin_addr.s_addr != sv.addr.s_addr) {
            ++st.udpRejected;
            continue;
        }
        const std::string& peer = sv.s->peerIp;
        if (!sv.s->tags || !sv.s->tags->verify(b, size_t(n))) {
            st.mrm1BadTag->drop(peer, sv.s->tags ? jlh::auth::badTagReason(b, size_t(n)) : "no_taggers");
            continue;
        }
        n -= int(jlh::auth::kTagBytes);
        b[jlh::auth::kUdpVersionByte] &= uint8_t(~jlh::auth::kUdpTagFlag);
        const bool newGen = sv.s->generation != windowGen;
        const auto m = jlh::parseMrm1(b, size_t(n));
        if (!m) {
            // Malformed (H4: a 0x45 of the wrong size, or asking for audio
            // to port 0, too). H6: a 0x41 NACK or 0x42 report the Mac would
            // not take (MRM1Packet), as well; those are counted on their own
            // too (stats.net nack_rejected, abr_reports_rejected).
            ++st.udpBad;
            if (n >= 6 && std::memcmp(b, "MRM1", 4) == 0) {
                if (b[5] == jlh::kMrm1Nack) ++st.nackRejected;
                else if (b[5] == jlh::kMrm1ReceiverReport) ++st.abrReportsRejected;
            }
            continue;
        }
        jlh::auth::SeqReplayWindow w = newGen ? jlh::auth::SeqReplayWindow{} : window;
        switch (w.check(m->seq)) {
        case jlh::auth::SeqReplayWindow::Verdict::Newest:
            break;
        case jlh::auth::SeqReplayWindow::Verdict::Late:
            w.mark(m->seq);
            if (m->type == jlh::kMrm1Pointer || m->type == jlh::kMrm1AudioRequest) {
                // A move sets the pointer, an audio request the audio
                // state (H4, as the Mac): only the newest counts.
                window = w;
                ++st.udpStale;
                continue;
            }
            ++st.udpLateOk;
            break;
        case jlh::auth::SeqReplayWindow::Verdict::Duplicate:
            ++st.udpReplay;
            continue;
        case jlh::auth::SeqReplayWindow::Verdict::TooOld:
            ++st.udpStale;
            continue;
        }
        // Accepted: now the state moves.
        window = w;
        if (newGen) {
            windowGen = sv.s->generation;
            logf("mrm1.session gen=%llu peer=%s:%u", (unsigned long long)windowGen, peer.c_str(),
                 unsigned(ntohs(from.sin_port)));
        }
        bool newSocket;
        {
            std::lock_guard<std::mutex> g(st.pointerMutex);
            newSocket = st.pointer.note(from.sin_addr.s_addr, ntohs(from.sin_port), msSinceStart());
        }
        if (newSocket && !newGen) {
            // Another viewer socket than the last one heard. Pointer order
            // is that socket's own and is kept across the switch
            // (Mrm1Session, Pepper's review of f97ad11, item 3). r10
            // (Pepper's review of f919167, item 3): the cursor shape does
            // not follow it; it goes where InputClaims takes moves from
            // (cursorLoop).
            logf("mrm1.socket peer=%s:%u gen=%llu", peer.c_str(), unsigned(ntohs(from.sin_port)),
                 (unsigned long long)windowGen);
        }
        if (m->type == jlh::kMrm1Pointer) {
            // r9 (InputClaims::udpMove, Pepper's review of 0d74abe, item 2):
            // only from the input owner's own MRM1 socket, the one its
            // POINTER_SYNC named, and not while an up is owed. Then only the
            // newest move counts; a late datagram, or one older than the
            // last POINTER_SYNC, is dropped. r14 (Pepper's review of
            // 524e4d1): a 0.4.x owner names none, so none of its UDP moves
            // goes in (LegacyOff); it runs with --mouse-move-transport tcp.
            const auto r = st.claims.udpMove(from.sin_addr.s_addr, ntohs(from.sin_port), [&] {
                std::lock_guard<std::mutex> g(st.pointerMutex);
                if (!st.pointer.takePointer(m->seq)) return false;
                st.input.moveNormalized(m->nx, m->ny);
                return true;
            });
            switch (r) {
            case jlh::InputClaims::Udp::Moved: ++st.pointerUdp; break;
            case jlh::InputClaims::Udp::Stale: ++st.pointerUdpStale; break;
            case jlh::InputClaims::Udp::NotOwner: ++st.pointerUdpNotOwner; break;
            case jlh::InputClaims::Udp::UpPending: ++st.pointerUdpUpPending; break;
            case jlh::InputClaims::Udp::LegacyOff: {
                // r14: the owner never sent a POINTER_SYNC (0.4.x without
                // --mouse-move-transport tcp).
                const uint64_t k = ++st.pointerUdpLegacyOff;
                if (k <= 3 || k % 500 == 0)
                    logf("mrm1.legacy_off peer=%s:%u total=%llu", peer.c_str(), unsigned(ntohs(from.sin_port)),
                         (unsigned long long)k);
                break;
            }
            }
        } else if (m->type == jlh::kMrm1KeyframeRequest) {
            st.keyframeRequested = true;
            const uint64_t k = ++st.keyframeRequests;
            if (k <= 3 || k - lastLoggedKfr >= 50) {
                logf("mrm1.keyframe_request seq=%u total=%llu", m->seq, (unsigned long long)k);
                lastLoggedKfr = k;
            }
        } else if (m->type == jlh::kMrm1Ping) {
            // The Mac r9: a blocked viewer (or a journal lockdown) gets no
            // pong. The pong goes only while the session it came in is
            // still the current one, sealed with its key (H3 r2: checked
            // and sent under the broker's send gate).
            if (st.guard->inputRefusal(peer)) {
                ++st.pongDrops;
                continue;
            }
            const auto pong = jlh::mrm1Pong(b, size_t(n));
            auto sent = jlh::auth::DatagramSend::Failed;
            int err = 0;
            if (!st.broker->sendIfCurrent(sv.s->generation,
                                          [&] { sent = sendSealed(u, *sv.s, pong.data(), pong.size(), from, &err); }) ||
                sent != jlh::auth::DatagramSend::Sent) {
                ++st.pongDrops;
                if (sent == jlh::auth::DatagramSend::Dropped) st.sendDrops->drop("pong", err);
            } else {
                // H6 r2: the viewer's rtt_ms (0x42) is kept up; ABR's
                // RttTrend takes it as evidence only while this goes on.
                st.abr->notePing(sv.s->generation, uint64_t(msSinceStart()));
            }
        } else if (m->type == jlh::kMrm1Nack) {
            // H6 (the Mac UDPFrameSender.handleNack): the packets asked for
            // go again (flag 0x04) from the cache of this session, paced
            // with the frames. Not to a blocked viewer (the Mac's
            // streamOpen gate). A frame no longer cached, or a repair over
            // the 20 % budget, asks the encoder for a keyframe instead.
            size_t packets = 0;
            const bool held = st.guard->inputRefusal(peer).has_value();
            const auto r = st.netq->onNack(sv.s->generation, m->nackFrameId, m->nackRanges, uint64_t(usSinceStart()),
                                           held, &packets);
            const bool fallback = r == jlh::netq::NackResult::Miss || r == jlh::netq::NackResult::OverBudget ||
                                  r == jlh::netq::NackResult::QueueFull;
            uint64_t k = 0;
            if (fallback) {
                st.keyframeRequested = true;
                k = ++st.nackKeyframes;
            }
            if (++nacksLogged <= 3 || nacksLogged % 500 == 0 || (fallback && (k <= 3 || k % 50 == 0)))
                logf("mrm1.nack frame=%llu ranges=%zu result=%s packets=%zu nacks=%llu keyframe_fallbacks=%llu",
                     (unsigned long long)m->nackFrameId, m->nackRanges.size(), jlh::netq::nackResultName(r), packets,
                     (unsigned long long)nacksLogged, (unsigned long long)st.nackKeyframes.load());
        } else if (m->type == jlh::kMrm1ReceiverReport) {
            // H6 (the Mac AbrHost.onReport): the viewer's loss and delay
            // slope, with the sender's own cadence and repair budget, move
            // the bitrate; the encode thread applies it on its next frame.
            if (!st.opt.abr) {
                ++st.abrReportsIgnored;
                continue;
            }
            const auto win = st.netq->abrWindow();
            jl::AbrChange change, reset;
            bool sessionReset = false;
            const bool changed =
                st.abr->onReport(sv.s->generation, m->report, win.overBudgetTotal, win.queueMax, win.sendSlope,
                                 uint64_t(msSinceStart()), change, &sessionReset, &reset);
            if (sessionReset)
                logf("abr.change from=%ukbps to=%ukbps reason=%s gen=%llu", unsigned(reset.fromKbps),
                     unsigned(reset.toKbps), reset.reason.c_str(), (unsigned long long)sv.s->generation);
            if (changed) {
                char slope[32] = "na";
                if (m->report.slopeValid) std::snprintf(slope, sizeof(slope), "%.1fms", double(m->report.slope01Ms) / 10.0);
                logf("abr.change from=%ukbps to=%ukbps reason=%s expected=%u lost_raw=%u lost_after_nack=%u slope=%s",
                     unsigned(change.fromKbps), unsigned(change.toKbps), change.reason.c_str(),
                     unsigned(m->report.expected), unsigned(m->report.lostRaw), unsigned(m->report.lostAfterNack), slope);
            }
        } else if (m->type == jlh::kMrm1AudioRequest) {
            // H4 (the Mac AudioStreamer): the request belongs to the session
            // it came in; the audio thread sends to this viewer's address
            // and the port it names, until it says stop, stops repeating
            // it for 10 s, or the session moves (RequestState).
            // Pepper's H4 review, item 2: this is the pointer's thread, so
            // it only counts. The audio thread writes the lines
            // (RequestLog, one a second at most); with --no-audio there is
            // no audio thread and the stats line's audio_ignored counts
            // them.
            const uint64_t k = ++st.audioRequests;
            if (!st.opt.audio) {
                ++st.audioIgnored;
                continue;
            }
            std::lock_guard<std::mutex> g(st.audioMutex);
            const auto noted = st.audioRequest.note(m->audioFlags, m->audioPort, sv.s->generation, msSinceStart());
            // Every viewer that asks asks for Opus; s16 PCM (MRA1 v1, the
            // Mac's A1) is not sent from here.
            if (noted == jlh::audio::RequestState::Noted::NotOpus) ++st.audioIgnored;
            st.audioRequestLog.note(noted, from.sin_addr.s_addr, m->audioFlags, m->audioPort, sv.s->generation, k);
        }
    }
}

// r8 (Pepper's review of 6175b5e, item 4): an up Windows did not take (on a
// takeover, a close, the owner's own up, Task Manager) stays recorded with
// no owner, and is sent again every kUpRetryMs until Windows takes it.
// What a connection still holds is not touched: nothing is let go for
// being still.
// r9 (Pepper's review of 0d74abe, item 1): an owner whose liveness pings
// stopped for more than kLivenessTimeoutMs (host_protocol.hpp) loses
// ownership here, and what it holds is let go (InputClaims::expire). One
// that never pinged (an older viewer) is not touched.
// r10 (Pepper's review of f919167, item 1): the expired connection's reader
// stops within kReadSliceMs and closes it, giving its slot back
// (serveControl). r11: only a connection that sent a liveness ping counts
// (InputClaims::heard); asking for HOST_INFO no longer does.
void inputRetryLoop(State& st) {
    auto upKey = [&st](uint16_t v) { return st.input.upKey(v); };
    auto upButton = [&st](uint8_t b) { return st.input.upButton(b); };
    while (st.running) {
        Sleep(kUpRetryMs);
        const auto x = st.claims.expire(msSinceStart(), jlh::kLivenessTimeoutMs, upKey, upButton);
        if (x.owner) {
            ++st.inputSilenced;
            logf("input.owner_silent owner=%llu silent_ms=%lld released=%zu still_held=%s",
                 (unsigned long long)x.owner, (long long)x.silentMs, x.released, st.claims.anyHeld() ? "yes" : "no");
        }
        const size_t n = st.claims.retry(upKey, upButton);
        if (n) {
            st.inputUpRetried += n;
            logf("input.up_retried released=%zu still_held=%s", n, st.claims.anyHeld() ? "yes" : "no");
        }
    }
}

// ------------------------------------------------------------------- cursor

// Sends the cursor shape (MRM1 0x31) while a viewer is present: on a change
// at once, otherwise once a second so a lost datagram is repaired. Each
// destination's seq starts from the tick count, so a viewer that outlives a
// host restart does not take the new packets for old ones.
// r10 (Pepper's review of f919167, item 3): the destination is the viewer
// socket the host takes pointer moves from (InputClaims::cursorPeer: the
// socket the owner named in its POINTER_SYNC), never the socket heard from
// last, so a replaced viewer's late datagram cannot take the cursor shape
// from the new owner. None (r14: a 0.4.x owner, or no owner): nothing is
// sent.
// H3: only while there is a session, only to its viewer's address, sealed
// with its key; a new session starts the seq again.
void cursorLoop(State& st) {
    uint64_t gen = 0, sessionGen = 0;
    uint32_t seq = 0;
    bool haveShape = false;
    jlh::CursorShape last = jlh::CursorShape::Arrow;
    auto lastSent = Clock::now();
    uint64_t changesLogged = 0;
    SessionView sv;
    while (st.running) {
        Sleep(kCursorPollMs);
        sv.refresh(*st.broker);
        if (!sv.s) continue;
        const jlh::InputClaims::CursorPeer to = st.claims.cursorPeer();
        if (!to.named || to.ip != sv.addr.s_addr) continue;
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_addr.s_addr = to.ip;  // as recvfrom gave it: network order
        peer.sin_port = htons(to.port);
        if (to.gen != gen || sv.s->generation != sessionGen) {
            gen = to.gen;
            sessionGen = sv.s->generation;
            seq = uint32_t(GetTickCount64());
            haveShape = false;
        }
        const jlh::CursorShape shape = jlh::currentCursorShape();
        const auto now = Clock::now();
        const bool changed = !haveShape || shape != last;
        if (!changed && now - lastSent < std::chrono::milliseconds(kCursorResendMs)) continue;
        const auto pkt = jlh::mrm1Cursor(seq++, shape);
        auto sent = jlh::auth::DatagramSend::Failed;
        int err = 0;
        if (!st.broker->sendIfCurrent(
                sv.s->generation, [&] { sent = sendSealed(st.mrm1Sock, *sv.s, pkt.data(), pkt.size(), peer, &err); }))
            continue;  // the session moved: the next poll starts over for the new one
        if (sent == jlh::auth::DatagramSend::Sent) {
            ++st.cursorSent;
        } else {
            ++st.cursorSendFail;
            if (sent == jlh::auth::DatagramSend::Dropped) st.sendDrops->drop("cursor", err);
        }
        if (changed && haveShape) {
            ++st.cursorChanges;
            if (changesLogged < 20) {
                ++changesLogged;
                logf("cursor.shape code=%u", unsigned(shape));
            }
        }
        last = shape;
        haveShape = true;
        lastSent = now;
    }
}

// -------------------------------------------------------------------- audio

// H4: COM (MTA) and MMCSS "Audio" for the thread a LoopbackSource runs on.
struct AudioThreadScope {
    bool com = false;
    HANDLE mmcss = nullptr;
    AudioThreadScope() {
        com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        DWORD index = 0;
        mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &index);
    }
    ~AudioThreadScope() {
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        if (com) CoUninitialize();
    }
    AudioThreadScope(const AudioThreadScope&) = delete;
    AudioThreadScope& operator=(const AudioThreadScope&) = delete;
};

// H4: the audio thread's few-ms wait: a high-resolution waitable timer
// where Windows has one (10 1803 and later), else Sleep, whose default
// 15.6 ms tick only makes packets leave two at a time (the loopback buffer
// holds 200 ms, so nothing is lost).
class AudioTick {
public:
    AudioTick()
        : timer_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)) {}
    ~AudioTick() {
        if (timer_) CloseHandle(timer_);
    }
    AudioTick(const AudioTick&) = delete;
    AudioTick& operator=(const AudioTick&) = delete;
    bool highRes() const { return timer_ != nullptr; }
    void wait(int ms) {
        if (timer_) {
            LARGE_INTEGER due;
            due.QuadPart = -int64_t(ms) * 10'000;  // relative, 100 ns units
            if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE) &&
                WaitForSingleObject(timer_, 1000) == WAIT_OBJECT_0)
                return;
        }
        Sleep(DWORD(ms));
    }

private:
    HANDLE timer_;
};

void logString(const std::string& s) { logf("%s", s.c_str()); }

// H4 (design doc §3, the Mac AudioStreamer): the audio thread. Idle, with
// nothing captured and no device held, until the session's viewer asks
// (MRM1 0x45, noted by mrm1Listener). Then every ~5 ms it reads what
// loopback has (LoopbackSource::pump: the default output device, followed
// across switches, or silence with none), encodes 10 ms Opus packets
// (Pipeline) and sends each as MRA1 v2, sealed with the session's key, from
// the video socket to the viewer's address and the port its request named,
// under the broker's send gate (nothing goes to a voided session). The
// request ending (the viewer's stop, 10 s without a repeat, another
// session) lets the device go. One sequence for the host's life, from the
// tick count (a viewer that outlives a host restart resyncs on the jump);
// each start, destination and device change carries the restart flag.
void audioLoop(State& st) {
    AudioThreadScope scope;
    jlh::audio::LoopbackSource src(logString);
    jlh::audio::Pipeline pipe;
    std::string err;
    if (!src.init(err) || !pipe.open(err)) {
        logf("audio.init FAIL %s; no sound is sent", err.c_str());
        return;
    }
    pipe.setFirstSeq(uint32_t(GetTickCount64()));
    AudioTick tick;
    logf("audio.ready codec=opus rate=%d channels=%d frames=%d kbps=%d mmcss=%s timer=%s", jlh::audio::kSampleRate,
         jlh::audio::kChannels, jlh::audio::kFramesPerPacket, jlh::audio::kOpusBitrate / 1000,
         scope.mmcss ? "yes" : "no", tick.highRes() ? "high_res" : "sleep");
    SessionView sv;
    bool on = false;
    uint64_t gen = 0;
    uint16_t port = 0;
    sockaddr_in to{};
    uint64_t startPackets = 0;
    jlh::audio::StreamLog streamLog;
    auto levelsAt = Clock::now();
    const auto send = [&](const uint8_t* p, size_t n) {
        auto sent = jlh::auth::DatagramSend::Failed;
        int e = 0;
        if (!st.broker->sendIfCurrent(gen, [&] { sent = sendSealed(st.videoSock, *sv.s, p, n, to, &e); })) {
            ++st.audioSessionDrops;  // the session moved: the next poll stops
            return;
        }
        if (sent == jlh::auth::DatagramSend::Sent) {
            ++st.audioPackets;
        } else {
            ++st.audioSendFail;
            if (sent == jlh::auth::DatagramSend::Dropped) st.sendDrops->drop("audio", e);
        }
    };
    const jlh::audio::LoopbackSource::Sink sink = [&](const int16_t* pcm, size_t frames, uint64_t us, bool disc) {
        pipe.push(pcm, frames, us, disc, send);
    };
    while (st.running) {
        jlh::audio::RequestState::Want w;
        jlh::audio::RequestLog::Line req;
        bool reqLine;
        {
            std::lock_guard<std::mutex> g(st.audioMutex);
            w = st.audioRequest.poll(msSinceStart(), st.broker->generation());
            reqLine = st.audioRequestLog.take(msSinceStart(), req);
        }
        if (reqLine) {
            // The MRM1 thread's requests since the last line (Pepper's H4
            // review, item 2): written here, outside the lock.
            in_addr peer{};
            peer.s_addr = req.peer;
            logf("audio.request start=%llu moved=%llu stop=%llu not_opus=%llu last=%s peer=%s port=%u gen=%llu "
                 "flags=0x%02x total=%llu ignored_total=%llu",
                 (unsigned long long)req.started, (unsigned long long)req.moved, (unsigned long long)req.stopped,
                 (unsigned long long)req.notOpus, jlh::audio::notedName(req.last), ipString(peer).c_str(),
                 unsigned(req.port), (unsigned long long)req.gen, unsigned(req.flags), (unsigned long long)req.total,
                 (unsigned long long)st.audioIgnored.load());
        }
        jlh::audio::StreamLog::Folded folded;
        if (streamLog.take(msSinceStart(), folded)) {
            logf("audio.folded start=%llu moved=%llu stop=%llu last=%s now=%s port=%u gen=%llu packets=%llu",
                 (unsigned long long)folded.starts, (unsigned long long)folded.moves,
                 (unsigned long long)folded.stops, jlh::audio::streamKindName(folded.last), on ? "on" : "off",
                 unsigned(port), (unsigned long long)gen, (unsigned long long)pipe.packets());
        }
        if (w.on) {
            sv.refresh(*st.broker);
            if (!sv.s || sv.s->generation != w.gen) {
                w.on = false;
                w.why = jlh::audio::RequestState::Off::Session;
            }
        }
        if (!w.on) {
            if (on) {
                on = false;
                src.stop();
                if (streamLog.note(jlh::audio::StreamLog::Kind::Stop, msSinceStart())) {
                    logf("audio.stop reason=%s packets=%llu", jlh::audio::offName(w.why),
                         (unsigned long long)(pipe.packets() - startPackets));
                }
            }
            tick.wait(50);
            continue;
        }
        if (!on || w.gen != gen || w.port != port) {
            const bool moved = on;
            on = true;
            gen = w.gen;
            port = w.port;
            to = sockaddr_in{};
            to.sin_family = AF_INET;
            to.sin_addr = sv.addr;
            to.sin_port = htons(port);
            pipe.restart();  // the viewer resyncs on the first packet
            startPackets = pipe.packets();
            (void)pipe.takeLevel();
            (void)pipe.takeWindowPayloadBytes();
            levelsAt = Clock::now() + std::chrono::seconds(5);
            if (streamLog.note(moved ? jlh::audio::StreamLog::Kind::Moved : jlh::audio::StreamLog::Kind::Start,
                               msSinceStart())) {
                logf("audio.start viewer=%s:%u gen=%llu%s", sv.s->peerIp.c_str(), unsigned(port),
                     (unsigned long long)gen, moved ? " moved=yes" : "");
            }
        }
        src.pump(sink);
        st.audioEncodeErr = pipe.encodeErrors();
        st.audioDeviceChanges = src.stats().deviceChanges;
        if (Clock::now() >= levelsAt) {
            levelsAt = Clock::now() + std::chrono::seconds(5);
            const auto lv = pipe.takeLevel();
            const auto& s = src.stats();
            logf("audio.levels device=\"%s\" capturing=%s frames_5s=%llu rms_dbfs=%.1f peak_dbfs=%.1f "
                 "opus_kbps=%.1f packets=%llu captured_frames=%llu silence_frames=%llu silent_blocks=%llu "
                 "glitches=%llu device_changes=%llu keepalive=%s keepalive_lost=%llu keepalive_failures=%llu "
                 "fill_frames=%llu fill_spans=%llu join_dropped=%llu",
                 src.capturing() ? src.deviceName().c_str() : "none", src.capturing() ? "yes" : "no",
                 (unsigned long long)lv.frames, lv.rmsDb, lv.peakDb,
                 pipe.takeWindowPayloadBytes() * 8.0 / 5.0 / 1000.0, (unsigned long long)(pipe.packets() - startPackets),
                 (unsigned long long)s.capturedFrames, (unsigned long long)s.silenceFrames,
                 (unsigned long long)s.silentBlocks, (unsigned long long)s.glitches,
                 (unsigned long long)s.deviceChanges, s.keepAlive ? "yes" : "no",
                 (unsigned long long)s.keepAliveLost, (unsigned long long)s.keepAliveFailures,
                 (unsigned long long)s.fillFrames, (unsigned long long)s.fillSpans, (unsigned long long)s.joinDropped);
        }
        tick.wait(5);
    }
    src.stop();
}

// H4: --audio-probe N. The audio path short of a viewer, for N seconds:
// this PC's default output device through LoopbackSource (switches
// followed, silence with none) and the Opus Pipeline, each MRA1 v2 packet
// over UDP on 127.0.0.1 (untagged: there is no session), received and
// played on a 10 ms clock through the viewer's own parser and jitter buffer
// (windows-client/audio_jitter.hpp), which decodes the Opus. One line a
// second: what was captured and how loud, what was sent, received and
// decoded, and how loud it came out. Needs no password and no elevation.
// Exit 0 when packets went out and every one came back, parsed and decoded,
// each packet's capture time after the last one's unless it carries the
// restart flag (ts_back, Pepper's second H4 review: GapFill's timeline);
// 1 otherwise; 3 when no sound path opens at all (COM, the device
// enumerator, Opus, the sockets).
//
// Pepper's H4 review, item 1: faultFrom..faultTo (seconds, -1: none) the
// silent render stream acts as broken (LoopbackSource::setKeepAliveFault)
// with the device still there. Then it also needs the stream let go and
// back by the end, silence filled meanwhile, and no gap over 100 ms
// between packets sent.
int runAudioProbe(int seconds, int faultFrom, int faultTo) {
    AudioThreadScope scope;
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        logf("probe.audio FAIL step=winsock");
        return 3;
    }
    const SOCKET rx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const SOCKET tx = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int atLen = sizeof(at);
    u_long nonBlocking = 1;
    const int rcvBuf = 1 << 20;
    if (rx == INVALID_SOCKET || tx == INVALID_SOCKET || bind(rx, reinterpret_cast<sockaddr*>(&at), sizeof(at)) != 0 ||
        getsockname(rx, reinterpret_cast<sockaddr*>(&at), &atLen) != 0 || ioctlsocket(rx, FIONBIO, &nonBlocking) != 0) {
        logf("probe.audio FAIL step=socket err=%d", WSAGetLastError());
        return 3;
    }
    setsockopt(rx, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));
    jlh::audio::LoopbackSource src(logString);
    jlh::audio::Pipeline pipe;
    std::string err;
    if (!src.init(err) || !pipe.open(err)) {
        logf("probe.audio FAIL %s", err.c_str());
        return 3;
    }
    pipe.setFirstSeq(uint32_t(GetTickCount64()));
    AudioTick tick;
    jl::audio::JitterBuffer jb;
    jlh::audio::LevelMeter decoded;
    uint64_t sent = 0, sendFail = 0, received = 0, parseBad = 0, restarts = 0;
    // Packets of one run (no restart flag) not after the last one in time.
    uint64_t tsBack = 0, lastTs = 0;
    bool haveTs = false;
    // The longest wait between two packets sent: this line's, the whole run's.
    uint64_t lastSentUs = 0, lineGapUs = 0, maxGapUs = 0;
    const jlh::audio::LoopbackSource::Sink sink = [&](const int16_t* pcm, size_t frames, uint64_t us, bool disc) {
        pipe.push(pcm, frames, us, disc, [&](const uint8_t* p, size_t n) {
            const uint64_t t = jlh::audio::LoopbackSource::nowUs();
            if (lastSentUs) {
                lineGapUs = std::max(lineGapUs, t - lastSentUs);
                maxGapUs = std::max(maxGapUs, t - lastSentUs);
            }
            lastSentUs = t;
            if (sendto(tx, reinterpret_cast<const char*>(p), int(n), 0, reinterpret_cast<const sockaddr*>(&at),
                       sizeof(at)) == int(n))
                ++sent;
            else
                ++sendFail;
        });
    };
    uint8_t buf[2048];
    const auto drain = [&] {
        for (;;) {
            const int n = recvfrom(rx, reinterpret_cast<char*>(buf), sizeof(buf), 0, nullptr, nullptr);
            if (n <= 0) return;
            ++received;
            jl::audio::Mra1Packet pkt;
            if (!jl::audio::parseMra1(buf, size_t(n), pkt) || pkt.version != jl::audio::kVersionOpus ||
                pkt.frames != jl::audio::kOpusFramesPerPacket) {
                ++parseBad;
                continue;
            }
            if (pkt.flags & jl::audio::kFlagRestart) ++restarts;
            else if (haveTs && pkt.captureUs <= lastTs) ++tsBack;
            lastTs = pkt.captureUs;
            haveTs = true;
            jb.push(pkt, jlh::audio::LoopbackSource::nowUs());
        }
    };
    logf("probe.audio start seconds=%d to=127.0.0.1:%u codec=opus rate=%d channels=%d frames=%d kbps=%d "
         "mmcss=%s timer=%s keepalive_fault=%d-%d",
         seconds, unsigned(ntohs(at.sin_port)), jlh::audio::kSampleRate, jlh::audio::kChannels,
         jlh::audio::kFramesPerPacket, jlh::audio::kOpusBitrate / 1000, scope.mmcss ? "yes" : "no",
         tick.highRes() ? "high_res" : "sleep", faultFrom, faultTo);
    bool fault = false;
    std::vector<int16_t> out(size_t(jl::audio::kOpusFramesPerPacket) * jl::audio::kChannels);
    const uint64_t t0 = jlh::audio::LoopbackSource::nowUs();
    const uint64_t end = t0 + uint64_t(seconds) * 1'000'000;
    uint64_t pulled = 0, nextLine = t0 + 1'000'000;
    int second = 0;
    const auto line = [&](const char* what) {
        const auto in = pipe.takeLevel();
        const auto dec = decoded.take();
        const auto& s = src.stats();
        const auto& j = jb.stats();
        logf("probe.audio %s t=%d device=\"%s\" capturing=%s in_frames=%llu in_rms_dbfs=%.1f in_peak_dbfs=%.1f "
             "sent=%llu send_fail=%llu received=%llu bad=%llu restarts=%llu decoded_rms_dbfs=%.1f "
             "decoded_peak_dbfs=%.1f lost=%llu late=%llu underruns=%llu plc_frames=%llu decode_err=%llu "
             "encode_err=%llu buffered_ms=%.1f captured_frames=%llu silence_frames=%llu silent_blocks=%llu "
             "glitches=%llu device_changes=%llu no_device=%llu keepalive=%s keepalive_failures=%llu "
             "keepalive_lost=%llu fill_frames=%llu fill_spans=%llu join_dropped=%llu send_gap_max_ms=%.1f fault=%s "
             "fault_dropped=%llu ts_back=%llu",
             what, second, src.capturing() ? src.deviceName().c_str() : "none", src.capturing() ? "yes" : "no",
             (unsigned long long)in.frames, in.rmsDb, in.peakDb, (unsigned long long)sent,
             (unsigned long long)sendFail, (unsigned long long)received, (unsigned long long)parseBad,
             (unsigned long long)restarts, dec.rmsDb, dec.peakDb, (unsigned long long)j.lost,
             (unsigned long long)j.late, (unsigned long long)j.underruns, (unsigned long long)j.plcFrames,
             (unsigned long long)j.decodeErrors, (unsigned long long)pipe.encodeErrors(), j.bufferedMs,
             (unsigned long long)s.capturedFrames, (unsigned long long)s.silenceFrames,
             (unsigned long long)s.silentBlocks, (unsigned long long)s.glitches, (unsigned long long)s.deviceChanges,
             (unsigned long long)s.noDevice, s.keepAlive ? "yes" : "no",
             (unsigned long long)s.keepAliveFailures, (unsigned long long)s.keepAliveLost,
             (unsigned long long)s.fillFrames, (unsigned long long)s.fillSpans, (unsigned long long)s.joinDropped,
             lineGapUs / 1000.0, fault ? "on" : "off", (unsigned long long)s.faultDropped,
             (unsigned long long)tsBack);
        lineGapUs = 0;
    };
    for (;;) {
        const uint64_t now = jlh::audio::LoopbackSource::nowUs();
        if (now >= end) break;
        const uint64_t sec = (now - t0) / 1'000'000;
        const bool f = faultFrom >= 0 && sec >= uint64_t(faultFrom) && sec < uint64_t(faultTo);
        if (f != fault) {
            fault = f;
            src.setKeepAliveFault(f);
            logf("probe.audio keepalive_fault=%s t=%.3f", f ? "on" : "off", (now - t0) / 1e6);
        }
        src.pump(sink);
        drain();
        // The viewer's device takes 10 ms at a time on its own clock.
        const uint64_t due = (now - t0) * uint64_t(jl::audio::kSampleRate) / 1'000'000;
        while (pulled + jl::audio::kOpusFramesPerPacket <= due) {
            jb.pull(out.data(), jl::audio::kOpusFramesPerPacket);
            decoded.add(out.data(), jl::audio::kOpusFramesPerPacket);
            pulled += jl::audio::kOpusFramesPerPacket;
        }
        if (now >= nextLine) {
            nextLine += 1'000'000;
            ++second;
            line("tick");
        }
        tick.wait(5);
    }
    const bool keepBack = src.stats().keepAlive;  // before stop() lets the device go
    src.stop();
    Sleep(50);  // the last datagrams on their way
    drain();
    const auto& j = jb.stats();
    const auto& s = src.stats();
    const bool faultOk =
        faultFrom < 0 || (s.keepAliveLost >= 1 && keepBack && s.fillFrames > 0 && maxGapUs < 100'000);
    const bool ok = sent > 0 && sendFail == 0 && received == sent && parseBad == 0 && j.decodeErrors == 0 &&
                    pipe.encodeErrors() == 0 && tsBack == 0 && faultOk;
    ++second;
    line("end");
    logf("probe.audio result=%s packets=%llu expected_about=%llu send_gap_max_ms=%.1f keepalive_fault=%s "
         "keepalive_lost=%llu keepalive_back=%s fill_frames=%llu join_dropped=%llu ts_back=%llu",
         ok ? "ok" : "FAIL", (unsigned long long)sent, (unsigned long long)(uint64_t(seconds) * 100),
         maxGapUs / 1000.0, faultFrom < 0 ? "none" : faultOk ? "ok" : "FAIL", (unsigned long long)s.keepAliveLost,
         keepBack ? "yes" : "no", (unsigned long long)s.fillFrames, (unsigned long long)s.joinDropped,
         (unsigned long long)tsBack);
    closesocket(rx);
    closesocket(tx);
    WSACleanup();
    return ok ? 0 : 1;
}

// -------------------------------------------------------------------- probe

int runProbe(const Options& o) {
    int failures = 0;
    jlh::ScreenCapture cap;
    cap.setGdiCaptureBlt(o.gdiCaptureBlt);
    cap.setDdaOutput(o.captureOutput);
    std::string err;
    jlh::CapturedFrame f;
    if (o.capture != jlh::CaptureMode::Gdi) {
        // 2026-11-29: what --capture-output can name, by index and device
        // name, and (2026-11-30) the monitors each one is shown on.
        std::vector<jlh::OutputEntry> outs;
        std::string displayConfigErr;
        if (jlh::listDxgiOutputs(outs, err, displayConfigErr))
            logf("probe.outputs %s", jlh::describeOutputs(outs).c_str());
        else logf("probe.outputs FAIL %s", err.c_str());
        if (!displayConfigErr.empty()) logf("probe.outputs targets FAIL %s", displayConfigErr.c_str());
        // Review of #100 r3: each output as GDI on it would read it again,
        // checked against DXGI's entry (gdiOpenCheck(): place, size and
        // monitors). On a desktop that does not change every one is ok;
        // CI requires that, so the two reads are known to agree on Windows.
        for (size_t i = 0; i < outs.size(); ++i) {
            jlh::GdiOutputState g;
            double readUs = 0;
            const std::string why = jlh::checkGdiOutput(outs[i], displayConfigErr, g, readUs);
            if (why.empty())
                logf("probe.gdi_check %zu=%s ok gdi=%s orientation=%d %s read_us=%.0f", i, outs[i].device.c_str(),
                     jlh::rectText(g.left, g.top, g.width, g.height).c_str(), g.orientation,
                     jlh::targetsText(g.targets, g.targetsError).c_str(), readUs);
            else logf("probe.gdi_check %zu=%s FAIL %s read_us=%.0f", i, outs[i].device.c_str(), why.c_str(), readUs);
        }
    }
    if (!cap.open(o.capture, err)) {
        logf("probe.capture FAIL %s", err.c_str());
        return 2;
    }
    logf("probe.capture backend=%s %s", cap.backend(), cap.describe().c_str());
    // Up to 2 s for a frame. An acquire error reopens capture, as the
    // stream loop does, so Auto can move to GDI within the same probe
    // (e.g. after DDA fails to remake its staging texture).
    int r = 0;
    std::string lastErr;
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    while (r != 1 && Clock::now() < deadline) {
        r = cap.acquire(100, f, err);
        if (r >= 0) continue;
        lastErr = err;
        logf("probe.capture lost %s; reopening", err.c_str());
        Sleep(100);
        if (!cap.open(o.capture, err)) {
            logf("probe.capture FAIL %s", err.c_str());
            return 2;
        }
        logf("probe.capture backend=%s %s", cap.backend(), cap.describe().c_str());
    }
    if (r != 1) {
        logf("probe.capture FAIL no frame in 2 s (%s)", lastErr.empty() ? "timeout" : lastErr.c_str());
        return 2;
    }
    logf("probe.capture OK size=%dx%d stride=%zu", f.width, f.height, f.stride);
    const jlh::DesktopRect dr = cap.desktopRect();
    logf("probe.desktop rect=%d,%d %dx%d virtual=%d,%d %dx%d monitors=%d cursor_shape=%u", dr.left, dr.top, dr.width,
         dr.height, GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
         GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN), GetSystemMetrics(SM_CMONITORS),
         unsigned(jlh::currentCursorShape()));
    if (!o.snapshotPath.empty())
        logf("probe.snapshot %s %s", o.snapshotPath.c_str(), writeBmp(o.snapshotPath, f) ? "written" : "FAILED");

    int w = 0, h = 0;
    jlh::fitEven(f.width, f.height, o.maxW, o.maxH, w, h);
    std::vector<uint8_t> nv12(size_t(w) * h * 3 / 2);
    auto t0 = Clock::now();
    jlh::bgraToNv12(f.bgra, f.width, f.height, f.stride, nv12.data(), w, h);
    const double convMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    jlh::MfH264Encoder enc;
    jlh::EncoderConfig ec{w, h, o.fps, o.bitrateMbps, o.fps};
    if (!enc.open(ec, err)) {
        logf("probe.encoder FAIL %s", err.c_str());
        return 3;
    }
    std::vector<uint8_t> au;
    bool key = false;
    double encMs = 0;
    size_t bytes = 0;
    int keys = 0, outputs = 0;
    for (int i = 0; i < 10; ++i) {
        t0 = Clock::now();
        if (!enc.encode(nv12.data(), int64_t(i) * 10'000'000 / o.fps, i == 0, au, key, err)) {
            logf("probe.encoder FAIL frame=%d %s", i, err.c_str());
            return 3;
        }
        encMs += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (!au.empty()) ++outputs;
        bytes += au.size();
        if (key) {
            ++keys;
            const auto types = jlh::annexBNalTypes(au.data(), au.size());
            std::string t;
            for (int x : types) t += std::to_string(x) + ",";
            logf("probe.encoder keyframe frame=%d bytes=%zu nal_types=%s", i, au.size(), t.c_str());
        }
    }
    if (outputs < 10 || keys < 1) ++failures;
    logf("probe.encoder %s size=%dx%d outputs=%d keyframes=%d bytes=%zu enc_ms_avg=%.1f nv12_ms=%.1f",
         failures ? "FAIL" : "OK", w, h, outputs, keys, bytes, encMs / 10, convMs);
    return failures ? 3 : 0;
}

// -------------------------------------------------------------------- video

// H6: one NACK repair (MR02 flag 0x04, H6 Retransmitter) to the viewer of
// the session it was asked in, paced with the frames (SharedPacer) and sent
// under the broker's send gate. A repair of a session that has gone is
// dropped, with every other one of that session. H6 r2 (Pepper's r1 review,
// item 2; the Mac's drainRetransmits): after the pacing wait, right before
// it leaves, the guard is asked again; a blocked viewer or a lockdown drops
// it and every repair of that session still waiting (paceThenSend). The
// test link (--test-*) may lose it as it may lose a frame packet.
// H7b r3 (review of #106 r3, item 2): inside the send gate it goes only
// while the desktop visit its frame shows is still the gate's
// (desktopgate::sendOnVisit); a repair of an old visit is dropped, with
// every other one of that visit and its frames in the cache (a NACK of
// one then asks for a keyframe). Item 1: once it went, it counts as its
// packet sent; a frame whose packets have all gone now counts as sent for
// the gate (frameSent), outside the send gate. Review of #106 r4 (item
// 1): "went" is the socket took it (netq::sendCounted); the test link's
// loss stays a loss for the link simulation only and proves nothing.
void sendResend(State& st, const jlh::auth::UdpSession* sess, const in_addr& viewer, const jlh::netq::Resend& r) {
    if (!sess || sess->generation != r.gen) {
        st.netq->dropSession(r.gen);
        return;
    }
    std::optional<uint64_t> whole;
    jlh::netq::paceThenSend(
        *st.netq, r,
        [&](size_t bytes) {
            if (st.pacer->take(bytes)) ++st.resendPaceWaits;
        },
        [&] {
            const auto why = st.guard->inputRefusal(sess->peerIp);
            if (!why) return false;
            const uint64_t k = ++st.resendRefused;
            if (k <= 3 || k % 100 == 0)
                logf("nack.resend_refused reason=%s gen=%llu total=%llu (it and the session's waiting repairs dropped)",
                     why->c_str(), (unsigned long long)r.gen, (unsigned long long)k);
            return true;
        },
        [&](const jlh::netq::Resend& rs) {
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(kVideoPort);
            to.sin_addr = viewer;
            auto d = jlh::auth::DatagramSend::Failed;
            int err = 0;
            bool onVisit = true;
            jlh::netq::PacketSend went;
            if (!st.broker->sendIfCurrent(rs.gen, [&] {
                    onVisit = jlh::desktopgate::sendOnVisit(rs.visit, [&] {
                        went = jlh::netq::sendCounted(
                            st.sentFrames, rs.gen, rs.frameId, rs.index,
                            [&] {
                                return !st.testLink ||
                                       st.testLink->pass(usSinceStart(), rs.packet.size() + jlh::auth::kTagBytes);
                            },
                            [&] {
                                d = sendSealed(st.videoSock, *sess, rs.packet.data(), rs.packet.size(), to, &err);
                                return d == jlh::auth::DatagramSend::Sent;
                            });
                    });
                })) {
                st.netq->dropSession(rs.gen);
                return;
            }
            if (!onVisit) {
                const size_t n = st.netq->dropVisit(rs.gen, rs.visit, true);
                const uint64_t k = st.oldVisitResends.fetch_add(n) + n;
                if (k == n || k / 100 != (k - n) / 100)
                    logf("nack.resend_dropped reason=old_visit gen=%llu fid=%llu visit=%llu dropped=%zu total=%llu",
                         (unsigned long long)rs.gen, (unsigned long long)rs.frameId, (unsigned long long)rs.visit, n,
                         (unsigned long long)k);
                return;
            }
            if (went.lost) return;  // it left as far as the simulation goes; the test link lost it
            if (went.took) {
                ++st.resendSent;
                whole = went.whole;
            } else {
                ++st.resendFail;
                if (d == jlh::auth::DatagramSend::Dropped) st.sendDrops->drop("video_resend", err);
            }
        });
    if (whole) jlh::desktopgate::frameSent(r.gen, r.frameId, *whole);
}

// H6: sends the repairs the MRM1 thread queued while the encode thread is
// between frames (it sends any waiting before each packet of a frame).
void resendLoop(State& st) {
    SessionView sv;
    jlh::netq::Resend r;
    while (st.running) {
        if (!st.netq->waitResend(r, std::chrono::milliseconds(200), [] { return uint64_t(usSinceStart()); })) continue;
        sv.refresh(*st.broker);
        sendResend(st, sv.s.get(), sv.addr, r);
    }
}

class VideoSender {
public:
    // H3 r3: st.videoSock, opened by main() (bound to bindAddr: the viewer
    // checks the source is the host it connected to; 4 MiB SO_SNDBUF;
    // non-blocking). H6: paced with the repairs (st.pacer, its rate set by
    // the encode loop as ABR moves).
    explicit VideoSender(State& st) : st_(st), s_(st.videoSock), drops_(st.sendDrops) {
        to_.sin_family = AF_INET;
        to_.sin_port = htons(kVideoPort);
    }

    // A datagram the socket refused is counted in takeFailed() (design
    // §8.4: H1 counted only what went out). H3: to the session's viewer,
    // sealed with its key (the Mac UDPFrameSender: 1200-byte packets plus
    // the 8-byte tag). H3 r2 (Pepper's review r1, item 2): every packet is
    // checked against the session and sent under the broker's send gate;
    // a session change mid-frame ends the frame (cut). H3 r3: a packet the
    // send buffer has no room for is dropped and counted (send_fail, and
    // udp.send_dropped after the frame); the frame goes on, no retry.
    // H3 r4: udp.send_dropped carries the drop's own error; send_err is
    // only for other send failures (takeFailError).
    // H6 (the Mac UDPFrameSender): the frame's packets, as sealed but for
    // the tag, are kept for NACKs of this session before the first leaves,
    // and repairs waiting go before each packet.
    // H7b r3 (review of #106 r3, item 2): `visit`, the desktop visit the
    // frame's picture is of (0: none); inside the send gate each packet
    // goes only while it is still the gate's visit (desktopgate::
    // sendOnVisit), otherwise the frame ends there (`held`). Item 1: the
    // frame counts as sent for the gate (frameSent) only once every one of
    // its packets went, here or in a repair later (SentFrames); called
    // here, after the last packet, outside the send gate. Review of #106
    // r4 (item 1): "went" is the socket took it (netq::sendCounted); a
    // packet the test link loses still counts in the link's simulated
    // stats (bytes, and Sent to the frame loop) but proves nothing.
    jlh::auth::FrameSend send(const std::vector<uint8_t>& au, bool key, jlh::auth::SessionBroker& broker,
                              const jlh::auth::UdpSession& sess, const in_addr& viewer, uint64_t captureUs = 0,
                              uint64_t visit = 0) {
        to_.sin_addr = viewer;
        // 2026-11-30: captureUs != 0 sends the frame's capture time (MR02
        // flag 0x08), only to a viewer that asked (CaptureTimeOptIn). Those
        // packets leave room for the tag: at most 1200 bytes sealed (#87 r1
        // item 1). Without it, the 1200 + 8 of before.
        const uint64_t frameId = nextFrameId_++;
        const auto kept = std::make_shared<const jlh::netq::Packets>(
            jlh::packetizeMr02ToSeal(frameId, au.data(), au.size(), key, jlh::auth::kTagBytes, captureUs));
        const auto& packets = *kept;
        st_.netq->noteFrameCadence(frameId, double(usSinceStart()) / 1000.0);
        st_.netq->noteFrame(sess.generation, frameId, kept, uint64_t(usSinceStart()), visit);
        st_.sentFrames.begin(sess.generation, frameId, visit, packets.size());
        std::optional<uint64_t> whole;
        const auto r = jlh::auth::sendFrameWhileCurrentUnder(
            broker, sess.generation, packets.size(),
            [&](size_t i) {
                jlh::netq::Resend rs;
                while (st_.netq->takeResend(rs, uint64_t(usSinceStart()))) sendResend(st_, &sess, viewer, rs);
                st_.pacer->take(packets[i].size());
            },
            [&](size_t i, int& err) {
                const auto& p = packets[i];
                const size_t onWire = p.size() + jlh::auth::kTagBytes;
                auto d = jlh::auth::DatagramSend::Failed;
                const jlh::netq::PacketSend went = jlh::netq::sendCounted(
                    st_.sentFrames, sess.generation, frameId, i,
                    [&] { return !st_.testLink || st_.testLink->pass(usSinceStart(), onWire); },
                    [&] {
                        d = sendSealed(s_, sess, p.data(), p.size(), to_, &err);
                        return d == jlh::auth::DatagramSend::Sent;
                    });
                if (went.whole) whole = went.whole;
                if (went.lost || went.took) bytes_ += onWire;
                return went.lost ? jlh::auth::DatagramSend::Sent : d;  // the test link's loss: it left
            },
            [&](const auto& write) { return jlh::desktopgate::sendOnVisit(visit, write); });
        failed_ += r.failed + r.dropped;
        if (r.failed) lastError_ = r.failErr;
        jlh::auth::logFrameDrops(drops_, "video", r);
        if (whole) jlh::desktopgate::frameSent(sess.generation, frameId, *whole);
        return r;
    }
    uint64_t takeBytes() { const uint64_t b = bytes_; bytes_ = 0; return b; }
    uint64_t takeFailed() { const uint64_t f = failed_; failed_ = 0; return f; }
    // The error of the last send that failed (not a drop) since the last
    // call; 0 when there was none.
    int takeFailError() { const int e = lastError_; lastError_ = 0; return e; }

    // Public for --video-bench, which paces the same way with no socket.
    static int64_t nowUs() {
        return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
    }
    static void spinUntil(int64_t us) {
        while (nowUs() < us) {
            if (us - nowUs() > 2000) Sleep(1);
            else std::this_thread::yield();
        }
    }

private:
    State& st_;
    SOCKET s_ = INVALID_SOCKET;
    jlh::auth::SendDropLog* drops_ = nullptr;
    sockaddr_in to_{};
    uint64_t nextFrameId_ = 1;
    uint64_t bytes_ = 0;
    uint64_t failed_ = 0;
    int lastError_ = 0;
};

// ------------------------------------------------------------- capture pipeline

double msBetween(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

// One grab, copied out of the DIB section (GDI) or the mapped staging
// texture (DDA) so the next grab can start while the encode thread converts
// this one. Rows are packed (stride is width * 4).
struct Grab {
    std::vector<uint8_t> bgra;
    int width = 0, height = 0;
    jlh::DesktopRect desktop{};
    uint64_t captureUs = 0;  // CapturedFrame::captureUs (0: an old picture again, or unknown)
    // H7b r1 (review of #106, item 2): the visit of the input desktop this
    // picture shows (desktopgate::handOut; 0: none, or not follow mode).
    uint64_t desktopVisit = 0;

    jlh::CapturedFrame frame() const {
        jlh::CapturedFrame f;
        f.bgra = bgra.data();
        f.width = width;
        f.height = height;
        f.stride = size_t(width) * 4;
        f.captureUs = captureUs;
        return f;
    }
};

// Capture on its own thread. GDI (2026-11-29): the video loop used to grab,
// convert, encode and send one frame after another, so where BitBlt alone
// takes 54-74 ms (win01: Hyper-V, Basic Render Driver) the stream ran at
// about 10.7 fps. Here the grabs run on this thread, paced to --fps when
// they are faster than that and back to back when they are not, and the
// encode thread takes the newest one from a one-frame LatestSlot: a grab it
// has not taken yet is replaced by the next (counted), never queued. DDA
// (2026-11-29, later): the same, so a duplicated output (a virtual display
// whose desktop is composed at about 57 fps on win01) goes through the same
// hand-off and takeover rule; the thread waits in AcquireNextFrame for a
// change instead of grabbing on every pass, and on a new session with a
// still desktop puts the frame it holds again (RepeatOnNewSession). The
// thread opens, grabs and closes the caller's ScreenCapture: a GDI DC
// belongs to the thread that got it, and so does the D3D11 device here.
class CaptureThread {
public:
    struct Counters {
        uint64_t grabs = 0, dropped = 0;
        double grabMs = 0, copyMs = 0;  // sums over `grabs`
    };

    CaptureThread() = default;
    CaptureThread(const CaptureThread&) = delete;
    CaptureThread& operator=(const CaptureThread&) = delete;
    ~CaptureThread() { stop(); }

    // Opens `cap` with `mode` on the new thread and returns once that has
    // opened (true, `describe` for the log, backend()) or failed (false,
    // `error`, the thread gone). `cap` is the thread's until stop(), which
    // closes it; the caller keeps the object, so DDA's unusable mark (Auto
    // then opens GDI) outlives the thread. keepSamples: every grab's time is
    // kept for takeGrabSamples() (--video-bench only; the stream keeps sums).
    bool start(jlh::ScreenCapture& cap, jlh::CaptureMode mode, int fps, bool keepSamples, std::string& describe,
               std::string& error) {
        cap_ = &cap;
        mode_ = mode;
        interval_ = std::chrono::microseconds(1'000'000 / std::max(1, fps));
        keepSamples_ = keepSamples;
        std::promise<bool> opened;
        std::future<bool> ok = opened.get_future();
        thread_ = std::thread([this, p = std::move(opened)]() mutable { run(p); });
        if (!ok.get()) {
            thread_.join();
            error = openError_;
            return false;
        }
        describe = openDescribe_;
        return true;
    }

    // "dda" or "gdi": what start() opened.
    const std::string& backend() const { return backend_; }

    // Ends the thread, which closes its capture. Safe to call twice. The
    // thread's waits end at once (2026-11-29, review of #86): the pacing
    // wait (up to one --fps interval) and DDA's readback poll; a grab that
    // is running finishes first (a GDI BitBlt, or DDA's wait for a change,
    // 100 ms at most).
    void stop() {
        stop_.stop();
        if (thread_.joinable()) thread_.join();
        slot_.close();
    }

    // The newest grab begun since the last newSession(), swapped into `g`
    // (the buffer `g` held goes back to the capture thread). False when
    // none came before `deadline` or the thread has ended (lost() says why).
    // take(), newSession() and hasPicture(): the encode thread only.
    bool take(Grab& g, Clock::time_point deadline) { return feed_.take(g, deadline); }

    // A new viewer session (a new AUTH, a takeover): a grab begun before
    // this call, still running or waiting in the slot, is never handed out,
    // and hasPicture() is false until take() returns a grab begun after it.
    void newSession() { feed_.newSession(); }

    // True once take() returned a grab of this session: only then may the
    // encode thread encode the picture it converted from it.
    bool hasPicture() const { return feed_.picture(); }

    // True once the thread ended on a capture error (GDI: desktop size
    // changed, BitBlt failed; DDA: access lost on a mode change or a desktop
    // switch, the device removed): the caller stops this one and opens
    // capture again.
    bool lost(std::string& error) {
        std::lock_guard<std::mutex> l(m_);
        if (!lost_) return false;
        error = lostError_;
        return true;
    }

    // Grabs, their times and the grabs never taken, since the last call.
    // From one thread only (the encode thread).
    Counters takeCounters() {
        Counters c;
        {
            std::lock_guard<std::mutex> l(m_);
            c.grabs = grabs_;
            c.grabMs = grabMs_;
            c.copyMs = copyMs_;
            grabs_ = 0;
            grabMs_ = copyMs_ = 0;
        }
        const uint64_t d = slot_.dropped();
        c.dropped = d - droppedSeen_;
        droppedSeen_ = d;
        return c;
    }

    // keepSamples: each grab's time since the last call, in ms (GDI: the
    // BitBlt; DDA: the acquire, its wait for a change included).
    void takeGrabSamples(std::vector<double>& out) {
        std::lock_guard<std::mutex> l(m_);
        out.swap(grabSamples_);
        grabSamples_.clear();
    }

private:
    void run(std::promise<bool>& opened) {
        jlh::ScreenCapture& cap = *cap_;
        std::string err;
        cap.setStop(&stop_);  // DDA's readback poll ends at stop()
        // H7b follow mode: this thread (new at each open, with no window)
        // moves to the input desktop first, so DDA and GDI open on the UAC
        // prompt or the sign-in screen when that is what shows. Review of
        // #106 r1 (item 3): if it cannot, the open fails (no frame of a
        // desktop that is not the input one) and the encode loop opens
        // again after its back-off (ReopenBackoff).
        if (!jlh::desktopgate::followCaptureThread(&err)) {
            cap.setStop(nullptr);
            openError_ = err;
            opened.set_value(false);
            return;
        }
        if (!cap.open(mode_, err)) {
            cap.setStop(nullptr);
            openError_ = err;
            opened.set_value(false);
            return;
        }
        openDescribe_ = cap.describe();
        backend_ = cap.backend();
        const bool dda = backend_ == "dda";
        // PR #106 hand test: DDA was refused (access denied, the user's own
        // desktop included); the capture.open line says where this thread
        // stood, so a log can tell the desktop, the session and the access.
        if (!dda && openDescribe_.find("dda_unavailable=") != std::string::npos)
            openDescribe_ += " " + jlh::desktopgate::ddaContext();
        // DDA waits in AcquireNextFrame for a change, one interval at most and
        // never over 100 ms, so stop() and a new session are seen soon. GDI
        // has no change signal: every pass grabs.
        const int waitMs = dda ? int(std::clamp<int64_t>(interval_.count() / 1000, 1, 100)) : 0;
        opened.set_value(true);
        Grab work;
        jlh::RepeatOnNewSession repeat;
        auto next = Clock::now();
        while (!stop_.stopped()) {
            if (stop_.waitUntil(next)) break;  // at once when behind; ends at stop()
            const uint64_t epoch = slot_.epoch();  // before the grab begins: a session that starts during it drops it
            // H7a, review of #102 r2: the desktop gate's count of closings
            // before the grab begins (0 with the gate off).
            const uint64_t closings = jlh::desktopgate::closings();
            // H7b follow mode: the input desktop is another one now (a UAC
            // prompt came or went, the lock, the sign-in), or (review of
            // #106 r1, item 3) it cannot be named: lost, as DDA's
            // ACCESS_LOST, and the capture opens again on a new thread
            // that follows it. GDI has no such signal; DDA's may come later.
            if (jlh::desktopgate::threadLeft(err)) {
                std::lock_guard<std::mutex> l(m_);
                lost_ = true;
                lostError_ = err;
                break;
            }
            const auto t0 = Clock::now();
            jlh::CapturedFrame f;
            // A rotated DDA frame is turned straight into the grab (review of
            // #100): one pass over the picture, not a turn and then a copy.
            f.turnInto = &work.bgra;
            int r = cap.acquire(waitMs, f, err);
            // DDA, nothing changed since the last frame, and none put under
            // this epoch (a new session on a still desktop): that frame is
            // the desktop now. Not when the gate closed (review of #102 r2):
            // that is no picture, not an unchanged one.
            if (r == 0 && dda && !f.gated && repeat.wanted(epoch)) r = cap.repeat(f, err);
            const auto t1 = Clock::now();
            if (r < 0) {
                std::lock_guard<std::mutex> l(m_);
                lost_ = true;
                lostError_ = err;
                break;
            }
            if (r == 1) {
                const size_t row = size_t(f.width) * 4;
                if (f.bgra == work.bgra.data()) {
                    // Turned into the grab already (f.turnInto).
                } else if (work.bgra.resize(row * size_t(f.height)); f.stride == row) {  // resize: a no-op once the three buffers have grown
                    std::memcpy(work.bgra.data(), f.bgra, row * size_t(f.height));
                } else {
                    for (int y = 0; y < f.height; ++y)
                        std::memcpy(work.bgra.data() + row * size_t(y), f.bgra + f.stride * size_t(y), row);
                }
                work.width = f.width;
                work.height = f.height;
                work.desktop = cap.desktopRect();
                work.captureUs = f.captureUs;
                const auto t2 = Clock::now();
                // H7a, review of #102 r2: the gate asked once more as the
                // frame is handed out; closed now, or closed and open again
                // since the grab began, and the frame is dropped. Review of
                // #102 r3: put in the slot under the gate's lock, and counted
                // (capture_total) only once it is there (a stale frame is
                // neither).
                // H7b r1 (review of #106, items 2 and 3): in follow mode only
                // a frame of the input desktop goes, tagged with its visit.
                if (jlh::desktopgate::handOut(closings, [&](uint64_t visit) {
                        work.desktopVisit = visit;
                        return slot_.putCurrent(work, epoch);
                    })) {
                    {
                        std::lock_guard<std::mutex> l(m_);
                        ++grabs_;
                        grabMs_ += msBetween(t0, t1);
                        copyMs_ += msBetween(t1, t2);
                        if (keepSamples_) grabSamples_.push_back(msBetween(t0, t1));
                    }
                    repeat.put(epoch);
                }
            }
            next += interval_;
            const auto now = Clock::now();
            if (next < now) next = now;  // behind (a grab slower than the interval, or DDA's wait): no catch-up burst
        }
        cap.close();
        cap.setStop(nullptr);  // the caller keeps `cap`; this flag goes with the thread
        slot_.close();
    }

    jlh::LatestSlot<Grab> slot_;
    jlh::SessionFeed<Grab> feed_{slot_};
    std::thread thread_;
    jlh::StopFlag stop_;
    jlh::ScreenCapture* cap_ = nullptr;
    jlh::CaptureMode mode_ = jlh::CaptureMode::Auto;
    std::chrono::microseconds interval_{33'333};
    bool keepSamples_ = false;
    std::string openDescribe_, openError_, backend_;  // written before `opened` is set
    std::mutex m_;
    bool lost_ = false;
    std::string lostError_;
    uint64_t grabs_ = 0;
    double grabMs_ = 0, copyMs_ = 0;
    std::vector<double> grabSamples_;
    uint64_t droppedSeen_ = 0;  // takeCounters() only
};

// ------------------------------------------------------------- video bench

// --video-bench N (2026-11-29): the video loop's own work on this PC, N
// seconds per pipeline, with nothing on the network: capture, NV12, the MF
// encoder and the pacer's waits for the MR02 packets (the same token bucket
// as VideoSender, no socket). It runs the serial loop the host had before
// (grab, convert, encode, pace, one after another) and then the threaded
// one, one bench.result line each: with GDI, and since 2026-11-29 with DDA
// too. The first frame of each (encoder open, IDR) is not counted. Exit 0,
// 2 capture failed, 3 encoder failed, 4 no frame in 10 s.
struct BenchStats {
    std::vector<double> grab, copy, nv12, enc, send, work, gap;
    uint64_t grabs = 0, dropped = 0, sent = 0;
    int srcW = 0, srcH = 0, w = 0, h = 0;
    double seconds = 0;
};

double meanOf(const std::vector<double>& v) {
    double t = 0;
    for (double x : v) t += x;
    return v.empty() ? 0.0 : t / double(v.size());
}

// One pipeline: the serial loop on `cap`, or the encode side of the threaded
// one taking from `pipe`.
int benchPhase(const Options& o, jlh::ScreenCapture* cap, CaptureThread* pipe, BenchStats& s) {
    const auto interval = std::chrono::microseconds(1'000'000 / o.fps);
    const auto length = std::chrono::seconds(o.videoBenchSeconds);
    jlh::MfH264Encoder enc;
    jlh::Pacer pacer(o.bitrateMbps);
    std::vector<uint8_t> nv12, au;
    Grab grab;
    std::string err;
    uint64_t frameId = 1, frameIndex = 0;
    bool needKey = true, warm = false;
    const auto phaseStart = Clock::now();
    auto nextTick = phaseStart, start = phaseStart, prevSend = phaseStart;
    for (;;) {
        const auto now0 = Clock::now();
        if (warm && now0 - start >= length) break;
        if (!warm && now0 - phaseStart > std::chrono::seconds(10)) {
            logf("bench.capture FAIL no frame sent in 10 s");
            return 4;
        }
        jlh::CapturedFrame f;
        double grabMs = 0;
        if (pipe) {
            if (!pipe->take(grab, now0 + interval)) {
                std::string lost;
                if (pipe->lost(lost)) {
                    logf("bench.capture FAIL lost %s", lost.c_str());
                    return 2;
                }
                continue;
            }
            f = grab.frame();
        } else {
            if (now0 < nextTick) std::this_thread::sleep_until(nextTick);
            const auto a0 = Clock::now();
            const int r = cap->acquire(int(std::max<int64_t>(1, interval.count() / 1000)), f, err);
            if (r < 0) {
                logf("bench.capture FAIL lost %s", err.c_str());
                return 2;
            }
            grabMs = msBetween(a0, Clock::now());
            if (r == 0) continue;  // DDA, nothing changed: the stream skips the encode too
            if (warm) {
                ++s.grabs;
                s.grab.push_back(grabMs);
            }
        }
        const auto tc = Clock::now();
        if (f.width != s.srcW || f.height != s.srcH) {
            s.srcW = f.width;
            s.srcH = f.height;
            enc.close();
        }
        int w = 0, h = 0;
        jlh::fitEven(f.width, f.height, o.maxW, o.maxH, w, h);
        nv12.resize(size_t(w) * h * 3 / 2);
        jlh::bgraToNv12(f.bgra, f.width, f.height, f.stride, nv12.data(), w, h);
        const auto tn = Clock::now();
        if (!enc.isOpen()) {
            jlh::EncoderConfig ec{w, h, o.fps, o.bitrateMbps, o.fps};
            if (!enc.open(ec, err)) {
                logf("bench.encoder FAIL %s", err.c_str());
                return 3;
            }
            s.w = w;
            s.h = h;
            needKey = true;
        }
        bool key = false;
        const auto te = Clock::now();
        if (!enc.encode(nv12.data(), int64_t(frameIndex++) * 10'000'000 / o.fps, needKey, au, key, err)) {
            logf("bench.encoder FAIL %s", err.c_str());
            return 3;
        }
        const auto ts = Clock::now();
        nextTick = te + interval;  // as the serial stream did: the next grab one interval after this encode started
        if (au.empty()) continue;
        if (key) needKey = false;
        else if (needKey) continue;
        for (const auto& p : jlh::packetizeMr02(frameId++, au.data(), au.size(), key)) {
            int64_t now = VideoSender::nowUs();
            const int64_t wait = pacer.waitUs(now, p.size());
            if (wait > 0) {
                VideoSender::spinUntil(now + wait);
                now = VideoSender::nowUs();
            }
            pacer.spend(now, p.size() + jlh::auth::kTagBytes);
        }
        const auto td = Clock::now();
        if (!warm) {
            // The first frame opened the encoder: timing starts after it.
            warm = true;
            start = prevSend = td;
            if (pipe) {
                pipe->takeCounters();
                std::vector<double> drop;
                pipe->takeGrabSamples(drop);
            }
            continue;
        }
        ++s.sent;
        s.nv12.push_back(msBetween(tc, tn));
        s.enc.push_back(msBetween(te, ts));
        s.send.push_back(msBetween(ts, td));
        s.work.push_back(grabMs + msBetween(tc, tn) + msBetween(te, td));  // this thread's time on the frame
        s.gap.push_back(msBetween(prevSend, td));
        prevSend = td;
    }
    s.seconds = msBetween(start, Clock::now()) / 1000.0;
    if (pipe) {
        const auto c = pipe->takeCounters();
        s.grabs = c.grabs;
        s.dropped = c.dropped;
        pipe->takeGrabSamples(s.grab);
        if (c.grabs) s.copy.assign(1, c.copyMs / double(c.grabs));  // the mean only
    }
    return 0;
}

void logBench(const char* pipeline, const std::string& backend, bool captureBlt, BenchStats& s) {
    const double gapMax = s.gap.empty() ? 0.0 : *std::max_element(s.gap.begin(), s.gap.end());
    const double secs = s.seconds > 0 ? s.seconds : 1.0;
    logf("bench.result pipeline=%s backend=%s captureblt=%s size=%dx%d source=%dx%d seconds=%.1f sent=%llu fps=%.1f "
         "grabs=%llu capture_fps=%.1f dropped=%llu grab_ms_avg=%.1f grab_ms_p50=%.1f grab_ms_p90=%.1f copy_ms_avg=%.1f "
         "nv12_ms_avg=%.1f enc_ms_avg=%.1f enc_ms_p90=%.1f send_ms_avg=%.1f frame_ms_avg=%.1f frame_ms_p90=%.1f "
         "gap_ms_p50=%.1f gap_ms_p90=%.1f gap_ms_max=%.1f",
         pipeline, backend.c_str(), backend == "gdi" ? (captureBlt ? "on" : "off") : "n/a", s.w, s.h, s.srcW, s.srcH,
         s.seconds, (unsigned long long)s.sent, s.sent / secs, (unsigned long long)s.grabs, s.grabs / secs,
         (unsigned long long)s.dropped, meanOf(s.grab), jlh::percentile(s.grab, 0.5), jlh::percentile(s.grab, 0.9),
         meanOf(s.copy), meanOf(s.nv12), meanOf(s.enc), jlh::percentile(s.enc, 0.9), meanOf(s.send), meanOf(s.work),
         jlh::percentile(s.work, 0.9), jlh::percentile(s.gap, 0.5), jlh::percentile(s.gap, 0.9), gapMax);
}

int runVideoBench(const Options& o) {
    jlh::ScreenCapture cap;
    cap.setGdiCaptureBlt(o.gdiCaptureBlt);
    cap.setDdaOutput(o.captureOutput);
    std::string err;
    if (!cap.open(o.capture, err)) {
        logf("bench.capture FAIL %s", err.c_str());
        return 2;
    }
    const std::string backend = cap.backend();
    logf("bench.start backend=%s %s fps=%d bitrate_mbps=%d max_size=%dx%d seconds=%d", backend.c_str(),
         cap.describe().c_str(), o.fps, o.bitrateMbps, o.maxW, o.maxH, o.videoBenchSeconds);
    BenchStats serial;
    int rc = benchPhase(o, &cap, nullptr, serial);
    cap.close();  // on this thread, where it was opened
    if (rc) return rc;
    logBench("serial", backend, o.gdiCaptureBlt, serial);
    CaptureThread pipe;
    std::string describe;
    if (!pipe.start(cap, o.capture, o.fps, true, describe, err)) {
        logf("bench.capture FAIL %s", err.c_str());
        return 2;
    }
    if (pipe.backend() != backend) logf("bench.capture threaded backend=%s %s", pipe.backend().c_str(), describe.c_str());
    BenchStats threaded;
    rc = benchPhase(o, nullptr, &pipe, threaded);
    // How long stop() waits for the capture thread (2026-11-29, review of
    // #86): its pacing wait ends at once, so at most a grab that is running.
    const auto stopT0 = Clock::now();
    pipe.stop();
    logf("bench.stop pipeline=threaded backend=%s fps=%d stop_ms=%.1f", pipe.backend().c_str(), o.fps,
         msBetween(stopT0, Clock::now()));
    if (rc) return rc;
    logBench("threaded", pipe.backend(), o.gdiCaptureBlt, threaded);
    return 0;
}

// ------------------------------------------------------------- video loop

// H5: clipboard and file counts, a line of their own (the stats line is
// at its length limit), logged only when one moved.
void logFileStats(State& st) {
    static uint64_t last[13] = {};
    const auto s = st.files->stats();
    const uint64_t v[13] = {st.clipboardSessions.load(), s.clipSent,  s.clipReceived, st.fileSessions.load(),
                            st.fileRefused.load(),       s.uploads,   s.uploadFailed, s.rxBytes,
                            s.announces,                 s.pulls,     s.pushes,       s.txBytes,
                            s.sendToRequests};
    if (std::equal(std::begin(v), std::end(v), std::begin(last))) return;
    std::copy(std::begin(v), std::end(v), std::begin(last));
    logf("stats.files clipboard_sessions=%llu clipboard_tx=%llu clipboard_rx=%llu file_sessions=%llu "
         "file_refused=%llu uploads=%llu upload_failed=%llu rx_bytes=%llu announces=%llu pulls=%llu pushes=%llu "
         "tx_bytes=%llu sendto_requests=%llu",
         (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2], (unsigned long long)v[3],
         (unsigned long long)v[4], (unsigned long long)v[5], (unsigned long long)v[6], (unsigned long long)v[7],
         (unsigned long long)v[8], (unsigned long long)v[9], (unsigned long long)v[10], (unsigned long long)v[11],
         (unsigned long long)v[12]);
}

// H6: the network-quality numbers, a line of their own after each stats
// line (one line would pass logf's 2048 bytes). The Mac's names where it has
// them (nack_*, cache_*, pace_live, abr_*); all are totals since start.
void logNetStats(State& st, uint32_t rateKbps, uint64_t rateSets, uint64_t rateSetErrors) {
    const auto n = st.netq->stats();
    char test[160] = "";
    if (st.testLink)
        std::snprintf(test, sizeof(test), " test_drop_pct=%.1f test_link_mbps=%d test_dropped=%llu test_policed=%llu",
                      st.testLink->dropPct(), st.testLink->linkMbps(), (unsigned long long)st.testLink->dropped(),
                      (unsigned long long)st.testLink->policed());
    logf("stats.net nack=%s nack_rx=%llu nack_packets_resent=%llu nack_bytes=%llu nack_miss=%llu "
         "nack_over_budget=%llu nack_held=%llu nack_rejected=%llu nack_keyframes=%llu nack_pace_waits=%llu "
         "nack_queue_full=%llu resend_sent=%llu resend_fail=%llu resend_dropped=%llu resend_expired=%llu "
         "resend_refused=%llu resend_old_visit=%llu resend_waiting=%zu resend_waiting_bytes=%zu cache_frames=%zu "
         "cache_bytes=%zu cache_resets=%llu "
         "budget_bytes=%zu pace_live=%.0fMbps rate_kbps=%u rate_set=%llu rate_set_errors=%llu "
         "abr_reports_rejected=%llu abr_reports_ignored=%llu %s%s",
         st.netq->enabled() ? "on" : "off", (unsigned long long)n.nackRx, (unsigned long long)n.packetsResent,
         (unsigned long long)n.bytesResent, (unsigned long long)n.miss, (unsigned long long)n.overBudget,
         (unsigned long long)n.held, (unsigned long long)st.nackRejected.load(),
         (unsigned long long)st.nackKeyframes.load(), (unsigned long long)st.resendPaceWaits.load(),
         (unsigned long long)n.queueFull, (unsigned long long)st.resendSent.load(),
         (unsigned long long)st.resendFail.load(), (unsigned long long)n.pendingDropped,
         (unsigned long long)n.pendingExpired, (unsigned long long)n.pendingRefused,
         (unsigned long long)n.pendingOldVisit, n.pending, n.pendingBytes,
         n.cacheFrames, n.cacheBytes, (unsigned long long)n.cacheResets,
         n.budgetBytes, st.pacer->mbps(), unsigned(rateKbps), (unsigned long long)rateSets,
         (unsigned long long)rateSetErrors, (unsigned long long)st.abrReportsRejected.load(),
         (unsigned long long)st.abrReportsIgnored.load(), st.abr->statsFields().c_str(), test);
}

void videoLoop(State& st) {
    const Options& o = st.opt;
    VideoSender sender(st);
    jlh::MfH264Encoder enc;
    std::string err;
    std::vector<uint8_t> nv12, au;
    int srcW = 0, srcH = 0;
    bool streaming = false, needKey = true, snapshotDone = o.snapshotPath.empty();
    int encodedBitrate = 0;
    // H6: the ABR bitrate (video plus the audio reserve) the encoder and
    // the pacer run at, the ceiling ABR was last given, and per stats line
    // the live rate changes and the ones the encoder refused.
    uint32_t appliedKbps = 0;
    int ceilingMbps = st.bitrateMbps.load();
    uint64_t rateSets = 0, rateSetErrors = 0;
    const auto interval = std::chrono::microseconds(1'000'000 / o.fps);
    auto lastSend = Clock::now() - std::chrono::hours(1), lastKey = lastSend;
    auto statsAt = Clock::now() + std::chrono::seconds(1);
    auto streamStart = Clock::now();
    uint64_t frameIndex = 0, nEncoded = 0, nKeys = 0, nPackets = 0, nConverted = 0;
    uint64_t sendFailTotal = 0;
    double encMsSum = 0;
    // #99: the picture size and the desktop rectangle the stream runs at.
    // A rotated output (read on every capture open) turns both; the viewer
    // gets the new size in the stream and keeps its session.
    jlh::StreamFollow follow;
    SessionView sv;
    uint64_t streamGen = 0, nSessionDrops = 0;
    // Capture pipeline (GDI 2026-11-29, DDA 2026-11-29 later): the grabs run
    // on `pipe` and this thread converts, encodes and sends the newest.
    // `cap` is lent to each capture thread, which opens and closes it.
    // After capture failed to open or was lost, `reopen` says when to try
    // again; this thread keeps waking every 100 ms at most meanwhile, so a
    // session that ends or a stop is seen.
    jlh::ScreenCapture cap;
    cap.setGdiCaptureBlt(o.gdiCaptureBlt);
    cap.setDdaOutput(o.captureOutput);
    std::unique_ptr<CaptureThread> pipe;
    Grab grab;
    jlh::ReopenBackoff reopen;
    auto reopenAt = Clock::now();
    // Per stats line: where a frame's time goes, and the gaps between sent
    // frames (the jitter the viewer sees).
    double nv12MsSum = 0, sendMsSum = 0;
    std::vector<double> gaps;
    std::optional<Clock::time_point> prevSend;
    // 2026-11-30, MR02 capture time: the capture time of the picture in
    // `nv12` (0: unknown), each encoded picture's time by its sample time
    // until the encoder hands it back, and per stats line the frames sent
    // with one (capture_timed) and the mean age of a known capture time
    // when its frame went out (capture_to_send_ms_avg).
    uint64_t pictureCaptureUs = 0;
    jlh::CaptureTimeQueue captureTimes;
    // H7b r1 (review of #106, item 2): the same for the visit of the input
    // desktop the picture in `nv12` shows (Grab::desktopVisit; 0: none):
    // once its frame went out, desktopgate::frameSent() may make it the
    // frame the viewer has to show before input goes to that desktop. A
    // frame whose sample time the encoder did not hand back proves nothing.
    uint64_t pictureVisit = 0;
    jlh::CaptureTimeQueue pictureVisits;
    // H7b r3 (review of #106 r3, item 2): the visit is asked again where the
    // picture leaves. A picture of a visit that is over is not encoded; what
    // the encoder gives back of one is not sent; a frame whose visit ends
    // part way stops there (sendOnVisit). Each makes the next frame an IDR
    // of the new visit (needKey), and drops that visit's frames from the
    // NACK cache and its repairs (dropVisit). Logged a few times, then
    // every 100th: "stream.dropped_old_visit where=<picture|encoder|
    // mid_frame> visit=<n> total=<n>".
    const auto oldVisit = [&](const char* where, uint64_t v) {
        needKey = true;
        if (where[0] != 'p') st.netq->dropVisit(streamGen, v, false);
        const uint64_t k = ++st.oldVisitFrames;
        if (k <= 3 || k % 100 == 0)
            logf("stream.dropped_old_visit where=%s visit=%llu total=%llu", where, (unsigned long long)v,
                 (unsigned long long)k);
    };
    uint64_t nCaptureTimed = 0, nCaptureKnown = 0;
    double captureToSendMsSum = 0;
    // H7b: ES_DISPLAY_REQUIRED while a session holds the stream
    // (--keep-display, on by default), asked and given back on this thread
    // only (keep_display.hpp). Logged: "display.keep held|released|FAIL".
    jlh::display::KeepDisplay keepDisplay(o.keepDisplay);
    const auto keepDisplayDo = [&](jlh::display::Request r, const char* reason) {
        if (r == jlh::display::Request::none) return;
        const EXECUTION_STATE before = jlh::display::apply(r);
        const bool ok = before != 0;
        keepDisplay.applied(r, ok);
        if (ok)
            logf("display.keep %s reason=%s", r == jlh::display::Request::hold ? "held" : "released", reason);
        else
            logf("display.keep FAIL request=%s err=%lu (the stream goes on)", jlh::display::requestName(r),
                 (unsigned long)GetLastError());
    };

    while (st.running) {
        if (o.seconds > 0 && msSinceStart() > int64_t(o.seconds) * 1000) break;
        // H3: the stream runs while a control connection holds the session
        // (SessionBroker::current), and goes only to that viewer.
        sv.refresh(*st.broker);
        const bool active = sv.s != nullptr;
        keepDisplayDo(keepDisplay.update(active), active ? "session" : "no_session");
        if (!active) {
            if (streaming) {
                logf("stream.idle reason=no_session");
                streaming = false;
                if (pipe) {
                    pipe->stop();
                    pipe.reset();
                }
                enc.close();
                // Review of #100 r2: capture kept to one output for this
                // stream; the next starts again on the first output.
                cap.newStream();
                reopen = jlh::ReopenBackoff{};  // the next session opens capture at once
                reopenAt = Clock::now();
            }
            Sleep(100);
            continue;
        }
        const jlh::SessionPlan plan = jlh::planSession(streaming, streamGen, sv.s->generation, o.captureOutput);
        if (plan.newSession) {
            // A new session (a new AUTH, a takeover): the viewer gets a
            // fresh IDR before anything else (the Mac newSessionHandler).
            if (!streaming) {
                streamStart = Clock::now();
                prevSend.reset();
            }
            streaming = true;
            needKey = true;
            if (plan.restartCapture) {
                // Review of #100 r3: a takeover is a new stream for capture
                // too, as a session after idle is. Capture closes (the
                // thread owns `cap` until stop()), forgets the output the
                // last viewer's stream kept to, and opens at once on the
                // first output as it is now; --capture-output keeps its pin
                // and its capture.
                if (pipe) {
                    pipe->stop();
                    pipe.reset();
                }
                cap.newStream();
                reopen = jlh::ReopenBackoff{};
                reopenAt = Clock::now();
                if (plan.takeover)
                    logf("capture.new_stream reason=takeover gen=%llu", (unsigned long long)sv.s->generation);
            }
            if (pipe) {
                // The new viewer's first IDR is encoded from a grab begun
                // after this point, never from one begun before (still
                // running or waiting in the slot) nor from the picture
                // converted for the session before.
                pipe->newSession();
            }
            streamGen = sv.s->generation;
            // H6 (the Mac newSessionHandler): the new viewer cannot ask for
            // the frames of the one before, and ABR starts at the ceiling.
            st.netq->clear();
            jl::AbrChange c;
            if (st.abr->newSession(streamGen, c))
                logf("abr.change from=%ukbps to=%ukbps reason=%s gen=%llu", unsigned(c.fromKbps), unsigned(c.toKbps),
                     c.reason.c_str(), (unsigned long long)streamGen);
            logf("stream.start viewer=%s:%u gen=%llu udp=%s", sv.s->peerIp.c_str(), unsigned(kVideoPort),
                 (unsigned long long)streamGen, sv.s->tags ? "tagged" : "no_taggers");
        }
        if (!pipe) {
            const auto now0 = Clock::now();
            if (now0 < reopenAt) {
                std::this_thread::sleep_for(std::min<Clock::duration>(reopenAt - now0, std::chrono::milliseconds(100)));
                continue;
            }
            auto t = std::make_unique<CaptureThread>();
            std::string describe;
            if (!t->start(cap, o.capture, o.fps, false, describe, err)) {
                const auto wait = reopen.failed(err);
                reopenAt = Clock::now() + wait;
                if (reopen.shouldLog())
                    logf("capture.open FAIL %s failures=%llu; retry in %lld ms", err.c_str(),
                         (unsigned long long)reopen.failures(), (long long)wait.count());
                continue;
            }
            pipe = std::move(t);
            logf("capture.open backend=%s %s pipeline=threaded", pipe->backend().c_str(), describe.c_str());
            needKey = true;
        }

        // The newest grab from the capture thread, or wait for one.
        jlh::CapturedFrame f;
        int r = 0;
        if (pipe->take(grab, Clock::now() + interval)) {
            r = 1;
            f = grab.frame();
            reopen.succeeded();
        } else {
            std::string lost;
            if (pipe->lost(lost)) {
                pipe->stop();
                pipe.reset();
                const auto wait = reopen.failed(lost);
                reopenAt = Clock::now() + wait;
                if (reopen.shouldLog())
                    logf("capture.lost %s failures=%llu; reopening in %lld ms", lost.c_str(),
                         (unsigned long long)reopen.failures(), (long long)wait.count());
                continue;
            }
        }
        if (r == 1) {
            const jlh::DesktopRect dr = grab.desktop;
            const jlh::StreamFollow::Change change = follow.take(f.width, f.height, dr);
            if (change.desktop) {
                st.input.setDesktop(dr);  // the pointer lands on the monitor the viewer sees
                logf("input.desktop rect=%d,%d %dx%d", dr.left, dr.top, dr.width, dr.height);
            }
            if (change.size) {
                if (srcW != 0) logf("capture.size from=%dx%d to=%dx%d", srcW, srcH, f.width, f.height);
                srcW = f.width;
                srcH = f.height;
                enc.close();
                // H6 (the Mac captureRestarted): no repairs from the picture
                // size before, and the send cadence starts again.
                st.netq->captureRestarted();
                st.abr->captureRestarted();
            }
            int w = 0, h = 0;
            jlh::fitEven(srcW, srcH, o.maxW, o.maxH, w, h);
            nv12.resize(size_t(w) * h * 3 / 2);
            const auto c0 = Clock::now();
            jlh::bgraToNv12(f.bgra, f.width, f.height, f.stride, nv12.data(), w, h);
            nv12MsSum += msBetween(c0, Clock::now());
            pictureCaptureUs = f.captureUs;
            pictureVisit = grab.desktopVisit;
            ++nConverted;
            st.streamW = w;
            st.streamH = h;
            if (!snapshotDone && Clock::now() - streamStart > std::chrono::seconds(10)) {
                snapshotDone = true;
                logf("stream.snapshot %s %s size=%dx%d", o.snapshotPath.c_str(),
                     writeBmp(o.snapshotPath, f) ? "written" : "FAILED", f.width, f.height);
            }
        }
        if (!pipe->hasPicture()) continue;  // a picture of this session
        const auto now = Clock::now();
        const bool keyAsked = st.keyframeRequested.load() && now - lastKey >= std::chrono::milliseconds(kKeyframeMinGapMs);
        const bool stale = now - lastSend >= std::chrono::milliseconds(kStaticRefreshMs);
        if (r != 1 && !keyAsked && !stale && !needKey) continue;
        // H7b r3 (item 2): not a picture of a visit that is over; the next
        // one handed out is of the new visit.
        if (!jlh::desktopgate::visitHolds(pictureVisit)) {
            oldVisit("picture", pictureVisit);
            continue;
        }

        const int bitrate = st.bitrateMbps.load();
        if (bitrate != ceilingMbps) {
            // H6: VIDEO_CONFIG moved the bitrate: that is ABR's ceiling now
            // (the Mac restarts its video service with it).
            ceilingMbps = bitrate;
            jl::AbrChange c;
            if (st.abr->setCeiling(uint32_t(bitrate) * 1000U, c))
                logf("abr.change from=%ukbps to=%ukbps reason=%s", unsigned(c.fromKbps), unsigned(c.toKbps),
                     c.reason.c_str());
        }
        // H6: the encoder runs at ABR's bitrate less the audio reserve; the
        // pacer and the repair budget follow the whole (the Mac
        // VideoStreamService.applyBitrate).
        const uint32_t totalKbps = st.abr->currentKbps();
        const uint32_t videoKbps = jlh::netq::videoKbps(totalKbps, o.audio);
        bool reopenEnc = !enc.isOpen() || encodedBitrate != bitrate;
        if (!reopenEnc && totalKbps != appliedKbps) {
            if (enc.setBitrateKbps(int(videoKbps), err)) {
                ++rateSets;
                st.pacer->setBitrate(jlh::netq::paceBitrateMbps(totalKbps));
                st.netq->setTotalKbps(totalKbps);
                logf("encoder.rate total_kbps=%u video_kbps=%u from_kbps=%u pace_mbps=%.0f", unsigned(totalKbps),
                     unsigned(videoKbps), unsigned(appliedKbps), st.pacer->mbps());
                appliedKbps = totalKbps;
            } else {
                ++rateSetErrors;
                logf("encoder.rate FAIL %s total_kbps=%u; reopening", err.c_str(), unsigned(totalKbps));
                reopenEnc = true;
            }
        }
        if (reopenEnc) {
            int w = 0, h = 0;
            jlh::fitEven(srcW, srcH, o.maxW, o.maxH, w, h);
            jlh::EncoderConfig ec{w, h, o.fps, bitrate, o.fps};
            ec.bitrateKbps = int(videoKbps);
            captureTimes.clear();  // nothing the encoder held comes back from a new one
            pictureVisits.clear();
            if (!enc.open(ec, err)) {
                logf("encoder.open FAIL %s", err.c_str());
                Sleep(1000);
                continue;
            }
            encodedBitrate = bitrate;
            appliedKbps = totalKbps;
            st.pacer->setBitrate(jlh::netq::paceBitrateMbps(totalKbps));
            st.netq->setTotalKbps(totalKbps);
            needKey = true;
            logf("encoder.open mf_software_h264 size=%dx%d (source %dx%d) fps=%d bitrate_mbps=%d gop=%d "
                 "video_kbps=%u abr_kbps=%u",
                 w, h, srcW, srcH, o.fps, bitrate, o.fps, unsigned(videoKbps), unsigned(totalKbps));
        }
        bool forceKey = needKey || keyAsked;
        if (keyAsked) st.keyframeRequested = false;
        bool key = false;
        const auto t0 = Clock::now();
        const int64_t sampleTime = int64_t(frameIndex++) * 10'000'000 / o.fps;
        // Only a picture new from capture has a capture time: a static
        // refresh or a keyframe of the picture again is not stamped.
        captureTimes.push(sampleTime, r == 1 ? pictureCaptureUs : 0);
        // A refresh is the same picture, of the same visit.
        pictureVisits.push(sampleTime, pictureVisit);
        int64_t outTime = -1;
        if (!enc.encode(nv12.data(), sampleTime, forceKey, au, key, err, &outTime)) {
            logf("encoder.error %s; reopening", err.c_str());
            enc.close();
            Sleep(100);
            continue;
        }
        encMsSum += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        if (au.empty()) continue;
        const uint64_t captureUs = outTime >= 0 ? captureTimes.take(outTime) : 0;
        const uint64_t visit = outTime >= 0 ? pictureVisits.take(outTime) : 0;
        // H7b r3 (item 2): the encoder gave back a picture it took on a visit
        // that is over (or one whose visit is not known, in follow mode):
        // not sent, and the next frame is an IDR of the new visit.
        if (!jlh::desktopgate::visitHolds(visit)) {
            oldVisit("encoder", visit);
            continue;
        }
        if (key) { ++nKeys; lastKey = Clock::now(); needKey = false; }
        else if (needKey) continue;  // nothing but a keyframe may start a stream
        // Not to a session that ended while this frame was encoded: the
        // next one starts with its own IDR (top of the loop).
        sv.refresh(*st.broker);
        if (!sv.s || sv.s->generation != streamGen) {
            ++nSessionDrops;
            continue;
        }
        // The capture time goes on the wire only to a viewer that asked
        // for it in this session (VIDEO_CONFIG caps 0x10).
        const uint64_t wireCaptureUs = st.captureTimeOptIn.reads(sv.s->generation) ? captureUs : 0;
        const auto s0 = Clock::now();
        // H7b r3 (items 1 and 2): the frame counts as sent for the desktop
        // gate (frameSent) inside send(), once all of its packets went.
        const auto frameSent = sender.send(au, key, *st.broker, *sv.s, sv.addr, wireCaptureUs, visit);
        nPackets += frameSent.sent;
        if (frameSent.cut) {
            // H3 r2: the session moved mid-frame; the rest was not sent.
            ++nSessionDrops;
            continue;
        }
        if (frameSent.held) {
            // H7b r3 (item 2): the visit ended mid-frame; the rest was not sent.
            oldVisit("mid_frame", visit);
            continue;
        }
        ++nEncoded;
        lastSend = Clock::now();
        sendMsSum += msBetween(s0, lastSend);
        if (wireCaptureUs) ++nCaptureTimed;
        if (captureUs) {
            const uint64_t sentUs = jlh::audio::LoopbackSource::nowUs();
            ++nCaptureKnown;
            captureToSendMsSum += sentUs > captureUs ? double(sentUs - captureUs) / 1000.0 : 0.0;
        }
        if (prevSend) gaps.push_back(msBetween(*prevSend, lastSend));
        prevSend = lastSend;

        if (Clock::now() >= statsAt) {
            const double secs = 1.0 + std::chrono::duration<double>(Clock::now() - statsAt).count();
            statsAt = Clock::now() + std::chrono::seconds(1);
            const uint64_t sendFail = sender.takeFailed();
            sendFailTotal += sendFail;
            // 2026-11-29: the capture pipeline's numbers, after backend= so
            // the fields before it read as they did. capture_ms is the BitBlt
            // (GDI) or the acquire, its wait for a new frame included (DDA);
            // copy_ms is the copy out of the DIB section or staging texture.
            // H7a, review of #102 r2: capture_total, last, is every frame the
            // capture thread handed out since the host started (as on the
            // desktop.gate lines), so a frame handed out while the gate is
            // closed shows as a count that moved.
            const auto c = pipe->takeCounters();
            const uint64_t nCaptured = c.grabs, capDropped = c.dropped;
            const double capMs = c.grabs ? c.grabMs / double(c.grabs) : 0.0;
            const double copyMs = c.grabs ? c.copyMs / double(c.grabs) : 0.0;
            const double gapMax = gaps.empty() ? 0.0 : *std::max_element(gaps.begin(), gaps.end());
            const double gapP50 = jlh::percentile(gaps, 0.5), gapP90 = jlh::percentile(gaps, 0.9);
            // Review of #104 r15: the desktop gate's record, last ("" with
            // the gate off; desktop_gate_win.hpp). Read here, before logf,
            // as it takes the gate's lock.
            const std::string gateRecord = jlh::desktopgate::recordText();
            logf("stats size=%dx%d source=%dx%d capture_fps=%.1f sent_fps=%.1f mbps=%.2f keyframes=%llu "
                 "keyframe_requests=%llu enc_ms_avg=%.1f packets=%llu send_fail=%llu send_fail_total=%llu "
                 "send_err=%d control_conns=%d pings=%llu input=%llu input_fail=%llu input_ignored=%llu input_up_held=%llu "
                 "input_takeover=%llu input_owner_voided=%llu input_dropped=%llu input_up_retry=%llu input_silenced=%llu input_up_pending=%llu "
                 "input_malformed=%llu input_err=%lu pointer_udp=%llu pointer_udp_stale=%llu pointer_udp_not_owner=%llu "
                 "pointer_udp_up_pending=%llu pointer_udp_legacy_off=%llu pointer_sync=%llu cursor_sent=%llu "
                 "cursor_fail=%llu cursor_changes=%llu auth_fail=%llu auth_rejected=%llu auth_old_viewer=%llu "
                 "auth_resume_refused=%llu replaced=%llu udp_no_session=%llu udp_rejected=%llu udp_bad_tag=%llu "
                 "udp_bad=%llu udp_replay=%llu udp_stale=%llu udp_late_ok=%llu pong_drops=%llu udp_send_dropped=%llu "
                 "session_drops=%llu audio_requests=%llu audio_ignored=%llu audio_packets=%llu audio_send_fail=%llu "
                 "audio_session_drops=%llu audio_encode_err=%llu audio_device_changes=%llu "
                 "backend=%s pipeline=%s capture_ms_avg=%.1f copy_ms_avg=%.1f nv12_ms_avg=%.1f send_ms_avg=%.1f "
                 "gap_ms_p50=%.1f gap_ms_p90=%.1f gap_ms_max=%.1f capture_dropped=%llu capture_timed=%llu "
                 "capture_to_send_ms_avg=%.1f capture_total=%llu input_keys=%llu input_keys_fail=%llu "
                 "key_hkl=0x%llx agent_hkl=0x%llx key_layout_differs=%u%s",
                 st.streamW.load(), st.streamH.load(), srcW, srcH, nCaptured / secs, nEncoded / secs,
                 sender.takeBytes() * 8.0 / 1e6 / secs, (unsigned long long)nKeys,
                 (unsigned long long)st.keyframeRequests.load(), nEncoded ? encMsSum / nEncoded : 0.0,
                 (unsigned long long)nPackets, (unsigned long long)sendFail, (unsigned long long)sendFailTotal,
                 sender.takeFailError(), st.controlConnections.load(), (unsigned long long)st.pings.load(),
                 (unsigned long long)st.input.injected(), (unsigned long long)st.input.failed(),
                 (unsigned long long)st.input.ignored(), (unsigned long long)st.input.upsHeld(),
                 (unsigned long long)st.inputTakeovers.load(), (unsigned long long)st.inputOwnerVoided.load(),
                 (unsigned long long)st.inputDropped.load(), (unsigned long long)st.inputUpRetried.load(), (unsigned long long)st.inputSilenced.load(),
                 (unsigned long long)st.inputUpPending.load(), (unsigned long long)st.inputMalformed.load(),
                 st.input.lastError(), (unsigned long long)st.pointerUdp.load(),
                 (unsigned long long)st.pointerUdpStale.load(), (unsigned long long)st.pointerUdpNotOwner.load(),
                 (unsigned long long)st.pointerUdpUpPending.load(), (unsigned long long)st.pointerUdpLegacyOff.load(),
                 (unsigned long long)st.pointerSyncs.load(),
                 (unsigned long long)st.cursorSent.load(),
                 (unsigned long long)st.cursorSendFail.load(), (unsigned long long)st.cursorChanges.load(),
                 (unsigned long long)st.auth->counters->failures.load(),
                 (unsigned long long)st.auth->counters->rejected.load(),
                 (unsigned long long)st.auth->counters->oldViewers.load(),
                 (unsigned long long)st.broker->resumesRefused(), (unsigned long long)st.broker->replaced(),
                 (unsigned long long)st.udpNoSession.load(), (unsigned long long)st.udpRejected.load(),
                 (unsigned long long)st.mrm1BadTag->total(), (unsigned long long)st.udpBad.load(),
                 (unsigned long long)st.udpReplay.load(), (unsigned long long)st.udpStale.load(),
                 (unsigned long long)st.udpLateOk.load(), (unsigned long long)st.pongDrops.load(),
                 (unsigned long long)st.sendDrops->total(), (unsigned long long)nSessionDrops,
                 (unsigned long long)st.audioRequests.load(), (unsigned long long)st.audioIgnored.load(),
                 (unsigned long long)st.audioPackets.load(), (unsigned long long)st.audioSendFail.load(),
                 (unsigned long long)st.audioSessionDrops.load(), (unsigned long long)st.audioEncodeErr.load(),
                 (unsigned long long)st.audioDeviceChanges.load(), pipe->backend().c_str(),
                 "threaded", capMs, copyMs, nConverted ? nv12MsSum / double(nConverted) : 0.0,
                 nEncoded ? sendMsSum / double(nEncoded) : 0.0, gapP50, gapP90, gapMax,
                 (unsigned long long)capDropped, (unsigned long long)nCaptureTimed,
                 nCaptureKnown ? captureToSendMsSum / double(nCaptureKnown) : 0.0,
                 (unsigned long long)jlh::desktopgate::framesOut(), (unsigned long long)st.input.keysIn(),
                 (unsigned long long)st.input.keysFailed(), (unsigned long long)st.input.keyLayout(),
                 (unsigned long long)st.input.agentLayout(), unsigned(st.input.layoutDiffers()),
                 gateRecord.c_str());
            nEncoded = nKeys = nPackets = nConverted = nCaptureTimed = nCaptureKnown = 0;
            encMsSum = nv12MsSum = sendMsSum = captureToSendMsSum = 0;
            gaps.clear();
            logNetStats(st, appliedKbps, rateSets, rateSetErrors);  // H6
            logFileStats(st);  // H5
        }
    }
    keepDisplayDo(keepDisplay.stop(), "host_stop");
    if (pipe) pipe->stop();
    enc.close();
}

SOCKET listenOn(const in_addr& addr, uint16_t port, int type) {
    if (type == SOCK_DGRAM) {
        // H3 r3: non-blocking (pongs and the cursor go out of it).
        int err = 0;
        const SOCKET u = jlh::auth::openUdpSocket(addr.s_addr, htons(port), 0, true, &err);
        if (u == INVALID_SOCKET) logf("net.bind FAIL %s:%u err=%d", ipString(addr).c_str(), unsigned(port), err);
        return u;
    }
    SOCKET s = socket(AF_INET, type, type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr = addr;
    a.sin_port = htons(port);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || (type == SOCK_STREAM && listen(s, 16) != 0)) {
        logf("net.bind FAIL %s:%u err=%d", ipString(addr).c_str(), unsigned(port), WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

// H3: the connection settings window. Not elevated: this exe again with one
// UAC prompt, and this process ends. Started from Explorer or a shortcut
// (a console of its own, nothing else on it): the console goes away.
int runSettings() {
    if (!jlh::config::isElevated()) {
        if (jlh::config::relaunchElevated(L"--connection-settings")) return 0;
        std::fprintf(stderr, "JerisLinkHost: the connection settings need administrator rights (UAC refused, "
                             "error %lu)\n", GetLastError());
        return 77;
    }
    DWORD pids[2];
    if (GetConsoleProcessList(pids, 2) == 1) FreeConsole();
    return jlh::settingsui::runConnectionSettings(jlh::config::Location{});
}

// H5: "--send-to <items>" (Explorer's Send to > JerisLink, not elevated):
// asks the running host over its pipe, a dialog when nothing was sent.
// "--install-send-to": puts JerisLink (this exe) in the user's Send to menu.
// Neither needs administrator rights. The paths come from the wide command
// line.
int runSendToCommand() {
    int n = 0;
    LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!w) return 64;
    const std::vector<std::wstring> args(w, w + n);
    LocalFree(w);
    // Started from Explorer, the console is this run's own: it goes away.
    DWORD pids[2];
    if (GetConsoleProcessList(pids, 2) == 1) FreeConsole();
    if (args.size() >= 2 && args[1] == L"--install-send-to") {
        const int rc = jlh::fileswin::installSendTo();
        std::printf("install-send-to %s\n", rc == 0 ? "ok" : "failed");
        return rc;
    }
    return jlh::fileswin::runSendTo(jl::sendto::parseArgs(args));
}

// H5: a Send to request on the host's pipe (its server thread): the items
// as push files, opened as the user may read them, then the newest file
// session's viewer is asked (PushBroker::submit, at most kPushWaitMs).
jl::sendto::Reply onSendTo(State& st, std::vector<std::wstring>&& items) {
    st.files->update([](jlh::files::Shared::Stats& s) { ++s.sendToRequests; });
    jlh::fileswin::PushBuild built = jlh::fileswin::buildPush(*st.user, items);
    if (built.refused) {
        // The step that refused it, the item (0-based) and, for "open", the
        // NTSTATUS (review of #102, item 6). Never the path: it is the
        // user's.
        logf("sendto.request items=%zu result=%s step=%s item=%zu status=0x%08lx", items.size(),
             jl::sendto::name(*built.refused), built.step ? built.step : "unknown", built.item,
             (unsigned long)built.status);
        return *built.refused;
    }
    const auto job = std::make_shared<jlh::files::PushJob>(std::move(built.files));
    const jlh::files::PushReply r = st.pushBroker->submit(job);
    logf("sendto.request items=%zu result=%s", items.size(), jlh::files::pushReplyName(r));
    return jlh::fileswin::pipeReply(r);
}

// H8 (design D12): "--autostart status" prints whether the JerisLinkHost
// service starts with Windows: "autostart on|off|disabled" (exit 0), or
// "autostart no_service|unknown" (exit 1). "--autostart on|off" changes it
// (administrator rights: 77 without them; 1 when it fails; the service is
// neither started nor stopped).
int runAutostart(int argc, char** argv) {
    namespace as = jlh::autostart;
    const std::string what = argc == 3 ? argv[2] : "";
    if (what != "on" && what != "off" && what != "status") {
        std::fprintf(stderr, "usage: JerisLinkHost --autostart on|off|status\n");
        return 64;
    }
    if (what != "status") {
        if (!jlh::config::isElevated()) {
            std::fprintf(stderr, "JerisLinkHost: --autostart %s needs administrator rights\n", what.c_str());
            return 77;
        }
        const DWORD e = as::set(what == "on");
        if (e != 0) {
            std::fprintf(stderr, "JerisLinkHost: autostart %s failed: %s (error %lu)\n", what.c_str(),
                         e == ERROR_SERVICE_DOES_NOT_EXIST ? "no JerisLinkHost service" : "the SCM refused",
                         (unsigned long)e);
            return 1;
        }
    }
    DWORD e = 0;
    const as::State s = as::query(&e);
    if (s == as::State::unknown) std::printf("autostart unknown (error %lu)\n", (unsigned long)e);
    else std::printf("autostart %s\n", as::name(s));
    return s == as::State::no_service || s == as::State::unknown ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    // H5: Explorer's Send to (not elevated, a wide command line).
    if (argc >= 2 && (std::strcmp(argv[1], "--send-to") == 0 || std::strcmp(argv[1], "--send-to-too-many") == 0 ||
                      std::strcmp(argv[1], "--install-send-to") == 0)) {
        return runSendToCommand();
    }
    // H7a, review of #102 (item 1): the install script asks the build's own
    // exe whether the copy it is about to register as a service is safe
    // (the service's own start check), before the service exists.
    if (argc >= 2 && std::strcmp(argv[1], "--check-service-path") == 0) return jlh::service::checkServicePath();
    // Review of #102 (round 2, item 1): and, before it writes anything,
    // whether it may make or use the install folder.
    if (argc >= 2 && std::strcmp(argv[1], "--check-service-folder") == 0) return jlh::service::checkServiceFolder();
    // H8: the service's start type (開機自動啟動).
    if (argc >= 2 && std::strcmp(argv[1], "--autostart") == 0) return runAutostart(argc, argv);
    // H7a: the service. The host options after --service are its agent's;
    // the service refuses to start on any the host would refuse.
    if (argc >= 2 && std::strcmp(argv[1], "--service") == 0) {
        const std::vector<std::string> rest(argv + 2, argv + argc);
        return jlh::service::runService(rest, [](const std::vector<std::string>& args, std::string& why) {
            std::vector<char*> av{const_cast<char*>("JerisLinkHost")};
            for (const auto& a : args) av.push_back(const_cast<char*>(a.c_str()));
            Options checked;
            return parseArgs(int(av.size()), av.data(), checked, why);
        });
    }
    Options o;
    std::string err;
    if (!parseArgs(argc, argv, o, err)) {
        std::fprintf(stderr, "JerisLinkHost: %s\n", err.c_str());
        std::fprintf(stderr,
                     "usage: JerisLinkHost [--bind <tailnet ip>] [--fps N] [--bitrate Mbps] [--max-size WxH] "
                     "[--capture auto|dda|gdi] [--capture-output N|\\\\.\\DISPLAYn] [--gdi-captureblt on|off] [--log file] [--seconds N] "
                     "[--snapshot file.bmp] [--no-audio] [--keep-display on|off]\n"
                     "       JerisLinkHost --connection-settings\n"
                     "       JerisLinkHost --probe [--capture ...] [--capture-output ...] [--snapshot file.bmp]\n"
                     "       JerisLinkHost --video-bench N [--capture ...] [--capture-output ...] [--gdi-captureblt on|off] [--fps N] [--bitrate Mbps] "
                     "[--max-size WxH]\n"
                     "       JerisLinkHost --audio-probe N [--audio-probe-keepalive-fault FROM-TO] [--log file]\n"
                     "       JerisLinkHost --send-to <files>\n"
                     "       JerisLinkHost --install-send-to\n"
                     "       JerisLinkHost --autostart on|off|status\n"
                     "       JerisLinkHost --service [host options] (as a Windows service only)\n");
        return 64;
    }
    if (o.agent && !jlh::service::processIsSystem()) {
        std::fprintf(stderr, "JerisLinkHost: --agent is started by the JerisLinkHost service only\n");
        return 64;
    }
    if (o.connectionSettings) return runSettings();
    if (!o.logPath.empty()) gLogFile = std::fopen(o.logPath.c_str(), "a");
    // Physical pixels on HiDPI screens: duplication and GDI see the real mode.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) || FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        logf("init FAIL com/mf");
        return 1;
    }
    logf("JerisLinkHost %s (H5: capture + MF software H.264 + MR02 + SendInput + cursor shape + password + "
         "loopback Opus audio + clipboard text and files)",
         JERISLINK_VERSION_STRING);
    if (o.agent) {
        logf("agent.identity %s", jlh::service::processIdentity().c_str());
        // Review of #102 (item 4): each switch of the input desktop is
        // logged (desktop_gate_win.hpp). H7b: in follow mode (the default)
        // capture and input follow it onto the UAC prompt, the lock screen
        // and the sign-in screen; SecureDesktop "pause" keeps H7a's gate
        // (only the user's own desktop, unlocked, is captured and driven).
        // A settings key that could not be read, or a value nobody knows,
        // is pause.
        const jlh::config::Settings early = jlh::config::readSettings(jlh::config::Location{});
        bool badMode = false;
        const jlh::service::SecureDesktopMode mode = jlh::service::secureDesktopModeFrom(
            early.secureDesktop, early.secureDesktopSet, badMode);
        jlh::desktopgate::enable([](const std::string& line) { logf("%s", line.c_str()); }, mode);
        logf("agent.desktop_gate on mode=%s%s", jlh::service::secureDesktopModeName(mode),
             badMode ? " setting=unknown" : "");
    }
    if (o.probe) {
        const int rc = runProbe(o);
        MFShutdown();
        return rc;
    }
    if (o.audioProbeSeconds > 0) {
        const int rc = runAudioProbe(o.audioProbeSeconds, o.audioFaultFrom, o.audioFaultTo);
        MFShutdown();
        return rc;
    }
    if (o.videoBenchSeconds > 0) {
        const int rc = runVideoBench(o);
        MFShutdown();
        return rc;
    }

    // H3: the password key is readable by SYSTEM and Administrators only.
    if (!jlh::config::isElevated()) {
        logf("host.not_elevated: run JerisLinkHost as administrator; nothing listens");
        MFShutdown();
        return 77;
    }
    const jlh::config::Location loc;
    const jlh::config::Settings settings = jlh::config::readSettings(loc);
    if (!gLogFile && !settings.logPath.empty()) {
        gLogFile = std::fopen(settings.logPath.c_str(), "a");
        if (!gLogFile) logf("host.log_open FAIL path=%s errno=%d", settings.logPath.c_str(), errno);
    }
    if (!settings.problem.empty()) logf("host.settings_problem %s (defaults used)", settings.problem.c_str());

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    static State st;
    gState = &st;
    st.opt = o;
    st.bitrateMbps = o.bitrateMbps;
    const auto logLine = [](const std::string& s) { logf("%s", s.c_str()); };
    const auto monoSeconds = [] {
        return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
    };

    // The password, the whitelist and the blacklist (registry), before
    // anything listens (D9: no password, no listening).
    static jlh::config::RegistryBlocklist blocklist(loc);
    static jlh::config::RegistryPendingBlocks journal(loc);
    static jlh::config::RegistryFailureLog failureStore(loc);
    static jlh::config::RegistryPolicySource policySource(loc);
    static jlh::auth::AuthGuard guard({}, blocklist, &journal, jlh::auth::AuthGuard::defaultHooks(logLine));
    static jlh::auth::SessionBroker broker(jlh::auth::win::tagsFactory(), logLine);
    static jlh::auth::AuthLogThrottle throttle(monoSeconds, logLine);
    static jlh::auth::AuthFailureLog failureLog(failureStore);
    static jlh::auth::AuthCounters counters;
    static jlh::auth::BadTagLog mrm1BadTag("mrm1", monoSeconds, logLine);
    static jlh::auth::SendDropLog sendDrops(monoSeconds, logLine);
    static jlh::settings::PolicyHolder holder(policySource, guard, broker, logLine);
    holder.load();
    if (!holder.passwordSet()) {
        logf("auth.no_password: set one with JerisLinkHost --connection-settings; nothing listens");
        MFShutdown();
        return 78;
    }

    // Where to listen (D11): --bind, else the registry's BindIP, else this
    // PC's lowest tailnet IPv4; with none up yet, wait for one.
    jlh::settings::ListenPlan plan;
    for (bool waitLogged = false;;) {
        if (!o.bindIp.empty()) {
            plan = jlh::settings::resolveListen("tailnet", o.bindIp, jlh::config::localIpv4());
        } else {
            plan = jlh::settings::resolveListen(settings.listenMode, settings.bindIp, jlh::config::localIpv4());
        }
        if (plan.kind == jlh::settings::ListenPlan::NotConfigured) {
            logf("net.listen_not_configured %s; nothing listens", plan.why.c_str());
            MFShutdown();
            return 78;
        }
        if (plan.kind == jlh::settings::ListenPlan::Ready) break;
        if (!waitLogged) {
            waitLogged = true;
            logf("net.waiting %s; trying again every 2 s", plan.why.c_str());
        }
        Sleep(2000);
    }
    st.bindIp = plan.bindIp;
    parseIpv4(st.bindIp, st.bindAddr);

    static jlh::auth::AuthEnv env;
    env.hmac = jlh::auth::win::hmac;
    env.random = jlh::auth::win::random;
    env.guard = &guard;
    env.broker = &broker;
    env.failureLog = &failureLog;
    env.authLog = &throttle;
    env.counters = &counters;
    env.log = logLine;
    env.wallNow = [] { return int64_t(std::time(nullptr)); };
    env.stopping = [] { return !gState->running.load(); };
    env.policy = [] { return holder.snapshot(); };
    env.refreshPolicy = [] { holder.refresh(false); };
    env.endpoint = st.bindIp + ":" + std::to_string(kControlPort);
    st.auth = &env;
    st.broker = &broker;
    // A void (a takeover, a password or whitelist change, a block) retires
    // a voided input owner at once: its keys and buttons go up, its MRM1
    // socket is unbound, and an injection of it already past its check
    // finishes before the void returns (InputClaims::retire). Review of
    // #106 r6 (item 3): so does a clipboard write of a voided viewer that
    // passed its check, and none starts after (VoidFence).
    broker.onVoid([] {
        st.clipboardFence.voided();
        bool retired = false;
        const size_t n = st.claims.retire([](uint64_t o) { return st.broker->live(o); },
                                          [](uint16_t v) { return st.input.upKey(v); },
                                          [](uint8_t b) { return st.input.upButton(b); }, &retired);
        if (retired) {
            ++st.inputOwnerVoided;
            logf("input.owner_voided released=%zu still_held=%s", n, st.claims.anyHeld() ? "yes" : "no");
        }
    });
    st.guard = &guard;
    st.mrm1BadTag = &mrm1BadTag;
    st.sendDrops = &sendDrops;
    // H5: every file action runs inside the user's context: the user's own
    // unelevated rights (host_user_context.hpp). Run by hand, made from the
    // host's own token; H7a's agent (SYSTEM), from the token of the user
    // logged on to its session.
    static jlh::SelfContext selfUser;
    static std::optional<jlh::SessionContext> sessionUser;
    if (o.agent) {
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        sessionUser.emplace(session);
    }
    jlh::UserContext& user = o.agent ? static_cast<jlh::UserContext&>(*sessionUser) : selfUser;
    static jlh::fileswin::Memory fileMemory;
    static jlh::files::Shared files;
    static jlh::files::PushBroker pushBroker(jlh::files::monoMs, logLine);
    st.user = &user;
    st.fileMemory = &fileMemory;
    st.files = &files;
    st.pushBroker = &pushBroker;
    {
        const std::string failed = o.agent ? sessionUser->failure() : selfUser.failure();
        logf("files.user_context token=%s%s%s", o.agent ? sessionUser->tokenKind() : selfUser.tokenKind(),
             failed.empty() ? "" : " failed=", failed.c_str());
    }
    {
        // The staging ledger's key: "machine" when the elevated host keeps
        // it in HKLM out of the user's reach, else "run" and why. Loaded
        // before the port is taken: a second host started at the same time
        // waits its turn and gets the same key (loadLedgerKey).
        const jlh::fileswin::LedgerKey& key = jlh::fileswin::ledgerKey(user);
        logf("files.ledger_key=%s%s%s%s", key.source.c_str(), key.made ? " made=first" : "",
             key.why.empty() ? "" : " why=", key.why.c_str());
    }
    // H5: Send to on this PC ("--send-to" runs of this exe, not elevated).
    // The pipe is owned by Administrators (the client checks that), and a
    // request is taken only from this user in this session. H7a's agent:
    // the pipe of the user logged on to its session, none at the sign-in
    // screen.
    static jl::sendto::Server sendToServer;
    jl::sendto::ServerOptions sendToOptions;
    sendToOptions.owner = L"BA";
    sendToOptions.trustClient = [](HANDLE pipe) {
        const bool ok = gState->opt.agent ? jlh::fileswin::clientIsUser(pipe, *gState->user)
                                          : jlh::fileswin::clientIsUser(pipe);
        if (!ok) {
            ULONG session = ULONG(-1);
            GetNamedPipeClientSessionId(pipe, &session);
            logf("sendto.refused reason=client session=%ld", session == ULONG(-1) ? -1l : long(session));
        }
        return ok;
    };
    const std::wstring pipeUser = o.agent ? user.userSid() : L"self";
    if (pipeUser.empty()) {
        logf("sendto.pipe=off reason=no_user");
    } else {
        // The agent runs as SYSTEM; the console user's "--send-to" opens the pipe.
        if (o.agent) sendToOptions.clientSid = pipeUser;
        const bool sendToOn = sendToServer.start(
            o.agent ? jlh::fileswin::hostPipeName(pipeUser) : jlh::fileswin::hostPipeName(),
            [](std::vector<std::wstring>&& items) { return onSendTo(*gState, std::move(items)); },
            std::move(sendToOptions));
        logf("sendto.pipe=%s err=%lu", sendToOn ? "on" : "off", sendToOn ? 0ul : (unsigned long)sendToServer.error());
    }
    SetConsoleCtrlHandler(onConsoleCtrl, TRUE);

    SOCKET ctl = listenOn(st.bindAddr, kControlPort, SOCK_STREAM);
    SOCKET mrm1 = listenOn(st.bindAddr, kMrm1Port, SOCK_DGRAM);
    int videoErr = 0;
    SOCKET video = jlh::auth::openUdpSocket(st.bindAddr.s_addr, 0, 4 << 20, false, &videoErr);
    if (video == INVALID_SOCKET) logf("net.bind FAIL %s:0 (video) err=%d", st.bindIp.c_str(), videoErr);
    if (ctl == INVALID_SOCKET || mrm1 == INVALID_SOCKET || video == INVALID_SOCKET) return 2;
    st.mrm1Sock = mrm1;
    st.videoSock = video;
    // H6: NACK repairs, ABR and the pacer they share (host_netq.hpp); the
    // test link only when a --test-* flag asked for it.
    static jlh::netq::Retransmitter netq(o.nack, uint32_t(o.bitrateMbps) * 1000U, 1000.0 / o.fps);
    static jlh::netq::AbrHost abr(o.abr, uint32_t(o.bitrateMbps) * 1000U, 1000.0 / o.fps);
    static SharedPacer pacer(jlh::netq::paceBitrateMbps(uint32_t(o.bitrateMbps) * 1000U));
    static std::unique_ptr<jlh::netq::TestLink> testLink;
    if (o.testDropPct > 0 || o.testLinkMbps > 0) {
        testLink = std::make_unique<jlh::netq::TestLink>(o.testDropPct, o.testLinkMbps, uint64_t(GetTickCount64()));
        logf("test.link drop_pct=%.1f link_mbps=%d TEST ONLY: video packets are lost on purpose", o.testDropPct,
             o.testLinkMbps);
    }
    st.netq = &netq;
    st.abr = &abr;
    st.pacer = &pacer;
    st.testLink = testLink.get();
    // Settings changes (the window, regedit): the password or whitelist
    // voids every connection, a blacklisted address loses its own at once.
    static jlh::config::PolicyWatcher watcher(loc, [] { holder.tick(); });
    logf("listening control=tcp:%s:%u mrm1=udp:%s:%u video_to=<session viewer>:%u mode=%s auth=password "
         "whitelist=%zu fps=%d bitrate_mbps=%d max=%dx%d audio=%s nack=%s abr=%s keep_display=%s",
         st.bindIp.c_str(), unsigned(kControlPort), st.bindIp.c_str(), unsigned(kMrm1Port), unsigned(kVideoPort),
         plan.mode.c_str(), settings.whitelist.size(), o.fps, o.bitrateMbps, o.maxW, o.maxH,
         o.audio ? "on_request" : "off", o.nack ? "on" : "off", o.abr ? "on" : "off",
         o.keepDisplay ? "on" : "off");
    std::thread(controlListener, std::ref(st), ctl).detach();
    std::thread(mrm1Listener, std::ref(st), mrm1).detach();
    std::thread(resendLoop, std::ref(st)).detach();  // H6
    std::thread(cursorLoop, std::ref(st)).detach();
    std::thread(inputRetryLoop, std::ref(st)).detach();
    if (o.audio) std::thread(audioLoop, std::ref(st)).detach();
    videoLoop(st);
    st.running = false;
    closesocket(ctl);
    closesocket(mrm1);
    closesocket(video);
    logf("exit");
    MFShutdown();
    // Connection threads are detached and may sit in recv(): leave now.
    std::fflush(nullptr);
    ExitProcess(0);
}
