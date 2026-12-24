// Windows bench for the CPU (GDI) presenter drawing the picture smaller
// (review of #106 r5, item 3). Up to r4 the presenter averaged the picture
// down with StretchDIBits HALFTONE inside WM_PAINT, on the UI thread with
// frameMu_ held: one 1920x1080 -> 1793x1008 scale took 26.7 ms in the lab.
// This measures the three --cpu-scale modes on the machine it runs on:
//  1. the scale alone, in this process: HALFTONE and COLORONCOLOR
//     StretchDIBits into a memory DC (as the viewer's back buffer), the
//     viewer's jl::AreaScaler (SSE2 and scalar), and the 1:1 copy WM_PAINT
//     makes in area mode; 1920x1080 to the lab's 1793x1008 and to the size
//     this machine's maximized viewer draws it;
//  2. the real viewer (Jerislink.exe, CPU decode, the GDI presenter) once
//     per mode, against loopback_harness.hpp's fake host sending real H.264
//     1920x1080 at 60 fps (120 frames encoded once and sent in a loop, so no
//     encoder runs while the viewer is measured): the pictures WM_PAINT put
//     on the window per second (the viewer's cpu_painted_fps), input latency
//     (a WM_MOUSEMOVE posted to the window -> its MRC1 0x24 on the fake
//     host's control socket, 20 a second), the longest WM_PAINT and the
//     longest video-thread scale; and, on a PrintWindow picture, whether the
//     upright of each of fifteen 1-pixel '+' signs on a white field is there.
// Timings are printed, not checked: CI machines vary. Checked: each run
// presented and painted, the moves arrived, and in area and halftone modes
// every '+' kept its upright.
//
// Usage: JerislinkCpuScaleBench.exe <Jerislink.exe> <out dir> [--display WxH]
// --display: this display mode for the run (changed for this session only,
// restored at the end). A CI runner's 1024x768 draws the picture at
// 1024x576; 1920x1080 gives the lab's 1793x1008. If the mode is refused the
// bench runs at the current one and says so. Results are also written to
// <out dir>\cpu-scale-bench.txt, with a BMP of the window per mode.
// Exit 0: every check passed; 1: a check failed; 2: bad arguments or setup;
// 3: the watchdog stopped a hung run.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mfapi.h>
#include <timeapi.h>

#include "../windows-host/color_convert.hpp"
#include "../windows-host/encoder_mf.hpp"
#include "../windows-host/host_protocol.hpp"
#include "../core/picture_fit.hpp"
#include "picture_scale.hpp"
#include "loopback_harness.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#pragma comment(lib, "winmm.lib")

namespace {

constexpr int kW = 1920, kH = 1080, kFps = 60, kLoopFrames = 120;
// The white field and its '+' signs: 1-pixel strokes, arms of 6 pixels.
constexpr int kFieldX0 = 600, kFieldX1 = 1330, kFieldY0 = 500, kFieldY1 = 580;
constexpr int kPlusCount = 15, kPlusArm = 6, kPlusY = 540;
constexpr uint8_t kField = 245, kInk = 20;
int plusX(int i) { return 620 + i * 47; }  // 47: the uprights fall on every phase of a scale

std::string gReport;  // what goes to cpu-scale-bench.txt

void report(const std::string& s) {
    std::printf("%s\n", s.c_str());
    std::fflush(stdout);
    gReport += s + "\n";
}

std::string num(double v, int decimals = 1) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.*f", decimals, v);
    return b;
}

struct Dist {
    double p50 = 0, p95 = 0, max = 0;
    size_t n = 0;
    std::string text(const char* unit = "ms") const {
        return "p50 " + num(p50, 2) + " p95 " + num(p95, 2) + " max " + num(max, 2) + " " + unit + " (n " +
               std::to_string(n) + ")";
    }
};

