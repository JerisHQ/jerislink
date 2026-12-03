// JerisLink Windows host (H5): right-click "Send to > JerisLink" (host -> viewer).
//
// Design doc section 1.2 + H5:
// - Explorer right-click > Send to > JerisLink runs:
//     JerisLinkHost.exe --send-to <file1> <file2> ...
//   via a per-user shortcut in %APPDATA%\Microsoft\Windows\SendTo\JerisLink.lnk
//   (managed by --install-send-to / --uninstall-send-to).
// - That short-lived process runs as the logged-in user (no elevation needed),
//   checks the arguments, connects to the running host's per-user named pipe
//   \\.\pipe\JerisLinkHost.SendTo.<userSID>.<sessionId> with
//   SECURITY_IDENTIFICATION, verifies the pipe server is the same user in the
//   same session OR NT AUTHORITY\SYSTEM (H7 service), sends the JLS1 path list,
//   and waits for a JHR1 reply.
// - The running host's HostSendToServer verifies the connecting pipe client
//   has the active user's SID & session ID, opens each file inside
//   UserContext::run() with FILE_FLAG_OPEN_REPARSE_POINT (refusing symlinks,
//   junctions, and folders; validating NFC leaf names and total <= 20 GiB),
//   submits the PushJob to PushBroker, and returns the reply.
#pragma once

#include "host_file_storage.hpp"
#include "host_file_transfer.hpp"
#include "user_context.hpp"
#include "../windows-client/send_to.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <aclapi.h>
#include <objbase.h>
#include <sddl.h>
#include <shlobj.h>
#include <shobjidl.h>
#endif

