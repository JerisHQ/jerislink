// Windows test for the F5a Send to pipe (send_to_win.cpp): real named pipe,
// real client. Round trip of paths (non-ASCII, folders), replies passed
// through, first-instance ownership, this-user-only DACL, corrupt and idle
// clients, no listener, the quiet "--send-to" exit code, the Store
// Explorer command's command line through the real CommandLineToArgvW, and
// the Store and installer builds open at once, each reached by its own menu.
// Review of #102 (item 2): the client user's ACE grants a client's rights
// only, and a real standard user (made by CI for the run) sends but cannot
// change the DACL or owner, nor make a server instance.
#include "send_to_win.hpp"

#include <aclapi.h>
#include <shellapi.h>
#include <sddl.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace jl::sendto;

namespace {

int gPass = 0;
int gFail = 0;

void expect(bool cond, const std::string& what) {
    if (cond) { ++gPass; std::printf("PASS %s\n", what.c_str()); }
    else { ++gFail; std::printf("FAIL %s\n", what.c_str()); }
    std::fflush(stdout);
}

std::wstring testPipe(const wchar_t* tag) {
    return pipeName(currentUserSid() + L".test." + tag, GetCurrentProcessId());
}

// Opens the test pipe, waiting while the single instance serves someone else.
HANDLE openPipe(const std::wstring& name) {
    for (int i = 0; i < 50; ++i) {
        HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) return h;
        WaitNamedPipeW(name.c_str(), 200);
    }
    return INVALID_HANDLE_VALUE;
}

// A raw client that writes `bytes` (or nothing) and returns the reply bytes.
std::vector<uint8_t> rawExchange(const std::wstring& name, const std::vector<uint8_t>& bytes, bool send) {
    HANDLE h = openPipe(name);
    if (h == INVALID_HANDLE_VALUE) return {};
    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
    std::vector<uint8_t> reply(16);
    DWORD n = 0;
    if (send) {
        WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &n, nullptr);
        if (!ReadFile(h, reply.data(), static_cast<DWORD>(reply.size()), &n, nullptr)) n = 0;
    } else {
        Sleep(4000);  // connect and say nothing for longer than the server waits
        n = 0;
    }
    CloseHandle(h);
    reply.resize(n);
    return reply;
}

