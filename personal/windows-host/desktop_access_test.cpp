// JerisLink Windows host: DDA on a thread moved to the input desktop (H7b).
//
// In follow mode the capture thread opens the input desktop
// (OpenInputDesktop), sets itself to it (SetThreadDesktop) and then opens
// DDA there (IDXGIOutput1::DuplicateOutput). The access that desktop is
// opened with decides whether DuplicateOutput is allowed. This test
//  - prints, for each access mask in a list, whether OpenInputDesktop,
//    SetThreadDesktop and DuplicateOutput work on a fresh thread moved to
//    the input desktop with it, and the access the handle was granted
//    (NtQueryObject), for the record;
//  - checks the agent's own paths (desktop_gate_win.hpp,
//    ThreadDesktop::follow): the capture thread's, opened with
//    kCaptureAccess, where DuplicateOutput has to work on the desktop it
//    moved to, and the input thread's, opened with kInputAccess, which has
//    to move there (its duplicate is printed only: input does not capture).
// One duplication is opened and released per row, nothing is captured, no
// input is sent. The first row, the thread's own desktop with no move,
// also tries IDXGIOutput5::DuplicateOutput1 and names the adapter, for the
// record: a hand test on a machine where DDA is denied reads from it
// whether the denial needs a moved thread at all.
//
// Modes:
//  (none)               as the user running it, on its own desktop. Exit 0:
//                       passed, or skipped when DDA does not run on this
//                       machine at all (the thread's own desktop, not
//                       moved, cannot duplicate: the table is still
//                       printed, with no checks); 1: failed.
//  --as-system OUT TAG  run as SYSTEM in session 0 (a scheduled task): starts
//                       this exe again with --child TAG the way the service
//                       starts its agent (its own SYSTEM token moved to the
//                       console session, on WinSta0\Default, no window),
//                       its output to the file OUT, and waits for it. Exit:
//                       the child's, 3 when it could not be started.
//  --child TAG          that child: the same table and check as SYSTEM in
//                       the console session, headed by who and where it
//                       runs. TAG only labels the output.
//  --input-desktop      prints the input desktop's name as this user can
//                       open it ("input=Default"), or "input=? err=N".
//  --lock               locks this session (LockWorkStation): "lock=ok", or
//                       "lock=fail err=N" and exit 1.

#include "desktop_gate_win.hpp"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <sddl.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <cstdio>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failed = 0;
int g_checks = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++g_checks;                                                     \
        if (!(cond)) {                                                  \
            ++g_failed;                                                 \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

template <class T>
void release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

struct Dda {
    HRESULT device = E_FAIL;      // D3D11CreateDevice
    HRESULT duplicate = E_FAIL;   // DuplicateOutput
    HRESULT duplicate1 = E_FAIL;  // IDXGIOutput5::DuplicateOutput1 (BGRA), for the record
    bool found = false;           // an output attached to the desktop
    std::string adapter;          // its adapter's description
};

// One duplication of the first output attached to the desktop, opened and
// released, the way capture.cpp opens it (same device flags and levels).
Dda tryDuplicate() {
    Dda out;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return out;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; !out.found && SUCCEEDED(factory->EnumAdapters1(a, &adapter)); ++a) {
        IDXGIOutput* output = nullptr;
        for (UINT i = 0; !out.found && SUCCEEDED(adapter->EnumOutputs(i, &output)); ++i) {
            DXGI_OUTPUT_DESC od{};
            output->GetDesc(&od);
            if (od.AttachedToDesktop) {
                out.found = true;
                const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                                    D3D_FEATURE_LEVEL_10_0};
                ID3D11Device* device = nullptr;
                ID3D11DeviceContext* ctx = nullptr;
                out.device = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, UINT(std::size(levels)),
                                               D3D11_SDK_VERSION, &device, nullptr, &ctx);
                IDXGIOutput1* out1 = nullptr;
                IDXGIOutputDuplication* dup = nullptr;
                if (SUCCEEDED(out.device) && SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&out1))))
                    out.duplicate = out1->DuplicateOutput(device, &dup);
                release(dup);
                release(out1);
                // The same output through DuplicateOutput1, after the first
                // duplication is released (one per output and process).
                IDXGIOutput5* out5 = nullptr;
                if (SUCCEEDED(out.device) && SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&out5)))) {
                    const DXGI_FORMAT formats[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
                    out.duplicate1 = out5->DuplicateOutput1(device, 0, UINT(sizeof formats / sizeof formats[0]), formats, &dup);
                    release(dup);
                }
                release(out5);
                DXGI_ADAPTER_DESC1 ad{};
                if (SUCCEEDED(adapter->GetDesc1(&ad))) out.adapter = jlh::desktopgate::ascii(ad.Description);
                release(ctx);
                release(device);
            }
            release(output);
        }
        release(adapter);
    }
    release(factory);
    return out;
}

