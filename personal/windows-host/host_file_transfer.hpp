// JerisLink Windows host (H5): file transfer engine (MRC1 0x50-0x5D).
//
// Implements the full host side of the JerisLink file-transfer protocol:
// - Upload receiver (FileUploadReceiver): viewer->host paste (purpose=paste,
//   staging + CF_HDROP) and viewer->host Send/drop (purpose=send, staging in
//   Downloads\JerisLink\.jlstaging -> atomic move to Downloads\JerisLink with
//   clashName renaming + Explorer reveal via REVEAL 0x5C).
// - File announcer (FileAnnouncer): host Explorer Ctrl+C (CF_HDROP) ->
//   OFFER(announce) + ENTRY manifest -> serves viewer REQUESTs sequentially
//   with FILE_ID_INFO + size + EOF verification and SHA-256 FILE_END.
// - Push broker & sender (PushBroker / PushSender): host right-click Send to
//   (purpose=push) -> routes to newest live push-capable file session and
//   serves pre-opened handles with SHA-256 FILE_END.
// - File session loop (runFileSession): authenticates via AuthConn (Channel::File),
//   advertises caps 0x0F (upload|push_service|reveal|announce), enforces 60 s
//   idle timeout, epoch (ConnLife::revoked) and policy/blacklist checks on
//   every poll tick, message, and send.
//
// Security invariants:
// - Every filesystem and clipboard action runs through UserContext::run().
// - Logs NEVER contain file names or paths (counts, transfer IDs, statuses only).
// - Session epoch (live()) is re-checked before every landing point (CF_HDROP
//   write, every rename/clash attempt into Downloads\JerisLink, Explorer open,
//   push accept/read/send/result).
#pragma once

#include "host_auth_conn.hpp"
#include "host_clipboard.hpp"
#include "host_file_storage.hpp"
#include "user_context.hpp"
#include "../windows-client/file_path_safety.hpp"
#include "../windows-client/file_proto.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace jlh::filexfer {

namespace proto = jl::file;
namespace fpath = jl::file::path;

inline constexpr uint16_t kHostFileCaps =
    proto::caps::kUpload | proto::caps::kPushService | proto::caps::kReveal | proto::caps::kAnnounce;
inline constexpr int64_t kIdleTimeoutMs = 60'000;
inline constexpr int64_t kFileFrameTimeoutMs = 15'000;
inline constexpr int kFilePollMs = 100;
inline constexpr uint64_t kProgressStepBytes = 1ull << 20;  // 1 MiB
inline constexpr uint32_t kMaxRequestBytes = 4u << 20;      // 4 MiB
inline constexpr size_t kMaxOpenReaders = 8;
inline constexpr int64_t kPushLiveWindowMs = 35'000;

struct HostFileStats {
    std::atomic<uint64_t> sessions{0};
    std::atomic<uint64_t> refused{0};
    std::atomic<uint64_t> uploads{0};
    std::atomic<uint64_t> uploadsFailed{0};
    std::atomic<uint64_t> uploadsCancelled{0};
    std::atomic<uint64_t> rxBytes{0};
    std::atomic<uint64_t> announces{0};
    std::atomic<uint64_t> announcesRefused{0};
    std::atomic<uint64_t> pulls{0};
    std::atomic<uint64_t> pushes{0};
    std::atomic<uint64_t> txBytes{0};
    std::atomic<uint64_t> zoneMarked{0};
    std::atomic<uint64_t> zoneFailed{0};
};

// -------------------------------------------------- REVEAL folder tracker

// Remembers which folder (and its verified NTFS FILE_ID_INFO) each completed
// purpose=send transfer landed in so REVEAL (0x5C) opens only a host-chosen
// destination folder (never a path from the viewer) and verifies session
// liveness + directory identity right before Explorer handoff.
class SendFolderTracker {
public:
    static constexpr size_t kMaxRemembered = 32;

#ifdef _WIN32
    static OpenFolderGuard makeOpenFolderGuard(const std::function<bool()>& live,
                                               std::optional<FILE_ID_INFO> expectedId) {
        OpenFolderGuard guard;
        guard.isLive = live;
        guard.verifyAndPinDir = [expectedId](const std::wstring& folder, std::wstring& resolvedPath) -> HANDLE {
            if (!UserContext::currentThreadInUserContext()) return INVALID_HANDLE_VALUE;
            HANDLE hDir = fileio::nt::openManagedRootDir(folder, /*create=*/false);
            if (hDir == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
            if (expectedId) {
                FILE_ID_INFO curId{};
                if (!fileio::nt::fileIdOf(hDir, curId) || !fileio::nt::sameFileId(curId, *expectedId)) {
                    CloseHandle(hDir);
                    SetLastError(ERROR_REPARSE_TAG_MISMATCH);
                    return INVALID_HANDLE_VALUE;
                }
            }
            if (!fileio::nt::finalPathFromHandle(hDir, resolvedPath)) {
                CloseHandle(hDir);
                return INVALID_HANDLE_VALUE;
            }
            return hDir;
        };
        return guard;
    }

    void record(uint32_t transfer, const std::wstring& folder, std::optional<FILE_ID_INFO> fileId = std::nullopt) {
        std::lock_guard<std::mutex> lock(mu_);
        Remembered rec;
        rec.folder = folder;
        if (fileId) {
            rec.fileId = *fileId;
            rec.hasFileId = true;
        }
        if (byTransfer_.find(transfer) == byTransfer_.end()) order_.push_back(transfer);
        byTransfer_[transfer] = rec;
        while (order_.size() > kMaxRemembered) {
            byTransfer_.erase(order_.front());
            order_.pop_front();
        }
        last_ = std::move(rec);
    }
#else
    void record(uint32_t transfer, const std::wstring& folder) {
        std::lock_guard<std::mutex> lock(mu_);
        Remembered rec;
        rec.folder = folder;
        if (byTransfer_.find(transfer) == byTransfer_.end()) order_.push_back(transfer);
        byTransfer_[transfer] = rec;
        while (order_.size() > kMaxRemembered) {
            byTransfer_.erase(order_.front());
            order_.pop_front();
        }
        last_ = std::move(rec);
    }
#endif

    bool reveal(uint32_t transfer, UserContext& ctx, const std::function<bool()>& live,
                const std::wstring& fallbackFolder = {}, CommitGate* commitGate = nullptr) {
        (void)commitGate;
        Remembered target;
        {
            std::lock_guard<std::mutex> lock(mu_);
            const auto it = byTransfer_.find(transfer);
            if (it != byTransfer_.end()) target = it->second;
            else if (!last_.folder.empty()) target = last_;
            else target.folder = fallbackFolder;
        }
        if (target.folder.empty()) return false;
        if (live && !live()) return false;
#ifdef _WIN32
        std::optional<FILE_ID_INFO> expectedId;
        if (target.hasFileId) expectedId = target.fileId;
        const OpenFolderGuard guard = makeOpenFolderGuard(live, expectedId);
        return ctx.openFolderGuarded(target.folder, guard) == UserContextStatus::Ok;
#else
        OpenFolderGuard guard;
        guard.isLive = live;
        return ctx.openFolderGuarded(target.folder, guard) == UserContextStatus::Ok;
#endif
    }

private:
    struct Remembered {
        std::wstring folder;
#ifdef _WIN32
        FILE_ID_INFO fileId{};
        bool hasFileId = false;
#endif
    };

    std::mutex mu_;
    std::map<uint32_t, Remembered> byTransfer_;
    std::deque<uint32_t> order_;
    Remembered last_;
};

#ifdef _WIN32

// Exclusive per-user host instance lock guarding startup `.jlstaging` orphan
// sweeps so a second host instance that fails to bind ports can never sweep or
// interfere with the running host's active staging directories.
class HostStagingOwnership {
public:
    HostStagingOwnership() = default;
    ~HostStagingOwnership() { release(); }
    HostStagingOwnership(const HostStagingOwnership&) = delete;
    HostStagingOwnership& operator=(const HostStagingOwnership&) = delete;

    static std::wstring mutexNameFor(const std::wstring& userSid, const std::wstring& tag = {}) {
        std::wstring name = L"Local\\JerisLinkHost.Staging." + userSid;
        if (!tag.empty()) name += L"." + tag;
        return name;
    }

    // Attempts to acquire exclusive ownership for `userSid`. Returns true ONLY
    // if this instance created a fresh mutex (not already held by another live
    // host instance).
    bool tryAcquire(const std::wstring& userSid, const std::wstring& tag = {}) {
        release();
        if (userSid.empty()) return false;
        const std::wstring name = mutexNameFor(userSid, tag);
        HANDLE h = CreateMutexW(nullptr, FALSE, name.c_str());
        if (!h) return false;
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(h);
            return false;
        }
        handle_ = h;
        return true;
    }

    void release() {
        if (handle_) {
            CloseHandle(handle_);
            handle_ = nullptr;
        }
    }

    bool owned() const { return handle_ != nullptr; }

private:
    HANDLE handle_ = nullptr;
};

// -------------------------------------------------- FileUploadReceiver

// Receives viewer->host uploads (purpose=paste and purpose=send).
// All disk and clipboard actions go through UserContext.
class FileUploadReceiver {
public:
    struct Config {
        // Optional overrides for tests (empty => resolved via UserContext::resolvePaths).
        std::wstring pasteStagingRootOverride;
        std::wstring sendDownloadsDirOverride;
        // Require ZoneId=3 (Mark of the Web) on every received file (fail-closed).
        bool requireZoneMark = true;
        // Shared commit fence synchronizing revocation with final clipboard /
        // Downloads commits.
        CommitGate* commitGate = nullptr;
        // Optional free-space override for tests.
        std::function<std::optional<uint64_t>(const std::wstring&)> freeSpaceOverride;
        // Optional hooks for takeover / partial-move rollback tests.
        std::function<void(const char*)> beforeLandForTest;
        std::function<void(size_t, const std::string&)> beforeSendItemMoveForTest;
        std::function<bool(size_t, const std::string&)> failSendItemForTest;
    };

    struct Step {
        std::vector<proto::Message> send;
        std::string closeReason;  // non-empty => close file session
    };

    FileUploadReceiver(UserContext& ctx, HostClipboardBackend& clipboard, SendFolderTracker& tracker,
                       std::function<bool()> live, std::function<void(const std::string&)> log,
                       HostFileStats* stats = nullptr, Config cfg = {})
        : ctx_(ctx),
          clipboard_(clipboard),
          tracker_(tracker),
          live_(std::move(live)),
          log_(std::move(log)),
          stats_(stats),
          cfg_(std::move(cfg)) {
        sweepPasteStagingOnce();
        sweepSendStagingOnce();
    }

