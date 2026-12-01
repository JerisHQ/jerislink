#pragma once

// H5: the one place the host's file work runs "as the user".
//
// Every file action of a clipboard paste, an Explorer copy served to the
// viewer and a Send to (host_files_win.cpp) runs inside UserContext::run, the
// user's folders come from UserContext::knownFolder, and UserContext::may
// decides whether the user, not the host, may read a file or write into a
// folder. Until H7 the host runs in the user's own session, started by hand
// with admin rights (design doc, "H1-H6"), so the only context is
// SelfContext: this process, with `may` asked of the user's own unelevated
// token (the elevated token's linked token). H7 (service, desktop switching)
// puts an impersonating context here and nothing else changes.
//
// Why `may`: the host is elevated, so without it a program of the user's
// running unelevated could make the host read a file only administrators
// may read (a Send to request, a CF_HDROP it put on the clipboard) and send
// it to the viewer, or point the user's Downloads or LocalAppData (both are
// set per user, in HKCU) at a folder only administrators may write into.
//
// What SelfContext still does not give, and H7 must (README, "H5 limits"):
// files the host writes belong to the elevated token's owner
// (Administrators; the folder's ACL is inherited, so the user keeps full
// access), and the reads themselves run with the host's token once `may`
// said yes. The link and reparse point rules (host_fs_win.hpp) hold either
// way.

#include <windows.h>
#include <shlobj.h>

#include <functional>
#include <mutex>
#include <string>

namespace jlh {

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
    // The user's own token is granted all of `want` on the object `h` is
    // open on (h needs READ_CONTROL). False when that cannot be told.
    virtual bool may(HANDLE h, ACCESS_MASK want) = 0;
};

// This process as it is (H1-H6: the user's session, started by hand).
class SelfContext final : public UserContext {
public:
    SelfContext() = default;
    ~SelfContext() override;
    SelfContext(const SelfContext&) = delete;
    SelfContext& operator=(const SelfContext&) = delete;

    const char* name() const override { return "self"; }
    bool run(const std::function<void()>& f) override {
        f();
        return true;
    }
    std::wstring knownFolder(const KNOWNFOLDERID& id) override;
    bool may(HANDLE h, ACCESS_MASK want) override;

    // Which token `may` asks: "linked" (elevated, the user's unelevated
    // token), "own" (not elevated, or UAC off), "none" (could not get one).
    const char* tokenKind();

private:
    HANDLE userToken();
    std::mutex m_;
    bool tried_ = false;
    HANDLE token_ = nullptr;  // an identification token, for AccessCheck
    const char* kind_ = "none";
};

}  // namespace jlh