Dist dist(std::vector<double> v) {
    Dist d;
    if (v.empty()) return d;
    std::sort(v.begin(), v.end());
    auto rank = [&](double p) {
        const size_t i = static_cast<size_t>(std::ceil(p / 100.0 * double(v.size())));
        return v[std::clamp<size_t>(i, 1, v.size()) - 1];
    };
    d.p50 = rank(50);
    d.p95 = rank(95);
    d.max = v.back();
    d.n = v.size();
    return d;
}

// A dark desktop, the white field with its '+' signs (a revealed password
// field), and a 64x64 box moving across the top so every frame differs.
void drawPicture(std::vector<uint8_t>& bgra, int frame) {
    for (size_t i = 0; i < bgra.size(); i += 4) {
        bgra[i] = 90;
        bgra[i + 1] = 70;
        bgra[i + 2] = 50;
        bgra[i + 3] = 255;
    }
    auto set = [&](int x, int y, uint8_t b, uint8_t g, uint8_t r) {
        uint8_t* p = &bgra[(size_t(y) * kW + x) * 4];
        p[0] = b;
        p[1] = g;
        p[2] = r;
    };
    for (int y = kFieldY0; y < kFieldY1; ++y)
        for (int x = kFieldX0; x < kFieldX1; ++x) set(x, y, kField, kField, kField);
    for (int i = 0; i < kPlusCount; ++i) {
        for (int d = -kPlusArm; d <= kPlusArm; ++d) {
            set(plusX(i) + d, kPlusY, kInk, kInk, kInk);
            set(plusX(i), kPlusY + d, kInk, kInk, kInk);
        }
    }
    const int bx = (frame * 16) % (kW - 64);
    for (int y = 200; y < 264; ++y)
        for (int x = bx; x < bx + 64; ++x) set(x, y, 40, 220, 240);
}

// ---- 1. the scale alone ----

void benchScales(int dstW, int dstH, const std::string& label) {
    std::vector<uint8_t> src(size_t(kW) * kH * 4);
    drawPicture(src, 0);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kW;
    bi.bmiHeader.biHeight = -kH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    BITMAPINFO di = bi;
    di.bmiHeader.biWidth = dstW;
    di.bmiHeader.biHeight = -dstH;
    // As the viewer's back buffer (CpuPresenter::ensureBackBuffer).
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateCompatibleBitmap(screen, dstW, dstH);
    ReleaseDC(nullptr, screen);
    if (!mem || !bmp) {
        check(false, label + ": memory DC for the GDI timings");
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        return;
    }
    HGDIOBJ old = SelectObject(mem, bmp);
    constexpr int kRuns = 60;
    auto gdi = [&](int mode, const void* bits, const BITMAPINFO* info, int sw, int sh) {
        std::vector<double> ms;
        bool ok = true;
        for (int i = 0; i < kRuns + 3; ++i) {
            SetStretchBltMode(mem, mode);
            if (mode == HALFTONE) SetBrushOrgEx(mem, 0, 0, nullptr);
            const auto t0 = Clock::now();
            const int lines = StretchDIBits(mem, 0, 0, dstW, dstH, 0, 0, sw, sh, bits, info, DIB_RGB_COLORS, SRCCOPY);
            GdiFlush();
            if (lines == 0 || lines == static_cast<int>(GDI_ERROR)) ok = false;
            if (i >= 3) ms.push_back(msSince(t0));
        }
        if (!ok) check(false, label + ": StretchDIBits failed");
        return dist(ms);
    };
    const Dist halftone = gdi(HALFTONE, src.data(), &bi, kW, kH);
    const Dist nearest = gdi(COLORONCOLOR, src.data(), &bi, kW, kH);
    jl::AreaScaler scaler;
    std::vector<uint8_t> dst(size_t(dstW) * dstH * 4);
    auto area = [&](bool simd) {
        std::vector<double> ms;
        for (int i = 0; i < kRuns + 3; ++i) {
            const auto t0 = Clock::now();
            scaler.prepare(kW, kH, dstW, dstH);
            scaler.scale(src.data(), size_t(kW) * 4, dst.data(), size_t(dstW) * 4, simd);
            if (i >= 3) ms.push_back(msSince(t0));
        }
        return dist(ms);
    };
    const Dist areaSimd = area(true);
    const Dist areaScalar = area(false);
    const Dist copy = gdi(COLORONCOLOR, dst.data(), &di, dstW, dstH);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    report("SCALE " + label + " 1920x1080->" + std::to_string(dstW) + "x" + std::to_string(dstH));
    report("  halftone StretchDIBits (r4, UI thread):   " + halftone.text());
    report("  nearest StretchDIBits (COLORONCOLOR):     " + nearest.text());
    report(std::string("  area AreaScaler ") + (jl::AreaScaler::simdAvailable() ? "sse2" : "none") +
           " (video thread):  " + areaSimd.text());
    report("  area AreaScaler scalar:                   " + areaScalar.text());
    report("  area 1:1 copy (UI thread):                " + copy.text());
}

