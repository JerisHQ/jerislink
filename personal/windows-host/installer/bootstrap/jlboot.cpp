// JerisLink host setup bootstrapper and uninstall helper (review of #107,
// round 5, item 3).
//
// Inno Setup's loader writes setup.tmp into a folder it makes in %TMP% and
// starts it from there before any script runs (SetupLdr.dpr: CreateTempDir,
// then ExecAndWait), and its uninstaller copies itself to _unins.tmp in a
// folder it makes in %TMP% and runs that copy (Setup.Uninstall.pas,
// RunFirstPhase). Elevated, Inno locks that folder down only on a local
// volume that keeps ACLs (SetupLdrAndSetup.InstFunc.pas, CreateSafeDirectory),
// and the user's own TEMP folder lets the user rename it away.
//
// Built twice from this file:
// - JerisLinkHostSetup (JL_BOOT_SETUP): the setup that is published. It
//   carries the Inno Setup setup (RCDATA 101) and the SHA-256 it was built
//   with.
// - JerisLinkHostUninstall: installed next to unins000.exe; the Apps entry
//   runs it.
// Each makes a folder in Windows' own Temp folder that only SYSTEM and
// Administrators may open (owner Administrators, protected DACL, read back
// through a handle that is kept open), and runs the Inno Setup setup (written
// there and checked against its SHA-256) or unins000.exe with TMP and TEMP on
// that folder and that folder as the current one, so Inno makes its own
// folders in there. DLLs come from System32 only.
//
// Exit codes: the setup's or the uninstaller's own, else
//   21 not run as an administrator
//   22 the run folder could not be made or is not locked down
//   23 the setup could not be written there, or its SHA-256 is not the one
//      this exe was built with
//   24 the setup or the uninstaller could not be started
//   25 bad command line; or (uninstall) no unins000.exe next to this exe, or
//      its folder or files may be changed by someone other than SYSTEM,
//      Administrators and TrustedInstaller
//   26 the DLL search could not be limited to System32
//
// /BOOTLOG=<file> writes what it did to a new file (UTF-8).

#include <windows.h>
#include <sddl.h>
#include <aclapi.h>
#include <bcrypt.h>

#include <algorithm>
#include <string>
#include <type_traits>
#include <vector>

#ifdef JL_BOOT_SETUP
#include "jlboot_payload.h"  // JL_PAYLOAD_SHA256, written by CMakeLists.txt
#define JL_BOOT_TITLE L"JerisLink Host Setup"
#else
#define JL_BOOT_TITLE L"JerisLink Host Uninstall"
#endif

namespace {

constexpr int kExitNotAdmin = 21;
constexpr int kExitRunFolder = 22;
constexpr int kExitPayload = 23;
constexpr int kExitStart = 24;
constexpr int kExitArgs = 25;
constexpr int kExitDllSearch = 26;

constexpr int kPayloadId = 101;

// Owner Administrators; SYSTEM and Administrators full control, passed on to
// files and folders made in it; nothing inherited from Windows\Temp.
constexpr wchar_t kRunFolderSddl[] = L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
constexpr wchar_t kTrustedInstaller[] = L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464";

HANDLE g_log = INVALID_HANDLE_VALUE;
bool g_quiet = false;

void Log(const std::wstring& line) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    std::wstring s = line + L"\r\n";
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return;
    std::string u(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), u.data(), n, nullptr, nullptr);
    DWORD written = 0;
    WriteFile(g_log, u.data(), static_cast<DWORD>(u.size()), &written, nullptr);
}

std::wstring ErrorText(DWORD e) {
    wchar_t* buf = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, e, 0, reinterpret_cast<wchar_t*>(&buf), 0, nullptr);
    std::wstring s = L"error " + std::to_wstring(e);
    if (n && buf) {
        std::wstring m(buf, n);
        while (!m.empty() && (m.back() == L'\r' || m.back() == L'\n' || m.back() == L' ')) m.pop_back();
        s += L": " + m;
    }
    if (buf) LocalFree(buf);
    return s;
}

std::wstring LastError() { return ErrorText(GetLastError()); }

