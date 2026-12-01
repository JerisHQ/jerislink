#include "host_fs_win.hpp"

#include <cstring>

namespace jlh::fsw {

namespace {

thread_local long gStatus = 0;

long fromWin32(DWORD e) { return long(0xC0070000u | (e & 0xFFFFu)); }   // NTSTATUS_FROM_WIN32
void noteWin32() { gStatus = fromWin32(GetLastError()); }

// NtCreateFile and NtSetInformationFile, declared here rather than through
// winternl.h (as the viewer does, file_pull.cpp).
struct JlUnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};
struct JlObjectAttributes {
    ULONG Length;
    HANDLE RootDirectory;
    JlUnicodeString* ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
};
struct JlIoStatus {
    union {
        LONG Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
};
using NtCreateFileFn = LONG(NTAPI*)(PHANDLE, ACCESS_MASK, JlObjectAttributes*, JlIoStatus*, PLARGE_INTEGER, ULONG, ULONG,
                                    ULONG, ULONG, PVOID, ULONG);
using NtSetInformationFileFn = LONG(NTAPI*)(HANDLE, JlIoStatus*, PVOID, ULONG, ULONG);

template <typename F>
F ntdll(const char* name) {
    return reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name)));
}

constexpr ULONG kObjCaseInsensitive = 0x40;
constexpr ULONG kFileOpen = 1, kFileCreate = 2, kFileOpenIf = 3, kFileOverwriteIf = 5;
constexpr ULONG kDirectoryFile = 0x1, kSynchronousIo = 0x20, kNonDirectoryFile = 0x40,
                kOpenReparsePoint = 0x200000;
constexpr ACCESS_MASK kDirAccess = FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY |
                                   FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE;
constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// One name relative to `root`, never following a reparse point at it
// (FILE_OPEN_REPARSE_POINT is always added).
Handle ntOpen(HANDLE root, const std::wstring& name, ACCESS_MASK access, ULONG attrs, ULONG share, ULONG disposition,
              ULONG options) {
    static const auto create = ntdll<NtCreateFileFn>("NtCreateFile");
    if (!create) {
        gStatus = long(0xC0000002);   // STATUS_NOT_IMPLEMENTED
        return {};
    }
    std::wstring buf = name;
    JlUnicodeString us{USHORT(buf.size() * sizeof(wchar_t)), USHORT(buf.size() * sizeof(wchar_t)), buf.data()};
    JlObjectAttributes oa{sizeof(JlObjectAttributes), root, &us, kObjCaseInsensitive, nullptr, nullptr};
    JlIoStatus io{};
    HANDLE h = nullptr;
    const LONG st = create(&h, access | SYNCHRONIZE, &oa, &io, nullptr, attrs, share, disposition,
                           options | kSynchronousIo | kOpenReparsePoint, nullptr, 0);
    gStatus = st;
    if (st < 0 || !h) return {};
    return Handle(h);
}

bool basicInfo(HANDLE h, FILE_BASIC_INFO& out) {
    if (GetFileInformationByHandleEx(h, FileBasicInfo, &out, sizeof(out))) return true;
    noteWin32();
    return false;
}

std::wstring longPath(const std::wstring& path) {
    if (path.rfind(L"\\\\?\\", 0) == 0) return path;
    DWORD n = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (n == 0) return path;
    std::wstring full(n, L'\0');
    n = GetFullPathNameW(path.c_str(), n, full.data(), nullptr);
    if (n == 0 || n >= full.size()) return path;
    full.resize(n);
    if (full.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + full.substr(2);
    return L"\\\\?\\" + full;
}

}  // namespace

long lastStatus() { return gStatus; }

bool validName(const std::wstring& name) {
    if (name.empty() || name.size() > 255 || name == L"." || name == L"..") return false;
    for (wchar_t c : name) {
        if (c < 0x20 || c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' || c == L'"' || c == L'<' ||
            c == L'>' || c == L'|')
            return false;
    }
    return true;
}

