#pragma once

// H5: clipboard files and Send to, the Windows host half. The Mac side is
// FileUploadReceiver.swift, FileAnnouncer.swift and FilePush.swift; this
// file keeps their state machines, one for one, with the disk, the
// clipboard and the file reads behind small interfaces, so the logic builds
// and runs in a plain console test on Linux too. host_files_win.cpp is the
// Win32 half (handle-relative opens that never follow a link, CF_HDROP,
// BCrypt SHA-256, the Send to pipe).
//
// The wire is the viewer's own (../windows-client/file_proto.hpp, MRC1
// 0x50-0x5D, design r2 section 4): nothing new goes on it. Every name a
// peer sends is checked by the disk side with jl::file::path::validate
// (shared with the viewer) before anything is created. Logs carry no names
// (D15): ids, counts and reasons only.

#include "../windows-client/file_proto.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace jlh::files {

namespace wire = jl::file;
using wire::Message;

// What this host does on a file session (the Mac's FileProto.Caps.host):
// paste and send uploads, Send to pushes, REVEAL, Explorer copies announced.
// Not `notice` (viewer only).
inline constexpr uint16_t kHostCaps =
    wire::caps::kUpload | wire::caps::kPushService | wire::caps::kReveal | wire::caps::kAnnounce;
inline constexpr int64_t kIdleTimeoutMs = 60 * 1000;   // FileProto.idleTimeoutSeconds
inline constexpr uint64_t kProgressStep = 1ull << 20;  // PROGRESS every 1 MiB
inline constexpr uint64_t kFreeSpaceMargin = 1ull << 30;
inline constexpr uint32_t kMaxRequest = 4u << 20;      // largest REQUEST served in one go
inline constexpr size_t kMaxReaders = 8;               // announce files open at once
inline constexpr int64_t kPullHoldMs = 3000;           // a paste pulling holds clipboard changes
inline constexpr int64_t kPushLiveMs = 35 * 1000;      // a session heard within this is live
inline constexpr int kPushWaitMs = 10 * 1000;          // Send to waits this long for the viewer
inline constexpr size_t kMaxClipboardBytes = 60 * 1024;  // CLIPBOARD_TEXT, as the Mac

using LogFn = std::function<void(const std::string&)>;

inline std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof(buf), f, ap);
    va_end(ap);
    return buf;
}

inline int64_t monoMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// SHA-256 of a stream. The Windows host uses BCrypt; the Linux test brings
// its own.
class Digest {
public:
    virtual ~Digest() = default;
    virtual void update(const uint8_t* p, size_t n) = 0;
    virtual std::vector<uint8_t> finish() = 0;  // 32 bytes; empty if it failed
};
using DigestFactory = std::function<std::unique_ptr<Digest>()>;

// ------------------------------------------------------------ uploads

struct UploadEntry {
    uint8_t kind = wire::kind::kFile;
    uint64_t size = 0;
    int64_t mtime = 0;
    std::string path;  // validated, NFC, '/'-separated
};

// One accepted upload on disk: `<base>/<id>/parts` and `<base>/<id>/files`.
// Every name is joined by the implementation under a handle it opened, never
// following a link, and nothing is ever written over an existing name.
class Staging {
public:
    virtual ~Staging() = default;
    // Creates entry `index`'s data file (create-new).
    virtual bool openPart(uint32_t index) = 0;
    virtual bool writePart(const uint8_t* p, size_t n) = 0;
    // Stamps the data file (mtime, Mark of the Web) and renames it to
    // e.path under files/, its folders made as needed.
    virtual bool commitPart(const UploadEntry& e) = 0;
    // Paste: the clipboard gets the top-level items (CF_HDROP). False:
    // nothing was written.
    virtual bool landPaste(const std::vector<std::string>& tops) = 0;
    // Send: moves the top-level items into the send folder (Explorer-style
    // "name (2).ext" on a clash), asking `live` before each move; then, if
    // any moved, remembers the folder for REVEAL and opens it. Returns how
    // many moved.
    virtual size_t landSend(const std::vector<std::string>& tops, size_t& renamed,
                            const std::function<bool()>& live) = 0;
    // A finished paste stays (Explorer copies from it) until the next one.
    virtual void keep() = 0;
    // Everything of this transfer goes.
    virtual void discard() = 0;
};

class UploadDisk {
public:
    virtual ~UploadDisk() = default;
    // The NFC form of an ENTRY path, or nullopt when the rules refuse it.
    virtual std::optional<std::string> checkPath(const std::vector<uint8_t>& raw) = 0;
    // One name per folder, case-insensitively (NTFS and the sender).
    virtual std::string fold(const std::string& path) = 0;
    // Free bytes where `purpose` stages; nullopt: unknown (not checked).
    virtual std::optional<uint64_t> freeBytes(uint8_t purpose) = 0;
    // A staging for an accepted transfer, its folder entries made. nullptr
    // with `status` set when it cannot be made.
    virtual std::unique_ptr<Staging> begin(uint32_t transfer, uint8_t purpose, const std::vector<UploadEntry>& entries,
                                           uint8_t& status) = 0;
    // REVEAL: opens the folder a send went to (no reply).
    virtual void reveal(uint32_t transfer) = 0;
};

// Receives viewer->host uploads on one file session: pastes (purpose
// paste) and drops on the viewer or Windows Send to on the viewer PC
// (purpose send). Wire order and replies as FileUploadReceiver.swift:
//   OFFER ENTRY x n -> REPLY ok | REJECT; DATA.. FILE_END per file
//   <- PROGRESS every 1 MiB and per file; <- RESULT once landed.
// Either side may CANCEL; the host answers RESULT(cancelled). Runs on the
// session thread.
class UploadReceiver {
public:
    struct Step {
        std::vector<Message> send;
        const char* close = nullptr;  // close the session (out of order, malformed)
    };