namespace jlh::sendto {

inline constexpr char kHostReplyMagic[4] = {'J', 'H', 'R', '1'};
inline constexpr wchar_t kShortcutFileName[] = L"JerisLink.lnk";
inline constexpr size_t kMaxPushFiles = 1000;

enum class HostReply : uint8_t {
    Started = 0,
    NotRunning = 1,
    NotConnected = 2,
    Busy = 3,
    OldViewer = 4,
    TooBig = 5,
    BadName = 6,
    NoSpace = 7,
    FoldersUnsupported = 8,
    LinkRefused = 9,
    NothingSelected = 10,
    TooMany = 11,
    NotTrusted = 12,
    BadRequest = 13,
    Failed = 14,
};
inline constexpr uint8_t kHostReplyMax = 14;

inline std::wstring hostPipeName(const std::wstring& userSid, uint32_t sessionId) {
    return L"\\\\.\\pipe\\JerisLinkHost.SendTo." + userSid + L"." + std::to_wstring(sessionId);
}

inline std::vector<uint8_t> encodeHostReply(HostReply r) {
    return {uint8_t(kHostReplyMagic[0]), uint8_t(kHostReplyMagic[1]), uint8_t(kHostReplyMagic[2]),
            uint8_t(kHostReplyMagic[3]), uint8_t(r)};
}

inline bool decodeHostReply(const uint8_t* p, size_t n, HostReply& out) {
    if (!p || n != 5) return false;
    for (int i = 0; i < 4; ++i) {
        if (p[i] != uint8_t(kHostReplyMagic[i])) return false;
    }
    if (p[4] > kHostReplyMax) return false;
    out = static_cast<HostReply>(p[4]);
    return true;
}

inline int hostExitCode(HostReply r) { return r == HostReply::Started ? 0 : 20 + int(r); }

inline const char* hostReplyName(HostReply r) {
    switch (r) {
    case HostReply::Started: return "started";
    case HostReply::NotRunning: return "not_running";
    case HostReply::NotConnected: return "not_connected";
    case HostReply::Busy: return "busy";
    case HostReply::OldViewer: return "old_viewer";
    case HostReply::TooBig: return "too_big";
    case HostReply::BadName: return "bad_name";
    case HostReply::NoSpace: return "no_space";
    case HostReply::FoldersUnsupported: return "folders_unsupported";
    case HostReply::LinkRefused: return "link_refused";
    case HostReply::NothingSelected: return "nothing_selected";
    case HostReply::TooMany: return "too_many";
    case HostReply::NotTrusted: return "not_trusted";
    case HostReply::BadRequest: return "bad_request";
    default: return "failed";
    }
}

inline std::string hostReplyMessage(HostReply r) {
    switch (r) {
    case HostReply::Started: return "";
    case HostReply::NotRunning: return "JerisLink Host is not running. Start JerisLink Host, then try again.";
    case HostReply::NotConnected: return "No viewer is connected to JerisLink Host. Connect first, then try again.";
    case HostReply::Busy: return "A file transfer is already running. Wait for it to finish, then try again.";
    case HostReply::OldViewer: return "Update JerisLink on the viewer PC to receive files from this host.";
    case HostReply::TooBig: return "That's too much to send at once (at most 1,000 files and 20 GB).";
    case HostReply::BadName: return "A selected file name can't be sent (invalid or duplicate name).";
    case HostReply::NoSpace: return "The viewer couldn't save the files. Check free space in Downloads.";
    case HostReply::FoldersUnsupported: return "Folders aren't supported yet. Select files only, then try again.";
    case HostReply::LinkRefused: return "Symbolic links and junctions can't be sent. Select the original file instead.";
    case HostReply::NothingSelected: return "Select one or more files first, then right-click > Send to > JerisLink.";
    case HostReply::TooMany: return "Too many items. Send at most 1,000 files at a time.";
    case HostReply::NotTrusted: return "Couldn't reach JerisLink Host safely. Restart JerisLink Host and try again.";
    case HostReply::BadRequest: return "Couldn't read the selected items. Select files, then try again.";
    default: return "Sending files to the viewer failed. Try again.";
    }
}

inline HostReply checkHostItems(const std::vector<std::wstring>& items) {
    if (items.empty()) return HostReply::NothingSelected;
    if (items.size() > kMaxPushFiles) return HostReply::TooMany;
    for (const auto& p : items) {
        if (!jl::sendto::isAcceptablePath(p)) return HostReply::BadRequest;
    }
    return HostReply::Started;
}

inline HostReply checkHostArgs(const jl::sendto::Args& a) {
    return a.tooMany ? HostReply::TooMany : checkHostItems(a.items);
}

#ifdef _WIN32

struct ServerTrustPolicy {
    // Expected NT native image path of the pipe server process (empty =>
    // current process's own image path, i.e. the same JerisLinkHost.exe).
    std::wstring expectedNativeImage;
    // Require server to run as SYSTEM or an elevated process (or own the pipe
    // as SYSTEM / Administrators when token query is denied from Medium IL).
    bool requireElevatedOrSystem = true;
};

namespace detail {

struct HandleCloser {
    void operator()(HANDLE h) const {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};
using Handle = std::unique_ptr<void, HandleCloser>;

inline std::wstring processNativeImagePath(HANDLE process) {
    HANDLE target = process ? process : GetCurrentProcess();
    DWORD cap = 512;
    for (int tries = 0; tries < 6; ++tries) {
        std::wstring buf(cap, L'\0');
        DWORD len = cap;
        if (QueryFullProcessImageNameW(target, PROCESS_NAME_NATIVE, buf.data(), &len) && len > 0) {
            buf.resize(len);
            return buf;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || cap >= 32768) return {};
        cap = std::min<DWORD>(cap * 2, 32768);
    }
    return {};
}

inline bool isTokenElevatedOrHigh(HANDLE token) {
    if (!token || token == INVALID_HANDLE_VALUE) return false;
    TOKEN_ELEVATION te{};
    DWORD len = sizeof(te);
    if (GetTokenInformation(token, TokenElevation, &te, len, &len) && te.TokenIsElevated != 0) return true;
    DWORD needed = 0;
    GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &needed);
    if (needed == 0) return false;
    std::vector<uint8_t> buf(needed);
    if (!GetTokenInformation(token, TokenIntegrityLevel, buf.data(), needed, &needed)) return false;
    PSID ilSid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data())->Label.Sid;
    if (!ilSid || !IsValidSid(ilSid)) return false;
    const UCHAR count = *GetSidSubAuthorityCount(ilSid);
    if (count == 0) return false;
    const DWORD rid = *GetSidSubAuthority(ilSid, count - 1);
    return rid >= SECURITY_MANDATORY_HIGH_RID;
}

inline std::vector<uint8_t> tokenUserBytes(HANDLE process) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process ? process : GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    Handle hold(token);
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) return {};
    std::vector<uint8_t> buf(size);
    if (!GetTokenInformation(token, TokenUser, buf.data(), size, &size)) return {};
    return buf;
}

inline PSID sidFromBuf(std::vector<uint8_t>& buf) {
    return buf.empty() ? nullptr : reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
}

inline bool sidToString(PSID sid, std::wstring& out) {
    out.clear();
    if (!sid || !IsValidSid(sid)) return false;
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text) || !text) return false;
    out = text;
    LocalFree(text);
    return !out.empty();
}