// The access a handle was granted (ObjectBasicInformation), 0 if unknown.
ACCESS_MASK grantedAccess(HANDLE h) {
    struct BasicInformation {
        ULONG attributes;
        ACCESS_MASK grantedAccess;
        ULONG handleCount;
        ULONG pointerCount;
        ULONG reserved[10];
    };
    using QueryObject = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    FARPROC p = ntdll ? GetProcAddress(ntdll, "NtQueryObject") : nullptr;
    if (!p) return 0;
    auto query = reinterpret_cast<QueryObject>(reinterpret_cast<void*>(p));
    BasicInformation info{};
    ULONG got = 0;
    if (query(h, 0 /* ObjectBasicInformation */, &info, sizeof(info), &got) < 0) return 0;
    return info.grantedAccess;
}

struct Row {
    const char* name;
    DWORD flags;
    ACCESS_MASK access;
};

struct Result {
    DWORD openErr = 0;
    DWORD setErr = 0;
    bool opened = false;
    bool moved = false;
    ACCESS_MASK granted = 0;
    std::wstring desktop;
    Dda dda;
};

// On a fresh thread (no windows, no hooks): the input desktop opened with
// `r`, the thread set to it, one duplication tried there.
Result probe(const Row& r) {
    Result out;
    HDESK keep = nullptr;
    std::thread([&] {
        HDESK d = OpenInputDesktop(r.flags, FALSE, r.access);
        if (!d) {
            out.openErr = GetLastError();
            return;
        }
        out.opened = true;
        out.granted = grantedAccess(d);
        out.desktop = jlh::desktopgate::desktopName(d);
        HDESK before = GetThreadDesktop(GetCurrentThreadId());
        if (!SetThreadDesktop(d)) {
            out.setErr = GetLastError();
            CloseDesktop(d);
            return;
        }
        out.moved = true;
        out.dda = tryDuplicate();
        SetThreadDesktop(before);
        keep = d;
    }).join();
    if (keep) CloseDesktop(keep);
    return out;
}

void printRow(const char* name, const Result& r) {
    if (!r.opened) {
        std::printf("  %-34s open=fail err=%lu\n", name, static_cast<unsigned long>(r.openErr));
        return;
    }
    std::string desk = jlh::desktopgate::ascii(r.desktop);
    if (!r.moved) {
        std::printf("  %-34s granted=0x%08lx desktop=%s set=fail err=%lu\n", name,
                    static_cast<unsigned long>(r.granted), desk.c_str(), static_cast<unsigned long>(r.setErr));
        return;
    }
    std::printf("  %-34s granted=0x%08lx desktop=%s device=0x%08lx duplicate=0x%08lx%s\n", name,
                static_cast<unsigned long>(r.granted), desk.c_str(), static_cast<unsigned long>(r.dda.device),
                static_cast<unsigned long>(r.dda.duplicate), SUCCEEDED(r.dda.duplicate) ? " ok" : "");
}

