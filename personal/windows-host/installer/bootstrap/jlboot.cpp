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
// - JerisLinkHostUninstall: installed next to Inno's uninstaller; the Apps
//   entry runs it with /UNINSTALLER=<that uninstaller's name> (uninsNNN.exe,
//   round 6, item 1).
// Each makes a folder in Windows' own Temp folder that only SYSTEM and
// Administrators may open (owner Administrators, protected DACL, read back
// through a handle that is kept open, so it cannot be renamed or deleted),
// and runs the Inno Setup setup (written there and checked against its
// SHA-256) or the uninstaller with TMP and TEMP on that folder and that
// folder as the current one, so Inno makes its own folders in there. DLLs
// come from System32 only. Round 6, item 3: only that folder, made by this
// run and checked, is ever cleaned up; one that fails the check is left as
// it is.
//
// Exit codes: the setup's or the uninstaller's own, else
//   21 not run as an administrator
//   22 the run folder could not be made or is not locked down
//   23 the setup could not be written there, or its SHA-256 is not the one
//      this exe was built with
//   24 the setup or the uninstaller could not be started
//   25 bad command line; or (uninstall) no /UNINSTALLER=uninsNNN.exe, no such
//      uninstaller next to this exe, or its folder, the uninstaller, its .dat
//      or host-setup.ps1 (round 6, item 2) may be changed by someone other
//      than SYSTEM, Administrators and TrustedInstaller
//   26 the DLL search could not be limited to System32
//   27 (setup) another JerisLink Host Setup is running on this computer
//      (review of #107, round 11, item 1: one at a time, in any session), or
//      the lock that lets one run at a time could not be taken (round 12,
//      item 1: a file in Program Files, which only administrators may make;
//      round 13, item 1: held until every process the setup started has
//      ended, not only this one)
//   28 (setup, round 13, item 2) the lock's folder (Program Files, from
//      HKLM) is not a plain folder on a fixed local drive that only SYSTEM,
//      Administrators and TrustedInstaller may change, or what is at the
//      lock's path is not a lock a setup made (a plain file with one name,
//      owner Administrators, only SYSTEM and Administrators full control);
//      it is left as it is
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
#ifdef JL_BOOT_SETUP
constexpr int kExitBusy = 27;
constexpr int kExitLockPlace = 28;
// Review of #107, round 12, item 1: the lock that lets one setup run at a
// time (round 11, item 1) is this file in Program Files, not a named object:
// a user who is not an administrator may make a Global\ mutex of any name
// first, but may not make a file in Program Files, open this one to read or
// delete it (SYSTEM and Administrators only), or stop it being deleted.
constexpr wchar_t kSetupLockName[] = L"JerisLinkHostSetup.lock";
constexpr wchar_t kSetupLockSddl[] = L"O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)";
constexpr int kSetupLockTries = 50;
#endif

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
// /BOOTLOG= (and, uninstalling, /UNINSTALLER=) goes to Inno as it came.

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
    std::wstring tail;         // for Inno, /BOOTLOG= (and /UNINSTALLER=) taken out
    std::wstring bootLog;      // empty: no log
    std::wstring uninstaller;  // uninstall: /UNINSTALLER=<name>
    int uninstallerCount = 0;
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
#ifndef JL_BOOT_SETUP
        // Round 6, item 1: which uninstaller in this exe's folder to run, as
        // Setup wrote it into the Apps entry; never passed on to Inno.
        if (StartsWithText(a.value, L"/UNINSTALLER=")) {
            c.uninstaller = a.value.substr(13);
            ++c.uninstallerCount;
            continue;
        }
#endif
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