// The message box comes from user32.dll, loaded from System32 only when it is
// needed (this exe imports only KERNEL32 and ADVAPI32).
int Fail(int code, const std::wstring& why) {
    Log(L"error: " + why);
    Log(L"exit code " + std::to_wstring(code));
    if (!g_quiet) {
        HMODULE user32 = LoadLibraryExW(L"user32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (user32) {
            using MessageBoxWFn = int(WINAPI*)(HWND, LPCWSTR, LPCWSTR, UINT);
            auto box = reinterpret_cast<MessageBoxWFn>(reinterpret_cast<void*>(GetProcAddress(user32, "MessageBoxW")));
            if (box) box(nullptr, why.c_str(), JL_BOOT_TITLE, MB_OK | MB_ICONERROR);
        }
    }
    return code;
}

bool SameText(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool StartsWithText(const std::wstring& s, const std::wstring& prefix) {
    return s.size() >= prefix.size() && SameText(s.substr(0, prefix.size()), prefix);
}

// ---------------------------------------------------------------------------
// Command line, split the way Inno Setup splits it (Shared.CommonFunc.pas,
// GetParamStr): an argument runs to the first character <= ' ' outside
// quotes, and a quote toggles quoting and is dropped. Everything but
// /BOOTLOG= goes to Inno as it came.

struct Arg {
    std::wstring raw;
    std::wstring value;
};

const wchar_t* NextArg(const wchar_t* p, Arg& a) {
    const wchar_t* start = p;
    bool quoted = false;
    while (*p && (*p > L' ' || quoted)) {
        if (*p == L'"')
            quoted = !quoted;
        else
            a.value.push_back(*p);
        ++p;
    }
    a.raw.assign(start, p);
    while (*p && *p <= L' ') ++p;
    return p;
}

struct CommandLine {
    std::wstring tail;     // for Inno, /BOOTLOG= taken out
    std::wstring bootLog;  // empty: no log
    bool quiet = false;
    bool bad = false;
};

CommandLine ParseCommandLine(const wchar_t* line) {
    CommandLine c;
    Arg self;
    const wchar_t* p = NextArg(line, self);
    while (*p) {
        Arg a;
        p = NextArg(p, a);
        if (StartsWithText(a.value, L"/BOOTLOG=")) {
            c.bootLog = a.value.substr(9);
            if (c.bootLog.empty()) c.bad = true;
            continue;
        }
        if (SameText(a.value, L"/SILENT") || SameText(a.value, L"/VERYSILENT") || SameText(a.value, L"/SUPPRESSMSGBOXES"))
            c.quiet = true;
        if (!c.tail.empty()) c.tail += L' ';
        c.tail += a.raw;
    }
    return c;
}

// ---------------------------------------------------------------------------
// BCrypt, loaded from System32 when needed.

struct Bcrypt {
    decltype(&BCryptOpenAlgorithmProvider) open = nullptr;
    decltype(&BCryptCloseAlgorithmProvider) close = nullptr;
    decltype(&BCryptCreateHash) createHash = nullptr;
    decltype(&BCryptHashData) hashData = nullptr;
    decltype(&BCryptFinishHash) finishHash = nullptr;
    decltype(&BCryptDestroyHash) destroyHash = nullptr;
    decltype(&BCryptGenRandom) genRandom = nullptr;

    bool Load(std::wstring& why) {
        HMODULE dll = LoadLibraryExW(L"bcrypt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) {
            why = L"bcrypt.dll could not be loaded from System32 (" + LastError() + L")";
            return false;
        }
        auto get = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(reinterpret_cast<void*>(GetProcAddress(dll, name)));
            return fn != nullptr;
        };
        if (!get(open, "BCryptOpenAlgorithmProvider") || !get(close, "BCryptCloseAlgorithmProvider") ||
            !get(createHash, "BCryptCreateHash") || !get(hashData, "BCryptHashData") ||
            !get(finishHash, "BCryptFinishHash") || !get(destroyHash, "BCryptDestroyHash") ||
            !get(genRandom, "BCryptGenRandom")) {
            why = L"bcrypt.dll lacks a BCrypt function this exe needs";
            return false;
        }
        return true;
    }
};

Bcrypt g_bcrypt;

std::wstring Hex(const unsigned char* p, size_t n) {
    static const wchar_t digits[] = L"0123456789abcdef";
    std::wstring s;
    for (size_t i = 0; i < n; ++i) {
        s.push_back(digits[p[i] >> 4]);
        s.push_back(digits[p[i] & 15]);
    }
    return s;
}

