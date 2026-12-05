// H7a: the JerisLinkHost service (host_service.hpp, host_service_win.hpp).
#include "host_service_win.hpp"

#include "host_service.hpp"

#include <aclapi.h>
#include <sddl.h>
#include <wtsapi32.h>

#include <shellapi.h>  // CommandLineToArgvW

#include <cstdarg>
#include <cstdio>
#include <memory>
#include <mutex>
#include <vector>

namespace jlh::service {

namespace {

constexpr wchar_t kServiceName[] = L"JerisLinkHost";
// The agent's exit code when the service ends it (a new session, the
// service stopping).
constexpr UINT kEndedByService = 0x4A4C0001;
// Its exit code for the supervisor when it could not be started.
constexpr uint32_t kStartFailed = 0xFFFFFFFFu;
constexpr DWORD kPollMs = 2000;   // the console session is also checked this often
constexpr DWORD kEndWaitMs = 5000;

struct Owned {
    HANDLE h = nullptr;
    Owned() = default;
    explicit Owned(HANDLE x) : h(x == INVALID_HANDLE_VALUE ? nullptr : x) {}
    Owned(const Owned&) = delete;
    Owned& operator=(const Owned&) = delete;
    ~Owned() { reset(); }
    void reset(HANDLE x = nullptr) {
        if (h) CloseHandle(h);
        h = x == INVALID_HANDLE_VALUE ? nullptr : x;
    }
    HANDLE release() {
        HANDLE x = h;
        h = nullptr;
        return x;
    }
};

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string& s, UINT codePage) {
    if (s.empty()) return {};
    // CP_ACP: the service's options (main's argv). CP_UTF8: narrow()'s text.
    const int n = MultiByteToWideChar(codePage, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(codePage, 0, s.c_str(), int(s.size()), w.data(), n);
    return w;
}

std::string sidString(PSID sid) {
    LPSTR text = nullptr;
    if (!sid || !IsValidSid(sid) || !ConvertSidToStringSidA(sid, &text) || !text) return {};
    std::string s = text;
    LocalFree(text);
    return s;
}

std::vector<uint8_t> processUser() {
    Owned t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t.h)) return {};
    DWORD size = 0;
    GetTokenInformation(t.h, TokenUser, nullptr, 0, &size);
    if (size == 0) return {};
    std::vector<uint8_t> buf(size);
    if (!GetTokenInformation(t.h, TokenUser, buf.data(), size, &size)) return {};
    return buf;
}

uint64_t logonId(HANDLE token) {
    TOKEN_STATISTICS st{};
    DWORD got = 0;
    if (!GetTokenInformation(token, TokenStatistics, &st, sizeof(st), &got)) return 0;
    return (uint64_t(uint32_t(st.AuthenticationId.HighPart)) << 32) | st.AuthenticationId.LowPart;
}

// The console session and the logon of the user there (0: nobody).
SessionKey consoleKey() {
    SessionKey k;
    k.session = WTSGetActiveConsoleSessionId();
    if (runnable(k)) {
        Owned t;
        if (WTSQueryUserToken(k.session, &t.h)) k.logon = logonId(t.h);
    }
    return k;
}

std::wstring objectName(HANDLE object) {
    wchar_t name[256] = {};
    DWORD got = 0;
    if (!object || !GetUserObjectInformationW(object, UOI_NAME, name, sizeof(name) - sizeof(wchar_t), &got)) return L"?";
    return name;
}

// ---- The exe path check