    // Sweeps orphaned UUID directories left in <sendDest>\.jlstaging after a
    // crash or restart, walking strictly from the volume root via verified handles.
    static void sweepSendStaging(UserContext& ctx, const std::wstring& sendDest) {
        if (sendDest.empty()) return;
        ctx.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            HANDLE hDest = fileio::nt::openManagedRootDir(sendDest, /*create=*/false);
            if (hDest == INVALID_HANDLE_VALUE) return;
            HANDLE hStaging = fileio::nt::openSubdirAt(hDest, L".jlstaging", /*create=*/false);
            CloseHandle(hDest);
            if (hStaging == INVALID_HANDLE_VALUE) return;
            fileio::nt::sweepOpenStagingDir(hStaging, /*maxAgeSeconds=*/0);
            CloseHandle(hStaging);
        });
    }

    ~FileUploadReceiver() { abort("session_end"); }

    FileUploadReceiver(const FileUploadReceiver&) = delete;
    FileUploadReceiver& operator=(const FileUploadReceiver&) = delete;

    bool isActive() const { return state_ != State::Idle; }

    Step handle(const proto::Message& msg) {
        if (ended_) {
            const uint32_t t = transferOf(msg);
            if (t == *ended_ &&
                (std::holds_alternative<proto::Entry>(msg) || std::holds_alternative<proto::Data>(msg) ||
                 std::holds_alternative<proto::FileEnd>(msg))) {
                return {};
            }
        }
        if (const auto* o = std::get_if<proto::Offer>(&msg)) return onOffer(*o);
        if (const auto* e = std::get_if<proto::Entry>(&msg)) return onEntry(*e);
        if (const auto* d = std::get_if<proto::Data>(&msg)) return onData(*d);
        if (const auto* f = std::get_if<proto::FileEnd>(&msg)) return onFileEnd(*f);
        if (const auto* c = std::get_if<proto::Cancel>(&msg)) return onCancel(*c);
        return {};
    }

    void abort(const std::string& reason) {
        if (state_ == State::Idle) return;
        if (state_ == State::Collecting) {
            collecting_ = Collecting{};
            state_ = State::Idle;
            return;
        }
        if (tr_) {
            if (stats_) ++stats_->uploadsFailed;
            logLine("file.upload=failed transfer=" + std::to_string(tr_->id) + " reason=" + reason +
                    " files_ok=" + std::to_string(tr_->filesOk));
            discardTransfer(*tr_);
            tr_.reset();
        }
        state_ = State::Idle;
    }

    bool reveal(uint32_t transfer) {
        std::wstring fallback = cfg_.sendDownloadsDirOverride;
        if (fallback.empty()) {
            UserPaths paths;
            if (ctx_.resolvePaths(paths) == UserContextStatus::Ok) fallback = paths.downloadsJerisLink;
        }
        return tracker_.reveal(transfer, ctx_, live_, fallback, cfg_.commitGate);
    }

    // Exposed for tests to inspect/reset the kept paste directory cleanly.
    static std::wstring lastKeptPasteDir() {
        std::lock_guard<std::mutex> lock(keptMu());
        return keptDir();
    }
    static void clearKeptPasteDirForTest(UserContext& ctx) {
        std::wstring old;
        {
            std::lock_guard<std::mutex> lock(keptMu());
            old = keptDir();
            keptDir().clear();
        }
        if (!old.empty()) {
            ctx.run([&] { fileio::nt::removeTreeNoFollow(old); });
        }
    }

