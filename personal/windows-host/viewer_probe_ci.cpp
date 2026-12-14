// JerisLink Windows host, CI only (#107 hand test of 2026-12-14): the
// viewer's own control exchange against the service's agent on the lock
// screen, the way the installed host runs (LocalSystem service, --service,
// its agent as SYSTEM on WinSta0 in the console session).
//
// The hand test saw the lock screen and could not type into it. The host
// log had "video.config ... capture_time=off frame_shown=off": the viewer
// that connected did not set VIDEO_CONFIG caps 0x20 (it sends no MRC1 0x28
// FRAME_SHOWN), so H7b follow mode kept that viewer on H7a's rule, input
// only on the user's own unlocked desktop (desktop.gate input=user_only),
// by design. This probe checks both sides on a runner whose session is
// locked:
//   viewer  the viewer's own VIDEO_CONFIG (ControlChannel::videoConfigPayload,
//           caps 0x3d with H.264 and audio), then FRAME_SHOWN naming the
//           first frame the host logged as sent on this visit
//           ("desktop.input proof=sent"), then Shift down and up, which
//           the host has to put on the Winlogon desktop
//           ("desktop.input sent=key desktop=Winlogon").
//   old     the same with caps 0x0d, as a viewer from before H7b (and
//           before MR02 capture times) asks, and no FRAME_SHOWN: its keys
//           are refused on the lock screen.
//   old-ignored  (#107 review, round 15, item 2) as old, but the key it
//           sends is semantic 0, which has no Windows key: the host drops
//           it before the gate. The step's checks for an old viewer have
//           to fail for it, or they would pass for keys that never got to
//           the gate.
// Each mode prints the host's stats line from before its keys and one from
// after them ("probe: stats before: ...", "probe: stats after: ..."): the
// gate's counts (gate_sent, gate_refused) and the key counts there count
// from the host's start, so the step reads what these keys did.
// The step in windows-host.yml reads the host log for the rest.
//
// Usage (CI=true, the password the service has in JLH_CI_PASSWORD):
//   JerisLinkHostViewerProbe viewer|old|old-ignored <host.log>
// Connects to 127.0.0.1:38400 (ListenMode loopback). Exit 0 when each
// action went out; anything else says which did not.
#include "../windows-client/control_channel.hpp"  // its Winsock headers before any windows.h

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint16_t kControlPort = 38400;
constexpr uint16_t kVideoPort = 38402;  // the viewer's MR02 port the host sends to (host_main.cpp kVideoPort)
constexpr uint16_t kShift = 4;          // keymap.hpp kShift
constexpr uint16_t kNoKey = 0;          // semanticToVk(0) == 0: no Windows key (host_test.cpp)

uint64_t fileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) return 0;
    return (uint64_t(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
}

// What the host appended to its log from byte `from` on; the host keeps
// it open for writing.
std::string readFrom(const std::wstring& path, uint64_t from) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string out;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(h, &size) && uint64_t(size.QuadPart) > from) {
        LARGE_INTEGER at{};
        at.QuadPart = LONGLONG(from);
        if (SetFilePointerEx(h, at, nullptr, FILE_BEGIN)) {
            out.resize(size_t(uint64_t(size.QuadPart) - from));
            size_t done = 0;
            while (done < out.size()) {
                DWORD got = 0;
                const DWORD want = DWORD(std::min<size_t>(out.size() - done, size_t(1) << 20));
                if (!ReadFile(h, out.data() + done, want, &got, nullptr) || got == 0) break;
                done += got;
            }
            out.resize(done);
        }
    }
    CloseHandle(h);
    return out;
}

std::vector<std::string> linesWith(const std::string& text, const std::string& needle) {
    std::vector<std::string> hits;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find(needle) != std::string::npos) hits.push_back(std::move(line));
        at = end + 1;
    }
    return hits;
}

// "<key>=<digits>" in `line`.
std::optional<uint64_t> field(const std::string& line, const std::string& key) {
    const std::string k = " " + key + "=";
    const size_t at = line.find(k);
    if (at == std::string::npos) return std::nullopt;
    size_t i = at + k.size();
    if (i >= line.size() || line[i] < '0' || line[i] > '9') return std::nullopt;
    uint64_t v = 0;
    for (; i < line.size() && line[i] >= '0' && line[i] <= '9'; ++i) v = v * 10 + uint64_t(line[i] - '0');
    return v;
}

bool sendAll(SOCKET s, const std::vector<uint8_t>& b) {
    size_t off = 0;
    while (off < b.size()) {
        const int n = send(s, reinterpret_cast<const char*>(b.data() + off), int(b.size() - off), 0);
        if (n <= 0) return false;
        off += size_t(n);
    }
    return true;
}

std::vector<uint8_t> mrc1(uint8_t type, const std::vector<uint8_t>& payload) {
    const uint16_t n = uint16_t(payload.size());
    std::vector<uint8_t> b{'M', 'R', 'C', '1', 1, type, uint8_t(n >> 8), uint8_t(n)};
    b.insert(b.end(), payload.begin(), payload.end());
    return b;
}