ObjectSecurity readSecurity(PSECURITY_DESCRIPTOR sd) {
    ObjectSecurity s;
    PSID owner = nullptr;
    BOOL defaulted = FALSE;
    if (GetSecurityDescriptorOwner(sd, &owner, &defaulted) && owner) s.owner = sidString(owner);
    BOOL present = FALSE;
    PACL dacl = nullptr;
    if (!GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted)) return s;
    s.daclPresent = present != FALSE;
    s.nullDacl = present && !dacl;
    if (!dacl) return s;
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
        void* ace = nullptr;
        Ace a;
        if (!GetAce(dacl, i, &ace) || !ace) {
            a.known = false;
            s.aces.push_back(a);
            continue;
        }
        const auto* head = static_cast<const ACE_HEADER*>(ace);
        a.inheritOnly = (head->AceFlags & INHERIT_ONLY_ACE) != 0;
        if (head->AceType == ACCESS_ALLOWED_ACE_TYPE) {
            const auto* allowed = static_cast<const ACCESS_ALLOWED_ACE*>(ace);
            a.mask = allowed->Mask;
            a.sid = sidString(const_cast<DWORD*>(&allowed->SidStart));
        } else if (head->AceType == ACCESS_DENIED_ACE_TYPE) {
            const auto* denied = static_cast<const ACCESS_DENIED_ACE*>(ace);
            a.allow = false;
            a.mask = denied->Mask;
            a.sid = sidString(const_cast<DWORD*>(&denied->SidStart));
        } else {
            a.known = false;
        }
        s.aces.push_back(a);
    }
    return s;
}