enum class PipeIo { Done, MoreData, Stopped, Timeout, Error };

inline PipeIo finishPipeIo(HANDLE h, OVERLAPPED& ov, BOOL issued, HANDLE stop, DWORD ms, DWORD& bytes) {
    bytes = 0;
    if (!issued) {
        const DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING && e != ERROR_MORE_DATA) return PipeIo::Error;
    }
    HANDLE waits[2] = {ov.hEvent, stop};
    const DWORD w = WaitForMultipleObjects(stop ? 2 : 1, waits, FALSE, ms);
    if (w != WAIT_OBJECT_0) {
        CancelIoEx(h, &ov);
        GetOverlappedResult(h, &ov, &bytes, TRUE);
        bytes = 0;
        return w == WAIT_OBJECT_0 + 1 ? PipeIo::Stopped : PipeIo::Timeout;
    }
    if (GetOverlappedResult(h, &ov, &bytes, FALSE)) return PipeIo::Done;
    return GetLastError() == ERROR_MORE_DATA ? PipeIo::MoreData : PipeIo::Error;
}

inline DWORD remainingMs(ULONGLONG deadline) {
    const ULONGLONG now = GetTickCount64();
    return now >= deadline ? 0 : DWORD(std::min<ULONGLONG>(deadline - now, 60000));
}

// Pipe server trust check (client side): verifies that the pipe server process
// is genuinely the expected JerisLinkHost executable image AND runs either as
// NT AUTHORITY\SYSTEM (H7 service) or as this user in this logon session with
// elevated/High privilege (H5 elevated host).
inline bool hostServerIsTrusted(HANDLE pipe, const ServerTrustPolicy& policy = {}) {
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid) || pid == 0) return false;
    Handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) return false;

    const std::wstring wantImg =
        policy.expectedNativeImage.empty() ? processNativeImagePath(nullptr) : policy.expectedNativeImage;
    const std::wstring serverImg = processNativeImagePath(proc.get());
    if (wantImg.empty() || serverImg.empty()) return false;
    if (CompareStringOrdinal(serverImg.c_str(), -1, wantImg.c_str(), -1, TRUE) != CSTR_EQUAL) return false;

    DWORD mySession = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &mySession)) return false;

    HANDLE tok = nullptr;
    if (OpenProcessToken(proc.get(), TOKEN_QUERY, &tok) && tok) {
        Handle holdTok(tok);
        DWORD size = 0;
        GetTokenInformation(tok, TokenUser, nullptr, 0, &size);
        if (size == 0) return false;
        std::vector<uint8_t> theirs(size);
        if (!GetTokenInformation(tok, TokenUser, theirs.data(), size, &size)) return false;
        const PSID serverSid = sidFromBuf(theirs);
        if (!serverSid || !IsValidSid(serverSid)) return false;
        if (IsWellKnownSid(serverSid, WinLocalSystemSid)) return true;

        DWORD serverSession = 0;
        if (!ProcessIdToSessionId(pid, &serverSession) || serverSession != mySession) return false;
        auto mine = tokenUserBytes(nullptr);
        const PSID mySid = sidFromBuf(mine);
        if (!mySid || !EqualSid(serverSid, mySid)) return false;
        if (policy.requireElevatedOrSystem && !isTokenElevatedOrHigh(tok)) return false;
        return true;
    }

    // Medium IL client opening an H7 SYSTEM service or High IL host token may
    // receive ERROR_ACCESS_DENIED on OpenProcessToken; verify the pipe object's
    // owner SID (SYSTEM or Administrators) alongside the verified image path.
    if (GetLastError() != ERROR_ACCESS_DENIED) return false;
    PSID ownerSid = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &ownerSid, nullptr, nullptr, nullptr,
                        &sd) != ERROR_SUCCESS) {
        return false;
    }
    struct SdFree {
        PSECURITY_DESCRIPTOR p;
        ~SdFree() {
            if (p) LocalFree(p);
        }
    } sdFree{sd};
    if (!ownerSid || !IsValidSid(ownerSid)) return false;
    if (IsWellKnownSid(ownerSid, WinLocalSystemSid)) return true;
    if (IsWellKnownSid(ownerSid, WinBuiltinAdministratorsSid)) {
        DWORD serverSession = 0;
        return ProcessIdToSessionId(pid, &serverSession) && serverSession == mySession;
    }
    return false;
}