    UploadReceiver(UploadDisk& disk, DigestFactory digest, std::function<bool()> live, LogFn log)
        : disk_(disk), digest_(std::move(digest)), live_(std::move(live)), log_(std::move(log)) {}
    ~UploadReceiver() { abort("session_end"); }
    UploadReceiver(const UploadReceiver&) = delete;
    UploadReceiver& operator=(const UploadReceiver&) = delete;

    bool active() const { return state_ != State::Idle; }
    uint64_t completed() const { return completed_; }
    uint64_t failed() const { return failed_; }
    uint64_t cancelled() const { return cancelled_; }
    uint64_t bytesIn() const { return bytesIn_; }

    Step handle(const Message& m) {
        if (ended_) {
            uint32_t t = 0;
            bool stray = false;
            if (auto* e = std::get_if<wire::Entry>(&m)) stray = true, t = e->transfer;
            else if (auto* d = std::get_if<wire::Data>(&m)) stray = true, t = d->transfer;
            else if (auto* f = std::get_if<wire::FileEnd>(&m)) stray = true, t = f->transfer;
            if (stray && t == *ended_) return {};  // in flight when this side ended it
        }
        if (auto* o = std::get_if<wire::Offer>(&m)) return offer(*o);
        if (auto* e = std::get_if<wire::Entry>(&m)) return entry(*e);
        if (auto* d = std::get_if<wire::Data>(&m)) return data(*d);
        if (auto* f = std::get_if<wire::FileEnd>(&m)) return fileEnd(*f);
        if (auto* c = std::get_if<wire::Cancel>(&m)) return cancel(c->transfer);
        return {};
    }

    // The session is ending: partial data goes.
    void abort(const char* reason) {
        if (state_ == State::Collecting) {
            state_ = State::Idle;
            list_.clear();
            keys_.clear();
        } else if (state_ == State::Receiving) {
            ++failed_;
            log(fmt("file.upload=failed transfer=%u reason=%s files_ok=%u", id_, reason, filesOk_));
            discard();
            state_ = State::Idle;
        }
    }

    void reveal(uint32_t t) { disk_.reveal(t); }

private:
    enum class State { Idle, Collecting, Receiving };

    void log(const std::string& s) {
        if (log_) log_(s);
    }

    Step reply(uint32_t t, uint8_t status) { return Step{{wire::Reply{t, status}}, nullptr}; }

    Step offer(const wire::Offer& o) {
        if (state_ != State::Idle) return reply(o.transfer, wire::status::kBusy);
        if (o.purpose != wire::purpose::kPaste && o.purpose != wire::purpose::kSend)
            return reply(o.transfer, wire::status::kDenied);
        if (o.entries < 1 || o.entries > wire::kMaxEntries || o.total > wire::kMaxTotalBytes)
            return reply(o.transfer, wire::status::kTooBig);
        ended_.reset();
        state_ = State::Collecting;
        id_ = o.transfer;
        purpose_ = o.purpose;
        count_ = o.entries;
        total_ = o.total;
        list_.clear();
        keys_.clear();
        return {};
    }

    Step reject(uint8_t status) {
        state_ = State::Idle;
        ended_ = id_;
        list_.clear();
        keys_.clear();
        log(fmt("file.upload=rejected transfer=%u status=%u", id_, unsigned(status)));
        return reply(id_, status);
    }

    static std::vector<std::string> parentPaths(const std::string& key) {
        std::vector<std::string> out;
        for (size_t i = key.find('/'); i != std::string::npos; i = key.find('/', i + 1)) out.push_back(key.substr(0, i));
        return out;
    }

    Step entry(const wire::Entry& e) {
        if (state_ != State::Collecting || e.transfer != id_) return Step{{}, "unexpected_entry"};
        if (e.index != uint32_t(list_.size())) return Step{{}, "entry_order"};
        const auto path = disk_.checkPath(e.path);
        if (!path) return reject(wire::status::kBadPath);
        if (e.kind != wire::kind::kFile && e.size != 0) return reject(wire::status::kBadPath);
        const std::string key = disk_.fold(*path);
        if (keys_.count(key)) return reject(wire::status::kBadPath);
        // A file cannot also be a folder another entry lives in.
        for (const std::string& p : parentPaths(key)) {
            if (!keys_.count(p)) continue;
            const auto owner = std::find_if(list_.begin(), list_.end(),
                                            [&](const UploadEntry& u) { return disk_.fold(u.path) == p; });
            if (owner == list_.end() || owner->kind != wire::kind::kDir) return reject(wire::status::kBadPath);
        }
        keys_.insert(key);
        list_.push_back(UploadEntry{e.kind, e.size, e.mtime, *path});
        if (uint32_t(list_.size()) < count_) return {};
        // The last entry: the offer as a whole, then accept.
        uint64_t sum = 0;
        for (const UploadEntry& u : list_) {
            if (sum + u.size < sum) return reject(wire::status::kTooBig);
            sum += u.size;
        }
        if (sum != total_) return reject(wire::status::kBadPath);
        if (const auto free = disk_.freeBytes(purpose_); free && *free < total_ + kFreeSpaceMargin)
            return reject(wire::status::kNoSpace);
        uint8_t status = wire::status::kFailed;
        stg_ = disk_.begin(id_, purpose_, list_, status);
        if (!stg_) return reject(status);
        entries_ = std::move(list_);
        list_.clear();
        keys_.clear();
        state_ = State::Receiving;
        cursor_ = 0;
        partOpen_ = false;
        received_ = 0;
        committed_ = 0;
        lastProgress_ = 0;
        filesOk_ = 0;
        hasher_ = digest_();
        log(fmt("file.upload=accepted transfer=%u purpose=%u entries=%zu bytes=%llu", id_, unsigned(purpose_),
                entries_.size(), (unsigned long long)total_));
        Step step = reply(id_, wire::status::kOk);
        auto more = advance();
        step.send.insert(step.send.end(), more.begin(), more.end());
        return step;
    }

