#include "host_files_win.hpp"

#include "../windows-client/file_path_safety.hpp"

#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <thread>

namespace jlh::fileswin {

namespace wire = jl::file;
using files::fmt;

// ------------------------------------------------------------ SHA-256

namespace {

BCRYPT_ALG_HANDLE shaAlgorithm() {
    static BCRYPT_ALG_HANDLE alg = [] {
        BCRYPT_ALG_HANDLE a = nullptr;
        if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return BCRYPT_ALG_HANDLE(nullptr);
        return a;
    }();
    return alg;
}

class Sha256 final : public files::Digest {
public:
    Sha256() {
        if (BCRYPT_ALG_HANDLE a = shaAlgorithm()) ok_ = BCryptCreateHash(a, &h_, nullptr, 0, nullptr, 0, 0) >= 0;
    }
    ~Sha256() override {
        if (h_) BCryptDestroyHash(h_);
    }
    void update(const uint8_t* p, size_t n) override {
        while (ok_ && n > 0) {
            const ULONG step = ULONG(std::min<size_t>(n, 1u << 30));
            ok_ = BCryptHashData(h_, const_cast<PUCHAR>(p), step, 0) >= 0;
            p += step;
            n -= step;
        }
    }
    std::vector<uint8_t> finish() override {
        std::vector<uint8_t> out(32);
        if (!ok_ || BCryptFinishHash(h_, out.data(), ULONG(out.size()), 0) < 0) out.clear();
        ok_ = false;
        return out;
    }

private:
    BCRYPT_HASH_HANDLE h_ = nullptr;
    bool ok_ = false;
};

}  // namespace

files::DigestFactory sha256() {
    return [] { return std::unique_ptr<files::Digest>(new Sha256()); };
}

// ------------------------------------------------------------ clipboard

namespace clip {

namespace {

constexpr UINT kRunOnOwner = WM_APP + 1;

LRESULT CALLBACK ownerProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == kRunOnOwner) {
        (*reinterpret_cast<const std::function<void()>*>(lp))();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// The clipboard owner: a message-only window on a thread of its own that
// pumps messages for the whole run. Windows sends the owner
// WM_DESTROYCLIPBOARD and, for delayed formats, WM_RENDERFORMAT; the host
// renders nothing late (every SetClipboardData has its data), so the
// default handling is right. Every clipboard call is sent to this thread.
class Owner {
public:
    static Owner& get() {
        static Owner* o = new Owner();   // never destroyed: the thread runs until the process ends
        return *o;
    }
    HWND hwnd() const { return hwnd_; }
    // Runs `f` on the owner thread (now, when called there). False when
    // there is no owner window.
    bool run(const std::function<void()>& f) {
        if (!hwnd_) return false;
        if (GetCurrentThreadId() == thread_) {
            f();
            return true;
        }
        SendMessageW(hwnd_, kRunOnOwner, 0, reinterpret_cast<LPARAM>(&f));
        return true;
    }

private:
    Owner() {
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ready) return;
        std::thread([this, ready] {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = ownerProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"JerisLinkHostClipboard";
            RegisterClassExW(&wc);
            HWND w = CreateWindowExW(0, wc.lpszClassName, L"JerisLink Host clipboard", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                     nullptr, wc.hInstance, nullptr);
            thread_ = GetCurrentThreadId();
            hwnd_ = w;
            SetEvent(ready);
            if (!w) return;
            MSG m;
            while (GetMessageW(&m, nullptr, 0, 0) > 0) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        }).detach();
        WaitForSingleObject(ready, INFINITE);
        CloseHandle(ready);
    }

    HWND hwnd_ = nullptr;
    DWORD thread_ = 0;
};

// Runs on the owner thread: the clipboard opened with the owner window.
bool openClipboard() {
    const HWND owner = Owner::get().hwnd();
    if (!owner) return false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(owner)) return true;
        Sleep(10);
    }
    return false;
}

template <typename T>
T onOwner(T fail, const std::function<T()>& f) {
    T out = fail;
    const std::function<void()> call = [&] { out = f(); };
    Owner::get().run(call);
    return out;
}

HGLOBAL globalCopy(const void* p, size_t n) {
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, n);
    if (!h) return nullptr;
    void* dst = GlobalLock(h);
    if (!dst) {
        GlobalFree(h);
        return nullptr;
    }
    std::memcpy(dst, p, n);
    GlobalUnlock(h);
    return h;
}

}  // namespace

HWND ownerWindow() { return Owner::get().hwnd(); }

std::optional<std::string> readText() {
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return std::nullopt;
    return onOwner<std::optional<std::string>>(std::nullopt, [] () -> std::optional<std::string> {
        if (!openClipboard()) return std::nullopt;
        std::wstring text;
        bool got = false;
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (const auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
                const SIZE_T cap = GlobalSize(h) / sizeof(wchar_t);
                size_t n = 0;
                while (n < cap && p[n]) ++n;
                text.assign(p, n);
                GlobalUnlock(h);
                got = true;
            }
        }
        CloseClipboard();
        if (!got) return std::nullopt;
        if (text.empty()) return std::string();
        std::string utf8 = fsw::narrow(text);
        if (utf8.empty()) return std::nullopt;   // unpaired surrogate
        return utf8;
    });
}

bool writeText(const std::string& utf8) {
    const std::wstring text = fsw::widen(utf8);
    if (text.empty() && !utf8.empty()) return false;
    return onOwner<bool>(false, [&] {
        if (!openClipboard()) return false;
        bool ok = false;
        if (EmptyClipboard()) {
            if (HGLOBAL h = globalCopy(text.c_str(), (text.size() + 1) * sizeof(wchar_t))) {
                ok = SetClipboardData(CF_UNICODETEXT, h) != nullptr;
                if (!ok) GlobalFree(h);
            }
        }
        CloseClipboard();
        return ok;
    });
}

DWORD sequence() { return GetClipboardSequenceNumber(); }

bool hasFiles() { return IsClipboardFormatAvailable(CF_HDROP) != 0; }