// One path, opened as itself (a link is not followed): "" when safe.
std::string checkOne(const std::wstring& path, PathRole role, bool folder) {
    Owned h(CreateFileW(path.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                        FILE_FLAG_OPEN_REPARSE_POINT | (folder ? FILE_FLAG_BACKUP_SEMANTICS : 0), nullptr));
    if (!h.h) return "open err=" + std::to_string(GetLastError());
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h.h, &info)) return "info err=" + std::to_string(GetLastError());
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return "a reparse point (junction, symbolic link or mount point)";
    if (((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != folder) return folder ? "not a folder" : "a folder";
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD got = GetSecurityInfo(h.h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, nullptr, nullptr, &sd);
    if (got != ERROR_SUCCESS || !sd) return "security err=" + std::to_string(got);
    const auto bad = pathTrust(readSecurity(sd), role);
    LocalFree(sd);
    return bad ? *bad : std::string();
}

// ---- The service's log (service.log next to the exe, in the folder the
// path check found writable only by SYSTEM and Administrators)

std::mutex gLogMutex;
FILE* gLog = nullptr;

void slog(const char* fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::lock_guard<std::mutex> g(gLogMutex);
    if (!gLog) return;
    std::fprintf(gLog, "%04d-%02d-%02d %02d:%02d:%02d.%03d %s\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                 st.wSecond, st.wMilliseconds, msg);
    std::fflush(gLog);
}

// Why the service did not start, for an admin who looks (Event Viewer,
// Application, source JerisLinkHost): before the path is known safe
// nothing is written next to the exe.
void eventLog(WORD type, const std::string& text) {
    HANDLE h = RegisterEventSourceW(nullptr, kServiceName);
    if (!h) return;
    const std::wstring w = L"JerisLinkHost service: " + widen(text, CP_UTF8);
    LPCWSTR strings[1] = {w.c_str()};
    ReportEventW(h, type, 0, 1, nullptr, 1, 0, strings, nullptr);
    DeregisterEventSource(h);
}

const char* sessionEventName(DWORD type) {
    switch (type) {
    case WTS_CONSOLE_CONNECT: return "console_connect";
    case WTS_CONSOLE_DISCONNECT: return "console_disconnect";
    case WTS_REMOTE_CONNECT: return "remote_connect";
    case WTS_REMOTE_DISCONNECT: return "remote_disconnect";
    case WTS_SESSION_LOGON: return "logon";
    case WTS_SESSION_LOGOFF: return "logoff";
    case WTS_SESSION_LOCK: return "lock";
    case WTS_SESSION_UNLOCK: return "unlock";
    default: return "other";
    }
}

// ---- The service

struct Agent {
    Owned process;
    // Its own job: a job that was terminated takes no new process, and
    // closing it (KILL_ON_JOB_CLOSE) ends whatever the agent left running.
    Owned job;
    DWORD pid = 0;
    SessionKey key;
    ULONGLONG started = 0;
};

class Service {
public:
    std::vector<std::string> args;
    OptionCheck check;

    void main() {
        status_ = RegisterServiceCtrlHandlerExW(kServiceName, &Service::control, this);
        if (!status_) return;
        report(SERVICE_START_PENDING, 0, 10000);
        const uint32_t code = setup();
        if (code != 0) {
            report(SERVICE_STOPPED, code);
            return;
        }
        report(SERVICE_RUNNING);
        loop();
        slog("service.stopped");
        report(SERVICE_STOPPED);
    }

private:
    SERVICE_STATUS_HANDLE status_ = nullptr;
    std::mutex statusMutex_;
    SERVICE_STATUS st_{};
    DWORD checkpoint_ = 0;
    Owned stop_, wake_;
    std::wstring exe_, dir_;

    void report(DWORD state, uint32_t specific = 0, DWORD waitHint = 0) {
        std::lock_guard<std::mutex> g(statusMutex_);
        st_.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
        st_.dwCurrentState = state;
        st_.dwControlsAccepted =
            state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE : 0;
        st_.dwWin32ExitCode = specific ? ERROR_SERVICE_SPECIFIC_ERROR : NO_ERROR;
        st_.dwServiceSpecificExitCode = specific;
        st_.dwWaitHint = waitHint;
        st_.dwCheckPoint = state == SERVICE_RUNNING || state == SERVICE_STOPPED ? 0 : ++checkpoint_;
        SetServiceStatus(status_, &st_);
    }

    static DWORD WINAPI control(DWORD code, DWORD type, LPVOID data, LPVOID self) {
        auto* s = static_cast<Service*>(self);
        switch (code) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            slog("service.stop_requested by=%s", code == SERVICE_CONTROL_STOP ? "stop" : "shutdown");
            s->report(SERVICE_STOP_PENDING, 0, kEndWaitMs + 5000);
            SetEvent(s->stop_.h);
            return NO_ERROR;
        case SERVICE_CONTROL_SESSIONCHANGE: {
            const auto* n = static_cast<const WTSSESSION_NOTIFICATION*>(data);
            slog("service.session_event type=%s session=%lu", sessionEventName(type),
                 n ? (unsigned long)n->dwSessionId : 0xFFFFFFFFul);
            SetEvent(s->wake_.h);
            return NO_ERROR;
        }
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
        }
    }

    uint32_t setup() {
        if (!processIsSystem()) {
            eventLog(EVENTLOG_ERROR_TYPE, "not started: the service must run as LocalSystem");
            return kServiceNotSystem;
        }
        std::wstring module(32768, L'\0');
        const DWORD n = GetModuleFileNameW(nullptr, module.data(), DWORD(module.size()));
        if (n == 0 || n >= module.size()) {
            eventLog(EVENTLOG_ERROR_TYPE, "not started: own path unknown");
            return kServiceUnsafePath;
        }
        module.resize(n);
        const std::string problem = exePathProblem(module, exe_);
        if (!problem.empty()) {
            eventLog(EVENTLOG_ERROR_TYPE, "not started: " + problem +
                                              ". Install it where only SYSTEM and Administrators may write "
                                              "(Program Files).");
            return kServiceUnsafePath;
        }
        dir_ = exe_.substr(0, exe_.find_last_of(L'\\'));
        std::string err;
        if (auto refused = serviceOptionRefusal(args)) err = *refused;
        else if (check && !check(args, err) && err.empty()) err = "options refused";
        if (!err.empty()) {
            eventLog(EVENTLOG_ERROR_TYPE, "not started: " + err);
            return kServiceBadOptions;
        }
        {
            std::lock_guard<std::mutex> g(gLogMutex);
            gLog = _wfopen((dir_ + L"\\service.log").c_str(), L"a");
        }
        if (!gLog) {
            eventLog(EVENTLOG_ERROR_TYPE, "not started: service.log cannot be opened");
            return kServiceFailed;
        }
        std::string joined;
        for (const auto& a : args) joined += " " + a;
        slog("service.start exe=%s options=%s", narrow(exe_).c_str(), joined.empty() ? "(none)" : joined.c_str() + 1);
        stop_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        wake_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!stop_.h || !wake_.h) {
            slog("service.setup FAIL err=%lu", GetLastError());
            return kServiceFailed;
        }
        return 0;
    }

    bool start(Agent& a, const SessionKey& key) {
        Owned self, primary;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &self.h)) {
            slog("service.agent_start FAIL step=open_token err=%lu", GetLastError());
            return false;
        }
        const DWORD want = TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT |
                           TOKEN_ADJUST_SESSIONID;
        if (!DuplicateTokenEx(self.h, want, nullptr, SecurityImpersonation, TokenPrimary, &primary.h)) {
            slog("service.agent_start FAIL step=duplicate_token err=%lu", GetLastError());
            return false;
        }
        DWORD session = key.session;
        if (!SetTokenInformation(primary.h, TokenSessionId, &session, sizeof(session))) {
            slog("service.agent_start FAIL step=session_id err=%lu", GetLastError());
            return false;
        }
        std::wstring cmd = quoteArg(exe_) + L" --agent";
        for (const auto& s : args) cmd += L" " + quoteArg(widen(s, CP_ACP));
        // SYSTEM and Administrators as Windows gives them; anyone signed in
        // may ask its image path (PROCESS_QUERY_LIMITED_INFORMATION), as
        // the "--send-to" client does to know the pipe is this exe's.
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x1000;;;AU)",
                                                                  SDDL_REVISION_1, &sd, nullptr)) {
            slog("service.agent_start FAIL step=sd err=%lu", GetLastError());
            return false;
        }
        std::unique_ptr<void, decltype(&LocalFree)> sdHold(sd, &LocalFree);
        SECURITY_ATTRIBUTES pa{sizeof(pa), sd, FALSE};
        // The agent ends with the service, however the service ends. A new
        // job each time: one that was terminated (end()) takes no process.
        a.job.reset(CreateJobObjectW(nullptr, nullptr));
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!a.job.h ||
            !SetInformationJobObject(a.job.h, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            slog("service.agent_start FAIL step=job err=%lu", GetLastError());
            a.job.reset();
            return false;
        }
        // Review of #102 (item 3): the agent is made inside the job
        // (PROC_THREAD_ATTRIBUTE_JOB_LIST), never a moment outside it.
        SIZE_T listSize = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &listSize);
        std::vector<unsigned char> listBuf(listSize ? listSize : 1);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(listBuf.data());
        if (listSize == 0 || !InitializeProcThreadAttributeList(list, 1, 0, &listSize)) {
            slog("service.agent_start FAIL step=attribute_list err=%lu", GetLastError());
            a.job.reset();
            return false;
        }
        HANDLE jobs[1] = {a.job.h};
        if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, jobs, sizeof(jobs), nullptr, nullptr)) {
            slog("service.agent_start FAIL step=job_list err=%lu", GetLastError());
            DeleteProcThreadAttributeList(list);
            a.job.reset();
            return false;
        }
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        wchar_t desktop[] = L"winsta0\\default";
        si.StartupInfo.lpDesktop = desktop;
        si.lpAttributeList = list;
        PROCESS_INFORMATION pi{};
        const BOOL made =
            CreateProcessAsUserW(primary.h, exe_.c_str(), cmd.data(), &pa, nullptr, FALSE,
                                 CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, dir_.c_str(),
                                 &si.StartupInfo, &pi);
        const DWORD madeErr = GetLastError();
        DeleteProcThreadAttributeList(list);
        if (!made) {
            slog("service.agent_start FAIL step=create_process err=%lu", madeErr);
            a.job.reset();
            return false;
        }
        Owned thread(pi.hThread);
        a.process.reset(pi.hProcess);
        BOOL inJob = FALSE;
        if (!IsProcessInJob(pi.hProcess, a.job.h, &inJob) || !inJob) {
            slog("service.agent_start FAIL step=job_check err=%lu", GetLastError());
            TerminateJobObject(a.job.h, kEndedByService);
            TerminateProcess(pi.hProcess, kEndedByService);
            WaitForSingleObject(pi.hProcess, kEndWaitMs);
            a.process.reset();
            a.job.reset();
            return false;
        }
        a.pid = pi.dwProcessId;
        a.key = key;
        a.started = GetTickCount64();
        slog("agent.started pid=%lu session=%lu logon=%s", (unsigned long)a.pid, (unsigned long)key.session,
             key.logon ? "user" : "none");
        return true;
    }

    // Ends the agent (and anything it started) and waits for it.
    void end(Agent& a, const char* why) {
        TerminateJobObject(a.job.h, kEndedByService);
        const DWORD w = WaitForSingleObject(a.process.h, kEndWaitMs);
        slog("agent.ended pid=%lu why=%s %s", (unsigned long)a.pid, why, w == WAIT_OBJECT_0 ? "gone" : "still_running");
        a.process.reset();
        a.job.reset();
        a.pid = 0;
    }

    void loop() {
        Supervisor sup;
        Agent agent;
        ULONGLONG nextStart = 0;
        SessionKey lastStarted;   // the key the last agent ran for
        bool waitingLogged = false;
        for (;;) {
            const ULONGLONG now = GetTickCount64();
            const SessionKey key = consoleKey();
            if (agent.process.h) {
                DWORD code = 0;
                if (WaitForSingleObject(agent.process.h, 0) == WAIT_OBJECT_0) {
                    GetExitCodeProcess(agent.process.h, &code);
                    const uint64_t ran = now - agent.started;
                    const uint64_t delay = sup.exited(code, ran);
                    if (sup.logExit(code, now))
                        slog("agent.exit pid=%lu code=%lu kind=%s ran_ms=%llu next_ms=%llu", (unsigned long)agent.pid,
                             (unsigned long)code, exitKindName(exitKind(code)), (unsigned long long)ran,
                             (unsigned long long)delay);
                    agent.process.reset();
                    agent.job.reset();  // ends anything it left running
                    agent.pid = 0;
                    nextStart = now + delay;
                } else if (key != agent.key) {
                    slog("service.session_change session=%lu->%lu logon=%s->%s", (unsigned long)agent.key.session,
                         (unsigned long)key.session, agent.key.logon ? "user" : "none", key.logon ? "user" : "none");
                    end(agent, "session_change");
                    sup.sessionChanged();
                    nextStart = now;
                }
            }
            if (!agent.process.h) {
                if (key != lastStarted && nextStart > now) {
                    // A new session or user while waiting to restart (after
                    // a sign-out ended the agent, the logoff): now.
                    sup.sessionChanged();
                    nextStart = now;
                }
                if (!runnable(key)) {
                    if (!waitingLogged) slog("service.waiting no console session (%lu)", (unsigned long)key.session);
                    waitingLogged = true;
                } else if (now >= nextStart) {
                    waitingLogged = false;
                    lastStarted = key;
                    if (!start(agent, key)) nextStart = now + sup.exited(kStartFailed, 0);
                }
            }
            DWORD timeout = kPollMs;
            if (!agent.process.h && runnable(key) && nextStart > now)
                timeout = DWORD(std::min<ULONGLONG>(kPollMs, nextStart - now));
            HANDLE waits[3] = {stop_.h, wake_.h, agent.process.h};
            const DWORD w = WaitForMultipleObjects(agent.process.h ? 3 : 2, waits, FALSE, timeout);
            if (w == WAIT_OBJECT_0) break;
        }
        if (agent.process.h) end(agent, "service_stop");
    }
};