    Step data(const wire::Data& d) {
        if (state_ != State::Receiving || d.transfer != id_) return Step{{}, "unexpected_data"};
        if (d.index != cursor_ || cursor_ >= entries_.size()) return Step{{}, "data_order"};
        const UploadEntry& e = entries_[cursor_];
        if (e.kind != wire::kind::kFile || d.offset != received_ || d.bytes.size() > e.size - received_)
            return Step{{}, "data_range"};
        if (!partOpen_) {
            if (!stg_->openPart(uint32_t(cursor_))) return fail("open");
            partOpen_ = true;
        }
        if (!d.bytes.empty() && !stg_->writePart(d.bytes.data(), d.bytes.size())) return fail("write");
        if (hasher_) hasher_->update(d.bytes.data(), d.bytes.size());
        received_ += d.bytes.size();
        committed_ += d.bytes.size();
        bytesIn_ += d.bytes.size();
        Step step;
        if (committed_ - lastProgress_ >= kProgressStep) {
            lastProgress_ = committed_;
            step.send.push_back(wire::Progress{id_, committed_});
        }
        return step;
    }

    Step fileEnd(const wire::FileEnd& f) {
        if (state_ != State::Receiving || f.transfer != id_) return Step{{}, "unexpected_end"};
        if (f.index != cursor_ || cursor_ >= entries_.size() || entries_[cursor_].kind != wire::kind::kFile)
            return Step{{}, "end_order"};
        const UploadEntry& e = entries_[cursor_];
        if (received_ != e.size) return fail("short");
        if (!partOpen_) {  // an empty file
            if (!stg_->openPart(uint32_t(cursor_))) return fail("open");
            partOpen_ = true;
        }
        const std::vector<uint8_t> digest = hasher_ ? hasher_->finish() : std::vector<uint8_t>{};
        if (digest.size() != 32 || digest != f.sha256) return fail("hash");
        if (!stg_->commitPart(e)) return fail("commit");
        partOpen_ = false;
        ++filesOk_;
        ++cursor_;
        received_ = 0;
        hasher_ = digest_();
        lastProgress_ = committed_;
        Step step{{wire::Progress{id_, committed_}}, nullptr};
        auto more = advance();
        step.send.insert(step.send.end(), more.begin(), more.end());
        return step;
    }

    Step cancel(uint32_t t) {
        if (state_ == State::Collecting && id_ == t) {
            state_ = State::Idle;
            list_.clear();
            keys_.clear();
        } else if (state_ == State::Receiving && id_ == t) {
            discard();
            state_ = State::Idle;
        } else {
            return {};
        }
        ++cancelled_;
        ended_ = t;
        log(fmt("file.upload=cancelled transfer=%u", t));
        return Step{{wire::Result{t, wire::status::kCancelled, 0}}, nullptr};
    }

    // Folder entries were made at accept time; finish when all are in.
    std::vector<Message> advance() {
        while (cursor_ < entries_.size() && entries_[cursor_].kind == wire::kind::kDir) ++cursor_;
        if (cursor_ < entries_.size()) return {};
        std::vector<std::string> tops;
        for (const UploadEntry& e : entries_) {
            const std::string first = e.path.substr(0, e.path.find('/'));
            if (std::find(tops.begin(), tops.end(), first) == tops.end()) tops.push_back(first);
        }
        if (purpose_ == wire::purpose::kSend) return finishSend(tops);
        if (!stg_->landPaste(tops)) {
            if (!live()) return voided();
            return {failMessage("clipboard")};
        }
        const uint32_t ok = filesOk_;
        stg_->keep();
        stg_.reset();
        state_ = State::Idle;
        ++completed_;
        log(fmt("file.upload=done transfer=%u files=%u bytes=%llu", id_, ok, (unsigned long long)committed_));
        return {wire::Result{id_, wire::status::kOk, ok}};
    }

    std::vector<Message> finishSend(const std::vector<std::string>& tops) {
        size_t renamed = 0;
        const size_t moved = stg_->landSend(tops, renamed, [this] { return live(); });
        if (moved == 0 && !live()) return voided();
        if (moved != tops.size()) {
            // Items already moved stay; the rest go with the staging folder.
            log(fmt("file.send_move=failed transfer=%u moved=%zu of=%zu", id_, moved, tops.size()));
            return {failMessage("move")};
        }
        const uint32_t ok = filesOk_;
        discard();
        state_ = State::Idle;
        ++completed_;
        log(fmt("file.upload=done transfer=%u purpose=send files=%u bytes=%llu items=%zu renamed=%zu", id_, ok,
                (unsigned long long)committed_, moved, renamed));
        return {wire::Result{id_, wire::status::kOk, ok}};
    }

    bool live() const { return !live_ || live_(); }

    // A takeover came in at a landing point: the staging goes, nothing is
    // sent (the connection is closing).
    std::vector<Message> voided() {
        ++failed_;
        log(fmt("file.upload=failed transfer=%u reason=replaced files_ok=%u", id_, filesOk_));
        discard();
        state_ = State::Idle;
        ended_ = id_;
        return {};
    }