std::vector<std::wstring> readFiles() {
    if (!hasFiles()) return {};
    return onOwner<std::vector<std::wstring>>({}, [] {
        std::vector<std::wstring> out;
        if (!openClipboard()) return out;
        if (HANDLE h = GetClipboardData(CF_HDROP)) {
            if (auto drop = static_cast<HDROP>(GlobalLock(h))) {
                const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < n && i <= wire::kMaxEntries; ++i) {
                    const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                    if (len == 0) continue;
                    std::wstring p(size_t(len) + 1, L'\0');
                    if (DragQueryFileW(drop, i, p.data(), len + 1) == len) {
                        p.resize(len);
                        out.push_back(std::move(p));
                    }
                }
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
        return out;
    });
}

bool writeFiles(const std::vector<std::wstring>& paths) {
    if (paths.empty()) return false;
    size_t chars = 1;   // the closing NUL
    for (const auto& p : paths) chars += p.size() + 1;
    std::vector<uint8_t> buf(sizeof(DROPFILES) + chars * sizeof(wchar_t), 0);
    auto* df = reinterpret_cast<DROPFILES*>(buf.data());
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    auto* at = reinterpret_cast<wchar_t*>(buf.data() + sizeof(DROPFILES));
    for (const auto& p : paths) {
        std::memcpy(at, p.c_str(), p.size() * sizeof(wchar_t));
        at += p.size() + 1;
    }
    static const UINT effectFormat = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    const DWORD effect = DROPEFFECT_COPY;
    return onOwner<bool>(false, [&] {
        if (!openClipboard()) return false;
        bool ok = false;
        if (EmptyClipboard()) {
            if (HGLOBAL h = globalCopy(buf.data(), buf.size())) {
                ok = SetClipboardData(CF_HDROP, h) != nullptr;
                if (!ok) GlobalFree(h);
            }
            if (ok && effectFormat) {
                if (HGLOBAL e = globalCopy(&effect, sizeof(effect))) {
                    if (!SetClipboardData(effectFormat, e)) GlobalFree(e);
                }
            }
        }
        CloseClipboard();
        return ok;
    });
}

}  // namespace clip

// ------------------------------------------------------------ memory

void Memory::rememberSend(uint32_t transfer, const std::wstring& folder) {
    std::lock_guard<std::mutex> g(m_);
    if (!sends_.count(transfer)) order_.push_back(transfer);
    sends_[transfer] = folder;
    while (order_.size() > 32) {
        sends_.erase(order_.front());
        order_.erase(order_.begin());
    }
    last_ = folder;
}

std::optional<std::wstring> Memory::sendFolder(uint32_t transfer, bool& known) {
    std::lock_guard<std::mutex> g(m_);
    const auto it = sends_.find(transfer);
    known = it != sends_.end();
    if (known) return it->second;
    return last_;
}

fsw::Handle Memory::keepPaste(fsw::Handle top) {
    fsw::FileId id;
    if (top && !fsw::fileIdOf(top.get(), id)) id = fsw::FileId();
    std::lock_guard<std::mutex> g(m_);
    fsw::Handle before = std::move(kept_);
    kept_ = std::move(top);
    keptId_ = id;
    return before;
}

bool Memory::isKept(const fsw::FileId& id) {
    std::lock_guard<std::mutex> g(m_);
    return kept_ && fsw::sameId(keptId_, id.volume, id.id);
}

bool Memory::firstSweep(const char* key) {
    std::lock_guard<std::mutex> g(m_);
    if (std::find(swept_.begin(), swept_.end(), key) != swept_.end()) return false;
    swept_.push_back(key);
    return true;
}

// ------------------------------------------------------------ uploads

namespace {

constexpr ACCESS_MASK kAddChildren = FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY;
constexpr int64_t kStaleSeconds = 24 * 60 * 60;

std::vector<std::wstring> components(const std::string& path) {
    std::vector<std::wstring> out;
    size_t at = 0;
    for (;;) {
        const size_t cut = path.find('/', at);
        out.push_back(fsw::widen(path.substr(at, cut == std::string::npos ? std::string::npos : cut - at)));
        if (cut == std::string::npos) break;
        at = cut + 1;
    }
    return out;
}

// The folders of `parts` under `root`, made as needed, none a link.
fsw::Handle folders(HANDLE root, const std::vector<std::wstring>& parts, size_t count) {
    fsw::Handle cur = fsw::reopen(root, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY |
                                            FILE_READ_ATTRIBUTES);
    for (size_t i = 0; i < count && cur; ++i) cur = fsw::dir(cur.get(), parts[i], fsw::Make::OpenOrCreate);
    return cur;
}

void openInExplorer(const std::wstring& folder) {
    std::thread([folder] {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
}

// The staging ledger (.jlledger in the folder staging goes in): one line
// per staging folder this host made, "<name>\t<volume>\t<file id>\t<made>"
// (hex, hex, Unix seconds). It lives where the user's programs can write,
// so it is only a list of candidates: the sweep removes a listed name only
// when it is still the very folder recorded (same volume and file id,
// opened without following a link) and does it with the user's rights, so
// an edited ledger can at most make the host remove, as the user, a folder
// the user could remove anyway.
const wchar_t kLedgerName[] = L".jlledger";
constexpr size_t kMaxLedgerBytes = 4u << 20;
// While a staging folder is in use it is held open without
// FILE_SHARE_DELETE: nobody else can rename or delete it, so the handle the
// host removes it through is the folder it made, still at its name.
constexpr DWORD kHoldShare = FILE_SHARE_READ | FILE_SHARE_WRITE;
constexpr long kSharingViolation = long(0xC0000043);
constexpr long kNotADirectory = long(0xC0000103);

struct LedgerLine {
    std::wstring name;
    fsw::FileId id;
    int64_t made = 0;
};

std::string hexOf(const uint8_t* p, size_t n) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        s += digits[p[i] >> 4];
        s += digits[p[i] & 15];
    }
    return s;
}

bool fromHex(const std::string& s, uint8_t* out, size_t n) {
    if (s.size() != n * 2) return false;
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (size_t i = 0; i < n; ++i) {
        const int hi = nibble(s[2 * i]), lo = nibble(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = uint8_t(hi << 4 | lo);
    }
    return true;
}

std::string ledgerText(const LedgerLine& l) {
    uint8_t vol[8];
    for (int i = 0; i < 8; ++i) vol[i] = uint8_t(l.id.volume >> (56 - 8 * i));
    return fsw::narrow(l.name) + "\t" + hexOf(vol, 8) + "\t" + hexOf(l.id.id, 16) + "\t" + std::to_string(l.made) + "\n";
}

// Lines that do not parse (one cut short by a crash, an edit) are left out.
std::vector<LedgerLine> parseLedger(const std::string& text) {
    std::vector<LedgerLine> out;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        std::vector<std::string> f;
        for (size_t s = 0;;) {
            const size_t t = line.find('\t', s);
            f.push_back(line.substr(s, t == std::string::npos ? std::string::npos : t - s));
            if (t == std::string::npos) break;
            s = t + 1;
        }
        if (f.size() != 4 || f[3].empty() || f[3].size() > 18) continue;
        LedgerLine l;
        l.name = fsw::widen(f[0]);
        uint8_t vol[8];
        if (l.name.empty() || !fsw::validName(l.name) || !fromHex(f[1], vol, 8) || !fromHex(f[2], l.id.id, 16)) continue;
        bool digits = true;
        for (char c : f[3]) {
            if (c < '0' || c > '9') digits = false;
            else l.made = l.made * 10 + (c - '0');
        }
        if (!digits) continue;
        for (int i = 0; i < 8; ++i) l.id.volume = (l.id.volume << 8) | vol[i];
        out.push_back(std::move(l));
    }
    return out;
}

// The ledger in `base`, made when missing; a few tries while another
// transfer of this host has it open.
fsw::Handle openLedger(HANDLE base, ACCESS_MASK access) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        fsw::Handle h = fsw::openFile(base, kLedgerName, access, true);
        if (h || fsw::lastStatus() != kSharingViolation) return h;
        Sleep(10);
    }
    return {};
}