private:
    struct ValidEntry {
        uint8_t kind = 0;
        uint64_t size = 0;
        int64_t mtime = 0;
        std::string path;  // NFC, '/'-separated
    };

    enum class State { Idle, Collecting, Receiving };

    struct Collecting {
        uint32_t id = 0;
        uint8_t purpose = 0;
        uint32_t expectedEntries = 0;
        uint64_t total = 0;
        std::vector<ValidEntry> list;
        std::set<std::string> keys;
        std::map<std::string, uint8_t> kindByKey;
    };

    struct Transfer {
        uint32_t id = 0;
        uint8_t purpose = 0;
        std::vector<ValidEntry> entries;
        uint64_t total = 0;
        std::wstring dirPath;   // full path of staging/<uuid>
        std::wstring dirLeaf;   // <uuid> leaf under stagingParentH
        std::wstring destPath;  // Downloads\JerisLink (send only)
        HANDLE stagingParentH = INVALID_HANDLE_VALUE;
        HANDLE dirH = INVALID_HANDLE_VALUE;
        HANDLE lockH = INVALID_HANDLE_VALUE;
        HANDLE partsH = INVALID_HANDLE_VALUE;
        HANDLE filesH = INVALID_HANDLE_VALUE;
        HANDLE destH = INVALID_HANDLE_VALUE;
        HANDLE fileH = INVALID_HANDLE_VALUE;
        size_t cursor = 0;
        uint64_t received = 0;
        fileio::Sha256 hasher;
        uint64_t committed = 0;
        uint64_t lastProgress = 0;
        uint32_t filesOk = 0;
    };

    static std::mutex& keptMu() {
        static std::mutex m;
        return m;
    }
    static std::wstring& keptDir() {
        static std::wstring s;
        return s;
    }
    static std::set<std::wstring>& sweptRoots() {
        static std::set<std::wstring> s;
        return s;
    }
    static std::set<std::wstring>& sweptSendRoots() {
        static std::set<std::wstring> s;
        return s;
    }

    CommitGate& gate() { return cfg_.commitGate ? *cfg_.commitGate : localGate_; }

    static uint32_t transferOf(const proto::Message& m) {
        if (const auto* e = std::get_if<proto::Entry>(&m)) return e->transfer;
        if (const auto* d = std::get_if<proto::Data>(&m)) return d->transfer;
        if (const auto* f = std::get_if<proto::FileEnd>(&m)) return f->transfer;
        return 0;
    }

    void logLine(const std::string& s) {
        if (log_) log_(s);
    }

    bool isLive() const { return !live_ || live_(); }

    void sweepPasteStagingOnce() {
        std::wstring root = cfg_.pasteStagingRootOverride;
        if (root.empty()) {
            UserPaths paths;
            if (ctx_.resolvePaths(paths) != UserContextStatus::Ok) return;
            root = paths.stagingRoot;
        }
        if (root.empty()) return;
        {
            std::lock_guard<std::mutex> lock(keptMu());
            if (!sweptRoots().insert(fileio::foldCaseWide(root)).second) return;
        }
        ctx_.run([&] { fileio::nt::sweepOldStagingDirs(root, fileio::kSweepAgeSeconds); });
    }

    void sweepSendStagingOnce() {
        std::wstring sendDest = cfg_.sendDownloadsDirOverride;
        if (sendDest.empty()) {
            UserPaths paths;
            if (ctx_.resolvePaths(paths) != UserContextStatus::Ok) return;
            sendDest = paths.downloadsJerisLink;
        }
        if (sendDest.empty()) return;
        {
            std::lock_guard<std::mutex> lock(keptMu());
            if (!sweptSendRoots().insert(fileio::foldCaseWide(sendDest)).second) return;
        }
        sweepSendStaging(ctx_, sendDest);
    }

    void closeHandles(Transfer& tr, bool keepStagingParent = false) {
        auto closeOne = [](HANDLE& h) {
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
                h = INVALID_HANDLE_VALUE;
            }
        };
        closeOne(tr.fileH);
        closeOne(tr.lockH);
        closeOne(tr.partsH);
        closeOne(tr.filesH);
        closeOne(tr.dirH);
        closeOne(tr.destH);
        if (!keepStagingParent) closeOne(tr.stagingParentH);
    }

    void discardTransfer(Transfer& tr) {
        closeHandles(tr, /*keepStagingParent=*/true);
        if (tr.stagingParentH != INVALID_HANDLE_VALUE && !tr.dirLeaf.empty()) {
            HANDLE parentH = tr.stagingParentH;
            tr.stagingParentH = INVALID_HANDLE_VALUE;
            const std::wstring leaf = tr.dirLeaf;
            tr.dirLeaf.clear();
            tr.dirPath.clear();
            ctx_.run([&] { fileio::nt::removeTreeAt(parentH, leaf); });
            CloseHandle(parentH);
            return;
        }
        if (tr.stagingParentH != INVALID_HANDLE_VALUE) {
            CloseHandle(tr.stagingParentH);
            tr.stagingParentH = INVALID_HANDLE_VALUE;
        }
        if (!tr.dirPath.empty()) {
            const std::wstring dir = tr.dirPath;
            ctx_.run([&] { fileio::nt::removeTreeNoFollow(dir); });
            tr.dirPath.clear();
        }
        tr.dirLeaf.clear();
    }

    Step onOffer(const proto::Offer& o) {
        auto reject = [&](uint8_t st) { return Step{{proto::Reply{o.transfer, st}}, {}}; };
        if (state_ != State::Idle) return reject(proto::status::kBusy);
        if (o.purpose != proto::purpose::kPaste && o.purpose != proto::purpose::kSend)
            return reject(proto::status::kDenied);
        if (o.entries < 1 || o.entries > proto::kMaxEntries || o.total > proto::kMaxTotalBytes)
            return reject(proto::status::kTooBig);
        ended_.reset();
        collecting_ = Collecting{};
        collecting_.id = o.transfer;
        collecting_.purpose = o.purpose;
        collecting_.expectedEntries = o.entries;
        collecting_.total = o.total;
        collecting_.list.reserve(std::min<uint32_t>(o.entries, 1024));
        state_ = State::Collecting;
        return {};
    }

    Step onEntry(const proto::Entry& e) {
        if (state_ != State::Collecting || e.transfer != collecting_.id) return {{}, "unexpected_entry"};
        auto reject = [&](uint8_t st) {
            const uint32_t tid = collecting_.id;
            collecting_ = Collecting{};
            state_ = State::Idle;
            ended_ = tid;
            logLine("file.upload=rejected transfer=" + std::to_string(tid) + " status=" + std::to_string(st));
            return Step{{proto::Reply{tid, st}}, {}};
        };
        if (e.index != uint32_t(collecting_.list.size())) {
            collecting_ = Collecting{};
            state_ = State::Idle;
            return {{}, "entry_order"};
        }
        const fpath::Verdict v = fpath::validate(e.path, /*mapWindowsNames=*/false);
        if (!v.ok()) return reject(proto::status::kBadPath);
        if (e.kind == proto::kind::kDir && e.size != 0) return reject(proto::status::kBadPath);
        if (e.kind != proto::kind::kFile && e.kind != proto::kind::kDir) return reject(proto::status::kBadPath);

        const std::string key = fileio::foldCaseKey(v.utf8);
        if (!collecting_.keys.insert(key).second) return reject(proto::status::kBadPath);
        // Check all parent prefixes: a file cannot also be a directory for a child entry.
        size_t pos = key.find('/');
        while (pos != std::string::npos) {
            const std::string parentKey = key.substr(0, pos);
            const auto it = collecting_.kindByKey.find(parentKey);
            if (it != collecting_.kindByKey.end() && it->second != proto::kind::kDir)
                return reject(proto::status::kBadPath);
            pos = key.find('/', pos + 1);
        }
        // Also check if this entry is a file whose key is already a parent prefix of an earlier entry.
        if (e.kind == proto::kind::kFile) {
            const std::string prefix = key + "/";
            for (const auto& existing : collecting_.keys) {
                if (existing.size() > prefix.size() && existing.compare(0, prefix.size(), prefix) == 0)
                    return reject(proto::status::kBadPath);
            }
        }
        collecting_.kindByKey[key] = e.kind;
        collecting_.list.push_back({e.kind, e.size, e.mtime, v.utf8});

        if (uint32_t(collecting_.list.size()) < collecting_.expectedEntries) return {};

        // Final entry received: validate total size without overflow.
        uint64_t sum = 0;
        for (const auto& item : collecting_.list) {
            if (item.size > proto::kMaxTotalBytes || item.size > proto::kMaxTotalBytes - sum)
                return reject(proto::status::kTooBig);
            sum += item.size;
        }
        if (sum != collecting_.total) return reject(proto::status::kBadPath);

        // Resolve user paths through UserContext (refuses if running as SYSTEM!).
        UserPaths userPaths;
        std::wstring pasteRoot = cfg_.pasteStagingRootOverride;
        std::wstring sendDest = cfg_.sendDownloadsDirOverride;
        if ((collecting_.purpose == proto::purpose::kPaste && pasteRoot.empty()) ||
            (collecting_.purpose == proto::purpose::kSend && sendDest.empty())) {
            const UserContextStatus ps = ctx_.resolvePaths(userPaths);
            if (ps != UserContextStatus::Ok) {
                logLine(std::string("file.upload=user_context_refused reason=") + userContextStatusName(ps));
                return reject(proto::status::kDenied);
            }
            if (pasteRoot.empty()) pasteRoot = userPaths.stagingRoot;
            if (sendDest.empty()) sendDest = userPaths.downloadsJerisLink;
        }

        const std::wstring volumeDir =
            collecting_.purpose == proto::purpose::kSend ? sendDest : pasteRoot;
        // Overflow-safe free-space check (total + 1 GiB margin).
        std::optional<uint64_t> freeBytes;
        if (cfg_.freeSpaceOverride) {
            freeBytes = cfg_.freeSpaceOverride(volumeDir);
        } else {
            const UserContextStatus fs = ctx_.run([&] { freeBytes = fileio::nt::availableDiskBytes(volumeDir); });
            if (fs != UserContextStatus::Ok) return reject(proto::status::kDenied);
        }
        if (freeBytes) {
            if (collecting_.total > UINT64_MAX - fileio::kFreeSpaceMarginBytes ||
                *freeBytes < collecting_.total + fileio::kFreeSpaceMarginBytes) {
                return reject(proto::status::kNoSpace);
            }
        }

        auto tr = createTransfer(collecting_, pasteRoot, sendDest);
        if (!tr) return reject(proto::status::kFailed);

        const uint32_t tid = tr->id;
        const uint8_t purpose = tr->purpose;
        const size_t entryCount = tr->entries.size();
        const uint64_t total = tr->total;
        collecting_ = Collecting{};
        tr_ = std::move(tr);
        state_ = State::Receiving;
        logLine("file.upload=accepted transfer=" + std::to_string(tid) + " purpose=" + std::to_string(purpose) +
                " entries=" + std::to_string(entryCount) + " bytes=" + std::to_string(total));
        Step step;
        step.send.push_back(proto::Reply{tid, proto::status::kOk});
        auto more = advance(*tr_);
        step.send.insert(step.send.end(), more.begin(), more.end());
        return step;
    }

    std::unique_ptr<Transfer> createTransfer(const Collecting& col, const std::wstring& pasteRoot,
                                             const std::wstring& sendDest) {
        auto tr = std::make_unique<Transfer>();
        tr->id = col.id;
        tr->purpose = col.purpose;
        tr->entries = col.list;
        tr->total = col.total;

        bool ok = false;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            HANDLE stagingParent = INVALID_HANDLE_VALUE;
            std::wstring stagingBasePath;
            if (tr->purpose == proto::purpose::kSend) {
                tr->destH = fileio::nt::openManagedRootDir(sendDest, /*create=*/true);
                if (tr->destH == INVALID_HANDLE_VALUE) return;
                tr->destPath = sendDest;
                stagingParent = fileio::nt::openSubdirAt(tr->destH, L".jlstaging", /*create=*/true, /*hidden=*/true);
                if (stagingParent == INVALID_HANDLE_VALUE) return;
                stagingBasePath = sendDest + L"\\.jlstaging";
            } else {
                stagingParent = fileio::nt::openManagedRootDir(pasteRoot, /*create=*/true);
                if (stagingParent == INVALID_HANDLE_VALUE) return;
                stagingBasePath = pasteRoot;
            }
            tr->stagingParentH = stagingParent;

            const std::wstring uuid = fileio::nt::randomTransferFolderName();
            tr->dirH = fileio::nt::openSubdirAt(stagingParent, uuid, /*create=*/true);
            if (tr->dirH == INVALID_HANDLE_VALUE) return;
            tr->dirLeaf = uuid;
            tr->dirPath = stagingBasePath + L"\\" + uuid;

            // Exclusive `.jltransfer.lock` identifies this directory as a
            // JerisLink staging dir and prevents any sweeper from touching it
            // while active.
            tr->lockH = fileio::nt::createTransferLockAt(tr->dirH);
            if (tr->lockH == INVALID_HANDLE_VALUE) return;

            tr->partsH = fileio::nt::openSubdirAt(tr->dirH, L"parts", /*create=*/true);
            tr->filesH = fileio::nt::openSubdirAt(tr->dirH, L"files", /*create=*/true);
            if (tr->partsH == INVALID_HANDLE_VALUE || tr->filesH == INVALID_HANDLE_VALUE) return;

            // Create all directory entries upfront so empty folders survive.
            for (const auto& e : tr->entries) {
                if (e.kind != proto::kind::kDir) continue;
                HANDLE dh = fileio::nt::openDirPathAt(tr->filesH, fileio::splitSlashComponents(e.path), /*create=*/true);
                if (dh == INVALID_HANDLE_VALUE) return;
                CloseHandle(dh);
            }
            ok = true;
        });
        if (st != UserContextStatus::Ok || !ok) {
            discardTransfer(*tr);
            return nullptr;
        }
        return tr;
    }

    bool openPart(Transfer& tr) {
        bool ok = false;
        const std::wstring partName = std::to_wstring(tr.cursor) + L".jlpart";
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            tr.fileH = fileio::nt::createExclusiveFileAt(tr.partsH, partName);
            ok = (tr.fileH != INVALID_HANDLE_VALUE);
        });
        return st == UserContextStatus::Ok && ok;
    }

    Step onData(const proto::Data& d) {
        if (state_ != State::Receiving || !tr_ || tr_->id != d.transfer) return {{}, "unexpected_data"};
        Transfer& tr = *tr_;
        if (size_t(d.index) != tr.cursor || tr.cursor >= tr.entries.size()) return {{}, "data_order"};
        const ValidEntry& e = tr.entries[tr.cursor];
        if (e.kind != proto::kind::kFile || d.offset != tr.received || d.bytes.size() > e.size - tr.received)
            return {{}, "data_range"};
        if (tr.fileH == INVALID_HANDLE_VALUE && !openPart(tr)) return fail(tr, "open");
        bool wroteOk = false;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            size_t off = 0;
            while (off < d.bytes.size()) {
                DWORD wrote = 0;
                const DWORD want = DWORD(d.bytes.size() - off);
                if (!WriteFile(tr.fileH, d.bytes.data() + off, want, &wrote, nullptr) || wrote == 0) return;
                off += wrote;
            }
            wroteOk = true;
        });
        if (st != UserContextStatus::Ok || !wroteOk) return fail(tr, "write");
        tr.hasher.update(d.bytes.data(), d.bytes.size());
        tr.received += d.bytes.size();
        tr.committed += d.bytes.size();
        if (stats_) stats_->rxBytes += d.bytes.size();
        Step step;
        if (tr.committed - tr.lastProgress >= kProgressStepBytes) {
            tr.lastProgress = tr.committed;
            step.send.push_back(proto::Progress{tr.id, tr.committed});
        }
        return step;
    }

    Step onFileEnd(const proto::FileEnd& f) {
        if (state_ != State::Receiving || !tr_ || tr_->id != f.transfer) return {{}, "unexpected_end"};
        Transfer& tr = *tr_;
        if (size_t(f.index) != tr.cursor || tr.cursor >= tr.entries.size() ||
            tr.entries[tr.cursor].kind != proto::kind::kFile) {
            return {{}, "end_order"};
        }
        const ValidEntry& e = tr.entries[tr.cursor];
        if (tr.received != e.size) return fail(tr, "short");
        if (tr.fileH == INVALID_HANDLE_VALUE && !openPart(tr)) return fail(tr, "open");
        const std::vector<uint8_t> digest = tr.hasher.finish();
        if (digest.size() != 32 || digest != f.sha256) return fail(tr, "hash");
        if (!commitPart(tr, e)) return fail(tr, "commit");
        ++tr.filesOk;
        ++tr.cursor;
        tr.received = 0;
        tr.hasher.reset();
        tr.lastProgress = tr.committed;
        Step step;
        step.send.push_back(proto::Progress{tr.id, tr.committed});
        auto more = advance(tr);
        step.send.insert(step.send.end(), more.begin(), more.end());
        return step;
    }

    bool commitPart(Transfer& tr, const ValidEntry& e) {
        HANDLE h = tr.fileH;
        tr.fileH = INVALID_HANDLE_VALUE;
        bool ok = false;
        const char* failStep = nullptr;
        DWORD failErr = 0;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) {
                failStep = "ctx";
                return;
            }
            struct Closer {
                HANDLE h;
                ~Closer() {
                    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                }
            } cl{h};
            if (!FlushFileBuffers(h)) {
                failStep = "flush";
                failErr = GetLastError();
                return;
            }
            const bool zoned = fileio::nt::stampInternetZoneOn(h);
            if (zoned) {
                if (stats_) ++stats_->zoneMarked;
            } else {
                if (stats_) ++stats_->zoneFailed;
                if (cfg_.requireZoneMark) {
                    failStep = "zone";
                    failErr = GetLastError();
                    return;
                }
            }
            fileio::nt::setFileMtime(h, e.mtime);
            auto parts = fileio::splitSlashComponents(e.path);
            const std::wstring leaf = fileio::utf8ToWide(parts.back());
            parts.pop_back();
            HANDLE parentH = fileio::nt::openDirPathAt(tr.filesH, parts, /*create=*/true);
            if (parentH == INVALID_HANDLE_VALUE) {
                failStep = "parent";
                failErr = GetLastError();
                return;
            }
            ok = fileio::nt::renameIntoDirNoReplace(h, parentH, leaf, &failErr);
            if (!ok) failStep = "rename";
            CloseHandle(parentH);
        });
        if (st != UserContextStatus::Ok || !ok) {
            logLine(std::string("file.commit=failed transfer=") + std::to_string(tr.id) + " step=" +
                    (failStep ? failStep : userContextStatusName(st)) + " err=" + std::to_string(failErr));
            return false;
        }
        return true;
    }

    Step onCancel(const proto::Cancel& c) {
        if (state_ == State::Collecting && collecting_.id == c.transfer) {
            collecting_ = Collecting{};
            state_ = State::Idle;
        } else if (state_ == State::Receiving && tr_ && tr_->id == c.transfer) {
            discardTransfer(*tr_);
            tr_.reset();
            state_ = State::Idle;
        } else {
            return {};
        }
        if (stats_) ++stats_->uploadsCancelled;
        ended_ = c.transfer;
        logLine("file.upload=cancelled transfer=" + std::to_string(c.transfer));
        return Step{{proto::Result{c.transfer, proto::status::kCancelled, 0}}, {}};
    }

    std::vector<proto::Message> advance(Transfer& tr) {
        while (tr.cursor < tr.entries.size() && tr.entries[tr.cursor].kind == proto::kind::kDir) ++tr.cursor;
        if (tr.cursor < tr.entries.size()) return {};

        // Collect unique top-level names in manifest order.
        std::vector<std::string> tops;
        std::set<std::string> seenTops;
        for (const auto& e : tr.entries) {
            const std::string top = fileio::topComponent(e.path);
            if (seenTops.insert(fileio::foldCaseKey(top)).second) tops.push_back(top);
        }

        if (tr.purpose == proto::purpose::kSend) return finishSend(tr, tops);

        // purpose=paste: write CF_HDROP pointing to staged files\<top> AND
        // update keptDir() atomically under the same CommitGate so concurrent
        // paste completions can never delete a newer transfer's staging dir.
        if (cfg_.beforeLandForTest) cfg_.beforeLandForTest("paste");
        std::vector<std::wstring> dropPaths;
        dropPaths.reserve(tops.size());
        for (const auto& t : tops) {
            dropPaths.push_back(tr.dirPath + L"\\files\\" + fileio::utf8ToWide(t));
        }
        std::optional<uint32_t> seq;
        std::wstring supersededDir;
        const auto liveFn = [&] { return isLive(); };
        const bool committed = gate().commitIfLive(liveFn, [&] {
            seq = clipboard_.writeFileDropPathsIfLive(dropPaths, liveFn);
            if (seq) {
                std::lock_guard<std::mutex> lock(keptMu());
                supersededDir = keptDir();
                keptDir() = tr.dirPath;
            }
        });
        if (!committed) return voided(tr);
        if (!seq) {
            if (!isLive()) return voided(tr);
            return {failMessage(tr, "clipboard", 0)};
        }
        const uint32_t tid = tr.id;
        const uint32_t okFiles = tr.filesOk;
        const uint64_t bytes = tr.committed;
        const std::wstring dir = tr.dirPath;
        closeHandles(tr);
        tr.dirPath.clear();
        tr.dirLeaf.clear();
        tr_.reset();
        state_ = State::Idle;
        if (!supersededDir.empty() && supersededDir != dir) {
            ctx_.run([&] { fileio::nt::removeTreeNoFollow(supersededDir); });
        }
        if (stats_) ++stats_->uploads;
        logLine("file.upload=done transfer=" + std::to_string(tid) + " purpose=paste files=" +
                std::to_string(okFiles) + " bytes=" + std::to_string(bytes));
        return {proto::Result{tid, proto::status::kOk, okFiles}};
    }

    std::vector<proto::Message> finishSend(Transfer& tr, const std::vector<std::string>& tops) {
        if (tr.destH == INVALID_HANDLE_VALUE || tr.destPath.empty()) return {failMessage(tr, "dest", 0)};
        if (cfg_.beforeLandForTest) cfg_.beforeLandForTest("send");
        if (!isLive()) return voided(tr);

        std::optional<FILE_ID_INFO> destId;
        {
            FILE_ID_INFO id{};
            if (fileio::nt::fileIdOf(tr.destH, id)) destId = id;
        }

        std::map<std::string, uint32_t> filesPerTop;
        for (const auto& e : tr.entries) {
            if (e.kind == proto::kind::kFile) {
                ++filesPerTop[fileio::foldCaseKey(fileio::topComponent(e.path))];
            }
        }

        struct MovedItem {
            std::wstring srcLeaf;
            std::wstring dstLeaf;
            uint32_t fileCount = 0;
            FILE_ID_INFO origId{};
            bool hasOrigId = false;
        };
        std::vector<MovedItem> landed;
        landed.reserve(tops.size());
        size_t renamed = 0;
        size_t rolledBack = 0;
        uint32_t remainingFiles = 0;
        bool abortedVoid = false;
        DWORD lastErr = 0;
        UserContextStatus st = UserContextStatus::Ok;

        // Per-item commit gating (never holding CommitGate across test hooks,
        // whole-batch loops, or rollback, and never blocking SessionBroker).
        for (size_t idx = 0; idx < tops.size(); ++idx) {
            if (cfg_.beforeSendItemMoveForTest) cfg_.beforeSendItemMoveForTest(idx, tops[idx]);
            if (!isLive()) {
                abortedVoid = true;
                break;
            }
            if (cfg_.failSendItemForTest && cfg_.failSendItemForTest(idx, tops[idx])) {
                lastErr = ERROR_GEN_FAILURE;
                break;
            }
            const std::string& topUtf8 = tops[idx];
            const std::wstring srcLeaf = fileio::utf8ToWide(topUtf8);
            const uint32_t itemFiles = filesPerTop[fileio::foldCaseKey(topUtf8)];
            bool placed = false;
            st = ctx_.run([&] {
                if (!UserContext::currentThreadInUserContext()) return;
                HANDLE hItem = fileio::nt::openForRenameAt(tr.filesH, srcLeaf);
                if (hItem == INVALID_HANDLE_VALUE) {
                    lastErr = GetLastError();
                    return;
                }
                struct Closer {
                    HANDLE h;
                    ~Closer() { CloseHandle(h); }
                } cl{hItem};
                FILE_ID_INFO origId{};
                const bool hasOrigId = fileio::nt::fileIdOf(hItem, origId);
                for (int n = 1; n <= fileio::kMaxClashAttempts; ++n) {
                    const std::wstring dstLeaf =
                        (n == 1) ? srcLeaf : fileio::utf8ToWide(fpath::clashName(topUtf8, n));
                    DWORD err = 0;
                    bool renamedNow = false;
                    const bool entered = gate().commitIfLive([&] { return isLive(); }, [&] {
                        renamedNow = fileio::nt::renameIntoDirNoReplace(hItem, tr.destH, dstLeaf, &err);
                    });
                    if (!entered) {
                        abortedVoid = true;
                        return;
                    }
                    if (renamedNow) {
                        placed = true;
                        landed.push_back({srcLeaf, dstLeaf, itemFiles, origId, hasOrigId});
                        if (n > 1) ++renamed;
                        break;
                    }
                    lastErr = err;
                    if (err != ERROR_ALREADY_EXISTS && err != ERROR_FILE_EXISTS) return;
                }
            });
            if (st != UserContextStatus::Ok || abortedVoid || !placed) break;
        }

        if (st != UserContextStatus::Ok || abortedVoid || landed.size() != tops.size()) {
            // Roll back already-landed items ONLY when the entry currently at
            // `dstLeaf` still has the exact NTFS FILE_ID_INFO we moved, so a
            // newly created unrelated file with the same name is never moved
            // or deleted.
            if (!landed.empty() && tr.destH != INVALID_HANDLE_VALUE && tr.filesH != INVALID_HANDLE_VALUE) {
                ctx_.run([&] {
                    if (!UserContext::currentThreadInUserContext()) return;
                    for (auto it = landed.rbegin(); it != landed.rend(); ++it) {
                        HANDLE hBack = fileio::nt::openForRenameAt(tr.destH, it->dstLeaf);
                        bool okBack = false;
                        if (hBack != INVALID_HANDLE_VALUE) {
                            FILE_ID_INFO curId{};
                            if (it->hasOrigId && fileio::nt::fileIdOf(hBack, curId) &&
                                fileio::nt::sameFileId(curId, it->origId)) {
                                okBack = fileio::nt::renameIntoDirNoReplace(hBack, tr.filesH, it->srcLeaf);
                            }
                            CloseHandle(hBack);
                        }
                        if (okBack) ++rolledBack;
                        else remainingFiles += it->fileCount;
                    }
                });
            } else {
                for (const auto& item : landed) remainingFiles += item.fileCount;
            }
            logLine("file.send_move=failed transfer=" + std::to_string(tr.id) + " moved=" +
                    std::to_string(landed.size()) + " of=" + std::to_string(tops.size()) +
                    " rolled_back=" + std::to_string(rolledBack) + " remaining_files=" +
                    std::to_string(remainingFiles) + " err=" + std::to_string(lastErr));
            if (remainingFiles > 0 && isLive()) tracker_.record(tr.id, tr.destPath, destId);
            if (abortedVoid) return voided(tr);
            return {failMessage(tr, "move", remainingFiles)};
        }

        const uint32_t tid = tr.id;
        const uint32_t okFiles = tr.filesOk;
        const uint64_t bytes = tr.committed;
        const std::wstring destPath = tr.destPath;
        discardTransfer(tr);
        tr_.reset();
        state_ = State::Idle;
        if (stats_) ++stats_->uploads;
        logLine("file.upload=done transfer=" + std::to_string(tid) + " purpose=send files=" + std::to_string(okFiles) +
                " bytes=" + std::to_string(bytes) + " items=" + std::to_string(landed.size()) +
                " renamed=" + std::to_string(renamed));
        tracker_.record(tid, destPath, destId);
        const auto liveFn = [&] { return isLive(); };
        ctx_.openFolderGuarded(destPath, SendFolderTracker::makeOpenFolderGuard(liveFn, destId));
        return {proto::Result{tid, proto::status::kOk, okFiles}};
    }

    std::vector<proto::Message> voided(Transfer& tr) {
        const uint32_t tid = tr.id;
        const uint32_t okFiles = tr.filesOk;
        if (stats_) ++stats_->uploadsFailed;
        logLine("file.upload=failed transfer=" + std::to_string(tid) + " reason=replaced files_ok=" +
                std::to_string(okFiles));
        discardTransfer(tr);
        tr_.reset();
        state_ = State::Idle;
        ended_ = tid;
        return {};
    }

    Step fail(Transfer& tr, const char* why) { return Step{{failMessage(tr, why, 0)}, {}}; }

    proto::Message failMessage(Transfer& tr, const char* why, uint32_t landedFilesOk) {
        const uint32_t tid = tr.id;
        if (stats_) ++stats_->uploadsFailed;
        logLine("file.upload=failed transfer=" + std::to_string(tid) + " reason=" + why +
                " files_ok=" + std::to_string(landedFilesOk));
        discardTransfer(tr);
        tr_.reset();
        state_ = State::Idle;
        ended_ = tid;
        return proto::Result{tid, proto::status::kFailed, landedFilesOk};
    }

    UserContext& ctx_;
    HostClipboardBackend& clipboard_;
    SendFolderTracker& tracker_;
    std::function<bool()> live_;
    std::function<void(const std::string&)> log_;
    HostFileStats* stats_ = nullptr;
    Config cfg_;
    CommitGate localGate_;

    State state_ = State::Idle;
    Collecting collecting_;
    std::unique_ptr<Transfer> tr_;
    std::optional<uint32_t> ended_;
};