    Step fail(const char* why) { return Step{{failMessage(why)}, nullptr}; }

    Message failMessage(const char* why) {
        ++failed_;
        log(fmt("file.upload=failed transfer=%u reason=%s files_ok=%u", id_, why, filesOk_));
        discard();
        state_ = State::Idle;
        ended_ = id_;
        return wire::Result{id_, wire::status::kFailed, filesOk_};
    }

    void discard() {
        if (stg_) stg_->discard();
        stg_.reset();
        partOpen_ = false;
    }

    UploadDisk& disk_;
    DigestFactory digest_;
    std::function<bool()> live_;
    LogFn log_;
    State state_ = State::Idle;
    std::optional<uint32_t> ended_;
    uint32_t id_ = 0;
    uint8_t purpose_ = 0;
    uint32_t count_ = 0;
    uint64_t total_ = 0;
    std::vector<UploadEntry> list_;  // collecting
    std::set<std::string> keys_;
    std::vector<UploadEntry> entries_;  // receiving
    std::unique_ptr<Staging> stg_;
    size_t cursor_ = 0;
    bool partOpen_ = false;
    uint64_t received_ = 0;
    std::unique_ptr<Digest> hasher_;
    uint64_t committed_ = 0, lastProgress_ = 0;
    uint32_t filesOk_ = 0;
    uint64_t completed_ = 0, failed_ = 0, cancelled_ = 0, bytesIn_ = 0;
};

// ------------------------------------------------------------ announce

// One file or folder of an Explorer copy.
struct AnnounceItem {
    uint8_t kind = wire::kind::kFile;
    uint64_t size = 0;
    int64_t mtime = 0;
    std::vector<uint8_t> path;  // NFC, '/'-separated, relative
    std::wstring full;          // where it is on this PC
    uint64_t volume = 0;        // with fileId: the very file seen at copy time
    uint8_t fileId[16] = {};
};

struct Manifest {
    const char* refused = nullptr;  // why the whole copy is not announced
    std::vector<AnnounceItem> items;
    uint64_t total = 0;
    size_t skipped = 0;  // links and other non-files left out
};

// Sequential reads of one announced file.
class Reader {
public:
    virtual ~Reader() = default;
    // Bytes read; 0 at the end; negative if the read failed.
    virtual int64_t read(uint8_t* p, size_t n) = 0;
};
// Opens an announced file without following a link, only if it is still
// the same file (volume, file id, size) as at copy time.
using Opener = std::function<std::unique_ptr<Reader>(const AnnounceItem&)>;

// Review of #106 r3 (item 4): a batch (an announce, a push's OFFER and
// ENTRYs) sent message by message, each through `put`, which may hold one
// back before any of its bytes go (the desktop gate, host_main.cpp).
// HeldNone: held at the first message, nothing went, the batch can wait
// and go again later. HeldPart: held after `sent` messages went: those
// cannot be taken back, so the caller aborts the transfer. Failed: a send
// failed (`sent` went before it).
enum class Put : uint8_t { Sent, Held, Failed };
struct BatchSend {
    enum Result : uint8_t { Sent, HeldNone, HeldPart, Failed } result = Sent;
    size_t sent = 0;
};
inline BatchSend sendBatch(const std::vector<Message>& ms, const std::function<Put(const Message&)>& put) {
    BatchSend r;
    for (const Message& m : ms) {
        const Put p = put(m);
        if (p == Put::Failed) {
            r.result = BatchSend::Failed;
            return r;
        }
        if (p == Put::Held) {
            r.result = r.sent == 0 ? BatchSend::HeldNone : BatchSend::HeldPart;
            return r;
        }
        ++r.sent;
    }
    return r;
}

// Host->viewer paste (the Mac's F3), the host half. When the user copies
// files in Explorer, `announce` sends OFFER purpose=announce plus one ENTRY
// per file or folder: a manifest with no data. Only when the viewer PC
// pastes does it pull bytes with REQUEST, answered with DATA and, at the end
// of each file, FILE_END with its SHA-256. Reads are sequential per file:
// offset 0 (re)starts a file, the file's next offset continues it, anything
// else is refused (REPLY failed) and the session goes on.
class Announcer {
public:
    using Send = std::function<bool(const Message&)>;

    Announcer(uint32_t firstId, Opener open, DigestFactory digest, LogFn log)
        : next_(firstId), open_(std::move(open)), digest_(std::move(digest)), log_(std::move(log)) {}

    std::optional<uint32_t> current() const { return current_; }
    uint64_t announces() const { return announces_; }
    uint64_t refusedAnnounces() const { return refused_; }
    uint64_t filesServed() const { return filesServed_; }
    uint64_t bytesOut() const { return bytesOut_; }

