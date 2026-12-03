// JerisLink Windows host (H5): bidirectional text clipboard channel (MRC1
// 0x30 CLIPBOARD_HELLO, 0x31 CLIPBOARD_TEXT) and Win32 clipboard backend
// (CF_UNICODETEXT + CF_HDROP), routed exclusively through UserContext.
//
// Wire matches windows-client/clipboard_channel.cpp and mac-host
// ControlServer.swift:
// - Viewer authenticates as Channel::Clipboard, sends 0x30 (empty payload).
// - Both sides exchange 0x31 with UTF-8 text (max 60 KiB).
// - 0x01 PING (4 bytes) is echoed as 0x02 PONG.
// - Loop prevention: remote writes update lastRemoteApplied / lastSent /
//   lastSeq so they never echo back; own CF_HDROP staging writes are tracked
//   by sequence number and never sent back as text; Explorer file copies
//   (CF_HDROP) while an announce file session is open are not sent as text;
//   clipboard changes during an active viewer file pull wait until pullHold
//   expires (3 s).
// - Privacy: clipboard contents are NEVER logged (byte counts only).
// - Security: every Win32 clipboard call runs inside UserContext::run() and
//   verifies UserContext::currentThreadInUserContext(); every write and send
//   checks the connection epoch (ConnLife::revoked) and policy/blacklist.
#pragma once

#include "host_auth_conn.hpp"
#include "user_context.hpp"
#include "../windows-client/file_path_safety.hpp"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#ifdef _WIN32
#include <shellapi.h>
#include <shlobj.h>
#endif

namespace jlh {

inline constexpr uint8_t kMsgClipboardText = 0x31;
inline constexpr size_t kMaxClipboardBytes = 60 * 1024;
inline constexpr int kClipboardPollMs = 100;
inline constexpr int64_t kPullHoldMs = 3000;
inline constexpr int64_t kChannelHelloTimeoutMs = 5'000;
inline constexpr int64_t kClipboardFrameTimeoutMs = 15'000;
inline constexpr size_t kMaxClipboardDropFiles = 10'000;
inline constexpr size_t kMaxClipboardDropPathChars = 32'767;
inline constexpr size_t kMaxClipboardDropTotalChars = 4u * 1024u * 1024u;

// Commit serializer for side-effecting clipboard/file commits with
// lock-free session revocation signaling.
//
// Design invariant (never blocks SessionBroker::orderM_):
// - SessionBroker::onVoid() calls noteRevoked(), which ONLY increments an
//   atomic counter — it NEVER acquires CommitGate::mu_ or waits on OS I/O.
// - Committers pass `isLive` into both commitIfLive() and the Win32 clipboard
//   backend so a revoked session aborts before mutating the clipboard or
//   renaming files even if an earlier OS call was delayed.
class CommitGate {
public:
    // Checks `isLive()` and runs `action()` atomically with respect to other
    // committers under `mu_`. Returns false without running `action()` if
    // `isLive()` is false.
    template <class LiveFn, class ActionFn>
    bool commitIfLive(LiveFn&& isLive, ActionFn&& action) {
        std::lock_guard<std::mutex> lock(mu_);
        if constexpr (std::is_constructible_v<bool, LiveFn&>) {
            if (static_cast<bool>(isLive) && !isLive()) return false;
        } else {
            if (!isLive()) return false;
        }
        action();
        return true;
    }

    // Lock-free revocation notification called from SessionBroker::onVoid().
    // Never acquires `mu_` and never waits on clipboard or filesystem I/O.
    void noteRevoked() noexcept { revocationEpoch_.fetch_add(1, std::memory_order_acq_rel); }

    uint64_t revocationEpoch() const noexcept { return revocationEpoch_.load(std::memory_order_acquire); }

private:
    std::mutex mu_;
    std::atomic<uint64_t> revocationEpoch_{0};
};

// Shared coordination between the text clipboard session(s) and file session(s).
class ClipboardCoord {
public:
    void addAnnounceSession() { ++announceSessions_; }
    void removeAnnounceSession() { --announceSessions_; }
    bool announceSessionsOpen() const { return announceSessions_.load() > 0; }