// ------------------------------------------------------------ FileAnnouncer

// Announces Explorer CF_HDROP copies to the viewer and serves sequential
// REQUEST pulls. Every directory walk and file open runs inside UserContext,
// refuses reparse points, and verifies FILE_ID_INFO + size + exact EOF.
class FileAnnouncer {
public:
    struct Item {
        uint8_t kind = 0;
        uint64_t size = 0;
        int64_t mtime = 0;
        std::vector<uint8_t> path;  // validated NFC UTF-8 relative path
        std::wstring fullPath;
        FILE_ID_INFO fileId{};
        bool hasFileId = false;
    };

    struct Built {
        bool ok = false;
        std::vector<Item> items;
        uint64_t total = 0;
        size_t skipped = 0;
        std::string reason;
    };

    FileAnnouncer(UserContext& ctx, std::function<bool()> live, std::function<void(const std::string&)> log,
                  HostFileStats* stats = nullptr, uint32_t firstId = 0)
        : ctx_(ctx), live_(std::move(live)), log_(std::move(log)), stats_(stats) {
        if (firstId != 0) {
            nextId_ = firstId & 0x3FFFFFFFu;
        } else {
            uint32_t r = 1;
            BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&r), sizeof(r), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            nextId_ = (r & 0x3FFFFFFFu);
            if (nextId_ == 0) nextId_ = 1;
        }
    }

    ~FileAnnouncer() { closeAll(); }

    FileAnnouncer(const FileAnnouncer&) = delete;
    FileAnnouncer& operator=(const FileAnnouncer&) = delete;

    std::optional<uint32_t> current() const { return current_; }

    // Builds manifest from CF_HDROP paths inside UserContext, walking strictly
    // from volume/share root via handle-relative NtCreateFile + FILE_OPEN_REPARSE_POINT
    // so neither ancestor nor descendant reparse points can be traversed.
    static Built buildManifest(UserContext& ctx, const std::vector<std::wstring>& roots) {
        Built res;
        if (roots.empty()) {
            res.reason = "empty";
            return res;
        }
        const UserContextStatus st = ctx.run([&] {
            if (!UserContext::currentThreadInUserContext()) {
                res.reason = "user_context";
                return;
            }
            std::set<std::string> seenKeys;
            const ULONG share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

            std::function<bool(HANDLE, const std::wstring&, const std::string&)> walkHandle =
                [&](HANDLE hObj, const std::wstring& full, const std::string& relUtf8) -> bool {
                FILE_BASIC_INFO bi{};
                if (!GetFileInformationByHandleEx(hObj, FileBasicInfo, &bi, sizeof(bi))) {
                    res.reason = "unreadable";
                    return false;
                }
                if ((bi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                    ++res.skipped;
                    return true;
                }
                const bool isDir = (bi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const std::vector<uint8_t> raw(relUtf8.begin(), relUtf8.end());
                const fpath::Verdict v = fpath::validate(raw, /*mapWindowsNames=*/false);
                if (!v.ok()) {
                    res.reason = "bad_path";
                    return false;
                }
                if (!seenKeys.insert(fileio::foldCaseKey(v.utf8)).second) {
                    res.reason = "duplicate";
                    return false;
                }
                if (res.items.size() >= proto::kMaxEntries) {
                    res.reason = "too_many";
                    return false;
                }

                Item it;
                it.kind = isDir ? proto::kind::kDir : proto::kind::kFile;
                it.path.assign(v.utf8.begin(), v.utf8.end());
                it.fullPath = full;
                if (bi.LastWriteTime.QuadPart > fileio::nt::kFileTimeUnixEpochTicks) {
                    it.mtime = (bi.LastWriteTime.QuadPart - fileio::nt::kFileTimeUnixEpochTicks) / 10000000LL;
                }

                if (!isDir) {
                    FILE_STANDARD_INFO si{};
                    if (!GetFileInformationByHandleEx(hObj, FileStandardInfo, &si, sizeof(si)) ||
                        !fileio::nt::fileIdOf(hObj, it.fileId)) {
                        res.reason = "unreadable";
                        return false;
                    }
                    if (si.Directory) {
                        res.reason = "changed";
                        return false;
                    }
                    it.hasFileId = true;
                    it.size = uint64_t(si.EndOfFile.QuadPart);
                    if (it.size > proto::kMaxTotalBytes || it.size > proto::kMaxTotalBytes - res.total) {
                        res.reason = "too_big";
                        return false;
                    }
                    res.total += it.size;
                    res.items.push_back(std::move(it));
                    return true;
                }

                res.items.push_back(std::move(it));
                std::vector<std::wstring> names;
                if (!fileio::nt::enumDirNames(hObj, names)) {
                    res.reason = "unreadable";
                    return false;
                }
                std::sort(names.begin(), names.end());
                for (const auto& name : names) {
                    const std::string nameUtf8 = fileio::wideToUtf8(name);
                    if (nameUtf8.empty()) {
                        res.reason = "bad_path";
                        return false;
                    }
                    HANDLE hChild = fileio::nt::openEntryAt(
                        hObj, name, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, share);
                    if (hChild == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
                        hChild = fileio::nt::openEntryAt(hObj, name, FILE_READ_ATTRIBUTES | SYNCHRONIZE, share);
                    }
                    if (hChild == INVALID_HANDLE_VALUE) {
                        const DWORD err = GetLastError();
                        res.reason = (err == ERROR_ACCESS_DENIED) ? "unreadable" : "missing";
                        return false;
                    }
                    const bool okChild = walkHandle(hChild, full + L"\\" + name, relUtf8 + "/" + nameUtf8);
                    CloseHandle(hChild);
                    if (!okChild) return false;
                }
                return true;
            };

            for (const auto& rawRoot : roots) {
                std::wstring full = rawRoot;
                while (full.size() > 3 && (full.back() == L'\\' || full.back() == L'/')) full.pop_back();
                const size_t sep = full.find_last_of(L"\\/");
                const std::wstring leaf = (sep == std::wstring::npos) ? full : full.substr(sep + 1);
                if (leaf.empty()) {
                    res.reason = "bad_path";
                    return;
                }
                const std::string leafUtf8 = fileio::wideToUtf8(leaf);
                if (leafUtf8.empty()) {
                    res.reason = "bad_path";
                    return;
                }
                bool ancestorReparse = false;
                HANDLE hRoot = fileio::nt::openPathNoReparse(full, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                                             share, 0, /*allowUnc=*/true, &ancestorReparse);
                if (hRoot == INVALID_HANDLE_VALUE && !ancestorReparse && GetLastError() == ERROR_ACCESS_DENIED) {
                    hRoot = fileio::nt::openPathNoReparse(full, FILE_READ_ATTRIBUTES | SYNCHRONIZE, share, 0,
                                                          /*allowUnc=*/true, &ancestorReparse);
                }
                if (hRoot == INVALID_HANDLE_VALUE) {
                    if (ancestorReparse) {
                        res.reason = "reparse_ancestor";
                    } else {
                        const DWORD err = GetLastError();
                        res.reason = (err == ERROR_ACCESS_DENIED) ? "unreadable" : "missing";
                    }
                    return;
                }
                const bool okRoot = walkHandle(hRoot, full, leafUtf8);
                CloseHandle(hRoot);
                if (!okRoot) return;
            }
            if (res.items.empty()) {
                res.reason = res.skipped > 0 ? "only_links" : "empty";
                return;
            }
            res.ok = true;
        });
        if (st != UserContextStatus::Ok) {
            res.ok = false;
            res.items.clear();
            res.reason = userContextStatusName(st);
        }
        return res;
    }

    std::vector<proto::Message> announce(const std::optional<std::vector<std::wstring>>& paths) {
        std::vector<proto::Message> out;
        if (current_) {
            out.push_back(proto::Cancel{*current_, proto::status::kCancelled});
            drop();
        }
        if (!paths || paths->empty()) return out;
        Built built = buildManifest(ctx_, *paths);
        if (!built.ok) {
            if (stats_) ++stats_->announcesRefused;
            logLine("file.announce=skipped reason=" + built.reason);
            return out;
        }
        nextId_ = (nextId_ + 1) & 0x3FFFFFFFu;
        if (nextId_ == 0) nextId_ = 1;
        const uint32_t id = nextId_ << 1;  // even, < 2^31
        current_ = id;
        items_ = std::move(built.items);
        if (stats_) ++stats_->announces;
        out.push_back(proto::Offer{id, proto::purpose::kAnnounce, uint32_t(items_.size()), built.total});
        size_t files = 0;
        for (size_t i = 0; i < items_.size(); ++i) {
            const auto& it = items_[i];
            if (it.kind == proto::kind::kFile) ++files;
            out.push_back(proto::Entry{id, uint32_t(i), it.kind, it.size, it.mtime, it.path});
        }
        logLine("file.announce transfer=" + std::to_string(id) + " entries=" + std::to_string(items_.size()) +
                " files=" + std::to_string(files) + " bytes=" + std::to_string(built.total) +
                " skipped=" + std::to_string(built.skipped));
        return out;
    }

    void cancel(uint32_t transfer) {
        if (current_ && *current_ == transfer) drop();
    }

    void close() { drop(); }

    bool serve(uint32_t transfer, uint32_t index, uint64_t offset, uint32_t length,
               const std::function<bool(const proto::Message&)>& send) {
        auto refuse = [&](const char* why) -> bool {
            if (current_ && transfer == *current_) evictReader(index);
            logLine("file.pull transfer=" + std::to_string(transfer) + " result=failed:" + why);
            return send(proto::Reply{transfer, proto::status::kFailed});
        };
        if (live_ && !live_()) return false;
        if (!current_ || transfer != *current_ || size_t(index) >= items_.size()) return refuse("unknown");
        const Item& item = items_[index];
        if (item.kind != proto::kind::kFile) return refuse("not_file");
        if (offset > item.size) return refuse("offset");

        Reader* r = nullptr;
        if (offset == 0) {
            evictReader(index);
            HANDLE h = openChecked(item);
            if (h == INVALID_HANDLE_VALUE) return refuse("open");
            auto up = std::make_unique<Reader>(h);
            r = up.get();
            readers_[index] = std::move(up);
            readerOrder_.push_back(index);
            while (readerOrder_.size() > kMaxOpenReaders) {
                evictReader(readerOrder_.front());
            }
        } else {
            const auto it = readers_.find(index);
            if (it == readers_.end() || it->second->next != offset) return refuse("sequence");
            r = it->second.get();
        }

        const uint64_t capped = std::min<uint32_t>(length, kMaxRequestBytes);
        const uint64_t end = std::min<uint64_t>(item.size, offset + capped);
        std::vector<uint8_t> buf(proto::kMaxChunk);
        while (r->next < end) {
            if (live_ && !live_()) return false;
            const DWORD want = DWORD(std::min<uint64_t>(proto::kMaxChunk, end - r->next));
            DWORD got = 0;
            bool readOk = false;
            const UserContextStatus st = ctx_.run([&] {
                if (!UserContext::currentThreadInUserContext()) return;
                readOk = ReadFile(r->h, buf.data(), want, &got, nullptr) != FALSE;
            });
            if (st != UserContextStatus::Ok || !readOk || got == 0) return refuse("read");
            if (live_ && !live_()) return false;
            std::vector<uint8_t> chunk(buf.begin(), buf.begin() + got);
            r->hasher.update(chunk.data(), chunk.size());
            if (!send(proto::Data{transfer, index, r->next, std::move(chunk)})) return false;
            r->next += got;
            if (stats_) stats_->txBytes += got;
        }
        if (r->next == item.size) {
            // Confirm the file did not grow after announce.
            uint8_t extra = 0;
            DWORD extraGot = 0;
            bool eofOk = false;
            const UserContextStatus st = ctx_.run([&] {
                if (!UserContext::currentThreadInUserContext()) return;
                eofOk = ReadFile(r->h, &extra, 1, &extraGot, nullptr) != FALSE && extraGot == 0;
            });
            std::vector<uint8_t> sha = r->hasher.finish();
            evictReader(index);
            if (st != UserContextStatus::Ok || !eofOk || sha.size() != 32) return refuse("changed");
            if (stats_) ++stats_->pulls;
            return send(proto::FileEnd{transfer, index, std::move(sha)});
        }
        return true;
    }

private:
    struct Reader {
        HANDLE h = INVALID_HANDLE_VALUE;
        uint64_t next = 0;
        fileio::Sha256 hasher;
        explicit Reader(HANDLE handle) : h(handle) {}
        ~Reader() {
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
    };

    HANDLE openChecked(const Item& item) {
        HANDLE out = INVALID_HANDLE_VALUE;
        const UserContextStatus st = ctx_.run([&] {
            if (!UserContext::currentThreadInUserContext()) return;
            HANDLE h = fileio::nt::openPathNoReparse(
                item.fullPath, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                FILE_SHARE_READ | FILE_SHARE_DELETE, fileio::nt::kFileSequentialOnly, /*allowUnc=*/true);
            if (h == INVALID_HANDLE_VALUE) return;
            FILE_BASIC_INFO bi{};
            FILE_STANDARD_INFO si{};
            FILE_ID_INFO id{};
            if (!GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi)) ||
                !GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof(si)) || !fileio::nt::fileIdOf(h, id) ||
                (bi.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 || si.Directory ||
                (item.hasFileId && !fileio::nt::sameFileId(id, item.fileId)) ||
                uint64_t(si.EndOfFile.QuadPart) != item.size) {
                CloseHandle(h);
                return;
            }
            out = h;
        });
        return st == UserContextStatus::Ok ? out : INVALID_HANDLE_VALUE;
    }

    void evictReader(uint32_t index) {
        readers_.erase(index);
        readerOrder_.erase(std::remove(readerOrder_.begin(), readerOrder_.end(), index), readerOrder_.end());
    }

    void closeAll() {
        readers_.clear();
        readerOrder_.clear();
    }

    void drop() {
        current_.reset();
        items_.clear();
        closeAll();
    }

    void logLine(const std::string& s) {
        if (log_) log_(s);
    }

    UserContext& ctx_;
    std::function<bool()> live_;
    std::function<void(const std::string&)> log_;
    HostFileStats* stats_ = nullptr;

    std::optional<uint32_t> current_;
    std::vector<Item> items_;
    uint32_t nextId_ = 1;
    std::map<uint32_t, std::unique_ptr<Reader>> readers_;
    std::deque<uint32_t> readerOrder_;
};