Handle openRoot(const std::wstring& path) {
    if (path.empty()) {
        gStatus = kBadName;
        return {};
    }
    Handle h(CreateFileW(longPath(path).c_str(), kDirAccess | READ_CONTROL, kShareAll, nullptr, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!h) {
        noteWin32();
        return {};
    }
    if (!isDirectory(h.get())) {
        gStatus = long(0xC0000103);   // STATUS_NOT_A_DIRECTORY
        return {};
    }
    gStatus = 0;
    return h;
}

Handle dir(HANDLE parent, const std::wstring& name, Make how, bool hidden, ACCESS_MASK extra, DWORD share) {
    if (!validName(name)) {
        gStatus = kBadName;
        return {};
    }
    const ULONG disposition = how == Make::Open ? kFileOpen : how == Make::Create ? kFileCreate : kFileOpenIf;
    Handle h = ntOpen(parent, name, kDirAccess | extra, hidden ? FILE_ATTRIBUTE_HIDDEN : FILE_ATTRIBUTE_NORMAL, share,
                      disposition, kDirectoryFile);
    if (!h) return {};
    if (isReparse(h.get())) {
        gStatus = kRefusedLink;
        return {};
    }
    if (hidden) {
        FILE_BASIC_INFO b{};
        if (basicInfo(h.get(), b) && !(b.FileAttributes & FILE_ATTRIBUTE_HIDDEN)) {
            FILE_BASIC_INFO set{};
            set.FileAttributes = b.FileAttributes | FILE_ATTRIBUTE_HIDDEN;
            SetFileInformationByHandle(h.get(), FileBasicInfo, &set, sizeof(set));
        }
    }
    gStatus = 0;
    return h;
}

Handle newFile(HANDLE parent, const std::wstring& name) {
    if (!validName(name)) {
        gStatus = kBadName;
        return {};
    }
    return ntOpen(parent, name, GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                  kFileCreate, kNonDirectoryFile);
}

Handle openFile(HANDLE parent, const std::wstring& name, ACCESS_MASK access, bool hidden) {
    if (!validName(name)) {
        gStatus = kBadName;
        return {};
    }
    Handle h = ntOpen(parent, name, access | FILE_READ_ATTRIBUTES, hidden ? FILE_ATTRIBUTE_HIDDEN : FILE_ATTRIBUTE_NORMAL,
                      FILE_SHARE_READ, kFileOpenIf, kNonDirectoryFile);
    if (!h) return {};
    if (isReparse(h.get())) {
        gStatus = kRefusedLink;
        return {};
    }
    gStatus = 0;
    return h;
}

Handle openName(HANDLE parent, const std::wstring& name, ACCESS_MASK access, DWORD share) {
    if (!validName(name)) {
        gStatus = kBadName;
        return {};
    }
    return ntOpen(parent, name, access, 0, share, kFileOpen, 0);
}

Handle reopen(HANDLE h, ACCESS_MASK access, DWORD share) {
    return ntOpen(h, std::wstring(), access, 0, share, kFileOpen, 0);
}

namespace {

bool isDriveLetter(wchar_t c) { return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); }

}  // namespace

bool splitPath(const std::wstring& path, std::wstring& root, std::vector<std::wstring>& names) {
    root.clear();
    names.clear();
    if (path.empty() || path.size() > 32767) return false;
    std::wstring p = path;
    for (wchar_t& c : p) {
        if (c == L'/') c = L'\\';
    }
    bool unc = false;
    std::wstring rest;
    if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        unc = true;
        rest = p.substr(8);
    } else if (p.rfind(L"\\\\?\\", 0) == 0) {
        rest = p.substr(4);   // must be a drive below ("\\?\GLOBALROOT", "\\?\Volume{...}" are not)
    } else if (p.rfind(L"\\\\", 0) == 0) {
        unc = true;   // "\\.\..." gets the server name "." below: refused
        rest = p.substr(2);
    } else {
        rest = p;
    }
    std::vector<std::wstring> parts;
    size_t at = 0;
    for (;;) {
        const size_t cut = rest.find(L'\\', at);
        parts.push_back(rest.substr(at, cut == std::wstring::npos ? std::wstring::npos : cut - at));
        if (cut == std::wstring::npos) break;
        at = cut + 1;
    }
    if (parts.size() > 1 && parts.back().empty()) parts.pop_back();   // one trailing '\'
    size_t first = 0;
    if (unc) {
        if (parts.size() < 2 || !validName(parts[0]) || !validName(parts[1])) return false;   // "." and "?" too
        root = L"\\\\?\\UNC\\" + parts[0] + L"\\" + parts[1] + L"\\";
        first = 2;
    } else {
        if (parts.empty() || parts[0].size() != 2 || !isDriveLetter(parts[0][0]) || parts[0][1] != L':') return false;
        root = L"\\\\?\\" + parts[0] + L"\\";
        first = 1;
    }
    for (size_t i = first; i < parts.size(); ++i) {
        if (!validName(parts[i])) {
            root.clear();
            names.clear();
            return false;
        }
        names.push_back(parts[i]);
    }
    if (names.empty()) {
        root.clear();
        return false;
    }
    return true;
}