void roundTrip() {
    const std::wstring name = testPipe(L"rt");
    std::mutex m;
    std::vector<std::wstring> got;
    std::atomic<int> calls{0};
    std::atomic<Reply> answer{Reply::Started};
    Server server;
    const bool started = server.start(name, [&](std::vector<std::wstring>&& items) {
        std::lock_guard<std::mutex> lock(m);
        got = std::move(items);
        ++calls;
        return answer.load();
    });
    expect(started && server.running(), "server: listening");

    const std::vector<std::wstring> items = {L"C:\\Users\\me\\a b.txt", L"C:\\\x4E2D\x6587\\\x5831\x544A.pdf",
                                             L"D:\\Photos 2026", L"\\\\nas\\share\\x.bin"};
    expect(sendItems(name, items) == Reply::Started, "client: viewer answers started");
    {
        std::lock_guard<std::mutex> lock(m);
        expect(got == items, "server: exact paths arrive (spaces, CJK, folder, UNC)");
    }
    answer = Reply::Busy;
    expect(sendItems(name, {L"C:\\a"}) == Reply::Busy, "client: viewer's refusal comes back (busy)");
    answer = Reply::NotConnected;
    expect(sendItems(name, {L"C:\\a"}) == Reply::NotConnected, "client: viewer's refusal comes back (no session)");
    expect(sendItems(name, {}) == Reply::NothingSelected && calls == 3, "client: nothing selected never reaches the viewer");
    expect(sendItems(name, {L"relative.txt"}) == Reply::BadRequest && calls == 3,
           "client: a relative path never reaches the viewer");

    Server second;
    const bool secondStarted = second.start(name, [](std::vector<std::wstring>&&) { return Reply::Started; });
    expect(!secondStarted, "server: a second listener cannot take the name (first instance)");

    // Only this user, full access, nothing inherited.
    HANDLE h = openPipe(name);
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    bool daclOk = false;
    if (h != INVALID_HANDLE_VALUE &&
        GetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd) ==
            ERROR_SUCCESS) {
        ACL_SIZE_INFORMATION info{};
        LPWSTR text = nullptr;
        if (dacl && GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation) &&
            ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &text,
                                                                 nullptr)) {
            const std::wstring s = text;
            // Compare the ACE's own SID (SDDL may print well-known SIDs as aliases).
            std::wstring aceSid;
            void* ace = nullptr;
            if (info.AceCount == 1 && GetAce(dacl, 0, &ace) &&
                static_cast<ACE_HEADER*>(ace)->AceType == ACCESS_ALLOWED_ACE_TYPE) {
                LPWSTR sidText = nullptr;
                if (ConvertSidToStringSidW(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart, &sidText)) {
                    aceSid = sidText;
                    LocalFree(sidText);
                }
            }
            daclOk = info.AceCount == 1 && aceSid == currentUserSid() && s.rfind(L"D:P", 0) == 0;
            std::printf("dacl aces=%lu protected=%d sddl=%ls ace_sid_is_user=%d\n", info.AceCount,
                        s.rfind(L"D:P", 0) == 0 ? 1 : 0, s.c_str(), aceSid == currentUserSid() ? 1 : 0);
            LocalFree(text);
        }
        LocalFree(sd);
    }
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    expect(daclOk, "server: pipe DACL is protected and has one ACE for this user");

    // Corrupt bytes: refused without calling the viewer.
    const int before = calls;
    const auto reply = rawExchange(name, {'J', 'L', 'S', '1', 1, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF}, true);
    Reply r = Reply::Started;
    expect(decodeReply(reply.data(), reply.size(), r) && r == Reply::BadRequest && calls == before,
           "server: corrupt request gets bad_request, viewer not called");

    // A client that connects and never writes is dropped; the next one is served.
    std::thread idle([&] { rawExchange(name, {}, false); });
    Sleep(200);
    const auto t0 = std::chrono::steady_clock::now();
    answer = Reply::Started;
    const Reply afterIdle = sendItems(name, {L"C:\\a"}, 10000);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    idle.join();
    std::printf("after idle client: %lld ms\n", static_cast<long long>(ms));
    expect(afterIdle == Reply::Started && ms < 9000, "server: an idle client cannot block the next one");

    const auto stop0 = std::chrono::steady_clock::now();
    server.stop();
    const auto stopMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - stop0).count();
    expect(!server.running() && stopMs < 2000, "server: stops promptly");
    expect(sendItems(name, {L"C:\\a"}, 2000) == Reply::NotConnected, "client: no listener means not connected");

    Server again;
    expect(again.start(name, [](std::vector<std::wstring>&&) { return Reply::Started; }),
           "server: the name is free again after stop");
    again.stop();
}

void slowViewer() {
    // The viewer handler is bounded by its own wait; the client's timeout
    // still holds if a server never answers.
    const std::wstring name = testPipe(L"slow");
    Server server;
    server.start(name, [](std::vector<std::wstring>&&) {
        Sleep(2500);
        return Reply::Started;
    });
    const auto t0 = std::chrono::steady_clock::now();
    const Reply r = sendItems(name, {L"C:\\a"}, 1000);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    expect(r == Reply::Failed && ms < 2000, "client: gives up after its timeout");
    server.stop();
}

void quietExit() {
    SetEnvironmentVariableW(L"JERISLINK_SENDTO_QUIET", L"1");
    expect(runSendTo(parseArgs({L"x.exe", kFlag, L"C:\\Windows\\win.ini"})) == exitCode(Reply::NotConnected),
           "--send-to with no viewer: exit 21, no dialog");
    expect(runSendTo(parseArgs({L"x.exe", kFlag})) == exitCode(Reply::NothingSelected), "--send-to with nothing: exit 27");
    expect(runSendTo(parseArgs({L"x.exe", kTooManyFlag})) == exitCode(Reply::TooMany),
           "--send-to-too-many: exit 28 without opening the pipe");
    SetEnvironmentVariableW(L"JERISLINK_SENDTO_QUIET", nullptr);
}