bool writeAll(HANDLE h, const std::string& s) {
    size_t at = 0;
    while (at < s.size()) {
        DWORD wrote = 0;
        const DWORD step = DWORD(std::min<size_t>(s.size() - at, 1u << 20));
        if (!WriteFile(h, s.data() + at, step, &wrote, nullptr) || wrote == 0) return false;
        at += wrote;
    }
    return true;
}

int64_t systemNow() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return fsw::unixTime((int64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
}

class WinStaging final : public files::Staging {
public:
    // `top` is the staging folder t<id>-<tick>, held (kHoldShare) with
    // DELETE until it is removed or kept; `parts` and `filesDir` are in it.
    WinStaging(Disk& disk, uint32_t transfer, fsw::Handle top, fsw::Handle send, fsw::Handle parts,
               fsw::Handle filesDir)
        : disk_(disk),
          transfer_(transfer),
          top_(std::move(top)),
          send_(std::move(send)),
          parts_(std::move(parts)),
          files_(std::move(filesDir)) {}
    ~WinStaging() override {
        if (!settled_) discard();
    }

    HANDLE filesHandle() const { return files_.get(); }
    bool ready() const { return top_ && parts_ && files_; }

    bool openPart(uint32_t index) override {
        bool ok = false;
        disk_.ctx().run([&] {
            part_ = fsw::newFile(parts_.get(), L"p" + std::to_wstring(index));
            ok = bool(part_);
        });
        return ok;
    }

    bool writePart(const uint8_t* p, size_t n) override {
        bool ok = true;
        disk_.ctx().run([&] {
            while (ok && n > 0) {
                const DWORD step = DWORD(std::min<size_t>(n, 1u << 20));
                DWORD wrote = 0;
                ok = part_ && WriteFile(part_.get(), p, step, &wrote, nullptr) && wrote == step;
                p += step;
                n -= step;
            }
        });
        return ok;
    }

    bool commitPart(const files::UploadEntry& e) override {
        bool ok = false;
        disk_.ctx().run([&] {
            if (!part_) return;
            const auto parts = components(e.path);
            fsw::Handle parent = folders(files_.get(), parts, parts.size() - 1);
            if (!parent) {
                disk_.log(fmt("file.stage=failed transfer=%u step=folder status=0x%08lx", transfer_,
                              (unsigned long)fsw::lastStatus()));
                return;
            }
            // The zone stream first: writing it moves the file's time.
            if (!fsw::markInternet(part_.get()) && !motwLogged_) {
                motwLogged_ = true;
                disk_.log(fmt("file.motw=failed transfer=%u status=0x%08lx", transfer_, (unsigned long)fsw::lastStatus()));
            }
            fsw::setMtime(part_.get(), e.mtime);
            if (!fsw::renameTo(part_.get(), parent.get(), parts.back())) {
                disk_.log(fmt("file.stage=failed transfer=%u step=rename status=0x%08lx", transfer_,
                              (unsigned long)fsw::lastStatus()));
                return;
            }
            part_.reset();
            ok = true;
        });
        return ok;
    }

    bool landPaste(const std::vector<std::string>& tops) override {
        std::wstring at;
        disk_.ctx().run([&] { at = fsw::pathOf(files_.get()); });
        if (at.empty()) return false;
        std::vector<std::wstring> paths;
        for (const std::string& t : tops) paths.push_back(at + L"\\" + fsw::widen(t));
        // The clipboard is the session's, written by the owner thread (clip).
        const auto& set = disk_.config().setClipboardFiles;
        const DWORD seq = set ? set(paths) : (clip::writeFiles(paths) ? clip::sequence() : 0);
        if (seq == 0) return false;
        disk_.memory().noteOwnWrite(seq);
        return true;
    }

    size_t landSend(const std::vector<std::string>& tops, size_t& renamed, const std::function<bool()>& live) override {
        size_t moved = 0;
        renamed = 0;
        disk_.ctx().run([&] {
            part_.reset();
            for (const std::string& top : tops) {
                if (live && !live()) break;
                fsw::Handle h = fsw::openName(files_.get(), fsw::widen(top), DELETE | FILE_READ_ATTRIBUTES);
                if (!h || fsw::isReparse(h.get())) break;
                bool done = false;
                for (int n = 1; n < 1000 && !done; ++n) {
                    const std::wstring name = fsw::widen(n == 1 ? top : jl::file::path::clashName(top, n));
                    if (fsw::renameTo(h.get(), send_.get(), name)) {
                        done = true;
                        if (n > 1) ++renamed;
                    } else if (fsw::lastStatus() != fsw::kNameCollision) {
                        break;
                    }
                }
                if (!done) {
                    disk_.log(fmt("file.send_move=failed transfer=%u status=0x%08lx", transfer_,
                                  (unsigned long)fsw::lastStatus()));
                    break;
                }
                ++moved;
            }
            if (moved > 0) {
                const std::wstring folder = fsw::pathOf(send_.get());
                if (!folder.empty()) {
                    disk_.memory().rememberSend(transfer_, folder);
                    if (!live || live()) {
                        const auto& open = disk_.config().openFolder;
                        open ? open(folder) : openInExplorer(folder);
                    }
                }
            }
        });
        return moved;
    }

    void keep() override {
        settled_ = true;
        const bool ran = disk_.ctx().run([&] {
            part_.reset();
            parts_.reset();
            files_.reset();
            // The paste before this one, through the handle it was made with.
            fsw::Handle before = disk_.memory().keepPaste(std::move(top_));
            if (before && !fsw::removeOpen(before.get()))
                disk_.log(fmt("file.stage=cleanup_failed transfer=%u step=previous status=0x%08lx", transfer_,
                              (unsigned long)fsw::lastStatus()));
        });
        if (!ran) disk_.log(fmt("file.stage=cleanup_failed transfer=%u step=user_context", transfer_));
    }

    void discard() override {
        settled_ = true;
        const bool ran = disk_.ctx().run([&] {
            part_.reset();
            parts_.reset();
            files_.reset();
            // Through the handle it was made with: never a name looked up again.
            if (!top_ || !fsw::removeOpen(top_.get()))
                disk_.log(fmt("file.stage=cleanup_failed transfer=%u status=0x%08lx", transfer_,
                              (unsigned long)fsw::lastStatus()));
            top_.reset();
        });
        if (!ran) disk_.log(fmt("file.stage=cleanup_failed transfer=%u step=user_context", transfer_));
    }

private:
    Disk& disk_;
    uint32_t transfer_;
    fsw::Handle top_, send_;
    fsw::Handle parts_, files_, part_;
    bool settled_ = false;
    bool motwLogged_ = false;
};

}  // namespace