    void notePullServe(int64_t nowMs = auth::monoMs()) { lastPullServeMs_.store(nowMs); }
    bool pullHeld(int64_t nowMs = auth::monoMs()) const {
        const int64_t t = lastPullServeMs_.load();
        return t > 0 && nowMs >= t && (nowMs - t) < kPullHoldMs;
    }

    std::atomic<uint64_t> sent{0};
    std::atomic<uint64_t> received{0};
    std::atomic<uint64_t> skippedOversize{0};
    std::atomic<uint64_t> invalidUtf8{0};

private:
    std::atomic<int> announceSessions_{0};
    std::atomic<int64_t> lastPullServeMs_{0};
};

// Abstract clipboard interface so unit and loopback tests can inject a fake
// clipboard without touching the real Windows desktop clipboard.
class HostClipboardBackend {
public:
    virtual ~HostClipboardBackend() = default;

    // Monotonic change counter (GetClipboardSequenceNumber on Windows).
    virtual uint32_t sequenceNumber() = 0;

    // Current clipboard text as UTF-8, or nullopt if clipboard holds no text,
    // exceeds kMaxClipboardBytes (sets *oversize = true when provided), or
    // UserContext refused.
    virtual std::optional<std::string> readTextUtf8(bool* oversize = nullptr) = 0;

    // Writes UTF-8 text to the clipboard. Returns the new sequence number on
    // success, or nullopt if failed, revoked (`isLive` false), or UserContext
    // refused.
    virtual std::optional<uint32_t> writeTextUtf8(const std::string& utf8) = 0;

    virtual std::optional<uint32_t> writeTextUtf8IfLive(const std::string& utf8, const std::function<bool()>& isLive) {
        if (isLive && !isLive()) return std::nullopt;
        return writeTextUtf8(utf8);
    }

    // Reads CF_HDROP paths if the clipboard currently holds file drops.
    virtual std::optional<std::vector<std::wstring>> readFileDropPaths() = 0;

    // Writes staged file paths as CF_HDROP (with DROPEFFECT_COPY) and records
    // the resulting sequence number in ownFileWriteSeq().
    virtual std::optional<uint32_t> writeFileDropPaths(const std::vector<std::wstring>& paths) = 0;

    virtual std::optional<uint32_t> writeFileDropPathsIfLive(const std::vector<std::wstring>& paths,
                                                             const std::function<bool()>& isLive) {
        if (isLive && !isLive()) return std::nullopt;
        return writeFileDropPaths(paths);
    }

    // Sequence number of this host's most recent writeFileDropPaths() call
    // (0 if none yet). Used to avoid echoing staged paste paths back.
    virtual uint32_t ownFileWriteSeq() const = 0;
};

#ifdef _WIN32
namespace detail {

// Bounded CF_UNICODETEXT parser: never scans past `rawBytes` and rejects text
// whose UTF-8 representation exceeds `maxUtf8Bytes` before allocating output.
inline bool parseClipboardUnicodeBuffer(const void* data, size_t rawBytes, size_t maxUtf8Bytes, std::string& utf8Out,
                                        bool& oversize) {
    utf8Out.clear();
    oversize = false;
    if (!data || rawBytes < sizeof(wchar_t)) return false;
    const size_t availWchars = rawBytes / sizeof(wchar_t);
    // Every UTF-16 code unit encodes to at least 1 UTF-8 byte, so scanning at
    // most maxUtf8Bytes + 1 code units is both exact and O(maxUtf8Bytes).
    const size_t scanCap = std::min<size_t>(availWchars, maxUtf8Bytes + 1);
    const auto* wptr = static_cast<const wchar_t*>(data);
    size_t wlen = 0;
    while (wlen < scanCap && wptr[wlen] != L'\0') ++wlen;
    if (wlen > maxUtf8Bytes) {
        oversize = true;
        return false;
    }
    if (wlen == 0) return true;
    // If no NUL was found within availWchars, check whether the buffer itself
    // was truncated without NUL vs legitimately filled; only read wlen chars.
    if (wlen > size_t(INT_MAX)) {
        oversize = true;
        return false;
    }
    const int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wptr, int(wlen), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return false;
    if (size_t(needed) > maxUtf8Bytes) {
        oversize = true;
        return false;
    }
    utf8Out.resize(size_t(needed));
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wptr, int(wlen), utf8Out.data(), needed, nullptr, nullptr) !=
        needed) {
        utf8Out.clear();
        return false;
    }
    return true;
}

