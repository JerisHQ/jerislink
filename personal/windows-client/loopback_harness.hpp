// Windows loopback harness shared by the viewer's loopback tests (the
// rotation test, #99, and the CPU scale bench, review of #106 r5 item 3):
// a fake host on 127.0.0.1 (AUTH open_ip_only, ping, VIDEO_CONFIG ACK
// without HOST_INFO, the pointer and buttons read off the control socket),
// the viewer process in a job with a TEMP directory of its own, its log, the
// window and a PrintWindow picture of it. Moved here from
// rotation_loopback_test.cpp unchanged, except that makeTestDir() takes the
// directory's prefix and each input event keeps the time it arrived.
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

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
    Clock::time_point at{};  // when the fake host read it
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
                    inputs_.push_back(InputEvent{id, f.type, f.payload, Clock::now()});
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
// The user's temp path is read once, before the first call changes TMP and
// TEMP: a later call (one viewer per mode in the CPU scale bench) would
// otherwise nest under, or after removeTestDir() fail on, the last test dir.
bool makeTestDir(const wchar_t* prefix) {
    static const std::wstring userTemp = [] {
        wchar_t b[MAX_PATH + 2]{};
        const DWORD n = GetTempPathW(DWORD(sizeof(b) / sizeof(b[0])), b);
        return (n == 0 || n >= sizeof(b) / sizeof(b[0])) ? std::wstring() : std::wstring(b, n);
    }();
    if (userTemp.empty()) return false;
    const std::wstring base = userTemp + prefix +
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

}  // namespace