Disk::Disk(UserContext& ctx, Memory& mem, DiskConfig cfg, std::function<bool()> live, files::LogFn log)
    : ctx_(ctx), mem_(mem), cfg_(std::move(cfg)), live_(std::move(live)), log_(std::move(log)) {}

std::optional<std::string> Disk::checkPath(const std::vector<uint8_t>& raw) {
    const auto v = jl::file::path::validate(raw, false);
    if (!v.ok()) return std::nullopt;
    return v.utf8;
}

std::string Disk::fold(const std::string& path) {
    const std::wstring w = fsw::widen(path);
    if (w.empty()) return path;
    const int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, w.c_str(), int(w.size()), nullptr, 0, nullptr,
                                nullptr, 0);
    if (n <= 0) return path;
    std::wstring up(size_t(n), L'\0');
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, w.c_str(), int(w.size()), up.data(), n, nullptr, nullptr, 0);
    const std::string out = fsw::narrow(up);
    return out.empty() ? path : out;
}

fsw::Handle Disk::base(uint8_t purpose, fsw::Handle* sendFolder) {
    const auto userRoot = [&](const std::wstring& path) -> fsw::Handle {
        fsw::Handle root = fsw::openRoot(path);
        if (!root) return {};
        // The user's own token must be allowed to add here: a folder setting
        // (HKCU) pointed at a place only administrators may write into is
        // refused, the host is elevated.
        if (!ctx_.may(root.get(), kAddChildren)) {
            log("file.stage=refused reason=user_may_not_write");
            return {};
        }
        return root;
    };
    if (purpose == wire::purpose::kSend) {
        fsw::Handle send;
        if (!cfg_.sendFolder.empty()) {
            send = userRoot(cfg_.sendFolder);
        } else {
            fsw::Handle dl = userRoot(ctx_.knownFolder(FOLDERID_Downloads));
            if (dl) send = fsw::dir(dl.get(), L"JerisLink", fsw::Make::OpenOrCreate);
        }
        if (!send) return {};
        fsw::Handle staging = fsw::dir(send.get(), L".jlstaging", fsw::Make::OpenOrCreate, true);
        if (!staging) return {};
        sweep(staging.get(), "send");
        if (sendFolder) *sendFolder = std::move(send);
        return staging;
    }
    fsw::Handle inc;
    if (!cfg_.incoming.empty()) {
        inc = userRoot(cfg_.incoming);
    } else {
        fsw::Handle la = userRoot(ctx_.knownFolder(FOLDERID_LocalAppData));
        fsw::Handle app = la ? fsw::dir(la.get(), L"JerisLinkHost", fsw::Make::OpenOrCreate) : fsw::Handle();
        if (app) inc = fsw::dir(app.get(), L"incoming", fsw::Make::OpenOrCreate);
    }
    if (inc) sweep(inc.get(), "incoming");
    return inc;
}

int64_t Disk::now() const { return cfg_.now ? cfg_.now() : systemNow(); }

bool Disk::record(HANDLE baseDir, const std::wstring& name, const fsw::FileId& id) {
    fsw::Handle ledger = openLedger(baseDir, FILE_APPEND_DATA);
    if (!ledger) return false;
    LedgerLine l;
    l.name = name;
    l.id = id;
    l.made = now();
    return writeAll(ledger.get(), ledgerText(l));
}

