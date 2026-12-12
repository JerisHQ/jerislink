#pragma once

// H5: the one place the host's file work runs "as the user".
//
// Every file action of a clipboard paste, an Explorer copy served to the
// viewer and a Send to (host_files_win.cpp) runs inside UserContext::run,
// the user's folders come from UserContext::knownFolder, and
// UserContext::may asks whether the user may read a file or write into a
// folder. Until H7 the host runs in the user's own session, started by hand
// with admin rights (design doc, "H1-H6"), so the only context is
// SelfContext. H7 (service, desktop switching) puts a context for the
// session's user here and nothing else changes.
//
// Why: the host is elevated, so with its own token a program of the user's
// running unelevated could make the host read a file only administrators
// may read (a Send to request, a CF_HDROP it put on the clipboard) and send
// it to the viewer, or write and delete where only administrators may (a
// folder planted below Downloads or LocalAppData, both set per user, in
// HKCU).
//
// SelfContext::run impersonates, on the calling thread, a token with the
// user's own unelevated rights, made from the host's token:
//   - Elevated through UAC ("linked"): every group that the user's linked
//     (unelevated) token has deny-only or not at all, and the well-known
//     admin groups, become deny-only; every privilege but
//     SeChangeNotifyPrivilege goes; the integrity level, owner and default
//     DACL become the linked token's (Medium; the user; the user's).
//     Windows hands the linked token itself to a process without
//     SeTcbPrivilege only as an identification token, which cannot be
//     impersonated for file access, so this is made instead.
//   - Not split ("filtered"): UAC off, or the built-in Administrator
//     (RID 500) with admin approval mode off, as win01's test account, so
//     the host's elevated token has no linked token; or the host is not
//     elevated. The same is made from the host's own token without a linked
//     one: the admin groups deny-only, every privilege but
//     SeChangeNotifyPrivilege gone, Medium, owner the user, default DACL
//     the user and SYSTEM. The host's own token is never used for file work.
// Every file the host opens, makes, renames or deletes inside run() is then
// checked against the user's rights, and what it makes belongs to the
// user. If the token cannot be made or impersonated, run() returns false
// and does nothing and may() says no: file work fails rather than run with
// the host's token.

