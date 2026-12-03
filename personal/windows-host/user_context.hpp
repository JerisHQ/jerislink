// JerisLink Windows host (H5 / H7 foundation): user-context execution layer.
//
// Design doc D1 + H5:
// Every file transfer, staging, Send-to, folder-reveal, and clipboard action
// MUST run through UserContext so NT AUTHORITY\SYSTEM never reads or writes
// user-controllable paths or opens user shell objects as SYSTEM.
//
// - In H5 (dev mode, running elevated as an interactive user): DevUserContext
//   verifies on every entry that the process token is NOT SYSTEM, LocalService,
//   NetworkService, or Anonymous (fail-closed if accidentally run as SYSTEM!).
// - In H7 (Windows service running as SYSTEM): TokenUserContext acquires the
//   active console user's token (WTSQueryUserToken + DuplicateTokenEx),
//   rejects service/SYSTEM SIDs, impersonates for the duration of the scoped
//   action (verifying SecurityImpersonation level), and ALWAYS reverts via
//   RAII (terminating the process if RevertToSelf ever fails so an
//   impersonated token can never leak on a worker thread).
//
// Both implement the same UserContext interface, and every storage / clipboard
// backend checks UserContext::currentThreadInUserContext() as defense in depth.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <functional>
#include <string>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <userenv.h>
#include <wtsapi32.h>
#include <thread>
#endif

namespace jlh {

enum class UserContextStatus {
    Ok = 0,
    RefusedSystem,      // token belongs to SYSTEM, LocalService, NetworkService, or Anonymous
    NoActiveUser,       // no active interactive console user session (e.g. pre-login)
    ImpersonateFailed,  // SetThreadToken / impersonation level check failed
    TokenCheckFailed,   // could not inspect token user SID or session
    PathResolveFailed,  // could not resolve user's Known Folder (never falls back to systemprofile)
    LaunchFailed,       // could not open Explorer in user context
    RevertFailed,       // RevertToSelf failed (triggers fatal handler in production)
};

inline const char* userContextStatusName(UserContextStatus s) {
    switch (s) {
    case UserContextStatus::Ok: return "ok";
    case UserContextStatus::RefusedSystem: return "refused_system";
    case UserContextStatus::NoActiveUser: return "no_active_user";
    case UserContextStatus::ImpersonateFailed: return "impersonate_failed";
    case UserContextStatus::TokenCheckFailed: return "token_check_failed";
    case UserContextStatus::PathResolveFailed: return "path_resolve_failed";
    case UserContextStatus::LaunchFailed: return "launch_failed";
    case UserContextStatus::RevertFailed: return "revert_failed";
    }
    return "unknown";
}

struct UserPaths {
    std::wstring downloadsJerisLink;  // <UserDownloads>\JerisLink
    std::wstring stagingRoot;         // <UserLocalAppData>\JerisLinkHost\incoming
    std::wstring sendToFolder;        // <UserAppData>\Microsoft\Windows\SendTo
    std::wstring userSid;             // e.g. S-1-5-21-...
    uint32_t sessionId = 0;           // interactive logon session ID
};

// Optional pre-launch verification passed to UserContext::openFolderGuarded so
// session liveness and destination directory identity (no reparse points,
// matching FILE_ID_INFO, pinned open handle across Explorer handoff) are
// re-verified right before launching Explorer.
struct OpenFolderGuard {
    std::function<bool()> isLive;
#ifdef _WIN32
    // Runs inside verified UserContext on the launching thread right before
    // Explorer handoff. Opens and verifies the destination directory, writes
    // the canonical path to `resolvedPath`, and returns the open directory
    // HANDLE (kept open until Explorer handoff finishes; INVALID_HANDLE_VALUE
    // refuses launch).
    std::function<HANDLE(const std::wstring& folder, std::wstring& resolvedPath)> verifyAndPinDir;
#endif
};

// Abstract user-context layer shared by H5 (DevUserContext) and H7 (TokenUserContext).
class UserContext {
public:
    virtual ~UserContext() = default;

    // Executes `fn` inside a verified non-SYSTEM user security context.
    // Fail-closed: if verification or impersonation fails, `fn` is NEVER called.
    virtual UserContextStatus run(const std::function<void()>& fn) = 0;

    // Resolves the logged-in user's profile paths and identity without ever
    // falling back to SYSTEM's profile.
    virtual UserContextStatus resolvePaths(UserPaths& out) = 0;

