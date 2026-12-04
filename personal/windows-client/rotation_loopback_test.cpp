// Windows loopback test for issue #99 (review of #100 r2, item 2): the real
// viewer (Jerislink.exe, CPU decode, the GDI presenter) against a fake host on
// 127.0.0.1 that sends real H.264 (the Windows host's Media Foundation
// encoder and its MR02 packetizer) at 1280x720, then turns its output to
// 720x1280 the way the Windows host does after a rotation (host_main.cpp: the
// encoder reopened at the new size, an IDR first, frame ids carried on, no new
// VIDEO_CONFIG), all on the one connection. Checked on the real window and
// the real wire:
//  - the picture after the rotation is 720x1280: the viewer log (decoder SPS,
//    present.source_active, input.remote_size) and a PrintWindow picture of
//    the window (the black bars move from top and bottom to the sides; the
//    two markers sit where a 720x1280 picture puts them);
//  - where the mouse lands: WM_MOUSEMOVE, WM_LBUTTONDOWN and WM_LBUTTONUP
//    posted to the window at the point over a known pixel give MRC1
//    0x24/0x25 on the control socket, and that position, through the host's
//    own normToDesktop(), is that pixel of the portrait desktop (and was the
//    landscape pixel before the rotation);
//  - the connection was not reopened: one control connection for the whole
//    session (the one that took VIDEO_CONFIG carries both clicks), no TCP
//    connection of any kind accepted after the rotation, no
//    control.startup_retry or session.end in the viewer log, a single
//    FIRST_PRESENT, and its SUMMARY says control_reconnects=0.
//
// The fake host answers the ACK without HOST_INFO (a host the viewer takes
// for a Mac), so the pointer travels over the control socket where the test
// reads it; the position bytes come from the same sendAbsolutePointer() /
// jl::pointerToPicture() whatever the transport.
//
// Usage: JerislinkRotationLoopbackTest.exe <Jerislink.exe> [<dir for BMPs>]
// Exit 0: every check passed; 1: a check failed; 2: bad arguments or setup;
// 3: the watchdog stopped a hung run.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mfapi.h>

#include "../windows-host/color_convert.hpp"
#include "../windows-host/encoder_mf.hpp"
#include "../windows-host/host_protocol.hpp"
#include "picture_fit.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kLandW = 1280, kLandH = 720;  // before the rotation
constexpr int kPortW = 720, kPortH = 1280;  // after it
constexpr int kFps = 30;

int gFailures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    std::fflush(stdout);
    if (!ok) ++gFailures;
}

void note(const std::string& s) {
    std::printf("  %s\n", s.c_str());
    std::fflush(stdout);
}

