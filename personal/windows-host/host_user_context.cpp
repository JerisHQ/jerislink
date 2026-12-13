#include "host_user_context.hpp"

#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <cstring>
#include <vector>

namespace jlh {

namespace {

struct TokenHandle {
    HANDLE h = nullptr;
    ~TokenHandle() {
        if (h) CloseHandle(h);
    }
};

std::vector<uint8_t> tokenInfo(HANDLE token, TOKEN_INFORMATION_CLASS cls) {
    DWORD size = 0;
    GetTokenInformation(token, cls, nullptr, 0, &size);
    if (size == 0) return {};
    std::vector<uint8_t> buf(size);
    if (!GetTokenInformation(token, cls, buf.data(), size, &size)) return {};
    return buf;
}

// The groups Windows makes deny-only in an administrator's unelevated
// token: BUILTIN Administrators, Power Users, Account, Server, Print,
// Backup, Network Configuration and Cryptographic Operators, Pre-Windows
// 2000 access; "local account and member of Administrators" (S-1-5-114);
// and the domain's admin groups (Domain Admins, Schema, Enterprise and
// Policy Admins, Cert Publishers, Domain Controllers, read-only DCs).
bool adminGroup(PSID sid) {
    if (!sid || !IsValidSid(sid)) return false;
    const SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    if (std::memcmp(GetSidIdentifierAuthority(sid), &nt, sizeof(nt)) != 0) return false;
    const DWORD n = *GetSidSubAuthorityCount(sid);
    if (n == 0) return false;
    const DWORD first = *GetSidSubAuthority(sid, 0), last = *GetSidSubAuthority(sid, n - 1);
    if (n == 1) return first == 114;
    if (n == 2 && first == 32) {   // BUILTIN
        for (DWORD rid : {544u, 547u, 548u, 549u, 550u, 551u, 554u, 556u, 569u})
            if (last == rid) return true;
        return false;
    }
    if (n == 5 && first == 21) {   // a domain's groups
        for (DWORD rid : {498u, 512u, 516u, 517u, 518u, 519u, 520u, 521u})
            if (last == rid) return true;
    }
    return false;
}

// The calling thread's impersonation, swapped for another and put back.
class ThreadTokenSwap {
public:
    ThreadTokenSwap() = default;
    ThreadTokenSwap(const ThreadTokenSwap&) = delete;
    ThreadTokenSwap& operator=(const ThreadTokenSwap&) = delete;
    // nullptr: run as the process.
    bool to(HANDLE token) {
        HANDLE cur = nullptr;
        if (OpenThreadToken(GetCurrentThread(), TOKEN_IMPERSONATE, TRUE, &cur)) {
            prev_ = cur;
        } else if (GetLastError() != ERROR_NO_TOKEN) {
            return false;
        }
        if (!SetThreadToken(nullptr, token)) return false;
        armed_ = true;
        return true;
    }
    ~ThreadTokenSwap() {
        if (armed_) SetThreadToken(nullptr, prev_);
        if (prev_) CloseHandle(prev_);
    }

private:
    HANDLE prev_ = nullptr;
    bool armed_ = false;
};

thread_local const UserContext* tActive = nullptr;

struct Active {
    explicit Active(const UserContext* c) : before(tActive) { tActive = c; }
    ~Active() { tActive = before; }
    const UserContext* before;
};

// The user's own rights as an impersonation token, made from `source`
// (the header: SelfContext, SessionContext). `linked`: the source's
// unelevated linked token (an elevated host), nullptr when not split.
// nullptr, and `failure` says why, when it cannot be made.
HANDLE restrictedToken(HANDLE source, HANDLE linked, std::string& failure) {
    const auto fail = [&failure](const char* step) -> HANDLE {
        const DWORD e = GetLastError();
        failure = std::string(step) + " err=" + std::to_string(e);
        return nullptr;
    };
    DWORD got = 0;
    // Groups: deny-only what the linked token has deny-only or lacks, and
    // the admin groups.
    std::vector<uint8_t> mine = tokenInfo(source, TokenGroups);
    std::vector<uint8_t> theirs = linked ? tokenInfo(linked, TokenGroups) : std::vector<uint8_t>();
    if (mine.empty() || (linked && theirs.empty())) return fail("groups");
    const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(mine.data());
    const auto* linkedGroups = theirs.empty() ? nullptr : reinterpret_cast<const TOKEN_GROUPS*>(theirs.data());
    std::vector<SID_AND_ATTRIBUTES> disable;
    for (DWORD i = 0; i < groups->GroupCount; ++i) {
        const SID_AND_ATTRIBUTES& g = groups->Groups[i];
        if (g.Attributes & (SE_GROUP_INTEGRITY | SE_GROUP_USE_FOR_DENY_ONLY)) continue;
        bool off = adminGroup(g.Sid);
        if (!off && linkedGroups) {
            off = true;
            for (DWORD j = 0; j < linkedGroups->GroupCount; ++j) {
                const SID_AND_ATTRIBUTES& l = linkedGroups->Groups[j];
                if (EqualSid(l.Sid, g.Sid)) {
                    off = (l.Attributes & SE_GROUP_USE_FOR_DENY_ONLY) != 0;
                    break;
                }
            }
        }
        if (off) disable.push_back(SID_AND_ATTRIBUTES{g.Sid, 0});
    }
    TokenHandle restricted;
    // DISABLE_MAX_PRIVILEGE: every privilege but SeChangeNotifyPrivilege goes.
    if (!CreateRestrictedToken(source, DISABLE_MAX_PRIVILEGE, DWORD(disable.size()), disable.empty() ? nullptr : disable.data(),
                               0, nullptr, 0, nullptr, &restricted.h))
        return fail("restrict");

    // Integrity level: the linked token's, else Medium.
    std::vector<uint8_t> label = linked ? tokenInfo(linked, TokenIntegrityLevel) : std::vector<uint8_t>();
    PSID medium = nullptr;
    SID_IDENTIFIER_AUTHORITY mandatory = SECURITY_MANDATORY_LABEL_AUTHORITY;
    if (!AllocateAndInitializeSid(&mandatory, 1, SECURITY_MANDATORY_MEDIUM_RID, 0, 0, 0, 0, 0, 0, 0, &medium))
        return fail("medium_sid");
    TOKEN_MANDATORY_LABEL tml{};
    tml.Label.Sid = label.empty() ? medium : reinterpret_cast<TOKEN_MANDATORY_LABEL*>(label.data())->Label.Sid;
    tml.Label.Attributes = SE_GROUP_INTEGRITY;
    const BOOL labelled = SetTokenInformation(restricted.h, TokenIntegrityLevel, &tml,
                                              DWORD(sizeof(tml) + GetLengthSid(tml.Label.Sid)));
    FreeSid(medium);
    if (!labelled) return fail("integrity_level");

    // Owner of what it makes: the user.
    std::vector<uint8_t> user = tokenInfo(source, TokenUser);
    if (user.empty()) return fail("token_user");
    TOKEN_OWNER owner{reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid};
    if (!SetTokenInformation(restricted.h, TokenOwner, &owner, sizeof(owner))) return fail("owner");

    // Default DACL: the linked token's, else the user and SYSTEM.
    std::vector<uint8_t> dacl = linked ? tokenInfo(linked, TokenDefaultDacl) : std::vector<uint8_t>();
    if (!dacl.empty()) {
        SetTokenInformation(restricted.h, TokenDefaultDacl, dacl.data(), DWORD(dacl.size()));
    } else {
        LPWSTR sidText = nullptr;
        if (ConvertSidToStringSidW(owner.Owner, &sidText) && sidText) {
            const std::wstring sddl = L"D:(A;;GA;;;" + std::wstring(sidText) + L")(A;;GA;;;SY)";
            LocalFree(sidText);
            PSECURITY_DESCRIPTOR sd = nullptr;
            if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
                BOOL present = FALSE, defaulted = FALSE;
                PACL acl = nullptr;
                if (GetSecurityDescriptorDacl(sd, &present, &acl, &defaulted) && present && acl) {
                    TOKEN_DEFAULT_DACL d{acl};
                    SetTokenInformation(restricted.h, TokenDefaultDacl, &d, sizeof(d));
                }
                LocalFree(sd);
            }
        }
    }

