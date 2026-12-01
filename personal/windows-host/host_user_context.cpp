#include "host_user_context.hpp"

#include <aclapi.h>
#include <sddl.h>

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

thread_local const SelfContext* tActive = nullptr;

struct Active {
    explicit Active(const SelfContext* c) : before(tActive) { tActive = c; }
    ~Active() { tActive = before; }
    const SelfContext* before;
};

}  // namespace

SelfContext::~SelfContext() {
    if (impersonate_) CloseHandle(impersonate_);
    if (check_) CloseHandle(check_);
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
    // Why the token could not be made (kind "none"), for the log.
    const auto fail = [this](const char* step) {
        const DWORD e = GetLastError();
        failure_ = std::string(step) + " err=" + std::to_string(e);
    };
    TokenHandle self;
    // TOKEN_ADJUST_DEFAULT: the restricted token's handle has the same access
    // as this one, and its integrity level, owner and default DACL are set
    // below.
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
    if (!linked.h && filter_ != Filter::Force) {
        // Not split: the host's own token is the user's.
        if (DuplicateToken(self.h, SecurityIdentification, &check_)) kind_ = "own";
        else fail("duplicate_own");
        return;
    }

    // Groups: deny-only what the linked token has deny-only or lacks, and
    // the admin groups.
    std::vector<uint8_t> mine = tokenInfo(self.h, TokenGroups);
    std::vector<uint8_t> theirs = linked.h ? tokenInfo(linked.h, TokenGroups) : std::vector<uint8_t>();
    if (mine.empty() || (linked.h && theirs.empty())) return fail("groups");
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
    if (!CreateRestrictedToken(self.h, DISABLE_MAX_PRIVILEGE, DWORD(disable.size()), disable.empty() ? nullptr : disable.data(),
                               0, nullptr, 0, nullptr, &restricted.h))
        return fail("restrict");

    // Integrity level: the linked token's, else Medium.
    std::vector<uint8_t> label = linked.h ? tokenInfo(linked.h, TokenIntegrityLevel) : std::vector<uint8_t>();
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
    std::vector<uint8_t> user = tokenInfo(self.h, TokenUser);
    if (user.empty()) return fail("token_user");
    TOKEN_OWNER owner{reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid};
    if (!SetTokenInformation(restricted.h, TokenOwner, &owner, sizeof(owner))) return fail("owner");

    // Default DACL: the linked token's, else the user and SYSTEM.
    std::vector<uint8_t> dacl = linked.h ? tokenInfo(linked.h, TokenDefaultDacl) : std::vector<uint8_t>();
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
    impersonate_ = imp;
    kind_ = linked.h ? "linked" : "filtered";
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
        if (!impersonate_ && !check_) return false;   // none
        token = impersonate_;                           // nullptr for "own": run as the process
    }
    ThreadTokenSwap swap;
    if (!swap.to(token)) return false;
    Active active(this);
    f();
    return true;
}

bool SelfContext::may(HANDLE h, ACCESS_MASK want) {
    HANDLE token = nullptr;
    {
        std::lock_guard<std::mutex> g(m_);
        if (!tried_) build();
        token = impersonate_ ? impersonate_ : check_;
    }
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

}  // namespace jlh