// -------------------------------------------------- PushBroker & PushSender

enum class PushReply : uint8_t {
    Ok = 0,
    NotConnected = 1,
    Busy = 2,
    OldViewer = 3,
    TooBig = 4,
    BadName = 5,
    NoSpace = 6,
    Refused = 7,
    Failed = 8,
};

struct PushFile {
    std::vector<uint8_t> name;  // validated NFC leaf UTF-8
    HANDLE handle = INVALID_HANDLE_VALUE;
    uint64_t size = 0;
    int64_t mtime = 0;
};

class PushJob {
public:
    explicit PushJob(std::vector<PushFile> files) : files_(std::move(files)) {
        for (const auto& f : files_) total_ += f.size;
    }
    ~PushJob() { release(); }
    PushJob(const PushJob&) = delete;
    PushJob& operator=(const PushJob&) = delete;

    const std::vector<PushFile>& files() const { return files_; }
    uint64_t total() const { return total_; }

    void answer(PushReply r) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (reply_) return;
            reply_ = r;
        }
        cv_.notify_all();
    }

    std::optional<PushReply> waitMs(int ms) {
        std::unique_lock<std::mutex> lock(mu_);
        if (!cv_.wait_for(lock, std::chrono::milliseconds(ms), [&] { return reply_.has_value(); })) return std::nullopt;
        return reply_;
    }

    void abandon() { abandoned_.store(true); }
    bool isAbandoned() const { return abandoned_.load(); }

    void release() {
        std::lock_guard<std::mutex> lock(mu_);
        if (released_) return;
        released_ = true;
        for (auto& f : files_) {
            if (f.handle != INVALID_HANDLE_VALUE) {
                CloseHandle(f.handle);
                f.handle = INVALID_HANDLE_VALUE;
            }
        }
    }