    HANDLE imp = nullptr;
    if (!DuplicateTokenEx(restricted.h, TOKEN_IMPERSONATE | TOKEN_QUERY | TOKEN_DUPLICATE, nullptr, SecurityImpersonation,
                          TokenImpersonation, &imp))
        return fail("duplicate_impersonation");
    // It must impersonate at full level (Windows silently drops to
    // identification when it may not): try it once here.
    bool full = false;
    {
        ThreadTokenSwap swap;
        if (swap.to(imp)) {
            TokenHandle t;
            SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
            full = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &t.h) &&
                   GetTokenInformation(t.h, TokenImpersonationLevel, &level, sizeof(level), &got) &&
                   level == SecurityImpersonation;
        }
    }
    if (!full) {
        CloseHandle(imp);
        return fail("impersonation_level");
    }
    return imp;
}

// AccessCheck of `token` for `want` on the file `h` is open on.
bool accessCheck(HANDLE token, HANDLE h, ACCESS_MASK want) {
    if (!token || !h) return false;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const SECURITY_INFORMATION what =
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION;
    if (GetSecurityInfo(h, SE_FILE_OBJECT, what, nullptr, nullptr, nullptr, nullptr, &sd) != ERROR_SUCCESS || !sd)
        return false;
    GENERIC_MAPPING map{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    DWORD desired = want;
    MapGenericMask(&desired, &map);
    std::vector<uint8_t> privs(sizeof(PRIVILEGE_SET) + 8 * sizeof(LUID_AND_ATTRIBUTES));
    DWORD privLen = DWORD(privs.size());
    DWORD granted = 0;
    BOOL status = FALSE;
    const BOOL ok = AccessCheck(sd, token, desired, &map, reinterpret_cast<PPRIVILEGE_SET>(privs.data()), &privLen,
                                &granted, &status);
    LocalFree(sd);
    return ok && status && (granted & desired) == desired;
}

// Runs `f` on this thread impersonating `token` (inside `ctx`).
bool runAs(const UserContext* ctx, HANDLE token, const std::function<void()>& f) {
    ThreadTokenSwap swap;
    if (!swap.to(token)) return false;
    Active active(ctx);
    f();
    return true;
}

std::wstring sidText(PSID sid) {
    LPWSTR s = nullptr;
    if (!sid || !IsValidSid(sid) || !ConvertSidToStringSidW(sid, &s) || !s) return {};
    std::wstring out = s;
    LocalFree(s);
    return out;
}

uint64_t logonId(HANDLE token) {
    TOKEN_STATISTICS st{};
    DWORD got = 0;
    if (!GetTokenInformation(token, TokenStatistics, &st, sizeof(st), &got)) return 0;
    return (uint64_t(uint32_t(st.AuthenticationId.HighPart)) << 32) | st.AuthenticationId.LowPart;
}

}  // namespace