    // The clipboard changed. `m` is the copy's manifest, nullptr when the
    // clipboard holds no files (or this host's own paste). Returns CANCEL
    // for the announce it replaces, then OFFER + ENTRYs.
    std::vector<Message> announce(const Manifest* m) {
        std::vector<Message> out = plan(m);
        if (current_) drop();
        if (!m) return out;
        if (m->refused) {
            ++refused_;
            log(fmt("file.announce=skipped reason=%s", m->refused));
            return out;
        }
        next_ = following(next_);
        const uint32_t id = next_ << 1;
        current_ = id;
        items_ = m->items;
        ++announces_;
        size_t files = 0;
        for (const AnnounceItem& it : items_)
            if (it.kind == wire::kind::kFile) ++files;
        log(fmt("file.announce transfer=%u entries=%zu files=%zu bytes=%llu skipped=%zu", id, items_.size(), files,
                (unsigned long long)m->total, m->skipped));
        return out;
    }
    // Review of #106 r3 (item 4): what announce(m) returns, with nothing
    // changed. The session sends it under the desktop gate first and calls
    // announce only once it went (or went in part, to abort it then); held
    // before any of it went, the announce it replaces stays as it was.
    std::vector<Message> plan(const Manifest* m) const {
        std::vector<Message> out;
        if (current_) out.push_back(wire::Cancel{*current_, wire::status::kCancelled});
        if (!m || m->refused) return out;
        const uint32_t id = following(next_) << 1;
        out.push_back(wire::Offer{id, wire::purpose::kAnnounce, uint32_t(m->items.size()), m->total});
        for (size_t i = 0; i < m->items.size(); ++i) {
            const AnnounceItem& it = m->items[i];
            out.push_back(wire::Entry{id, uint32_t(i), it.kind, it.size, it.mtime, it.path});
        }
        return out;
    }

    // The viewer cancelled or refused the announce: forget it.
    void cancel(uint32_t t) {
        if (current_ && *current_ == t) drop();
    }
    void close() { drop(); }

    // Answers one REQUEST through `send`. False only when `send` failed.
    bool serve(uint32_t t, uint32_t index, uint64_t offset, uint32_t length, const Send& send) {
        const auto refuse = [&](const char* why) {
            if (current_ && *current_ == t) forget(index);
            log(fmt("file.pull transfer=%u result=failed:%s", t, why));
            return send(wire::Reply{t, wire::status::kFailed});
        };
        if (!current_ || *current_ != t || index >= items_.size()) return refuse("unknown");
        const AnnounceItem& item = items_[index];
        if (item.kind != wire::kind::kFile) return refuse("not_file");
        if (offset > item.size) return refuse("offset");
        Open* r = nullptr;
        if (offset == 0) {
            forget(index);
            auto reader = open_ ? open_(item) : nullptr;
            if (!reader) return refuse("open");
            Open& o = readers_[index];
            o.reader = std::move(reader);
            o.next = 0;
            o.hasher = digest_();
            order_.push_back(index);
            while (order_.size() > kMaxReaders) {
                readers_.erase(order_.front());
                order_.erase(order_.begin());
            }
            r = &readers_[index];
        } else {
            const auto it = readers_.find(index);
            if (it == readers_.end() || it->second.next != offset) return refuse("sequence");
            r = &it->second;
        }
        const uint64_t end = std::min<uint64_t>(item.size, offset + std::min(length, kMaxRequest));
        std::vector<uint8_t> buf(wire::kMaxChunk);
        while (r->next < end) {
            const size_t want = size_t(std::min<uint64_t>(wire::kMaxChunk, end - r->next));
            const int64_t n = r->reader->read(buf.data(), want);
            if (n <= 0) return refuse("read");
            std::vector<uint8_t> chunk(buf.begin(), buf.begin() + n);
            if (r->hasher) r->hasher->update(chunk.data(), chunk.size());
            const uint64_t at = r->next;
            if (!send(wire::Data{t, index, at, std::move(chunk)})) return false;
            r->next += uint64_t(n);
            bytesOut_ += uint64_t(n);
        }
        if (r->next == item.size) {
            // A file that grew since the copy is not what was announced.
            uint8_t extra = 0;
            const bool grew = r->reader->read(&extra, 1) != 0;
            std::vector<uint8_t> sha = r->hasher ? r->hasher->finish() : std::vector<uint8_t>{};
            forget(index);
            if (grew) return refuse("changed");
            if (sha.size() != 32) return refuse("hash");
            ++filesServed_;
            return send(wire::FileEnd{t, index, std::move(sha)});
        }
        return true;
    }

private:
    struct Open {
        std::unique_ptr<Reader> reader;
        uint64_t next = 0;
        std::unique_ptr<Digest> hasher;
    };

    void log(const std::string& s) {
        if (log_) log_(s);
    }
    // Host ids are even, viewer upload ids are odd: never the same.
    // Below 2^31, so never a push id either.
    static uint32_t following(uint32_t n) {
        n = (n + 1) & 0x3FFFFFFFu;
        return n == 0 ? 1 : n;
    }
    void forget(uint32_t index) {
        readers_.erase(index);
        order_.erase(std::remove(order_.begin(), order_.end(), index), order_.end());
    }
    void drop() {
        current_.reset();
        items_.clear();
        readers_.clear();
        order_.clear();
    }

    uint32_t next_;
    Opener open_;
    DigestFactory digest_;
    LogFn log_;
    std::optional<uint32_t> current_;
    std::vector<AnnounceItem> items_;
    std::map<uint32_t, Open> readers_;
    std::vector<uint32_t> order_;
    uint64_t announces_ = 0, refused_ = 0, filesServed_ = 0, bytesOut_ = 0;
};

// ------------------------------------------------------------ Send to (push)

// Reads at an offset from a file the Send to client opened.
class PositionalReader {
public:
    virtual ~PositionalReader() = default;
    // Bytes read; 0 at the end; negative if the read failed.
    virtual int64_t readAt(uint8_t* p, size_t n, uint64_t offset) = 0;
};

struct PushFile {
    std::vector<uint8_t> name;  // NFC leaf name
    std::unique_ptr<PositionalReader> file;
    uint64_t size = 0;
    int64_t mtime = 0;
};

// What the Send to client hears (send_to.hpp Reply, through the host's
// mapping in host_files_win.cpp).
enum class PushReply : uint8_t { Ok, NotConnected, OldViewer, Busy, TooBig, BadName, NoSpace, Refused, Failed };

