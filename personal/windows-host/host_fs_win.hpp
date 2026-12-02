#pragma once

// H5: file primitives for the Windows host that never follow a link.
//
// The host runs with admin rights in the user's session (until H7), and the
// folders it reads and writes (LocalAppData, Downloads, what the user copies
// or sends) are writable by every program the user runs. So every call here
// runs inside UserContext::run (host_user_context.hpp: the user's own
// unelevated rights), and below the user's own folder, which is opened by
// path (the user may have moved Downloads; that is their choice), every name
// is reached one component at a time through NtCreateFile relative to an
// open folder handle, with FILE_OPEN_REPARSE_POINT: a junction, symlink or
// mount point planted under a name is opened as itself and refused, never
// walked through, and nothing can be swapped in between a check and a use.
// A full path the user chose (an Explorer copy, a Send to item) is walked
// the same way from its drive or share root (openPath).
//
//   - Names are single components (validName): no '\\' or '/', no ':' (so
//     never an alternate data stream), no "." or "..", no control or
//     wildcard characters. Reserved device names (CON, NUL, COM1 ...) are
//     refused earlier by jl::file::path::validate, and a relative NT open
//     never reads them as devices anyway.
//   - Nothing is ever written over an existing name: files are created with
//     FILE_CREATE, renames never replace (ReplaceIfExists = FALSE).
//   - removeTree and removeOpen delete a reparse point as itself, never what
//     it points to.

#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace jlh::fsw {