bool RandomHex(size_t bytes, std::wstring& out, std::wstring& why) {
    std::vector<unsigned char> b(bytes);
    NTSTATUS st = g_bcrypt.genRandom(nullptr, b.data(), static_cast<ULONG>(b.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (st < 0) {
        why = L"BCryptGenRandom failed (NTSTATUS " + std::to_wstring(static_cast<unsigned long>(st)) + L")";
        return false;
    }
    out = Hex(b.data(), b.size());
    return true;
}

// SHA-256 of what the handle reads from its start.
bool Sha256OfHandle(HANDLE h, std::wstring& hex, std::wstring& why) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (g_bcrypt.open(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        why = L"SHA-256 is not available";
        return false;
    }
    if (g_bcrypt.createHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
        std::vector<unsigned char> buf(1 << 20);
        LARGE_INTEGER zero{};
        if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN)) {
            why = L"the setup could not be read (" + LastError() + L")";
        } else {
            for (;;) {
                DWORD got = 0;
                if (!ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
                    why = L"the setup could not be read (" + LastError() + L")";
                    break;
                }
                if (got == 0) {
                    unsigned char digest[32];
                    if (g_bcrypt.finishHash(hash, digest, sizeof digest, 0) >= 0) {
                        hex = Hex(digest, sizeof digest);
                        ok = true;
                    } else {
                        why = L"SHA-256 failed";
                    }
                    break;
                }
                if (g_bcrypt.hashData(hash, buf.data(), got, 0) < 0) {
                    why = L"SHA-256 failed";
                    break;
                }
            }
        }
        g_bcrypt.destroyHash(hash);
    } else {
        why = L"SHA-256 failed";
    }
    g_bcrypt.close(alg, 0);
    return ok;
}

// ---------------------------------------------------------------------------
// Handles and security.

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE v) : h(v) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { Close(); }
    void Close() {
        if (h != INVALID_HANDLE_VALUE && h != nullptr) CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
    void Reset(HANDLE v) {
        Close();
        h = v;
    }
    bool Ok() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

// The path Windows has for the handle, without the \\?\ in front.
bool FinalPath(HANDLE h, std::wstring& out) {
    std::vector<wchar_t> buf(MAX_PATH + 1);
    for (;;) {
        DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n == 0) return false;
        if (n < buf.size()) {
            out.assign(buf.data(), n);
            break;
        }
        buf.resize(n + 1);
    }
    if (StartsWithText(out, L"\\\\?\\UNC\\")) return true;  // never equal to a local path
    if (StartsWithText(out, L"\\\\?\\")) out.erase(0, 4);
    return true;
}

struct Sid {
    std::vector<unsigned char> b;
    PSID Get() { return b.empty() ? nullptr : b.data(); }
};

Sid WellKnown(WELL_KNOWN_SID_TYPE t) {
    Sid s;
    DWORD n = SECURITY_MAX_SID_SIZE;
    s.b.resize(n);
    if (!CreateWellKnownSid(t, nullptr, s.b.data(), &n)) s.b.clear();
    return s;
}

Sid FromString(const wchar_t* text) {
    Sid s;
    PSID p = nullptr;
    if (ConvertStringSidToSidW(text, &p)) {
        DWORD n = GetLengthSid(p);
        s.b.assign(static_cast<unsigned char*>(p), static_cast<unsigned char*>(p) + n);
        LocalFree(p);
    }
    return s;
}

std::wstring SidText(PSID sid) {
    wchar_t* s = nullptr;
    std::wstring out = L"?";
    if (sid && ConvertSidToStringSidW(sid, &s)) {
        out = s;
        LocalFree(s);
    }
    return out;
}

struct Security {
    PSECURITY_DESCRIPTOR sd = nullptr;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    ~Security() {
        if (sd) LocalFree(sd);
    }
    bool Read(HANDLE h, std::wstring& why) {
        DWORD e = GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner,
                                  nullptr, &dacl, nullptr, &sd);
        if (e != ERROR_SUCCESS) {
            why = L"its permissions could not be read (" + ErrorText(e) + L")";
            return false;
        }
        return true;
    }
    std::wstring Sddl() const {
        wchar_t* s = nullptr;
        std::wstring out = L"?";
        if (ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1,
                                                                 OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &s, nullptr)) {
            out = s;
            LocalFree(s);
        }
        return out;
    }
};