#include <windows.h>
#include <shlobj.h>

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace jlh {

// One of the well-known admin groups the user context makes deny-only
// (BUILTIN Administrators and the other BUILTIN operator groups,
// S-1-5-114, a domain's admin groups).
bool isAdminGroup(PSID sid);

class UserContext {
public:
    virtual ~UserContext() = default;
    // Short name for logs ("self").
    virtual const char* name() const = 0;
    // Runs `f` as the user. False when the context could not be entered
    // (f did not run).
    virtual bool run(const std::function<void()>& f) = 0;
    // The user's known folder (Downloads, LocalAppData), "" if unknown.
    virtual std::wstring knownFolder(const KNOWNFOLDERID& id) = 0;
    // The user's token is granted all of `want` on the object `h` is open
    // on (h needs READ_CONTROL). False when that cannot be told.
    virtual bool may(HANDLE h, ACCESS_MASK want) = 0;
    // H7a: `sid` is this context's user (false when there is none).
    virtual bool isUser(PSID sid) = 0;
    // That user's SID as text ("S-1-5-21-..."), "" when there is none.
    virtual std::wstring userSid() = 0;
    // H7a: whether a folder is shown by startExplorer (the agent: it runs
    // as SYSTEM, whose COM calls do not reach the user's own Explorer) or
    // by asking the user's running Explorer (false: the host runs in the
    // user's own logon, host_files_win.cpp exploreAsUser).
    virtual bool startsExplorer() const { return false; }
    // Starts %SystemRoot%\explorer.exe "<folder>" as this context's user,
    // unelevated, on winsta0\default, suspended: nothing of it runs until
    // `thread` (its first thread) is resumed. nullptr when it was made
    // (`process` and `thread` get its handles, to close; the caller resumes
    // the thread, or ends the process); else the failing step, `err` its
    // Win32 error.
    virtual const char* startExplorer(const std::wstring& folder, HANDLE& process, HANDLE& thread, DWORD& err) {
        (void)folder;
        process = nullptr;
        thread = nullptr;
        err = ERROR_NOT_SUPPORTED;
        return "not_supported";
    }
};

// This process (H1-H6: the user's session, started by hand), run with the
// user's own unelevated rights.
class SelfContext final : public UserContext {
public:
    SelfContext() = default;
    ~SelfContext() override;
    SelfContext(const SelfContext&) = delete;
    SelfContext& operator=(const SelfContext&) = delete;

    const char* name() const override { return "self"; }
    bool run(const std::function<void()>& f) override;
    std::wstring knownFolder(const KNOWNFOLDERID& id) override;
    bool may(HANDLE h, ACCESS_MASK want) override;
    bool isUser(PSID sid) override;
    std::wstring userSid() override;

    // Which token run() and may() use: "linked" (elevated through UAC, the
    // user's rights as above), "filtered" (not split, made from the host's
    // own token as above), "none" (could not be made: run() and may()
    // fail).
    const char* tokenKind();
    // For kind "none": the step that failed and its Win32 error
    // ("restrict err=5"); "" otherwise.
    std::string failure();

private:
    void build();
    std::mutex m_;
    bool tried_ = false;
    HANDLE impersonate_ = nullptr;  // what run() impersonates and may() asks (AccessCheck)
    const char* kind_ = "none";
    std::string failure_;
};

// H7a: the agent the service starts (host_service.hpp) runs as SYSTEM in
// the console session; its file work runs as the user logged on there.
// The user's token comes from WTSQueryUserToken(session) once, at first
// use, and is made into the same restricted token as SelfContext's "not
// split" case (admin groups deny-only, every privilege but
// SeChangeNotifyPrivilege gone, Medium, owner the user, default DACL the
// user and SYSTEM); the token from WTSQueryUserToken is the user's
// unelevated one already. Every run(), may(), isUser() and knownFolder()
// asks Windows again who is logged on there: no one, or another logon than
// the one the token is of, and it fails (the service starts a new agent
// for the new logon). No user logged on (the sign-in screen): kind "none",
// all file work fails.
class SessionContext final : public UserContext {
public:
    explicit SessionContext(DWORD session) : session_(session) {}
    ~SessionContext() override;
    SessionContext(const SessionContext&) = delete;
    SessionContext& operator=(const SessionContext&) = delete;

    const char* name() const override { return "session"; }
    bool run(const std::function<void()>& f) override;
    std::wstring knownFolder(const KNOWNFOLDERID& id) override;
    bool may(HANDLE h, ACCESS_MASK want) override;
    bool isUser(PSID sid) override;
    std::wstring userSid() override;
    // The restricted token below as a primary token (admin groups
    // deny-only, no privilege but SeChangeNotifyPrivilege, Medium), with
    // the user's own environment.
    bool startsExplorer() const override { return true; }
    const char* startExplorer(const std::wstring& folder, HANDLE& process, HANDLE& thread, DWORD& err) override;

    // "session" (the user's token was made), "none" (no user, or it could
    // not be made: everything fails).
    const char* tokenKind();
    // For "none": why ("no_user err=1008", "restrict err=5"); "" otherwise.
    std::string failure();
    DWORD session() const { return session_; }

private:
    void build();
    // The logon the token is of is still the one logged on in session_.
    bool current();
    std::mutex m_;
    const DWORD session_;
    bool tried_ = false;
    HANDLE user_ = nullptr;         // WTSQueryUserToken's primary token (knownFolder)
    HANDLE impersonate_ = nullptr;  // the restricted one run() and may() use
    uint64_t logon_ = 0;            // its logon id
    std::vector<uint8_t> sid_;      // its user SID
    std::string failure_;
};

}  // namespace jlh