// The Store build's Explorer command builds its command line with
// commandLine(); the real CommandLineToArgvW must give every path back
// exactly (spaces, drive roots ending in a backslash, UNC, non-ASCII).
void commandLineRoundTrip() {
    const std::wstring exe = L"C:\\Program Files\\WindowsApps\\jerisHQ.JerisLink_0.3.1.0_x64__1cbzj2979sfxw\\Jerislink.exe";
    const std::vector<std::wstring> items = {L"C:\\Users\\me\\a b.txt", L"D:\\", L"\\\\nas\\share\\dir\\",
                                             L"C:\\\x4E2D\x6587\\\x5831\x544A.pdf", L"C:\\x\\\\\\y", L"C:\\ends with space \\"};
    const std::wstring line = commandLine(exe, items);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(line.c_str(), &argc);
    std::vector<std::wstring> got;
    for (int i = 0; argv && i < argc; ++i) got.emplace_back(argv[i]);
    if (argv) LocalFree(argv);
    const Args a = parseArgs(got);
    expect(got.size() == items.size() + 2 && got[0] == exe, "cmdline: exe path with spaces comes back as argv[0]");
    expect(a.sendTo && !a.tooMany && a.items == items, "cmdline: every path round trips through CommandLineToArgvW");

    const std::vector<std::wstring> many(800, L"C:\\Users\\someone\\Documents\\a fairly long folder name\\file.bin");
    const std::wstring tooLong = commandLine(exe, many);
    argv = CommandLineToArgvW(tooLong.c_str(), &argc);
    got.clear();
    for (int i = 0; argv && i < argc; ++i) got.emplace_back(argv[i]);
    if (argv) LocalFree(argv);
    expect(tooLong.size() <= kMaxCommandLineChars && parseArgs(got).tooMany,
           "cmdline: a selection over the CreateProcess limit becomes --send-to-too-many");
}

// The Store and installer builds open at once (pipe names as each build's
// currentPipeName() makes them). Whichever starts first, both get their own
// pipe, and each build's "--send-to" run (the Store menu command and the
// installer's Send to shortcut) reaches its own viewer only.
void bothBuilds() {
    const std::wstring sid = currentUserSid() + L".test.both";
    const unsigned long session = GetCurrentProcessId();
    const std::wstring installerName = pipeName(sid, session, L"");
    const std::wstring storeName = pipeName(sid, session, L"jerisHQ.JerisLink_1cbzj2979sfxw");
    expect(installerName != storeName, "both builds: different pipe names");
    for (const bool installerFirst : {true, false}) {
        const std::string order = installerFirst ? " (installer viewer first)" : " (Store viewer first)";
        std::mutex m;
        std::vector<std::wstring> toInstaller, toStore;
        Server installer, store;
        auto startInstaller = [&] {
            return installer.start(installerName, [&](std::vector<std::wstring>&& items) {
                std::lock_guard<std::mutex> lock(m);
                toInstaller = std::move(items);
                return Reply::Started;
            });
        };
        auto startStore = [&] {
            return store.start(storeName, [&](std::vector<std::wstring>&& items) {
                std::lock_guard<std::mutex> lock(m);
                toStore = std::move(items);
                return Reply::NotConnected;  // a different answer, so a mix-up would show
            });
        };
        const bool a = installerFirst ? startInstaller() : startStore();
        const bool b = installerFirst ? startStore() : startInstaller();
        expect(a && b && installer.running() && store.running(), "both builds: both viewers listen at once" + order);
        const Reply fromStoreMenu = sendItems(storeName, {L"C:\\store.txt"});
        const Reply fromInstallerMenu = sendItems(installerName, {L"C:\\installer.txt"});
        std::lock_guard<std::mutex> lock(m);
        expect(fromStoreMenu == Reply::NotConnected && toStore == std::vector<std::wstring>{L"C:\\store.txt"},
               "both builds: Store menu reaches the Store viewer" + order);
        expect(fromInstallerMenu == Reply::Started && toInstaller == std::vector<std::wstring>{L"C:\\installer.txt"},
               "both builds: installer menu reaches the installer viewer" + order);
    }
}