Service* gService = nullptr;

void WINAPI serviceMain(DWORD, LPWSTR*) {
    if (gService) gService->main();
}

}  // namespace

bool processIsSystem() {
    auto user = processUser();
    if (user.empty()) return false;
    return IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, WinLocalSystemSid) != FALSE;
}

std::string processIdentity() {
    auto user = processUser();
    const std::string sid = user.empty() ? "?" : sidString(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid);
    DWORD session = 0xFFFFFFFF;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    const DWORD console = WTSGetActiveConsoleSessionId();
    return "user=" + sid + " session=" + std::to_string(session) + " console=" + std::to_string(console) +
           " winsta=" + narrow(objectName(GetProcessWindowStation())) +
           " desktop=" + narrow(objectName(GetThreadDesktop(GetCurrentThreadId())));
}

namespace {

// The full path Windows resolves `path` to, opened as itself; "" when it
// is the same path (letter case aside: no short name, subst drive or other
// alias in it), else why not. `resolved` gets it, without "\\?\".
std::string resolvesTo(const std::wstring& path, bool folder, std::wstring& resolved) {
    resolved.clear();
    Owned h(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | (folder ? FILE_FLAG_BACKUP_SEMANTICS : 0),
                        nullptr));
    if (!h.h) return "open err=" + std::to_string(GetLastError());
    std::wstring full(32768, L'\0');
    const DWORD n = GetFinalPathNameByHandleW(h.h, full.data(), DWORD(full.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= full.size()) return "path err=" + std::to_string(GetLastError());
    full.resize(n);
    full = withoutLongPrefix(full);
    if (CompareStringOrdinal(full.c_str(), int(full.size()), path.c_str(), int(path.size()), TRUE) != CSTR_EQUAL)
        return "resolves to " + narrow(full);
    resolved = full;
    return {};
}

// The folders of a chain (nearest first, as parentFolders gives them) from
// index `from` up, checked from the drive down: each is known to be no
// link, and one only SYSTEM, Administrators and TrustedInstaller may
// change, before anything in it is opened.
std::string foldersProblem(const std::vector<std::wstring>& folders, size_t from, PathRole nearest) {
    for (size_t i = folders.size(); i-- > from;) {
        const std::string bad = checkOne(folders[i], i == from ? nearest : PathRole::Ancestor, true);
        if (!bad.empty()) return narrow(folders[i]) + ": " + bad;
    }
    return {};
}

// The one argument after the mode ("--check-service-path <x>") as a full
// path: 0, or the exit code after printing why there is none.
int fullPathArg(const char* usage, std::wstring& full) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 0; argv && i < argc; ++i) args.emplace_back(argv[i]);
    if (argv) LocalFree(argv);
    if (args.size() != 3 || args[2].empty()) {
        std::fprintf(stderr, "usage: %s\n", usage);
        return 64;
    }
    full.assign(32768, L'\0');
    const DWORD n = GetFullPathNameW(args[2].c_str(), DWORD(full.size()), full.data(), nullptr);
    if (n == 0 || n >= full.size()) {
        std::printf("service path unsafe: %s: path err=%lu\n", narrow(args[2]).c_str(), (unsigned long)GetLastError());
        return int(kServiceUnsafePath);
    }
    full.resize(n);
    return 0;
}