void Disk::sweep(HANDLE baseDir, const char* key) {
    if (!mem_.firstSweep(key)) return;
    fsw::Handle ledger = openLedger(baseDir, GENERIC_READ | GENERIC_WRITE);
    const auto size = ledger ? fsw::sizeOf(ledger.get()) : std::nullopt;
    if (!ledger || !size || *size > kMaxLedgerBytes) {
        log(fmt("file.ledger=unreadable where=%s status=0x%08lx", key, (unsigned long)fsw::lastStatus()));
        return;
    }
    std::string text(size_t(*size), '\0');
    DWORD got = 0;
    if (!text.empty() && (!ReadFile(ledger.get(), text.data(), DWORD(text.size()), &got, nullptr) || got != text.size())) {
        log(fmt("file.ledger=unreadable where=%s", key));
        return;
    }
    const int64_t t = now();
    std::string keepText;
    size_t removed = 0, dropped = 0, failed = 0;
    for (const LedgerLine& l : parseLedger(text)) {
        // The name as itself (a link there is refused), held so nobody can
        // swap it between the check and the removal.
        fsw::Handle h = fsw::dir(baseDir, l.name, fsw::Make::Open, false, DELETE, kHoldShare);
        fsw::FileId id;
        if (!h) {
            const long st = fsw::lastStatus();
            if (st == fsw::kNameNotFound || st == fsw::kRefusedLink || st == kNotADirectory) {
                ++dropped;   // gone, or not a folder of ours there now: left alone
            } else {
                keepText += ledgerText(l);   // in use or not openable now: next time
            }
            continue;
        }
        if (!fsw::fileIdOf(h.get(), id) || !fsw::sameId(id, l.id.volume, l.id.id)) {
            ++dropped;   // another folder under the name: not this host's, left alone
            continue;
        }
        if (t - l.made < kStaleSeconds || mem_.isKept(id)) {
            keepText += ledgerText(l);
            continue;
        }
        if (fsw::removeOpen(h.get())) {
            ++removed;
        } else {
            ++failed;
            keepText += ledgerText(l);
        }
    }
    if (keepText != text) {
        LARGE_INTEGER zero{};
        if (!SetFilePointerEx(ledger.get(), zero, nullptr, FILE_BEGIN) || !writeAll(ledger.get(), keepText) ||
            !SetEndOfFile(ledger.get()))
            log(fmt("file.ledger=write_failed where=%s", key));
    }
    if (removed || dropped || failed)
        log(fmt("file.stage=swept where=%s removed=%zu dropped=%zu failed=%zu", key, removed, dropped, failed));
}

std::optional<uint64_t> Disk::freeBytes(uint8_t purpose) {
    std::optional<uint64_t> out;
    ctx_.run([&] {
        fsw::Handle b = base(purpose, nullptr);
        if (b) out = fsw::freeBytes(b.get());
    });
    return out;
}

std::unique_ptr<files::Staging> Disk::begin(uint32_t transfer, uint8_t purpose,
                                            const std::vector<files::UploadEntry>& entries, uint8_t& status) {
    std::unique_ptr<files::Staging> out;
    status = wire::status::kFailed;
    const bool ran = ctx_.run([&] {
        fsw::Handle send;
        fsw::Handle b = base(purpose, purpose == wire::purpose::kSend ? &send : nullptr);
        if (!b) {
            status = wire::status::kDenied;
            return;
        }
        std::wstring name;
        fsw::Handle top;
        const ULONGLONG tick = GetTickCount64();
        for (int attempt = 0; attempt < 8 && !top; ++attempt) {
            name = L"t" + std::to_wstring(transfer) + L"-" + std::to_wstring(tick + ULONGLONG(attempt));
            top = fsw::dir(b.get(), name, fsw::Make::Create, false, DELETE, kHoldShare);
            if (!top && fsw::lastStatus() != fsw::kNameCollision) break;
        }
        if (!top) {
            log(fmt("file.stage=failed transfer=%u step=create status=0x%08lx", transfer, (unsigned long)fsw::lastStatus()));
            return;
        }
        // In the ledger before anything goes in, or not at all: what the
        // ledger does not list is never swept.
        fsw::FileId id;
        if (!fsw::fileIdOf(top.get(), id) || !record(b.get(), name, id)) {
            log(fmt("file.ledger=failed transfer=%u status=0x%08lx", transfer, (unsigned long)fsw::lastStatus()));
            fsw::removeOpen(top.get());
            return;
        }
        fsw::Handle parts = fsw::dir(top.get(), L"parts", fsw::Make::Create);
        fsw::Handle filesDir = parts ? fsw::dir(top.get(), L"files", fsw::Make::Create) : fsw::Handle();
        auto stg = std::make_unique<WinStaging>(*this, transfer, std::move(top), std::move(send), std::move(parts),
                                                std::move(filesDir));
        bool made = stg->ready();
        // Folder entries now (as the Mac), so empty folders arrive too.
        for (const files::UploadEntry& e : entries) {
            if (!made) break;
            if (e.kind != wire::kind::kDir) continue;
            const auto parts2 = components(e.path);
            made = bool(folders(stg->filesHandle(), parts2, parts2.size()));
        }
        if (!made) {
            log(fmt("file.stage=failed transfer=%u step=folders status=0x%08lx", transfer, (unsigned long)fsw::lastStatus()));
            stg->discard();
            return;
        }
        out = std::move(stg);
    });
    if (!ran) log(fmt("file.stage=failed transfer=%u step=user_context", transfer));
    return out;
}

void Disk::reveal(uint32_t transfer) {
    ctx_.run([&] {
        if (live_ && !live_()) {
            log(fmt("file.reveal=void transfer=%u", transfer));
            return;
        }
        bool known = false;
        std::optional<std::wstring> folder = mem_.sendFolder(transfer, known);
        if (!folder) {
            // Nothing sent yet this run: the send folder, if there is one.
            fsw::Handle send;
            fsw::Handle staging = base(wire::purpose::kSend, &send);
            if (send) {
                const std::wstring p = fsw::pathOf(send.get());
                if (!p.empty()) folder = p;
            }
        }
        if (!folder) {
            log(fmt("file.reveal=none transfer=%u", transfer));
            return;
        }
        log(fmt("file.reveal=%s transfer=%u", known ? "ok" : "unknown", transfer));
        cfg_.openFolder ? cfg_.openFolder(*folder) : openInExplorer(*folder);
    });
}