bool isAdminGroup(PSID sid) { return adminGroup(sid); }

// ---- SelfContext

SelfContext::~SelfContext() {
    if (impersonate_) CloseHandle(impersonate_);
}

std::wstring SelfContext::knownFolder(const KNOWNFOLDERID& id) {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p)) && p) out = p;
    if (p) CoTaskMemFree(p);
    return out;
}

void SelfContext::build() {
    tried_ = true;
    const auto fail = [this](const char* step) {
        const DWORD e = GetLastError();
        failure_ = std::string(step) + " err=" + std::to_string(e);
    };
    TokenHandle self;
    // TOKEN_ADJUST_DEFAULT: the restricted token's handle has the same access
    // as this one, and its integrity level, owner and default DACL are set
    // in restrictedToken.
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ADJUST_DEFAULT, &self.h))
        return fail("open_process_token");
    TOKEN_ELEVATION_TYPE type = TokenElevationTypeDefault;
    DWORD got = 0;
    if (!GetTokenInformation(self.h, TokenElevationType, &type, sizeof(type), &got)) return fail("elevation_type");
    TokenHandle linked;
    if (type == TokenElevationTypeFull) {
        TOKEN_LINKED_TOKEN lt{};
        if (GetTokenInformation(self.h, TokenLinkedToken, &lt, sizeof(lt), &got)) linked.h = lt.LinkedToken;
        if (!linked.h) return fail("linked_token");   // elevated, but the user's own token cannot be seen
    }
    // Not split (no linked token: UAC off, the built-in Administrator, or
    // not elevated): the same is made from the host's own token, never the
    // host's token itself.
    impersonate_ = restrictedToken(self.h, linked.h, failure_);
    if (impersonate_) kind_ = linked.h ? "linked" : "filtered";
}