double msSince(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

// ---- MRC1 frames: "MRC1", version 1, type, big-endian length, payload ----

struct Frame {
    uint8_t type = 0;
    std::vector<uint8_t> payload;
};

bool sendAll(SOCKET s, const std::vector<uint8_t>& b) {
    size_t off = 0;
    while (off < b.size()) {
        const int n = send(s, reinterpret_cast<const char*>(b.data() + off), int(b.size() - off), 0);
        if (n <= 0) return false;
        off += size_t(n);
    }
    return true;
}

bool sendFrame(SOCKET s, uint8_t type, const std::vector<uint8_t>& p) {
    std::vector<uint8_t> b{'M', 'R', 'C', '1', 1, type, uint8_t(p.size() >> 8), uint8_t(p.size())};
    b.insert(b.end(), p.begin(), p.end());
    return sendAll(s, b);
}

enum class Io { Ok, Closed, Timeout, Stopped, Bad };

// Exactly n bytes; polls `stop` every 100 ms. timeoutMs < 0: no limit.
Io recvExact(SOCKET s, uint8_t* p, size_t n, int timeoutMs, const std::atomic<bool>& stop) {
    const auto t0 = Clock::now();
    size_t got = 0;
    while (got < n) {
        if (stop) return Io::Stopped;
        if (timeoutMs >= 0 && msSince(t0) > timeoutMs) return Io::Timeout;
        fd_set rs;
        FD_ZERO(&rs);
        FD_SET(s, &rs);
        timeval tv{0, 100000};
        const int r = select(0, &rs, nullptr, nullptr, &tv);
        if (r == SOCKET_ERROR) return Io::Closed;
        if (r == 0) continue;
        const int k = recv(s, reinterpret_cast<char*>(p + got), int(n - got), 0);
        if (k <= 0) return Io::Closed;
        got += size_t(k);
    }
    return Io::Ok;
}

Io recvFrame(SOCKET s, Frame& f, int timeoutMs, const std::atomic<bool>& stop) {
    uint8_t h[8]{};
    const Io r = recvExact(s, h, sizeof(h), timeoutMs, stop);
    if (r != Io::Ok) return r;
    if (!(h[0] == 'M' && h[1] == 'R' && h[2] == 'C' && h[3] == '1' && h[4] == 1)) return Io::Bad;
    f.type = h[5];
    f.payload.assign((size_t(h[6]) << 8) | h[7], 0);
    if (f.payload.empty()) return Io::Ok;
    return recvExact(s, f.payload.data(), f.payload.size(), 5000, stop);
}

// ---- the fake host's TCP side: AUTH, ping, VIDEO_CONFIG, input ----

struct InputEvent {
    int conn = 0;
    uint8_t type = 0;  // 0x24 move, 0x25 button, 0x21 other button
    std::vector<uint8_t> payload;
};

struct HostCounts {
    int accepted = 0;
    int noAuth = 0;        // closed or sent something else before the AUTH probe
    int preflights = 0;    // ping, then closed without VIDEO_CONFIG
    int controlConns = 0;  // connections that took VIDEO_CONFIG
    int controlId = -1;
    bool controlOpen = false;
    int videoConfigs = 0;
    int clipboards = 0;
    int fileHellos = 0;
    int fileClosed = 0;
    int others = 0;
};

class FakeHost {
public:
    ~FakeHost() { stop(); }

    bool start(uint16_t ackW, uint16_t ackH) {
        ackW_ = ackW;
        ackH_ = ackH;
        ls_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (ls_ == INVALID_SOCKET || bind(ls_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 ||
            listen(ls_, 16) != 0)
            return false;
        int len = sizeof(a);
        getsockname(ls_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        acceptThread_ = std::thread([this] { acceptLoop(); });
        return true;
    }

    void stop() {
        stop_ = true;
        if (acceptThread_.joinable()) acceptThread_.join();
        std::vector<std::thread> ts;
        {
            std::lock_guard<std::mutex> g(m_);
            ts.swap(threads_);
        }
        for (auto& t : ts) t.join();
        if (ls_ != INVALID_SOCKET) closesocket(ls_);
        ls_ = INVALID_SOCKET;
    }

    uint16_t port() const { return port_; }

    HostCounts counts() {
        std::lock_guard<std::mutex> g(m_);
        return c_;
    }
    std::vector<InputEvent> inputs() {
        std::lock_guard<std::mutex> g(m_);
        return inputs_;
    }
    // Waits until pred(counts, inputs) holds or timeoutMs passes.
    bool waitFor(const std::function<bool(const HostCounts&, const std::vector<InputEvent>&)>& pred, int timeoutMs) {
        std::unique_lock<std::mutex> g(m_);
        return cv_.wait_for(g, std::chrono::milliseconds(timeoutMs), [&] { return pred(c_, inputs_); });
    }

private:
    void acceptLoop() {
        int nextId = 1;
        while (!stop_) {
            fd_set rs;
            FD_ZERO(&rs);
            FD_SET(ls_, &rs);
            timeval tv{0, 100000};
            if (select(0, &rs, nullptr, nullptr, &tv) <= 0) continue;
            SOCKET s = accept(ls_, nullptr, nullptr);
            if (s == INVALID_SOCKET) continue;
            const int id = nextId++;
            std::lock_guard<std::mutex> g(m_);
            ++c_.accepted;
            cv_.notify_all();
            threads_.emplace_back([this, s, id] { serve(s, id); });
        }
    }

    void serve(SOCKET s, int id) {
        Frame f;
        // AUTH (v0.4.0): the viewer speaks first with a 64- or 72-byte probe;
        // a host with no password answers open_ip_only (5).
        Io r = recvFrame(s, f, 5000, stop_);
        if (r != Io::Ok || f.type != 0x03 || (f.payload.size() != 64 && f.payload.size() != 72)) {
            bump([](HostCounts& c) { ++c.noAuth; });
            closesocket(s);
            return;
        }
        sendFrame(s, 0x04, {5});
        r = recvFrame(s, f, 10000, stop_);
        if (r != Io::Ok) {
            bump([](HostCounts& c) { ++c.others; });
            closesocket(s);
            return;
        }
        if (f.type == 0x01) {  // ping: the preflight, or the control connection
            sendFrame(s, 0x02, f.payload);
            bool control = false;
            while (recvFrame(s, f, -1, stop_) == Io::Ok) {
                if (f.type == 0x01) {
                    sendFrame(s, 0x02, f.payload);
                } else if (f.type == 0x40) {
                    // VIDEO_CONFIG ACK: H.264 at the landscape size, flags 0x08
                    // (size present) only: no NACK, ABR, audio or HOST_INFO.
                    const std::vector<uint8_t> ack{1, 0, 1, 0x08, 0, 25, uint8_t(ackW_ >> 8), uint8_t(ackW_),
                                                   uint8_t(ackH_ >> 8), uint8_t(ackH_)};
                    sendFrame(s, 0x41, ack);
                    const bool first = !control;
                    control = true;
                    bump([&](HostCounts& c) {
                        ++c.videoConfigs;
                        if (first) {
                            ++c.controlConns;
                            c.controlId = id;
                            c.controlOpen = true;
                        }
                    });
                } else if (f.type == 0x24 || f.type == 0x25 || f.type == 0x21) {
                    std::lock_guard<std::mutex> g(m_);
                    inputs_.push_back(InputEvent{id, f.type, f.payload});
                    cv_.notify_all();
                }
            }
            bump([&](HostCounts& c) {
                if (control) {
                    if (c.controlId == id) c.controlOpen = false;
                } else {
                    ++c.preflights;
                }
            });
        } else if (f.type == 0x30) {  // CLIPBOARD_HELLO: kept open, idle
            bump([](HostCounts& c) { ++c.clipboards; });
            while (recvFrame(s, f, -1, stop_) == Io::Ok) {}
        } else if (f.type == 0x50) {  // FILE_HELLO: never answered; the viewer gives up after 2 s
            bump([](HostCounts& c) { ++c.fileHellos; });
            while (recvFrame(s, f, -1, stop_) == Io::Ok) {}
            bump([](HostCounts& c) { ++c.fileClosed; });
        } else {
            bump([](HostCounts& c) { ++c.others; });
            while (recvFrame(s, f, -1, stop_) == Io::Ok) {}
        }
        closesocket(s);
    }

    void bump(const std::function<void(HostCounts&)>& fn) {
        std::lock_guard<std::mutex> g(m_);
        fn(c_);
        cv_.notify_all();
    }

    SOCKET ls_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    uint16_t ackW_ = 0, ackH_ = 0;
    std::atomic<bool> stop_{false};
    std::thread acceptThread_;
    std::mutex m_;
    std::condition_variable cv_;
    std::vector<std::thread> threads_;
    HostCounts c_;
    std::vector<InputEvent> inputs_;
};

// ---- the fake host's video: real H.264, MR02 to the viewer's UDP port ----

// Blue, a white marker near the top left, a red one near the bottom right,
// at fractions of the picture so the PrintWindow check finds them.
constexpr double kWhiteX0 = 0.05, kWhiteX1 = 0.30, kWhiteY0 = 0.05, kWhiteY1 = 0.20;
constexpr double kRedX0 = 0.70, kRedX1 = 0.95, kRedY0 = 0.80, kRedY1 = 0.95;

void drawPattern(std::vector<uint8_t>& bgra, int w, int h) {
    for (int y = 0; y < h; ++y) {
        const double fy = (y + 0.5) / h;
        for (int x = 0; x < w; ++x) {
            const double fx = (x + 0.5) / w;
            uint8_t* p = &bgra[(size_t(y) * w + x) * 4];
            if (fx >= kWhiteX0 && fx < kWhiteX1 && fy >= kWhiteY0 && fy < kWhiteY1) {
                p[0] = p[1] = p[2] = 255;
            } else if (fx >= kRedX0 && fx < kRedX1 && fy >= kRedY0 && fy < kRedY1) {
                p[0] = 30; p[1] = 30; p[2] = 230;
            } else {
                p[0] = 200; p[1] = 90; p[2] = 30;
            }
            p[3] = 255;
        }
    }
}

class VideoSender {
public:
    std::atomic<bool> portrait{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};
    std::atomic<uint64_t> frames{0}, keyFrames{0}, portraitFrames{0}, encoderOpens{0};
    std::atomic<uint64_t> firstPortraitFid{0}, lastFid{0};
    std::atomic<bool> firstPortraitWasKey{false};
    std::string error;  // written before `failed` is set

    void start(uint16_t port) {
        thread_ = std::thread([this, port] { run(port); });
    }
    void join() {
        stop = true;
        if (thread_.joinable()) thread_.join();
    }

private:
    void run(uint16_t port) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
        jlh::MfH264Encoder enc;
        int w = 0, h = 0;
        uint64_t fid = 1;  // never reset: the viewer's receiver wants them in sequence
        int64_t n = 0;
        bool needKey = true;
        std::vector<uint8_t> bgra, nv12, au;
        auto next = Clock::now();
        while (!stop) {
            const bool port_ = portrait.load();
            const int ww = port_ ? kPortW : kLandW, wh = port_ ? kPortH : kLandH;
            if (ww != w || wh != h) {
                // As the host does when the captured size changes: a new
                // encoder at the new size, and nothing sent until its IDR.
                enc.close();
                std::string err;
                if (!enc.open(jlh::EncoderConfig{ww, wh, kFps, 4, kFps}, err)) {
                    error = "encoder.open " + std::to_string(ww) + "x" + std::to_string(wh) + ": " + err;
                    failed = true;
                    break;
                }
                w = ww;
                h = wh;
                needKey = true;
                ++encoderOpens;
                bgra.assign(size_t(w) * h * 4, 0);
                nv12.assign(size_t(w) * h * 3 / 2, 0);
                drawPattern(bgra, w, h);
                jlh::bgraToNv12(bgra.data(), w, h, size_t(w) * 4, nv12.data(), w, h);
            }
            bool key = false;
            std::string err;
            if (!enc.encode(nv12.data(), n * 10'000'000 / kFps, needKey, au, key, err)) {
                error = "encoder.encode: " + err;
                failed = true;
                break;
            }
            ++n;
            if (!au.empty() && !(needKey && !key)) {
                needKey = false;
                for (const auto& p : jlh::packetizeMr02(fid, au.data(), au.size(), key))
                    sendto(u, reinterpret_cast<const char*>(p.data()), int(p.size()), 0,
                           reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
                if (port_ && firstPortraitFid == 0) {
                    firstPortraitWasKey = key;
                    firstPortraitFid = fid;
                }
                lastFid = fid;
                ++fid;
                ++frames;
                if (key) ++keyFrames;
                if (port_) ++portraitFrames;
            }
            next += std::chrono::milliseconds(1000 / kFps);
            std::this_thread::sleep_until(next);
        }
        enc.close();
        closesocket(u);
        CoUninitialize();
    }

    std::thread thread_;
};

// ---- the viewer process, window and log ----

// The viewer writes jerislink-viewer.log and jerislink-viewer-history.log in
// its %TEMP% (viewer.cpp tempLogPath()). The viewer this test starts gets a
// new directory of its own as TEMP and TMP, so a run never reads, empties or
// deletes the viewer logs of a real session in the user's %TEMP% (review of
// #100 r3, item 3). The test reads only the log in that directory, and on a
// pass removes only the files the viewer makes there and the directory.
std::wstring gTestDir;  // no trailing backslash; empty until makeTestDir()

const wchar_t* const kViewerFiles[] = {L"jerislink-viewer.log", L"jerislink-viewer.log.old",
                                       L"jerislink-viewer-history.log", L"jerislink-viewer-history.log.old"};

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring viewerLogPath() { return gTestDir + L"\\jerislink-viewer.log"; }

// A directory under %TEMP% that did not exist before (CreateDirectoryW fails
// on one that does), made the viewer's TEMP and TMP: GetTempPathA() in the
// viewer reads TMP, then TEMP, and the viewer inherits this environment.
bool makeTestDir() {
    wchar_t b[MAX_PATH + 2]{};
    const DWORD n = GetTempPathW(DWORD(sizeof(b) / sizeof(b[0])), b);
    if (n == 0 || n >= sizeof(b) / sizeof(b[0])) return false;
    const std::wstring base = std::wstring(b, n) + L"jerislink-rotation-test-" +
                              std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    for (int i = 0; i < 100; ++i) {
        const std::wstring dir = base + L"-" + std::to_wstring(i);
        if (CreateDirectoryW(dir.c_str(), nullptr)) {
            gTestDir = dir;
            return SetEnvironmentVariableW(L"TMP", dir.c_str()) && SetEnvironmentVariableW(L"TEMP", dir.c_str());
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    return false;
}

// After a pass, with the viewer gone: the viewer's own files and the
// directory, nothing else (a file this list does not know stays, and so
// does the directory).
void removeTestDir() {
    if (gTestDir.empty()) return;
    for (const wchar_t* name : kViewerFiles) DeleteFileW((gTestDir + L"\\" + name).c_str());
    if (!RemoveDirectoryW(gTestDir.c_str()))
        std::printf("note: left %s (error %lu)\n", utf8(gTestDir).c_str(), GetLastError());
}

std::string readViewerLog() {
    if (gTestDir.empty()) return {};
    HANDLE h = CreateFileW(viewerLogPath().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string out;
    char buf[65536];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0) out.append(buf, got);
    CloseHandle(h);
    return out;
}

int countOf(const std::string& text, const std::string& needle) {
    int n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) ++n;
    return n;
}

std::string lineWith(const std::string& text, const std::string& needle) {
    const size_t at = text.find(needle);
    if (at == std::string::npos) return {};
    const size_t b = text.rfind('\n', at);
    const size_t e = text.find_first_of("\r\n", at);
    return text.substr(b == std::string::npos ? 0 : b + 1, (e == std::string::npos ? text.size() : e) - (b == std::string::npos ? 0 : b + 1));
}

// The value of " key=" in a SUMMARY line ("" when absent).
std::string summaryField(const std::string& summary, const std::string& key) {
    const std::string k = " " + key + "=";
    const size_t at = summary.find(k);
    if (at == std::string::npos) return {};
    const size_t b = at + k.size();
    const size_t e = summary.find(' ', b);
    return summary.substr(b, e == std::string::npos ? std::string::npos : e - b);
}

bool waitLog(const std::string& needle, int timeoutMs) {
    const auto t0 = Clock::now();
    while (msSince(t0) < timeoutMs) {
        if (readViewerLog().find(needle) != std::string::npos) return true;
        Sleep(100);
    }
    return false;
}

void dumpViewerLog() {
    std::printf("---- %s ----\n%s\n---- end of viewer log ----\n", utf8(viewerLogPath()).c_str(), readViewerLog().c_str());
    std::fflush(stdout);
}

HWND findViewerWindow(DWORD pid) {
    HWND h = nullptr;
    while ((h = FindWindowExW(nullptr, h, L"JerislinkViewerClass", nullptr)) != nullptr) {
        DWORD p = 0;
        GetWindowThreadProcessId(h, &p);
        if (p == pid && IsWindowVisible(h)) return h;
    }
    return nullptr;
}

uint16_t freeUdpPort() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    uint16_t port = 0;
    if (s != INVALID_SOCKET && bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
        int len = sizeof(a);
        getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
    }
    if (s != INVALID_SOCKET) closesocket(s);
    return port;
}

// ---- the window's picture (PrintWindow, as JerislinkUiSnapshot does) ----

struct Shot {
    int w = 0, h = 0;
    std::vector<uint32_t> px;  // top-down 0x00RRGGBB, the client area
};

bool grabClient(HWND hwnd, Shot& out) {
    RECT wr{}, cr{};
    POINT origin{0, 0};
    if (!GetWindowRect(hwnd, &wr) || !GetClientRect(hwnd, &cr) || !ClientToScreen(hwnd, &origin)) return false;
    const int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    if (ww <= 0 || wh <= 0 || cw <= 0 || ch <= 0) return false;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = ww;
    bi.bmiHeader.biHeight = -wh;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = bmp != nullptr;
    if (ok) {
        HGDIOBJ old = SelectObject(mem, bmp);
        ok = PrintWindow(hwnd, mem, 2 /* PW_RENDERFULLCONTENT */) != FALSE;
        GdiFlush();
        if (ok) {
            const int ox = origin.x - wr.left, oy = origin.y - wr.top;
            out.w = cw;
            out.h = ch;
            out.px.assign(size_t(cw) * ch, 0);
            const uint32_t* src = static_cast<const uint32_t*>(bits);
            for (int y = 0; y < ch; ++y)
                for (int x = 0; x < cw; ++x) {
                    const int sx = x + ox, sy = y + oy;
                    if (sx >= 0 && sy >= 0 && sx < ww && sy < wh) out.px[size_t(y) * cw + x] = src[size_t(sy) * ww + sx] & 0xFFFFFF;
                }
        }
        SelectObject(mem, old);
        DeleteObject(bmp);
    }
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return ok;
}

void writeBmp(const std::string& path, const Shot& s) {
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    ih.biSize = sizeof(ih);
    ih.biWidth = s.w;
    ih.biHeight = -s.h;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    ih.biSizeImage = DWORD(s.px.size() * 4);
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + ih.biSizeImage;
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    f.write(reinterpret_cast<const char*>(&ih), sizeof(ih));
    f.write(reinterpret_cast<const char*>(s.px.data()), std::streamsize(s.px.size() * 4));
}

struct Rgb {
    int r = 0, g = 0, b = 0;
    std::string text() const {
        return "rgb(" + std::to_string(r) + "," + std::to_string(g) + "," + std::to_string(b) + ")";
    }
};

// The mean of the 5x5 pixels around (x, y).
Rgb rgbAt(const Shot& s, int x, int y) {
    long r = 0, g = 0, b = 0, n = 0;
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) {
            const int px = std::clamp(x + dx, 0, s.w - 1), py = std::clamp(y + dy, 0, s.h - 1);
            const uint32_t v = s.px[size_t(py) * s.w + px];
            r += (v >> 16) & 0xFF;
            g += (v >> 8) & 0xFF;
            b += v & 0xFF;
            ++n;
        }
    return Rgb{int(r / n), int(g / n), int(b / n)};
}

bool isWhite(const Rgb& c) { return c.r > 190 && c.g > 190 && c.b > 190; }
bool isRed(const Rgb& c) { return c.r > 150 && c.g < 110 && c.b < 110; }
bool isBlue(const Rgb& c) { return c.b > 140 && c.r < 110 && c.g < 150; }
bool isBlack(const Rgb& c) { return c.r < 40 && c.g < 40 && c.b < 40; }

// The picture drawn in the window is picW x picH: the markers where a
// picture of that shape puts them in jl::fitPicture()'s rectangle (the one
// CpuPresenter::paintToDc() draws in), black bars outside it.
void checkPicture(const Shot& s, int picW, int picH, const std::string& label) {
    const jl::FitRect r = jl::fitPicture(s.w, s.h, picW, picH);
    note(label + ": client " + std::to_string(s.w) + "x" + std::to_string(s.h) + ", " + std::to_string(picW) + "x" +
         std::to_string(picH) + " picture drawn at " + std::to_string(r.x) + "," + std::to_string(r.y) + " " +
         std::to_string(r.w) + "x" + std::to_string(r.h));
    auto at = [&](double fx, double fy) { return rgbAt(s, r.x + int(fx * r.w), r.y + int(fy * r.h)); };
    const Rgb white = at((kWhiteX0 + kWhiteX1) / 2, (kWhiteY0 + kWhiteY1) / 2);
    const Rgb red = at((kRedX0 + kRedX1) / 2, (kRedY0 + kRedY1) / 2);
    const Rgb blue = at(0.5, 0.5);
    check(isWhite(white), label + ": white marker where a " + std::to_string(picW) + "x" + std::to_string(picH) +
                              " picture puts it " + white.text());
    check(isRed(red), label + ": red marker where a " + std::to_string(picW) + "x" + std::to_string(picH) +
                          " picture puts it " + red.text());
    check(isBlue(blue), label + ": picture centre " + blue.text());
    int bars = 0;
    if (r.x >= 16) {
        const Rgb left = rgbAt(s, r.x / 2, s.h / 2), right = rgbAt(s, r.x + r.w + (s.w - r.x - r.w) / 2, s.h / 2);
        check(isBlack(left) && isBlack(right), label + ": black bars left and right " + left.text() + " " + right.text());
        ++bars;
    }
    if (r.y >= 16) {
        const Rgb top = rgbAt(s, s.w / 2, r.y / 2), bottom = rgbAt(s, s.w / 2, r.y + r.h + (s.h - r.y - r.h) / 2);
        check(isBlack(top) && isBlack(bottom), label + ": black bars top and bottom " + top.text() + " " + bottom.text());
        ++bars;
    }
    if (!bars) note(label + ": the window has the picture's shape; no bars to check");
}

// ---- input: a click posted to the window, read back from the wire ----

struct Landing {
    bool ok = false;
    int conn = -1;
    uint16_t qx = 0, qy = 0;
    std::string why;
};

// The client point over picture pixel (tx, ty) of a picW x picH picture.
POINT pointOver(int cw, int ch, int picW, int picH, int tx, int ty) {
    const jl::FitRect r = jl::fitPicture(cw, ch, picW, picH);
    return POINT{r.x + int(std::lround(double(tx) * (r.w - 1) / (picW - 1))),
                 r.y + int(std::lround(double(ty) * (r.h - 1) / (picH - 1)))};
}

// Focus (as WM_SETFOCUS / WM_ACTIVATE give it), then a move, a left down and
// a left up at p. The viewer sends the down's own position (0x24) right
// before the down (0x25): that 0x24 is where the click lands.
Landing clickAt(HWND hwnd, FakeHost& host, POINT p) {
    Landing out;
    const size_t from = host.inputs().size();
    PostMessageW(hwnd, WM_SETFOCUS, 0, 0);
    PostMessageW(hwnd, WM_ACTIVATE, WA_ACTIVE, 0);
    Sleep(200);
    const LPARAM lp = MAKELPARAM(p.x, p.y);
    PostMessageW(hwnd, WM_MOUSEMOVE, 0, lp);
    Sleep(60);
    PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lp);
    Sleep(60);
    PostMessageW(hwnd, WM_LBUTTONUP, 0, lp);
    auto isDown = [](const InputEvent& e) { return e.type == 0x25 && e.payload.size() == 3 && e.payload[0] == 0 && e.payload[1] == 1; };
    auto isUp = [](const InputEvent& e) { return e.type == 0x25 && e.payload.size() == 3 && e.payload[0] == 0 && e.payload[1] == 0; };
    const bool got = host.waitFor(
        [&](const HostCounts&, const std::vector<InputEvent>& in) {
            bool down = false;
            for (size_t i = from; i < in.size(); ++i) {
                if (isDown(in[i])) down = true;
                else if (down && isUp(in[i])) return true;
            }
            return false;
        },
        8000);
    if (!got) {
        out.why = "no left down and up reached the host";
        return out;
    }
    const auto in = host.inputs();
    for (size_t i = from; i < in.size(); ++i) {
        if (!isDown(in[i])) continue;
        for (size_t j = i; j-- > from;) {
            if (in[j].conn == in[i].conn && in[j].type == 0x24 && in[j].payload.size() == 4) {
                out.ok = true;
                out.conn = in[i].conn;
                out.qx = uint16_t((in[j].payload[0] << 8) | in[j].payload[1]);
                out.qy = uint16_t((in[j].payload[2] << 8) | in[j].payload[3]);
                return out;
            }
        }
        out.why = "no 0x24 position before the down";
        return out;
    }
    out.why = "no down";
    return out;
}

// Where the click landed on a picW x picH desktop (the host's normToDesktop),
// against the pixel (tx, ty) it was aimed at.
void checkLanding(const std::string& label, const Landing& l, int cw, int ch, POINT p, int picW, int picH, int tx,
                  int ty, int controlId, int staleW, int staleH) {
    check(l.ok, label + ": click reached the host" + (l.ok ? "" : " (" + l.why + ")"));
    if (!l.ok) return;
    check(l.conn == controlId, label + ": on the control connection (#" + std::to_string(l.conn) + ", control #" +
                                   std::to_string(controlId) + ")");
    const jl::FitRect r = jl::fitPicture(cw, ch, picW, picH);
    uint16_t ex = 0, ey = 0;
    const bool inside = jl::pointerToPicture(cw, ch, uint32_t(picW), uint32_t(picH), p.x, p.y, ex, ey);
    check(inside && l.qx == ex && l.qy == ey,
          label + ": viewer mapped client " + std::to_string(p.x) + "," + std::to_string(p.y) + " through the " +
              std::to_string(picW) + "x" + std::to_string(picH) + " picture: sent " + std::to_string(l.qx) + "," +
              std::to_string(l.qy) + ", expected " + std::to_string(ex) + "," + std::to_string(ey));
    int dx = 0, dy = 0;
    jlh::normToDesktop(l.qx, l.qy, jlh::DesktopRect{0, 0, picW, picH}, dx, dy);
    // One client pixel covers (pic - 1) / (rect - 1) picture pixels.
    const int tolX = int(std::ceil(double(picW - 1) / std::max(1, r.w - 1))) + 1;
    const int tolY = int(std::ceil(double(picH - 1) / std::max(1, r.h - 1))) + 1;
    check(std::abs(dx - tx) <= tolX && std::abs(dy - ty) <= tolY,
          label + ": lands on host pixel " + std::to_string(dx) + "," + std::to_string(dy) + " of " +
              std::to_string(picW) + "x" + std::to_string(picH) + ", aimed at " + std::to_string(tx) + "," +
              std::to_string(ty) + " (+-" + std::to_string(tolX) + "," + std::to_string(tolY) + ")");
    if (staleW > 0) {
        // What a viewer still mapping through the old size would have sent.
        uint16_t sx = 0, sy = 0;
        if (jl::pointerToPicture(cw, ch, uint32_t(staleW), uint32_t(staleH), p.x, p.y, sx, sy)) {
            int ox = 0, oy = 0;
            jlh::normToDesktop(sx, sy, jlh::DesktopRect{0, 0, picW, picH}, ox, oy);
            check(std::abs(ox - tx) > tolX || std::abs(oy - ty) > tolY,
                  label + ": the old " + std::to_string(staleW) + "x" + std::to_string(staleH) +
                      " mapping would land elsewhere (" + std::to_string(ox) + "," + std::to_string(oy) +
                      "), so this check tells them apart");
        } else {
            note(label + ": the point is outside a " + std::to_string(staleW) + "x" + std::to_string(staleH) +
                 " picture: the old mapping would have sent no click at all");
        }
    }
}

struct ViewerProcess {
    HANDLE job = nullptr;
    PROCESS_INFORMATION pi{};
    bool started = false;
};

bool launchViewer(const std::wstring& exe, const std::wstring& args, ViewerProcess& v) {
    // Everything the viewer starts (a relaunch after a session end) is in
    // this job and goes when the test ends.
    v.job = CreateJobObjectW(nullptr, nullptr);
    if (!v.job) return false;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(v.job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &si,
                        &v.pi))
        return false;
    AssignProcessToJobObject(v.job, v.pi.hProcess);
    ResumeThread(v.pi.hThread);
    v.started = true;
    return true;
}

