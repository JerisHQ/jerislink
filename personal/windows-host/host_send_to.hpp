// JerisLink Windows host (H5): right-click "Send to > JerisLink" (host -> viewer).
//
// Design doc section 1.2 + H5:
// - Explorer right-click > Send to > JerisLink runs:
//     JerisLinkHost.exe --send-to <file1> <file2> ...
//   via a per-user shortcut in %APPDATA%\Microsoft\Windows\SendTo\JerisLink.lnk
//   (managed by --install-send-to / --uninstall-send-to).
// - That short-lived client runs as the logged-in user (no elevation needed),
//   connects to \\.\pipe\JerisLinkHost.SendTo.<userSID>.<sessionId> with
//   minimal client rights (kPipeClientAccess, never GENERIC_WRITE/WRITE_DAC/
//   FILE_CREATE_PIPE_INSTANCE) and SECURITY_IDENTIFICATION (never granting
//   impersonation to the pipe server), verifies the server's protected
//   executable identity (NTFS FILE_ID_INFO + no-reparse open + protected DACL)
//   and exact principal (TokenUser or WTS pUserSid + pipe owner), opens each
//   selected file under the client's OWN non-elevated privileges, sends the
//   JLH2 handle list, and waits for a JHR1 reply.
// - The running host's HostSendToServer verifies the connecting pipe client
//   has the active user's SID & session ID, duplicates only FILE_READ_DATA |
//   FILE_READ_ATTRIBUTES | SYNCHRONIZE from the client's already-opened disk
//   file handles (never amplifying privileges), validates FILE_TYPE_DISK,
//   non-reparse, non-directory, NFC leaf names, and total <= 20 GiB, submits
//   the PushJob to PushBroker, and returns the JHR1 reply.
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
#include <wtsapi32.h>
#endif

namespace jlh::sendto {

inline constexpr char kHostReplyMagic[4] = {'J', 'H', 'R', '1'};
inline constexpr char kHandleReqMagic[4] = {'J', 'L', 'H', '2'};
inline constexpr wchar_t kShortcutFileName[] = L"JerisLink.lnk";
inline constexpr size_t kMaxPushFiles = 1000;

#ifdef _WIN32
// Minimal client rights on the Send-to named pipe:
// read/write message bytes + query/set message read mode + read security
// owner (READ_CONTROL) + synchronize. Explicitly excludes GENERIC_ALL,
// GENERIC_WRITE, FILE_CREATE_PIPE_INSTANCE, WRITE_DAC, WRITE_OWNER, DELETE.
inline constexpr DWORD kPipeClientAccess =
    FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE;
static_assert(kPipeClientAccess == 0x00120183u, "SDDL ACE mask must match kPipeClientAccess");
#endif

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

struct ClientHandleItem {
    uint64_t handle = 0;
    std::string leafUtf8;
};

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

inline std::vector<uint8_t> encodeHandleRequest(const std::vector<ClientHandleItem>& items) {
    std::vector<uint8_t> out;
    if (items.empty() || items.size() > kMaxPushFiles) return out;
    auto put32 = [&](uint32_t v) {
        out.push_back(uint8_t(v & 0xFFu));
        out.push_back(uint8_t((v >> 8) & 0xFFu));
        out.push_back(uint8_t((v >> 16) & 0xFFu));
        out.push_back(uint8_t((v >> 24) & 0xFFu));
    };
    auto put64 = [&](uint64_t v) {
        put32(uint32_t(v & 0xFFFFFFFFull));
        put32(uint32_t((v >> 32) & 0xFFFFFFFFull));
    };
    out.insert(out.end(), kHandleReqMagic, kHandleReqMagic + 4);
    put32(uint32_t(items.size()));
    for (const auto& it : items) {
        if (it.handle == 0 || it.leafUtf8.empty() || it.leafUtf8.size() > 4096) return {};
        put64(it.handle);
        put32(uint32_t(it.leafUtf8.size()));
        out.insert(out.end(), it.leafUtf8.begin(), it.leafUtf8.end());
        if (out.size() > jl::sendto::kMaxRequestBytes) return {};
    }
    return out;
}

inline bool decodeHandleRequest(const uint8_t* p, size_t n, std::vector<ClientHandleItem>& out) {
    out.clear();
    if (!p || n < 8 || n > jl::sendto::kMaxRequestBytes) return false;
    for (int i = 0; i < 4; ++i) {
        if (p[i] != uint8_t(kHandleReqMagic[i])) return false;
    }
    auto get32 = [&](size_t off) -> uint32_t {
        return uint32_t(p[off]) | (uint32_t(p[off + 1]) << 8) | (uint32_t(p[off + 2]) << 16) |
               (uint32_t(p[off + 3]) << 24);
    };
    auto get64 = [&](size_t off) -> uint64_t {
        return uint64_t(get32(off)) | (uint64_t(get32(off + 4)) << 32);
    };
    const uint32_t count = get32(4);
    if (count == 0 || count > kMaxPushFiles) return false;
    size_t pos = 8;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (n - pos < 12) return false;
        const uint64_t h = get64(pos);
        const uint32_t len = get32(pos + 8);
        pos += 12;
        if (h == 0 || len == 0 || len > 4096 || len > n - pos) return false;
        std::string leaf(reinterpret_cast<const char*>(p + pos), len);
        pos += len;
        out.push_back({h, std::move(leaf)});
    }
    return pos == n;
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
    // Expected Win32 image path of the pipe server executable (empty => current
    // process's own executable). Always resolved to an NTFS FILE_ID_INFO via
    // no-reparse open rather than string comparison.
    std::wstring expectedImagePath;
    // Require server to run as SYSTEM or an elevated process of this exact user.
    bool requireElevatedOrSystem = true;
    // Require the server executable and its parent directory to be protected
    // (owned by SYSTEM/Administrators/TrustedInstaller and not writable by
    // non-admin principals).
    bool requireProtectedImage = true;
};

