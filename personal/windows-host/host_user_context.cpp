#include "host_user_context.hpp"

#include <aclapi.h>

#include <vector>

namespace jlh {

SelfContext::~SelfContext() {
    if (token_) CloseHandle(token_);
}

std::wstring SelfContext::knownFolder(const KNOWNFOLDERID& id) {
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &p)) && p) out = p;
    if (p) CoTaskMemFree(p);
    return out;
}

HANDLE SelfContext::userToken() {
    std::lock_guard<std::mutex> g(m_);
    if (tried_) return token_;
    tried_ = true;
    HANDLE self = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &self)) return nullptr;
    TOKEN_ELEVATION_TYPE type = TokenElevationTypeDefault;
    DWORD got = 0;
    GetTokenInformation(self, TokenElevationType, &type, sizeof(type), &got);
    if (type == TokenElevationTypeFull) {
        // Elevated through UAC: the user's own token is the linked one. A
        // process without SeTcbPrivilege gets it as an identification
        // token, which is all AccessCheck needs.
        TOKEN_LINKED_TOKEN linked{};
        if (GetTokenInformation(self, TokenLinkedToken, &linked, sizeof(linked), &got) && linked.LinkedToken) {
            token_ = linked.LinkedToken;
            kind_ = "linked";
        }
    } else {
        HANDLE dup = nullptr;
        if (DuplicateToken(self, SecurityIdentification, &dup)) {
            token_ = dup;
            kind_ = "own";
        }
    }
    CloseHandle(self);
    return token_;
}

const char* SelfContext::tokenKind() {
    userToken();
    std::lock_guard<std::mutex> g(m_);
    return kind_;
}

bool SelfContext::may(HANDLE h, ACCESS_MASK want) {
    HANDLE token = userToken();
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
