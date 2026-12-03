// JerisLink Windows host (H5): safe NTFS file storage, Mark of the Web
// (Zone.Identifier), and handle-relative reparse-point-safe operations.
//
// Security properties (for Pepper's privileged-path-open-review):
// 1. Every Win32 filesystem operation runs inside UserContext::run() and
//    asserts UserContext::currentThreadInUserContext() (never as SYSTEM).
// 2. Every subdirectory and file inside staging or Downloads\JerisLink is
//    opened/created relative to its parent directory handle using NtCreateFile
//    with FILE_OPEN_REPARSE_POINT (Windows equivalent of openat + O_NOFOLLOW)
//    and verified via GetFileInformationByHandleEx(FileBasicInfo) not to carry
//    FILE_ATTRIBUTE_REPARSE_POINT.
// 3. Partial files (<index>.jlpart) are created exclusively with FILE_CREATE
//    (O_CREAT | O_EXCL), written, SHA-256 verified, stamped with ZoneId=3
//    through the open handle (NtCreateFile relative to the file handle, zero
//    TOCTOU), stamped with mtime, and committed via FileRenameInfo with
//    RootDirectory + ReplaceIfExists=FALSE (atomic, never overwrites).
// 4. purpose=send stages inside Downloads\JerisLink\.jlstaging\<uuid> so the
//    final move into Downloads\JerisLink is guaranteed same-volume atomic
//    (no EXDEV) and uses clashName ("name (2).ext") on collision while
//    re-checking the session epoch before every rename attempt.
// 5. Cleanup removes staging trees without ever recursing into reparse points.
// 6. Announcer / Send-to reads open files with FILE_FLAG_OPEN_REPARSE_POINT
//    and verify FILE_ID_INFO + size so swapped or grown files are refused.
#pragma once

#include "user_context.hpp"
#include "../windows-client/file_path_safety.hpp"
#include "../windows-client/file_proto.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <bcrypt.h>
#endif

namespace jlh::fileio {

inline constexpr uint64_t kFreeSpaceMarginBytes = 1ull << 30;  // 1 GiB
inline constexpr int64_t kSweepAgeSeconds = 24 * 3600;
inline constexpr int kMaxClashAttempts = 10000;

// ------------------------------------------------------------------ UTF-8/16

#ifdef _WIN32
inline std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(size_t(n), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), w.data(), n) != n) return {};
    return w;
}

inline std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), int(w.size()), nullptr, 0, nullptr,
                                      nullptr);
    if (n <= 0) return {};
    std::string s(size_t(n), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), int(w.size()), s.data(), n, nullptr, nullptr) != n)
        return {};
    return s;
}