// Bounded CF_HDROP (DROPFILES) parser: respects actual GlobalSize (`rawBytes`),
// requires NUL-terminated entries and double-NUL terminator inside the buffer,
// and enforces entry count, per-path length, and total character caps before
// allocating output strings.
inline std::optional<std::vector<std::wstring>> parseDropFilesBuffer(
    const void* data, size_t rawBytes, size_t maxFiles = kMaxClipboardDropFiles,
    size_t maxPathChars = kMaxClipboardDropPathChars, size_t maxTotalChars = kMaxClipboardDropTotalChars) {
    if (!data || rawBytes < sizeof(DROPFILES)) return std::nullopt;
    DROPFILES df{};
    std::memcpy(&df, data, sizeof(df));
    if (df.pFiles < sizeof(DROPFILES) || df.pFiles >= rawBytes) return std::nullopt;

    const auto* payload = static_cast<const uint8_t*>(data) + df.pFiles;
    const size_t payloadBytes = rawBytes - df.pFiles;
    std::vector<std::wstring> paths;
    size_t totalChars = 0;

    if (df.fWide) {
        const size_t totalUnits = payloadBytes / sizeof(wchar_t);
        size_t pos = 0;
        bool terminated = false;
        while (pos < totalUnits) {
            wchar_t first = 0;
            std::memcpy(&first, payload + pos * sizeof(wchar_t), sizeof(wchar_t));
            if (first == L'\0') {
                terminated = true;
                break;
            }
            if (paths.size() >= maxFiles) return std::nullopt;
            const size_t remaining = totalUnits - pos;
            const size_t scanMax = std::min<size_t>(remaining, maxPathChars + 1);
            size_t len = 0;
            bool foundNul = false;
            while (len < scanMax) {
                wchar_t ch = 0;
                std::memcpy(&ch, payload + (pos + len) * sizeof(wchar_t), sizeof(wchar_t));
                if (ch == L'\0') {
                    foundNul = true;
                    break;
                }
                ++len;
            }
            if (!foundNul || len == 0 || len > maxPathChars) return std::nullopt;
            if (len > maxTotalChars || totalChars > maxTotalChars - len) return std::nullopt;
            std::wstring entry(len, L'\0');
            std::memcpy(entry.data(), payload + pos * sizeof(wchar_t), len * sizeof(wchar_t));
            totalChars += len;
            paths.push_back(std::move(entry));
            pos += len + 1;
        }
        if (!terminated || paths.empty()) return std::nullopt;
        return paths;
    }

    // ANSI DROPFILES (fWide == 0).
    size_t pos = 0;
    bool terminated = false;
    while (pos < payloadBytes) {
        if (payload[pos] == '\0') {
            terminated = true;
            break;
        }
        if (paths.size() >= maxFiles) return std::nullopt;
        const size_t remaining = payloadBytes - pos;
        const size_t scanMax = std::min<size_t>(remaining, maxPathChars * 4 + 1);
        const void* nul = std::memchr(payload + pos, '\0', scanMax);
        if (!nul) return std::nullopt;
        const size_t lenBytes = static_cast<const uint8_t*>(nul) - (payload + pos);
        if (lenBytes == 0 || lenBytes > size_t(INT_MAX)) return std::nullopt;
        const int wlen = MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(payload + pos), int(lenBytes),
                                             nullptr, 0);
        if (wlen <= 0 || size_t(wlen) > maxPathChars) return std::nullopt;
        if (size_t(wlen) > maxTotalChars || totalChars > maxTotalChars - size_t(wlen)) return std::nullopt;
        std::wstring entry(size_t(wlen), L'\0');
        if (MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(payload + pos), int(lenBytes), entry.data(),
                                wlen) != wlen) {
            return std::nullopt;
        }
        totalChars += size_t(wlen);
        paths.push_back(std::move(entry));
        pos += lenBytes + 1;
    }
    if (!terminated || paths.empty()) return std::nullopt;
    return paths;
}

}  // namespace detail

