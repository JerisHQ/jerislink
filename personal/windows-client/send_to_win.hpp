#pragma once

// F5a Win32 side of Send to JerisLink (send_to.hpp has the rules and texts).
//
// Server: the viewer owns one named pipe per user, logon session and build
// (the Store build's name adds its package family, see pipeName()),
// created as the first instance (nobody can sit on the name before it, and
// a second viewer cannot take it over), message mode, local clients only,
// DACL = this user only. One client at a time; every read, write and wait is
// bounded so a stuck client cannot hold the viewer.
//
// Client: "Jerislink.exe --send-to" connects with identification-level
// impersonation only, checks the server process belongs to the same user
// and session, sends the paths and reads one reply.
//
// ServerOptions lets JerisLink Host (elevated, H5) set the pipe's owner to
// Administrators and check each client (user and session) before a request
// is decoded; the viewer uses neither.

#include "send_to.hpp"

#include <windows.h>

#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace jl::sendto {

// This process's user SID ("S-1-5-21-...") and the pipe name for its user,
// logon session and build (pipeName() with the package family for the Store
// build); "" when the token or the package cannot be read.
std::wstring currentUserSid();
std::wstring currentPipeName();

// The package family name of this process: "" for the installer build (no
// package identity). false when the process has a package but its family
// name cannot be read.
bool currentPackageFamily(std::wstring& family);

// What a client opens the pipe with, and all a ServerOptions::clientSid
// user is granted (review of #102, item 2): read and write the messages,
// set message mode (FILE_WRITE_ATTRIBUTES), read the pipe's owner and
// server (READ_CONTROL, FILE_READ_ATTRIBUTES), wait. Never
// FILE_CREATE_PIPE_INSTANCE (FILE_APPEND_DATA on a pipe: a server instance
// of its own), WRITE_DAC, WRITE_OWNER or DELETE.
constexpr DWORD kClientAccess =
    FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | READ_CONTROL | SYNCHRONIZE;

// How a server checks more than the DACL (JerisLink Host, H5).
struct ServerOptions {
    // SDDL owner of the pipe, e.g. "BA": only a process whose token has
    // Administrators enabled (elevated) can make a pipe owned by it, so a
    // client can tell the pipe from one an unelevated program of the same
    // user made first. "": the creator's default owner.
    std::wstring owner;
    // String SID ("S-1-5-21-...") of another user whose processes may open
    // the pipe as a client (kClientAccess, nothing more), e.g. the console
    // user of a host agent that runs as SYSTEM. "": only this process's
    // user, which the pipe always allows.
    std::wstring clientSid;
    // Called on the server thread once the request is read, before it is
    // decoded; false: the client gets NotTrusted and the handler is not
    // called. ImpersonateNamedPipeClient works on `pipe` here.
    std::function<bool(HANDLE pipe)> trustClient;
};

class Server {
public:
    // Runs on the server thread; must return within a few seconds.
    using Handler = std::function<Reply(std::vector<std::wstring>&&)>;

    Server() = default;
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    ~Server() { stop(); }

    // false when the name is already taken (another viewer of this user and
    // session) or the pipe could not be made; error() says why.
    bool start(const std::wstring& name, Handler handler);
    bool start(const std::wstring& name, Handler handler, ServerOptions options);
    void stop();
    bool running() const { return thread_.joinable(); }
    DWORD error() const { return error_; }

private:
    void run();
    void serveOne(OVERLAPPED& ov);

    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    HANDLE stop_ = nullptr;
    Handler handler_;
    ServerOptions options_;
    std::thread thread_;
    DWORD error_ = 0;
};

// Sends items to the viewer at `name`. NotConnected when nobody listens,
// NotTrusted when the listener is not this user's process in this session.
Reply sendItems(const std::wstring& name, const std::vector<std::wstring>& items, DWORD timeoutMs = 10000);

// The whole "--send-to" run (parseArgs() result): checks the items, sends
// them, shows a dialog when nothing was sent (not with
// JERISLINK_SENDTO_QUIET=1) and returns the process exit code (exitCode()).
int runSendTo(const Args& args);

}  // namespace jl::sendto