// Pipe client trust check (server side): client must match expected userSid
// and expected sessionId.
inline bool hostClientIsTrusted(HANDLE pipe, const std::wstring& expectedSid, uint32_t expectedSession) {
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid) || pid == 0) return false;
    DWORD clientSession = 0;
    if (!ProcessIdToSessionId(pid, &clientSession) || uint32_t(clientSession) != expectedSession) return false;
    Handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) return false;
    auto theirs = tokenUserBytes(proc.get());
    std::wstring sidStr;
    if (!sidToString(sidFromBuf(theirs), sidStr)) return false;
    return sidStr == expectedSid;
}

// RAII guard for ImpersonateNamedPipeClient: from the instant impersonation
// succeeds, every exit path restores any prior thread token or calls
// RevertToSelf(), terminating the process if restoration ever fails.
class ScopedPipeClientImpersonation {
public:
    ScopedPipeClientImpersonation() = default;
    ~ScopedPipeClientImpersonation() { revert(); }
    ScopedPipeClientImpersonation(const ScopedPipeClientImpersonation&) = delete;
    ScopedPipeClientImpersonation& operator=(const ScopedPipeClientImpersonation&) = delete;

    bool enter(HANDLE pipe, const std::wstring& expectedSid, uint32_t expectedSession) {
        if (pipe == INVALID_HANDLE_VALUE || pipe == nullptr) return false;
        HANDLE prev = nullptr;
        if (OpenThreadToken(GetCurrentThread(), TOKEN_IMPERSONATE | TOKEN_QUERY, TRUE, &prev) && prev) {
            savedToken_.reset(prev);
        }
        if (!ImpersonateNamedPipeClient(pipe)) {
            savedToken_.reset();
            return false;
        }
        active_ = true;

        HANDLE impTok = nullptr;
        if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &impTok) || !impTok) {
            revert();
            return false;
        }
        Handle holdImp(impTok);
        SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
        DWORD len = sizeof(level);
        if (!GetTokenInformation(impTok, TokenImpersonationLevel, &level, len, &len) ||
            level < SecurityImpersonation) {
            revert();
            return false;
        }
        if (win::isDisallowedTokenAccount(impTok)) {
            revert();
            return false;
        }
        std::wstring sid;
        uint32_t session = 0;
        if (!win::tokenSidAndSession(impTok, sid, session) || sid != expectedSid || session != expectedSession) {
            revert();
            return false;
        }
        return true;
    }

    void revert() {
        if (!active_) return;
        active_ = false;
        BOOL ok = FALSE;
        if (savedToken_) {
            ok = SetThreadToken(nullptr, savedToken_.get());
            savedToken_.reset();
        } else {
            ok = RevertToSelf();
        }
        if (!ok) TerminateProcess(GetCurrentProcess(), 0xDEAD0002u);
    }

private:
    bool active_ = false;
    Handle savedToken_;
};

inline HostReply mapPushReply(filexfer::PushReply r) {
    switch (r) {
    case filexfer::PushReply::Ok: return HostReply::Started;
    case filexfer::PushReply::NotConnected: return HostReply::NotConnected;
    case filexfer::PushReply::Busy: return HostReply::Busy;
    case filexfer::PushReply::OldViewer: return HostReply::OldViewer;
    case filexfer::PushReply::TooBig: return HostReply::TooBig;
    case filexfer::PushReply::BadName: return HostReply::BadName;
    case filexfer::PushReply::NoSpace: return HostReply::NoSpace;
    default: return HostReply::Failed;
    }
}

}  // namespace detail