// Real Win32 clipboard backend: every clipboard call runs inside UserContext,
// verifies UserContext::currentThreadInUserContext(), uses a valid message-only
// owner HWND (required by EmptyClipboard + SetClipboardData), and bounds all
// clipboard reads by GlobalSize and protocol limits.
class WinClipboardBackend final : public HostClipboardBackend {
public:
    explicit WinClipboardBackend(UserContext& ctx) : ctx_(ctx) {}

    uint32_t sequenceNumber() override {
        uint32_t seq = 0;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            seq = uint32_t(GetClipboardSequenceNumber());
        });
        return st == UserContextStatus::Ok ? seq : 0;
    }

    std::optional<std::string> readTextUtf8(bool* oversize = nullptr) override {
        if (oversize) *oversize = false;
        std::optional<std::string> result;
        bool wasOversize = false;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            std::lock_guard<std::mutex> lock(mu_);
            ScopedClipboardSession clip;
            if (!clip.open()) return;
            HANDLE h = GetClipboardData(CF_UNICODETEXT);
            if (!h) return;
            const SIZE_T rawBytes = GlobalSize(h);
            if (rawBytes < sizeof(wchar_t)) return;
            const void* p = GlobalLock(h);
            if (!p) return;
            std::string utf8;
            const bool ok = detail::parseClipboardUnicodeBuffer(p, rawBytes, kMaxClipboardBytes, utf8, wasOversize);
            GlobalUnlock(h);
            if (ok) result = std::move(utf8);
        });
        if (oversize) *oversize = wasOversize;
        if (st != UserContextStatus::Ok) return std::nullopt;
        return result;
    }

    std::optional<uint32_t> writeTextUtf8(const std::string& utf8) override {
        return writeTextUtf8IfLive(utf8, {});
    }

    std::optional<uint32_t> writeTextUtf8IfLive(const std::string& utf8,
                                                const std::function<bool()>& isLive) override {
        if (isLive && !isLive()) return std::nullopt;
        if (utf8.size() > kMaxClipboardBytes || !jl::file::path::validUtf8(utf8)) return std::nullopt;
        std::wstring wide;
        if (!utf8ToWide(utf8, wide)) return std::nullopt;
        std::optional<uint32_t> seq;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            if (isLive && !isLive()) return;
            std::lock_guard<std::mutex> lock(mu_);
            if (isLive && !isLive()) return;
            ScopedClipboardSession clip;
            if (!clip.open(isLive)) return;
            // Final liveness check right after OpenClipboard and BEFORE
            // EmptyClipboard/SetClipboardData so a revoked session can never
            // clear or overwrite a newer session's clipboard.
            if (isLive && !isLive()) return;
            if (!EmptyClipboard()) return;
            const SIZE_T bytes = (wide.size() + 1) * sizeof(wchar_t);
            HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (!h) return;
            void* p = GlobalLock(h);
            if (!p) {
                GlobalFree(h);
                return;
            }
            std::memcpy(p, wide.c_str(), bytes);
            GlobalUnlock(h);
            if (!SetClipboardData(CF_UNICODETEXT, h)) {
                GlobalFree(h);
                return;
            }
            seq = uint32_t(GetClipboardSequenceNumber());
        });
        if (st != UserContextStatus::Ok) return std::nullopt;
        return seq;
    }

    std::optional<std::vector<std::wstring>> readFileDropPaths() override {
        std::optional<std::vector<std::wstring>> out;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            std::lock_guard<std::mutex> lock(mu_);
            if (!IsClipboardFormatAvailable(CF_HDROP)) return;
            ScopedClipboardSession clip;
            if (!clip.open()) return;
            HANDLE h = GetClipboardData(CF_HDROP);
            if (!h) return;
            const SIZE_T rawBytes = GlobalSize(h);
            if (rawBytes < sizeof(DROPFILES)) return;
            const void* p = GlobalLock(h);
            if (!p) return;
            out = detail::parseDropFilesBuffer(p, rawBytes);
            GlobalUnlock(h);
        });
        if (st != UserContextStatus::Ok) return std::nullopt;
        return out;
    }

    std::optional<uint32_t> writeFileDropPaths(const std::vector<std::wstring>& paths) override {
        return writeFileDropPathsIfLive(paths, {});
    }

    std::optional<uint32_t> writeFileDropPathsIfLive(const std::vector<std::wstring>& paths,
                                                     const std::function<bool()>& isLive) override {
        if (isLive && !isLive()) return std::nullopt;
        if (paths.empty() || paths.size() > kMaxClipboardDropFiles) return std::nullopt;
        // Build double-NUL-terminated wide path buffer, stripping "\\?\" when
        // unnecessary so Explorer accepts normal Win32 paths in CF_HDROP.
        size_t chars = 1;  // final NUL
        std::vector<std::wstring> clean;
        clean.reserve(paths.size());
        for (const auto& raw : paths) {
            std::wstring p = raw;
            if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) p = L"\\\\" + p.substr(8);
            else if (p.rfind(L"\\\\?\\", 0) == 0 && p.size() - 4 < MAX_PATH) p = p.substr(4);
            if (p.empty() || p.size() > kMaxClipboardDropPathChars) return std::nullopt;
            if (p.size() > kMaxClipboardDropTotalChars || chars > kMaxClipboardDropTotalChars - p.size())
                return std::nullopt;
            if (p.size() > (SIZE_MAX / sizeof(wchar_t)) - chars - 1) return std::nullopt;
            chars += p.size() + 1;
            clean.push_back(std::move(p));
        }
        const SIZE_T payloadBytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
        std::optional<uint32_t> seq;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            if (isLive && !isLive()) return;
            std::lock_guard<std::mutex> lock(mu_);
            if (isLive && !isLive()) return;
            ScopedClipboardSession clip;
            if (!clip.open(isLive)) return;
            if (isLive && !isLive()) return;
            if (!EmptyClipboard()) return;
            HGLOBAL hDrop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, payloadBytes);
            if (!hDrop) return;
            auto* df = static_cast<DROPFILES*>(GlobalLock(hDrop));
            if (!df) {
                GlobalFree(hDrop);
                return;
            }
            df->pFiles = sizeof(DROPFILES);
            df->pt = POINT{0, 0};
            df->fNC = FALSE;
            df->fWide = TRUE;
            auto* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES));
            for (const auto& p : clean) {
                std::memcpy(dst, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
                dst += p.size() + 1;
            }
            *dst = L'\0';
            GlobalUnlock(hDrop);
            if (!SetClipboardData(CF_HDROP, hDrop)) {
                GlobalFree(hDrop);
                return;
            }
            // Hint Explorer to copy (never move/delete) staged files.
            const UINT prefFmt = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
            if (prefFmt) {
                HGLOBAL hEff = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
                if (hEff) {
                    auto* eff = static_cast<DWORD*>(GlobalLock(hEff));
                    if (eff) {
                        *eff = DROPEFFECT_COPY;
                        GlobalUnlock(hEff);
                        if (!SetClipboardData(prefFmt, hEff)) GlobalFree(hEff);
                    } else {
                        GlobalFree(hEff);
                    }
                }
            }
            const uint32_t s = uint32_t(GetClipboardSequenceNumber());
            ownFileWriteSeq_.store(s);
            seq = s;
        });
        if (st != UserContextStatus::Ok) return std::nullopt;
        return seq;
    }

    uint32_t ownFileWriteSeq() const override { return ownFileWriteSeq_.load(); }