inline const char* pushReplyName(PushReply r) {
    switch (r) {
    case PushReply::Ok: return "ok";
    case PushReply::NotConnected: return "not_connected";
    case PushReply::OldViewer: return "old_viewer";
    case PushReply::Busy: return "busy";
    case PushReply::TooBig: return "too_big";
    case PushReply::BadName: return "bad_name";
    case PushReply::NoSpace: return "no_space";
    case PushReply::Refused: return "refused";
    case PushReply::Failed: return "failed";
    }
    return "?";
}

// A batch from one Send to request. Owns the files until `release`.
class PushJob {
public:
    explicit PushJob(std::vector<PushFile> files) : files_(std::move(files)) {
        for (const PushFile& f : files_) total_ += f.size;
    }
    const std::vector<PushFile>& files() const { return files_; }
    uint64_t total() const { return total_; }

    // The first answer wins.
    void answer(PushReply r) {
        std::lock_guard<std::mutex> g(m_);
        if (reply_) return;
        reply_ = r;
        cv_.notify_all();
    }
    std::optional<PushReply> wait(int ms) {
        std::unique_lock<std::mutex> g(m_);
        cv_.wait_for(g, std::chrono::milliseconds(ms), [this] { return reply_.has_value(); });
        return reply_;
    }
    // The client stopped waiting: the session ends the push.
    void abandon() {
        std::lock_guard<std::mutex> g(m_);
        abandoned_ = true;
    }
    bool abandoned() const {
        std::lock_guard<std::mutex> g(m_);
        return abandoned_;
    }
    // Closes the files. Only the thread that owns the job calls it: the
    // session that runs it (PushBroker::finished), or the broker for a job
    // no session took.
    void release() {
        std::lock_guard<std::mutex> g(m_);
        if (released_) return;
        released_ = true;
        for (PushFile& f : files_) f.file.reset();
    }

private:
    std::vector<PushFile> files_;
    uint64_t total_ = 0;
    mutable std::mutex m_;
    std::condition_variable cv_;
    std::optional<PushReply> reply_;
    bool abandoned_ = false, released_ = false;
};

// Hands Send to batches to the newest live file session whose viewer said
// HELLO caps=push_service; one push at a time on the whole host.
class PushBroker {
public:
    explicit PushBroker(std::function<int64_t()> now = monoMs, LogFn log = nullptr)
        : now_(std::move(now)), log_(std::move(log)) {}

    uint64_t registerSession(uint16_t peerCaps) {
        std::lock_guard<std::mutex> g(m_);
        sessions_.push_back(Session{++nextSession_, peerCaps, now_()});
        return nextSession_;
    }
    void heard(uint64_t id) {
        std::lock_guard<std::mutex> g(m_);
        for (Session& s : sessions_)
            if (s.id == id) s.heard = now_();
    }
    void unregister(uint64_t id) {
        std::shared_ptr<PushJob> orphan;
        {
            std::lock_guard<std::mutex> g(m_);
            aborted_.erase(id);
            removeSession(id);
            if (pending_ && pending_->first == id) {
                orphan = pending_->second;
                pending_.reset();
            }
        }
        if (orphan) {
            orphan->answer(PushReply::NotConnected);
            orphan->release();
        }
    }
    // Queues `job` for the newest live push-capable session, or answers at
    // once when it cannot.
    std::optional<PushReply> offer(const std::shared_ptr<PushJob>& job) {
        std::lock_guard<std::mutex> g(m_);
        if (sessions_.empty()) return PushReply::NotConnected;
        std::vector<const Session*> capable;
        for (const Session& s : sessions_)
            if (s.caps & wire::caps::kPushService) capable.push_back(&s);
        if (capable.empty()) return PushReply::OldViewer;
        const int64_t t = now_();
        const Session* target = nullptr;
        for (auto it = capable.rbegin(); it != capable.rend(); ++it)
            if (t - (*it)->heard <= kPushLiveMs) {
                target = *it;
                break;
            }
        if (!target) {
            log(fmt("file.push_route=no_live_session push_sessions=%zu", capable.size()));
            return PushReply::NotConnected;
        }
        if (target != capable.back()) log(fmt("file.push_route=skipped_quiet push_sessions=%zu", capable.size()));
        if (pending_ || running_) return PushReply::Busy;
        pending_ = std::make_pair(target->id, job);
        return std::nullopt;
    }
    // Gives `job` to its session and waits for the viewer to accept or
    // refuse it.
    PushReply submit(const std::shared_ptr<PushJob>& job, int waitMs = kPushWaitMs) {
        if (const auto now = offer(job)) {
            job->release();
            return *now;
        }
        if (const auto r = job->wait(waitMs)) return *r;
        // Review of #106 r4 (item 4): the time-out is marked and the job
        // taken out of the queue in one step under the broker's lock, so
        // putBack() (which asks abandoned() under the same lock) can no
        // longer queue it again in between, and take() never hands it out.
        bool untaken = false;
        {
            std::lock_guard<std::mutex> g(m_);
            job->abandon();
            untaken = pending_ && pending_->second == job;
            if (untaken) pending_.reset();
        }
        if (untaken) job->release();
        return PushReply::Failed;
    }
    // The session's poll: its job, if one waits. `live` is asked under the
    // lock: a session a takeover voided claims nothing. Review of #106 r4
    // (item 4): nor a job whose client stopped waiting (abandoned): it
    // leaves the queue and is closed, its OFFER never sent.
    std::shared_ptr<PushJob> take(uint64_t id, const std::function<bool()>& live = nullptr) {
        std::shared_ptr<PushJob> job;
        bool replaced = false;
        {
            std::lock_guard<std::mutex> g(m_);
            if (!pending_ || pending_->first != id) return nullptr;
            job = pending_->second;
            pending_.reset();
            if (aborted_.count(id) || (live && !live())) {
                aborted_.insert(id);
                replaced = true;
            } else if (!job->abandoned()) {
                running_ = std::make_pair(id, job);
                return job;
            }
        }
        if (replaced) {
            log("file.push_route=aborted reason=replaced");
            job->answer(PushReply::NotConnected);
        } else {
            log("file.push_route=aborted reason=client_gone");
        }
        job->release();
        return nullptr;
    }
    // A takeover voided session `id`: it gets no new job, a waiting job is
    // aborted, a running one answered not_connected and abandoned, and the
    // slot is free at once.
    void abort(uint64_t id) {
        std::shared_ptr<PushJob> waiting, run;
        {
            std::lock_guard<std::mutex> g(m_);
            aborted_.insert(id);
            removeSession(id);
            if (pending_ && pending_->first == id) {
                waiting = pending_->second;
                pending_.reset();
            }
            if (running_ && running_->first == id) {
                run = running_->second;
                running_.reset();
            }
        }
        if (waiting || run) log("file.push_route=aborted reason=replaced");
        if (waiting) {
            waiting->answer(PushReply::NotConnected);
            waiting->release();
        }
        if (run) {
            run->answer(PushReply::NotConnected);
            run->abandon();
        }
    }
    // Review of #106 r3 (item 4): session `id` took `job` but sent nothing
    // of it (the desktop gate held its OFFER back): the job waits for it
    // again, as if never taken. False (the caller ends the push) when the
    // job is no longer this session's running one, the session was aborted,
    // the client stopped waiting, or another job waits.
    bool putBack(uint64_t id, const std::shared_ptr<PushJob>& job) {
        std::lock_guard<std::mutex> g(m_);
        if (!running_ || running_->first != id || running_->second != job) return false;
        if (aborted_.count(id) || pending_ || job->abandoned()) return false;
        pending_ = std::move(running_);
        running_.reset();
        return true;
    }
    // The session is done with `job` (any ending).
    void finished(const std::shared_ptr<PushJob>& job) {
        {
            std::lock_guard<std::mutex> g(m_);
            if (running_ && running_->second == job) running_.reset();
        }
        job->release();
    }
    size_t sessionCount() const {
        std::lock_guard<std::mutex> g(m_);
        return sessions_.size();
    }
    bool idle() const {
        std::lock_guard<std::mutex> g(m_);
        return !pending_ && !running_;
    }

private:
    struct Session {
        uint64_t id;
        uint16_t caps;
        int64_t heard;
    };
    void removeSession(uint64_t id) {
        sessions_.erase(std::remove_if(sessions_.begin(), sessions_.end(), [id](const Session& s) { return s.id == id; }),
                        sessions_.end());
    }
    void log(const std::string& s) {
        if (log_) log_(s);
    }