// ---- 2. the real viewer ----

struct EncodedLoop {
    std::vector<std::vector<uint8_t>> au;
    std::vector<bool> key;
};

bool encodeLoop(EncodedLoop& loop, std::string& err) {
    jlh::MfH264Encoder enc;
    if (!enc.open(jlh::EncoderConfig{kW, kH, kFps, 8, kFps}, err)) return false;
    std::vector<uint8_t> bgra(size_t(kW) * kH * 4), nv12(size_t(kW) * kH * 3 / 2), au;
    for (int64_t n = 0; static_cast<int>(loop.au.size()) < kLoopFrames && n < kLoopFrames * 3; ++n) {
        drawPicture(bgra, static_cast<int>(n));
        jlh::bgraToNv12(bgra.data(), kW, kH, size_t(kW) * 4, nv12.data(), kW, kH);
        bool key = false;
        // The loop starts on an IDR, so it can be sent again and again.
        if (!enc.encode(nv12.data(), n * 10'000'000 / kFps, loop.au.empty(), au, key, err)) {
            enc.close();
            return false;
        }
        if (au.empty() || (loop.au.empty() && !key)) continue;
        loop.au.push_back(au);
        loop.key.push_back(key);
    }
    enc.close();
    if (static_cast<int>(loop.au.size()) < kLoopFrames) {
        err = "the encoder gave " + std::to_string(loop.au.size()) + " frames";
        return false;
    }
    return true;
}

class LoopSender {
public:
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> sent{0};