    // Opens a received folder in Explorer under the logged-in user's context
    // (never as SYSTEM).
    virtual UserContextStatus openFolder(const std::wstring& folder) = 0;

    // Opens a received folder in Explorer after verifying `guard` (session
    // liveness + pinned verified directory handle) immediately before handoff.
    virtual UserContextStatus openFolderGuarded(const std::wstring& folder, const OpenFolderGuard& guard) {
        if (guard.isLive && !guard.isLive()) return UserContextStatus::LaunchFailed;
#ifdef _WIN32
        std::wstring launchPath = folder;
        HANDLE hPin = INVALID_HANDLE_VALUE;
        if (guard.verifyAndPinDir) {
            const UserContextStatus vs = run([&] { hPin = guard.verifyAndPinDir(folder, launchPath); });
            if (vs != UserContextStatus::Ok) {
                if (hPin != INVALID_HANDLE_VALUE) CloseHandle(hPin);
                return vs;
            }
            if (hPin == INVALID_HANDLE_VALUE) return UserContextStatus::LaunchFailed;
        }
        struct PinCloser {
            HANDLE h;
            ~PinCloser() {
                if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            }
        } pinClose{hPin};
        if (guard.isLive && !guard.isLive()) return UserContextStatus::LaunchFailed;
        return openFolder(launchPath);
#else
        return openFolder(folder);
#endif
    }

    // Defense-in-depth invariant: true ONLY while this thread is actively
    // inside a verified UserContext::run() scope.
    static bool currentThreadInUserContext() { return depthSlot() > 0; }

protected:
    // RAII counter for nested run() calls on the same thread.
    class ScopeMark {
    public:
        ScopeMark() { ++depthSlot(); }
        ~ScopeMark() { --depthSlot(); }
        ScopeMark(const ScopeMark&) = delete;
        ScopeMark& operator=(const ScopeMark&) = delete;
    };

    static int& depthSlot() {
        thread_local int depth = 0;
        return depth;
    }
};

// Portable token operations table so TokenUserContext's full security contract
// (SYSTEM refusal, impersonation failure, RAII revert on exception, fatal
// revert-failure handling, nested scope ref-counting) can be unit tested
// without requiring SYSTEM privileges or mocking kernel APIs.
struct TokenOps {
    using TokenHandle = uintptr_t;
    static constexpr TokenHandle kInvalidToken = 0;

    // Acquires an impersonation token for the active interactive user.
    // Returns UserContextStatus::Ok and fills `out` on success.
    std::function<UserContextStatus(TokenHandle& out)> acquireImpersonationToken;
    // Returns true if the token is SYSTEM, LocalService, NetworkService,
    // Anonymous, or cannot be inspected (fail closed).
    std::function<bool(TokenHandle)> isDisallowedAccount;
    // Applies the token to the current thread (SetThreadToken). Once this
    // succeeds, TokenUserContext immediately arms its RAII RevertGuard before
    // running verifyImpersonation or user code, so every exit path reverts and
    // invokes onRevertFailed / terminates if revert ever fails.
    std::function<bool(TokenHandle)> impersonate;
    // Optional post-SetThreadToken verification (e.g. OpenThreadToken +
    // TokenImpersonationLevel >= SecurityImpersonation). Runs inside the RAII
    // RevertGuard so verification failures also revert cleanly or terminate.
    std::function<bool()> verifyImpersonation;
    // Reverts the current thread back to process security context.
    std::function<bool()> revert;
    // Called if revert() ever returns false. Production terminates the process
    // immediately so no thread can continue with leaked impersonation.
    std::function<void()> onRevertFailed;
    // Releases a token returned by acquireImpersonationToken.
    std::function<void(TokenHandle)> closeToken;
    // Resolves user paths using the verified token.
    std::function<UserContextStatus(TokenHandle, UserPaths&)> resolvePathsWithToken;
    // Opens a folder in Explorer as the verified user.
    std::function<UserContextStatus(TokenHandle, const std::wstring&)> openFolderWithToken;
};

// H7-ready token impersonation UserContext (also directly unit-testable via TokenOps).
class TokenUserContext final : public UserContext {
public:
    explicit TokenUserContext(TokenOps ops) : ops_(std::move(ops)) {}