private:
    // Creates a transient message-only HWND on the current thread (inside
    // UserContext) so OpenClipboard(hwnd) + EmptyClipboard() + SetClipboardData()
    // always has a valid owner window, and destroys the window AFTER
    // CloseClipboard() (immediate-rendered handles remain valid on the clipboard).
    class ScopedClipboardSession {
    public:
        ~ScopedClipboardSession() {
            if (opened_) CloseClipboard();
            if (hwnd_) DestroyWindow(hwnd_);
        }
        bool open(const std::function<bool()>& isLive = {}) {
            if (isLive && !isLive()) return false;
            hwnd_ = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
            if (!hwnd_) return false;
            for (int attempt = 0; attempt < 5; ++attempt) {
                if (isLive && !isLive()) return false;
                if (OpenClipboard(hwnd_)) {
                    opened_ = true;
                    return true;
                }
                if (isLive && !isLive()) return false;
                Sleep(10);
            }
            return false;
        }

    private:
        HWND hwnd_ = nullptr;
        bool opened_ = false;
    };

    static bool utf8ToWide(const std::string& utf8, std::wstring& text) {
        text.clear();
        if (utf8.empty()) return true;
        const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), int(utf8.size()), nullptr, 0);
        if (n <= 0) return false;
        text.resize(size_t(n));
        return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), int(utf8.size()), text.data(), n) == n;
    }

    UserContext& ctx_;
    std::mutex mu_;
    std::atomic<uint32_t> ownFileWriteSeq_{0};
};
#endif