// Opens and validates files selected via right-click Send to inside
// UserContext::run(). When `pipeForImpersonation` is provided, impersonates
// the connecting pipe client before opening so file access is strictly bounded
// by the requester's non-elevated privileges (never the elevated host's).
// Walks from volume/share root step-by-step refusing ancestor or leaf reparse
// points, folders, bad/duplicate names, and batches > 1,000 files or 20 GiB.
inline HostReply preparePushJob(UserContext& ctx, const std::vector<std::wstring>& paths,
                                std::shared_ptr<filexfer::PushJob>& outJob,
                                HANDLE pipeForImpersonation = INVALID_HANDLE_VALUE,
                                const std::wstring& expectedSid = {}, uint32_t expectedSession = 0) {
    outJob.reset();
    const HostReply pre = checkHostItems(paths);
    if (pre != HostReply::Started) return pre;

    std::vector<filexfer::PushFile> files;
    files.reserve(paths.size());
    HostReply errReply = HostReply::Started;

    const UserContextStatus st = ctx.run([&] {
        if (!UserContext::currentThreadInUserContext()) {
            errReply = HostReply::NotTrusted;
            return;
        }
        detail::ScopedPipeClientImpersonation imp;
        if (pipeForImpersonation != INVALID_HANDLE_VALUE) {
            if (!imp.enter(pipeForImpersonation, expectedSid, expectedSession)) {
                errReply = HostReply::NotTrusted;
                return;
            }
        }
        std::set<std::string> seenLeafKeys;
        uint64_t totalBytes = 0;

        for (const auto& rawPath : paths) {
            std::wstring clean = rawPath;
            while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) clean.pop_back();
            const size_t sep = clean.find_last_of(L"\\/");
            const std::wstring leafWide = (sep == std::wstring::npos) ? clean : clean.substr(sep + 1);
            const std::string leafUtf8 = fileio::wideToUtf8(leafWide);
            if (leafUtf8.empty()) {
                errReply = HostReply::BadName;
                return;
            }
            const std::vector<uint8_t> rawName(leafUtf8.begin(), leafUtf8.end());
            const jl::file::path::Verdict v = jl::file::path::validate(rawName, /*mapWindowsNames=*/false);
            if (!v.ok() || v.utf8.find('/') != std::string::npos) {
                errReply = HostReply::BadName;
                return;
            }
            if (!seenLeafKeys.insert(fileio::foldCaseKey(v.utf8)).second) {
                errReply = HostReply::BadName;
                return;
            }

            bool ancestorReparse = false;
            HANDLE h = fileio::nt::openPathNoReparse(
                clean, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                fileio::nt::kFileSequentialOnly, /*allowUnc=*/true, &ancestorReparse);
            if (h == INVALID_HANDLE_VALUE) {
                errReply = ancestorReparse ? HostReply::LinkRefused : HostReply::Failed;
                return;
            }
            FILE_BASIC_INFO bi{};
            FILE_STANDARD_INFO si{};
            if (!GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi)) ||
                !GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof(si))) {
                CloseHandle(h);
                errReply = HostReply::Failed;
                return;
            }
            if ((bi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                CloseHandle(h);
                errReply = HostReply::LinkRefused;
                return;
            }
            if (si.Directory || (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                CloseHandle(h);
                errReply = HostReply::FoldersUnsupported;
                return;
            }
            const uint64_t sz = uint64_t(si.EndOfFile.QuadPart);
            if (sz > jl::file::kMaxTotalBytes || sz > jl::file::kMaxTotalBytes - totalBytes) {
                CloseHandle(h);
                errReply = HostReply::TooBig;
                return;
            }
            totalBytes += sz;
            int64_t mtime = 0;
            if (bi.LastWriteTime.QuadPart > 116444736000000000LL)
                mtime = (bi.LastWriteTime.QuadPart - 116444736000000000LL) / 10000000LL;

            filexfer::PushFile pf;
            pf.name.assign(v.utf8.begin(), v.utf8.end());
            pf.handle = h;
            pf.size = sz;
            pf.mtime = mtime;
            files.push_back(std::move(pf));
        }
    });

    if (st != UserContextStatus::Ok || errReply != HostReply::Started) {
        for (auto& f : files) {
            if (f.handle != INVALID_HANDLE_VALUE) CloseHandle(f.handle);
        }
        return st != UserContextStatus::Ok ? HostReply::NotTrusted : errReply;
    }
    outJob = std::make_shared<filexfer::PushJob>(std::move(files));
    return HostReply::Started;
}

// Host-side named pipe server receiving right-click Send to batches.
class HostSendToServer {
public:
    using Handler = std::function<HostReply(std::vector<std::wstring>)>;
    using PipeHandler = std::function<HostReply(HANDLE, std::vector<std::wstring>)>;

    HostSendToServer() = default;
    ~HostSendToServer() { stop(); }
    HostSendToServer(const HostSendToServer&) = delete;
    HostSendToServer& operator=(const HostSendToServer&) = delete;

    bool start(const std::wstring& pipeName, const std::wstring& userSid, uint32_t sessionId, Handler handler) {
        return startWithPipe(pipeName, userSid, sessionId,
                             [h = std::move(handler)](HANDLE, std::vector<std::wstring> items) -> HostReply {
                                 return h ? h(std::move(items)) : HostReply::Failed;
                             });
    }