// The SIDs and access masks of a pipe's DACL, in order; empty when it is
// not protected or has an ACE that is not access-allowed.
std::vector<std::pair<std::wstring, DWORD>> protectedDacl(const std::wstring& name) {
    std::vector<std::pair<std::wstring, DWORD>> sids;
    HANDLE h = openPipe(name);
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (h != INVALID_HANDLE_VALUE &&
        GetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd) ==
            ERROR_SUCCESS) {
        SECURITY_DESCRIPTOR_CONTROL control = 0;
        DWORD revision = 0;
        ACL_SIZE_INFORMATION info{};
        if (dacl && GetSecurityDescriptorControl(sd, &control, &revision) && (control & SE_DACL_PROTECTED) &&
            GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
            for (DWORD i = 0; i < info.AceCount; ++i) {
                void* ace = nullptr;
                LPWSTR text = nullptr;
                if (!GetAce(dacl, i, &ace) || static_cast<ACE_HEADER*>(ace)->AceType != ACCESS_ALLOWED_ACE_TYPE ||
                    !ConvertSidToStringSidW(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart, &text)) {
                    sids.clear();
                    break;
                }
                sids.emplace_back(text, static_cast<ACCESS_ALLOWED_ACE*>(ace)->Mask);
                LocalFree(text);
            }
        }
        LocalFree(sd);
    }
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return sids;
}

std::vector<std::wstring> protectedDaclSids(const std::wstring& name) {
    std::vector<std::wstring> sids;
    for (const auto& a : protectedDacl(name)) sids.push_back(a.first);
    return sids;
}

// H7a: a host agent runs as SYSTEM and serves the console user, so the pipe
// also allows that user (ServerOptions::clientSid); nothing but a SID gets
// into the DACL.
void clientSid() {
    const auto handler = [](std::vector<std::wstring>&&) { return Reply::Started; };
    const std::wstring users = L"S-1-5-32-545";
    {
        Server server;
        ServerOptions options;
        options.clientSid = users;
        const std::wstring name = testPipe(L"client");
        expect(server.start(name, handler, std::move(options)), "client sid: server listening");
        const auto sids = protectedDaclSids(name);
        std::printf("client sid: dacl aces=%zu\n", sids.size());
        expect(sids == std::vector<std::wstring>{currentUserSid(), users},
               "client sid: protected DACL allows this user and the client user, nothing else");
        // Review of #102 (item 2): the client user may read, write, set
        // message mode and read the owner; never make a server instance
        // (FILE_CREATE_PIPE_INSTANCE), change the DACL or owner, or delete.
        const auto aces = protectedDacl(name);
        const DWORD clientMask = aces.size() == 2 ? aces[1].second : 0;
        std::printf("client sid: client ace mask=0x%08lx (want 0x%08lx)\n", clientMask, kClientAccess);
        expect(clientMask == kClientAccess &&
                   (clientMask & (FILE_CREATE_PIPE_INSTANCE | WRITE_DAC | WRITE_OWNER | DELETE | GENERIC_ALL)) == 0,
               "client sid: the client user's ACE grants a client's rights only");
        expect(sendItems(name, {L"C:\\a"}) == Reply::Started, "client sid: this user still gets through");
    }
    {
        Server server;
        ServerOptions options;
        options.clientSid = currentUserSid();
        const std::wstring name = testPipe(L"self");
        expect(server.start(name, handler, std::move(options)) &&
                   protectedDaclSids(name) == std::vector<std::wstring>{currentUserSid()},
               "client sid: this user as the client user gives one ACE");
    }
    for (const std::wstring bad : {std::wstring(L"S-1-5-32-545)(A;;GA;;;WD"), std::wstring(L"WD"), std::wstring(L"S-1-")}) {
        Server server;
        ServerOptions options;
        options.clientSid = bad;
        const bool started = server.start(testPipe(L"bad"), handler, std::move(options));
        expect(!started && (bad == L"S-1-" || server.error() == ERROR_INVALID_PARAMETER),
               "client sid: refused: " + std::string(bad.begin(), bad.end()));
    }
}

std::wstring envVar(const wchar_t* name) {
    wchar_t buf[512] = {};
    const DWORD n = GetEnvironmentVariableW(name, buf, 512);
    return n > 0 && n < 512 ? std::wstring(buf, n) : std::wstring();
}