const char kUnsafeAdvice[] = ". Install it where only SYSTEM and Administrators may write (Program Files).";

}  // namespace

std::string exePathProblem(const std::wstring& exe, std::wstring& finalPath) {
    finalPath.clear();
    // Review of #102 (round 2, item 1): the path as written (the one the
    // SCM starts, the one the install script registers), part by part;
    // never the path it resolves to, which a link in it makes another one.
    const std::wstring path = withoutLongPrefix(exe);
    const auto folders = parentFolders(path);
    if (folders.empty()) return "exe path " + narrow(path) + " is not on a local drive";
    if (std::string bad = foldersProblem(folders, 0, PathRole::ExeFolder); !bad.empty()) return bad;
    if (std::string bad = checkOne(path, PathRole::Exe, false); !bad.empty()) return narrow(path) + ": " + bad;
    std::wstring resolved;
    if (std::string bad = resolvesTo(path, false, resolved); !bad.empty()) return narrow(path) + ": " + bad;
    finalPath = resolved;
    return {};
}

std::string installFolderProblem(const std::wstring& folder, std::wstring& finalFolder) {
    finalFolder.clear();
    const auto folders = installFolders(withoutLongPrefix(folder));
    if (folders.empty()) return "folder " + narrow(folder) + " is not a folder on a local drive";
    const std::wstring& path = folders[0];
    std::wstring resolved;
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        // There already: it must be what the script would leave (a file
        // someone else put in it, a DLL say, would run as LocalSystem).
        if (std::string bad = foldersProblem(folders, 0, PathRole::ExeFolder); !bad.empty()) return bad;
        if (std::string bad = resolvesTo(path, true, resolved); !bad.empty()) return narrow(path) + ": " + bad;
        finalFolder = resolved;
        return {};
    }
    if (const DWORD err = GetLastError(); err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
        return narrow(path) + ": attributes err=" + std::to_string(err);
    // Not there yet: the script makes it, in a folder nobody else may add
    // to (a folder above that is missing fails here, opened as itself).
    if (std::string bad = foldersProblem(folders, 1, PathRole::NewFolderParent); !bad.empty()) return bad;
    if (std::string bad = resolvesTo(folders[1], true, resolved); !bad.empty()) return narrow(folders[1]) + ": " + bad;
    finalFolder = path;
    return {};
}