// ------------------------------------------------------------ Explorer copy

namespace {

constexpr ACCESS_MASK kLook = FILE_READ_ATTRIBUTES | READ_CONTROL;

std::wstring leafOf(const std::wstring& full) {
    size_t end = full.size();
    while (end > 0 && (full[end - 1] == L'\\' || full[end - 1] == L'/')) --end;
    const size_t cut = full.find_last_of(L"\\/", end == 0 ? 0 : end - 1);
    const size_t from = cut == std::wstring::npos ? 0 : cut + 1;
    if (from >= end) return {};
    std::wstring leaf = full.substr(from, end - from);
    if (leaf.find(L':') != std::wstring::npos) return {};   // "C:" (a drive root) or a stream
    return leaf;
}

const char* missingOr(const char* other) {
    const long st = fsw::lastStatus();
    const bool gone = st == fsw::kNameNotFound || st == long(0xC000003A) /* OBJECT_PATH_NOT_FOUND */ ||
                      st == long(0xC0070002) || st == long(0xC0070003);   // Win32 FILE/PATH_NOT_FOUND
    return gone ? "missing" : other;
}

class ManifestWalk {
public:
    explicit ManifestWalk(UserContext& ctx) : ctx_(ctx) {}

    // nullptr: go on; otherwise the refusal.
    const char* add(fsw::Handle h, const std::wstring& full, const std::string& rel) {
        if (!h) return missingOr("unreadable");
        if (fsw::isReparse(h.get())) {
            ++m.skipped;
            return nullptr;
        }
        const bool isDir = fsw::isDirectory(h.get());
        if (!ctx_.may(h.get(), isDir ? FILE_LIST_DIRECTORY | FILE_TRAVERSE : FILE_READ_DATA)) return "unreadable";
        const auto v = jl::file::path::validate(std::vector<uint8_t>(rel.begin(), rel.end()), false);
        if (!v.ok()) return "bad_path";
        if (m.items.size() >= wire::kMaxEntries) return "too_many";
        files::AnnounceItem it;
        it.kind = isDir ? wire::kind::kDir : wire::kind::kFile;
        const auto size = isDir ? std::optional<uint64_t>(0) : fsw::sizeOf(h.get());
        const auto mtime = fsw::mtimeOf(h.get());
        fsw::FileId id;
        if (!size || !mtime || !fsw::fileIdOf(h.get(), id)) return "unreadable";
        it.size = *size;
        it.mtime = *mtime;
        it.path.assign(v.utf8.begin(), v.utf8.end());
        it.full = full;
        it.volume = id.volume;
        std::memcpy(it.fileId, id.id, 16);
        m.total += it.size;
        if (m.total > wire::kMaxTotalBytes) return "too_big";
        m.items.push_back(std::move(it));
        if (!isDir) return nullptr;
        fsw::Handle d = fsw::reopen(h.get(), FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES);
        h.reset();
        std::vector<fsw::Child> kids;
        if (!d || !fsw::list(d.get(), kids)) return "unreadable";
        std::vector<std::pair<std::string, std::wstring>> named;
        for (fsw::Child& k : kids) {
            if (k.isReparse()) {
                ++m.skipped;
                continue;
            }
            const std::string n = fsw::narrow(k.name);
            if (n.empty() || !fsw::validName(k.name)) return "bad_path";
            named.emplace_back(n, std::move(k.name));
        }
        std::sort(named.begin(), named.end());
        for (const auto& [n, w] : named) {
            if (const char* stop = add(fsw::openName(d.get(), w, kLook), full + L"\\" + w, rel + "/" + n)) return stop;
        }
        return nullptr;
    }

    files::Manifest m;

private:
    UserContext& ctx_;
};

class HandleReader final : public files::Reader {
public:
    explicit HandleReader(fsw::Handle h) : h_(std::move(h)) {}
    int64_t read(uint8_t* p, size_t n) override {
        DWORD got = 0;
        if (!ReadFile(h_.get(), p, DWORD(std::min<size_t>(n, 1u << 30)), &got, nullptr)) return -1;
        return int64_t(got);
    }

private:
    fsw::Handle h_;
};

class HandlePositional final : public files::PositionalReader {
public:
    explicit HandlePositional(fsw::Handle h) : h_(std::move(h)) {}
    int64_t readAt(uint8_t* p, size_t n, uint64_t offset) override {
        OVERLAPPED ov{};
        ov.Offset = DWORD(offset & 0xFFFFFFFFu);
        ov.OffsetHigh = DWORD(offset >> 32);
        DWORD got = 0;
        if (!ReadFile(h_.get(), p, DWORD(std::min<size_t>(n, 1u << 30)), &got, &ov)) {
            return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
        }
        return int64_t(got);
    }

private:
    fsw::Handle h_;
};

constexpr DWORD kShareReaders = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

}  // namespace

files::Manifest buildManifest(UserContext& ctx, const std::vector<std::wstring>& paths) {
    files::Manifest out;
    const bool ran = ctx.run([&] {
        ManifestWalk walk(ctx);
        for (const std::wstring& full : paths) {
            const std::wstring leaf = leafOf(full);
            const std::string rel = fsw::narrow(leaf);
            if (leaf.empty() || rel.empty()) {
                out.refused = "bad_path";
                return;
            }
            if (const char* stop = walk.add(fsw::openPath(full, kLook), full, rel)) {
                out.refused = stop;
                return;
            }
        }
        out = std::move(walk.m);
        if (out.items.empty()) out.refused = out.skipped > 0 ? "only_links" : "empty";
    });
    if (!ran) out.refused = "unreadable";   // never read as the host itself
    if (out.refused) out.items.clear();
    return out;
}