// Owner Administrators; a protected DACL of exactly two entries, SYSTEM and
// Administrators full control, each with these inheritance flags; nothing
// else. What this exe gives the run folder (kRunFolderSddl) and the setup
// lock (kSetupLockSddl).
bool OnlySystemAndAdmins(const Security& sec, BYTE aceFlags) {
    Sid system = WellKnown(WinLocalSystemSid);
    Sid admins = WellKnown(WinBuiltinAdministratorsSid);
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    if (!system.Get() || !admins.Get() || !GetSecurityDescriptorControl(sec.sd, &control, &revision)) return false;
    bool good = sec.owner && EqualSid(sec.owner, admins.Get()) && (control & SE_DACL_PROTECTED) && sec.dacl &&
                sec.dacl->AceCount == 2;
    bool seenSystem = false, seenAdmins = false;
    for (DWORD i = 0; good && i < sec.dacl->AceCount; ++i) {
        ACE_HEADER* ace = nullptr;
        if (!GetAce(sec.dacl, i, reinterpret_cast<void**>(&ace)) || ace->AceType != ACCESS_ALLOWED_ACE_TYPE ||
            ace->AceFlags != aceFlags) {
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
    return good && seenSystem && seenAdmins;
}

bool IsAdministrator() {
    Sid admins = WellKnown(WinBuiltinAdministratorsSid);
    BOOL member = FALSE;
    return admins.Get() && CheckTokenMembership(nullptr, admins.Get(), &member) && member;
}

// ---------------------------------------------------------------------------
// The run folder: %windir%\Temp\JerisLinkHostBoot-<128 random bits>. Users
// may make entries in Windows\Temp but may not delete or rename another's;
// a name that is there already is never used.
// Review of #107 (round 6, item 3): path is set only once the folder this
// run made is open and checked; h then holds it (listing access, no
// FILE_SHARE_DELETE, so no one can rename or delete it, or put anything else
// at its path, while it is held), and the volume and file id say which
// folder it is. Anything else is never cleaned up.
// Round 11, item 2: the 64-bit volume serial number and the 128-bit file id
// (FILE_ID_INFO), as Windows gives them; the 64-bit file index
// GetFileInformationByHandle gives need not be unique on ReFS. All zeros is
// no file id: then the folder is not used.

bool ReadFileId(HANDLE h, FILE_ID_INFO& id, std::wstring& why) {
    id = FILE_ID_INFO{};
    if (!GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof id)) {
        why = L"its file id could not be read (" + LastError() + L")";
        return false;
    }
    bool none = true;
    for (BYTE b : id.FileId.Identifier)
        if (b != 0) none = false;
    if (none || id.VolumeSerialNumber == 0) {
        why = L"Windows gives no file id for it";
        return false;
    }
    return true;
}

bool SameFileId(const FILE_ID_INFO& a, const FILE_ID_INFO& b) {
    if (a.VolumeSerialNumber != b.VolumeSerialNumber) return false;
    for (size_t i = 0; i < sizeof a.FileId.Identifier; ++i)
        if (a.FileId.Identifier[i] != b.FileId.Identifier[i]) return false;
    return true;
}

struct RunFolder {
    std::wstring path;
    Handle h;
    FILE_ID_INFO id{};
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
    if (!OnlySystemAndAdmins(sec, OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) {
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
    std::wstring path = windows + L"\\Temp\\JerisLinkHostBoot-" + id;

    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kRunFolderSddl, SDDL_REVISION_1, &sd, nullptr)) {
        why = L"its permissions could not be made (" + LastError() + L")";
        return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    BOOL made = CreateDirectoryW(path.c_str(), &sa);
    DWORD e = GetLastError();
    LocalFree(sd);
    if (!made) {
        why = path + L" could not be made (" + ErrorText(e) + L")";
        return false;
    }
#ifdef JL_BOOT_TEST_HOOKS
    TestHandoff(path);
#endif
    // Round 6, item 3: FILE_LIST_DIRECTORY without FILE_SHARE_DELETE holds
    // the folder (no one may open it to delete or rename it), and no DELETE
    // access here, so Inno can still make it its current folder. What is at
    // the path is opened itself, never followed, and checked; when that
    // fails, nothing is cleaned up (what is there may not be what this run
    // made).
    rf.path = path;
    rf.h.Reset(CreateFileW(path.c_str(), FILE_LIST_DIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    std::wstring sddl;
    if (!rf.h.Ok()) {
        why = path + L" could not be opened (" + LastError() + L")";
    } else if (!CheckRunFolder(rf, sddl, why)) {
        why = path + L": " + why;
    } else if (!ReadFileId(rf.h.h, rf.id, why)) {
        why = path + L": " + why;
    } else {
        Log(L"run folder: " + path + L" " + sddl);
        return true;
    }
    why += L"; left as it is";
    rf.h.Close();
    rf.path.clear();
    return false;
}

void MarkAtRestart(const std::wstring& path) {
    if (MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
        Log(L"marked for deletion at restart: " + path);
    else
        Log(L"could not delete or mark for deletion at restart: " + path + L" (" + LastError() + L")");
}

bool RemoveTree(const std::wstring& dir);

// Deletes what is in a folder (a plain folder: the run folder, checked and
// held, or a folder in it). A link (reparse point) is deleted itself, never
// followed. What cannot be deleted now is deleted when Windows restarts
// (what is in a folder before the folder). Returns whether all of it is gone
// now.
bool RemoveChildren(const std::wstring& dir) {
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
    return all;
}

// A folder in the run folder (found as a folder, not a link) and what is in
// it.
bool RemoveTree(const std::wstring& dir) {
    bool all = RemoveChildren(dir);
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

// Round 6, item 3: the run folder is checked again through the handle that
// has held it since it was made and checked (still this run's folder, still
// locked down, still at its path) before anything in it is touched; when
// that fails, it is left as it is.
bool RecheckRunFolder(RunFolder& rf) {
    if (rf.path.empty() || !rf.h.Ok()) return false;
    std::wstring sddl, why;
    if (CheckRunFolder(rf, sddl, why)) return true;
    Log(L"run folder " + rf.path + L" left as it is: " + why);
    rf.h.Close();
    rf.path.clear();
    return false;
}

// Deletes what is in the run folder while it is held, then the folder: opened
// again to be deleted (the hold let no one delete it, so it can be opened for
// that only once the hold is closed), and deleted only if it is the same
// folder (volume and file id), still a plain folder.
// Review of #107 (round 7, item 2): when it cannot be opened again, its file
// id cannot be checked, so it is left as it is (logged), never deleted or
// marked for deletion by its path.
void RemoveRunFolder(RunFolder& rf) {
    if (!RecheckRunFolder(rf)) return;
    std::wstring path = rf.path;
    if (!RemoveChildren(path)) {
        MarkAtRestart(path);
        rf.h.Close();
        rf.path.clear();
        return;
    }
    rf.h.Close();
    rf.path.clear();
    Handle del(CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!del.Ok()) {
        // In use (a process still has it open, say): without a handle, what
        // is at this path now cannot be checked against the folder this run
        // made, so nothing is done by path. The folder is empty, and only
        // SYSTEM and Administrators may open it (CheckRunFolder).
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return;
        Log(L"run folder " + path + L" could not be opened to be deleted (" + ErrorText(e) +
            L"); its file id cannot be checked, so it is left as it is");
        return;
    }
    BY_HANDLE_FILE_INFORMATION fi{};
    if (!GetFileInformationByHandle(del.h, &fi)) {
        Log(L"run folder " + path + L" could not be read (" + LastError() + L"); left as it is");
        return;
    }
    FILE_ID_INFO id{};
    std::wstring idWhy;
    if (!ReadFileId(del.h, id, idWhy)) {
        Log(L"run folder " + path + L": " + idWhy + L"; left as it is");
        return;
    }
    if (!SameFileId(id, rf.id) || !(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        Log(L"run folder " + path + L" is not the folder this run made any more; left as it is");
        return;
    }
    FILE_DISPOSITION_INFO gone{TRUE};
    if (!SetFileInformationByHandle(del.h, FileDispositionInfo, &gone, sizeof gone)) {
        Log(L"run folder " + path + L" could not be deleted now (" + LastError() + L")");
        MarkAtRestart(path);
        return;
    }
    del.Close();
    Log(L"removed run folder " + path);
}

// What is in the run folder and the folder, deleted when Windows restarts,
// once it is checked again (Inno's uninstaller still runs from it).
void MarkRunFolderAtRestart(RunFolder& rf) {
    if (!RecheckRunFolder(rf)) return;
    MarkTreeAtRestart(rf.path);
    rf.h.Close();
    rf.path.clear();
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

// suspended: its first thread does not run, and pi.hThread is left open, for
// the caller to resume and close.
bool Start(const std::wstring& exe, const std::wstring& tail, const RunFolder& rf, PROCESS_INFORMATION& pi, std::wstring& why,
           bool suspended = false) {
    std::wstring cmd = L"\"" + exe + L"\"";
    if (!tail.empty()) cmd += L" " + tail;
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');
    std::vector<wchar_t> env = ChildEnvironment(rf.path);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    if (!CreateProcessW(exe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_UNICODE_ENVIRONMENT | (suspended ? CREATE_SUSPENDED : 0), env.data(), rf.path.c_str(), &si, &pi)) {
        why = exe + L" could not be started (" + LastError() + L")";
        return false;
    }
    if (!suspended) CloseHandle(pi.hThread);
    return true;
}

DWORD WaitFor(HANDLE process) {
    WaitForSingleObject(process, INFINITE);
    DWORD code = 1;
    if (!GetExitCodeProcess(process, &code)) code = 1;
    CloseHandle(process);
    return code;
}

// Whether only SYSTEM, Administrators and TrustedInstaller may change what
// h is open on: its owner is one of them, and no one else has an access
// entry that lets them write, delete, change its permissions or owner, or
// (a folder) make, rename or delete what is in it. Used by the uninstall
// helper (round 6, item 2) and for the setup lock's folder (round 13, item 2).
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

#ifdef JL_BOOT_SETUP
// ---------------------------------------------------------------------------
// One setup at a time (review of #107, round 11, item 1; round 12, item 1;
// round 13, items 1 and 2).
//
// The lock is <Program Files>\JerisLinkHostSetup.lock (the 64-bit Program
// Files folder, from HKLM, never from the environment), made new by this
// setup (CREATE_NEW: never one that is there) with SYSTEM and Administrators
// only, and held open with no sharing from before the run folder is made
// until Setup has ended. Users have no right to make files in Program
// Files, so they cannot make it first, and no right to open it to read or
// delete, so they cannot hold it in a way that keeps a setup out. A handle
// that reads only its attributes takes no part in sharing; POSIX delete
// takes the name away even while one is open.
//
// Round 13, item 2: that folder is used only once it is open and checked
// (LockFolder): a plain folder (not a link) on a fixed local drive, where
// Windows has it (so no link above it either), owned by SYSTEM,
// Administrators or TrustedInstaller, and no one else may change it or what
// is in it (make, rename or delete). It is held open with no
// FILE_SHARE_DELETE while the lock is held, so it cannot be renamed or put
// somewhere else, and the lock is checked to be in it. Else exit 28.
//
// Round 13, item 1: the lock is held by the whole setup, not only by this
// exe. Inno Setup's loader and every process it and they start run in a job
// object (nothing in it may break away), and each is given its own handle
// to the lock (FILE_READ_ATTRIBUTES only; the same open file, so it keeps
// the no-sharing open as it is): the loader before it runs, the rest as the
// job says they start. So if this exe ends while the setup goes on, the
// lock stays held until the last of them ends. When the loader ends, the
// lock is deleted through this exe's handle only if nothing in the job
// still runs (a program the last page started, say); else it is left to
// them, and the next setup deletes it.
//
// One that is there is either held by a setup that runs (it cannot be
// opened with no sharing: exit 27), or was left by a setup that did not end
// (the process was ended, Windows stopped) or by what it started: opened
// with no sharing and deleted through that handle, then made new again,
// only if it is what a setup makes (a plain file with one name, where it
// should be, owner Administrators, only SYSTEM and Administrators full
// control); anything else is left as it is: exit 28.

// FILE_DISPOSITION_INFO_EX (FileDispositionInfoEx, Windows 10 1709 and
// later), defined here so this builds with any SDK.
struct DispositionEx {
    DWORD flags;
};
constexpr DWORD kDispositionDelete = 0x1;
constexpr DWORD kDispositionPosix = 0x2;
constexpr FILE_INFO_BY_HANDLE_CLASS kFileDispositionInfoEx = static_cast<FILE_INFO_BY_HANDLE_CLASS>(21);

// Deletes the file the handle is open on: POSIX semantics first (the name
// goes now, even if a handle that reads only its attributes is still open),
// else the delete that takes effect when the last handle is closed.
bool DeleteByHandle(HANDLE h, std::wstring& why) {
    DispositionEx ex{kDispositionDelete | kDispositionPosix};
    if (SetFileInformationByHandle(h, kFileDispositionInfoEx, &ex, sizeof ex)) return true;
    DWORD posix = GetLastError();
    FILE_DISPOSITION_INFO gone{TRUE};
    if (SetFileInformationByHandle(h, FileDispositionInfo, &gone, sizeof gone)) return true;
    why = L"POSIX delete: " + ErrorText(posix) + L"; delete: " + LastError();
    return false;
}

bool ProgramFilesFolder(std::wstring& dir, std::wstring& why) {
    HKEY key = nullptr;
    LSTATUS e = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion", 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key);
    if (e != ERROR_SUCCESS) {
        why = L"the Program Files folder could not be read from the registry (" + ErrorText(static_cast<DWORD>(e)) + L")";
        return false;
    }
    std::vector<wchar_t> buf(MAX_PATH + 1);
    DWORD bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    e = RegGetValueW(key, nullptr, L"ProgramFilesDir", RRF_RT_REG_SZ, nullptr, buf.data(), &bytes);
    RegCloseKey(key);
    if (e != ERROR_SUCCESS) {
        why = L"the Program Files folder could not be read from the registry (" + ErrorText(static_cast<DWORD>(e)) + L")";
        return false;
    }
    dir.assign(buf.data());
    while (!dir.empty() && dir.back() == L'\\') dir.pop_back();
    if (dir.size() < 3 || dir[1] != L':' || dir[2] != L'\\') {
        why = L"the Program Files folder in the registry is not a folder on a drive: " + dir;
        return false;
    }
    return true;
}

struct LockFolder {
    std::wstring path;
    Handle h;
};

// Round 13, item 2. path is set only once the folder is open and checked.
bool OpenLockFolder(LockFolder& lf, std::wstring& why) {
    std::wstring dir;
    if (!ProgramFilesFolder(dir, why)) return false;
    const wchar_t root[] = {dir[0], L':', L'\\', L'\0'};
    if (GetDriveTypeW(root) != DRIVE_FIXED) {
        why = dir + L" is not on a fixed local drive";
        return false;
    }
    // Listing access so the handle takes part in sharing; no
    // FILE_SHARE_DELETE, so no one may rename or delete the folder while it
    // is held.
    lf.h.Reset(CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY | READ_CONTROL | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!lf.h.Ok()) {
        why = dir + L" could not be opened (" + LastError() + L")";
        return false;
    }
    BY_HANDLE_FILE_INFORMATION fi{};
    if (!GetFileInformationByHandle(lf.h.h, &fi)) {
        why = dir + L" could not be read (" + LastError() + L")";
        return false;
    }
    if (!(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        why = dir + L" is not a plain folder (it is a link, or not a folder)";
        return false;
    }
    std::wstring final;
    if (!FinalPath(lf.h.h, final) || !SameText(final, dir)) {
        why = L"Windows has the folder " + dir + L" at " + final;
        return false;
    }
    if (!OnlyAdminsMayChange(lf.h.h, dir, why)) return false;
    lf.path = dir;
    return true;
}

// A lock left by a setup that did not end, or by what it started: what
// TakeSetupLock makes, and nothing else.
bool IsLeftLock(HANDLE h, const std::wstring& path, std::wstring& why) {
    BY_HANDLE_FILE_INFORMATION fi{};
    if (!GetFileInformationByHandle(h, &fi)) {
        why = L"it could not be read: " + LastError();
        return false;
    }
    if (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        why = L"it is a folder";
        return false;
    }
    if (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        why = L"it is a link";
        return false;
    }
    if (fi.nNumberOfLinks != 1) {
        why = L"it is a file with " + std::to_wstring(fi.nNumberOfLinks) + L" names";
        return false;
    }
    std::wstring final;
    if (!FinalPath(h, final) || !SameText(final, path)) {
        why = L"Windows has it at " + final;
        return false;
    }
    Security sec;
    if (!sec.Read(h, why)) return false;
    if (!OnlySystemAndAdmins(sec, 0)) {
        why = L"its owner and permissions are not a lock's: " + sec.Sddl();
        return false;
    }
    return true;
}

// 0 with the lock held in lock (in lf); else the exit code (Fail has been
// called).
int TakeSetupLock(LockFolder& lf, Handle& lock) {
    const std::wstring busy =
        L"Another JerisLink Host Setup, or a program it started, is running on this computer. Wait for it to end (close the "
        L"JerisLink Host settings window if one is open), then run this setup again.";
    const std::wstring cannot = L"The lock that lets one JerisLink Host Setup run at a time could not be taken: ";
    std::wstring why;
    if (!OpenLockFolder(lf, why))
        return Fail(kExitLockPlace, L"The folder for the lock that lets one JerisLink Host Setup run at a time is not one only "
                                    L"administrators may change: " + why + L". Nothing was changed.");
    const std::wstring path = lf.path + L"\\" + kSetupLockName;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kSetupLockSddl, SDDL_REVISION_1, &sd, nullptr))
        return Fail(kExitBusy, cannot + L"its permissions could not be made (" + LastError() + L").");
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    DWORD last = 0;
    for (int i = 0; i < kSetupLockTries; ++i) {
        HANDLE made = CreateFileW(path.c_str(), GENERIC_READ | DELETE, 0, &sa, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        last = GetLastError();
        lock.Reset(made);
        if (lock.Ok()) {
            LocalFree(sd);
            std::wstring final;
            if (!FinalPath(lock.h, final) || !SameText(final, path)) {
                std::wstring gone;
                if (!DeleteByHandle(lock.h, gone)) final += L"; it could not be deleted (" + gone + L")";
                lock.Close();
                return Fail(kExitLockPlace, cannot + L"Windows made it at " + final + L", not at " + path + L".");
            }
            Log(L"setup lock: " + path);
            return 0;
        }
        if (last != ERROR_FILE_EXISTS && last != ERROR_ALREADY_EXISTS) {
            // ERROR_ACCESS_DENIED: one that is being deleted (delete pending)
            // is still there for a moment.
            if (last != ERROR_ACCESS_DENIED) break;
            Sleep(100);
            continue;
        }
        // Backup semantics so a folder opens too (and is then refused below);
        // no privilege is turned on, so it lets nothing else through.
        Handle old(CreateFileW(path.c_str(), DELETE | READ_CONTROL | FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        DWORD e = GetLastError();
        if (!old.Ok()) {
            if (e == ERROR_SHARING_VIOLATION) {
                LocalFree(sd);
                return Fail(kExitBusy, busy);
            }
            last = e;
            if (e == ERROR_FILE_NOT_FOUND) continue;
            if (e != ERROR_ACCESS_DENIED) break;
            Sleep(100);
            continue;
        }
        if (!IsLeftLock(old.h, path, why)) {
            LocalFree(sd);
            return Fail(kExitLockPlace,
                        cannot + path + L" is there and is not a lock a JerisLink Host Setup made (" + why + L"); it is left as it is.");
        }
        if (!DeleteByHandle(old.h, why)) {
            LocalFree(sd);
            return Fail(kExitBusy, cannot + path + L", left by a setup that did not end, could not be deleted (" + why + L").");
        }
        old.Close();
        Log(L"setup lock: deleted " + path + L", left by a setup that did not end (or by a program it started)");
    }
    LocalFree(sd);
    return Fail(kExitBusy, cannot + path + L" (" + ErrorText(last) + L"). If no other JerisLink Host Setup runs, run this setup again.");
}

// The job the setup runs in (round 13, item 1), and the processes in it
// that have been given a handle to the lock (process id and creation time,
// so a process id used again is not taken for one already given it).
struct SetupJob {
    Handle job;
    Handle port;
    struct Given {
        DWORD pid;
        FILETIME created;
    };
    std::vector<Given> given;
    std::vector<DWORD> refused;
};

bool MakeSetupJob(SetupJob& sj, std::wstring& why) {
    // No limits: nothing may break away (no JOB_OBJECT_LIMIT_BREAKAWAY_OK),
    // and closing it ends nothing (no JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE).
    sj.job.Reset(CreateJobObjectW(nullptr, nullptr));
    if (!sj.job.Ok()) {
        why = L"no job object could be made (" + LastError() + L")";
        return false;
    }
    sj.port.Reset(CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1));
    if (!sj.port.Ok()) {
        why = L"no completion port could be made (" + LastError() + L")";
        return false;
    }
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT acp{};
    acp.CompletionKey = sj.job.h;
    acp.CompletionPort = sj.port.h;
    if (!SetInformationJobObject(sj.job.h, JobObjectAssociateCompletionPortInformation, &acp, sizeof acp)) {
        why = L"the job object's completion port could not be set (" + LastError() + L")";
        return false;
    }
    return true;
}

std::wstring ProcessImage(HANDLE p) {
    std::vector<wchar_t> buf(32768);
    DWORD n = static_cast<DWORD>(buf.size());
    if (!QueryFullProcessImageNameW(p, 0, buf.data(), &n)) return L"?";
    return std::wstring(buf.data(), n);
}

// Gives the process (in the job, open with PROCESS_DUP_HANDLE) its own
// handle to the lock, unless it has one.
bool GiveLock(SetupJob& sj, HANDLE lock, HANDLE p, DWORD pid, std::wstring& why) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(p, &created, &exited, &kernel, &user)) {
        why = L"its start time could not be read (" + LastError() + L")";
        return false;
    }
    for (const auto& g : sj.given)
        if (g.pid == pid && CompareFileTime(&g.created, &created) == 0) return true;
    HANDLE theirs = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), lock, p, &theirs, FILE_READ_ATTRIBUTES, FALSE, 0)) {
        why = L"the lock could not be handed to it (" + LastError() + L")";
        return false;
    }
    sj.given.push_back({pid, created});
    Log(L"setup lock: held by process " + std::to_wstring(pid) + L" " + ProcessImage(p));
    return true;
}

// Gives each process in the job that has none its own handle to the lock.
void GiveLockToJob(SetupJob& sj, HANDLE lock) {
    std::vector<ULONG_PTR> buf(64);
    JOBOBJECT_BASIC_PROCESS_ID_LIST* list = nullptr;
    for (;;) {
        list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buf.data());
        if (QueryInformationJobObject(sj.job.h, JobObjectBasicProcessIdList, list, static_cast<DWORD>(buf.size() * sizeof(ULONG_PTR)),
                                      nullptr))
            break;
        if (GetLastError() != ERROR_MORE_DATA || buf.size() >= 65536) {
            Log(L"setup lock: the processes in the setup's job could not be listed (" + LastError() + L")");
            return;
        }
        buf.resize(buf.size() * 2);
    }
    for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) {
        DWORD pid = static_cast<DWORD>(list->ProcessIdList[i]);
        std::wstring why;
        Handle p(OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
        if (!p.Ok()) {
            why = L"it could not be opened (" + LastError() + L")";
        } else {
            BOOL in = FALSE;
            // The process id may have ended and been used again since the list
            // was read: only a process that is in the job is given the lock.
            if (!IsProcessInJob(p.h, sj.job.h, &in) || !in) continue;
            if (GiveLock(sj, lock, p.h, pid, why)) continue;
        }
        if (std::find(sj.refused.begin(), sj.refused.end(), pid) == sj.refused.end()) {
            sj.refused.push_back(pid);
            Log(L"setup lock: process " + std::to_wstring(pid) + L" in the setup's job: " + why);
        }
    }
}

// Starts Inno Setup's loader in the job, with its own handle to the lock
// before it runs.
bool StartSetup(const std::wstring& exe, const std::wstring& tail, const RunFolder& rf, SetupJob& sj, HANDLE lock,
                PROCESS_INFORMATION& pi, std::wstring& why) {
    if (!MakeSetupJob(sj, why)) return false;
    if (!Start(exe, tail, rf, pi, why, true)) return false;
    bool ok = AssignProcessToJobObject(sj.job.h, pi.hProcess) != FALSE;
    if (!ok) why = exe + L" could not be put in a job object (" + LastError() + L")";
    if (ok && !GiveLock(sj, lock, pi.hProcess, pi.dwProcessId, why)) {
        why = exe + L": " + why;
        ok = false;
    }
    if (ok && ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        why = exe + L" could not be started (" + LastError() + L")";
        ok = false;
    }
    if (!ok) {
        TerminateProcess(pi.hProcess, static_cast<UINT>(kExitStart));
        WaitForSingleObject(pi.hProcess, 10000);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(pi.hThread);
    return ok;
}

// Waits for the loader to end, giving each process that starts in the job
// its own handle to the lock as it starts (the job says when). Returns the
// loader's exit code; othersRun says whether anything in the job still runs
// once it has ended.
DWORD WaitForSetup(SetupJob& sj, HANDLE lock, HANDLE process, bool& othersRun) {
    for (;;) {
        GiveLockToJob(sj, lock);
        if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) break;
        DWORD message = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED overlapped = nullptr;
        GetQueuedCompletionStatus(sj.port.h, &message, &key, &overlapped, 100);
    }
    // What it started as it ended; then a moment for the job to count it
    // out.
    othersRun = true;
    for (int i = 0; i < 20 && othersRun; ++i) {
        GiveLockToJob(sj, lock);
        JOBOBJECT_BASIC_ACCOUNTING_INFORMATION acct{};
        othersRun = !QueryInformationJobObject(sj.job.h, JobObjectBasicAccountingInformation, &acct, sizeof acct, nullptr) ||
                    acct.ActiveProcesses != 0;
        if (othersRun) Sleep(50);
    }
    return WaitFor(process);
}

void ReleaseSetupLock(Handle& lock, bool othersRun) {
    std::wstring path, why;
    FinalPath(lock.h, path);
    if (othersRun)
        Log(L"setup lock: " + path + L" left to what the setup started that still runs; the next setup deletes it once that has ended");
    else if (DeleteByHandle(lock.h, why))
        Log(L"setup lock: deleted " + path);
    else
        Log(L"setup lock: " + path + L" could not be deleted (" + why + L"); the next setup deletes it");
    lock.Close();
}

// ---------------------------------------------------------------------------
// Setup: the Inno Setup setup this exe carries, written to the run folder,
// read back through a handle that lets no one write, rename or delete it
// (kept open while it runs) and checked against the SHA-256 built in. It
// runs in a job, each process in which holds the lock (round 13, item 1);
// othersRun says whether any still runs once it has ended.

int RunSetup(const CommandLine& cl, HANDLE lock, bool& othersRun) {
    othersRun = false;
    RunFolder rf;
    std::wstring why;
    if (!MakeRunFolder(rf, why)) return Fail(kExitRunFolder, L"No locked-down folder to run Setup from: " + why);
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
    SetupJob sj;
    if (!StartSetup(inner, cl.tail, rf, sj, lock, pi, why)) {
        check.Close();
        int code = Fail(kExitStart, why);
        RemoveRunFolder(rf);
        return code;
    }
    DWORD code = WaitForSetup(sj, lock, pi.hProcess, othersRun);
    Log(L"setup exit code " + std::to_wstring(code));
    check.Close();
    RemoveRunFolder(rf);
    return static_cast<int>(code);
}
#else
// ---------------------------------------------------------------------------
// Uninstall: the uninstaller /UNINSTALLER= names (uninsNNN.exe, as Setup
// wrote it into the Apps entry; round 6, item 1) next to this exe, once that
// folder, the uninstaller, its .dat and host-setup.ps1 (which the uninstaller
// runs as an administrator; round 6, item 2) are checked: plain (no link, no
// hard link), owned by SYSTEM, Administrators or TrustedInstaller, and no
// one else may change them. Inno's first phase copies itself into the run
// folder and ends once its copy (the second phase) has removed the files;
// the second phase goes on from there, so what is in the run folder then is
// deleted when Windows restarts.

// uninsNNN.exe (Inno Setup: unins000.exe to unins999.exe).
bool IsUninstallerName(const std::wstring& name) {
    if (name.size() != 12 || !StartsWithText(name, L"unins") || !SameText(name.substr(8), L".exe")) return false;
    for (size_t i = 5; i < 8; ++i)
        if (name[i] < L'0' || name[i] > L'9') return false;
    return true;
}

bool OpenPlainFile(const std::wstring& path, DWORD access, Handle& h, std::wstring& why, DWORD share = FILE_SHARE_READ) {
    h.Reset(CreateFileW(path.c_str(), access | READ_CONTROL | FILE_READ_ATTRIBUTES, share, nullptr, OPEN_EXISTING,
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
    if (cl.uninstallerCount != 1 || !IsUninstallerName(cl.uninstaller))
        return Fail(kExitArgs, L"Name the uninstaller to run once, as /UNINSTALLER=uninsNNN.exe (the Apps entry for JerisLink Host does)" +
                                   std::wstring(cl.uninstallerCount ? L"; got '" + cl.uninstaller + L"'" : L"") + L".");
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
    std::wstring unins = app + L"\\" + cl.uninstaller;
    if (GetFileAttributesW(unins.c_str()) == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
            return Fail(kExitArgs, L"There is no " + cl.uninstaller + L" next to this exe (in " + app + L"). JerisLink Host is not installed there.");
    }
    if (!OnlyAdminsMayChange(folder.h, app, why)) return Fail(kExitArgs, L"Not uninstalling: " + why + L".");
    Handle uninsHandle, dat, script;
    if (!OpenPlainFile(unins, GENERIC_READ, uninsHandle, why)) return Fail(kExitArgs, L"Not uninstalling: " + why + L".");
    if (!OpenPlainFile(app + L"\\" + cl.uninstaller.substr(0, 8) + L".dat", 0, dat, why))
        return Fail(kExitArgs, L"Not uninstalling: " + why + L".");
    dat.Close();  // the uninstaller opens it for itself alone
    // Round 6, item 2: the script the uninstaller runs as an administrator
    // (JerisLinkHost.iss, CurUninstallStepChanged), checked as the
    // uninstaller is and held until the uninstaller has ended: no
    // FILE_SHARE_WRITE, so it cannot be opened for writing while held (or
    // checked while a handle that may write it is open); FILE_SHARE_DELETE,
    // so the uninstaller can delete it once it has run it (only SYSTEM and
    // Administrators may, as checked).
    if (!OpenPlainFile(app + L"\\host-setup.ps1", GENERIC_READ, script, why, FILE_SHARE_READ | FILE_SHARE_DELETE))
        return Fail(kExitArgs, L"Not uninstalling: " + why + L".");

    RunFolder rf;
    if (!MakeRunFolder(rf, why)) return Fail(kExitRunFolder, L"No locked-down folder to run the uninstaller from: " + why);
    PROCESS_INFORMATION pi{};
    if (!Start(unins, cl.tail, rf, pi, why)) {
        int code = Fail(kExitStart, why);
        RemoveRunFolder(rf);
        return code;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    uninsHandle.Close();  // the second phase deletes the uninstaller once the first has ended
    script.Close();
    DWORD code = WaitFor(pi.hProcess);
    Log(L"uninstaller exit code " + std::to_wstring(code));
    if (code != 0)
        RemoveRunFolder(rf);
    else
        MarkRunFolderAtRestart(rf);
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
    // Review of #107, round 11, item 1; round 12, item 1; round 13: one
    // setup at a time (TakeSetupLock). A second one stops here: nothing
    // made, no Inno Setup run (and no message box when quiet: /SILENT,
    // /VERYSILENT, /SUPPRESSMSGBOXES). The lock's folder is held as long as
    // the lock.
    LockFolder lf;
    Handle lock;
    if (int busy = TakeSetupLock(lf, lock)) return busy;
    bool othersRun = false;
    int code = RunSetup(cl, lock.h, othersRun);
    ReleaseSetupLock(lock, othersRun);
    return code;
#else
    return RunUninstall(cl);
#endif
}