int checkServicePath() {
    std::wstring full;
    if (const int bad = fullPathArg("JerisLinkHost --check-service-path <path of the exe the service will run>", full))
        return bad;
    std::wstring finalPath;
    const std::string problem = exePathProblem(full, finalPath);
    if (!problem.empty()) {
        std::printf("service path unsafe: %s%s\n", problem.c_str(), kUnsafeAdvice);
        return int(kServiceUnsafePath);
    }
    std::printf("service path ok: %s\n", narrow(finalPath).c_str());
    return 0;
}

int checkServiceFolder() {
    std::wstring full;
    if (const int bad = fullPathArg("JerisLinkHost --check-service-folder <folder the install copies the exe to>", full))
        return bad;
    std::wstring finalFolder;
    const std::string problem = installFolderProblem(full, finalFolder);
    if (!problem.empty()) {
        std::printf("service path unsafe: %s%s\n", problem.c_str(), kUnsafeAdvice);
        return int(kServiceUnsafePath);
    }
    std::printf("service folder ok: %s\n", narrow(finalFolder).c_str());
    return 0;
}

int runService(const std::vector<std::string>& args, const OptionCheck& check) {
    static Service service;
    service.args = args;
    service.check = check;
    gService = &service;
    wchar_t name[] = L"JerisLinkHost";
    SERVICE_TABLE_ENTRYW table[] = {{name, serviceMain}, {nullptr, nullptr}};
    if (!StartServiceCtrlDispatcherW(table)) {
        const DWORD e = GetLastError();
        if (e == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            std::fprintf(stderr,
                         "JerisLinkHost: --service is for the service control manager; install the service "
                         "(tools/host-service-dev.ps1 -Install) and start it with sc.exe or Start-Service\n");
            return kNotFromScm;
        }
        std::fprintf(stderr, "JerisLinkHost: service dispatcher failed, err=%lu\n", (unsigned long)e);
        return 1;
    }
    return 0;
}

}  // namespace jlh::service