    bool startWithPipe(const std::wstring& pipeName, const std::wstring& userSid, uint32_t sessionId,
                       PipeHandler handler) {
        stop();
        error_ = 0;
        if (pipeName.empty() || userSid.empty()) {
            error_ = ERROR_INVALID_PARAMETER;
            return false;
        }
        // Protected DACL: full access for the logged-in user and SYSTEM only.
        const std::wstring sddl = L"D:P(A;;GA;;;" + userSid + L")(A;;GA;;;SY)";
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
            error_ = GetLastError();
            return false;
        }
        SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
        pipe_ = CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                                 PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
                                 64, DWORD(kReadChunk), 0, &sa);
        error_ = pipe_ == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        LocalFree(sd);
        if (pipe_ == INVALID_HANDLE_VALUE) return false;
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop_) {
            error_ = GetLastError();
            CloseHandle(pipe_);
            pipe_ = INVALID_HANDLE_VALUE;
            return false;
        }
        expectedSid_ = userSid;
        expectedSession_ = sessionId;
        handler_ = std::move(handler);
        thread_ = std::thread([this] { run(); });
        return true;
    }

    // Convenience: bind to UserContext + PushBroker directly, impersonating
    // the connecting pipe client while opening requested files.
    bool startForBroker(UserContext& ctx, filexfer::PushBroker& broker, const std::wstring& pipeNameOverride = {},
                        int submitWaitMs = 10'000) {
        UserPaths paths;
        if (ctx.resolvePaths(paths) != UserContextStatus::Ok) {
            error_ = ERROR_ACCESS_DENIED;
            return false;
        }
        const std::wstring name =
            pipeNameOverride.empty() ? hostPipeName(paths.userSid, paths.sessionId) : pipeNameOverride;
        const std::wstring sid = paths.userSid;
        const uint32_t session = paths.sessionId;
        return startWithPipe(
            name, sid, session,
            [&ctx, &broker, submitWaitMs, sid, session](HANDLE pipe, std::vector<std::wstring> items) -> HostReply {
                std::shared_ptr<filexfer::PushJob> job;
                const HostReply prep = preparePushJob(ctx, items, job, pipe, sid, session);
                if (prep != HostReply::Started || !job) return prep;
                return detail::mapPushReply(broker.submit(job, submitWaitMs));
            });
    }

    void stop() {
        if (thread_.joinable()) {
            SetEvent(stop_);
            thread_.join();
        }
        if (pipe_ != INVALID_HANDLE_VALUE) CloseHandle(pipe_);
        if (stop_) CloseHandle(stop_);
        pipe_ = INVALID_HANDLE_VALUE;
        stop_ = nullptr;
        handler_ = nullptr;
    }

    DWORD error() const { return error_; }

private:
    static constexpr DWORD kIoMs = 3000;
    static constexpr size_t kReadChunk = 64 * 1024;

    void run() {
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ov.hEvent) return;
        while (WaitForSingleObject(stop_, 0) != WAIT_OBJECT_0) {
            ResetEvent(ov.hEvent);
            const BOOL issued = ConnectNamedPipe(pipe_, &ov);
            bool connected = false;
            if (!issued && GetLastError() == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else {
                DWORD bytes = 0;
                const auto r = detail::finishPipeIo(pipe_, ov, issued, stop_, INFINITE, bytes);
                if (r == detail::PipeIo::Stopped) break;
                connected = (r == detail::PipeIo::Done);
            }
            if (connected) serveOne(ov);
            DisconnectNamedPipe(pipe_);
            if (!connected && WaitForSingleObject(stop_, 100) == WAIT_OBJECT_0) break;
        }
        CloseHandle(ov.hEvent);
    }

    void serveOne(OVERLAPPED& ov) {
        if (!detail::hostClientIsTrusted(pipe_, expectedSid_, expectedSession_)) {
            const auto out = encodeHostReply(HostReply::NotTrusted);
            ResetEvent(ov.hEvent);
            DWORD wrote = 0;
            BOOL issued = WriteFile(pipe_, out.data(), DWORD(out.size()), nullptr, &ov);
            detail::finishPipeIo(pipe_, ov, issued, stop_, kIoMs, wrote);
            return;
        }
        std::vector<uint8_t> req;
        std::vector<uint8_t> chunk(kReadChunk);
        bool tooBig = false;
        for (;;) {
            ResetEvent(ov.hEvent);
            DWORD got = 0;
            const BOOL issued = ReadFile(pipe_, chunk.data(), DWORD(chunk.size()), nullptr, &ov);
            const auto r = detail::finishPipeIo(pipe_, ov, issued, stop_, kIoMs, got);
            if (r != detail::PipeIo::Done && r != detail::PipeIo::MoreData) return;
            if (req.size() + got > jl::sendto::kMaxRequestBytes) {
                tooBig = true;
                break;
            }
            req.insert(req.end(), chunk.begin(), chunk.begin() + got);
            if (r == detail::PipeIo::Done) break;
        }
        std::vector<std::wstring> items;
        HostReply reply = HostReply::BadRequest;
        if (tooBig) {
            reply = HostReply::TooMany;
        } else if (jl::sendto::decodeRequest(req.data(), req.size(), items)) {
            // Verify the client granted SecurityImpersonation matching the
            // expected SID/session before invoking the handler.
            detail::ScopedPipeClientImpersonation checkImp;
            if (!checkImp.enter(pipe_, expectedSid_, expectedSession_)) {
                reply = HostReply::NotTrusted;
            } else {
                checkImp.revert();
                reply = handler_ ? handler_(pipe_, std::move(items)) : HostReply::Failed;
            }
        }
        const auto out = encodeHostReply(reply);
        ResetEvent(ov.hEvent);
        DWORD wrote = 0;
        BOOL issued = WriteFile(pipe_, out.data(), DWORD(out.size()), nullptr, &ov);
        if (detail::finishPipeIo(pipe_, ov, issued, stop_, kIoMs, wrote) != detail::PipeIo::Done) return;
        ResetEvent(ov.hEvent);
        issued = ReadFile(pipe_, chunk.data(), DWORD(chunk.size()), nullptr, &ov);
        detail::finishPipeIo(pipe_, ov, issued, stop_, kIoMs, wrote);
    }

    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    HANDLE stop_ = nullptr;
    DWORD error_ = 0;
    std::wstring expectedSid_;
    uint32_t expectedSession_ = 0;
    PipeHandler handler_;
    std::thread thread_;
};