files::Opener announceOpener(UserContext& ctx) {
    return [&ctx](const files::AnnounceItem& it) -> std::unique_ptr<files::Reader> {
        std::unique_ptr<files::Reader> out;
        ctx.run([&] {
            fsw::Handle h = fsw::openPath(it.full, GENERIC_READ, kShareReaders);
            if (!h || fsw::isReparse(h.get()) || fsw::isDirectory(h.get())) return;
            fsw::FileId id;
            if (!fsw::fileIdOf(h.get(), id) || !fsw::sameId(id, it.volume, it.fileId)) return;
            const auto size = fsw::sizeOf(h.get());
            if (!size || *size != it.size) return;
            if (!ctx.may(h.get(), FILE_READ_DATA)) return;
            out = std::make_unique<HandleReader>(std::move(h));
        });
        return out;
    };
}

// ------------------------------------------------------------ Send to

PushBuild buildPush(UserContext& ctx, const std::vector<std::wstring>& items) {
    PushBuild out;
    const auto checked = jl::sendto::checkItems(items);
    if (checked != jl::sendto::Reply::Started) {
        out.refused = checked;
        return out;
    }
    const bool ran = ctx.run([&] {
        for (const std::wstring& full : items) {
            fsw::Handle h = fsw::openPath(full, GENERIC_READ, kShareReaders);
            const std::wstring leaf = leafOf(full);
            const std::string utf8 = fsw::narrow(leaf);
            const auto v = jl::file::path::validate(std::vector<uint8_t>(utf8.begin(), utf8.end()), false);
            const auto size = h ? fsw::sizeOf(h.get()) : std::nullopt;
            const auto mtime = h ? fsw::mtimeOf(h.get()) : std::nullopt;
            if (!h || fsw::isReparse(h.get()) || fsw::isDirectory(h.get()) || !ctx.may(h.get(), FILE_READ_DATA) ||
                leaf.empty() || !v.ok() || !size || !mtime) {
                out.refused = jl::sendto::Reply::BadRequest;
                out.files.clear();
                return;
            }
            files::PushFile f;
            f.name.assign(v.utf8.begin(), v.utf8.end());
            f.size = *size;
            f.mtime = *mtime;
            f.file = std::make_unique<HandlePositional>(std::move(h));
            out.files.push_back(std::move(f));
        }
    });
    if (!ran) {   // never read as the host itself
        out.refused = jl::sendto::Reply::Failed;
        out.files.clear();
    }
    return out;
}

jl::sendto::Reply pipeReply(files::PushReply r) {
    using R = jl::sendto::Reply;
    switch (r) {
    case files::PushReply::Ok: return R::Started;
    case files::PushReply::NotConnected: return R::NotConnected;
    case files::PushReply::OldViewer: return R::HostOld;
    case files::PushReply::Busy: return R::Busy;
    case files::PushReply::BadName: return R::BadRequest;
    default: return R::Failed;
    }
}

namespace {

// TOKEN_USER of a token, as raw bytes ({} when it cannot be read).
std::vector<uint8_t> tokenUser(HANDLE token) {
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) return {};
    std::vector<uint8_t> buf(size);
    if (!GetTokenInformation(token, TokenUser, buf.data(), size, &size)) return {};
    return buf;
}

PSID userSid(std::vector<uint8_t>& user) {
    return user.empty() ? nullptr : reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
}

std::vector<uint8_t> processUser() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    fsw::Handle hold(token);
    return tokenUser(token);
}

std::wstring sessionSid() {
    auto user = processUser();
    const PSID sid = userSid(user);
    LPWSTR text = nullptr;
    if (!sid || !ConvertSidToStringSidW(sid, &text) || !text) return {};
    std::wstring s = text;
    LocalFree(text);
    return s;
}

std::wstring imagePath(HANDLE process) {
    std::wstring p(32768, L'\0');
    DWORD n = DWORD(p.size());
    if (!QueryFullProcessImageNameW(process, 0, p.data(), &n)) return {};
    p.resize(n);
    return p;
}

DWORD mySession() {
    DWORD s = DWORD(-1);
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &s)) return DWORD(-1);
    return s;
}

DWORD leftMs(ULONGLONG deadline) {
    const ULONGLONG now = GetTickCount64();
    return now >= deadline ? 0 : DWORD(std::min<ULONGLONG>(deadline - now, 60000));
}

bool waitIo(HANDLE h, OVERLAPPED& ov, BOOL issued, DWORD ms, DWORD& bytes) {
    bytes = 0;
    if (!issued && GetLastError() != ERROR_IO_PENDING) return false;
    if (WaitForSingleObject(ov.hEvent, ms) != WAIT_OBJECT_0) {
        CancelIoEx(h, &ov);
        GetOverlappedResult(h, &ov, &bytes, TRUE);
        bytes = 0;
        return false;
    }
    return GetOverlappedResult(h, &ov, &bytes, FALSE) != 0;
}

// Dialog text on this PC (send_to.hpp's is the viewer's).
const wchar_t* hostMessage(jl::sendto::Reply r) {
    using R = jl::sendto::Reply;
    switch (r) {
    case R::NotConnected:
        return L"JerisLink Host is not running, or no viewer is connected. Connect from the viewer, then try again.";
    case R::Busy: return L"A transfer is already running. Wait for it to finish, then try again.";
    case R::HostOld: return L"The connected viewer can't receive files from this PC. Update JerisLink on the viewer.";
    case R::Connecting: return L"JerisLink is still connecting. Try again in a moment.";
    case R::BadRequest:
        return L"JerisLink couldn't read the selected items. Send to takes files you can open (not folders or links).";
    case R::NothingSelected: return L"Select files first, then right-click › Send to › JerisLink.";
    case R::TooMany: return L"Too many items. Send at most 1,000 at a time.";
    case R::NotTrusted:
        return L"JerisLink couldn't reach JerisLink Host safely. Restart JerisLink Host, then try again.";
    default: return L"Sending to the viewer failed. Try again.";
    }
}


}  // namespace