std::atomic<bool> gDone{false};
HANDLE gJob = nullptr;

void watchdog(int seconds) {
    std::thread([seconds] {
        for (int i = 0; i < seconds * 10 && !gDone; ++i) Sleep(100);
        if (gDone) return;
        std::printf("FAIL watchdog: the run took over %d s\n", seconds);
        dumpViewerLog();
        if (gJob) TerminateJobObject(gJob, 3);
        ExitProcess(3);
    }).detach();
}

int run(const std::wstring& exe, const std::string& outDir) {
    const uint16_t videoPort = freeUdpPort();
    FakeHost host;
    if (!videoPort || !host.start(kLandW, kLandH)) {
        std::printf("FAIL setup: loopback ports\n");
        return 2;
    }
    note("fake host control 127.0.0.1:" + std::to_string(host.port()) + ", viewer video port " +
         std::to_string(videoPort));
    if (!makeTestDir()) {
        std::printf("FAIL setup: could not make the viewer's temp directory (error %lu)\n", GetLastError());
        return 2;
    }
    note("viewer TEMP and TMP: " + utf8(gTestDir));

    const std::wstring args = L"--source-ip 127.0.0.1 --bind-ip 127.0.0.1 --port " + std::to_wstring(videoPort) +
                              L" --control-port " + std::to_wstring(host.port()) +
                              L" --video-backend cpu --codec h264 --audio off --nack off --abr off --av-sync off"
                              L" --mouse-move-transport tcp --idle-timeout-ms 20000 --startup-timeout-ms 60000";
    ViewerProcess viewer;
    if (!launchViewer(exe, args, viewer)) {
        std::printf("FAIL setup: could not start the viewer (error %lu)\n", GetLastError());
        return 2;
    }
    gJob = viewer.job;
    VideoSender video;
    HWND hwnd = nullptr;
    auto finish = [&](bool dump) {
        video.join();
        if (dump) dumpViewerLog();
        if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        if (viewer.started && WaitForSingleObject(viewer.pi.hProcess, 10000) != WAIT_OBJECT_0)
            TerminateJobObject(viewer.job, 1);
        host.stop();
        gDone = true;
        return 1;
    };

    // 1. Start-up: AUTH, ping, VIDEO_CONFIG on one connection.
    const bool configured = host.waitFor([](const HostCounts& c, const std::vector<InputEvent>&) { return c.videoConfigs > 0; }, 60000);
    check(configured, "viewer connected and sent VIDEO_CONFIG");
    if (!configured) return finish(true);
    const int controlId = host.counts().controlId;
    video.start(videoPort);

    const auto windowT0 = Clock::now();
    while (!(hwnd = findViewerWindow(viewer.pi.dwProcessId)) && msSince(windowT0) < 30000) Sleep(100);
    check(hwnd != nullptr, "viewer window is up");
    if (!hwnd) return finish(true);

    const bool landscapeShown = waitLog("FIRST_PRESENT cpu-nv12-gdi size=1280x720", 30000);
    check(landscapeShown, "viewer presented the 1280x720 stream (FIRST_PRESENT cpu-nv12-gdi size=1280x720)");
    if (!landscapeShown || video.failed) {
        if (video.failed) check(false, "fake host video: " + video.error);
        return finish(true);
    }
    const auto shownAt = Clock::now();

    // 2. Let the side channels settle: clipboard kept open, both file
    //    sessions given up on (no FILE_HELLO answer for 2 s). From here on a
    //    new TCP connection can only be a reconnect.
    const bool settled = host.waitFor(
        [](const HostCounts& c, const std::vector<InputEvent>&) {
            return c.clipboards >= 1 && c.fileHellos >= 2 && c.fileClosed >= c.fileHellos;
        },
        20000);
    check(settled, "side channels settled (clipboard open, both file sessions closed by the viewer)");
    if (!settled) return finish(true);
    // The session-start overlay hides after 4 s; keep it out of the pictures.
    while (msSince(shownAt) < 6000) Sleep(100);

    RECT cr{};
    GetClientRect(hwnd, &cr);
    int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    note("viewer client area " + std::to_string(cw) + "x" + std::to_string(ch));

    // 3. Landscape: a click and the picture.
    {
        const int tx = 960, ty = 180;
        const POINT p = pointOver(cw, ch, kLandW, kLandH, tx, ty);
        const Landing l = clickAt(hwnd, host, p);
        checkLanding("landscape click", l, cw, ch, p, kLandW, kLandH, tx, ty, controlId, 0, 0);
        Shot s;
        const bool grabbed = grabClient(hwnd, s);
        check(grabbed, "landscape: PrintWindow of the viewer");
        if (grabbed) {
            if (!outDir.empty()) writeBmp(outDir + "\\rotation-landscape.bmp", s);
            checkPicture(s, kLandW, kLandH, "landscape picture");
        }
    }

    // 4. The rotation: the host's output turns to 720x1280 mid-stream.
    const HostCounts before = host.counts();
    const size_t inputsBefore = host.inputs().size();
    video.portrait = true;
    note("rotation: host output now " + std::to_string(kPortW) + "x" + std::to_string(kPortH) + " (accepted so far " +
         std::to_string(before.accepted) + ", inputs " + std::to_string(inputsBefore) + ")");

    const bool remoteSize = waitLog("input.remote_size=720x1280", 15000);
    check(remoteSize, "viewer took the new size for input (input.remote_size=720x1280)");
    const bool sourceActive = waitLog("present.source_active=720x1280", 5000);
    check(sourceActive, "presenter switched to 720x1280 (present.source_active=720x1280)");
    if (!remoteSize || video.failed) {
        if (video.failed) check(false, "fake host video: " + video.error);
        return finish(true);
    }
    // applyVideoInfo() runs once per main-loop turn; give it a few.
    Sleep(500);
    GetClientRect(hwnd, &cr);
    cw = cr.right - cr.left;
    ch = cr.bottom - cr.top;

    // 5. Portrait: a click and the picture, same connection.
    {
        const int tx = 120, ty = 1100;
        const POINT p = pointOver(cw, ch, kPortW, kPortH, tx, ty);
        const Landing l = clickAt(hwnd, host, p);
        checkLanding("portrait click", l, cw, ch, p, kPortW, kPortH, tx, ty, controlId, kLandW, kLandH);
        Sleep(300);  // a few more portrait frames painted
        Shot s;
        const bool grabbed = grabClient(hwnd, s);
        check(grabbed, "portrait: PrintWindow of the viewer");
        if (grabbed) {
            if (!outDir.empty()) writeBmp(outDir + "\\rotation-portrait.bmp", s);
            checkPicture(s, kPortW, kPortH, "portrait picture");
        }
    }

    // 6. Same connection throughout.
    const HostCounts after = host.counts();
    const std::string log = readViewerLog();
    note("connections: accepted " + std::to_string(after.accepted) + " (preflight " + std::to_string(after.preflights) +
         ", control " + std::to_string(after.controlConns) + ", clipboard " + std::to_string(after.clipboards) +
         ", file " + std::to_string(after.fileHellos) + ", other " + std::to_string(after.others) + ", no auth " +
         std::to_string(after.noAuth) + "); VIDEO_CONFIG " + std::to_string(after.videoConfigs));
    check(after.accepted == before.accepted, "no TCP connection accepted after the rotation (" +
                                                 std::to_string(after.accepted - before.accepted) + ")");
    check(after.controlConns == 1 && after.controlId == controlId, "one control connection for the whole session");
    check(after.controlOpen, "control connection still open after the rotation");
    check(after.videoConfigs == 1, "VIDEO_CONFIG sent once (no renegotiation)");
    check(countOf(log, "control.startup_retry") == 0, "viewer log: no control.startup_retry");
    check(countOf(log, "session.end") == 0, "viewer log: no session.end before the window is closed");
    check(countOf(log, "FIRST_PRESENT") == 1, "viewer log: one FIRST_PRESENT (no new session)");
    const std::string sps = lineWith(log, "sps=720x1280");
    check(!sps.empty(), "viewer decoder saw the 720x1280 SPS mid-stream: " + sps);
    check(video.firstPortraitWasKey.load(), "first portrait frame was an IDR (fid " +
                                                std::to_string(video.firstPortraitFid.load()) + ")");
    note("video: frames " + std::to_string(video.frames.load()) + ", portrait " +
         std::to_string(video.portraitFrames.load()) + ", keyframes " + std::to_string(video.keyFrames.load()) +
         ", encoder opens " + std::to_string(video.encoderOpens.load()) + ", last fid " +
         std::to_string(video.lastFid.load()));
    if (video.failed) check(false, "fake host video: " + video.error);

    // 7. Close the window (WM_CLOSE: no relaunch) and read the SUMMARY.
    video.join();
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    const bool exited = WaitForSingleObject(viewer.pi.hProcess, 15000) == WAIT_OBJECT_0;
    check(exited, "viewer exited after WM_CLOSE");
    if (!exited) TerminateJobObject(viewer.job, 1);
    Sleep(300);
    const std::string finalLog = readViewerLog();
    const std::string summary = lineWith(finalLog, "SUMMARY ");
    check(!summary.empty(), "viewer wrote its SUMMARY");
    check(summaryField(summary, "control_reconnects") == "0",
          "viewer SUMMARY: control_reconnects=" + summaryField(summary, "control_reconnects"));
    check(summaryField(summary, "clipboard_reconnects") == "0",
          "viewer SUMMARY: clipboard_reconnects=" + summaryField(summary, "clipboard_reconnects"));
    note("viewer SUMMARY: stream_changes=" + summaryField(summary, "stream_changes") +
         " video_backend=" + summaryField(summary, "video_backend") +
         " decoded_frames=" + summaryField(summary, "decoded_frames") +
         " presented_frames=" + summaryField(summary, "presented_frames"));
    host.stop();
    gDone = true;
    if (gFailures) dumpViewerLog();
    else removeTestDir();
    std::printf("%s: %d failed\n", gFailures ? "FAIL" : "OK", gFailures);
    return gFailures ? 1 : 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::printf("usage: JerislinkRotationLoopbackTest <Jerislink.exe> [<dir for BMPs>]\n");
        return 2;
    }
    // Physical pixels for GetClientRect / PrintWindow, as the viewer uses.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    std::string outDir;
    if (argc >= 3) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, nullptr, 0, nullptr, nullptr);
        outDir.resize(size_t(n > 0 ? n - 1 : 0));
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, outDir.data(), n, nullptr, nullptr);
        CreateDirectoryA(outDir.c_str(), nullptr);
    }
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 2;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    watchdog(240);
    const int rc = run(argv[1], outDir);
    MFShutdown();
    WSACleanup();
    return rc;
}