    void start(const EncodedLoop& loop, uint16_t port) {
        thread_ = std::thread([this, &loop, port] { run(loop, port); });
    }
    void join() {
        stop = true;
        if (thread_.joinable()) thread_.join();
    }

private:
    void run(const EncodedLoop& loop, uint16_t port) {
        SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
        uint64_t fid = 1;  // never reset: the viewer's receiver wants them in sequence
        auto next = Clock::now();
        for (size_t i = 0; !stop; ++i) {
            const size_t k = i % loop.au.size();
            for (const auto& p : jlh::packetizeMr02(fid, loop.au[k].data(), loop.au[k].size(), loop.key[k]))
                sendto(u, reinterpret_cast<const char*>(p.data()), int(p.size()), 0,
                       reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            ++fid;
            ++sent;
            next += std::chrono::microseconds(1'000'000 / kFps);
            std::this_thread::sleep_until(next);
        }
        closesocket(u);
    }

    std::thread thread_;
};

// The viewer's stats.5s lines from `from` on: the value of `key` in each.
std::vector<double> statsValues(const std::string& log, size_t from, const std::string& key) {
    std::vector<double> out;
    for (size_t at = log.find("stats.5s ", from); at != std::string::npos; at = log.find("stats.5s ", at + 1)) {
        const size_t e = log.find_first_of("\r\n", at);
        const std::string line = " " + log.substr(at, e == std::string::npos ? std::string::npos : e - at);
        const std::string v = summaryField(line, key);
        if (!v.empty()) out.push_back(std::atof(v.c_str()));
    }
    return out;
}

double luma(uint32_t px) {
    return 0.114 * double(px & 0xFF) + 0.587 * double((px >> 8) & 0xFF) + 0.299 * double((px >> 16) & 0xFF);
}

// How much of each '+' upright is left in the window's picture, 0..1 of the
// field-to-ink contrast: the darkest window pixel over the upright's column,
// 4 rows above and 4 below the bar, against the field beside it.
std::vector<double> uprights(const Shot& s) {
    std::vector<double> out;
    const jl::FitRect r = jl::fitPicture(s.w, s.h, kW, kH);
    auto wx = [&](double x) { return r.x + int(std::floor(x * r.w / kW)); };
    auto wy = [&](double y) { return r.y + int(std::floor(y * r.h / kH)); };
    auto at = [&](int x, int y) {
        return luma(s.px[size_t(std::clamp(y, 0, s.h - 1)) * s.w + std::clamp(x, 0, s.w - 1)]);
    };
    for (int i = 0; i < kPlusCount; ++i) {
        const int cx = plusX(i);
        double worst = 1.0;
        for (int dy : {-4, 4}) {
            const int y = wy(kPlusY + dy + 0.5);
            double darkest = 255.0;
            for (int x = wx(cx) - 1; x <= wx(cx + 1) + 1; ++x) darkest = std::min(darkest, at(x, y));
            const double field = (at(wx(cx - 20), y) + at(wx(cx + 20), y)) / 2.0;
            worst = std::min(worst, std::max(0.0, (field - darkest) / (double(kField) - kInk)));
        }
        out.push_back(worst);
    }
    return out;
}

struct ModeResult {
    std::string mode;
    bool ran = false;
    int cw = 0, ch = 0;
    double sentFps = 0;
    std::vector<double> paintedFps, decodedFps, paintMsMax, scaleMsMax, queueMsMax;
    Dist input;
    size_t lost = 0;
    std::vector<double> plus;
    std::string summary;
};

ModeResult runMode(const std::wstring& exe, const std::string& outDir, const EncodedLoop& loop,
                   const std::string& mode) {
    ModeResult res;
    res.mode = mode;
    report("VIEWER --cpu-scale " + mode);
    const uint16_t videoPort = freeUdpPort();
    FakeHost host;
    if (!videoPort || !host.start(kW, kH)) {
        check(false, mode + ": loopback ports");
        return res;
    }
    if (!makeTestDir(L"jerislink-cpu-scale-bench-")) {
        check(false, mode + ": the viewer's temp directory (error " + std::to_string(GetLastError()) + ")");
        return res;
    }
    const std::wstring args = L"--source-ip 127.0.0.1 --bind-ip 127.0.0.1 --port " + std::to_wstring(videoPort) +
                              L" --control-port " + std::to_wstring(host.port()) +
                              L" --video-backend cpu --codec h264 --audio off --nack off --abr off --av-sync off"
                              L" --mouse-move-transport tcp --idle-timeout-ms 20000 --startup-timeout-ms 60000"
                              L" --fps 60 --cpu-scale " +
                              std::wstring(mode.begin(), mode.end());
    ViewerProcess viewer;
    if (!launchViewer(exe, args, viewer)) {
        check(false, mode + ": start the viewer (error " + std::to_string(GetLastError()) + ")");
        return res;
    }
    gJob = viewer.job;
    LoopSender video;
    HWND hwnd = nullptr;
    auto finish = [&] {
        video.join();
        if (hwnd && IsWindow(hwnd)) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        if (viewer.started && WaitForSingleObject(viewer.pi.hProcess, 15000) != WAIT_OBJECT_0)
            TerminateJobObject(viewer.job, 1);
        host.stop();
        gJob = nullptr;
    };
    auto fail = [&](const std::string& what) {
        check(false, mode + ": " + what);
        dumpViewerLog();
        finish();
        return res;
    };

    if (!host.waitFor([](const HostCounts& c, const std::vector<InputEvent>&) { return c.videoConfigs > 0; }, 60000))
        return fail("viewer sent VIDEO_CONFIG");
    const int controlId = host.counts().controlId;
    video.start(loop, videoPort);
    const auto windowT0 = Clock::now();
    while (!(hwnd = findViewerWindow(viewer.pi.dwProcessId)) && msSince(windowT0) < 30000) Sleep(100);
    if (!hwnd) return fail("viewer window is up");
    if (!waitLog("FIRST_PRESENT cpu-nv12-gdi size=1920x1080", 30000))
        return fail("viewer presented the 1920x1080 stream");
    const auto shownAt = Clock::now();
    host.waitFor([](const HostCounts& c, const std::vector<InputEvent>&) {
        return c.clipboards >= 1 && c.fileHellos >= 2 && c.fileClosed >= c.fileHellos;
    }, 20000);
    // The session-start overlay hides after 4 s.
    while (msSince(shownAt) < 6000) Sleep(100);
    if (readViewerLog().find("present.cpu_scale=" + mode) == std::string::npos)
        return fail("viewer log: present.cpu_scale=" + mode);

    RECT cr{};
    GetClientRect(hwnd, &cr);
    res.cw = cr.right - cr.left;
    res.ch = cr.bottom - cr.top;
    const jl::FitRect r = jl::fitPicture(res.cw, res.ch, kW, kH);
    report("  window client " + std::to_string(res.cw) + "x" + std::to_string(res.ch) + ", picture drawn " +
           std::to_string(r.w) + "x" + std::to_string(r.h));

    // Measured: 16 s, so at least three stats.5s lines fall inside it.
    const size_t logFrom = readViewerLog().size();
    const uint64_t sent0 = video.sent.load();
    const auto t0 = Clock::now();
    PostMessageW(hwnd, WM_SETFOCUS, 0, 0);
    PostMessageW(hwnd, WM_ACTIVATE, WA_ACTIVE, 0);
    Sleep(200);
    const size_t inputsFrom = host.inputs().size();
    struct Move {
        Clock::time_point at;
        uint16_t qx = 0, qy = 0;
    };
    std::vector<Move> moves;
    for (int i = 0; msSince(t0) < 16000; ++i) {
        const int x = r.x + 8 + (i * 37) % std::max(1, r.w - 16);
        const int y = r.y + 8 + (i * 23) % std::max(1, r.h - 16);
        Move m;
        if (!jl::pointerToPicture(res.cw, res.ch, kW, kH, x, y, m.qx, m.qy)) continue;
        m.at = Clock::now();
        PostMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(x, y));
        moves.push_back(m);
        Sleep(50);
    }
    const double seconds = msSince(t0) / 1000.0;
    res.sentFps = double(video.sent.load() - sent0) / seconds;
    Sleep(1000);  // the last moves on their way, and one more stats line