Handle openPath(const std::wstring& path, ACCESS_MASK access, DWORD share) {
    std::wstring rootPath;
    std::vector<std::wstring> names;
    if (!splitPath(path, rootPath, names)) {
        gStatus = kBadName;
        return {};
    }
    // The drive or share root by path (a drive letter is the caller's own
    // name for a volume), then every name relative to the folder before it.
    // Folders on the way are opened for their attributes only, not
    // FILE_TRAVERSE: as with a path open, passing through needs no traverse
    // right (SeChangeNotifyPrivilege, which the user's token keeps).
    Handle cur(CreateFileW(rootPath.c_str(), FILE_READ_ATTRIBUTES | SYNCHRONIZE, kShareAll, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!cur) {
        noteWin32();
        return {};
    }
    if (!isDirectory(cur.get())) {
        gStatus = long(0xC0000103);   // STATUS_NOT_A_DIRECTORY
        return {};
    }
    for (size_t i = 0; i + 1 < names.size(); ++i) {
        Handle next = ntOpen(cur.get(), names[i], FILE_READ_ATTRIBUTES, 0, kShareAll, kFileOpen, kDirectoryFile);
        if (!next) return {};
        if (isReparse(next.get())) {
            gStatus = kRefusedLink;
            return {};
        }
        cur = std::move(next);
    }
    Handle h = ntOpen(cur.get(), names.back(), access, 0, share, kFileOpen, 0);
    if (!h) return {};
    gStatus = 0;
    return h;
}

bool renameTo(HANDLE h, HANDLE newParent, const std::wstring& name) {
    static const auto set = ntdll<NtSetInformationFileFn>("NtSetInformationFile");
    if (!validName(name)) {
        gStatus = kBadName;
        return false;
    }
    if (!set) {
        gStatus = long(0xC0000002);
        return false;
    }
    const size_t nameBytes = name.size() * sizeof(wchar_t);
    std::vector<uint8_t> buf(sizeof(FILE_RENAME_INFO) + nameBytes, 0);
    auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
    info->ReplaceIfExists = FALSE;
    info->RootDirectory = newParent;
    info->FileNameLength = DWORD(nameBytes);
    std::memcpy(info->FileName, name.data(), nameBytes);
    JlIoStatus io{};
    const LONG st = set(h, &io, info, ULONG(buf.size()), 10 /* FileRenameInformation */);
    gStatus = st;
    return st >= 0;
}

namespace {

bool markDeleted(HANDLE h) {
    // FileDispositionInfoEx (21): DELETE | POSIX_SEMANTICS |
    // IGNORE_READONLY_ATTRIBUTE, the name goes at once.
    struct {
        ULONG Flags;
    } ex{0x1 | 0x2 | 0x10};
    if (SetFileInformationByHandle(h, FILE_INFO_BY_HANDLE_CLASS(21), &ex, sizeof(ex))) return true;
    // Older systems and other file systems: clear read-only, delete on close.
    FILE_BASIC_INFO b{};
    if (basicInfo(h, b) && (b.FileAttributes & FILE_ATTRIBUTE_READONLY)) {
        FILE_BASIC_INFO set{};
        set.FileAttributes = (b.FileAttributes & ~DWORD(FILE_ATTRIBUTE_READONLY)) ? (b.FileAttributes & ~DWORD(FILE_ATTRIBUTE_READONLY))
                                                                                  : FILE_ATTRIBUTE_NORMAL;
        SetFileInformationByHandle(h, FileBasicInfo, &set, sizeof(set));
    }
    FILE_DISPOSITION_INFO del{};
    del.DeleteFile = TRUE;
    if (SetFileInformationByHandle(h, FileDispositionInfo, &del, sizeof(del))) return true;
    noteWin32();
    return false;
}

bool removeAt(HANDLE parent, const std::wstring& name, int depth) {
    if (depth > 1024) {
        gStatus = long(0xC00000E5);   // STATUS_INTERNAL_ERROR: too deep, left alone
        return false;
    }
    constexpr ACCESS_MASK base = DELETE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES;
    Handle h = openName(parent, name, base | FILE_LIST_DIRECTORY | FILE_TRAVERSE);
    if (!h && gStatus == long(0xC0000043)) h = openName(parent, name, base);   // a file someone reads unshared
    if (!h) return gStatus == kNameNotFound;
    if (isDirectory(h.get()) && !isReparse(h.get())) {
        std::vector<Child> kids;
        if (!list(h.get(), kids)) return false;
        bool all = true;
        for (const Child& k : kids) all = removeAt(h.get(), k.name, depth + 1) && all;
        if (!all) return false;
    }
    return markDeleted(h.get());
}

}  // namespace

bool removeTree(HANDLE parent, const std::wstring& name) { return removeAt(parent, name, 0); }

bool removeOpen(HANDLE h) {
    if (!h) {
        gStatus = long(0xC0000008);   // STATUS_INVALID_HANDLE
        return false;
    }
    if (isDirectory(h) && !isReparse(h)) {
        std::vector<Child> kids;
        if (!list(h, kids)) return false;
        bool all = true;
        for (const Child& k : kids) all = removeAt(h, k.name, 1) && all;
        if (!all) return false;
    }
    return markDeleted(h);
}

bool list(HANDLE dirHandle, std::vector<Child>& out) {
    // FILE_FULL_DIR_INFO (every file system has it), declared here.
    struct JlFullDirInfo {
        ULONG NextEntryOffset;
        ULONG FileIndex;
        LARGE_INTEGER CreationTime;
        LARGE_INTEGER LastAccessTime;
        LARGE_INTEGER LastWriteTime;
        LARGE_INTEGER ChangeTime;
        LARGE_INTEGER EndOfFile;
        LARGE_INTEGER AllocationSize;
        ULONG FileAttributes;
        ULONG FileNameLength;
        ULONG EaSize;
        WCHAR FileName[1];
    };
    out.clear();
    std::vector<uint64_t> buf(64 * 1024 / 8);
    bool first = true;
    for (;;) {
        const auto cls = FILE_INFO_BY_HANDLE_CLASS(first ? 15 /* FileFullDirectoryRestartInfo */
                                                         : 14 /* FileFullDirectoryInfo */);
        first = false;
        if (!GetFileInformationByHandleEx(dirHandle, cls, buf.data(), DWORD(buf.size() * 8))) {
            if (GetLastError() == ERROR_NO_MORE_FILES) break;
            noteWin32();
            return false;
        }
        const auto* base = reinterpret_cast<const uint8_t*>(buf.data());
        size_t off = 0;
        for (;;) {
            const auto* e = reinterpret_cast<const JlFullDirInfo*>(base + off);
            std::wstring n(e->FileName, e->FileNameLength / sizeof(wchar_t));
            if (n != L"." && n != L"..") {
                Child c;
                c.name = std::move(n);
                c.attrs = e->FileAttributes;
                c.size = uint64_t(e->EndOfFile.QuadPart);
                c.mtime = unixTime(e->LastWriteTime.QuadPart);
                c.created = unixTime(e->CreationTime.QuadPart);
                out.push_back(std::move(c));
            }
            if (e->NextEntryOffset == 0) break;
            off += e->NextEntryOffset;
        }
    }
    gStatus = 0;
    return true;
}

bool isReparse(HANDLE h) {
    FILE_ATTRIBUTE_TAG_INFO t{};
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &t, sizeof(t))) return true;
    return (t.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool isDirectory(HANDLE h) {
    FILE_ATTRIBUTE_TAG_INFO t{};
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &t, sizeof(t))) return false;
    return (t.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool fileIdOf(HANDLE h, FileId& out) {
    out = FileId{};
    FILE_ID_INFO info{};
    if (GetFileInformationByHandleEx(h, FileIdInfo, &info, sizeof(info))) {
        out.volume = info.VolumeSerialNumber;
        static_assert(sizeof(info.FileId) == 16, "FILE_ID_128");
        std::memcpy(out.id, &info.FileId, 16);
        return true;
    }
    BY_HANDLE_FILE_INFORMATION b{};
    if (!GetFileInformationByHandle(h, &b)) {
        noteWin32();
        return false;
    }
    out.volume = b.dwVolumeSerialNumber;
    const uint64_t index = (uint64_t(b.nFileIndexHigh) << 32) | b.nFileIndexLow;
    for (int i = 0; i < 8; ++i) out.id[i] = uint8_t(index >> (8 * i));
    return true;
}

bool sameId(const FileId& a, uint64_t volume, const uint8_t id[16]) {
    return a.volume == volume && std::memcmp(a.id, id, 16) == 0;
}

std::optional<uint64_t> sizeOf(HANDLE h) {
    FILE_STANDARD_INFO s{};
    if (!GetFileInformationByHandleEx(h, FileStandardInfo, &s, sizeof(s))) return std::nullopt;
    return uint64_t(s.EndOfFile.QuadPart);
}

std::optional<int64_t> mtimeOf(HANDLE h) {
    FILE_BASIC_INFO b{};
    if (!basicInfo(h, b)) return std::nullopt;
    return unixTime(b.LastWriteTime.QuadPart);
}

bool setMtime(HANDLE h, int64_t unixSeconds) {
    const int64_t ft = fileTime(unixSeconds);
    if (ft == 0) return false;
    FILE_BASIC_INFO b{};   // zero: left as it is
    b.LastWriteTime.QuadPart = ft;
    if (SetFileInformationByHandle(h, FileBasicInfo, &b, sizeof(b))) return true;
    noteWin32();
    return false;
}

bool markInternet(HANDLE h) {
    // NTFS counts delete access for the whole file: `h` (a new file, with
    // DELETE) needs the stream open to share delete.
    Handle z = ntOpen(h, L":Zone.Identifier", GENERIC_WRITE, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_DELETE,
                      kFileOverwriteIf, kNonDirectoryFile);
    if (!z) return false;
    static const char kZone[] = "[ZoneTransfer]\r\nZoneId=3\r\n";
    DWORD wrote = 0;
    if (!WriteFile(z.get(), kZone, DWORD(sizeof(kZone) - 1), &wrote, nullptr) || wrote != sizeof(kZone) - 1) {
        noteWin32();
        return false;
    }
    return true;
}

std::wstring pathOf(HANDLE h) {
    std::wstring out(512, L'\0');
    for (int i = 0; i < 2; ++i) {
        const DWORD n = GetFinalPathNameByHandleW(h, out.data(), DWORD(out.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n == 0) return {};
        if (n < out.size()) {
            out.resize(n);
            if (out.rfind(L"\\\\?\\UNC\\", 0) == 0) return L"\\\\" + out.substr(8);
            if (out.rfind(L"\\\\?\\", 0) == 0) return out.substr(4);
            return out;
        }
        out.assign(size_t(n) + 1, L'\0');
    }
    return {};
}

std::optional<uint64_t> freeBytes(HANDLE h) {
    const std::wstring p = pathOf(h);
    if (p.empty()) return std::nullopt;
    ULARGE_INTEGER avail{};
    if (!GetDiskFreeSpaceExW(longPath(p + L"\\").c_str(), &avail, nullptr, nullptr)) {
        noteWin32();
        return std::nullopt;
    }
    return uint64_t(avail.QuadPart);
}

int64_t unixTime(int64_t ft) {
    constexpr int64_t kEpoch = 116444736000000000LL;
    if (ft <= kEpoch) return 0;
    return (ft - kEpoch) / 10000000LL;
}

int64_t fileTime(int64_t unixSeconds) {
    if (unixSeconds <= 0 || unixSeconds > 253402300799LL) return 0;
    return unixSeconds * 10000000LL + 116444736000000000LL;
}

std::wstring widen(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), int(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), int(utf8.size()), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

}  // namespace jlh::fsw