namespace detail {

struct HandleCloser {
    void operator()(HANDLE h) const {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};
using Handle = std::unique_ptr<void, HandleCloser>;

inline std::wstring processDosImagePath(HANDLE process) {
    HANDLE target = process ? process : GetCurrentProcess();
    DWORD cap = 512;
    for (int tries = 0; tries < 6; ++tries) {
        std::wstring buf(cap, L'\0');
        DWORD len = cap;
        if (QueryFullProcessImageNameW(target, 0, buf.data(), &len) && len > 0) {
            buf.resize(len);
            return buf;
        }
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || cap >= 32768) return {};
        cap = std::min<DWORD>(cap * 2, 32768);
    }
    return {};
}

inline bool isTrustedInstallerSid(PSID sid) {
    if (!sid || !IsValidSid(sid)) return false;
    static const std::wstring kTiSid = L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464";
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text) || !text) return false;
    const bool eq = (kTiSid == text);
    LocalFree(text);
    return eq;
}

inline bool isPrivilegedBinaryPrincipal(PSID sid) {
    if (!sid || !IsValidSid(sid)) return false;
    return IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinBuiltinAdministratorsSid) ||
           isTrustedInstallerSid(sid);
}

// Verifies that an already-open file or directory handle has a protected NTFS
// owner (SYSTEM / Administrators / TrustedInstaller) and a non-null DACL that
// grants write/delete/ACL-modify permissions ONLY to privileged principals
// (SYSTEM / Administrators / TrustedInstaller). Fail-closed on any error.
inline bool isObjectProtectedByDacl(HANDLE hObj) {
    if (hObj == INVALID_HANDLE_VALUE || hObj == nullptr) return false;
    PSID ownerSid = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(hObj, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &ownerSid,
                        nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS) {
        return false;
    }
    struct SdFree {
        PSECURITY_DESCRIPTOR p;
        ~SdFree() {
            if (p) LocalFree(p);
        }
    } sdFree{sd};
    if (!ownerSid || !IsValidSid(ownerSid) || !isPrivilegedBinaryPrincipal(ownerSid)) return false;
    if (!dacl) return false;  // NULL DACL grants Everyone full control.

    ACL_SIZE_INFORMATION aclInfo{};
    if (!GetAclInformation(dacl, &aclInfo, sizeof(aclInfo), AclSizeInformation)) return false;
    constexpr DWORD kUnsafeWriteMask = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES |
                                       DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
    for (DWORD i = 0; i < aclInfo.AceCount; ++i) {
        LPVOID rawAce = nullptr;
        if (!GetAce(dacl, i, &rawAce) || !rawAce) return false;
        const auto* hdr = static_cast<const ACE_HEADER*>(rawAce);
        if ((hdr->AceFlags & INHERIT_ONLY_ACE) != 0) continue;
        if (hdr->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(rawAce);
            if ((ace->Mask & kUnsafeWriteMask) != 0) {
                PSID aceSid = reinterpret_cast<PSID>(const_cast<DWORD*>(&ace->SidStart));
                if (!isPrivilegedBinaryPrincipal(aceSid)) return false;
            }
        }
    }
    return true;
}