    // Each move: the first 0x24 with its position on the control
    // connection, read after it was posted.
    const std::vector<InputEvent> in = host.inputs();
    std::vector<double> latency;
    std::vector<bool> used(in.size(), false);
    for (const Move& m : moves) {
        bool found = false;
        for (size_t j = inputsFrom; j < in.size(); ++j) {
            const InputEvent& e = in[j];
            if (used[j] || e.conn != controlId || e.type != 0x24 || e.payload.size() != 4 || e.at < m.at) continue;
            if (uint16_t((e.payload[0] << 8) | e.payload[1]) != m.qx || uint16_t((e.payload[2] << 8) | e.payload[3]) != m.qy)
                continue;
            used[j] = true;
            latency.push_back(std::chrono::duration<double, std::milli>(e.at - m.at).count());
            found = true;
            break;
        }
        if (!found) ++res.lost;
    }
    res.input = dist(latency);

    Shot shot;
    const bool grabbed = grabClient(hwnd, shot);
    if (grabbed) {
        writeBmp(outDir + "\\cpu-scale-" + mode + ".bmp", shot);
        res.plus = uprights(shot);
    }

    const std::string log = readViewerLog();
    res.paintedFps = statsValues(log, logFrom, "cpu_painted_fps");
    res.decodedFps = statsValues(log, logFrom, "decoded_fps");
    res.paintMsMax = statsValues(log, logFrom, "cpu_paint_ms_max");
    res.scaleMsMax = statsValues(log, logFrom, "cpu_scale_ms_max");
    res.queueMsMax = statsValues(log, logFrom, "input_queue_ms_max");
    finish();
    Sleep(300);
    res.summary = lineWith(readViewerLog(), "SUMMARY ");
    res.ran = true;