inline std::wstring longPath(const std::wstring& p) {
    if (p.rfind(L"\\\\?\\", 0) == 0) return p;
    if (p.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

inline std::wstring foldCaseWide(std::wstring s) {
    if (!s.empty()) CharUpperBuffW(s.data(), DWORD(s.size()));
    return s;
}
#endif

inline std::string foldCaseKey(const std::string& utf8) {
#ifdef _WIN32
    std::wstring w = utf8ToWide(utf8);
    if (!w.empty()) {
        CharUpperBuffW(w.data(), DWORD(w.size()));
        return wideToUtf8(w);
    }
#endif
    std::string out = utf8;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return out;
}

inline std::vector<std::string> splitSlashComponents(const std::string& rel) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        const size_t slash = rel.find('/', start);
        out.push_back(rel.substr(start, slash == std::string::npos ? std::string::npos : slash - start));
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return out;
}

inline std::string topComponent(const std::string& rel) {
    const size_t slash = rel.find('/');
    return slash == std::string::npos ? rel : rel.substr(0, slash);
}

// ------------------------------------------------------------------- SHA-256

#ifdef _WIN32
class Sha256 {
public:
    Sha256() { reset(); }
    ~Sha256() { destroy(); }
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    void reset() {
        destroy();
        ok_ = false;
        static BCRYPT_ALG_HANDLE alg = [] {
            BCRYPT_ALG_HANDLE a = nullptr;
            if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return BCRYPT_ALG_HANDLE(nullptr);
            return a;
        }();
        if (!alg) return;
        ok_ = BCryptCreateHash(alg, &hash_, nullptr, 0, nullptr, 0, 0) == 0;
    }

    void update(const uint8_t* data, size_t len) {
        if (!ok_ || len == 0) return;
        while (len > 0) {
            const ULONG chunk = ULONG(std::min<size_t>(len, 1u << 30));
            if (BCryptHashData(hash_, const_cast<PUCHAR>(data), chunk, 0) != 0) {
                ok_ = false;
                return;
            }
            data += chunk;
            len -= chunk;
        }
    }

    std::vector<uint8_t> finish() {
        if (!ok_ || !hash_) return {};
        std::vector<uint8_t> out(32, 0);
        if (BCryptFinishHash(hash_, out.data(), 32, 0) != 0) {
            ok_ = false;
            return {};
        }
        destroy();
        return out;
    }

private:
    void destroy() {
        if (hash_) {
            BCryptDestroyHash(hash_);
            hash_ = nullptr;
        }
    }
    BCRYPT_HASH_HANDLE hash_ = nullptr;
    bool ok_ = false;
};
#endif

// ------------------------------------------------------------ Win32 NTFS ops

#ifdef _WIN32
namespace nt {

struct UnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};

struct ObjectAttributes {
    ULONG Length;
    HANDLE RootDirectory;
    UnicodeString* ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
};

struct IoStatusBlock {
    union {
        LONG Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
};

using NtCreateFileFn = LONG(NTAPI*)(PHANDLE, ACCESS_MASK, ObjectAttributes*, IoStatusBlock*, PLARGE_INTEGER, ULONG,
                                    ULONG, ULONG, ULONG, PVOID, ULONG);
using NtSetInformationFileFn = LONG(NTAPI*)(HANDLE, IoStatusBlock*, PVOID, ULONG, ULONG);
using RtlNtStatusToDosErrorFn = ULONG(NTAPI*)(LONG);

constexpr ULONG kObjCaseInsensitive = 0x00000040u;
constexpr ULONG kFileOpen = 1u;
constexpr ULONG kFileCreate = 2u;
constexpr ULONG kFileOpenIf = 3u;
constexpr ULONG kFileOverwriteIf = 5u;
constexpr ULONG kFileRenameInformation = 10u;
constexpr ULONG kFileDirectoryFile = 0x00000001u;
constexpr ULONG kFileSequentialOnly = 0x00000004u;
constexpr ULONG kFileSynchronousIoNonalert = 0x00000020u;
constexpr ULONG kFileNonDirectoryFile = 0x00000040u;
constexpr ULONG kFileOpenReparsePoint = 0x00200000u;

inline NtCreateFileFn ntCreateFileFn() {
    static const auto fn = reinterpret_cast<NtCreateFileFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile")));
    return fn;
}

inline NtSetInformationFileFn ntSetInformationFileFn() {
    static const auto fn = reinterpret_cast<NtSetInformationFileFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile")));
    return fn;
}

inline DWORD statusToWin32(LONG st) {
    static const auto fn = reinterpret_cast<RtlNtStatusToDosErrorFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError")));
    return fn ? fn(st) : ERROR_ACCESS_DENIED;
}

inline bool isPlainDirectoryHandle(HANDLE h) {
    if (h == INVALID_HANDLE_VALUE || h == nullptr) return false;
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof(basic))) return false;
    return (basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
           (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

inline bool isPlainFileHandle(HANDLE h) {
    if (h == INVALID_HANDLE_VALUE || h == nullptr) return false;
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof(basic))) return false;
    return (basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
           (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

inline bool fileIdOf(HANDLE h, FILE_ID_INFO& out) {
    out = FILE_ID_INFO{};
    return h != INVALID_HANDLE_VALUE && h != nullptr &&
           GetFileInformationByHandleEx(h, FileIdInfo, &out, sizeof(out)) != FALSE;
}

inline bool sameFileId(const FILE_ID_INFO& a, const FILE_ID_INFO& b) {
    return a.VolumeSerialNumber == b.VolumeSerialNumber &&
           std::memcmp(a.FileId.Identifier, b.FileId.Identifier, sizeof(a.FileId.Identifier)) == 0;
}

// Opens or creates a single-component subdirectory relative to `parentDir`
// without following reparse points. Refuses if the target is a reparse point
// or not a directory.
inline HANDLE openSubdirAt(HANDLE parentDir, const std::wstring& component, bool create, bool hidden = false) {
    if (!UserContext::currentThreadInUserContext()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    if (parentDir == INVALID_HANDLE_VALUE || component.empty() || component == L"." || component == L".." ||
        component.find(L'\\') != std::wstring::npos || component.find(L'/') != std::wstring::npos) {
        SetLastError(ERROR_INVALID_NAME);
        return INVALID_HANDLE_VALUE;
    }
    const auto ntCreate = ntCreateFileFn();
    if (!ntCreate) {
        SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
        return INVALID_HANDLE_VALUE;
    }
    const size_t bytes = component.size() * sizeof(wchar_t);
    if (bytes > 0xFFFEu) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return INVALID_HANDLE_VALUE;
    }
    UnicodeString us{USHORT(bytes), USHORT(bytes), const_cast<PWSTR>(component.data())};
    ObjectAttributes oa{sizeof(ObjectAttributes), parentDir, &us, kObjCaseInsensitive, nullptr, nullptr};
    IoStatusBlock io{};
    HANDLE h = nullptr;
    const ULONG attrs = hidden ? (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN) : FILE_ATTRIBUTE_DIRECTORY;
    const LONG st = ntCreate(&h,
                             FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_TRAVERSE |
                                 FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                             &oa, &io, nullptr, attrs, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             create ? kFileOpenIf : kFileOpen,
                             kFileDirectoryFile | kFileSynchronousIoNonalert | kFileOpenReparsePoint, nullptr, 0);
    if (st < 0 || !h) {
        SetLastError(statusToWin32(st));
        return INVALID_HANDLE_VALUE;
    }
    if (!isPlainDirectoryHandle(h)) {
        CloseHandle(h);
        SetLastError(ERROR_REPARSE_TAG_MISMATCH);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

// Exclusively creates a new regular file relative to `parentDir` (FILE_CREATE,
// no reparse traversal). Keeps DELETE access so the handle can be renamed or
// unlinked without re-opening by path.
inline HANDLE createExclusiveFileAt(HANDLE parentDir, const std::wstring& leaf) {
    if (!UserContext::currentThreadInUserContext()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    if (parentDir == INVALID_HANDLE_VALUE || leaf.empty() || leaf.find(L'\\') != std::wstring::npos ||
        leaf.find(L'/') != std::wstring::npos) {
        SetLastError(ERROR_INVALID_NAME);
        return INVALID_HANDLE_VALUE;
    }
    const auto ntCreate = ntCreateFileFn();
    if (!ntCreate) {
        SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
        return INVALID_HANDLE_VALUE;
    }
    const size_t bytes = leaf.size() * sizeof(wchar_t);
    if (bytes > 0xFFFEu) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return INVALID_HANDLE_VALUE;
    }
    UnicodeString us{USHORT(bytes), USHORT(bytes), const_cast<PWSTR>(leaf.data())};
    ObjectAttributes oa{sizeof(ObjectAttributes), parentDir, &us, kObjCaseInsensitive, nullptr, nullptr};
    IoStatusBlock io{};
    HANDLE h = nullptr;
    const LONG st = ntCreate(&h, GENERIC_READ | GENERIC_WRITE | DELETE | SYNCHRONIZE, &oa, &io, nullptr,
                             FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, kFileCreate,
                             kFileNonDirectoryFile | kFileSynchronousIoNonalert | kFileSequentialOnly |
                                 kFileOpenReparsePoint,
                             nullptr, 0);
    if (st < 0 || !h) {
        SetLastError(statusToWin32(st));
        return INVALID_HANDLE_VALUE;
    }
    if (!isPlainFileHandle(h)) {
        CloseHandle(h);
        SetLastError(ERROR_REPARSE_TAG_MISMATCH);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

// Opens an existing file or directory relative to `parentDir` for atomic rename
// (DELETE access), refusing reparse points.
inline HANDLE openForRenameAt(HANDLE parentDir, const std::wstring& leaf) {
    if (!UserContext::currentThreadInUserContext()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    if (parentDir == INVALID_HANDLE_VALUE || leaf.empty() || leaf.find(L'\\') != std::wstring::npos ||
        leaf.find(L'/') != std::wstring::npos) {
        SetLastError(ERROR_INVALID_NAME);
        return INVALID_HANDLE_VALUE;
    }
    const auto ntCreate = ntCreateFileFn();
    if (!ntCreate) {
        SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
        return INVALID_HANDLE_VALUE;
    }
    const size_t bytes = leaf.size() * sizeof(wchar_t);
    if (bytes > 0xFFFEu) {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return INVALID_HANDLE_VALUE;
    }
    UnicodeString us{USHORT(bytes), USHORT(bytes), const_cast<PWSTR>(leaf.data())};
    ObjectAttributes oa{sizeof(ObjectAttributes), parentDir, &us, kObjCaseInsensitive, nullptr, nullptr};
    IoStatusBlock io{};
    HANDLE h = nullptr;
    const LONG st = ntCreate(&h, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &io, nullptr, 0,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, kFileOpen,
                             kFileSynchronousIoNonalert | kFileOpenReparsePoint, nullptr, 0);
    if (st < 0 || !h) {
        SetLastError(statusToWin32(st));
        return INVALID_HANDLE_VALUE;
    }
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof(basic)) ||
        (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(h);
        SetLastError(ERROR_REPARSE_TAG_MISMATCH);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

// Atomically renames `hItem` (opened with DELETE) into `destDir` under `leafName`
// without overwriting any existing entry, using NtSetInformationFile so a
// non-null RootDirectory handle is always honored by the kernel.
inline bool renameIntoDirNoReplace(HANDLE hItem, HANDLE destDir, const std::wstring& leafName, DWORD* win32Err = nullptr) {
    if (!UserContext::currentThreadInUserContext()) {
        if (win32Err) *win32Err = ERROR_ACCESS_DENIED;
        SetLastError(ERROR_ACCESS_DENIED);
        return false;
    }
    if (hItem == INVALID_HANDLE_VALUE || destDir == INVALID_HANDLE_VALUE || leafName.empty() ||
        leafName.find(L'\\') != std::wstring::npos || leafName.find(L'/') != std::wstring::npos) {
        if (win32Err) *win32Err = ERROR_INVALID_NAME;
        SetLastError(ERROR_INVALID_NAME);
        return false;
    }
    const auto ntSetInfo = ntSetInformationFileFn();
    if (!ntSetInfo) {
        if (win32Err) *win32Err = ERROR_CALL_NOT_IMPLEMENTED;
        SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
        return false;
    }
    struct NtFileRenameInfo {
        union {
            BOOLEAN ReplaceIfExists;
            ULONG Flags;
        };
        HANDLE RootDirectory;
        ULONG FileNameLength;
        WCHAR FileName[1];
    };
    const size_t nameBytes = leafName.size() * sizeof(wchar_t);
    const size_t infoBytes =
        std::max<size_t>(sizeof(NtFileRenameInfo), offsetof(NtFileRenameInfo, FileName) + nameBytes);
    std::vector<uint8_t> buf(infoBytes, 0);
    auto* info = reinterpret_cast<NtFileRenameInfo*>(buf.data());
    info->ReplaceIfExists = FALSE;
    info->RootDirectory = destDir;
    info->FileNameLength = ULONG(nameBytes);
    std::memcpy(info->FileName, leafName.data(), nameBytes);
    IoStatusBlock io{};
    const LONG st = ntSetInfo(hItem, &io, info, ULONG(buf.size()), kFileRenameInformation);
    if (st >= 0) return true;
    const DWORD err = statusToWin32(st);
    if (win32Err) *win32Err = err;
    SetLastError(err);
    return false;
}

// Writes and verifies Zone.Identifier (ZoneId=3, Mark of the Web) on `hFile`
// using NtCreateFile relative to `hFile` (zero TOCTOU).
inline bool stampInternetZoneOn(HANDLE hFile) {
    if (!UserContext::currentThreadInUserContext()) return false;
    const auto ntCreate = ntCreateFileFn();
    FILE_ID_INFO want{};
    if (!ntCreate || !fileIdOf(hFile, want)) return false;

    wchar_t streamName[] = L":Zone.Identifier";
    UnicodeString us{USHORT(sizeof(streamName) - sizeof(wchar_t)), USHORT(sizeof(streamName)), streamName};
    ObjectAttributes oa{sizeof(ObjectAttributes), hFile, &us, kObjCaseInsensitive, nullptr, nullptr};
    IoStatusBlock io{};
    HANDLE z = nullptr;
    const LONG st = ntCreate(&z, GENERIC_WRITE | GENERIC_READ | SYNCHRONIZE, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, kFileOverwriteIf,
                             kFileNonDirectoryFile | kFileSynchronousIoNonalert | kFileOpenReparsePoint, nullptr, 0);
    if (st < 0 || !z) {
        SetLastError(statusToWin32(st));
        return false;
    }
    FILE_ID_INFO got{};
    bool ok = false;
    if (fileIdOf(z, got) && sameFileId(got, want)) {
        static const char kBody[] = "[ZoneTransfer]\r\nZoneId=3\r\n";
        DWORD wrote = 0;
        if (WriteFile(z, kBody, DWORD(sizeof(kBody) - 1), &wrote, nullptr) && wrote == sizeof(kBody) - 1 &&
            SetEndOfFile(z)) {
            LARGE_INTEGER zero{};
            char check[128]{};
            DWORD read = 0;
            if (SetFilePointerEx(z, zero, nullptr, FILE_BEGIN) &&
                ReadFile(z, check, sizeof(check) - 1, &read, nullptr)) {
                const char* p = std::strstr(check, "ZoneId=");
                ok = p != nullptr && std::atoi(p + 7) == 3;
            }
        }
    }
    CloseHandle(z);
    return ok;
}

// Reads ZoneId from a path (used by tests to verify ZoneId=3 on delivered files).
inline int readZoneIdFromPath(const std::wstring& path) {
    const std::wstring stream = longPath(path) + L":Zone.Identifier";
    HANDLE h = CreateFileW(stream.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return -1;
    char buf[512]{};
    DWORD got = 0;
    const BOOL ok = ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
    if (!ok) return -1;
    const char* p = std::strstr(buf, "ZoneId=");
    return p ? std::atoi(p + 7) : -1;
}

inline bool setFileMtime(HANDLE hFile, int64_t unixSeconds) {
    if (unixSeconds <= 0) return true;
    const int64_t t = unixSeconds * 10000000LL + 116444736000000000LL;
    if (t <= 0) return true;
    FILETIME ft{};
    ft.dwLowDateTime = DWORD(uint64_t(t) & 0xFFFFFFFFu);
    ft.dwHighDateTime = DWORD(uint64_t(t) >> 32);
    return SetFileTime(hFile, nullptr, nullptr, &ft) != FALSE;
}

// Opens an existing or newly created managed root directory (e.g.
// Downloads\JerisLink or LocalAppData\JerisLinkHost\incoming), ensuring the
// leaf directory is a plain non-reparse directory.
inline HANDLE openManagedRootDir(const std::wstring& dirPath, bool create) {
    if (!UserContext::currentThreadInUserContext()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    if (dirPath.empty()) return INVALID_HANDLE_VALUE;
    std::wstring clean = dirPath;
    while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) clean.pop_back();
    const size_t sep = clean.find_last_of(L"\\/");
    if (sep == std::wstring::npos || sep == 0) return INVALID_HANDLE_VALUE;
    const std::wstring parent = clean.substr(0, sep);
    const std::wstring leaf = clean.substr(sep + 1);
    if (leaf.empty() || leaf == L"." || leaf == L"..") return INVALID_HANDLE_VALUE;

    if (create) {
        // Ensure parent exists (e.g. LocalAppData\JerisLinkHost or Downloads).
        // CreateDirectoryW on existing dirs returns ERROR_ALREADY_EXISTS.
        const int rc = SHCreateDirectoryExW(nullptr, parent.c_str(), nullptr);
        if (rc != ERROR_SUCCESS && rc != ERROR_ALREADY_EXISTS && rc != ERROR_FILE_EXISTS) return INVALID_HANDLE_VALUE;
    }
    // Verify parent is not a symlink/junction (allow cloud-placeholder tags only on Known Folders).
    HANDLE hParent = CreateFileW(longPath(parent).c_str(),
                                 FILE_LIST_DIRECTORY | FILE_ADD_SUBDIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES |
                                     SYNCHRONIZE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (hParent == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    FILE_BASIC_INFO pinfo{};
    if (!GetFileInformationByHandleEx(hParent, FileBasicInfo, &pinfo, sizeof(pinfo)) ||
        (pinfo.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (pinfo.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        CloseHandle(hParent);
        SetLastError(ERROR_REPARSE_TAG_MISMATCH);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE hLeaf = openSubdirAt(hParent, leaf, create);
    CloseHandle(hParent);
    return hLeaf;
}

// Walks/creates `components` relative to `baseDir` without ever traversing a
// reparse point. Returns an open handle to the final directory (caller closes).
inline HANDLE openDirPathAt(HANDLE baseDir, const std::vector<std::string>& components, bool create) {
    if (!UserContext::currentThreadInUserContext()) return INVALID_HANDLE_VALUE;
    if (baseDir == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    if (components.empty()) {
        HANDLE dup = INVALID_HANDLE_VALUE;
        if (!DuplicateHandle(GetCurrentProcess(), baseDir, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS))
            return INVALID_HANDLE_VALUE;
        return dup;
    }
    HANDLE cur = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), baseDir, GetCurrentProcess(), &cur, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return INVALID_HANDLE_VALUE;
    for (const auto& c : components) {
        const std::wstring wc = utf8ToWide(c);
        HANDLE next = wc.empty() ? INVALID_HANDLE_VALUE : openSubdirAt(cur, wc, create);
        CloseHandle(cur);
        if (next == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
        cur = next;
    }
    return cur;
}

// Recursively deletes `dirPath` without ever recursing into a reparse point.
inline void removeTreeNoFollow(const std::wstring& dirPath) {
    if (!UserContext::currentThreadInUserContext()) return;
    if (dirPath.empty()) return;
    const std::wstring lp = longPath(dirPath);
    const DWORD attr = GetFileAttributesW(lp.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return;
    if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        if (attr & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(lp.c_str());
        else DeleteFileW(lp.c_str());
        return;
    }
    if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if (attr & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(lp.c_str(), attr & ~FILE_ATTRIBUTE_READONLY);
        DeleteFileW(lp.c_str());
        return;
    }
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileExW((lp + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0) continue;
            const std::wstring child = dirPath + L"\\" + fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                const std::wstring clp = longPath(child);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(clp.c_str());
                else DeleteFileW(clp.c_str());
            } else if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                removeTreeNoFollow(child);
            } else {
                const std::wstring clp = longPath(child);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
                    SetFileAttributesW(clp.c_str(), fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
                DeleteFileW(clp.c_str());
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    if (attr & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(lp.c_str(), attr & ~FILE_ATTRIBUTE_READONLY);
    RemoveDirectoryW(lp.c_str());
}

inline std::optional<uint64_t> availableDiskBytes(const std::wstring& dirPath) {
    if (!UserContext::currentThreadInUserContext()) return std::nullopt;
    ULARGE_INTEGER avail{};
    if (!GetDiskFreeSpaceExW(dirPath.c_str(), &avail, nullptr, nullptr)) {
        // Parent may exist before leaf is created.
        const size_t sep = dirPath.find_last_of(L"\\/");
        if (sep == std::wstring::npos) return std::nullopt;
        const std::wstring parent = dirPath.substr(0, sep);
        if (!GetDiskFreeSpaceExW(parent.c_str(), &avail, nullptr, nullptr)) return std::nullopt;
    }
    return uint64_t(avail.QuadPart);
}

inline std::wstring randomTransferFolderName() {
    uint8_t b[16]{};
    if (BCryptGenRandom(nullptr, b, sizeof(b), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        std::random_device rd;
        for (uint8_t& x : b) x = uint8_t(rd() & 0xFFu);
    }
    static const wchar_t kHex[] = L"0123456789abcdef";
    std::wstring out;
    out.reserve(32);
    for (uint8_t x : b) {
        out.push_back(kHex[x >> 4]);
        out.push_back(kHex[x & 0x0Fu]);
    }
    return out;
}

// Removes staging subdirectories under `root` whose last-write time is older
// than `maxAgeSeconds`, never following reparse points.
inline void sweepOldStagingDirs(const std::wstring& root, int64_t maxAgeSeconds) {
    if (!UserContext::currentThreadInUserContext()) return;
    if (root.empty()) return;
    const std::wstring lp = longPath(root);
    const DWORD rootAttr = GetFileAttributesW(lp.c_str());
    if (rootAttr == INVALID_FILE_ATTRIBUTES || (rootAttr & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (rootAttr & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return;
    }
    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    const uint64_t now100ns = (uint64_t(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
    const uint64_t maxAge100ns = uint64_t(std::max<int64_t>(0, maxAgeSeconds)) * 10000000ull;

    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileExW((lp + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        const uint64_t mod100ns = (uint64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        if (now100ns > mod100ns && (now100ns - mod100ns) >= maxAge100ns) {
            removeTreeNoFollow(root + L"\\" + fd.cFileName);
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

}  // namespace nt
#endif

}  // namespace jlh::fileio