    UserContextStatus run(const std::function<void()>& fn) override {
        if (!fn) return UserContextStatus::Ok;
        // Re-entrant call on a thread already impersonating for this context:
        // keep impersonation active until the outermost scope exits.
        if (activeOwnerSlot() == this && depthSlot() > 0) {
            ScopeMark mark;
            fn();
            return UserContextStatus::Ok;
        }
        if (!ops_.acquireImpersonationToken || !ops_.isDisallowedAccount || !ops_.impersonate || !ops_.revert ||
            !ops_.closeToken) {
            return UserContextStatus::TokenCheckFailed;
        }
        TokenOps::TokenHandle tok = TokenOps::kInvalidToken;
        const UserContextStatus acq = ops_.acquireImpersonationToken(tok);
        if (acq != UserContextStatus::Ok || tok == TokenOps::kInvalidToken) {
            if (tok != TokenOps::kInvalidToken) ops_.closeToken(tok);
            return acq == UserContextStatus::Ok ? UserContextStatus::NoActiveUser : acq;
        }
        struct TokenHolder {
            const TokenOps& ops;
            TokenOps::TokenHandle tok;
            ~TokenHolder() {
                if (tok != TokenOps::kInvalidToken) ops.closeToken(tok);
            }
        } holder{ops_, tok};

        if (ops_.isDisallowedAccount(tok)) return UserContextStatus::RefusedSystem;
        if (!ops_.impersonate(tok)) return UserContextStatus::ImpersonateFailed;

        bool revertOk = true;
        UserContextStatus runStatus = UserContextStatus::Ok;
        {
            struct RevertGuard {
                const TokenOps& ops;
                TokenUserContext* prevOwner;
                bool& ok;
                ~RevertGuard() {
                    activeOwnerSlot() = prevOwner;
                    if (!ops.revert()) {
                        ok = false;
                        if (ops.onRevertFailed) ops.onRevertFailed();
                        else std::abort();
                    }
                }
            } rg{ops_, activeOwnerSlot(), revertOk};
            if (ops_.verifyImpersonation && !ops_.verifyImpersonation()) {
                runStatus = UserContextStatus::ImpersonateFailed;
            } else {
                activeOwnerSlot() = this;
                ScopeMark mark;
                fn();
            }
        }
        if (!revertOk) return UserContextStatus::RevertFailed;
        return runStatus;
    }

    UserContextStatus resolvePaths(UserPaths& out) override {
        out = UserPaths{};
        if (!ops_.acquireImpersonationToken || !ops_.isDisallowedAccount || !ops_.closeToken ||
            !ops_.resolvePathsWithToken) {
            return UserContextStatus::TokenCheckFailed;
        }
        TokenOps::TokenHandle tok = TokenOps::kInvalidToken;
        const UserContextStatus acq = ops_.acquireImpersonationToken(tok);
        if (acq != UserContextStatus::Ok || tok == TokenOps::kInvalidToken) {
            if (tok != TokenOps::kInvalidToken) ops_.closeToken(tok);
            return acq == UserContextStatus::Ok ? UserContextStatus::NoActiveUser : acq;
        }
        struct TokenHolder {
            const TokenOps& ops;
            TokenOps::TokenHandle tok;
            ~TokenHolder() {
                if (tok != TokenOps::kInvalidToken) ops.closeToken(tok);
            }
        } holder{ops_, tok};
        if (ops_.isDisallowedAccount(tok)) return UserContextStatus::RefusedSystem;
        return ops_.resolvePathsWithToken(tok, out);
    }

    UserContextStatus openFolder(const std::wstring& folder) override {
        return openFolderGuarded(folder, {});
    }