// Verifies that `exePath` is a non-reparse executable whose file AND parent
// directory are both protected against modification by non-admin principals.
inline bool isExecutablePathProtected(const std::wstring& exePath, HANDLE hExe) {
    if (!isObjectProtectedByDacl(hExe)) return false;
    const size_t sep = exePath.find_last_of(L"\\/");
    if (sep == std::wstring::npos || sep < 2) return false;
    const std::wstring parentDir = (sep == 2 && exePath[1] == L':') ? exePath.substr(0, 3) : exePath.substr(0, sep);
    Handle hParent(fileio::nt::openPathNoReparse(parentDir, FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE,
                                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0,
                                                 /*allowUnc=*/false));
    if (!hParent || hParent.get() == INVALID_HANDLE_VALUE) return false;
    return isObjectProtectedByDacl(hParent.get());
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

// Queries the kernel-authoritative user SID of `pid` in `sessionId` via
// WTSEnumerateProcessesExW (level 1), usable from a Medium-IL client when
// OpenProcessToken on a High-IL same-user server returns ERROR_ACCESS_DENIED.
inline bool queryProcessUserSidViaWts(DWORD pid, DWORD sessionId, std::vector<uint8_t>& sidCopyOut) {
    sidCopyOut.clear();
    DWORD level = 1;
    PWTS_PROCESS_INFO_EXW list = nullptr;
    DWORD count = 0;
    if (!WTSEnumerateProcessesExW(WTS_CURRENT_SERVER_HANDLE, &level, sessionId, reinterpret_cast<LPWSTR*>(&list),
                                  &count) ||
        !list) {
        return false;
    }
    bool found = false;
    for (DWORD i = 0; i < count; ++i) {
        if (list[i].ProcessId == pid && list[i].pUserSid && IsValidSid(list[i].pUserSid)) {
            const DWORD len = GetLengthSid(list[i].pUserSid);
            sidCopyOut.resize(len);
            if (CopySid(len, sidCopyOut.data(), list[i].pUserSid)) {
                found = true;
            } else {
                sidCopyOut.clear();
            }
            break;
        }
    }
    WTSFreeMemoryExW(WTSTypeProcessInfoLevel1, list, count);
    return found;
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

// Pipe server trust check (client side, run BEFORE opening or sending any
// handles):
//  1. Verifies server executable identity via no-reparse open + NTFS
//     FILE_ID_INFO match (never string comparison) and protected executable +
//     parent directory ACL (when policy.requireProtectedImage is true).
//  2. Verifies exact server principal:
//     - Primary: OpenProcessToken(TOKEN_QUERY) -> SYSTEM (session 0) OR
//       exact same user SID + same session (+ elevated/High IL).
//     - Secondary (ONLY on ERROR_ACCESS_DENIED from Medium IL): queries WTS
//       pUserSid for `pid` AND pipe owner SID. Accepts H7 SYSTEM (session 0 +
//       SYSTEM owner + SYSTEM/null WTS SID) or H5 same-user elevated host
//       (same session + EXACT EqualSid(wtsSid, mySid) + Administrators/self
//       pipe owner). Never accepts Administrators pipe owner alone!
inline bool hostServerIsTrusted(HANDLE pipe, const ServerTrustPolicy& policy = {}) {
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid) || pid == 0) return false;
    Handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) return false;

    const std::wstring wantPath =
        policy.expectedImagePath.empty() ? processDosImagePath(nullptr) : policy.expectedImagePath;
    const std::wstring serverPath = processDosImagePath(proc.get());
    if (wantPath.empty() || serverPath.empty()) return false;

    bool exeVerified = false;
    win::DevUserContext localCtx;
    const UserContextStatus ctxSt = localCtx.run([&] {
        if (!UserContext::currentThreadInUserContext()) return;
        const ULONG share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        Handle hServerExe(fileio::nt::openPathNoReparse(serverPath, FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE,
                                                        share, 0, /*allowUnc=*/false));
        Handle hWantExe(fileio::nt::openPathNoReparse(wantPath, FILE_READ_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE,
                                                      share, 0, /*allowUnc=*/false));
        if (!hServerExe || hServerExe.get() == INVALID_HANDLE_VALUE || !hWantExe ||
            hWantExe.get() == INVALID_HANDLE_VALUE) {
            return;
        }
        FILE_BASIC_INFO sbi{}, wbi{};
        if (!GetFileInformationByHandleEx(hServerExe.get(), FileBasicInfo, &sbi, sizeof(sbi)) ||
            !GetFileInformationByHandleEx(hWantExe.get(), FileBasicInfo, &wbi, sizeof(wbi))) {
            return;
        }
        if ((sbi.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0 ||
            (wbi.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
            return;
        }
        FILE_ID_INFO serverId{}, wantId{};
        if (!fileio::nt::fileIdOf(hServerExe.get(), serverId) || !fileio::nt::fileIdOf(hWantExe.get(), wantId) ||
            !fileio::nt::sameFileId(serverId, wantId)) {
            return;
        }
        if (policy.requireProtectedImage && !isExecutablePathProtected(serverPath, hServerExe.get())) {
            return;
        }
        exeVerified = true;
    });
    if (ctxSt != UserContextStatus::Ok || !exeVerified) return false;

    DWORD mySession = 0;
    DWORD serverSession = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &mySession) || !ProcessIdToSessionId(pid, &serverSession)) {
        return false;
    }
    auto mine = tokenUserBytes(nullptr);
    const PSID mySid = sidFromBuf(mine);
    if (!mySid || !IsValidSid(mySid)) return false;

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
        if (IsWellKnownSid(serverSid, WinLocalSystemSid)) return serverSession == 0;
        if (serverSession != mySession) return false;
        if (!EqualSid(serverSid, mySid)) return false;
        if (policy.requireElevatedOrSystem && !isTokenElevatedOrHigh(tok)) return false;
        return true;
    }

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

    std::vector<uint8_t> wtsSidBuf;
    const bool haveWtsSid = queryProcessUserSidViaWts(pid, serverSession, wtsSidBuf);
    const PSID wtsSid = haveWtsSid ? reinterpret_cast<PSID>(wtsSidBuf.data()) : nullptr;

    // H7 SYSTEM service in session 0.
    if (IsWellKnownSid(ownerSid, WinLocalSystemSid)) {
        if (serverSession != 0) return false;
        return !wtsSid || IsWellKnownSid(wtsSid, WinLocalSystemSid);
    }

    // H5 elevated host in the same session: MUST prove via WTS pUserSid that
    // the server process runs as this EXACT user account (`mySid`), never
    // trusting a bare Administrators pipe owner.
    if (serverSession != mySession || !wtsSid || !EqualSid(wtsSid, mySid)) return false;
    return IsWellKnownSid(ownerSid, WinBuiltinAdministratorsSid) || EqualSid(ownerSid, mySid);
}