private:
    std::vector<PushFile> files_;
    uint64_t total_ = 0;
    std::mutex mu_;
    std::condition_variable cv_;
    std::optional<PushReply> reply_;
    std::atomic<bool> abandoned_{false};
    bool released_ = false;
};

class PushBroker {
public:
    uint64_t registerSession(uint16_t peerCaps, std::function<bool()> live = nullptr) {
        std::lock_guard<std::mutex> lock(mu_);
        const uint64_t id = ++nextSession_;
        sessions_.push_back({id, peerCaps, auth::monoMs(), std::move(live)});
        return id;
    }

    // Called from SessionBroker::onVoid so a takeover immediately frees any
    // waiting or running push belonging to a voided file session.
    void abortRevoked() {
        std::vector<uint64_t> dead;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (const auto& s : sessions_) {
                if (s.live && !s.live()) dead.push_back(s.id);
            }
        }
        for (uint64_t id : dead) abortSession(id);
    }

    void heard(uint64_t sessionId) {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto& s : sessions_) {
            if (s.id == sessionId) {
                s.heardMs = auth::monoMs();
                return;
            }
        }
    }

    void unregisterSession(uint64_t sessionId) {
        std::shared_ptr<PushJob> orphan;
        {
            std::lock_guard<std::mutex> lock(mu_);
            aborted_.erase(sessionId);
            sessions_.erase(std::remove_if(sessions_.begin(), sessions_.end(),
                                           [&](const Sess& s) { return s.id == sessionId; }),
                            sessions_.end());
            if (pending_ && pending_->first == sessionId) {
                orphan = pending_->second;
                pending_.reset();
            }
        }
        if (orphan) {
            orphan->answer(PushReply::NotConnected);
            orphan->release();
        }
    }

    void abortSession(uint64_t sessionId) {
        std::shared_ptr<PushJob> waiting;
        std::shared_ptr<PushJob> run;
        {
            std::lock_guard<std::mutex> lock(mu_);
            aborted_.insert(sessionId);
            sessions_.erase(std::remove_if(sessions_.begin(), sessions_.end(),
                                           [&](const Sess& s) { return s.id == sessionId; }),
                            sessions_.end());
            if (pending_ && pending_->first == sessionId) {
                waiting = pending_->second;
                pending_.reset();
            }
            if (running_ && running_->first == sessionId) {
                run = running_->second;
                running_.reset();
            }
        }
        if (waiting) {
            waiting->answer(PushReply::NotConnected);
            waiting->release();
        }
        if (run) {
            run->answer(PushReply::NotConnected);
            run->abandon();
        }
    }

    std::optional<PushReply> offer(const std::shared_ptr<PushJob>& job) {
        std::lock_guard<std::mutex> lock(mu_);
        if (sessions_.empty()) return PushReply::NotConnected;
        std::vector<Sess> capable;
        for (const auto& s : sessions_) {
            if ((s.caps & proto::caps::kPushService) != 0) capable.push_back(s);
        }
        if (capable.empty()) return PushReply::OldViewer;
        const int64_t now = auth::monoMs();
        uint64_t target = 0;
        for (auto it = capable.rbegin(); it != capable.rend(); ++it) {
            if (now - it->heardMs <= kPushLiveWindowMs) {
                target = it->id;
                break;
            }
        }
        if (target == 0) return PushReply::NotConnected;
        if (pending_ || running_) return PushReply::Busy;
        pending_ = {target, job};
        return std::nullopt;
    }

    PushReply submit(const std::shared_ptr<PushJob>& job, int waitMs = 10'000) {
        if (const auto immediate = offer(job)) {
            job->release();
            return *immediate;
        }
        if (const auto r = job->waitMs(waitMs)) return *r;
        bool untaken = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (pending_ && pending_->second == job) {
                pending_.reset();
                untaken = true;
            }
        }
        job->abandon();
        if (untaken) job->release();
        return PushReply::Failed;
    }

    std::shared_ptr<PushJob> take(uint64_t sessionId, const std::function<bool()>& live) {
        std::shared_ptr<PushJob> rejected;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!pending_ || pending_->first != sessionId) return nullptr;
            if (aborted_.count(sessionId) || (live && !live())) {
                rejected = pending_->second;
                pending_.reset();
                aborted_.insert(sessionId);
            } else {
                auto job = pending_->second;
                pending_.reset();
                running_ = {sessionId, job};
                return job;
            }
        }
        if (rejected) {
            rejected->answer(PushReply::NotConnected);
            rejected->release();
        }
        return nullptr;
    }

    void finished(const std::shared_ptr<PushJob>& job) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (running_ && running_->second == job) running_.reset();
        }
        job->release();
    }

    bool isIdle() const {
        std::lock_guard<std::mutex> lock(mu_);
        return !pending_ && !running_;
    }