class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE h) : h_(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    ~Handle() { reset(); }
    Handle(Handle&& o) noexcept : h_(o.h_) { o.h_ = nullptr; }
    Handle& operator=(Handle&& o) noexcept {
        if (this != &o) {
            reset();
            h_ = o.h_;
            o.h_ = nullptr;
        }
        return *this;
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    HANDLE get() const { return h_; }
    explicit operator bool() const { return h_ != nullptr; }
    void reset() {
        if (h_) CloseHandle(h_);
        h_ = nullptr;
    }

private:
    HANDLE h_ = nullptr;
};

// The NTSTATUS of this thread's last primitive call (0: success), for logs
// and tests.
long lastStatus();
constexpr long kNameCollision = long(0xC0000035);    // STATUS_OBJECT_NAME_COLLISION
constexpr long kNameNotFound = long(0xC0000034);     // STATUS_OBJECT_NAME_NOT_FOUND
constexpr long kRefusedLink = long(0xC000027B);      // ours: STATUS_STOPPED_ON_SYMLINK
constexpr long kBadName = long(0xC0000033);          // STATUS_OBJECT_NAME_INVALID

// One component the primitives accept.
bool validName(const std::wstring& name);

// The user's own folder, by path (a link in it is followed: the user put
// it there), with READ_CONTROL for UserContext::may. Fails on a missing
// folder.
Handle openRoot(const std::wstring& path);

enum class Make { Open, Create, OpenOrCreate };
// The folder `name` in `parent`. A reparse point under the name is refused
// (kRefusedLink), so is a file. Create fails on any existing name. `extra`
// is added to the folder's access (DELETE for a folder later deleted
// through its own handle, removeOpen). Without FILE_SHARE_DELETE in `share`
// nobody else can rename or delete the folder while the handle is open.
Handle dir(HANDLE parent, const std::wstring& name, Make how, bool hidden = false, ACCESS_MASK extra = 0,
           DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);

// A new file `name` in `parent` (FILE_CREATE: an existing name, a link
// included, fails with kNameCollision), open for writing and for its own
// rename, others may only read it.
Handle newFile(HANDLE parent, const std::wstring& name);

// The plain file `name` in `parent`, made when missing, with `access`;
// others may only read it while it is open. A reparse point under the name
// is refused (kRefusedLink), so is a folder.
Handle openFile(HANDLE parent, const std::wstring& name, ACCESS_MASK access, bool hidden = false);

// The name itself (file, folder or reparse point, never what a link points
// to), with `access`.
Handle openName(HANDLE parent, const std::wstring& name, ACCESS_MASK access,
                DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);

// The object `h` is open on, again, with `access` (a relative open with an
// empty name: the same file or folder, never a name looked up again).
Handle reopen(HANDLE h, ACCESS_MASK access,
              DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);

// A full path the user chose (an Explorer copy, a Send to item), walked from
// its drive or share root one name at a time, each opened relative to the
// folder before it with FILE_OPEN_REPARSE_POINT: a link, junction, mount
// point or any other reparse point on the way is refused (kRefusedLink),
// never followed. The last name is opened as itself with `access` (the
// caller decides about a reparse point there). Taken: "C:\a\b",
// "\\server\share\a" and both with "\\?\" ("\\?\C:\a" and
// "\\?\UNC\server\share\a"); refused (kBadName): device and volume paths,
// relative paths, ".", ".." and empty names.
Handle openPath(const std::wstring& path, ACCESS_MASK access,
                DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
// How openPath splits `path`: the root it opens by path ("\\?\C:\" or
// "\\?\UNC\server\share\") and the names below it (at least one). False
// when openPath refuses the path.
bool splitPath(const std::wstring& path, std::wstring& root, std::vector<std::wstring>& names);

// Renames the open `h` to `name` in the folder `newParent` (same volume),
// never over an existing name (kNameCollision).
bool renameTo(HANDLE h, HANDLE newParent, const std::wstring& name);

// Deletes `name` in `parent` and, for a real folder, everything in it. A
// reparse point is deleted as itself. True when the name is gone.
bool removeTree(HANDLE parent, const std::wstring& name);
// Deletes the object `h` is open on and, for a real folder, everything in
// it, each child opened relative to `h`: nothing above it is looked up by
// name again. `h` needs DELETE, FILE_LIST_DIRECTORY, FILE_TRAVERSE,
// FILE_READ_ATTRIBUTES and FILE_WRITE_ATTRIBUTES (dir(..., DELETE) has
// them). True when it is gone.
bool removeOpen(HANDLE h);

struct Child {
    std::wstring name;
    DWORD attrs = 0;
    uint64_t size = 0;
    int64_t mtime = 0;      // Unix seconds
    int64_t created = 0;    // Unix seconds
    bool isDir() const { return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0; }
    bool isReparse() const { return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0; }
};
// What the open folder `dir` holds ("." and ".." left out).
bool list(HANDLE dir, std::vector<Child>& out);

// FILE_ATTRIBUTE_TAG_INFO says reparse point (or cannot be read).
bool isReparse(HANDLE h);
bool isDirectory(HANDLE h);
// The open file's volume and id (the 128-bit id where the file system has
// one, else the 64-bit index in the first 8 bytes).
struct FileId {
    uint64_t volume = 0;
    uint8_t id[16] = {};
};
bool fileIdOf(HANDLE h, FileId& out);
bool sameId(const FileId& a, uint64_t volume, const uint8_t id[16]);
std::optional<uint64_t> sizeOf(HANDLE h);
std::optional<int64_t> mtimeOf(HANDLE h);

// Last write time (Unix seconds; out of range: left alone).
bool setMtime(HANDLE h, int64_t unixSeconds);
// Mark of the Web, ZoneId=3, on the open file `h`: its Zone.Identifier
// stream, opened relative to the handle.
bool markInternet(HANDLE h);
// Full DOS path of an open file ("\\?\" taken off), "" if unknown.
std::wstring pathOf(HANDLE h);
// Free bytes for the caller on the volume of the open folder `h`.
std::optional<uint64_t> freeBytes(HANDLE h);

int64_t unixTime(int64_t fileTime100ns);
int64_t fileTime(int64_t unixSeconds);  // 0 when out of range

std::wstring widen(const std::string& utf8);
std::string narrow(const std::wstring& w);  // "" when not valid UTF-16

}  // namespace jlh::fsw