std::wstring widen(const char* s) {
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w.data(), n);
    w.resize(size_t(n - 1));
    return w;
}

// Waits up to `ms` for a line of the log (from `from`) with `needle` that
// `accept` takes; the newest such line.
template <class Accept>
std::optional<std::string> waitLine(const std::wstring& log, uint64_t from, const std::string& needle, int ms,
                                    Accept accept) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
    do {
        const auto hits = linesWith(readFrom(log, from), needle);
        for (auto it = hits.rbegin(); it != hits.rend(); ++it)
            if (accept(*it)) return *it;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    } while (Clock::now() < deadline);
    return std::nullopt;
}

// The newest stats line of the log from `from` on, waiting up to `ms`
// (the host writes one a second while a viewer is connected).
std::optional<std::string> statsFrom(const std::wstring& log, uint64_t from, int ms) {
    return waitLine(log, from, " stats ", ms, [](const std::string& l) {
        return field(l, "gate_sent").has_value() && field(l, "gate_refused").has_value() &&
               field(l, "input_keys").has_value() && field(l, "input_keys_fail").has_value() &&
               field(l, "control_conns").has_value();
    });
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* ci = std::getenv("CI");
    if (!ci || std::string(ci) != "true") {
        std::printf("FAIL JerisLinkHostViewerProbe runs on CI only (CI=true)\n");
        return 64;
    }
    const std::string mode = argc == 3 ? std::string(argv[1]) : std::string();
    if (mode != "viewer" && mode != "old" && mode != "old-ignored") {
        std::printf("usage: JerisLinkHostViewerProbe viewer|old|old-ignored <host.log>\n");
        return 64;
    }
    const bool viewer = mode == "viewer";
    const uint16_t keyCode = mode == "old-ignored" ? kNoKey : kShift;
    const std::wstring log = widen(argv[2]);
    const char* pw = std::getenv("JLH_CI_PASSWORD");
    const std::wstring password = pw ? widen(pw) : std::wstring();
    if (log.empty() || password.empty()) {
        std::printf("FAIL the host log path or JLH_CI_PASSWORD is empty or not UTF-8\n");
        return 64;
    }

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::printf("FAIL WSAStartup\n");
        return 70;
    }
    // The host sends MR02 to the viewer's port: something there takes it
    // (and drops it), as the viewer's receiver would.
    std::atomic<bool> stop{false};
    SOCKET udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    std::thread drain;
    if (udp != INVALID_SOCKET) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(kVideoPort);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        const DWORD rcvMs = 200;
        setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvMs), sizeof(rcvMs));
        if (bind(udp, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) {
            drain = std::thread([&] {
                std::vector<char> b(65536);
                uint64_t n = 0;
                while (!stop.load()) {
                    if (recv(udp, b.data(), int(b.size()), 0) > 0) ++n;
                }
                std::printf("probe: %llu datagrams on 127.0.0.1:%u\n", (unsigned long long)n, unsigned(kVideoPort));
            });
        } else {
            std::printf("probe: warning: UDP 127.0.0.1:%u not bound (WSA %d)\n", unsigned(kVideoPort), WSAGetLastError());
        }
    }
    auto finish = [&](int code) {
        stop.store(true);
        if (drain.joinable()) drain.join();
        if (udp != INVALID_SOCKET) closesocket(udp);
        WSACleanup();
        std::printf("probe: done exit=%d\n", code);
        return code;
    };

    const uint64_t start = fileSize(log);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(kControlPort);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s == INVALID_SOCKET || connect(s, reinterpret_cast<sockaddr*>(&to), sizeof(to)) != 0) {
        std::printf("FAIL connect 127.0.0.1:%u (WSA %d)\n", unsigned(kControlPort), WSAGetLastError());
        if (s != INVALID_SOCKET) closesocket(s);
        return finish(2);
    }
    const BOOL noDelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

    // The viewer's own AUTH, as a user's Connect (it may take the session over).
    wchar_t temp[MAX_PATH + 1]{};
    const DWORD tn = GetTempPathW(MAX_PATH + 1, temp);
    jl::auth::Client::Options o;
    o.password = password;
    o.storeDir = std::wstring(temp, tn) + L"jlh-viewer-probe-" + std::to_wstring(GetCurrentProcessId());
    o.intent = jl::auth::LoginIntent::UserConnect;
    o.log = [](const std::string& l) { std::printf("auth: %s\n", l.c_str()); };
    jl::auth::Client client(std::move(o));
    const auto r = client.handshake(s, jl::auth::Channel::Control, 1.0);
    std::printf("probe: auth %s\n", jl::auth::outcomeName(r.outcome));
    if (r.outcome != jl::auth::Outcome::Ok) {
        closesocket(s);
        return finish(3);
    }

    // The viewer's own VIDEO_CONFIG (an old viewer: without 0x20 and 0x10).
    std::vector<uint8_t> payload = ControlChannel::videoConfigPayload("h264", true, false, 18, true);
    if (!viewer) payload[2] = uint8_t(payload[2] & ~(jl::hostinfo::kViewerCapFrameShown | jl::hostinfo::kViewerCapCaptureTime));
    std::printf("probe: mode=%s viewer_caps=0x%02x\n", mode.c_str(), unsigned(payload[2]));
    VideoConfigResult vc;
    const auto x = ControlChannel::exchangeVideoConfig(s, 2000, payload, false, vc);
    const bool hostFrameShown = jl::hostinfo::frameShownFor(vc.hostInfo);
    std::printf("probe: video_config %s negotiated=%d host_info=%s host_frame_shown=%d\n",
                x == ControlChannel::VideoExchange::Ok ? "ok" : "failed", int(vc.negotiated),
                vc.hostInfo ? "yes" : "no", int(hostFrameShown));
    if (x != ControlChannel::VideoExchange::Ok || !vc.negotiated || !hostFrameShown) {
        closesocket(s);
        return finish(4);
    }

    // The first frame of this visit the host sent.
    const auto sent = waitLine(log, start, "desktop.input proof=sent gen=", 30000,
                               [](const std::string& l) { return field(l, "fid").has_value(); });
    if (!sent) {
        std::printf("FAIL no 'desktop.input proof=sent' in the host log within 30 s\n");
        closesocket(s);
        return finish(5);
    }
    std::printf("probe: host: %s\n", sent->c_str());
    uint64_t fid = *field(*sent, "fid");
    const uint64_t gen = field(*sent, "gen").value_or(0);

    int code = 0;
    uint64_t keysFrom = fileSize(log);
    if (viewer) {
        // FRAME_SHOWN for it, again for a newer visit's first frame while
        // none is proven (a lock or desktop change in between).
        std::optional<std::string> shown;
        const auto deadline = Clock::now() + std::chrono::seconds(20);
        uint64_t named = 0;
        while (!shown && Clock::now() < deadline) {
            if (fid != named) {
                if (!sendAll(s, mrc1(jl::hostinfo::kFrameShownType, jl::hostinfo::frameShownPayload(fid)))) {
                    std::printf("FAIL FRAME_SHOWN not sent\n");
                    closesocket(s);
                    return finish(6);
                }
                std::printf("probe: FRAME_SHOWN fid=%llu sent\n", (unsigned long long)fid);
                named = fid;
            }
            shown = waitLine(log, start, "desktop.input proof=shown gen=" + std::to_string(gen) + " ", 1000,
                             [](const std::string&) { return true; });
            if (!shown) {
                const auto newer = waitLine(log, start, "desktop.input proof=sent gen=" + std::to_string(gen) + " ", 1,
                                            [](const std::string& l) { return field(l, "fid").has_value(); });
                if (newer) fid = *field(*newer, "fid");
            }
        }
        if (!shown) {
            std::printf("FAIL no 'desktop.input proof=shown gen=%llu' within 20 s\n", (unsigned long long)gen);
            closesocket(s);
            return finish(7);
        }
        std::printf("probe: host: %s\n", shown->c_str());
        keysFrom = fileSize(log);
    }

    // The host's counts before the keys: a stats line written after this
    // connection's set-up (and, for the viewer, its proof).
    const auto before = statsFrom(log, keysFrom, 5000);
    if (!before) {
        std::printf("FAIL no stats line in the host log within 5 s before the keys\n");
        closesocket(s);
        return finish(10);
    }
    std::printf("probe: stats before: %s\n", before->c_str());

    // Shift (or, old-ignored, semantic 0) down and up, as the viewer sends a
    // key (MRC1 0x10).
    if (!sendAll(s, mrc1(0x10, {1, uint8_t(keyCode >> 8), uint8_t(keyCode)})) ||
        !sendAll(s, mrc1(0x10, {0, uint8_t(keyCode >> 8), uint8_t(keyCode)}))) {
        std::printf("FAIL the key was not sent\n");
        closesocket(s);
        return finish(8);
    }
    std::printf("probe: %s down and up sent\n", keyCode == kShift ? "Shift" : "semantic 0 (no Windows key)");
    if (viewer) {
        const auto key = waitLine(log, keysFrom, "desktop.input sent=key desktop=", 10000,
                                  [](const std::string&) { return true; });
        if (key) {
            std::printf("probe: host: %s\n", key->c_str());
        } else {
            std::printf("FAIL no 'desktop.input sent=key' in the host log within 10 s\n");
            code = 9;
        }
    }
    // The counts after them: a stats line written from 1.5 s after the keys
    // went out (the host takes them as they come, well within that).
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    const auto after = statsFrom(log, fileSize(log), 5000);
    if (after) {
        std::printf("probe: stats after: %s\n", after->c_str());
    } else {
        std::printf("FAIL no stats line in the host log within 5 s after the keys\n");
        if (code == 0) code = 11;
    }
    closesocket(s);
    return finish(code);
}
