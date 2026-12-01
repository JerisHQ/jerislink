#include "host_files_win.hpp"

#include "../windows-client/file_path_safety.hpp"

#include <bcrypt.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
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

bool openClipboard() {
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(nullptr)) return true;
        Sleep(10);
    }
    return false;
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

std::optional<std::string> readText() {
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !openClipboard()) return std::nullopt;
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
}

bool writeText(const std::string& utf8) {
    const std::wstring text = fsw::widen(utf8);
    if (text.empty() && !utf8.empty()) return false;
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
}

DWORD sequence() { return GetClipboardSequenceNumber(); }

bool hasFiles() { return IsClipboardFormatAvailable(CF_HDROP) != 0; }

std::vector<std::wstring> readFiles() {
    std::vector<std::wstring> out;
    if (!hasFiles() || !openClipboard()) return out;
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

std::wstring Memory::keepPaste(const std::wstring& name) {
    std::lock_guard<std::mutex> g(m_);
    std::wstring before = kept_;
    kept_ = name;
    return before;
}

std::wstring Memory::keptPaste() {
    std::lock_guard<std::mutex> g(m_);
    return kept_;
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

class WinStaging final : public files::Staging {
public:
    WinStaging(Disk& disk, uint32_t transfer, fsw::Handle base, fsw::Handle send, std::wstring name,
               fsw::Handle parts, fsw::Handle filesDir)
        : disk_(disk),
          transfer_(transfer),
          base_(std::move(base)),
          send_(std::move(send)),
          name_(std::move(name)),
          parts_(std::move(parts)),
          files_(std::move(filesDir)) {}
    ~WinStaging() override {
        if (!settled_) discard();
    }

    HANDLE filesHandle() const { return files_.get(); }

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
        bool ok = false;
        disk_.ctx().run([&] {
            const std::wstring at = fsw::pathOf(files_.get());
            if (at.empty()) return;
            std::vector<std::wstring> paths;
            for (const std::string& t : tops) paths.push_back(at + L"\\" + fsw::widen(t));
            const auto& set = disk_.config().setClipboardFiles;
            const DWORD seq = set ? set(paths) : (clip::writeFiles(paths) ? clip::sequence() : 0);
            if (seq == 0) return;
            disk_.memory().noteOwnWrite(seq);
            ok = true;
        });
        return ok;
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
        disk_.ctx().run([&] {
            part_.reset();
            parts_.reset();
            files_.reset();
            const std::wstring before = disk_.memory().keepPaste(name_);
            if (!before.empty() && before != name_) fsw::removeTree(base_.get(), before);
        });
    }

    void discard() override {
        settled_ = true;
        disk_.ctx().run([&] {
            part_.reset();
            parts_.reset();
            files_.reset();
            if (!fsw::removeTree(base_.get(), name_))
                disk_.log(fmt("file.stage=cleanup_failed transfer=%u status=0x%08lx", transfer_,
                              (unsigned long)fsw::lastStatus()));
        });
    }

private:
    Disk& disk_;
    uint32_t transfer_;
    fsw::Handle base_, send_;
    std::wstring name_;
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

void Disk::sweep(HANDLE baseDir, const char* key) {
    if (!mem_.firstSweep(key)) return;
    std::vector<fsw::Child> kids;
    if (!fsw::list(baseDir, kids)) return;
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const int64_t now = fsw::unixTime((int64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
    const std::wstring kept = mem_.keptPaste();
    size_t removed = 0;
    for (const fsw::Child& c : kids) {
        // Only this host's staging names: t<id>-<tick>.
        if (c.name.size() < 3 || c.name[0] != L't' || c.name.find(L'-') == std::wstring::npos || c.name == kept) continue;
        if (now - c.created < kStaleSeconds) continue;
        if (fsw::removeTree(baseDir, c.name)) ++removed;
    }
    if (removed) log(fmt("file.stage=swept where=%s removed=%zu", key, removed));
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
    ctx_.run([&] {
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
            top = fsw::dir(b.get(), name, fsw::Make::Create);
            if (!top && fsw::lastStatus() != fsw::kNameCollision) break;
        }
        if (!top) {
            log(fmt("file.stage=failed transfer=%u step=create status=0x%08lx", transfer, (unsigned long)fsw::lastStatus()));
            return;
        }
        fsw::Handle parts = fsw::dir(top.get(), L"parts", fsw::Make::Create);
        fsw::Handle filesDir = fsw::dir(top.get(), L"files", fsw::Make::Create);
        top.reset();
        auto stg = std::make_unique<WinStaging>(*this, transfer, std::move(b), std::move(send), name,
                                                std::move(parts), std::move(filesDir));
        bool made = true;
        // Folder entries now (as the Mac), so empty folders arrive too.
        for (const files::UploadEntry& e : entries) {
            if (e.kind != wire::kind::kDir) continue;
            const auto parts2 = components(e.path);
            if (!folders(stg->filesHandle(), parts2, parts2.size())) {
                made = false;
                break;
            }
        }
        if (!made || !stg->filesHandle()) {
            log(fmt("file.stage=failed transfer=%u step=folders status=0x%08lx", transfer, (unsigned long)fsw::lastStatus()));
            stg->discard();
            return;
        }
        out = std::move(stg);
    });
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
    ctx.run([&] {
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
    ctx.run([&] {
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

std::wstring sessionSid() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    fsw::Handle hold(token);
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) return {};
    std::vector<uint8_t> buf(size);
    if (!GetTokenInformation(token, TokenUser, buf.data(), size, &size)) return {};
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &text) || !text) return {};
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

std::wstring tokenSid(HANDLE process) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return {};
    fsw::Handle hold(token);
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) return {};
    std::vector<uint8_t> buf(size);
    if (!GetTokenInformation(token, TokenUser, buf.data(), size, &size)) return {};
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &text) || !text) return {};
    std::wstring s = text;
    LocalFree(text);
    return s;
}

// The pipe's server is JerisLink Host for this user in this session: the
// same session, and its token user is ours, or (an elevated host's token
// cannot be read from an unelevated client) it runs our very exe.
bool hostIsTrusted(HANDLE pipe) {
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid) || pid == 0) return false;
    DWORD theirs = 0, mine = 0;
    if (!ProcessIdToSessionId(pid, &theirs) || !ProcessIdToSessionId(GetCurrentProcessId(), &mine) || theirs != mine)
        return false;
    fsw::Handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) return false;
    const std::wstring sid = tokenSid(proc.get());
    if (!sid.empty()) return sid == sessionSid();
    const std::wstring a = imagePath(proc.get()), b = imagePath(GetCurrentProcess());
    return !a.empty() && CompareStringOrdinal(a.c_str(), int(a.size()), b.c_str(), int(b.size()), TRUE) == CSTR_EQUAL;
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

jl::sendto::Reply askHost(const std::wstring& name, const std::vector<std::wstring>& items, DWORD timeoutMs) {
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
    if (!hostIsTrusted(pipe.get())) return R::NotTrusted;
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