const char* SelfContext::tokenKind() {
    std::lock_guard<std::mutex> g(m_);
    if (!tried_) build();
    return kind_;
}

std::string SelfContext::failure() {
    std::lock_guard<std::mutex> g(m_);
    if (!tried_) build();
    return failure_;
}

bool SelfContext::run(const std::function<void()>& f) {
    if (tActive == this) {   // already inside this context on this thread
        f();
        return true;
    }
    HANDLE token = nullptr;
    {
        std::lock_guard<std::mutex> g(m_);
        if (!tried_) build();
        if (!impersonate_) return false;   // none: never run as the process
        token = impersonate_;
    }
    return runAs(this, token, f);
}

bool SelfContext::may(HANDLE h, ACCESS_MASK want) {
    HANDLE token = nullptr;
    {
        std::lock_guard<std::mutex> g(m_);
        if (!tried_) build();
        token = impersonate_;
    }
    return accessCheck(token, h, want);
}

bool SelfContext::isUser(PSID sid) {
    TokenHandle t;
    if (!sid || !IsValidSid(sid) || !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t.h)) return false;
    std::vector<uint8_t> user = tokenInfo(t.h, TokenUser);
    if (user.empty()) return false;
    return EqualSid(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, sid) != FALSE;
}

std::wstring SelfContext::userSid() {
    TokenHandle t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t.h)) return {};
    std::vector<uint8_t> user = tokenInfo(t.h, TokenUser);
    return user.empty() ? std::wstring() : sidText(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid);
}

// ---- SessionContext

SessionContext::~SessionContext() {
    if (impersonate_) CloseHandle(impersonate_);
    if (user_) CloseHandle(user_);
}

void SessionContext::build() {
    tried_ = true;
    TokenHandle user;
    // SeTcbPrivilege: the agent runs as SYSTEM. ERROR_NO_TOKEN: nobody is
    // logged on there.
    if (!WTSQueryUserToken(session_, &user.h)) {
        failure_ = "no_user err=" + std::to_string(GetLastError());
        return;
    }
    const uint64_t logon = logonId(user.h);
    std::vector<uint8_t> sid = tokenInfo(user.h, TokenUser);
    if (logon == 0 || sid.empty()) {
        failure_ = "token_user err=" + std::to_string(GetLastError());
        return;
    }
    HANDLE imp = restrictedToken(user.h, nullptr, failure_);
    if (!imp) return;
    impersonate_ = imp;
    user_ = user.h;
    user.h = nullptr;
    logon_ = logon;
    sid_ = std::move(sid);
}

bool SessionContext::current() {
    // As the agent itself: may() and the rest are also called inside run(),
    // where the user's token holds no SeTcbPrivilege for WTSQueryUserToken.
    ThreadTokenSwap self;
    if (!self.to(nullptr)) return false;
    TokenHandle now;
    if (!WTSQueryUserToken(session_, &now.h)) return false;
    return logonId(now.h) == logon_;
}

const char* SessionContext::tokenKind() {
    std::lock_guard<std::mutex> g(m_);
    if (!tried_) build();
    return impersonate_ ? "session" : "none";
}

std::string SessionContext::failure() {
    std::lock_guard<std::mutex> g(m_);
    if (!tried_) build();
    return failure_;
}