// Client side: sends selected paths to the running JerisLinkHost pipe.
inline HostReply sendHostItems(const std::wstring& pipeName, const std::vector<std::wstring>& items,
                               DWORD timeoutMs = 15000, const ServerTrustPolicy& trustPolicy = {},
                               DWORD sqosFlags = SECURITY_SQOS_PRESENT | SECURITY_IMPERSONATION |
                                                 SECURITY_EFFECTIVE_ONLY) {
    const HostReply checked = checkHostItems(items);
    if (checked != HostReply::Started) return checked;
    const auto req = jl::sendto::encodeRequest(items);
    if (req.size() > jl::sendto::kMaxRequestBytes) return HostReply::TooMany;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;

    detail::Handle pipe;
    for (;;) {
        HANDLE h = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED | sqosFlags, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            pipe.reset(h);
            break;
        }
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return HostReply::NotRunning;
        if (e == ERROR_ACCESS_DENIED) return HostReply::NotTrusted;
        if (e != ERROR_PIPE_BUSY) return HostReply::Failed;
        const DWORD left = detail::remainingMs(deadline);
        if (left == 0) return HostReply::Failed;
        if (!WaitNamedPipeW(pipeName.c_str(), std::min<DWORD>(left, 2000)) && GetLastError() == ERROR_FILE_NOT_FOUND)
            return HostReply::NotRunning;
    }
    if (!detail::hostServerIsTrusted(pipe.get(), trustPolicy)) return HostReply::NotTrusted;
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(pipe.get(), &mode, nullptr, nullptr)) return HostReply::Failed;

    detail::Handle ev(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!ev) return HostReply::Failed;
    OVERLAPPED ov{};
    ov.hEvent = ev.get();
    DWORD bytes = 0;
    BOOL issued = WriteFile(pipe.get(), req.data(), DWORD(req.size()), nullptr, &ov);
    if (detail::finishPipeIo(pipe.get(), ov, issued, nullptr, detail::remainingMs(deadline), bytes) !=
            detail::PipeIo::Done ||
        bytes != req.size()) {
        return HostReply::Failed;
    }
    uint8_t buf[16]{};
    ResetEvent(ov.hEvent);
    issued = ReadFile(pipe.get(), buf, sizeof(buf), nullptr, &ov);
    if (detail::finishPipeIo(pipe.get(), ov, issued, nullptr, detail::remainingMs(deadline), bytes) !=
        detail::PipeIo::Done) {
        return HostReply::Failed;
    }
    HostReply reply = HostReply::Failed;
    if (!decodeHostReply(buf, bytes, reply)) return HostReply::Failed;
    return reply;
}