    UserContextStatus openFolderGuarded(const std::wstring& folder, const OpenFolderGuard& guard) override {
        if (folder.empty()) return UserContextStatus::LaunchFailed;
        if (guard.isLive && !guard.isLive()) return UserContextStatus::LaunchFailed;
        if (!ops_.acquireImpersonationToken || !ops_.isDisallowedAccount || !ops_.closeToken ||
            !ops_.openFolderWithToken) {
            return UserContextStatus::TokenCheckFailed;
        }
        TokenOps::TokenHandle tok = TokenOps::kInvalidToken;
        const UserContextStatus acq = ops_.acquireImpersonationToken(tok);
        if (acq != UserContextStatus::Ok || tok == TokenOps::kInvalidToken) {
            if (tok != TokenOps::kInvalidToken) ops_.closeToken(tok);
            return acq == UserContextStatus::Ok ? UserContextStatus::NoActiveUser : acq;
        }
        struct TokenHolder {
            const TokenOps& ops;
            TokenOps::TokenHandle tok;
            ~TokenHolder() {
                if (tok != TokenOps::kInvalidToken) ops.closeToken(tok);
            }
        } holder{ops_, tok};
        if (ops_.isDisallowedAccount(tok)) return UserContextStatus::RefusedSystem;
#ifdef _WIN32
        std::wstring launchPath = folder;
        HANDLE hPin = INVALID_HANDLE_VALUE;
        if (guard.verifyAndPinDir) {
            const UserContextStatus vs = run([&] { hPin = guard.verifyAndPinDir(folder, launchPath); });
            if (vs != UserContextStatus::Ok) {
                if (hPin != INVALID_HANDLE_VALUE) CloseHandle(hPin);
                return vs;
            }
            if (hPin == INVALID_HANDLE_VALUE) return UserContextStatus::LaunchFailed;
        }
        struct PinCloser {
            HANDLE h;
            ~PinCloser() {
                if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            }
        } pinClose{hPin};
        if (guard.isLive && !guard.isLive()) return UserContextStatus::LaunchFailed;
        return ops_.openFolderWithToken(tok, launchPath);
#else
        if (guard.isLive && !guard.isLive()) return UserContextStatus::LaunchFailed;
        return ops_.openFolderWithToken(tok, folder);
#endif
    }

private:
    static TokenUserContext*& activeOwnerSlot() {
        thread_local TokenUserContext* owner = nullptr;
        return owner;
    }

    TokenOps ops_;
};

#ifdef _WIN32
namespace win {

// Returns true if `token` belongs to SYSTEM, LocalService, NetworkService,
// Anonymous, or if token user inspection fails (fail closed).
inline bool isDisallowedTokenAccount(HANDLE token) {
    if (!token || token == INVALID_HANDLE_VALUE) return true;
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) return true;
    std::string buf(needed, '\0');
    if (!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) return true;
    PSID sid = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
    if (!sid || !IsValidSid(sid)) return true;
    if (IsWellKnownSid(sid, WinLocalSystemSid)) return true;
    if (IsWellKnownSid(sid, WinLocalServiceSid)) return true;
    if (IsWellKnownSid(sid, WinNetworkServiceSid)) return true;
    if (IsWellKnownSid(sid, WinAnonymousSid)) return true;
    return false;
}

inline bool tokenSidAndSession(HANDLE token, std::wstring& sidOut, uint32_t& sessionOut) {
    sidOut.clear();
    sessionOut = 0;
    if (!token || token == INVALID_HANDLE_VALUE) return false;
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) return false;
    std::string buf(needed, '\0');
    if (!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) return false;
    PSID sid = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
    if (!sid || !IsValidSid(sid)) return false;
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(sid, &text) || !text) return false;
    sidOut = text;
    LocalFree(text);
    DWORD sidSession = 0;
    DWORD slen = sizeof(sidSession);
    if (!GetTokenInformation(token, TokenSessionId, &sidSession, slen, &slen)) return false;
    sessionOut = uint32_t(sidSession);
    return !sidOut.empty();
}

inline bool knownFolderForToken(REFKNOWNFOLDERID id, HANDLE token, std::wstring& out) {
    out.clear();
    PWSTR p = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(id, KF_FLAG_CREATE, token, &p);
    if (FAILED(hr) || !p || !*p) {
        if (p) CoTaskMemFree(p);
        return false;
    }
    out = p;
    CoTaskMemFree(p);
    return true;
}

inline UserContextStatus resolvePathsForToken(HANDLE token, UserPaths& out) {
    out = UserPaths{};
    if (isDisallowedTokenAccount(token)) return UserContextStatus::RefusedSystem;
    if (!tokenSidAndSession(token, out.userSid, out.sessionId)) return UserContextStatus::TokenCheckFailed;
    std::wstring downloads, localAppData, roamingAppData;
    if (!knownFolderForToken(FOLDERID_Downloads, token, downloads)) return UserContextStatus::PathResolveFailed;
    if (!knownFolderForToken(FOLDERID_LocalAppData, token, localAppData)) return UserContextStatus::PathResolveFailed;
    if (!knownFolderForToken(FOLDERID_RoamingAppData, token, roamingAppData))
        return UserContextStatus::PathResolveFailed;
    out.downloadsJerisLink = downloads + L"\\JerisLink";
    out.stagingRoot = localAppData + L"\\JerisLinkHost\\incoming";
    out.sendToFolder = roamingAppData + L"\\Microsoft\\Windows\\SendTo";
    return UserContextStatus::Ok;
}