constexpr ACCESS_MASK kNarrow = DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_JOURNALPLAYBACK;
constexpr ACCESS_MASK kAllDesktop = DESKTOP_READOBJECTS | DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU |
                                    DESKTOP_HOOKCONTROL | DESKTOP_JOURNALRECORD | DESKTOP_JOURNALPLAYBACK |
                                    DESKTOP_ENUMERATE | DESKTOP_WRITEOBJECTS | DESKTOP_SWITCHDESKTOP;

std::string sidText(PSID sid) {
    LPWSTR s = nullptr;
    if (!sid || !ConvertSidToStringSidW(sid, &s)) return "?";
    std::string out = jlh::desktopgate::ascii(s);
    LocalFree(s);
    return out;
}

// This process's user, and whether it is LocalSystem.
std::string processUser(bool* system) {
    if (system) *system = false;
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return "?";
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<unsigned char> buf(size ? size : 1);
    std::string out = "?";
    if (size && GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
        PSID sid = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
        out = sidText(sid);
        if (system) *system = IsWellKnownSid(sid, WinLocalSystemSid) != FALSE;
    }
    CloseHandle(token);
    return out;
}

std::string objectName(HANDLE h) {
    wchar_t name[256] = {};
    DWORD got = 0;
    if (!h || !GetUserObjectInformationW(h, UOI_NAME, name, sizeof(name) - sizeof(wchar_t), &got)) return "?";
    return jlh::desktopgate::ascii(name);
}

// The input desktop's name as this process can open it, or why not.
std::string inputDesktop() {
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return "? err=" + std::to_string(GetLastError());
    const std::string name = objectName(d);
    CloseDesktop(d);
    return name;
}