bool clientIsUser(HANDLE pipe) {
    const DWORD session = mySession();
    ULONG clientSession = ULONG(-1);
    if (session == DWORD(-1) || !GetNamedPipeClientSessionId(pipe, &clientSession) || clientSession != session)
        return false;
    // The client's own token (identification level: it connects with
    // SECURITY_IDENTIFICATION; anonymous cannot be opened and is refused).
    if (!ImpersonateNamedPipeClient(pipe)) return false;
    HANDLE token = nullptr;
    const BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token);
    if (!RevertToSelf()) std::terminate();   // never go on as the client
    if (!opened) return false;
    fsw::Handle hold(token);
    DWORD tokenSession = DWORD(-1), got = 0;
    if (!GetTokenInformation(token, TokenSessionId, &tokenSession, sizeof(tokenSession), &got) || tokenSession != session)
        return false;
    auto theirs = tokenUser(token);
    auto mine = processUser();
    const PSID a = userSid(theirs), b = userSid(mine);
    return a && b && EqualSid(a, b);
}

bool serverIsHost(HANDLE pipe, std::string* why) {
    const auto no = [why](const char* step) {
        const DWORD e = GetLastError();
        if (why) *why = std::string(step) + " err=" + std::to_string(e);
        return false;
    };
    const DWORD session = mySession();
    ULONG serverSession = ULONG(-1);
    if (session == DWORD(-1) || !GetNamedPipeServerSessionId(pipe, &serverSession)) return no("session");
    if (serverSession != session) return no("other_session");
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD got = GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr,
                                      nullptr, &sd);
    if (got != ERROR_SUCCESS || !sd) {
        SetLastError(got);
        return no("owner");
    }
    const bool adminOwned =
        owner && (IsWellKnownSid(owner, WinBuiltinAdministratorsSid) || IsWellKnownSid(owner, WinLocalSystemSid));
    LocalFree(sd);
    if (!adminOwned) return no("not_admin_owned");
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid) || pid == 0) return no("server_pid");
    fsw::Handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) return no("open_server");
    const std::wstring a = imagePath(proc.get()), b = imagePath(GetCurrentProcess());
    if (a.empty() || b.empty()) return no("image_path");
    if (CompareStringOrdinal(a.c_str(), int(a.size()), b.c_str(), int(b.size()), TRUE) != CSTR_EQUAL)
        return no("other_exe");
    return true;
}

jl::sendto::Reply askHost(const std::wstring& name, const std::vector<std::wstring>& items, DWORD timeoutMs,
                          std::string* why) {
    using R = jl::sendto::Reply;
    const auto request = jl::sendto::encodeRequest(items);
    if (request.size() > jl::sendto::kMaxRequestBytes) return R::TooMany;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    fsw::Handle pipe;
    for (;;) {
        // Identification only: the host can see who we are, not act as us.
        HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            pipe = fsw::Handle(h);
            break;
        }
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return R::NotConnected;
        if (e == ERROR_ACCESS_DENIED) return R::NotTrusted;
        if (e != ERROR_PIPE_BUSY) return R::Failed;
        const DWORD left = leftMs(deadline);
        if (left == 0) return R::Failed;
        if (!WaitNamedPipeW(name.c_str(), std::min<DWORD>(left, 2000)) && GetLastError() == ERROR_FILE_NOT_FOUND)
            return R::NotConnected;
    }
    if (!serverIsHost(pipe.get(), why)) return R::NotTrusted;
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(pipe.get(), &mode, nullptr, nullptr)) return R::Failed;
    fsw::Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return R::Failed;
    OVERLAPPED ov{};
    ov.hEvent = event.get();
    DWORD bytes = 0;
    BOOL issued = WriteFile(pipe.get(), request.data(), DWORD(request.size()), nullptr, &ov);
    if (!waitIo(pipe.get(), ov, issued, leftMs(deadline), bytes) || bytes != request.size()) return R::Failed;
    uint8_t buf[16] = {};
    ResetEvent(ov.hEvent);
    issued = ReadFile(pipe.get(), buf, sizeof(buf), nullptr, &ov);
    if (!waitIo(pipe.get(), ov, issued, leftMs(deadline), bytes)) return R::Failed;
    R reply = R::Failed;
    if (!jl::sendto::decodeReply(buf, bytes, reply)) return R::Failed;
    return reply;
}

std::wstring hostPipeName() {
    const std::wstring sid = sessionSid();
    DWORD session = 0;
    if (sid.empty() || !ProcessIdToSessionId(GetCurrentProcessId(), &session)) return {};
    return L"\\\\.\\pipe\\JerisLinkHost.SendTo." + sid + L"." + std::to_wstring(session);
}

int runSendTo(const jl::sendto::Args& args) {
    using R = jl::sendto::Reply;
    R r = jl::sendto::checkArgs(args);
    if (r == R::Started) {
        const std::wstring name = hostPipeName();
        // The host waits up to 10 s for the viewer to take the push.
        r = name.empty() ? R::Failed : askHost(name, args.items, 15000);
    }
    wchar_t quiet[8] = {};
    const bool silent = GetEnvironmentVariableW(L"JERISLINK_SENDTO_QUIET", quiet, 8) == 1 && quiet[0] == L'1';
    if (r != R::Started && !silent) {
        const UINT icon = r == R::NotTrusted || r == R::Failed ? MB_ICONWARNING : MB_ICONINFORMATION;
        MessageBoxW(nullptr, hostMessage(r), L"JerisLink", MB_OK | icon | MB_SETFOREGROUND);
    }
    return jl::sendto::exitCode(r);
}

int installSendTo() {
    std::wstring exe(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size()));
    if (n == 0 || n >= exe.size()) return 1;
    exe.resize(n);
    SelfContext self;
    const std::wstring folder = self.knownFolder(FOLDERID_SendTo);
    if (folder.empty()) return 1;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    int rc = 1;
    IShellLinkW* link = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                   reinterpret_cast<void**>(&link)))) {
        link->SetPath(exe.c_str());
        link->SetArguments(jl::sendto::kFlag);
        link->SetDescription(L"Send to the connected JerisLink viewer");
        link->SetIconLocation(exe.c_str(), 0);
        IPersistFile* file = nullptr;
        if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file)))) {
            const std::wstring lnk = folder + L"\\JerisLink.lnk";
            if (SUCCEEDED(file->Save(lnk.c_str(), TRUE))) rc = 0;
            file->Release();
        }
        link->Release();
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return rc;
}

}  // namespace jlh::fileswin