private:
    struct Sess {
        uint64_t id = 0;
        uint16_t caps = 0;
        int64_t heardMs = 0;
        std::function<bool()> live;
    };
    mutable std::mutex mu_;
    std::vector<Sess> sessions_;
    uint64_t nextSession_ = 0;
    std::optional<std::pair<uint64_t, std::shared_ptr<PushJob>>> pending_;
    std::optional<std::pair<uint64_t, std::shared_ptr<PushJob>>> running_;
    std::set<uint64_t> aborted_;
};

class PushSender {
public:
    static uint32_t newTransferId() {
        static std::atomic<uint32_t> counter{[] {
            uint32_t r = 1;
            BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&r), sizeof(r), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
            return (r & 0x3FFFFFFFu) | 1u;
        }()};
        uint32_t n = (++counter) & 0x3FFFFFFFu;
        if (n == 0) n = 1;
        return 0x80000000u | (n << 1);  // bit 31 set, even
    }

    PushSender(UserContext& ctx, std::shared_ptr<PushJob> job, std::function<bool()> live,
               std::function<void(const std::string&)> log, HostFileStats* stats = nullptr,
               uint32_t transferId = newTransferId())
        : ctx_(ctx),
          job_(std::move(job)),
          live_(std::move(live)),
          log_(std::move(log)),
          stats_(stats),
          transfer_(transferId) {}

    uint32_t transfer() const { return transfer_; }
    const std::shared_ptr<PushJob>& job() const { return job_; }
    bool accepted() const { return accepted_; }
    bool ended() const { return ended_; }

    std::vector<proto::Message> start() {
        std::vector<proto::Message> out;
        out.push_back(proto::Offer{transfer_, proto::purpose::kPush, uint32_t(job_->files().size()), job_->total()});
        for (size_t i = 0; i < job_->files().size(); ++i) {
            const auto& f = job_->files()[i];
            out.push_back(proto::Entry{transfer_, uint32_t(i), proto::kind::kFile, f.size, f.mtime, f.name});
        }
        logLine("file.push transfer=" + std::to_string(transfer_) + " files=" + std::to_string(job_->files().size()) +
                " bytes=" + std::to_string(job_->total()));
        return out;
    }

    void onReply(uint8_t status) {
        if (live_ && !live_()) {
            end("replaced", PushReply::NotConnected);
            return;
        }
        if (status == proto::status::kOk) {
            accepted_ = true;
            job_->answer(PushReply::Ok);
            return;
        }
        PushReply r = PushReply::Refused;
        switch (status) {
        case proto::status::kBusy: r = PushReply::Busy; break;
        case proto::status::kTooBig: r = PushReply::TooBig; break;
        case proto::status::kBadPath: r = PushReply::BadName; break;
        case proto::status::kNoSpace: r = PushReply::NoSpace; break;
        default: r = PushReply::Refused; break;
        }
        end("refused_" + std::to_string(status), r);
    }

    void onResult(uint8_t status, uint32_t filesOk) {
        if (live_ && !live_()) {
            end("replaced", PushReply::NotConnected);
            return;
        }
        end(status == proto::status::kOk ? "ok" : "failed_" + std::to_string(status), PushReply::Failed, filesOk);
    }

    void onCancel() { end("cancelled", PushReply::Failed); }

    std::vector<proto::Message> abandon() {
        end("abandoned", PushReply::Failed);
        return {proto::Cancel{transfer_, proto::status::kCancelled}};
    }

    void close() { end("session_closed", PushReply::NotConnected); }

    bool serve(uint32_t index, uint64_t offset, uint32_t length,
               const std::function<bool(const proto::Message&)>& send) {
        auto refuse = [&](const char* why) -> bool {
            end(std::string("refused_request:") + why, PushReply::Failed);
            return send(proto::Reply{transfer_, proto::status::kFailed});
        };
        if (!accepted_ || ended_) return refuse("state");
        if (live_ && !live_()) {
            end("replaced", PushReply::NotConnected);
            return false;
        }
        if (size_t(index) >= job_->files().size()) return refuse("index");
        const PushFile& f = job_->files()[index];
        if (offset > f.size) return refuse("offset");
        if (offset == 0) {
            curIndex_ = index;
            next_ = 0;
            hasher_.reset();
        } else if (index != curIndex_ || offset != next_) {
            return refuse("sequence");
        }
        const uint64_t capped = std::min<uint32_t>(length, kMaxRequestBytes);
        const uint64_t stop = std::min<uint64_t>(f.size, offset + capped);
        std::vector<uint8_t> buf(proto::kMaxChunk);
        while (next_ < stop) {
            if (live_ && !live_()) {
                end("replaced", PushReply::NotConnected);
                return false;
            }
            const DWORD want = DWORD(std::min<uint64_t>(proto::kMaxChunk, stop - next_));
            DWORD got = 0;
            bool readOk = false;
            const UserContextStatus st = ctx_.run([&] {
                if (!UserContext::currentThreadInUserContext()) return;
                LARGE_INTEGER pos{};
                pos.QuadPart = LONGLONG(next_);
                readOk = SetFilePointerEx(f.handle, pos, nullptr, FILE_BEGIN) != FALSE &&
                         ReadFile(f.handle, buf.data(), want, &got, nullptr) != FALSE;
            });
            if (st != UserContextStatus::Ok || !readOk || got == 0) return refuse("read");
            if (live_ && !live_()) {
                end("replaced", PushReply::NotConnected);
                return false;
            }
            std::vector<uint8_t> chunk(buf.begin(), buf.begin() + got);
            hasher_.update(chunk.data(), chunk.size());
            if (!send(proto::Data{transfer_, index, next_, std::move(chunk)})) return false;
            next_ += got;
            bytesOut_ += got;
            if (stats_) stats_->txBytes += got;
        }
        if (next_ == f.size) {
            uint8_t extra = 0;
            DWORD extraGot = 0;
            bool eofOk = false;
            const UserContextStatus st = ctx_.run([&] {
                if (!UserContext::currentThreadInUserContext()) return;
                LARGE_INTEGER pos{};
                pos.QuadPart = LONGLONG(f.size);
                eofOk = SetFilePointerEx(f.handle, pos, nullptr, FILE_BEGIN) != FALSE &&
                        ReadFile(f.handle, &extra, 1, &extraGot, nullptr) != FALSE && extraGot == 0;
            });
            std::vector<uint8_t> sha = hasher_.finish();
            if (st != UserContextStatus::Ok || !eofOk || sha.size() != 32) return refuse("changed");
            curIndex_ = UINT32_MAX;
            ++filesServed_;
            return send(proto::FileEnd{transfer_, index, std::move(sha)});
        }
        return true;
    }

private:
    void end(const std::string& why, PushReply ans, std::optional<uint32_t> filesOk = std::nullopt) {
        if (ended_) return;
        ended_ = true;
        job_->answer(ans);
        if (stats_) ++stats_->pushes;
        logLine("file.push transfer=" + std::to_string(transfer_) + " result=" + why + " files_ok=" +
                (filesOk ? std::to_string(*filesOk) : std::string("-")) + " served=" +
                std::to_string(filesServed_) + " bytes=" + std::to_string(bytesOut_));
    }

    void logLine(const std::string& s) {
        if (log_) log_(s);
    }

    UserContext& ctx_;
    std::shared_ptr<PushJob> job_;
    std::function<bool()> live_;
    std::function<void(const std::string&)> log_;
    HostFileStats* stats_ = nullptr;
    uint32_t transfer_ = 0;
    bool accepted_ = false;
    bool ended_ = false;
    uint32_t curIndex_ = UINT32_MAX;
    uint64_t next_ = 0;
    fileio::Sha256 hasher_;
    uint64_t bytesOut_ = 0;
    uint64_t filesServed_ = 0;
};

// ------------------------------------------------------ runFileSession