bool SessionContext::run(const std::function<void()>& f) {
    if (tActive == this) {
        f();
        return true;
    }
    HANDLE token = nullptr;
    {
        std::lock_guard<std::mutex> g(m_);
        if (!tried_) build();
        if (!impersonate_ || !current()) return false;
        token = impersonate_;
    }
    return runAs(this, token, f);
}

bool SessionContext::may(HANDLE h, ACCESS_MASK want) {
    HANDLE token = nullptr;
    {
        std::lock_guard<std::mutex> g(m_);
        if (!tried_) build();
        if (!impersonate_ || !current()) return false;
        token = impersonate_;
    }
    return accessCheck(token, h, want);
}

std::wstring SessionContext::knownFolder(const KNOWNFOLDERID& id) {
    std::lock_guard<std::mutex> g(m_);
    if (!tried_) build();
    if (!user_ || !current()) return {};
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, user_, &p)) && p) out = p;
    if (p) CoTaskMemFree(p);
    return out;
}

bool SessionContext::isUser(PSID sid) {
    std::lock_guard<std::mutex> g(m_);
    if (!tried_) build();
    if (sid_.empty() || !sid || !IsValidSid(sid) || !current()) return false;
    return EqualSid(reinterpret_cast<TOKEN_USER*>(sid_.data())->User.Sid, sid) != FALSE;
}

std::wstring SessionContext::userSid() {
    std::lock_guard<std::mutex> g(m_);
    if (!tried_) build();
    if (sid_.empty() || !current()) return {};
    return sidText(reinterpret_cast<TOKEN_USER*>(sid_.data())->User.Sid);
}

// Review of #102 (item 5): the agent runs as SYSTEM, so the shell COM path
// (exploreAsUser) would be SYSTEM's, not the user's. Instead it starts
// Explorer with the user's own restricted token (the one run() uses, made
// primary) on the user's desktop. With the user's shell running, that
// Explorer hands the folder to it and ends. Nothing runs elevated or as
// SYSTEM, and the agent never activates a shell COM object.
const char* SessionContext::startExplorer(const std::wstring& folder, HANDLE& process, HANDLE& thread,
                                          DWORD& err) {
    process = nullptr;
    thread = nullptr;
    err = 0;
    // One quoted argument: no quote inside it, and no trailing backslash
    // (it would escape the closing quote).
    if (folder.size() < 3 || folder.find(L'"') != std::wstring::npos || folder.find(L'\0') != std::wstring::npos ||
        folder.back() == L'\\') {
        err = ERROR_INVALID_PARAMETER;
        return "path";
    }
    TokenHandle primary;
    void* env = nullptr;
    {
        std::lock_guard<std::mutex> g(m_);
        if (!tried_) build();
        if (!impersonate_ || !user_ || !current()) {
            err = ERROR_NO_TOKEN;
            return "user";
        }
        if (!DuplicateTokenEx(impersonate_, TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT,
                              nullptr, SecurityImpersonation, TokenPrimary, &primary.h)) {
            err = GetLastError();
            return "token";
        }
        // The user's own variables (USERPROFILE, TEMP, ...), not SYSTEM's.
        if (!CreateEnvironmentBlock(&env, user_, FALSE)) {
            err = GetLastError();
            return "environment";
        }
    }
    wchar_t win[MAX_PATH] = {};
    const UINT n = GetSystemWindowsDirectoryW(win, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        err = n == 0 ? GetLastError() : ERROR_BUFFER_OVERFLOW;
        DestroyEnvironmentBlock(env);
        return "windows_dir";
    }
    const std::wstring dir(win, n);
    const std::wstring exe = dir + L"\\explorer.exe";
    std::wstring cmd = L"\"" + exe + L"\" \"" + folder + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    wchar_t desktop[] = L"winsta0\\default";
    si.lpDesktop = desktop;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_SHOWNORMAL;
    PROCESS_INFORMATION pi{};
    const BOOL made = CreateProcessAsUserW(primary.h, exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                           CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED, env, dir.c_str(), &si, &pi);
    err = made ? 0 : GetLastError();
    DestroyEnvironmentBlock(env);
    if (!made) return "create_process";
    process = pi.hProcess;
    thread = pi.hThread;
    return nullptr;
}

}  // namespace jlh