bool IsAdministrator() {
    Sid admins = WellKnown(WinBuiltinAdministratorsSid);
    BOOL member = FALSE;
    return admins.Get() && CheckTokenMembership(nullptr, admins.Get(), &member) && member;
}

// ---------------------------------------------------------------------------
// The run folder: %windir%\Temp\JerisLinkHostBoot-<128 random bits>. Users
// may make entries in Windows\Temp but may not delete or rename another's;
// a name that is there already is never used.

struct RunFolder {
    std::wstring path;
    Handle h;  // kept open, without FILE_SHARE_DELETE, until it is removed
};

bool CheckRunFolder(RunFolder& rf, std::wstring& sddl, std::wstring& why) {
    BY_HANDLE_FILE_INFORMATION fi{};
    if (!GetFileInformationByHandle(rf.h.h, &fi)) {
        why = L"it could not be read (" + LastError() + L")";
        return false;
    }
    if (!(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        why = L"it is not a plain folder";
        return false;
    }
    std::wstring final;
    if (!FinalPath(rf.h.h, final) || !SameText(final, rf.path)) {
        why = L"Windows has it at " + final;
        return false;
    }
    Security sec;
    if (!sec.Read(rf.h.h, why)) return false;
    sddl = sec.Sddl();
    Sid system = WellKnown(WinLocalSystemSid);
    Sid admins = WellKnown(WinBuiltinAdministratorsSid);
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (!system.Get() || !admins.Get() || !GetSecurityDescriptorControl(sec.sd, &control, &revision)) {
        why = L"its permissions could not be read";
        return false;
    }
    bool good = sec.owner && EqualSid(sec.owner, admins.Get()) && (control & SE_DACL_PROTECTED) && sec.dacl &&
                sec.dacl->AceCount == 2;
    bool seenSystem = false, seenAdmins = false;
    for (DWORD i = 0; good && i < sec.dacl->AceCount; ++i) {
        ACE_HEADER* ace = nullptr;
        if (!GetAce(sec.dacl, i, reinterpret_cast<void**>(&ace)) || ace->AceType != ACCESS_ALLOWED_ACE_TYPE ||
            ace->AceFlags != (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) {
            good = false;
            break;
        }
        auto* allowed = reinterpret_cast<ACCESS_ALLOWED_ACE*>(ace);
        PSID sid = &allowed->SidStart;
        if (allowed->Mask != FILE_ALL_ACCESS) good = false;
        else if (EqualSid(sid, system.Get()) && !seenSystem) seenSystem = true;
        else if (EqualSid(sid, admins.Get()) && !seenAdmins) seenAdmins = true;
        else good = false;
    }
    if (!good || !seenSystem || !seenAdmins) {
        why = L"it is not locked down (" + sddl + L")";
        return false;
    }
    return true;
}

#ifdef JL_BOOT_TEST_HOOKS
// CI only (cmake -DJL_BOOT_TEST_HOOKS=ON; build-setup.ps1 never sets it, so
// no exe that ships has this): with JL_BOOT_TEST_HANDOFF=<file> set, once
// the run folder is made its path goes to <file> (UTF-16LE), and this waits
// up to 60 s for <file>.go, so a test can change what is at that path before
// it is opened and checked.
void TestHandoff(const std::wstring& path) {
    wchar_t file[1024];
    DWORD n = GetEnvironmentVariableW(L"JL_BOOT_TEST_HANDOFF", file, 1024);
    if (n == 0 || n >= 1024) return;
    std::wstring f(file, n), tmp = f + L".tmp", go = f + L".go";
    {
        Handle out(CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        DWORD written = 0;
        if (!out.Ok() || !WriteFile(out.h, path.data(), static_cast<DWORD>(path.size() * sizeof(wchar_t)), &written, nullptr)) {
            Log(L"test hook: " + tmp + L" could not be written (" + LastError() + L")");
            return;
        }
    }
    if (!MoveFileExW(tmp.c_str(), f.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        Log(L"test hook: " + f + L" could not be made (" + LastError() + L")");
        return;
    }
    Log(L"test hook: handed over " + path);
    for (int i = 0; i < 600; ++i) {
        if (GetFileAttributesW(go.c_str()) != INVALID_FILE_ATTRIBUTES) {
            Log(L"test hook: go");
            return;
        }
        Sleep(100);
    }
    Log(L"test hook: no go after 60 s");
}
#endif

bool MakeRunFolder(RunFolder& rf, std::wstring& why) {
    wchar_t win[MAX_PATH + 1];
    UINT n = GetSystemWindowsDirectoryW(win, MAX_PATH + 1);
    if (n == 0 || n > MAX_PATH) {
        why = L"the Windows folder could not be found (" + LastError() + L")";
        return false;
    }
    std::wstring id;
    if (!RandomHex(16, id, why)) return false;
    std::wstring windows(win, n);
    while (!windows.empty() && windows.back() == L'\\') windows.pop_back();
    rf.path = windows + L"\\Temp\\JerisLinkHostBoot-" + id;

    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kRunFolderSddl, SDDL_REVISION_1, &sd, nullptr)) {
        why = L"its permissions could not be made (" + LastError() + L")";
        return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    BOOL made = CreateDirectoryW(rf.path.c_str(), &sa);
    DWORD e = GetLastError();
    LocalFree(sd);
    if (!made) {
        why = rf.path + L" could not be made (" + ErrorText(e) + L")";
        rf.path.clear();
        return false;
    }
#ifdef JL_BOOT_TEST_HOOKS
    TestHandoff(rf.path);
#endif
    rf.h.Reset(CreateFileW(rf.path.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!rf.h.Ok()) {
        why = rf.path + L" could not be opened (" + LastError() + L")";
        return false;
    }
    std::wstring sddl;
    if (!CheckRunFolder(rf, sddl, why)) {
        why = rf.path + L": " + why;
        return false;
    }
    Log(L"run folder: " + rf.path + L" " + sddl);
    return true;
}

void MarkAtRestart(const std::wstring& path) {
    if (MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
        Log(L"marked for deletion at restart: " + path);
    else
        Log(L"could not delete or mark for deletion at restart: " + path + L" (" + LastError() + L")");
}

// Deletes a folder and what is in it. A link (reparse point) is deleted
// itself, never followed. What cannot be deleted now is deleted when
// Windows restarts (what is in a folder before the folder). Returns whether
// all of it is gone now.
bool RemoveTree(const std::wstring& dir) {
    bool all = true;
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            std::wstring p = dir + L"\\" + name;
            bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            bool isLink = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            if (isDir && !isLink) {
                if (!RemoveTree(p)) all = false;
                continue;
            }
            if (!isLink && (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY)) SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (!(isDir ? RemoveDirectoryW(p.c_str()) : DeleteFileW(p.c_str()))) {
                MarkAtRestart(p);
                all = false;
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    if (!RemoveDirectoryW(dir.c_str())) {
        MarkAtRestart(dir);
        all = false;
    }
    return all;
}

// Everything in the folder and the folder itself, deleted when Windows
// restarts (used while Inno's uninstaller still runs from it).
void MarkTreeAtRestart(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            std::wstring p = dir + L"\\" + name;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                MarkTreeAtRestart(p);
            else
                MarkAtRestart(p);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    MarkAtRestart(dir);
}

void RemoveRunFolder(RunFolder& rf) {
    if (rf.path.empty()) return;
    rf.h.Close();
    if (RemoveTree(rf.path)) Log(L"removed run folder " + rf.path);
}

// ---------------------------------------------------------------------------
// Starting Inno: this process's environment with TMP and TEMP on the run
// folder (sorted by name, as CreateProcess wants it), the run folder as the
// current folder, no handle passed on.

std::wstring VarName(const std::wstring& v) {
    size_t eq = v.find(L'=', 1);  // "=C:=C:\..." names start with '='
    return eq == std::wstring::npos ? v : v.substr(0, eq);
}

std::vector<wchar_t> ChildEnvironment(const std::wstring& temp) {
    std::vector<std::wstring> vars;
    LPWCH env = GetEnvironmentStringsW();
    if (env) {
        for (const wchar_t* p = env; *p; p += wcslen(p) + 1) {
            std::wstring v(p);
            std::wstring name = VarName(v);
            if (SameText(name, L"TMP") || SameText(name, L"TEMP")) continue;
            vars.push_back(v);
        }
        FreeEnvironmentStringsW(env);
    }
    vars.push_back(L"TEMP=" + temp);
    vars.push_back(L"TMP=" + temp);
    std::stable_sort(vars.begin(), vars.end(), [](const std::wstring& a, const std::wstring& b) {
        std::wstring na = VarName(a), nb = VarName(b);
        return CompareStringOrdinal(na.c_str(), static_cast<int>(na.size()), nb.c_str(), static_cast<int>(nb.size()), TRUE) ==
               CSTR_LESS_THAN;
    });
    std::vector<wchar_t> block;
    for (const auto& v : vars) {
        block.insert(block.end(), v.begin(), v.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

bool Start(const std::wstring& exe, const std::wstring& tail, const RunFolder& rf, PROCESS_INFORMATION& pi, std::wstring& why) {
    std::wstring cmd = L"\"" + exe + L"\"";
    if (!tail.empty()) cmd += L" " + tail;
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    std::vector<wchar_t> env = ChildEnvironment(rf.path);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    if (!CreateProcessW(exe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE, CREATE_UNICODE_ENVIRONMENT, env.data(),
                        rf.path.c_str(), &si, &pi)) {
        why = exe + L" could not be started (" + LastError() + L")";
        return false;
    }
    CloseHandle(pi.hThread);
    return true;
}

DWORD WaitFor(HANDLE process) {
    WaitForSingleObject(process, INFINITE);
    DWORD code = 1;
    if (!GetExitCodeProcess(process, &code)) code = 1;
    CloseHandle(process);
    return code;
}

#ifdef JL_BOOT_SETUP
// ---------------------------------------------------------------------------
// Setup: the Inno Setup setup this exe carries, written to the run folder,
// read back through a handle that lets no one write, rename or delete it
// (kept open while it runs) and checked against the SHA-256 built in.

int RunSetup(const CommandLine& cl) {
    RunFolder rf;
    std::wstring why;
    if (!MakeRunFolder(rf, why)) {
        int code = Fail(kExitRunFolder, L"No locked-down folder to run Setup from: " + why);
        if (!rf.path.empty()) RemoveRunFolder(rf);
        return code;
    }
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(kPayloadId), RT_RCDATA);
    HGLOBAL loaded = res ? LoadResource(nullptr, res) : nullptr;
    const void* data = loaded ? LockResource(loaded) : nullptr;
    DWORD size = res ? SizeofResource(nullptr, res) : 0;
    std::wstring inner = rf.path + L"\\JerisLinkHostInnoSetup.exe";
    if (!data || size == 0) {
        int code = Fail(kExitPayload, L"This setup carries no Inno Setup setup.");
        RemoveRunFolder(rf);
        return code;
    }
    {
        Handle out(CreateFileW(inner.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        bool ok = out.Ok();
        if (!ok) why = inner + L" could not be made (" + LastError() + L")";
        const char* p = static_cast<const char*>(data);
        DWORD left = size;
        while (ok && left) {
            DWORD written = 0;
            if (!WriteFile(out.h, p, left, &written, nullptr) || written == 0) {
                why = inner + L" could not be written (" + LastError() + L")";
                ok = false;
                break;
            }
            p += written;
            left -= written;
        }
        if (!ok) {
            out.Close();
            int code = Fail(kExitPayload, why);
            RemoveRunFolder(rf);
            return code;
        }
    }
    Handle check(CreateFileW(inner.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    std::wstring got, final;
    BY_HANDLE_FILE_INFORMATION fi{};
    bool ok = check.Ok();
    if (!ok) {
        why = inner + L" could not be opened (" + LastError() + L")";
    } else if (!GetFileInformationByHandle(check.h, &fi) ||
               (fi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || fi.nNumberOfLinks != 1 ||
               !FinalPath(check.h, final) || !SameText(final, inner)) {
        why = inner + L" is not the plain file this setup wrote";
        ok = false;
    } else if (!Sha256OfHandle(check.h, got, why)) {
        ok = false;
    }
    if (!ok) {
        check.Close();
        int code = Fail(kExitPayload, why);
        RemoveRunFolder(rf);
        return code;
    }
    const std::wstring want = JL_PAYLOAD_SHA256;
    if (got != want) {
        Log(L"payload sha256 mismatch: got " + got + L", built with " + want);
        check.Close();
        int code = Fail(kExitPayload, L"The Inno Setup setup in " + inner + L" is not the one this setup was built with (SHA-256 " + got +
                                          L", built with " + want + L"). Nothing was run.");
        RemoveRunFolder(rf);
        return code;
    }
    Log(L"payload sha256 ok " + got);
    PROCESS_INFORMATION pi{};
    if (!Start(inner, cl.tail, rf, pi, why)) {
        check.Close();
        int code = Fail(kExitStart, why);
        RemoveRunFolder(rf);
        return code;
    }
    DWORD code = WaitFor(pi.hProcess);
    Log(L"setup exit code " + std::to_wstring(code));
    check.Close();
    RemoveRunFolder(rf);
    return static_cast<int>(code);
}
#else
// ---------------------------------------------------------------------------
// Uninstall: unins000.exe next to this exe, once that folder, unins000.exe
// and unins000.dat are checked: plain (no link, no hard link), owned by
// SYSTEM, Administrators or TrustedInstaller, and no one else may change
// them. Inno's first phase copies itself into the run folder and ends once
// its copy (the second phase) has removed the files; the second phase goes
// on from there, so what is in the run folder then is deleted when Windows
// restarts.

bool OnlyAdminsMayChange(HANDLE h, const std::wstring& what, std::wstring& why) {
    Security sec;
    if (!sec.Read(h, why)) {
        why = what + L": " + why;
        return false;
    }
    Sid system = WellKnown(WinLocalSystemSid);
    Sid admins = WellKnown(WinBuiltinAdministratorsSid);
    Sid ownerRights = WellKnown(WinCreatorOwnerRightsSid);
    Sid trusted = FromString(kTrustedInstaller);
    if (!system.Get() || !admins.Get() || !ownerRights.Get() || !trusted.Get()) {
        why = L"the accounts to check " + what + L" against could not be made";
        return false;
    }
    auto isAdminAccount = [&](PSID s) { return EqualSid(s, system.Get()) || EqualSid(s, admins.Get()) || EqualSid(s, trusted.Get()); };
    if (!sec.owner || !isAdminAccount(sec.owner)) {
        why = what + L" is owned by " + SidText(sec.owner);
        return false;
    }
    if (!sec.dacl) {
        why = what + L" has no DACL (anyone may change it)";
        return false;
    }
    // As host-setup.ps1 (Get-UntrustedChange) has it, and deleting what is
    // in a folder.
    const DWORD writeMask = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_DELETE_CHILD | FILE_WRITE_ATTRIBUTES | DELETE |
                            WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
    for (DWORD i = 0; i < sec.dacl->AceCount; ++i) {
        ACE_HEADER* ace = nullptr;
        if (!GetAce(sec.dacl, i, reinterpret_cast<void**>(&ace))) {
            why = what + L": its DACL could not be read";
            return false;
        }
        if (ace->AceType == ACCESS_DENIED_ACE_TYPE || (ace->AceFlags & INHERIT_ONLY_ACE)) continue;
        if (ace->AceType != ACCESS_ALLOWED_ACE_TYPE) {
            why = what + L" has an access entry of type " + std::to_wstring(ace->AceType) + L" (" + sec.Sddl() + L")";
            return false;
        }
        auto* allowed = reinterpret_cast<ACCESS_ALLOWED_ACE*>(ace);
        PSID sid = &allowed->SidStart;
        // OWNER RIGHTS is the owner, checked above.
        if ((allowed->Mask & writeMask) && !isAdminAccount(sid) && !EqualSid(sid, ownerRights.Get())) {
            why = what + L" may be changed by " + SidText(sid) + L" (" + sec.Sddl() + L")";
            return false;
        }
    }
    return true;
}

bool OpenPlainFile(const std::wstring& path, DWORD access, Handle& h, std::wstring& why) {
    h.Reset(CreateFileW(path.c_str(), access | READ_CONTROL | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                        FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!h.Ok()) {
        why = path + L" could not be opened (" + LastError() + L")";
        return false;
    }
    BY_HANDLE_FILE_INFORMATION fi{};
    std::wstring final;
    if (!GetFileInformationByHandle(h.h, &fi) || (fi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        fi.nNumberOfLinks != 1 || !FinalPath(h.h, final) || !SameText(final, path)) {
        why = path + L" is not a plain file with one name";
        return false;
    }
    return OnlyAdminsMayChange(h.h, path, why);
}

int RunUninstall(const CommandLine& cl) {
    std::wstring why;
    std::vector<wchar_t> self(32768);
    DWORD n = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (n == 0 || n >= self.size()) return Fail(kExitArgs, L"This exe's own path could not be read (" + LastError() + L").");
    std::wstring selfPath(self.data(), n);
    size_t slash = selfPath.find_last_of(L'\\');
    if (slash == std::wstring::npos) return Fail(kExitArgs, L"This exe's own path has no folder: " + selfPath);
    std::wstring folderName = selfPath.substr(0, slash);
    Handle folder(CreateFileW(folderName.c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION fi{};
    std::wstring app;
    if (!folder.Ok() || !GetFileInformationByHandle(folder.h, &fi) || !(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !FinalPath(folder.h, app))
        return Fail(kExitArgs, folderName + L" (this exe's folder) is not a plain folder.");
    std::wstring unins = app + L"\\unins000.exe";
    if (GetFileAttributesW(unins.c_str()) == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            return Fail(kExitArgs, L"There is no unins000.exe next to this exe (in " + app + L"). JerisLink Host is not installed there.");
    }
    if (!OnlyAdminsMayChange(folder.h, app, why)) return Fail(kExitArgs, L"Not uninstalling: " + why + L".");
    Handle uninsHandle, dat;
    if (!OpenPlainFile(unins, GENERIC_READ, uninsHandle, why)) return Fail(kExitArgs, L"Not uninstalling: " + why + L".");
    if (!OpenPlainFile(app + L"\\unins000.dat", 0, dat, why)) return Fail(kExitArgs, L"Not uninstalling: " + why + L".");
    dat.Close();  // the uninstaller opens it for itself alone

    RunFolder rf;
    if (!MakeRunFolder(rf, why)) {
        int code = Fail(kExitRunFolder, L"No locked-down folder to run the uninstaller from: " + why);
        if (!rf.path.empty()) RemoveRunFolder(rf);
        return code;
    }
    PROCESS_INFORMATION pi{};
    if (!Start(unins, cl.tail, rf, pi, why)) {
        int code = Fail(kExitStart, why);
        RemoveRunFolder(rf);
        return code;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    uninsHandle.Close();  // the second phase deletes unins000.exe once the first has ended
    DWORD code = WaitFor(pi.hProcess);
    Log(L"uninstaller exit code " + std::to_wstring(code));
    if (code != 0) {
        RemoveRunFolder(rf);
    } else {
        rf.h.Close();
        MarkTreeAtRestart(rf.path);
    }
    return static_cast<int>(code);
}
#endif

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // Before anything that could load a DLL: System32 only, never this exe's
    // folder or the current one.
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32) || !SetDllDirectoryW(L"") ||
        !SetSearchPathMode(BASE_SEARCH_PATH_ENABLE_SAFE_SEARCHMODE | BASE_SEARCH_PATH_PERMANENT))
        return kExitDllSearch;

    CommandLine cl = ParseCommandLine(GetCommandLineW());
    g_quiet = cl.quiet;
    if (!cl.bootLog.empty()) {
        g_log = CreateFileW(cl.bootLog.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_log == INVALID_HANDLE_VALUE) return Fail(kExitArgs, L"/BOOTLOG: " + cl.bootLog + L" could not be made (" + LastError() + L").");
    }
    if (cl.bad) return Fail(kExitArgs, L"/BOOTLOG= needs a file name.");
    if (!IsAdministrator()) return Fail(kExitNotAdmin, JL_BOOT_TITLE L" has to run as an administrator.");
    std::wstring why;
    if (!g_bcrypt.Load(why)) return Fail(kExitRunFolder, why);
#ifdef JL_BOOT_SETUP
    return RunSetup(cl);
#else
    return RunUninstall(cl);
#endif
}