    std::function<int64_t()> now_;
    LogFn log_;
    mutable std::mutex m_;
    std::vector<Session> sessions_;
    uint64_t nextSession_ = 0;
    std::optional<std::pair<uint64_t, std::shared_ptr<PushJob>>> pending_, running_;
    std::set<uint64_t> aborted_;
};

// Push ids have the top bit set and are even: never an announce id (below
// 2^31) or a viewer upload id (odd).
inline uint32_t pushTransferId(uint32_t counter) { return 0x80000000u | ((counter & 0x3FFFFFFFu) << 1); }

// Serves one push on its session thread. Not thread-safe.
class PushSender {
public:
    using Send = std::function<bool(const Message&)>;

    PushSender(std::shared_ptr<PushJob> job, uint32_t transfer, DigestFactory digest, std::function<bool()> live,
               LogFn log)
        : job_(std::move(job)), transfer_(transfer), digest_(std::move(digest)), live_(std::move(live)),
          log_(std::move(log)) {}

    uint32_t transfer() const { return transfer_; }
    const std::shared_ptr<PushJob>& job() const { return job_; }
    bool accepted() const { return accepted_; }
    bool ended() const { return ended_; }
    uint64_t bytesOut() const { return bytesOut_; }
    uint64_t filesServed() const { return filesServed_; }

    std::vector<Message> start() {
        const auto& files = job_->files();
        std::vector<Message> out{wire::Offer{transfer_, wire::purpose::kPush, uint32_t(files.size()), job_->total()}};
        for (size_t i = 0; i < files.size(); ++i)
            out.push_back(wire::Entry{transfer_, uint32_t(i), wire::kind::kFile, files[i].size, files[i].mtime,
                                      files[i].name});
        log(fmt("file.push transfer=%u files=%zu bytes=%llu", transfer_, files.size(),
                (unsigned long long)job_->total()));
        return out;
    }

    // REPLY from the viewer. Not ok ends the push.
    void reply(uint8_t status) {
        if (!live()) return end("replaced", PushReply::NotConnected);
        if (status == wire::status::kOk) {
            accepted_ = true;
            job_->answer(PushReply::Ok);
            return;
        }
        PushReply r = PushReply::Refused;
        switch (status) {
        case wire::status::kBusy: r = PushReply::Busy; break;
        case wire::status::kTooBig: r = PushReply::TooBig; break;
        case wire::status::kBadPath: r = PushReply::BadName; break;
        case wire::status::kNoSpace: r = PushReply::NoSpace; break;
        default: break;
        }
        end(fmt("refused_%u", unsigned(status)), r);
    }
    void result(uint8_t status, uint32_t filesOk) {
        if (!live()) return end("replaced", PushReply::NotConnected);
        end(status == wire::status::kOk ? std::string("ok") : fmt("failed_%u", unsigned(status)), PushReply::Failed,
            int64_t(filesOk));
    }
    void cancelled() { end("cancelled"); }
    // The client gave up waiting before the viewer answered.
    std::vector<Message> abandon() {
        end("abandoned");
        return {wire::Cancel{transfer_, wire::status::kCancelled}};
    }
    // The session closed under the push.
    void close() { end("session_closed", PushReply::NotConnected); }