inline bool isSafeFolderPathForExplorer(const std::wstring& folder) {
    if (folder.empty()) return false;
    for (wchar_t c : folder) {
        if (c < 0x20 || c == L'"') return false;
    }
    return true;
}

// H5 dev-mode UserContext: runs in the current interactive user's context
// (typically elevated admin via UAC) and strictly refuses if the process is
// running as SYSTEM or another service account.
class DevUserContext final : public UserContext {
public:
    // Optional launcher hook for tests so DevUserContext's STA thread,
    // verifyAndPinDir handle pinning, and pre-launch isLive check can be
    // verified without spawning Explorer windows on headless CI.
    using FolderLauncher = std::function<bool(const std::wstring& canonicalPath, HANDLE pinnedDir)>;

    void setFolderLauncherForTest(FolderLauncher fn) { launcher_ = std::move(fn); }

    UserContextStatus run(const std::function<void()>& fn) override {
        if (!fn) return UserContextStatus::Ok;
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return UserContextStatus::TokenCheckFailed;
        const bool disallowed = isDisallowedTokenAccount(tok);
        CloseHandle(tok);
        if (disallowed) return UserContextStatus::RefusedSystem;
        ScopeMark mark;
        fn();
        return UserContextStatus::Ok;
    }

    UserContextStatus resolvePaths(UserPaths& out) override {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return UserContextStatus::TokenCheckFailed;
        const UserContextStatus st = resolvePathsForToken(tok, out);
        CloseHandle(tok);
        return st;
    }

    UserContextStatus openFolder(const std::wstring& folder) override {
        return openFolderGuarded(folder, {});
    }

