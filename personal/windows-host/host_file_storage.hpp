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
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwchar>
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
// without following reparse points, using the requested access mask. Refuses
// if the target is a reparse point or not a directory.
inline HANDLE openSubdirAtWithAccess(HANDLE parentDir, const std::wstring& component, bool create, ACCESS_MASK access,
                                     bool hidden = false) {
    if (!UserContext::currentThreadInUserContext()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    if (parentDir == INVALID_HANDLE_VALUE || component.empty() || component == L"." || component == L".." ||
        component.find(L'\\') != std::wstring::npos || component.find(L'/') != std::wstring::npos ||
        component.find(L':') != std::wstring::npos) {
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
    const LONG st = ntCreate(&h, access, &oa, &io, nullptr, attrs,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, create ? kFileOpenIf : kFileOpen,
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

inline HANDLE openSubdirAt(HANDLE parentDir, const std::wstring& component, bool create, bool hidden = false) {
    return openSubdirAtWithAccess(parentDir, component, create,
                                  FILE_LIST_DIRECTORY | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_TRAVERSE |
                                      FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                  hidden);
}

// Opens an existing single-component entry (file, directory, or reparse point)
// relative to `parentDir` without following reparse points. Callers inspect
// FileBasicInfo on the returned handle to handle reparse points / directories.
inline HANDLE openEntryAt(HANDLE parentDir, const std::wstring& component, ACCESS_MASK access, ULONG shareMode,
                          ULONG extraOptions = 0) {
    if (!UserContext::currentThreadInUserContext()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    if (parentDir == INVALID_HANDLE_VALUE || component.empty() || component == L"." || component == L".." ||
        component.find(L'\\') != std::wstring::npos || component.find(L'/') != std::wstring::npos ||
        component.find(L':') != std::wstring::npos) {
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
    const LONG st = ntCreate(&h, access, &oa, &io, nullptr, 0, shareMode, kFileOpen,
                             kFileSynchronousIoNonalert | kFileOpenReparsePoint | extraOptions, nullptr, 0);
    if (st < 0 || !h) {
        SetLastError(statusToWin32(st));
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
// using NtSetInformationFile so a non-null RootDirectory handle is always
// honored by the kernel.
inline bool renameIntoDir(HANDLE hItem, HANDLE destDir, const std::wstring& leafName, bool replaceIfExists,
                          DWORD* win32Err = nullptr) {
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
    info->ReplaceIfExists = replaceIfExists ? TRUE : FALSE;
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

inline bool renameIntoDirNoReplace(HANDLE hItem, HANDLE destDir, const std::wstring& leafName, DWORD* win32Err = nullptr) {
    return renameIntoDir(hItem, destDir, leafName, /*replaceIfExists=*/false, win32Err);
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

// Overflow-safe Unix seconds -> Windows FILETIME conversion.
// Windows FILETIME epoch is 1601-01-01 (11644473600 s before 1970-01-01), and
// SetFileTime expects a non-negative signed 64-bit 100ns tick count.
inline constexpr int64_t kFileTimeUnixEpochTicks = 116444736000000000LL;
inline constexpr int64_t kMaxValidUnixSeconds = (INT64_MAX - kFileTimeUnixEpochTicks) / 10000000LL;

inline bool unixSecondsToFileTime(int64_t unixSeconds, FILETIME& out) {
    out = FILETIME{};
    if (unixSeconds <= 0 || unixSeconds > kMaxValidUnixSeconds) return false;
    const uint64_t t = uint64_t(unixSeconds) * 10000000ull + uint64_t(kFileTimeUnixEpochTicks);
    out.dwLowDateTime = DWORD(t & 0xFFFFFFFFull);
    out.dwHighDateTime = DWORD(t >> 32);
    return true;
}

inline bool setFileMtime(HANDLE hFile, int64_t unixSeconds) {
    if (unixSeconds == 0) return true;  // unset
    FILETIME ft{};
    if (!unixSecondsToFileTime(unixSeconds, ft)) return false;
    return SetFileTime(hFile, nullptr, nullptr, &ft) != FALSE;
}

// Parses an absolute Windows local drive path ("C:\a\b" or "\\?\C:\a\b") or
// optionally a UNC path ("\\server\share\a\b" or "\\?\UNC\server\share\a\b")
// into its volume/share root ("\\?\C:\" or "\\?\UNC\server\share\") and
// non-empty validated path components. Rejects ".", "..", embedded NUL, and
// ":" inside components.
inline bool splitAbsolutePath(const std::wstring& rawPath, bool allowUnc, std::wstring& rootOut,
                              std::vector<std::wstring>& componentsOut) {
    rootOut.clear();
    componentsOut.clear();
    if (rawPath.size() < 3) return false;
    for (wchar_t c : rawPath) {
        if (c == L'\0') return false;
    }
    auto isSep = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    auto isDriveLetter = [](wchar_t c) { return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); };

    size_t restStart = 0;
    if (rawPath.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        if (!allowUnc) return false;
        const size_t srvStart = 8;
        const size_t srvEnd = rawPath.find_first_of(L"\\/", srvStart);
        if (srvEnd == std::wstring::npos || srvEnd == srvStart) return false;
        const size_t shStart = srvEnd + 1;
        const size_t shEnd = rawPath.find_first_of(L"\\/", shStart);
        const std::wstring server = rawPath.substr(srvStart, srvEnd - srvStart);
        const std::wstring share =
            (shEnd == std::wstring::npos) ? rawPath.substr(shStart) : rawPath.substr(shStart, shEnd - shStart);
        if (server.empty() || share.empty() || server == L"." || server == L".." || share == L"." || share == L"..")
            return false;
        rootOut = L"\\\\?\\UNC\\" + server + L"\\" + share + L"\\";
        restStart = (shEnd == std::wstring::npos) ? rawPath.size() : shEnd + 1;
    } else if (rawPath.rfind(L"\\\\?\\", 0) == 0) {
        if (rawPath.size() < 7 || !isDriveLetter(rawPath[4]) || rawPath[5] != L':' || !isSep(rawPath[6])) return false;
        rootOut = std::wstring(L"\\\\?\\") + rawPath[4] + L":\\";
        restStart = 7;
    } else if (isSep(rawPath[0]) && isSep(rawPath[1])) {
        if (!allowUnc || rawPath[2] == L'?' || rawPath[2] == L'.' || isSep(rawPath[2])) return false;
        const size_t srvStart = 2;
        const size_t srvEnd = rawPath.find_first_of(L"\\/", srvStart);
        if (srvEnd == std::wstring::npos || srvEnd == srvStart) return false;
        const size_t shStart = srvEnd + 1;
        const size_t shEnd = rawPath.find_first_of(L"\\/", shStart);
        const std::wstring server = rawPath.substr(srvStart, srvEnd - srvStart);
        const std::wstring share =
            (shEnd == std::wstring::npos) ? rawPath.substr(shStart) : rawPath.substr(shStart, shEnd - shStart);
        if (server.empty() || share.empty() || server == L"." || server == L".." || share == L"." || share == L"..")
            return false;
        rootOut = L"\\\\?\\UNC\\" + server + L"\\" + share + L"\\";
        restStart = (shEnd == std::wstring::npos) ? rawPath.size() : shEnd + 1;
    } else if (isDriveLetter(rawPath[0]) && rawPath[1] == L':' && isSep(rawPath[2])) {
        rootOut = std::wstring(L"\\\\?\\") + rawPath[0] + L":\\";
        restStart = 3;
    } else {
        return false;
    }

    size_t i = restStart;
    while (i < rawPath.size()) {
        while (i < rawPath.size() && isSep(rawPath[i])) ++i;
        if (i >= rawPath.size()) break;
        const size_t start = i;
        while (i < rawPath.size() && !isSep(rawPath[i])) ++i;
        std::wstring comp = rawPath.substr(start, i - start);
        if (comp.empty() || comp == L"." || comp == L".." || comp.find(L':') != std::wstring::npos) return false;
        componentsOut.push_back(std::move(comp));
    }
    return !componentsOut.empty();
}

// Opens a volume or UNC share root directory handle without following reparse points.
inline HANDLE openRootDirHandle(const std::wstring& rootDir) {
    if (!UserContext::currentThreadInUserContext()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE hRoot = CreateFileW(rootDir.c_str(), FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (hRoot == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    if (!isPlainDirectoryHandle(hRoot)) {
        CloseHandle(hRoot);
        SetLastError(ERROR_REPARSE_TAG_MISMATCH);
        return INVALID_HANDLE_VALUE;
    }
    return hRoot;
}

// Walks `dirPath` component-by-component from the volume root (`X:\`),
// opening every ancestor and the leaf via NtCreateFile + FILE_OPEN_REPARSE_POINT
// and verifying every single component is a plain non-reparse directory.
inline HANDLE openManagedRootDir(const std::wstring& dirPath, bool create) {
    if (!UserContext::currentThreadInUserContext()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    std::wstring root;
    std::vector<std::wstring> comps;
    if (!splitAbsolutePath(dirPath, /*allowUnc=*/false, root, comps)) {
        SetLastError(ERROR_INVALID_NAME);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE cur = openRootDirHandle(root);
    if (cur == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;

    for (size_t i = 0; i + 1 < comps.size(); ++i) {
        // Open existing ancestor with minimal traverse/read-attr access so
        // read-only system ancestors like C:\Users succeed for non-admins.
        HANDLE next = openSubdirAtWithAccess(cur, comps[i], /*create=*/false,
                                             FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE);
        if (next == INVALID_HANDLE_VALUE && create) {
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                next = openSubdirAtWithAccess(cur, comps[i], /*create=*/true,
                                              FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE);
            }
        }
        CloseHandle(cur);
        if (next == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
        cur = next;
    }
    HANDLE leaf = openSubdirAt(cur, comps.back(), create);
    CloseHandle(cur);
    return leaf;
}

// Walks from volume/share root through EVERY ancestor directory (refusing any
// reparse point along the ancestor chain) and opens the final leaf relative to
// its verified parent directory handle with FILE_OPEN_REPARSE_POINT.
// Sets `*ancestorReparseOut = true` if an ancestor component was a reparse point.
inline HANDLE openPathNoReparse(const std::wstring& rawPath, ACCESS_MASK leafAccess, ULONG leafShare,
                                ULONG leafOptions, bool allowUnc, bool* ancestorReparseOut = nullptr) {
    if (ancestorReparseOut) *ancestorReparseOut = false;
    if (!UserContext::currentThreadInUserContext()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    std::wstring root;
    std::vector<std::wstring> comps;
    if (!splitAbsolutePath(rawPath, allowUnc, root, comps)) {
        SetLastError(ERROR_INVALID_NAME);
        return INVALID_HANDLE_VALUE;
    }
    HANDLE cur = openRootDirHandle(root);
    if (cur == INVALID_HANDLE_VALUE) {
        if (ancestorReparseOut && GetLastError() == ERROR_REPARSE_TAG_MISMATCH) *ancestorReparseOut = true;
        return INVALID_HANDLE_VALUE;
    }
    for (size_t i = 0; i + 1 < comps.size(); ++i) {
        HANDLE next = openSubdirAtWithAccess(cur, comps[i], /*create=*/false,
                                             FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE);
        const DWORD err = GetLastError();
        CloseHandle(cur);
        if (next == INVALID_HANDLE_VALUE) {
            if (ancestorReparseOut && err == ERROR_REPARSE_TAG_MISMATCH) *ancestorReparseOut = true;
            SetLastError(err);
            return INVALID_HANDLE_VALUE;
        }
        cur = next;
    }
    HANDLE leaf = openEntryAt(cur, comps.back(), leafAccess, leafShare, leafOptions);
    const DWORD err = GetLastError();
    CloseHandle(cur);
    if (leaf == INVALID_HANDLE_VALUE) SetLastError(err);
    return leaf;
}

// Enumerates direct child names of an already-opened verified directory handle
// without ever reopening by string path.
inline bool enumDirNames(HANDLE hDir, std::vector<std::wstring>& namesOut) {
    namesOut.clear();
    if (!UserContext::currentThreadInUserContext()) {
        SetLastError(ERROR_ACCESS_DENIED);
        return false;
    }
    if (!isPlainDirectoryHandle(hDir)) {
        SetLastError(ERROR_REPARSE_TAG_MISMATCH);
        return false;
    }
    std::vector<uint64_t> buf(4096, 0);  // 32 KiB, 8-byte aligned
    FILE_INFO_BY_HANDLE_CLASS cls = FileFullDirectoryRestartInfo;
    for (;;) {
        if (!GetFileInformationByHandleEx(hDir, cls, buf.data(), DWORD(buf.size() * sizeof(uint64_t)))) {
            const DWORD err = GetLastError();
            if (err == ERROR_NO_MORE_FILES || err == ERROR_FILE_NOT_FOUND) return true;
            return false;
        }
        cls = FileFullDirectoryInfo;
        const auto* base = reinterpret_cast<const uint8_t*>(buf.data());
        const size_t totalBytes = buf.size() * sizeof(uint64_t);
        size_t off = 0;
        for (;;) {
            if (off + offsetof(FILE_FULL_DIR_INFO, FileName) > totalBytes) return false;
            const auto* info = reinterpret_cast<const FILE_FULL_DIR_INFO*>(base + off);
            const size_t nameBytes = info->FileNameLength;
            if (off + offsetof(FILE_FULL_DIR_INFO, FileName) + nameBytes > totalBytes) return false;
            const size_t nameChars = nameBytes / sizeof(wchar_t);
            std::wstring name(info->FileName, nameChars);
            if (name != L"." && name != L"..") namesOut.push_back(std::move(name));
            if (info->NextEntryOffset == 0) break;
            if (info->NextEntryOffset > totalBytes - off) return false;
            off += info->NextEntryOffset;
        }
    }
}

// Unlinks an already-opened handle (plain file, empty plain dir, or reparse
// point) without reopening by path. Clears read-only attribute if needed.
inline bool deleteByHandle(HANDLE h) {
    if (!UserContext::currentThreadInUserContext() || h == INVALID_HANDLE_VALUE || h == nullptr) return false;
#if defined(FILE_DISPOSITION_FLAG_DELETE) && defined(FILE_DISPOSITION_FLAG_POSIX_SEMANTICS) && \
    defined(FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE)
    {
        FILE_DISPOSITION_INFO_EX ex{};
        ex.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS |
                   FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
        if (SetFileInformationByHandle(h, FileDispositionInfoEx, &ex, sizeof(ex))) return true;
    }
#endif
    FILE_BASIC_INFO bi{};
    if (GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi)) &&
        (bi.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
        FILE_BASIC_INFO clearRo{};
        DWORD attrs = bi.FileAttributes & ~FILE_ATTRIBUTE_READONLY;
        clearRo.FileAttributes = attrs ? attrs : FILE_ATTRIBUTE_NORMAL;
        SetFileInformationByHandle(h, FileBasicInfo, &clearRo, sizeof(clearRo));
    }
    FILE_DISPOSITION_INFO disp{};
    disp.DeleteFile = TRUE;
    return SetFileInformationByHandle(h, FileDispositionInfo, &disp, sizeof(disp)) != FALSE;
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

inline void removeTreeAt(HANDLE parentDir, const std::wstring& leaf);

// Recursively unlinks every child of an ALREADY-OPEN verified plain directory
// handle `hDir` (opened with FILE_LIST_DIRECTORY | DELETE | FILE_READ_ATTRIBUTES |
// FILE_WRITE_ATTRIBUTES | SYNCHRONIZE) and then unlinks `hDir` itself — zero
// path-based reopens and never recurses into reparse points.
inline void removeDirContentsAndSelf(HANDLE hDir) {
    if (!UserContext::currentThreadInUserContext()) return;
    if (!isPlainDirectoryHandle(hDir)) return;
    std::vector<std::wstring> children;
    if (enumDirNames(hDir, children)) {
        for (const auto& name : children) {
            removeTreeAt(hDir, name);
        }
    }
    deleteByHandle(hDir);
}

// Opens `leaf` relative to `parentDir` once with FILE_OPEN_REPARSE_POINT and
// deletes it through that verified handle (recursing only into plain dirs).
inline void removeTreeAt(HANDLE parentDir, const std::wstring& leaf) {
    if (!UserContext::currentThreadInUserContext()) return;
    if (parentDir == INVALID_HANDLE_VALUE || leaf.empty() || leaf == L"." || leaf == L"..") return;
    const ULONG share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE h = openEntryAt(parentDir, leaf,
                           FILE_LIST_DIRECTORY | DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
                           share);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
        h = openEntryAt(parentDir, leaf, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE, share);
    }
    if (h == INVALID_HANDLE_VALUE) return;

    FILE_BASIC_INFO bi{};
    if (GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi))) {
        if ((bi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            deleteByHandle(h);
        } else {
            removeDirContentsAndSelf(h);
        }
    }
    CloseHandle(h);
}

// Recursively deletes `dirPath` by walking from the volume root without ever
// traversing an ancestor or descendant reparse point, deleting strictly via
// verified handles.
inline void removeTreeNoFollow(const std::wstring& dirPath) {
    if (!UserContext::currentThreadInUserContext()) return;
    if (dirPath.empty()) return;
    const ULONG share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE h = openPathNoReparse(dirPath,
                                 FILE_LIST_DIRECTORY | DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES |
                                     SYNCHRONIZE,
                                 share, 0, /*allowUnc=*/false);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
        h = openPathNoReparse(dirPath, DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE, share, 0,
                              /*allowUnc=*/false);
    }
    if (h == INVALID_HANDLE_VALUE) return;

    FILE_BASIC_INFO bi{};
    if (GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi))) {
        if ((bi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            deleteByHandle(h);
        } else {
            removeDirContentsAndSelf(h);
        }
    }
    CloseHandle(h);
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

inline constexpr wchar_t kTransferLockFileName[] = L".jltransfer.lock";
inline constexpr char kTransferLockMagic[] = "JLSTG1\n";

inline bool isTransferFolderName(const std::wstring& name) {
    if (name.size() != 32) return false;
    for (wchar_t c : name) {
        const bool ok = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f');
        if (!ok) return false;
    }
    return true;
}

// Creates and holds an exclusive (shareMode = 0) staging ownership marker
// `.jltransfer.lock` inside `dirH`. While held open, no sweeper can delete
// this transfer directory; if the process crashes, the OS closes the handle
// and a subsequent host with exclusive startup ownership recognizes it as an
// orphan and cleans it up safely.
inline HANDLE createTransferLockAt(HANDLE dirH) {
    if (!UserContext::currentThreadInUserContext() || dirH == INVALID_HANDLE_VALUE) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    const auto ntCreate = ntCreateFileFn();
    if (!ntCreate) {
        SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
        return INVALID_HANDLE_VALUE;
    }
    const std::wstring leaf(kTransferLockFileName);
    const size_t bytes = leaf.size() * sizeof(wchar_t);
    UnicodeString us{USHORT(bytes), USHORT(bytes), const_cast<PWSTR>(leaf.data())};
    ObjectAttributes oa{sizeof(ObjectAttributes), dirH, &us, kObjCaseInsensitive, nullptr, nullptr};
    IoStatusBlock io{};
    HANDLE h = nullptr;
    const LONG st = ntCreate(&h, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &oa, &io, nullptr, FILE_ATTRIBUTE_HIDDEN,
                             /*ShareAccess=*/0, kFileCreate,
                             kFileNonDirectoryFile | kFileSynchronousIoNonalert | kFileOpenReparsePoint, nullptr, 0);
    if (st < 0 || !h) {
        SetLastError(statusToWin32(st));
        return INVALID_HANDLE_VALUE;
    }
    DWORD wrote = 0;
    const DWORD want = DWORD(sizeof(kTransferLockMagic) - 1);
    if (!WriteFile(h, kTransferLockMagic, want, &wrote, nullptr) || wrote != want) {
        const DWORD err = GetLastError();
        CloseHandle(h);
        SetLastError(err);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

// Resolves a canonical local Win32 path from an already-open verified handle.
inline bool finalPathFromHandle(HANDLE h, std::wstring& out) {
    out.clear();
    if (h == INVALID_HANDLE_VALUE || h == nullptr) return false;
    DWORD cap = 512;
    for (int tries = 0; tries < 6; ++tries) {
        std::wstring buf(cap, L'\0');
        const DWORD n = GetFinalPathNameByHandleW(h, buf.data(), cap, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n == 0) return false;
        if (n < cap) {
            buf.resize(n);
            if (buf.rfind(L"\\\\?\\UNC\\", 0) == 0) {
                out = L"\\\\" + buf.substr(8);
            } else if (buf.rfind(L"\\\\?\\", 0) == 0 && buf.size() - 4 < MAX_PATH) {
                out = buf.substr(4);
            } else {
                out = std::move(buf);
            }
            return !out.empty();
        }
        if (n >= 32768) return false;
        cap = n + 1;
    }
    return false;
}

// Removes ONLY recognizable, non-active JerisLink staging subdirectories under
// an already-open verified directory handle `hRoot`:
//  1. Directory name must be a 32-character lowercase hex transfer UUID.
//  2. Must be a plain non-reparse directory.
//  3. Must contain a plain non-reparse `.jltransfer.lock` file that can be
//     opened EXCLUSIVELY (shareMode = 0 — fails with ERROR_SHARING_VIOLATION
//     if any live transfer still holds the lock!) and starts with "JLSTG1\n".
//  4. If `maxAgeSeconds > 0`, last-write time must be older than `maxAgeSeconds`.
inline void sweepOpenStagingDir(HANDLE hRoot, int64_t maxAgeSeconds) {
    if (!UserContext::currentThreadInUserContext()) return;
    if (!isPlainDirectoryHandle(hRoot)) return;
    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    const uint64_t now100ns = (uint64_t(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
    const uint64_t maxAge100ns = maxAgeSeconds <= 0 ? 0ull : uint64_t(maxAgeSeconds) * 10000000ull;

    std::vector<std::wstring> children;
    if (!enumDirNames(hRoot, children)) return;
    const ULONG share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    for (const auto& name : children) {
        if (!isTransferFolderName(name)) continue;
        HANDLE hChild = openEntryAt(
            hRoot, name, FILE_LIST_DIRECTORY | DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
            share);
        if (hChild == INVALID_HANDLE_VALUE) continue;
        FILE_BASIC_INFO bi{};
        if (GetFileInformationByHandleEx(hChild, FileBasicInfo, &bi, sizeof(bi)) &&
            (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
            (bi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
            const uint64_t mod100ns = uint64_t(bi.LastWriteTime.QuadPart);
            if (maxAgeSeconds <= 0 || (now100ns > mod100ns && (now100ns - mod100ns) >= maxAge100ns)) {
                // Exclusively claim `.jltransfer.lock` (shareMode = 0): skips
                // any active transfer AND any unrecognized user directory.
                HANDLE hLock = openEntryAt(hChild, kTransferLockFileName,
                                           FILE_READ_DATA | DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES |
                                               SYNCHRONIZE,
                                           /*share=*/0, kFileNonDirectoryFile);
                if (hLock != INVALID_HANDLE_VALUE) {
                    FILE_BASIC_INFO lbi{};
                    char magic[16]{};
                    DWORD got = 0;
                    const DWORD want = DWORD(sizeof(kTransferLockMagic) - 1);
                    const bool isOrphanMarker =
                        GetFileInformationByHandleEx(hLock, FileBasicInfo, &lbi, sizeof(lbi)) &&
                        (lbi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                        (lbi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
                        ReadFile(hLock, magic, want, &got, nullptr) && got == want &&
                        std::memcmp(magic, kTransferLockMagic, want) == 0;
                    if (isOrphanMarker) {
                        deleteByHandle(hLock);
                    }
                    CloseHandle(hLock);
                    if (isOrphanMarker) {
                        removeDirContentsAndSelf(hChild);
                    }
                }
            }
        }
        CloseHandle(hChild);
    }
}

// Removes staging subdirectories under `root` whose last-write time is older
// than `maxAgeSeconds`, walking from the volume root and never following
// reparse points.
inline void sweepOldStagingDirs(const std::wstring& root, int64_t maxAgeSeconds) {
    if (!UserContext::currentThreadInUserContext()) return;
    if (root.empty()) return;
    HANDLE hRoot = openManagedRootDir(root, /*create=*/false);
    if (hRoot == INVALID_HANDLE_VALUE) return;
    sweepOpenStagingDir(hRoot, maxAgeSeconds);
    CloseHandle(hRoot);
}

}  // namespace nt
#endif

}  // namespace jlh::fileio