// Runs one authenticated clipboard session after 0x30 CLIPBOARD_HELLO has been
// verified. Returns the reason the session ended.
inline std::string runClipboardSession(SocketHandle s, auth::AuthConn& ac, const auth::AuthOK& ok,
                                       const std::shared_ptr<auth::ConnLife>& life, HostClipboardBackend& clipboard,
                                       ClipboardCoord& coord, const std::function<bool()>& running,
                                       const std::function<void(const std::string&)>& log,
                                       int pollMs = kClipboardPollMs,
                                       const std::function<void()>& beforeApplyForTest = nullptr,
                                       CommitGate* commitGate = nullptr,
                                       int64_t frameTimeoutMs = kClipboardFrameTimeoutMs) {
    auto logLine = [&](const std::string& msg) {
        if (log) log(msg);
    };
    (void)commitGate;
    const auto isLive = [&] { return !life->revoked(); };

    uint32_t lastSeq = clipboard.sequenceNumber();
    std::optional<std::string> lastSent = clipboard.readTextUtf8();
    std::optional<std::string> lastRemoteApplied;

    const auto stopReading = [&] { return !running() || life->revoked(); };

    logLine("clipboard.open peer=" + ac.peer());
    for (;;) {
        if (!running()) return "stopping";
        if (life->revoked()) {
            ac.resetPeer();
            return "replaced";
        }
        if (!ac.admitMessage(ok, *life, kMsgClipboardText, false)) return "policy_or_peer";

        const int ready = auth::waitSocket(s, false, pollMs);
        if (ready < 0) return "socket_error";
        if (ready > 0) {
            const int64_t frameDeadline = auth::monoMs() + frameTimeoutMs;
            uint8_t h[kMrc1HeaderBytes]{};
            const ReadResult hr = recvExactBefore(s, h, sizeof(h), kReadSliceMs, frameDeadline, stopReading, auth::monoMs);
            if (hr == ReadResult::Stopped) {
                if (life->revoked()) ac.resetPeer();
                return life->revoked() ? "replaced" : "stopping";
            }
            if (hr == ReadResult::Timeout) return "frame_timeout";
            if (hr != ReadResult::Ok) return "peer_closed";
            const auto parsed = parseMrc1Header(h);
            if (!parsed) return "bad_header";
            if (parsed->length > kMaxClipboardBytes) return "too_long";
            std::vector<uint8_t> payload(parsed->length);
            if (parsed->length > 0) {
                const ReadResult pr =
                    recvExactBefore(s, payload.data(), parsed->length, kReadSliceMs, frameDeadline, stopReading, auth::monoMs);
                if (pr == ReadResult::Stopped) {
                    if (life->revoked()) ac.resetPeer();
                    return life->revoked() ? "replaced" : "stopping";
                }
                if (pr == ReadResult::Timeout) return "frame_timeout";
                if (pr != ReadResult::Ok) return "peer_closed";
            }
            if (!ac.admitMessage(ok, *life, parsed->type, false)) return "policy_or_peer";

            if (parsed->type == kMsgClipboardText) {
                std::string text(payload.begin(), payload.end());
                if (!jl::file::path::validUtf8(text)) {
                    ++coord.invalidUtf8;
                    logLine("clipboard.rejected peer=" + ac.peer() + " reason=invalid_utf8");
                    continue;
                }
                if (beforeApplyForTest) beforeApplyForTest();
                if (!isLive()) {
                    ac.resetPeer();
                    logLine("clipboard.apply_dropped peer=" + ac.peer() + " reason=replaced");
                    return "replaced";
                }
                bool appliedOk = false;
                uint32_t newSeq = lastSeq;
                // Re-check liveness right before and inside the clipboard write
                // without holding any broker or file-transfer lock across OS I/O.
                const auto cur = clipboard.readTextUtf8();
                if (!isLive()) {
                    ac.resetPeer();
                    logLine("clipboard.apply_dropped peer=" + ac.peer() + " reason=replaced");
                    return "replaced";
                }
                if (!cur || *cur != text) {
                    const auto updated = clipboard.writeTextUtf8IfLive(text, isLive);
                    if (updated) {
                        newSeq = *updated;
                        appliedOk = true;
                    }
                } else {
                    newSeq = clipboard.sequenceNumber();
                    appliedOk = true;
                }
                if (!appliedOk) {
                    if (life->revoked()) {
                        ac.resetPeer();
                        logLine("clipboard.apply_dropped peer=" + ac.peer() + " reason=replaced");
                        return "replaced";
                    }
                    logLine("clipboard.apply_failed peer=" + ac.peer());
                    continue;
                }
                lastSeq = newSeq;
                lastRemoteApplied = text;
                lastSent = text;
                ++coord.received;
                logLine("clipboard.rx peer=" + ac.peer() + " bytes=" + std::to_string(payload.size()));
            } else if (isValidPing(*parsed)) {
                if (ac.sendChecked(life.get(), "clipboard", kMsgPong, payload) != auth::CheckedSend::Sent)
                    return life->revoked() ? "replaced" : "send_failed";
            } else {
                return "unexpected_type";
            }
        }

        const uint32_t seq = clipboard.sequenceNumber();
        if (seq == lastSeq) continue;
        if (coord.pullHeld()) continue;
        lastSeq = seq;
        if (seq != 0 && seq == clipboard.ownFileWriteSeq()) continue;
        if (coord.announceSessionsOpen() && clipboard.readFileDropPaths().has_value()) continue;

        bool oversize = false;
        const auto text = clipboard.readTextUtf8(&oversize);
        const uint32_t settled = clipboard.sequenceNumber();
        if (settled != 0 && settled == clipboard.ownFileWriteSeq()) {
            lastSeq = settled;
            continue;
        }
        if (oversize || (text && text->size() > kMaxClipboardBytes)) {
            ++coord.skippedOversize;
            logLine("clipboard.skip_oversize peer=" + ac.peer() + " bytes=" +
                    std::to_string(text ? text->size() : kMaxClipboardBytes + 1));
            continue;
        }
        if (!text) continue;
        if (lastRemoteApplied && *text == *lastRemoteApplied) {
            lastRemoteApplied.reset();
            lastSent = *text;
            continue;
        }
        if (lastSent && *text == *lastSent) continue;

        auth::Bytes bytes(text->begin(), text->end());
        if (ac.sendChecked(life.get(), "clipboard", kMsgClipboardText, bytes) != auth::CheckedSend::Sent)
            return life->revoked() ? "replaced" : "send_failed";
        lastSent = *text;
        ++coord.sent;
        logLine("clipboard.tx peer=" + ac.peer() + " bytes=" + std::to_string(bytes.size()));
    }
}

}  // namespace jlh