// The error opening the pipe with `access` as the caller (thread token),
// waiting while its one instance serves someone else; 0 when it opened.
DWORD openError(const std::wstring& name, DWORD access) {
    for (int i = 0; i < 50; ++i) {
        HANDLE h = CreateFileW(name.c_str(), access, 0, nullptr, OPEN_EXISTING,
                               SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            return 0;
        }
        const DWORD e = GetLastError();
        if (e != ERROR_PIPE_BUSY) return e;
        WaitNamedPipeW(name.c_str(), 200);
    }
    return ERROR_PIPE_BUSY;
}

// The error making another server instance of the pipe as the caller; 0
// when it was made.
DWORD instanceError(const std::wstring& name) {
    HANDLE h = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX,
                                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
                                64, 64, 0, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return 0;
    }
    return GetLastError();
}

// Review of #102 (item 2), against a real standard user: CI makes one for
// the run (JLH_PIPE_TEST_USER, JLH_PIPE_TEST_PASSWORD; JLH_PIPE_TEST_REQUIRED=1
// makes its absence a failure). The pipe is served as the host's agent
// serves the console user (owner Administrators, ServerOptions::clientSid).
// As that user, with a client's rights, the whole exchange works; opening
// the pipe for WRITE_DAC or WRITE_OWNER, changing the DACL through the
// handle it has, and making a server instance are all refused.
void standardUser() {
    const std::wstring user = envVar(L"JLH_PIPE_TEST_USER"), password = envVar(L"JLH_PIPE_TEST_PASSWORD");
    if (user.empty() || password.empty()) {
        if (envVar(L"JLH_PIPE_TEST_REQUIRED") == L"1")
            expect(false, "standard user: JLH_PIPE_TEST_USER and JLH_PIPE_TEST_PASSWORD are set");
        else
            std::printf("SKIP standard user: JLH_PIPE_TEST_USER not set\n");
        return;
    }
    HANDLE token = nullptr;
    std::string logon = "interactive";
    if (!LogonUserW(user.c_str(), L".", password.c_str(), LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, &token)) {
        std::printf("standard user: interactive logon err=%lu; network logon instead\n", GetLastError());
        logon = "network";
        if (!LogonUserW(user.c_str(), L".", password.c_str(), LOGON32_LOGON_NETWORK, LOGON32_PROVIDER_DEFAULT, &token))
            token = nullptr;
    }
    expect(token != nullptr, "standard user: logged on (" + logon + ")");
    if (!token) return;
    std::wstring sid;
    {
        DWORD size = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        std::vector<uint8_t> buf(size ? size : 1);
        LPWSTR text = nullptr;
        if (size && GetTokenInformation(token, TokenUser, buf.data(), size, &size) &&
            ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &text)) {
            sid = text;
            LocalFree(text);
        }
    }
    BOOL admin = TRUE;
    {
        HANDLE ident = nullptr;
        BYTE ba[SECURITY_MAX_SID_SIZE];
        DWORD baSize = sizeof(ba);
        if (DuplicateToken(token, SecurityIdentification, &ident) &&
            CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, ba, &baSize) &&
            !CheckTokenMembership(ident, ba, &admin))
            admin = TRUE;
        if (ident) CloseHandle(ident);
    }
    expect(!sid.empty() && sid != currentUserSid() && !admin, "standard user: its own SID, not an administrator");

    std::mutex m;
    std::vector<std::wstring> got;
    Server server;
    ServerOptions options;
    options.owner = L"BA";  // as the host's agent
    options.clientSid = sid;
    const std::wstring name = testPipe(L"std");
    const bool started = server.start(
        name,
        [&](std::vector<std::wstring>&& items) {
            std::lock_guard<std::mutex> lock(m);
            got = std::move(items);
            return Reply::Started;
        },
        std::move(options));
    expect(started, "standard user: pipe served for it (owner Administrators)");
    if (!started || !ImpersonateLoggedOnUser(token)) {
        if (started) expect(false, "standard user: impersonated");
        CloseHandle(token);
        return;
    }
    // As the standard user from here to RevertToSelf.
    Reply reply = Reply::Failed;
    bool modeSet = false, ownerRead = false, serverRead = false;
    DWORD daclChange = ERROR_SUCCESS;
    HANDLE h = CreateFileW(name.c_str(), kClientAccess, 0, nullptr, OPEN_EXISTING,
                           SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    const DWORD opened = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    if (h != INVALID_HANDLE_VALUE) {
        DWORD mode = PIPE_READMODE_MESSAGE;
        modeSet = SetNamedPipeHandleState(h, &mode, nullptr, nullptr) != FALSE;
        ULONG pid = 0;
        serverRead = GetNamedPipeServerProcessId(h, &pid) && pid == GetCurrentProcessId();
        PSID owner = nullptr;
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (GetSecurityInfo(h, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &sd) ==
            ERROR_SUCCESS) {
            ownerRead = owner && IsWellKnownSid(owner, WinBuiltinAdministratorsSid);
            LocalFree(sd);
        }
        // Everyone full access, through the handle it has: refused.
        PSECURITY_DESCRIPTOR open = nullptr;
        PACL openDacl = nullptr;
        BOOL present = FALSE, defaulted = FALSE;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;WD)", SDDL_REVISION_1, &open, nullptr) &&
            GetSecurityDescriptorDacl(open, &present, &openDacl, &defaulted)) {
            daclChange = SetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, openDacl,
                                         nullptr);
        }
        if (open) LocalFree(open);
        const auto request = encodeRequest({L"C:\\std.txt"});
        uint8_t buf[16] = {};
        DWORD n = 0;
        if (WriteFile(h, request.data(), static_cast<DWORD>(request.size()), &n, nullptr) && n == request.size() &&
            ReadFile(h, buf, sizeof(buf), &n, nullptr))
            decodeReply(buf, n, reply);
        CloseHandle(h);
    }
    const DWORD forDac = openError(name, kClientAccess | WRITE_DAC);
    const DWORD forOwner = openError(name, kClientAccess | WRITE_OWNER);
    const DWORD instance = instanceError(name);
    if (!RevertToSelf()) std::terminate();
    // The same instance call as this process's own user (full access): only
    // the one-instance limit stops it, so the refusal above is the DACL's.
    const DWORD ownInstance = instanceError(name);
    std::printf("standard user: open=%lu mode=%d server=%d owner=%d reply=%d dacl_change=%lu open_write_dac=%lu "
                "open_write_owner=%lu instance=%lu own_instance=%lu\n",
                opened, modeSet ? 1 : 0, serverRead ? 1 : 0, ownerRead ? 1 : 0, static_cast<int>(reply), daclChange,
                forDac, forOwner, instance, ownInstance);
    {
        std::lock_guard<std::mutex> lock(m);
        expect(opened == 0 && modeSet && serverRead && ownerRead && reply == Reply::Started &&
                   got == std::vector<std::wstring>{L"C:\\std.txt"},
               "standard user: sends with a client's rights (message mode, server and owner read, reply started)");
    }
    expect(daclChange == ERROR_ACCESS_DENIED, "standard user: cannot change the DACL through its handle");
    expect(forDac == ERROR_ACCESS_DENIED && forOwner == ERROR_ACCESS_DENIED,
           "standard user: cannot open the pipe for WRITE_DAC or WRITE_OWNER");
    expect(instance == ERROR_ACCESS_DENIED && ownInstance == ERROR_PIPE_BUSY,
           "standard user: cannot make a server instance (this user only hits the one-instance limit)");
    server.stop();
    CloseHandle(token);
}

}  // namespace

int main() {
    expect(!currentUserSid().empty() && currentUserSid().rfind(L"S-1-", 0) == 0, "sid: current user SID");
    expect(currentPipeName().rfind(L"\\\\.\\pipe\\JerisLink.SendTo.S-1-", 0) == 0, "pipe: real name");
    {
        // This test runs without a package, like the installer build: the
        // name must stay exactly what 0.3.x / 0.4.0 viewers use.
        std::wstring family = L"x";
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        expect(currentPackageFamily(family) && family.empty(), "pipe: no package family outside a package");
        expect(currentPipeName() == pipeName(currentUserSid(), session), "pipe: installer build's name unchanged");
    }
    roundTrip();
    slowViewer();
    quietExit();
    clientSid();
    standardUser();
    commandLineRoundTrip();
    bothBuilds();
    std::printf("send to pipe: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
