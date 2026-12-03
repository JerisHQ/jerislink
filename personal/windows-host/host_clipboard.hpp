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

#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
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

    // Current clipboard text as UTF-8, or nullopt if clipboard holds no text
    // or UserContext refused.
    virtual std::optional<std::string> readTextUtf8() = 0;

    // Writes UTF-8 text to the clipboard. Returns the new sequence number on
    // success, or nullopt if failed or UserContext refused.
    virtual std::optional<uint32_t> writeTextUtf8(const std::string& utf8) = 0;

    // Reads CF_HDROP paths if the clipboard currently holds file drops.
    virtual std::optional<std::vector<std::wstring>> readFileDropPaths() = 0;

    // Writes staged file paths as CF_HDROP (with DROPEFFECT_COPY) and records
    // the resulting sequence number in ownFileWriteSeq().
    virtual std::optional<uint32_t> writeFileDropPaths(const std::vector<std::wstring>& paths) = 0;

    // Sequence number of this host's most recent writeFileDropPaths() call
    // (0 if none yet). Used to avoid echoing staged paste paths back.
    virtual uint32_t ownFileWriteSeq() const = 0;
};

#ifdef _WIN32
// Real Win32 clipboard backend: every clipboard call runs inside UserContext
// and verifies UserContext::currentThreadInUserContext() before calling Win32.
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

    std::optional<std::string> readTextUtf8() override {
        std::optional<std::string> result;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            std::lock_guard<std::mutex> lock(mu_);
            if (!openWithRetry()) return;
            struct Closer {
                ~Closer() { CloseClipboard(); }
            } closer;
            HANDLE h = GetClipboardData(CF_UNICODETEXT);
            if (!h) return;
            const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(h));
            if (!p) return;
            std::wstring text(p);
            GlobalUnlock(h);
            std::string utf8;
            if (wideToUtf8(text, utf8)) result = std::move(utf8);
        });
        if (st != UserContextStatus::Ok) return std::nullopt;
        return result;
    }

    std::optional<uint32_t> writeTextUtf8(const std::string& utf8) override {
        if (!jl::file::path::validUtf8(utf8)) return std::nullopt;
        std::wstring wide;
        if (!utf8ToWide(utf8, wide)) return std::nullopt;
        std::optional<uint32_t> seq;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            std::lock_guard<std::mutex> lock(mu_);
            if (!openWithRetry()) return;
            struct Closer {
                ~Closer() { CloseClipboard(); }
            } closer;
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
            if (!openWithRetry()) return;
            struct Closer {
                ~Closer() { CloseClipboard(); }
            } closer;
            HANDLE h = GetClipboardData(CF_HDROP);
            if (!h) return;
            HDROP drop = static_cast<HDROP>(h);
            const UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, nullptr, 0);
            if (count == 0) return;
            std::vector<std::wstring> paths;
            paths.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                if (len == 0) continue;
                std::wstring path(size_t(len) + 1, L'\0');
                if (DragQueryFileW(drop, i, path.data(), len + 1) == len) {
                    path.resize(len);
                    paths.push_back(std::move(path));
                }
            }
            if (!paths.empty()) out = std::move(paths);
        });
        if (st != UserContextStatus::Ok) return std::nullopt;
        return out;
    }

    std::optional<uint32_t> writeFileDropPaths(const std::vector<std::wstring>& paths) override {
        if (paths.empty()) return std::nullopt;
        // Build double-NUL-terminated wide path buffer, stripping "\\?\" when
        // unnecessary so Explorer accepts normal Win32 paths in CF_HDROP.
        size_t chars = 1;  // final NUL
        std::vector<std::wstring> clean;
        clean.reserve(paths.size());
        for (const auto& raw : paths) {
            std::wstring p = raw;
            if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) p = L"\\\\" + p.substr(8);
            else if (p.rfind(L"\\\\?\\", 0) == 0 && p.size() - 4 < MAX_PATH) p = p.substr(4);
            if (p.empty()) return std::nullopt;
            if (p.size() > (SIZE_MAX / sizeof(wchar_t)) - chars - 1) return std::nullopt;
            chars += p.size() + 1;
            clean.push_back(std::move(p));
        }
        const SIZE_T payloadBytes = sizeof(DROPFILES) + chars * sizeof(wchar_t);
        std::optional<uint32_t> seq;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            std::lock_guard<std::mutex> lock(mu_);
            if (!openWithRetry()) return;
            struct Closer {
                ~Closer() { CloseClipboard(); }
            } closer;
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
    static bool openWithRetry() {
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (OpenClipboard(nullptr)) return true;
            Sleep(10);
        }
        return false;
    }

    static bool wideToUtf8(const std::wstring& text, std::string& utf8) {
        utf8.clear();
        if (text.empty()) return true;
        const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), int(text.size()), nullptr, 0,
                                          nullptr, nullptr);
        if (n <= 0) return false;
        utf8.resize(size_t(n));
        return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), int(text.size()), utf8.data(), n,
                                   nullptr, nullptr) == n;
    }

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
                                       const std::function<void()>& beforeApplyForTest = nullptr) {
    auto logLine = [&](const std::string& msg) {
        if (log) log(msg);
    };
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
            uint8_t h[kMrc1HeaderBytes]{};
            const ReadResult hr = recvExactUntil(s, h, sizeof(h), kReadSliceMs, stopReading);
            if (hr == ReadResult::Stopped) {
                if (life->revoked()) ac.resetPeer();
                return life->revoked() ? "replaced" : "stopping";
            }
            if (hr != ReadResult::Ok) return "peer_closed";
            const auto parsed = parseMrc1Header(h);
            if (!parsed) return "bad_header";
            if (parsed->length > kMaxClipboardBytes) return "too_long";
            std::vector<uint8_t> payload(parsed->length);
            if (parsed->length > 0) {
                const ReadResult pr = recvExactUntil(s, payload.data(), parsed->length, kReadSliceMs, stopReading);
                if (pr == ReadResult::Stopped) {
                    if (life->revoked()) ac.resetPeer();
                    return life->revoked() ? "replaced" : "stopping";
                }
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
                // Re-check epoch right before mutating the user's clipboard.
                if (life->revoked()) {
                    ac.resetPeer();
                    logLine("clipboard.apply_dropped peer=" + ac.peer() + " reason=replaced");
                    return "replaced";
                }
                const auto cur = clipboard.readTextUtf8();
                if (!cur || *cur != text) {
                    const auto updated = clipboard.writeTextUtf8(text);
                    if (!updated) {
                        if (life->revoked()) {
                            ac.resetPeer();
                            return "replaced";
                        }
                        logLine("clipboard.apply_failed peer=" + ac.peer());
                        continue;
                    }
                    lastSeq = *updated;
                } else {
                    lastSeq = clipboard.sequenceNumber();
                }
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

        const auto text = clipboard.readTextUtf8();
        const uint32_t settled = clipboard.sequenceNumber();
        if (settled != 0 && settled == clipboard.ownFileWriteSeq()) {
            lastSeq = settled;
            continue;
        }
        if (!text) continue;
        if (text->size() > kMaxClipboardBytes) {
            ++coord.skippedOversize;
            logLine("clipboard.skip_oversize peer=" + ac.peer() + " bytes=" + std::to_string(text->size()));
            continue;
        }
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
