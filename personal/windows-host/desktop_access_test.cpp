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
//  - checks the capture thread's own path (desktop_gate_win.hpp,
//    ThreadDesktop::follow): DuplicateOutput has to work on the desktop it
//    moved to.
// Runs on the runner's own desktop as the runner's user: one duplication is
// opened and released per row, nothing is captured, no input is sent.
// Exit 0: passed, or skipped when DDA does not run on this machine at all
// (the thread's own desktop, not moved, cannot duplicate); 1: failed.

#include "desktop_gate_win.hpp"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <cstdio>
#include <iterator>
#include <string>
#include <thread>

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
    HRESULT device = E_FAIL;     // D3D11CreateDevice
    HRESULT duplicate = E_FAIL;  // DuplicateOutput
    bool found = false;          // an output attached to the desktop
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

}  // namespace

int main() {
    // The thread's own desktop, not moved: whether DDA runs here at all.
    Dda base;
    std::thread([&] { base = tryDuplicate(); }).join();
    std::printf("desktop access and DDA\n  %-34s device=0x%08lx duplicate=0x%08lx%s\n", "thread not moved",
                static_cast<unsigned long>(base.device), static_cast<unsigned long>(base.duplicate),
                SUCCEEDED(base.duplicate) ? " ok" : "");
    if (!base.found || FAILED(base.duplicate)) {
        std::printf("SKIP: DDA does not run on this machine (no output attached, or DuplicateOutput fails on "
                    "the thread's own desktop)\n");
        return 0;
    }

    const Row rows[] = {
        {"READOBJECTS", 0, DESKTOP_READOBJECTS},
        {"READ|WRITE|JOURNALPLAYBACK", 0, kNarrow},
        {"  + ENUMERATE", 0, kNarrow | DESKTOP_ENUMERATE},
        {"  + CREATEWINDOW", 0, kNarrow | DESKTOP_CREATEWINDOW},
        {"  + CREATEMENU", 0, kNarrow | DESKTOP_CREATEMENU},
        {"  + HOOKCONTROL", 0, kNarrow | DESKTOP_HOOKCONTROL},
        {"  + JOURNALRECORD", 0, kNarrow | DESKTOP_JOURNALRECORD},
        {"  + SWITCHDESKTOP", 0, kNarrow | DESKTOP_SWITCHDESKTOP},
        {"  + READ_CONTROL", 0, kNarrow | READ_CONTROL},
        {"  + DF_ALLOWOTHERACCOUNTHOOK", DF_ALLOWOTHERACCOUNTHOOK, kNarrow},
        {"GENERIC_READ", 0, GENERIC_READ},
        {"GENERIC_WRITE", 0, GENERIC_WRITE},
        {"GENERIC_EXECUTE", 0, GENERIC_EXECUTE},
        {"GENERIC_READ|GENERIC_WRITE", 0, GENERIC_READ | GENERIC_WRITE},
        {"GENERIC_ALL", 0, GENERIC_ALL},
        {"GENERIC_ALL, DF_ALLOWOTHERACCOUNTHOOK", DF_ALLOWOTHERACCOUNTHOOK, GENERIC_ALL},
        {"MAXIMUM_ALLOWED", 0, MAXIMUM_ALLOWED},
    };
    for (const Row& r : rows) printRow(r.name, probe(r));

    // The capture thread's own path: follow() (follow mode's capture
    // thread, desktop_gate_win.hpp), then DDA on the desktop it moved to.
    DWORD err = 0;
    bool followed = false;
    std::wstring name;
    Dda viaFollow;
    std::thread([&] {
        jlh::desktopgate::ThreadDesktop& t = jlh::desktopgate::threadDesktop();
        followed = t.follow(std::wstring(), err);
        name = t.name;
        if (followed) viaFollow = tryDuplicate();
    }).join();
    std::printf("  %-34s follow=%s err=%lu desktop=%s duplicate=0x%08lx%s\n", "capture thread (follow)",
                followed ? "ok" : "fail", static_cast<unsigned long>(err), jlh::desktopgate::ascii(name).c_str(),
                static_cast<unsigned long>(viaFollow.duplicate), SUCCEEDED(viaFollow.duplicate) ? " ok" : "");
    CHECK(followed);
    CHECK(SUCCEEDED(viaFollow.duplicate));

    if (g_failed) {
        std::printf("JerisLinkHostDesktopTest: %d of %d checks FAILED\n", g_failed, g_checks);
        return 1;
    }
    std::printf("JerisLinkHostDesktopTest: %d checks, 0 failed\n", g_checks);
    return 0;
}