// Runs one authenticated file session after 0x50 FILE_HELLO has been decoded.
inline std::string runFileSession(SocketHandle s, auth::AuthConn& ac, const auth::AuthOK& ok,
                                  const std::shared_ptr<auth::ConnLife>& life, uint16_t peerCaps, UserContext& ctx,
                                  HostClipboardBackend& clipboard, ClipboardCoord& coord, SendFolderTracker& tracker,
                                  PushBroker& pushBroker, HostFileStats& stats, const std::function<bool()>& running,
                                  const std::function<void(const std::string&)>& log,
                                  FileUploadReceiver::Config receiverCfg = {}, int pollMs = kFilePollMs,
                                  int64_t idleTimeoutMs = kIdleTimeoutMs,
                                  int64_t frameTimeoutMs = kFileFrameTimeoutMs) {
    auto logLine = [&](const std::string& m) {
        if (log) log(m);
    };
    ++stats.sessions;
    const auto live = [life] { return !life || !life->revoked(); };

    FileUploadReceiver receiver(ctx, clipboard, tracker, live, log, &stats, std::move(receiverCfg));
    const bool doesAnnounce = (peerCaps & proto::caps::kAnnounce) != 0;
    std::unique_ptr<FileAnnouncer> announcer;
    if (doesAnnounce) {
        announcer = std::make_unique<FileAnnouncer>(ctx, live, log, &stats);
        coord.addAnnounceSession();
    }
    // Snapshot clipboard sequence and register for pushes BEFORE sending
    // HELLO_ACK so no clipboard change or Send-to push right after HELLO_ACK
    // can race with session setup.
    uint32_t lastClipSeq = clipboard.sequenceNumber();
    const uint64_t pushSession = pushBroker.registerSession(peerCaps, live);
    std::unique_ptr<PushSender> push;
    auto endPush = [&] {
        if (!push) return;
        push->close();
        pushBroker.finished(push->job());
        push.reset();
    };

    struct Cleanup {
        FileUploadReceiver& receiver;
        std::unique_ptr<FileAnnouncer>& announcer;
        bool doesAnnounce;
        ClipboardCoord& coord;
        PushBroker& broker;
        uint64_t pushSession;
        std::function<void()> endPush;
        std::string& reason;
        auth::AuthConn& ac;
        ~Cleanup() {
            if (reason == "replaced" || reason == "policy_or_peer") ac.resetPeer();
            endPush();
            broker.unregisterSession(pushSession);
            receiver.abort(reason);
            if (announcer) announcer->close();
            if (doesAnnounce) coord.removeAnnounceSession();
        }
    };

    std::string reason = "peer_closed";
    Cleanup cleanup{receiver, announcer, doesAnnounce, coord, pushBroker, pushSession, endPush, reason, ac};

    // Send HELLO_ACK now that the session is fully registered.
    const auto ackBytes =
        proto::encode(proto::HelloAck{proto::kVersion, kHostFileCaps, proto::kMaxChunk, proto::kMaxTotalBytes});
    if (!ackBytes ||
        ac.sendChecked(life.get(), "file", proto::type::kHelloAck, *ackBytes) != auth::CheckedSend::Sent) {
        reason = life->revoked() ? "replaced" : "send_failed";
        return reason;
    }
    logLine("file.session=open peer=" + ac.peer() + " caps=0x" + auth::hexByte(uint8_t(kHostFileCaps)) +
            " peer_caps=0x" + auth::hexByte(uint8_t(peerCaps)));

    auto sendMsg = [&](const proto::Message& m) -> bool {
        const auto bytes = proto::encode(m);
        if (!bytes) return false;
        return ac.sendChecked(life.get(), "file", proto::typeOf(m), *bytes) == auth::CheckedSend::Sent;
    };
    auto sendAll = [&](const std::vector<proto::Message>& msgs) -> bool {
        for (const auto& m : msgs) {
            if (!sendMsg(m)) return false;
        }
        return true;
    };

    const auto stopReading = [&] { return !running() || life->revoked(); };
    int64_t lastActivityMs = auth::monoMs();
    uint64_t msgCount = 0;

    for (;;) {
        if (!running()) {
            reason = "stopping";
            return reason;
        }
        if (life->revoked()) {
            pushBroker.abortSession(pushSession);
            reason = "replaced";
            return reason;
        }
        if (!ac.admitMessage(ok, *life, proto::type::kPing, false)) {
            pushBroker.abortSession(pushSession);
            reason = "policy_or_peer";
            return reason;
        }
        if (auth::monoMs() - lastActivityMs > idleTimeoutMs) {
            reason = "idle";
            return reason;
        }

        if (push && push->ended()) endPush();
        if (push && !push->accepted() && push->job()->isAbandoned()) {
            if (!sendAll(push->abandon())) {
                reason = life->revoked() ? "replaced" : "send_failed";
                return reason;
            }
            endPush();
        }
        if (!push) {
            if (auto job = pushBroker.take(pushSession, live)) {
                push = std::make_unique<PushSender>(ctx, std::move(job), live, log, &stats);
                if (!sendAll(push->start())) {
                    reason = life->revoked() ? "replaced" : "send_failed";
                    return reason;
                }
            }
        }
        if (announcer) {
            const uint32_t seq = clipboard.sequenceNumber();
            if (seq != lastClipSeq && !coord.pullHeld()) {
                lastClipSeq = seq;
                const auto paths =
                    (seq != 0 && seq == clipboard.ownFileWriteSeq()) ? std::nullopt : clipboard.readFileDropPaths();
                if (!sendAll(announcer->announce(paths))) {
                    reason = life->revoked() ? "replaced" : "send_failed";
                    return reason;
                }
            }
        }

        const int ready = auth::waitSocket(s, false, pollMs);
        if (ready < 0) {
            reason = "socket_error";
            return reason;
        }
        if (ready == 0) continue;

        const int64_t now = auth::monoMs();
        const int64_t idleDeadline = lastActivityMs + idleTimeoutMs;
        const int64_t frameDeadline = std::min(idleDeadline, now + frameTimeoutMs);

        uint8_t h[kMrc1HeaderBytes]{};
        const ReadResult hr = recvExactBefore(s, h, sizeof(h), kReadSliceMs, frameDeadline, stopReading, auth::monoMs);
        if (hr == ReadResult::Stopped) {
            reason = life->revoked() ? "replaced" : "stopping";
            return reason;
        }
        if (hr == ReadResult::Timeout) {
            reason = (auth::monoMs() >= idleDeadline) ? "idle" : "frame_timeout";
            return reason;
        }
        if (hr != ReadResult::Ok) {
            reason = "peer_closed";
            return reason;
        }
        const auto parsed = parseMrc1Header(h);
        if (!parsed) {
            reason = "bad_header";
            return reason;
        }
        if (parsed->length > proto::kMaxPayload) {
            reason = "too_long";
            return reason;
        }
        std::vector<uint8_t> payload(parsed->length);
        if (parsed->length > 0) {
            const ReadResult pr =
                recvExactBefore(s, payload.data(), parsed->length, kReadSliceMs, frameDeadline, stopReading, auth::monoMs);
            if (pr == ReadResult::Stopped) {
                reason = life->revoked() ? "replaced" : "stopping";
                return reason;
            }
            if (pr == ReadResult::Timeout) {
                reason = (auth::monoMs() >= idleDeadline) ? "idle" : "frame_timeout";
                return reason;
            }
            if (pr != ReadResult::Ok) {
                reason = "peer_closed";
                return reason;
            }
        }
        if (!ac.admitMessage(ok, *life, parsed->type, false)) {
            reason = "policy_or_peer";
            return reason;
        }
        if (life->revoked()) {
            reason = "replaced";
            return reason;
        }

        ++msgCount;
        lastActivityMs = auth::monoMs();
        pushBroker.heard(pushSession);

        const auto msg = proto::decode(parsed->type, payload);
        if (!msg) {
            reason = "malformed";
            return reason;
        }

        if (std::holds_alternative<proto::Ping>(*msg)) {
            if (ac.sendChecked(life.get(), "file", parsed->type, payload) != auth::CheckedSend::Sent) {
                reason = life->revoked() ? "replaced" : "send_failed";
                return reason;
            }
        } else if (const auto* q = std::get_if<proto::Request>(&*msg)) {
            if (push && q->transfer == push->transfer()) {
                if (!push->serve(q->index, q->offset, q->length, sendMsg)) {
                    reason = life->revoked() ? "replaced" : "send_failed";
                    return reason;
                }
                lastActivityMs = auth::monoMs();
            } else if (announcer) {
                if (announcer->current() && q->transfer == *announcer->current()) coord.notePullServe();
                if (!announcer->serve(q->transfer, q->index, q->offset, q->length, sendMsg)) {
                    reason = life->revoked() ? "replaced" : "send_failed";
                    return reason;
                }
                lastActivityMs = auth::monoMs();
            } else {
                ++stats.refused;
                if (!sendMsg(proto::Reply{q->transfer, proto::status::kDenied})) {
                    reason = life->revoked() ? "replaced" : "send_failed";
                    return reason;
                }
            }
        } else if (const auto* r = std::get_if<proto::Reply>(&*msg)) {
            if (push && r->transfer == push->transfer()) push->onReply(r->status);
            else if (announcer && announcer->current() && r->transfer == *announcer->current())
                announcer->cancel(r->transfer);
        } else if (const auto* res = std::get_if<proto::Result>(&*msg)) {
            if (push && res->transfer == push->transfer()) push->onResult(res->status, res->filesOk);
        } else if (const auto* c = std::get_if<proto::Cancel>(&*msg)) {
            if (push && c->transfer == push->transfer()) {
                push->onCancel();
            } else if (announcer && announcer->current() && c->transfer == *announcer->current()) {
                announcer->cancel(c->transfer);
            } else {
                auto step = receiver.handle(*msg);
                if (!sendAll(step.send)) {
                    reason = life->revoked() ? "replaced" : "send_failed";
                    return reason;
                }
                if (!step.closeReason.empty()) {
                    reason = step.closeReason;
                    return reason;
                }
            }
        } else if (const auto* rv = std::get_if<proto::Reveal>(&*msg)) {
            if (!life->revoked()) receiver.reveal(rv->transfer);
        } else if (std::holds_alternative<proto::Offer>(*msg) || std::holds_alternative<proto::Entry>(*msg) ||
                   std::holds_alternative<proto::Data>(*msg) || std::holds_alternative<proto::FileEnd>(*msg)) {
            if (const auto* o = std::get_if<proto::Offer>(&*msg);
                o && o->purpose != proto::purpose::kPaste && o->purpose != proto::purpose::kSend) {
                ++stats.refused;
                if (!sendMsg(proto::Reply{o->transfer, proto::status::kDenied})) {
                    reason = life->revoked() ? "replaced" : "send_failed";
                    return reason;
                }
                continue;
            }
            if (life->revoked()) {
                reason = "replaced";
                return reason;
            }
            auto step = receiver.handle(*msg);
            if (life->revoked()) {
                reason = "replaced";
                return reason;
            }
            if (!sendAll(step.send)) {
                reason = life->revoked() ? "replaced" : "send_failed";
                return reason;
            }
            if (!step.closeReason.empty()) {
                reason = step.closeReason;
                return reason;
            }
        } else if (std::holds_alternative<proto::Hello>(*msg) || std::holds_alternative<proto::HelloAck>(*msg) ||
                   std::holds_alternative<proto::Notice>(*msg)) {
            reason = "unexpected";
            return reason;
        }
    }
}

#endif

}  // namespace jlh::filexfer