    auto list = [](const std::vector<double>& v, int decimals) {
        std::string s;
        for (double x : v) s += (s.empty() ? "" : " ") + num(x, decimals);
        return s.empty() ? std::string("none") : s;
    };
    report("  fake host sent " + num(res.sentFps) + " fps for " + num(seconds) + " s");
    report("  stats.5s decoded_fps:       " + list(res.decodedFps, 1));
    report("  stats.5s cpu_painted_fps:   " + list(res.paintedFps, 1));
    report("  stats.5s cpu_paint_ms_max:  " + list(res.paintMsMax, 1));
    report("  stats.5s cpu_scale_ms_max:  " + list(res.scaleMsMax, 1));
    report("  stats.5s input_queue_ms_max: " + list(res.queueMsMax, 1));
    report("  input WM_MOUSEMOVE -> 0x24: " + res.input.text() + ", lost " + std::to_string(res.lost) + " of " +
           std::to_string(moves.size()));
    report("  '+' uprights left (0..1):   " + list(res.plus, 2));
    report("  SUMMARY cpu_scale=" + summaryField(res.summary, "cpu_scale") +
           " cpu_painted_frames=" + summaryField(res.summary, "cpu_painted_frames") +
           " decoded_frames=" + summaryField(res.summary, "decoded_frames") +
           " cpu_paint_ms_max=" + summaryField(res.summary, "cpu_paint_ms_max") +
           " cpu_scale_ms_max=" + summaryField(res.summary, "cpu_scale_ms_max") +
           " present_max_ms=" + summaryField(res.summary, "present_max_ms") +
           " input_queue_ms_max=" + summaryField(res.summary, "input_queue_ms_max"));

    check(!res.paintedFps.empty() && *std::max_element(res.paintedFps.begin(), res.paintedFps.end()) > 0,
          mode + ": the viewer painted frames (cpu_painted_fps in its stats lines)");
    check(summaryField(res.summary, "cpu_scale") == mode, mode + ": SUMMARY cpu_scale=" + mode);
    check(!moves.empty() && res.lost * 10 <= moves.size(),
          mode + ": the moves reached the fake host (lost " + std::to_string(res.lost) + " of " +
              std::to_string(moves.size()) + ")");
    check(grabbed, mode + ": PrintWindow of the viewer");
    if (mode != "nearest" && grabbed) {
        const double worst = res.plus.empty() ? 0.0 : *std::min_element(res.plus.begin(), res.plus.end());
        check(worst >= 0.15, mode + ": every '+' kept its upright (weakest " + num(worst, 2) + " of the contrast)");
    }
    if (gFailures == 0) removeTestDir();
    return res;
}