inline std::wstring currentHostPipeName() {
    auto mine = detail::tokenUserBytes(nullptr);
    std::wstring sid;
    DWORD session = 0;
    if (!detail::sidToString(detail::sidFromBuf(mine), sid) || !ProcessIdToSessionId(GetCurrentProcessId(), &session))
        return {};
    return hostPipeName(sid, uint32_t(session));
}

inline int runHostSendTo(const jl::sendto::Args& args) {
    HostReply r = checkHostArgs(args);
    if (r == HostReply::Started) {
        const std::wstring name = currentHostPipeName();
        r = name.empty() ? HostReply::Failed : sendHostItems(name, args.items);
    }
    wchar_t quiet[8]{};
    const bool silent = GetEnvironmentVariableW(L"JERISLINK_SENDTO_QUIET", quiet, 8) == 1 && quiet[0] == L'1';
    if (r != HostReply::Started && !silent) {
        const UINT icon = (r == HostReply::NotTrusted || r == HostReply::Failed) ? MB_ICONWARNING : MB_ICONINFORMATION;
        const std::wstring msg = fileio::utf8ToWide(hostReplyMessage(r));
        MessageBoxW(nullptr, msg.c_str(), L"JerisLink Host", MB_OK | icon | MB_SETFOREGROUND);
    }
    return hostExitCode(r);
}

// Installs Explorer right-click "Send to > JerisLink" shortcut inside
// UserContext (refusing reparse-point SendTo folders).
inline bool installSendToShortcut(UserContext& ctx, const std::wstring& hostExePath,
                                  const std::wstring& sendToDirOverride = {}) {
    if (hostExePath.empty()) return false;
    std::wstring sendToDir = sendToDirOverride;
    if (sendToDir.empty()) {
        UserPaths paths;
        if (ctx.resolvePaths(paths) != UserContextStatus::Ok) return false;
        sendToDir = paths.sendToFolder;
    }
    bool ok = false;
    const UserContextStatus st = ctx.run([&] {
        if (!UserContext::currentThreadInUserContext()) return;
        HANDLE hDir = fileio::nt::openManagedRootDir(sendToDir, /*create=*/true);
        if (hDir == INVALID_HANDLE_VALUE) return;
        CloseHandle(hDir);

        const std::wstring lnkPath = sendToDir + L"\\" + kShortcutFileName;
        // Refuse if an existing shortcut is a reparse point.
        const DWORD existingAttr = GetFileAttributesW(fileio::longPath(lnkPath).c_str());
        if (existingAttr != INVALID_FILE_ATTRIBUTES && (existingAttr & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return;

        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        IShellLinkW* link = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                       reinterpret_cast<void**>(&link))) &&
            link) {
            link->SetPath(hostExePath.c_str());
            link->SetArguments(jl::sendto::kFlag);
            link->SetDescription(L"Send files to connected JerisLink viewer");
            IPersistFile* pf = nullptr;
            if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&pf))) && pf) {
                ok = SUCCEEDED(pf->Save(lnkPath.c_str(), TRUE));
                pf->Release();
            }
            link->Release();
        }
        if (SUCCEEDED(comHr)) CoUninitialize();
    });
    return st == UserContextStatus::Ok && ok;
}

inline bool uninstallSendToShortcut(UserContext& ctx, const std::wstring& sendToDirOverride = {}) {
    std::wstring sendToDir = sendToDirOverride;
    if (sendToDir.empty()) {
        UserPaths paths;
        if (ctx.resolvePaths(paths) != UserContextStatus::Ok) return false;
        sendToDir = paths.sendToFolder;
    }
    bool ok = false;
    const UserContextStatus st = ctx.run([&] {
        if (!UserContext::currentThreadInUserContext()) return;
        HANDLE hDir = fileio::nt::openManagedRootDir(sendToDir, /*create=*/false);
        if (hDir == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            ok = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND);
            return;
        }
        HANDLE hLnk = fileio::nt::openEntryAt(
            hDir, kShortcutFileName, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
        CloseHandle(hDir);
        if (hLnk == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            ok = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND);
            return;
        }
        FILE_BASIC_INFO bi{};
        if (GetFileInformationByHandleEx(hLnk, FileBasicInfo, &bi, sizeof(bi)) &&
            (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            ok = fileio::nt::deleteByHandle(hLnk);
        }
        CloseHandle(hLnk);
    });
    return st == UserContextStatus::Ok && ok;
}

#endif

}  // namespace jlh::sendto