    UserContextStatus openFolderGuarded(const std::wstring& folder, const OpenFolderGuard& guard) override {
        if (!isSafeFolderPathForExplorer(folder)) return UserContextStatus::LaunchFailed;
        if (guard.isLive && !guard.isLive()) return UserContextStatus::LaunchFailed;
        const UserContextStatus check = run([] {});
        if (check != UserContextStatus::Ok) return check;

        UserContextStatus result = UserContextStatus::LaunchFailed;
        const FolderLauncher launcher = launcher_;
        // Join the short STA helper thread instead of detaching so session
        // liveness and directory identity are re-verified right before
        // ShellExecuteW while the verified directory handle stays pinned open.
        std::thread([&] {
            HANDLE tok = nullptr;
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
                result = UserContextStatus::TokenCheckFailed;
                return;
            }
            const bool disallowed = isDisallowedTokenAccount(tok);
            CloseHandle(tok);
            if (disallowed) {
                result = UserContextStatus::RefusedSystem;
                return;
            }
            ScopeMark mark;
            if (guard.isLive && !guard.isLive()) {
                result = UserContextStatus::LaunchFailed;
                return;
            }
            std::wstring launchPath = folder;
            HANDLE hPin = INVALID_HANDLE_VALUE;
            if (guard.verifyAndPinDir) {
                hPin = guard.verifyAndPinDir(folder, launchPath);
                if (hPin == INVALID_HANDLE_VALUE) {
                    result = UserContextStatus::LaunchFailed;
                    return;
                }
            } else {
                hPin = CreateFileW(folder.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (hPin == INVALID_HANDLE_VALUE) {
                    result = UserContextStatus::LaunchFailed;
                    return;
                }
                FILE_BASIC_INFO bi{};
                if (!GetFileInformationByHandleEx(hPin, FileBasicInfo, &bi, sizeof(bi)) ||
                    (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
                    (bi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                    CloseHandle(hPin);
                    result = UserContextStatus::LaunchFailed;
                    return;
                }
            }
            struct PinCloser {
                HANDLE h;
                ~PinCloser() {
                    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                }
            } pinClose{hPin};
            if (!isSafeFolderPathForExplorer(launchPath)) {
                result = UserContextStatus::LaunchFailed;
                return;
            }
            if (guard.isLive && !guard.isLive()) {
                result = UserContextStatus::LaunchFailed;
                return;
            }
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            bool launched = false;
            if (launcher) {
                launched = launcher(launchPath, hPin);
            } else {
                const HINSTANCE ret =
                    ShellExecuteW(nullptr, L"open", launchPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                launched = reinterpret_cast<INT_PTR>(ret) > 32;
            }
            if (SUCCEEDED(hr)) CoUninitialize();
            result = launched ? UserContextStatus::Ok : UserContextStatus::LaunchFailed;
        }).join();
        return result;
    }

private:
    FolderLauncher launcher_;
};

// H7-ready TokenOps backed by WTSGetActiveConsoleSessionId + WTSQueryUserToken
// + DuplicateTokenEx + SetThreadToken + RevertToSelf + CreateProcessAsUserW.
inline TokenOps makeActiveConsoleTokenOps() {
    TokenOps ops;
    ops.acquireImpersonationToken = [](TokenOps::TokenHandle& out) -> UserContextStatus {
        out = TokenOps::kInvalidToken;
        const DWORD session = WTSGetActiveConsoleSessionId();
        if (session == 0xFFFFFFFFu) return UserContextStatus::NoActiveUser;
        HANDLE primary = nullptr;
        if (!WTSQueryUserToken(session, &primary) || !primary) return UserContextStatus::NoActiveUser;
        HANDLE imp = nullptr;
        const BOOL dup = DuplicateTokenEx(primary, TOKEN_QUERY | TOKEN_IMPERSONATE | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY,
                                          nullptr, SecurityImpersonation, TokenImpersonation, &imp);
        CloseHandle(primary);
        if (!dup || !imp) return UserContextStatus::ImpersonateFailed;
        out = reinterpret_cast<TokenOps::TokenHandle>(imp);
        return UserContextStatus::Ok;
    };
    ops.isDisallowedAccount = [](TokenOps::TokenHandle h) -> bool {
        return isDisallowedTokenAccount(reinterpret_cast<HANDLE>(h));
    };
    ops.impersonate = [](TokenOps::TokenHandle h) -> bool {
        return SetThreadToken(nullptr, reinterpret_cast<HANDLE>(h)) != FALSE;
    };
    ops.verifyImpersonation = []() -> bool {
        HANDLE check = nullptr;
        if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &check)) return false;
        SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
        DWORD len = sizeof(level);
        const BOOL ok = GetTokenInformation(check, TokenImpersonationLevel, &level, len, &len);
        CloseHandle(check);
        return ok && level >= SecurityImpersonation;
    };
    ops.revert = []() -> bool { return RevertToSelf() != FALSE; };
    ops.onRevertFailed = []() { TerminateProcess(GetCurrentProcess(), 0xDEAD0001u); };
    ops.closeToken = [](TokenOps::TokenHandle h) {
        if (h != TokenOps::kInvalidToken) CloseHandle(reinterpret_cast<HANDLE>(h));
    };
    ops.resolvePathsWithToken = [](TokenOps::TokenHandle h, UserPaths& out) -> UserContextStatus {
        return resolvePathsForToken(reinterpret_cast<HANDLE>(h), out);
    };
    ops.openFolderWithToken = [](TokenOps::TokenHandle h, const std::wstring& folder) -> UserContextStatus {
        if (!isSafeFolderPathForExplorer(folder)) return UserContextStatus::LaunchFailed;
        HANDLE imp = reinterpret_cast<HANDLE>(h);
        HANDLE primary = nullptr;
        if (!DuplicateTokenEx(imp, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation, TokenPrimary, &primary) || !primary)
            return UserContextStatus::ImpersonateFailed;
        LPVOID env = nullptr;
        const BOOL hasEnv = CreateEnvironmentBlock(&env, primary, FALSE);
        wchar_t winDir[MAX_PATH]{};
        const UINT n = GetWindowsDirectoryW(winDir, MAX_PATH);
        std::wstring explorer = (n > 0 && n < MAX_PATH) ? (std::wstring(winDir) + L"\\explorer.exe") : L"explorer.exe";
        std::wstring cmd = L"\"" + explorer + L"\" \"" + folder + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessAsUserW(primary, explorer.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                             CREATE_UNICODE_ENVIRONMENT, hasEnv ? env : nullptr, nullptr, &si, &pi);
        if (ok) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        if (hasEnv && env) DestroyEnvironmentBlock(env);
        CloseHandle(primary);
        return ok ? UserContextStatus::Ok : UserContextStatus::LaunchFailed;
    };
    return ops;
}

}  // namespace win
#endif

}  // namespace jlh