bool parseSize(const std::wstring& s, int& w, int& h) {
    return std::swscanf(s.c_str(), L"%dx%d", &w, &h) == 2 && w > 0 && h > 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::printf("usage: JerislinkCpuScaleBench <Jerislink.exe> <out dir> [--display WxH]\n");
        return 2;
    }
    int displayW = 0, displayH = 0;
    if (argc >= 5 && std::wstring(argv[3]) == L"--display" && !parseSize(argv[4], displayW, displayH)) {
        std::printf("bad --display\n");
        return 2;
    }
    // Physical pixels for GetClientRect / PrintWindow, as the viewer uses.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const std::string outDir = utf8(argv[2]);
    CreateDirectoryW(argv[2], nullptr);
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 2;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    timeBeginPeriod(1);  // the sender's 16.7 ms steps
    watchdog(480);

    bool displayChanged = false;
    if (displayW > 0) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        LONG rc = DISP_CHANGE_FAILED;
        if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) {
            dm.dmPelsWidth = DWORD(displayW);
            dm.dmPelsHeight = DWORD(displayH);
            dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
            rc = ChangeDisplaySettingsExW(nullptr, &dm, nullptr, 0, nullptr);  // this session only
        }
        displayChanged = rc == DISP_CHANGE_SUCCESSFUL;
        report(displayChanged ? "display set to " + std::to_string(displayW) + "x" + std::to_string(displayH)
                              : "display: " + std::to_string(displayW) + "x" + std::to_string(displayH) +
                                    " refused (" + std::to_string(rc) + "), running at the current mode");
        Sleep(1000);
    }
    report("display " + std::to_string(GetSystemMetrics(SM_CXSCREEN)) + "x" +
           std::to_string(GetSystemMetrics(SM_CYSCREEN)) + ", " + std::to_string(std::thread::hardware_concurrency()) +
           " logical processors");

    benchScales(1793, 1008, "lab");

    EncodedLoop loop;
    std::string err;
    if (!encodeLoop(loop, err)) {
        std::printf("FAIL setup: encoder: %s\n", err.c_str());
        gDone = true;
        return 2;
    }
    size_t bytes = 0;
    for (const auto& a : loop.au) bytes += a.size();
    report("encoded " + std::to_string(loop.au.size()) + " frames 1920x1080, " +
           num(double(bytes) * 8.0 * kFps / double(loop.au.size()) / 1e6) + " Mbit/s at 60 fps");

    std::vector<ModeResult> results;
    for (const char* mode : {"area", "halftone", "nearest"}) results.push_back(runMode(argv[1], outDir, loop, mode));
    // The size the viewer drew the picture here, if it is not the lab's.
    if (results[0].ran) {
        const jl::FitRect here = jl::fitPicture(results[0].cw, results[0].ch, kW, kH);
        if (here.w != 1793 && here.w > 0 && here.w < kW) benchScales(here.w, here.h, "this machine");
    }

    report("RESULT mode painted_fps(p50 of 5 s windows) input_ms(p50/p95/max) paint_ms_max scale_ms_max plus_min");
    for (const ModeResult& m : results) {
        if (!m.ran) {
            report("RESULT " + m.mode + " did not run");
            continue;
        }
        const Dist p = dist(m.paintedFps);
        report("RESULT " + m.mode + " " + num(p.p50) + " " + num(m.input.p50, 2) + "/" + num(m.input.p95, 2) + "/" +
               num(m.input.max, 2) + " " + summaryField(m.summary, "cpu_paint_ms_max") + " " +
               summaryField(m.summary, "cpu_scale_ms_max") + " " +
               num(m.plus.empty() ? 0.0 : *std::min_element(m.plus.begin(), m.plus.end()), 2));
    }

    if (displayChanged) ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
    gDone = true;
    std::ofstream(outDir + "\\cpu-scale-bench.txt", std::ios::binary) << gReport;
    timeEndPeriod(1);
    MFShutdown();
    WSACleanup();
    std::printf("%s: %d failed\n", gFailures ? "FAIL" : "OK", gFailures);
    return gFailures ? 1 : 0;
}