// The table and the follow check; `who` heads the output.
int runProbe(const char* who) {
    bool system = false;
    const std::string user = processUser(&system);
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    std::printf("desktop access and DDA (%s): user=%s system=%d session=%lu winsta=%s thread_desktop=%s input=%s\n",
                who, user.c_str(), system ? 1 : 0, static_cast<unsigned long>(session),
                objectName(GetProcessWindowStation()).c_str(),
                objectName(GetThreadDesktop(GetCurrentThreadId())).c_str(), inputDesktop().c_str());

    // The thread's own desktop, not moved: whether DDA runs here at all.
    Dda base;
    std::thread([&] { base = tryDuplicate(); }).join();
    std::printf("  %-38s device=0x%08lx duplicate=0x%08lx%s duplicate1=0x%08lx adapter=\"%s\"\n",
                "thread not moved", static_cast<unsigned long>(base.device),
                static_cast<unsigned long>(base.duplicate), SUCCEEDED(base.duplicate) ? " ok" : "",
                static_cast<unsigned long>(base.duplicate1), base.adapter.c_str());
    if (!base.found) {
        std::printf("SKIP: no output attached to the desktop\n");
        return 0;
    }

    const Row rows[] = {
        {"READOBJECTS", 0, DESKTOP_READOBJECTS},
        {"READOBJECTS|WRITEOBJECTS", 0, DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS},
        {"READOBJECTS|JOURNALPLAYBACK", 0, DESKTOP_READOBJECTS | DESKTOP_JOURNALPLAYBACK},
        {"READ|WRITE|JOURNALPLAYBACK", 0, kNarrow},
        {"  + ENUMERATE", 0, kNarrow | DESKTOP_ENUMERATE},
        {"  + CREATEWINDOW", 0, kNarrow | DESKTOP_CREATEWINDOW},
        {"  + CREATEMENU", 0, kNarrow | DESKTOP_CREATEMENU},
        {"  + HOOKCONTROL", 0, kNarrow | DESKTOP_HOOKCONTROL},
        {"  + JOURNALRECORD", 0, kNarrow | DESKTOP_JOURNALRECORD},
        {"  + SWITCHDESKTOP", 0, kNarrow | DESKTOP_SWITCHDESKTOP},
        {"  + READ_CONTROL", 0, kNarrow | READ_CONTROL},
        {"  + DF_ALLOWOTHERACCOUNTHOOK", DF_ALLOWOTHERACCOUNTHOOK, kNarrow},
        {"all nine DESKTOP_* rights", 0, kAllDesktop},
        {"  + READ_CONTROL", 0, kAllDesktop | READ_CONTROL},
        {"  + DF_ALLOWOTHERACCOUNTHOOK", DF_ALLOWOTHERACCOUNTHOOK, kAllDesktop},
        {"GENERIC_READ", 0, GENERIC_READ},
        {"GENERIC_WRITE", 0, GENERIC_WRITE},
        {"GENERIC_EXECUTE", 0, GENERIC_EXECUTE},
        {"GENERIC_READ|GENERIC_WRITE", 0, GENERIC_READ | GENERIC_WRITE},
        {"GENERIC_ALL", 0, GENERIC_ALL},
        {"GENERIC_ALL, DF_ALLOWOTHERACCOUNTHOOK", DF_ALLOWOTHERACCOUNTHOOK, GENERIC_ALL},
        {"MAXIMUM_ALLOWED", 0, MAXIMUM_ALLOWED},
    };
    for (const Row& r : rows) printRow(r.name, probe(r));
    // A user whose own desktop cannot duplicate gets the table above only,
    // no checks: it tells a machine where DDA is denied even without a move
    // from one where only a moved thread is denied.
    if (FAILED(base.duplicate) && !system) {
        std::printf("SKIP: DDA does not run on this machine (DuplicateOutput fails on the thread's own desktop)\n");
        return 0;
    }

    // The agent's own paths (desktop_gate_win.hpp, ThreadDesktop::follow),
    // each on a fresh thread: the capture thread's (kCaptureAccess), which
    // has to open DDA on the desktop it moved to, and the input thread's
    // (kInputAccess), which only has to move there (its duplicate is
    // printed for the record).
    struct Path {
        const char* name;
        ACCESS_MASK mask;
        bool needsDda;
    };
    const Path paths[] = {
        {"capture thread (follow)", jlh::desktopgate::kCaptureAccess, true},
        {"input thread (follow)", jlh::desktopgate::kInputAccess, false},
    };
    for (const Path& p : paths) {
        DWORD err = 0;
        bool followed = false;
        ACCESS_MASK granted = 0;
        std::wstring name;
        Dda viaFollow;
        std::thread([&] {
            jlh::desktopgate::ThreadDesktop& t = jlh::desktopgate::threadDesktop();
            followed = t.follow(std::wstring(), err, p.mask);
            name = t.name;
            if (followed) {
                granted = grantedAccess(t.opened);
                viaFollow = tryDuplicate();
            }
        }).join();
        std::printf("  %-38s follow=%s err=%lu granted=0x%08lx desktop=%s duplicate=0x%08lx%s\n", p.name,
                    followed ? "ok" : "fail", static_cast<unsigned long>(err), static_cast<unsigned long>(granted),
                    jlh::desktopgate::ascii(name).c_str(), static_cast<unsigned long>(viaFollow.duplicate),
                    SUCCEEDED(viaFollow.duplicate) ? " ok" : "");
        CHECK(followed);
        if (p.needsDda) CHECK(SUCCEEDED(viaFollow.duplicate));
    }

    if (g_failed) {
        std::printf("JerisLinkHostDesktopTest (%s): %d of %d checks FAILED\n", who, g_failed, g_checks);
        return 1;
    }
    std::printf("JerisLinkHostDesktopTest (%s): %d checks, 0 failed\n", who, g_checks);
    return 0;
}

std::wstring quoted(const std::wstring& s) { return L"\"" + s + L"\""; }