    // Answers one REQUEST through `send`. False only when `send` failed or
    // the session was taken over. Sequential per file, one file at a time.
    bool serve(uint32_t i, uint64_t offset, uint32_t length, const Send& send) {
        const auto refuse = [&](const char* why) {
            end(std::string("refused_request:") + why);
            return send(wire::Reply{transfer_, wire::status::kFailed});
        };
        if (!accepted_ || ended_) return refuse("state");
        if (!live()) {
            end("replaced", PushReply::NotConnected);
            return false;
        }
        const auto& files = job_->files();
        if (i >= files.size() || !files[i].file) return refuse("index");
        const PushFile& f = files[i];
        if (offset > f.size) return refuse("offset");
        if (offset == 0) {
            index_ = i;
            next_ = 0;
            hasher_ = digest_();
        } else if (i != index_ || offset != next_) {
            return refuse("sequence");
        }
        const uint64_t stop = std::min<uint64_t>(f.size, offset + std::min(length, kMaxRequest));
        std::vector<uint8_t> buf(wire::kMaxChunk);
        while (next_ < stop) {
            const size_t want = size_t(std::min<uint64_t>(wire::kMaxChunk, stop - next_));
            const int64_t n = f.file->readAt(buf.data(), want, next_);
            if (n <= 0) return refuse(n == 0 ? "changed" : "read");
            if (!live()) {
                end("replaced", PushReply::NotConnected);
                return false;
            }
            std::vector<uint8_t> chunk(buf.begin(), buf.begin() + n);
            if (hasher_) hasher_->update(chunk.data(), chunk.size());
            const uint64_t at = next_;
            if (!send(wire::Data{transfer_, i, at, std::move(chunk)})) return false;
            next_ += uint64_t(n);
            bytesOut_ += uint64_t(n);
        }
        if (next_ == f.size) {
            // A file that grew since it was opened is not what was offered.
            uint8_t extra = 0;
            if (f.file->readAt(&extra, 1, f.size) != 0) return refuse("changed");
            std::vector<uint8_t> sha = hasher_ ? hasher_->finish() : std::vector<uint8_t>{};
            if (sha.size() != 32) return refuse("hash");
            index_ = UINT32_MAX;
            ++filesServed_;
            return send(wire::FileEnd{transfer_, i, std::move(sha)});
        }
        return true;
    }

private:
    bool live() const { return !live_ || live_(); }
    void log(const std::string& s) {
        if (log_) log_(s);
    }
    void end(const std::string& why, PushReply answer = PushReply::Failed, int64_t files = -1) {
        if (ended_) return;
        ended_ = true;
        job_->answer(answer);
        log(fmt("file.push transfer=%u result=%s files_ok=%s served=%llu bytes=%llu", transfer_, why.c_str(),
                files < 0 ? "-" : std::to_string(files).c_str(), (unsigned long long)filesServed_,
                (unsigned long long)bytesOut_));
    }

    std::shared_ptr<PushJob> job_;
    uint32_t transfer_;
    DigestFactory digest_;
    std::function<bool()> live_;
    LogFn log_;
    bool accepted_ = false, ended_ = false;
    uint32_t index_ = UINT32_MAX;
    uint64_t next_ = 0;
    std::unique_ptr<Digest> hasher_;
    uint64_t bytesOut_ = 0, filesServed_ = 0;
};

// ------------------------------------------------------------ host-wide state

// What the file and clipboard sessions share (the Mac's fileStatsLock
// fields): a paste pulling holds clipboard changes back, a copy of files is
// not sent as text while a viewer takes announces, and the stats line.
class Shared {
public:
    explicit Shared(std::function<int64_t()> now = monoMs) : now_(std::move(now)) {}

    void notePullServe() {
        std::lock_guard<std::mutex> g(m_);
        lastPullServe_ = now_();
        pulled_ = true;
    }
    // A paste is pulling now: leave the clipboard change for later.
    bool pullHeld() const {
        std::lock_guard<std::mutex> g(m_);
        return pulled_ && now_() - lastPullServe_ < kPullHoldMs;
    }
    void announceSession(int delta) {
        std::lock_guard<std::mutex> g(m_);
        announceSessions_ += delta;
    }
    bool announceSessionsOpen() const {
        std::lock_guard<std::mutex> g(m_);
        return announceSessions_ > 0;
    }

    struct Stats {
        uint64_t uploads = 0, uploadFailed = 0, rxBytes = 0, announces = 0, pulls = 0, txBytes = 0, pushes = 0;
        uint64_t clipSent = 0, clipReceived = 0, sendToRequests = 0;
    };
    template <class F>
    void update(F&& f) {
        std::lock_guard<std::mutex> g(m_);
        f(stats_);
    }
    Stats stats() const {
        std::lock_guard<std::mutex> g(m_);
        return stats_;
    }

private:
    std::function<int64_t()> now_;
    mutable std::mutex m_;
    int64_t lastPullServe_ = 0;
    bool pulled_ = false;
    int announceSessions_ = 0;
    Stats stats_;
};

}  // namespace jlh::files