// Pipe client trust check (server side): client must match expected userSid
// and expected sessionId. Returns the verified client PID in `pidOut`.
inline bool hostClientIsTrusted(HANDLE pipe, const std::wstring& expectedSid, uint32_t expectedSession,
                                DWORD& pidOut) {
    pidOut = 0;
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &pid) || pid == 0) return false;
    DWORD clientSession = 0;
    if (!ProcessIdToSessionId(pid, &clientSession) || uint32_t(clientSession) != expectedSession) return false;
    Handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) return false;
    auto theirs = tokenUserBytes(proc.get());
    std::wstring sidStr;
    if (!sidToString(sidFromBuf(theirs), sidStr)) return false;
    if (sidStr != expectedSid) return false;
    pidOut = pid;
    return true;
}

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

// Opens and validates files inside UserContext::run() from explicit paths
// (used directly by unit tests; pipe requests use preparePushJobFromClientHandles).
inline HostReply preparePushJob(UserContext& ctx, const std::vector<std::wstring>& paths,
                                std::shared_ptr<filexfer::PushJob>& outJob) {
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

// Server side: builds a PushJob by duplicating pre-opened file handles from
// the verified non-elevated client process (JLH2). The kernel enforces that
// the client handle already possesses FILE_READ_DATA | FILE_READ_ATTRIBUTES |
// SYNCHRONIZE, so the elevated host NEVER opens paths with elevated privilege.
inline HostReply preparePushJobFromClientHandles(UserContext& ctx, DWORD clientPid, const std::wstring& expectedSid,
                                                 uint32_t expectedSession, const std::vector<ClientHandleItem>& items,
                                                 std::shared_ptr<filexfer::PushJob>& outJob) {
    outJob.reset();
    if (items.empty()) return HostReply::NothingSelected;
    if (items.size() > kMaxPushFiles) return HostReply::TooMany;
    if (clientPid == 0) return HostReply::NotTrusted;

    std::vector<filexfer::PushFile> files;
    files.reserve(items.size());
    HostReply errReply = HostReply::Started;

    const UserContextStatus st = ctx.run([&] {
        if (!UserContext::currentThreadInUserContext()) {
            errReply = HostReply::NotTrusted;
            return;
        }
        detail::Handle clientProc(
            OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, clientPid));
        if (!clientProc) {
            errReply = HostReply::NotTrusted;
            return;
        }
        // Re-verify SID and session on the opened process handle to defeat PID reuse.
        DWORD sess = 0;
        if (!ProcessIdToSessionId(clientPid, &sess) || uint32_t(sess) != expectedSession) {
            errReply = HostReply::NotTrusted;
            return;
        }
        auto theirs = detail::tokenUserBytes(clientProc.get());
        std::wstring sidStr;
        if (!detail::sidToString(detail::sidFromBuf(theirs), sidStr) || sidStr != expectedSid) {
            errReply = HostReply::NotTrusted;
            return;
        }

        std::set<std::string> seenLeafKeys;
        uint64_t totalBytes = 0;
        for (const auto& item : items) {
            const std::vector<uint8_t> rawName(item.leafUtf8.begin(), item.leafUtf8.end());
            const jl::file::path::Verdict v = jl::file::path::validate(rawName, /*mapWindowsNames=*/false);
            if (!v.ok() || v.utf8.find('/') != std::string::npos) {
                errReply = HostReply::BadName;
                return;
            }
            if (!seenLeafKeys.insert(fileio::foldCaseKey(v.utf8)).second) {
                errReply = HostReply::BadName;
                return;
            }

            HANDLE dupH = INVALID_HANDLE_VALUE;
            const HANDLE srcH = reinterpret_cast<HANDLE>(uintptr_t(item.handle));
            // Explicit minimal desired access (no DUPLICATE_SAME_ACCESS): kernel
            // rejects handles that do not already grant FILE_READ_DATA.
            if (!DuplicateHandle(clientProc.get(), srcH, GetCurrentProcess(), &dupH,
                                 FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FALSE, 0) ||
                dupH == nullptr || dupH == INVALID_HANDLE_VALUE) {
                errReply = HostReply::Failed;
                return;
            }
            if (GetFileType(dupH) != FILE_TYPE_DISK) {
                CloseHandle(dupH);
                errReply = HostReply::BadRequest;
                return;
            }
            FILE_BASIC_INFO bi{};
            FILE_STANDARD_INFO si{};
            if (!GetFileInformationByHandleEx(dupH, FileBasicInfo, &bi, sizeof(bi)) ||
                !GetFileInformationByHandleEx(dupH, FileStandardInfo, &si, sizeof(si))) {
                CloseHandle(dupH);
                errReply = HostReply::Failed;
                return;
            }
            if ((bi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                CloseHandle(dupH);
                errReply = HostReply::LinkRefused;
                return;
            }
            if (si.Directory || (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                CloseHandle(dupH);
                errReply = HostReply::FoldersUnsupported;
                return;
            }
            const uint64_t sz = uint64_t(si.EndOfFile.QuadPart);
            if (sz > jl::file::kMaxTotalBytes || sz > jl::file::kMaxTotalBytes - totalBytes) {
                CloseHandle(dupH);
                errReply = HostReply::TooBig;
                return;
            }
            LARGE_INTEGER zero{};
            if (!SetFilePointerEx(dupH, zero, nullptr, FILE_BEGIN)) {
                CloseHandle(dupH);
                errReply = HostReply::Failed;
                return;
            }
            totalBytes += sz;
            int64_t mtime = 0;
            if (bi.LastWriteTime.QuadPart > 116444736000000000LL)
                mtime = (bi.LastWriteTime.QuadPart - 116444736000000000LL) / 10000000LL;

            filexfer::PushFile pf;
            pf.name.assign(v.utf8.begin(), v.utf8.end());
            pf.handle = dupH;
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

// Host-side named pipe server receiving right-click Send to handle batches (JLH2).
class HostSendToServer {
public:
    using HandleHandler = std::function<HostReply(DWORD clientPid, const std::vector<ClientHandleItem>&)>;

    HostSendToServer() = default;
    ~HostSendToServer() { stop(); }
    HostSendToServer(const HostSendToServer&) = delete;
    HostSendToServer& operator=(const HostSendToServer&) = delete;

    bool startWithHandles(const std::wstring& pipeName, const std::wstring& userSid, uint32_t sessionId,
                          HandleHandler handler) {
        stop();
        error_ = 0;
        if (pipeName.empty() || userSid.empty()) {
            error_ = ERROR_INVALID_PARAMETER;
            return false;
        }
        // Protected DACL: minimal client rights (0x00120183 = kPipeClientAccess)
        // for the logged-in user (no WRITE_DAC, WRITE_OWNER, or
        // FILE_CREATE_PIPE_INSTANCE); full control for Administrators (H5) and
        // SYSTEM (H7).
        const std::wstring sddl = L"D:P(A;;0x00120183;;;" + userSid + L")(A;;GA;;;BA)(A;;GA;;;SY)";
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

    // Convenience: bind to UserContext + PushBroker directly, duplicating
    // client-opened read-only file handles (JLH2) with zero privilege escalation.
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
        return startWithHandles(
            name, sid, session,
            [&ctx, &broker, submitWaitMs, sid, session](DWORD clientPid,
                                                        const std::vector<ClientHandleItem>& items) -> HostReply {
                std::shared_ptr<filexfer::PushJob> job;
                const HostReply prep = preparePushJobFromClientHandles(ctx, clientPid, sid, session, items, job);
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
        DWORD clientPid = 0;
        if (!detail::hostClientIsTrusted(pipe_, expectedSid_, expectedSession_, clientPid)) {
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
        std::vector<ClientHandleItem> items;
        HostReply reply = HostReply::BadRequest;
        if (tooBig) {
            reply = HostReply::TooMany;
        } else if (decodeHandleRequest(req.data(), req.size(), items)) {
            reply = handler_ ? handler_(clientPid, items) : HostReply::Failed;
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
    HandleHandler handler_;
    std::thread thread_;
};

// Client side: connects with minimal rights + SECURITY_IDENTIFICATION (never
// allowing server impersonation), verifies server executable FILE_ID_INFO +
// protected ACL + exact principal BEFORE opening or sending handles, opens
// every file under the client's own non-elevated privileges, and sends JLH2.
inline HostReply sendHostItems(const std::wstring& pipeName, const std::vector<std::wstring>& items,
                               DWORD timeoutMs = 15000, const ServerTrustPolicy& trustPolicy = {},
                               DWORD sqosFlags = SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION |
                                                 SECURITY_EFFECTIVE_ONLY) {
    const HostReply checked = checkHostItems(items);
    if (checked != HostReply::Started) return checked;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;

    detail::Handle pipe;
    for (;;) {
        HANDLE h = CreateFileW(pipeName.c_str(), kPipeClientAccess, 0, nullptr, OPEN_EXISTING,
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

    // Open every selected file under the client's own (non-elevated) security
    // context, refusing reparse points, folders, duplicate/invalid names, and
    // batches > 20 GiB. Handles stay open until the host replies.
    win::DevUserContext clientCtx;
    std::shared_ptr<filexfer::PushJob> localJob;
    const HostReply prep = preparePushJob(clientCtx, items, localJob);
    if (prep != HostReply::Started || !localJob) return prep;

    std::vector<ClientHandleItem> reqItems;
    reqItems.reserve(localJob->files().size());
    for (const auto& f : localJob->files()) {
        reqItems.push_back({uint64_t(reinterpret_cast<uintptr_t>(f.handle)), std::string(f.name.begin(), f.name.end())});
    }
    const auto req = encodeHandleRequest(reqItems);
    if (req.empty() || req.size() > jl::sendto::kMaxRequestBytes) return HostReply::TooMany;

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
// UserContext, serializing IShellLinkW into memory (IPersistStream) and
// publishing exclusively through the already-open verified directory handle
// `hDir` (zero path-based Save() TOCTOU).
inline bool installSendToShortcut(UserContext& ctx, const std::wstring& hostExePath,
                                  const std::wstring& sendToDirOverride = {},
                                  const std::function<void()>& beforePublishForTest = nullptr) {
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
        detail::Handle holdDir(hDir);

        // Build shortcut payload in memory via IPersistStream so COM never
        // touches a string filesystem path that could be swapped mid-install.
        std::vector<uint8_t> lnkBytes;
        const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        IShellLinkW* link = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                       reinterpret_cast<void**>(&link))) &&
            link) {
            link->SetPath(hostExePath.c_str());
            link->SetArguments(jl::sendto::kFlag);
            link->SetDescription(L"Send files to connected JerisLink viewer");
            IPersistStream* ps = nullptr;
            if (SUCCEEDED(link->QueryInterface(IID_IPersistStream, reinterpret_cast<void**>(&ps))) && ps) {
                IStream* stream = nullptr;
                if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) && stream) {
                    if (SUCCEEDED(ps->Save(stream, TRUE))) {
                        STATSTG stat{};
                        HGLOBAL hMem = nullptr;
                        if (SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME)) &&
                            SUCCEEDED(GetHGlobalFromStream(stream, &hMem)) && hMem && stat.cbSize.QuadPart > 0 &&
                            stat.cbSize.QuadPart <= (1u << 20)) {
                            const void* p = GlobalLock(hMem);
                            if (p) {
                                const size_t n = size_t(stat.cbSize.QuadPart);
                                lnkBytes.resize(n);
                                std::memcpy(lnkBytes.data(), p, n);
                                GlobalUnlock(hMem);
                            }
                        }
                    }
                    stream->Release();
                }
                ps->Release();
            }
            link->Release();
        }
        if (SUCCEEDED(comHr)) CoUninitialize();
        if (lnkBytes.empty()) return;

        if (beforePublishForTest) beforePublishForTest();

        // Publish strictly relative to the already-verified open `hDir` handle.
        const std::wstring tmpName = L".JerisLink." + fileio::nt::randomTransferFolderName() + L".tmp";
        HANDLE hTmp = fileio::nt::createExclusiveFileAt(hDir, tmpName);
        if (hTmp == INVALID_HANDLE_VALUE) return;
        detail::Handle holdTmp(hTmp);

        size_t off = 0;
        while (off < lnkBytes.size()) {
            DWORD wrote = 0;
            if (!WriteFile(hTmp, lnkBytes.data() + off, DWORD(lnkBytes.size() - off), &wrote, nullptr) || wrote == 0) {
                fileio::nt::deleteByHandle(hTmp);
                return;
            }
            off += wrote;
        }
        if (!FlushFileBuffers(hTmp)) {
            fileio::nt::deleteByHandle(hTmp);
            return;
        }

        DWORD renameErr = 0;
        if (fileio::nt::renameIntoDirNoReplace(hTmp, hDir, kShortcutFileName, &renameErr)) {
            ok = true;
            return;
        }
        if (renameErr == ERROR_ALREADY_EXISTS || renameErr == ERROR_FILE_EXISTS) {
            // Inspect existing entry strictly relative to `hDir`; refuse if it
            // is a reparse point or directory, otherwise unlink by handle and
            // atomically rename `hTmp` into place relative to `hDir`.
            HANDLE hExisting = fileio::nt::openEntryAt(
                hDir, kShortcutFileName, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
            if (hExisting != INVALID_HANDLE_VALUE) {
                FILE_BASIC_INFO bi{};
                const bool plainFile = GetFileInformationByHandleEx(hExisting, FileBasicInfo, &bi, sizeof(bi)) &&
                                       (bi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                                       (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
                const bool unlinked = plainFile && fileio::nt::deleteByHandle(hExisting);
                CloseHandle(hExisting);
                if (unlinked && fileio::nt::renameIntoDirNoReplace(hTmp, hDir, kShortcutFileName, &renameErr)) {
                    ok = true;
                    return;
                }
            }
        }
        fileio::nt::deleteByHandle(hTmp);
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