// --as-system: this exe again as --child, as SYSTEM in the console session
// on WinSta0\Default (as host_service_win.cpp starts the agent), its
// output to `out`.
int launchAsSystem(const std::wstring& out, const std::wstring& tag) {
    HANDLE file = INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    file = CreateFileW(out.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 3;
    auto say = [&](const std::string& line) {
        DWORD wrote = 0;
        const std::string l = line + "\r\n";
        WriteFile(file, l.data(), DWORD(l.size()), &wrote, nullptr);
    };
    auto fail = [&](const char* step) {
        say(std::string("launcher: FAIL step=") + step + " err=" + std::to_string(GetLastError()));
        say("launcher: done exit=3");
        CloseHandle(file);
        return 3;
    };
    bool system = false;
    const std::string user = processUser(&system);
    DWORD mine = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &mine);
    const DWORD console = WTSGetActiveConsoleSessionId();
    say("launcher: user=" + user + " session=" + std::to_string(mine) + " console=" + std::to_string(console));
    if (!system) return fail("not_system");
    if (console == 0xFFFFFFFF) return fail("no_console");
    HANDLE self = nullptr, primary = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &self)) return fail("open_token");
    const DWORD want = TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT |
                       TOKEN_ADJUST_SESSIONID;
    const BOOL dup = DuplicateTokenEx(self, want, nullptr, SecurityImpersonation, TokenPrimary, &primary);
    CloseHandle(self);
    if (!dup) return fail("duplicate_token");
    DWORD session = console;
    if (!SetTokenInformation(primary, TokenSessionId, &session, sizeof(session))) {
        CloseHandle(primary);
        return fail("session_id");
    }
    wchar_t exe[MAX_PATH + 1] = {};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        CloseHandle(primary);
        return fail("module_name");
    }
    std::wstring cmd = quoted(exe) + L" --child " + quoted(tag);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    wchar_t desktop[] = L"winsta0\\default";
    si.lpDesktop = desktop;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = file;
    si.hStdError = file;
    PROCESS_INFORMATION pi{};
    const BOOL made = CreateProcessAsUserW(primary, exe, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                           nullptr, nullptr, &si, &pi);
    const DWORD madeErr = GetLastError();
    CloseHandle(primary);
    if (!made) {
        SetLastError(madeErr);
        return fail("create_process");
    }
    CloseHandle(pi.hThread);
    DWORD code = 3;
    if (WaitForSingleObject(pi.hProcess, 120000) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 3);
        WaitForSingleObject(pi.hProcess, 5000);
        say("launcher: child timed out (120 s), ended");
    } else if (!GetExitCodeProcess(pi.hProcess, &code)) {
        code = 3;
    }
    CloseHandle(pi.hProcess);
    say("launcher: done exit=" + std::to_string(code));
    CloseHandle(file);
    return int(code);
}

}  // namespace

int main() {
    // Same DPI awareness as the host, so the duplication calls (DuplicateOutput1
    // wants per-monitor awareness) see what the host sees.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 3;
    const std::vector<std::wstring> args(argv + 1, argv + argc);
    LocalFree(argv);
    const std::wstring mode = args.empty() ? L"" : args[0];
    if (mode == L"--as-system" && args.size() == 3) return launchAsSystem(args[1], args[2]);
    if (mode == L"--child" && args.size() == 2) {
        setvbuf(stdout, nullptr, _IONBF, 0);
        const std::string tag = "SYSTEM, " + jlh::desktopgate::ascii(args[1]);
        return runProbe(tag.c_str());
    }
    if (mode == L"--input-desktop" && args.size() == 1) {
        std::printf("input=%s\n", inputDesktop().c_str());
        return 0;
    }
    if (mode == L"--lock" && args.size() == 1) {
        if (LockWorkStation()) {
            std::printf("lock=ok\n");
            return 0;
        }
        std::printf("lock=fail err=%lu\n", static_cast<unsigned long>(GetLastError()));
        return 1;
    }
    if (!args.empty()) {
        std::printf(
            "usage: JerisLinkHostDesktopTest [--as-system OUT TAG | --child TAG | --input-desktop | --lock]\n");
        return 64;
    }
    return runProbe("this user");
}
