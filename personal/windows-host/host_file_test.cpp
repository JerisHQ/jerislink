// H5: tests for the host's clipboard files and Send to.
//
// Portable (Linux and Windows): the upload receiver, the announcer and the
// push broker and sender (host_files.hpp) against an in-memory disk, with a
// portable SHA-256.
// Windows: the no-follow primitives (host_fs_win.hpp) and the real disk,
// manifest, opener and Send to items (host_files_win.hpp) in a fresh folder
// under %TEMP%: a junction is refused or skipped, never walked through;
// nothing is written over an existing name; a send that clashes becomes
// "name (2).ext"; a file swapped after the copy is not served; a landed
// file carries Zone.Identifier. The clipboard and Explorer are injected:
// nothing here touches the real clipboard or opens a window.
// Windows, the user's rights, with the very context the host uses
// (SelfContext: "filtered" on the built-in Administrator, with UAC off and
// when not elevated, "linked" with UAC on; never the host's own token): a
// folder or file only administrators may write or read is refused, what
// lands belongs to the user; staging is removed only through its own handle
// and a ledger line the host signed; a hard-linked ledger is refused; a
// junction anywhere on a copied path is refused; a send folder swapped
// before it is shown is not opened; the Send to pipe checks both ends.
//
// Modes (Windows): --keep leaves this run's folder under %TEMP%;
// --clipboard checks the real clipboard (it overwrites it, then puts the
// text back); --pipe-raw <pipe> <path> sends one request with no checks of
// the server; --ask-host <pipe> <path> asks as "--send-to" does; --reveal
// lands a send in a fresh folder under %TEMP% with nothing injected, so the
// user's shell is asked to show it (a window opens on the desktop), then
// lists the shell's windows with the process showing each and its
// integrity level, and closes the one it opened. --clip-owner <dib|mono>
// <ready> <go> is a child of --clipboard: another process's copy of text
// with a bitmap (review of #106 r12).

#include "host_files.hpp"
#ifdef _WIN32
#include "../windows-client/send_to_win.hpp"
#include "host_files_win.hpp"
#include "host_auth.hpp"  // SessionBroker, VoidFence (review of #106 r6, item 3)

#include <aclapi.h>
#include <exdisp.h>
#include <sddl.h>
#include <servprov.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

int gFailures = 0;
int gChecks = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        ++gChecks;                                                      \
        if (!(cond)) {                                                  \
            ++gFailures;                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

namespace jf = jlh::files;
namespace wire = jl::file;
using wire::Message;

// ---------------------------------------------------------------- SHA-256

namespace sha {
struct Ctx {
    uint32_t h[8];
    uint8_t buf[64];
    uint64_t len = 0;
    size_t used = 0;
};
const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
void block(Ctx& c, const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c.h[0], b = c.h[1], cc = c.h[2], d = c.h[3], e = c.h[4], f = c.h[5], g = c.h[6], hh = c.h[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = cc;
        cc = b;
        b = a;
        a = t1 + t2;
    }
    c.h[0] += a; c.h[1] += b; c.h[2] += cc; c.h[3] += d; c.h[4] += e; c.h[5] += f; c.h[6] += g; c.h[7] += hh;
}
void init(Ctx& c) {
    const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(c.h, iv, sizeof(iv));
    c.len = 0;
    c.used = 0;
}
void update(Ctx& c, const uint8_t* p, size_t n) {
    c.len += n;
    while (n) {
        const size_t take = std::min(n, 64 - c.used);
        std::memcpy(c.buf + c.used, p, take);
        c.used += take;
        p += take;
        n -= take;
        if (c.used == 64) {
            block(c, c.buf);
            c.used = 0;
        }
    }
}
std::vector<uint8_t> finish(Ctx& c) {
    const uint64_t bits = c.len * 8;
    const uint8_t pad = 0x80, zero = 0;
    update(c, &pad, 1);
    while (c.used != 56) update(c, &zero, 1);
    uint8_t l[8];
    for (int i = 0; i < 8; ++i) l[i] = uint8_t(bits >> (56 - 8 * i));
    update(c, l, 8);
    std::vector<uint8_t> out(32);
    for (int i = 0; i < 8; ++i) {
        out[4 * i] = uint8_t(c.h[i] >> 24);
        out[4 * i + 1] = uint8_t(c.h[i] >> 16);
        out[4 * i + 2] = uint8_t(c.h[i] >> 8);
        out[4 * i + 3] = uint8_t(c.h[i]);
    }
    return out;
}
}  // namespace sha

class TestDigest final : public jf::Digest {
public:
    TestDigest() { sha::init(c_); }
    void update(const uint8_t* p, size_t n) override { sha::update(c_, p, n); }
    std::vector<uint8_t> finish() override { return sha::finish(c_); }

private:
    sha::Ctx c_;
};

jf::DigestFactory testDigest() {
    return [] { return std::unique_ptr<jf::Digest>(new TestDigest()); };
}

std::vector<uint8_t> digestOf(const std::string& s) {
    TestDigest d;
    d.update(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    return d.finish();
}

std::string hex(const std::vector<uint8_t>& v) {
    static const char* k = "0123456789abcdef";
    std::string out;
    for (uint8_t b : v) {
        out += k[b >> 4];
        out += k[b & 15];
    }
    return out;
}

std::vector<uint8_t> bytes(const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); }

template <class T>
const T* find(const std::vector<Message>& v) {
    for (const Message& m : v)
        if (const T* t = std::get_if<T>(&m)) return t;
    return nullptr;
}
// A pointer into a temporary would dangle: keep the messages first.
template <class T>
const T* find(std::vector<Message>&&) = delete;

// ---------------------------------------------------------------- in-memory disk

struct MemDisk;

class MemStaging final : public jf::Staging {
public:
    explicit MemStaging(MemDisk& d) : d_(d) {}
    bool openPart(uint32_t index) override;
    bool writePart(const uint8_t* p, size_t n) override;
    bool commitPart(const jf::UploadEntry& e) override;
    bool landPaste(const std::vector<std::string>& tops) override;
    size_t landSend(const std::vector<std::string>& tops, size_t& renamed, const std::function<bool()>& live) override;
    void keep() override;
    void discard() override;

private:
    MemDisk& d_;
    std::string part_;
    bool open_ = false;
};

struct MemDisk final : jf::UploadDisk {
    std::map<std::string, std::string> files;
    std::vector<std::string> pasted, sent;
    bool pasteOk = true;
    int kept = 0, discarded = 0, begun = 0;
    std::optional<uint64_t> freeSpace;
    uint32_t revealed = 0;

    std::optional<std::string> checkPath(const std::vector<uint8_t>& raw) override {
        const std::string s(raw.begin(), raw.end());
        if (s.empty() || s.front() == '/' || s.back() == '/' || s.find('\\') != std::string::npos ||
            s.find(':') != std::string::npos)
            return std::nullopt;
        size_t at = 0;
        for (;;) {
            const size_t cut = s.find('/', at);
            const std::string part = s.substr(at, cut == std::string::npos ? std::string::npos : cut - at);
            if (part.empty() || part == "." || part == "..") return std::nullopt;
            if (cut == std::string::npos) break;
            at = cut + 1;
        }
        return s;
    }
    std::string fold(const std::string& path) override {
        std::string out = path;
        for (char& c : out)
            if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
        return out;
    }
    std::optional<uint64_t> freeBytes(uint8_t) override { return freeSpace; }
    std::unique_ptr<jf::Staging> begin(uint32_t, uint8_t, const std::vector<jf::UploadEntry>&, uint8_t&) override {
        ++begun;
        return std::make_unique<MemStaging>(*this);
    }
    void reveal(uint32_t transfer) override { revealed = transfer; }
};

bool MemStaging::openPart(uint32_t) {
    part_.clear();
    open_ = true;
    return true;
}
bool MemStaging::writePart(const uint8_t* p, size_t n) {
    part_.append(reinterpret_cast<const char*>(p), n);
    return open_;
}
bool MemStaging::commitPart(const jf::UploadEntry& e) {
    if (d_.files.count(e.path)) return false;  // never over an existing name
    d_.files[e.path] = part_;
    open_ = false;
    return true;
}
bool MemStaging::landPaste(const std::vector<std::string>& tops) {
    if (!d_.pasteOk) return false;
    d_.pasted = tops;
    return true;
}
size_t MemStaging::landSend(const std::vector<std::string>& tops, size_t& renamed, const std::function<bool()>&) {
    renamed = 0;
    d_.sent = tops;
    return tops.size();
}
void MemStaging::keep() { ++d_.kept; }
void MemStaging::discard() { ++d_.discarded; }

wire::Entry fileEntry(uint32_t t, uint32_t i, const std::string& path, uint64_t size) {
    return wire::Entry{t, i, wire::kind::kFile, size, 1700000000, bytes(path)};
}
wire::Entry dirEntry(uint32_t t, uint32_t i, const std::string& path) {
    return wire::Entry{t, i, wire::kind::kDir, 0, 1700000000, bytes(path)};
}

// ---------------------------------------------------------------- receiver

void testReceiver() {
    const auto live = [] { return true; };
    {   // A paste: a folder and a file in it.
        MemDisk d;
        jf::UploadReceiver rx(d, testDigest(), live, nullptr);
        CHECK(rx.handle(wire::Offer{1, wire::purpose::kPaste, 2, 5}).send.empty());
        CHECK(rx.handle(dirEntry(1, 0, "d")).send.empty());
        auto s = rx.handle(fileEntry(1, 1, "d/a.txt", 5));
        CHECK(s.close == nullptr);
        const auto* r = find<wire::Reply>(s.send);
        CHECK(r && r->transfer == 1 && r->status == wire::status::kOk);
        CHECK(rx.handle(wire::Data{1, 1, 0, bytes("hel")}).send.empty());
        CHECK(rx.handle(wire::Data{1, 1, 3, bytes("lo")}).send.empty());
        s = rx.handle(wire::FileEnd{1, 1, digestOf("hello")});
        const auto* res = find<wire::Result>(s.send);
        CHECK(res && res->transfer == 1 && res->status == wire::status::kOk && res->filesOk == 1);
        const auto* p = find<wire::Progress>(s.send);
        CHECK(p && p->committed == 5);
        CHECK(d.files["d/a.txt"] == "hello");
        CHECK(d.pasted == std::vector<std::string>{"d"});
        CHECK(d.kept == 1 && d.discarded == 0);
        CHECK(rx.completed() == 1 && !rx.active());
    }
    {   // A wrong hash fails the upload and its staging goes.
        MemDisk d;
        jf::UploadReceiver rx(d, testDigest(), live, nullptr);
        rx.handle(wire::Offer{3, wire::purpose::kPaste, 1, 5});
        rx.handle(fileEntry(3, 0, "a.txt", 5));
        rx.handle(wire::Data{3, 0, 0, bytes("hello")});
        const auto s = rx.handle(wire::FileEnd{3, 0, digestOf("jello")});
        const auto* res = find<wire::Result>(s.send);
        CHECK(res && res->status == wire::status::kFailed && res->filesOk == 0);
        CHECK(d.discarded == 1 && d.pasted.empty() && rx.failed() == 1);
    }
    // Names the disk refuses, two names one folds to, a file that is also a
    // folder, sizes that do not add up: REPLY bad_path, nothing staged.
    const std::vector<std::vector<wire::Entry>> bad = {
        {fileEntry(5, 0, "../x", 0)},
        {fileEntry(5, 0, "a/../../x", 0)},
        {fileEntry(5, 0, "/etc/x", 0)},
        {fileEntry(5, 0, "a:b", 0)},
        {fileEntry(5, 0, "A.txt", 0), fileEntry(5, 1, "a.txt", 0)},
        {fileEntry(5, 0, "a", 0), fileEntry(5, 1, "a/b", 0)},
        {wire::Entry{5, 0, wire::kind::kDir, 7, 0, bytes("d")}},
    };
    for (const auto& entries : bad) {
        MemDisk d;
        jf::UploadReceiver rx(d, testDigest(), live, nullptr);
        rx.handle(wire::Offer{5, wire::purpose::kPaste, uint32_t(entries.size()), 0});
        const wire::Reply* r = nullptr;
        std::vector<Message> last;
        for (const auto& e : entries) {
            last = rx.handle(e).send;
            if ((r = find<wire::Reply>(last))) break;
        }
        CHECK(r && r->status == wire::status::kBadPath);
        CHECK(d.begun == 0 && !rx.active());
    }
    {   // Total that does not match its entries.
        MemDisk d;
        jf::UploadReceiver rx(d, testDigest(), live, nullptr);
        rx.handle(wire::Offer{7, wire::purpose::kPaste, 1, 9});
        const auto s = rx.handle(fileEntry(7, 0, "a", 5));
        const auto* r = find<wire::Reply>(s.send);
        CHECK(r && r->status == wire::status::kBadPath && d.begun == 0);
    }
    {   // Out of order: the session closes.
        MemDisk d;
        jf::UploadReceiver rx(d, testDigest(), live, nullptr);
        rx.handle(wire::Offer{9, wire::purpose::kPaste, 2, 0});
        const auto s = rx.handle(fileEntry(9, 1, "a", 0));
        CHECK(s.close && std::string(s.close) == "entry_order");
    }
    {   // DATA past the file's size closes the session.
        MemDisk d;
        jf::UploadReceiver rx(d, testDigest(), live, nullptr);
        rx.handle(wire::Offer{11, wire::purpose::kPaste, 1, 2});
        rx.handle(fileEntry(11, 0, "a", 2));
        const auto s = rx.handle(wire::Data{11, 0, 0, bytes("abc")});
        CHECK(s.close && std::string(s.close) == "data_range");
    }
    {   // A second offer while one is in progress: busy. Unknown purpose: denied.
        MemDisk d;
        jf::UploadReceiver rx(d, testDigest(), live, nullptr);
        rx.handle(wire::Offer{13, wire::purpose::kPaste, 2, 0});
        const auto busy = rx.handle(wire::Offer{15, wire::purpose::kPaste, 1, 0});
        const auto* r = find<wire::Reply>(busy.send);
        CHECK(r && r->transfer == 15 && r->status == wire::status::kBusy);
        MemDisk d2;
        jf::UploadReceiver rx2(d2, testDigest(), live, nullptr);
        const auto denied = rx2.handle(wire::Offer{17, wire::purpose::kAnnounce, 1, 0});
        const auto* r2 = find<wire::Reply>(denied.send);
        CHECK(r2 && r2->status == wire::status::kDenied);
        const auto empty = rx2.handle(wire::Offer{19, wire::purpose::kPaste, 0, 0});
        const auto* r3 = find<wire::Reply>(empty.send);
        CHECK(r3 && r3->status == wire::status::kTooBig);
    }
    {   // Free space below the offer plus the margin: no_space.
        MemDisk d;
        d.freeSpace = 100;
        jf::UploadReceiver rx(d, testDigest(), live, nullptr);
        rx.handle(wire::Offer{21, wire::purpose::kPaste, 1, 5});
        const auto noSpace = rx.handle(fileEntry(21, 0, "a", 5));
        const auto* r = find<wire::Reply>(noSpace.send);
        CHECK(r && r->status == wire::status::kNoSpace);
    }
    {   // CANCEL mid-transfer: RESULT cancelled, staging gone, a late DATA ignored.
        MemDisk d;
        jf::UploadReceiver rx(d, testDigest(), live, nullptr);
        rx.handle(wire::Offer{23, wire::purpose::kPaste, 1, 5});
        rx.handle(fileEntry(23, 0, "a", 5));
        rx.handle(wire::Data{23, 0, 0, bytes("he")});
        const auto s = rx.handle(wire::Cancel{23, wire::status::kCancelled});
        const auto* res = find<wire::Result>(s.send);
        CHECK(res && res->status == wire::status::kCancelled);
        CHECK(d.discarded == 1 && rx.cancelled() == 1);
        const auto late = rx.handle(wire::Data{23, 0, 2, bytes("llo")});
        CHECK(late.send.empty() && late.close == nullptr);
    }
    {   // A takeover at the landing point: nothing sent, staging gone.
        MemDisk d;
        d.pasteOk = false;
        bool alive = true;
        jf::UploadReceiver rx(d, testDigest(), [&] { return alive; }, nullptr);
        rx.handle(wire::Offer{25, wire::purpose::kPaste, 1, 1});
        rx.handle(fileEntry(25, 0, "a", 1));
        rx.handle(wire::Data{25, 0, 0, bytes("x")});
        alive = false;
        const auto s = rx.handle(wire::FileEnd{25, 0, digestOf("x")});
        CHECK(s.send.size() == 1 && find<wire::Progress>(s.send));
        CHECK(d.discarded == 1 && rx.failed() == 1);
    }
    {   // A send lands every top-level item.
        MemDisk d;
        jf::UploadReceiver rx(d, testDigest(), live, nullptr);
        rx.handle(wire::Offer{27, wire::purpose::kSend, 2, 2});
        rx.handle(fileEntry(27, 0, "a.txt", 1));
        rx.handle(fileEntry(27, 1, "b.txt", 1));
        rx.handle(wire::Data{27, 0, 0, bytes("a")});
        rx.handle(wire::FileEnd{27, 0, digestOf("a")});
        rx.handle(wire::Data{27, 1, 0, bytes("b")});
        const auto s = rx.handle(wire::FileEnd{27, 1, digestOf("b")});
        const auto* res = find<wire::Result>(s.send);
        CHECK(res && res->status == wire::status::kOk && res->filesOk == 2);
        CHECK((d.sent == std::vector<std::string>{"a.txt", "b.txt"}));
        rx.reveal(27);
        CHECK(d.revealed == 27);
    }
}

// ---------------------------------------------------------------- announcer

class MemReader final : public jf::Reader {
public:
    explicit MemReader(std::string s) : s_(std::move(s)) {}
    int64_t read(uint8_t* p, size_t n) override {
        const size_t k = std::min(n, s_.size() - at_);
        std::memcpy(p, s_.data() + at_, k);
        at_ += k;
        return int64_t(k);
    }

private:
    std::string s_;
    size_t at_ = 0;
};

void testAnnouncer() {
    std::map<std::wstring, std::string> disk{{L"f", "abcdef"}, {L"g", "abcdefXYZ"}};
    jf::Opener open = [&](const jf::AnnounceItem& it) -> std::unique_ptr<jf::Reader> {
        const auto f = disk.find(it.full);
        if (f == disk.end()) return nullptr;
        return std::make_unique<MemReader>(f->second);
    };
    jf::Announcer an(0x12345, open, testDigest(), nullptr);
    jf::Manifest m;
    jf::AnnounceItem dir;
    dir.kind = wire::kind::kDir;
    dir.path = bytes("d");
    jf::AnnounceItem file;
    file.size = 6;
    file.mtime = 5;
    file.path = bytes("d/f.txt");
    file.full = L"f";
    m.items = {dir, file};
    m.total = 6;
    auto out = an.announce(&m);
    CHECK(out.size() == 3);
    const auto* o = find<wire::Offer>(out);
    CHECK(o && o->purpose == wire::purpose::kAnnounce && o->entries == 2 && o->total == 6);
    const uint32_t id = o ? o->transfer : 0;
    CHECK(id != 0 && id % 2 == 0 && id < 0x80000000u);
    CHECK(an.current() && *an.current() == id);

    std::vector<Message> sent;
    const auto send = [&](const Message& msg) {
        sent.push_back(msg);
        return true;
    };
    // Two REQUESTs in order make one file; the FILE_END carries its SHA-256.
    CHECK(an.serve(id, 1, 0, 3, send));
    CHECK(sent.size() == 1 && find<wire::Data>(sent) && find<wire::Data>(sent)->bytes == bytes("abc"));
    CHECK(an.serve(id, 1, 3, 100, send));
    const auto* fe = find<wire::FileEnd>(sent);
    CHECK(fe && fe->index == 1 && fe->sha256 == digestOf("abcdef"));
    CHECK(an.filesServed() == 1 && an.bytesOut() == 6);
    // Out of sequence (a gap after a restart at 0), a folder, an unknown
    // transfer: REPLY failed.
    sent.clear();
    CHECK(an.serve(id, 1, 0, 2, send));
    CHECK(an.serve(id, 1, 4, 10, send));
    CHECK(find<wire::Reply>(sent) && find<wire::Reply>(sent)->status == wire::status::kFailed);
    CHECK(!find<wire::FileEnd>(sent));
    sent.clear();
    CHECK(an.serve(id, 0, 0, 10, send) && find<wire::Reply>(sent));
    sent.clear();
    CHECK(an.serve(id + 2, 1, 0, 10, send) && find<wire::Reply>(sent));
    // A file that grew since the copy is refused at its end, no FILE_END.
    m.items[1].full = L"g";
    auto out2 = an.announce(&m);
    const auto* c = find<wire::Cancel>(out2);
    CHECK(c && c->transfer == id);
    const auto* o2 = find<wire::Offer>(out2);
    CHECK(o2 && o2->transfer != id && o2->transfer % 2 == 0);
    const uint32_t id2 = o2 ? o2->transfer : 0;
    sent.clear();
    CHECK(an.serve(id2, 1, 0, 100, send));
    CHECK(!find<wire::FileEnd>(sent) && find<wire::Reply>(sent));
    // A file that cannot be opened (gone, swapped): REPLY failed.
    m.items[1].full = L"missing";
    const auto out3 = an.announce(&m);
    const uint32_t id3 = find<wire::Offer>(out3) ? find<wire::Offer>(out3)->transfer : 0;
    sent.clear();
    CHECK(an.serve(id3, 1, 0, 100, send) && find<wire::Reply>(sent) && !find<wire::Data>(sent));
    // No files on the clipboard any more: only the CANCEL.
    const auto out4 = an.announce(nullptr);
    CHECK(out4.size() == 1 && find<wire::Cancel>(out4) && !an.current());
    // A refused manifest is not announced.
    jf::Manifest refused;
    refused.refused = "too_big";
    CHECK(an.announce(&refused).empty() && an.refusedAnnounces() == 1);
    // A send that fails stops the serve.
    an.announce(&m);
    m.items[1].full = L"f";
    const auto out5 = an.announce(&m);
    const uint32_t id5 = find<wire::Offer>(out5) ? find<wire::Offer>(out5)->transfer : 0;
    CHECK(!an.serve(id5, 1, 0, 100, [](const Message&) { return false; }));
}

// ---------------------------------------------------------------- push

class MemPositional final : public jf::PositionalReader {
public:
    explicit MemPositional(std::string s) : s_(std::move(s)) {}
    int64_t readAt(uint8_t* p, size_t n, uint64_t offset) override {
        if (offset >= s_.size()) return 0;
        const size_t k = std::min<size_t>(n, s_.size() - size_t(offset));
        std::memcpy(p, s_.data() + offset, k);
        return int64_t(k);
    }
    std::string s_;
};

std::shared_ptr<jf::PushJob> jobOf(const std::string& content, const std::string& name = "r.txt") {
    std::vector<jf::PushFile> files;
    jf::PushFile f;
    f.name = bytes(name);
    f.size = content.size();
    f.mtime = 1700000000;
    f.file = std::make_unique<MemPositional>(content);
    files.push_back(std::move(f));
    return std::make_shared<jf::PushJob>(std::move(files));
}

void testPush() {
    CHECK(jf::pushTransferId(1) == 0x80000002u);
    CHECK(jf::pushTransferId(0x40000001u) == 0x80000002u);
    CHECK(jf::pushTransferId(7) % 2 == 0);

    std::atomic<int64_t> nowMs{1000};
    const auto now = [&] { return nowMs.load(); };
    {   // No file session: not connected at once. No push_service: old viewer.
        jf::PushBroker b(now);
        CHECK(b.submit(jobOf("x"), 50) == jf::PushReply::NotConnected);
        const uint64_t s = b.registerSession(wire::caps::kAnnounce);
        CHECK(b.submit(jobOf("x"), 50) == jf::PushReply::OldViewer);
        b.unregister(s);
        CHECK(b.sessionCount() == 0);
    }
    {   // A session not heard for kPushLiveMs is not live.
        jf::PushBroker b(now);
        b.registerSession(wire::caps::kPushService);
        nowMs += jf::kPushLiveMs + 1;
        CHECK(b.submit(jobOf("x"), 50) == jf::PushReply::NotConnected);
    }
    {   // The newest live session takes the job, the viewer says ok and the
        // client hears it; the file is served and its SHA-256 matches.
        jf::PushBroker b(now);
        const uint64_t older = b.registerSession(wire::caps::kPushService);
        const uint64_t s = b.registerSession(wire::caps::kPushService);
        auto job = jobOf("hello");
        std::atomic<int> answer{-1};
        std::thread client([&] { answer = int(b.submit(job, 5000)); });
        std::shared_ptr<jf::PushJob> got;
        for (int i = 0; i < 500 && !got; ++i) {
            CHECK(!b.take(older));
            got = b.take(s);
            if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(got == job);
        if (!got) {
            client.join();
            return;
        }
        // One push at a time on the whole host.
        CHECK(b.submit(jobOf("y"), 50) == jf::PushReply::Busy);
        jf::PushSender ps(got, jf::pushTransferId(1), testDigest(), nullptr, nullptr);
        const auto start = ps.start();
        const auto* o = find<wire::Offer>(start);
        CHECK(o && o->purpose == wire::purpose::kPush && o->entries == 1 && o->total == 5);
        const auto* e = find<wire::Entry>(start);
        CHECK(e && e->path == bytes("r.txt") && e->size == 5);
        ps.reply(wire::status::kOk);
        client.join();
        CHECK(answer.load() == int(jf::PushReply::Ok) && ps.accepted());
        std::vector<Message> sent;
        CHECK(ps.serve(0, 0, 100, [&](const Message& m) {
            sent.push_back(m);
            return true;
        }));
        CHECK(find<wire::Data>(sent) && find<wire::Data>(sent)->bytes == bytes("hello"));
        const auto* fe = find<wire::FileEnd>(sent);
        CHECK(fe && fe->sha256 == digestOf("hello"));
        ps.result(wire::status::kOk, 1);
        CHECK(ps.ended() && ps.filesServed() == 1);
        b.finished(got);
        CHECK(b.idle());
    }
    {   // A REQUEST before the viewer accepted is refused and ends the push.
        jf::PushSender ps(jobOf("hello"), jf::pushTransferId(2), testDigest(), nullptr, nullptr);
        ps.start();
        std::vector<Message> sent;
        CHECK(ps.serve(0, 0, 100, [&](const Message& m) {
            sent.push_back(m);
            return true;
        }));
        CHECK(find<wire::Reply>(sent) && !find<wire::Data>(sent) && ps.ended());
    }
    {   // The viewer refuses: busy reaches the client.
        jf::PushBroker b(now);
        const uint64_t s = b.registerSession(wire::caps::kPushService);
        auto job = jobOf("hello");
        std::atomic<int> answer{-1};
        std::thread client([&] { answer = int(b.submit(job, 5000)); });
        std::shared_ptr<jf::PushJob> got;
        for (int i = 0; i < 500 && !got; ++i) {
            got = b.take(s);
            if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (got) {
            jf::PushSender ps(got, jf::pushTransferId(4), testDigest(), nullptr, nullptr);
            ps.start();
            ps.reply(wire::status::kBusy);
            CHECK(ps.ended());
            b.finished(got);
        }
        client.join();
        CHECK(answer.load() == int(jf::PushReply::Busy));
    }
    {   // A takeover voids the session while the job waits: not connected,
        // and the session claims nothing more.
        jf::PushBroker b(now);
        const uint64_t s = b.registerSession(wire::caps::kPushService);
        std::atomic<int> answer{-1};
        auto job = jobOf("hello");
        std::thread client([&] { answer = int(b.submit(job, 5000)); });
        for (int i = 0; i < 500 && b.idle(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        b.abort(s);
        client.join();
        CHECK(answer.load() == int(jf::PushReply::NotConnected));
        CHECK(!b.take(s) && b.idle() && b.sessionCount() == 0);
    }
    {   // take() asks `live` under the lock: a voided session claims nothing.
        jf::PushBroker b(now);
        const uint64_t s = b.registerSession(wire::caps::kPushService);
        std::atomic<int> answer{-1};
        auto job = jobOf("hello");
        std::thread client([&] { answer = int(b.submit(job, 5000)); });
        std::shared_ptr<jf::PushJob> got;
        for (int i = 0; i < 500 && b.idle(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        got = b.take(s, [] { return false; });
        client.join();
        CHECK(!got && answer.load() == int(jf::PushReply::NotConnected));
    }
    {   // The session ends with the job unclaimed: not connected.
        jf::PushBroker b(now);
        const uint64_t s = b.registerSession(wire::caps::kPushService);
        std::atomic<int> answer{-1};
        auto job = jobOf("hello");
        std::thread client([&] { answer = int(b.submit(job, 5000)); });
        for (int i = 0; i < 500 && b.idle(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        b.unregister(s);
        client.join();
        CHECK(answer.load() == int(jf::PushReply::NotConnected));
    }
    {   // Nobody takes it in time: failed, and the job is abandoned.
        jf::PushBroker b(now);
        b.registerSession(wire::caps::kPushService);
        auto job = jobOf("hello");
        CHECK(b.submit(job, 30) == jf::PushReply::Failed);
        CHECK(job->abandoned() && b.idle());
    }
    {   // A file that grew since it was opened is refused at its end.
        auto job = jobOf("hello");
        jf::PushSender ps(job, jf::pushTransferId(5), testDigest(), nullptr, nullptr);
        ps.start();
        ps.reply(wire::status::kOk);
        static_cast<MemPositional*>(job->files()[0].file.get())->s_ = "hello!";
        std::vector<Message> sent;
        CHECK(ps.serve(0, 0, 100, [&](const Message& m) {
            sent.push_back(m);
            return true;
        }));
        CHECK(!find<wire::FileEnd>(sent) && find<wire::Reply>(sent) && ps.ended());
    }
    {   // Shared: a paste pulling holds clipboard changes for kPullHoldMs.
        jf::Shared sh(now);
        CHECK(!sh.pullHeld());
        sh.notePullServe();
        CHECK(sh.pullHeld());
        nowMs += jf::kPullHoldMs;
        CHECK(!sh.pullHeld());
        sh.announceSession(+1);
        CHECK(sh.announceSessionsOpen());
        sh.announceSession(-1);
        CHECK(!sh.announceSessionsOpen());
    }
}

// ---------------------------------------------------------------- H7b r3

std::vector<std::vector<uint8_t>> encodeAll(const std::vector<Message>& ms) {
    std::vector<std::vector<uint8_t>> out;
    for (const Message& m : ms) out.push_back(wire::encode(m).value_or(std::vector<uint8_t>{}));
    return out;
}

// Review of #106 r3 (item 4): a batch goes message by message through
// `put`; held at the first, nothing went; held later, part went (the
// caller aborts); a failure stops it.
void testSendBatch() {
    const std::vector<Message> ms = {wire::Cancel{2, wire::status::kCancelled},
                                     wire::Offer{4, wire::purpose::kAnnounce, 1, 1},
                                     wire::Entry{4, 0, wire::kind::kFile, 1, 5, bytes("a")}};
    const auto run = [&](size_t heldAt, size_t failAt, size_t& calls) {
        calls = 0;
        return jf::sendBatch(ms, [&](const Message&) {
            const size_t i = calls++;
            if (i == heldAt) return jf::Put::Held;
            if (i == failAt) return jf::Put::Failed;
            return jf::Put::Sent;
        });
    };
    size_t calls = 0;
    auto r = run(99, 99, calls);
    CHECK(r.result == jf::BatchSend::Sent && r.sent == 3 && calls == 3);
    r = run(0, 99, calls);
    CHECK(r.result == jf::BatchSend::HeldNone && r.sent == 0 && calls == 1);
    r = run(1, 99, calls);
    CHECK(r.result == jf::BatchSend::HeldPart && r.sent == 1 && calls == 2);
    r = run(99, 2, calls);
    CHECK(r.result == jf::BatchSend::Failed && r.sent == 2 && calls == 3);
    r = jf::sendBatch({}, [](const Message&) { return jf::Put::Held; });
    CHECK(r.result == jf::BatchSend::Sent && r.sent == 0);
}

// Review of #106 r3 (item 4): plan() is what announce() returns, with
// nothing changed, so an announce held before any of it went leaves the
// one it replaces as it was.
void testAnnouncePlan() {
    jf::Opener open = [](const jf::AnnounceItem&) -> std::unique_ptr<jf::Reader> {
        return std::make_unique<MemReader>("abc");
    };
    jf::Announcer an(0x12345, open, testDigest(), nullptr);
    jf::Manifest m;
    jf::AnnounceItem file;
    file.size = 3;
    file.mtime = 5;
    file.path = bytes("f.txt");
    file.full = L"f";
    m.items = {file};
    m.total = 3;
    const auto p1 = an.plan(&m);
    CHECK(p1.size() == 2 && find<wire::Offer>(p1) && !find<wire::Cancel>(p1));
    CHECK(!an.current() && an.announces() == 0);
    CHECK(encodeAll(an.plan(&m)) == encodeAll(p1));  // asked again: the same
    const auto a1 = an.announce(&m);
    CHECK(encodeAll(a1) == encodeAll(p1));
    const uint32_t id1 = find<wire::Offer>(a1) ? find<wire::Offer>(a1)->transfer : 0;
    CHECK(an.current() && *an.current() == id1 && an.announces() == 1);
    // With one current: its CANCEL first, then the next id; still current.
    const auto p2 = an.plan(&m);
    const auto* c2 = find<wire::Cancel>(p2);
    const auto* o2 = find<wire::Offer>(p2);
    CHECK(p2.size() == 3 && c2 && c2->transfer == id1 && o2 && o2->transfer != id1 && o2->transfer % 2 == 0);
    CHECK(an.current() && *an.current() == id1 && an.announces() == 1);
    // Held: nothing changed, and the current one is still served.
    std::vector<Message> sent;
    CHECK(an.serve(id1, 0, 0, 100, [&](const Message& msg) {
        sent.push_back(msg);
        return true;
    }));
    CHECK(find<wire::Data>(sent) && find<wire::FileEnd>(sent));
    // Went: announce() sends exactly the plan.
    CHECK(encodeAll(an.announce(&m)) == encodeAll(p2));
    CHECK(an.current() && o2 && *an.current() == o2->transfer);
    // No files, or a refused copy: only the CANCEL, and nothing counted
    // until it is announced.
    jf::Manifest refused;
    refused.refused = "too_big";
    CHECK(an.plan(nullptr).size() == 1 && an.plan(&refused).size() == 1 && an.refusedAnnounces() == 0);
    // Part of it went: announced, then cancelled (the session aborts it).
    const auto p3 = an.plan(&m);
    an.announce(&m);
    const auto* o3 = find<wire::Offer>(p3);
    CHECK(o3 && an.current() && *an.current() == o3->transfer);
    an.cancel(o3 ? o3->transfer : 0);
    CHECK(!an.current() && an.plan(&m).size() == 2);
}

// Review of #106 r3 (item 4): a push the session took but sent nothing of
// waits again (putBack); the client, still waiting, hears the viewer's
// answer when the session sends it later.
void testPushPutBack() {
    std::atomic<int64_t> nowMs{1000};
    const auto now = [&] { return nowMs.load(); };
    {
        jf::PushBroker b(now);
        const uint64_t s = b.registerSession(wire::caps::kPushService);
        auto job = jobOf("hello");
        std::atomic<int> answer{-1};
        std::thread client([&] { answer = int(b.submit(job, 5000)); });
        std::shared_ptr<jf::PushJob> got;
        for (int i = 0; i < 500 && !got; ++i) {
            got = b.take(s);
            if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(got == job);
        if (!got) {
            client.join();
            return;
        }
        // Only this session's running job goes back.
        CHECK(!b.putBack(s + 1, job) && !b.putBack(s, jobOf("x")));
        CHECK(b.putBack(s, job) && !b.idle());
        CHECK(!b.putBack(s, job));  // no longer running
        CHECK(b.submit(jobOf("y"), 50) == jf::PushReply::Busy);
        CHECK(answer.load() == -1);  // the client still waits
        // Taken again and sent: the viewer's ok reaches the client.
        got = b.take(s);
        CHECK(got == job);
        if (got) {
            jf::PushSender ps(got, jf::pushTransferId(8), testDigest(), nullptr, nullptr);
            ps.start();
            ps.reply(wire::status::kOk);
        }
        client.join();
        CHECK(answer.load() == int(jf::PushReply::Ok));
        // The client stopped waiting: not put back.
        job->abandon();
        CHECK(!b.putBack(s, job));
        b.finished(job);
        CHECK(b.idle());
    }
    {   // A session a takeover aborted: nothing goes back.
        jf::PushBroker b(now);
        const uint64_t s = b.registerSession(wire::caps::kPushService);
        auto job = jobOf("hello");
        CHECK(!b.offer(job));
        CHECK(b.take(s) == job);
        b.abort(s);
        CHECK(!b.putBack(s, job) && b.idle());
    }
    // Review of #106 r4 (item 4): the client's time-out and the session's
    // putBack meet under the broker's lock. Taken and held back after the
    // client stopped waiting: not queued again, never taken again.
    {
        jf::PushBroker b(now);
        const uint64_t s = b.registerSession(wire::caps::kPushService);
        auto job = jobOf("hello");
        std::atomic<int> answer{-1};
        std::thread client([&] { answer = int(b.submit(job, 60)); });
        std::shared_ptr<jf::PushJob> got;
        for (int i = 0; i < 500 && !got; ++i) {
            got = b.take(s);
            if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(got == job);
        client.join();
        CHECK(answer.load() == int(jf::PushReply::Failed) && job->abandoned());
        CHECK(!b.putBack(s, job) && !b.take(s));
        b.finished(job);
        CHECK(b.idle() && job->files()[0].file == nullptr);
    }
    {   // take() hands out no job whose client stopped waiting: it leaves
        // the queue, closed, and the slot is free.
        jf::PushBroker b(now);
        const uint64_t s = b.registerSession(wire::caps::kPushService);
        auto job = jobOf("hello");
        CHECK(!b.offer(job));
        job->abandon();
        CHECK(!b.take(s) && b.idle() && job->files()[0].file == nullptr);
        CHECK(!b.offer(jobOf("next")));  // not busy
    }
    {   // Raced many times: the session takes and puts back as fast as it
        // can while the client times out; once submit() returned, take()
        // never hands that job out again.
        int handedLate = 0, rounds = 0;
        for (int round = 0; round < 200; ++round) {
            jf::PushBroker b(now);
            const uint64_t s = b.registerSession(wire::caps::kPushService);
            auto job = jobOf("hello");
            std::atomic<bool> returned{false};
            std::thread client([&] {
                b.submit(job, 2);
                returned = true;
            });
            for (;;) {
                const bool before = returned.load();
                auto got = b.take(s);
                if (got) {
                    if (before) ++handedLate;
                    if (!b.putBack(s, got)) {
                        b.finished(got);
                        break;
                    }
                } else if (before) {
                    break;
                }
            }
            client.join();
            CHECK(b.idle());
            ++rounds;
        }
        CHECK(rounds == 200 && handedLate == 0);
    }
}

#ifdef _WIN32
// ---------------------------------------------------------------- Windows

namespace fsw = jlh::fsw;
namespace fw = jlh::fileswin;

std::wstring gRoot;  // this run's folder under %TEMP%

// A machine-kind ledger key of the tests' own: the host's real key stays
// out of them, and the ledger is used the same with or without elevation.
fw::LedgerKey testKey(uint8_t fill) {
    fw::LedgerKey k;
    k.bytes.fill(fill);
    k.source = "machine";
    return k;
}

// The shell is fit (pid 0: openFolder is injected and never uses it).
const char* shellFit(DWORD& pid) {
    pid = 0;
    return nullptr;
}

bool writeFileW(const std::wstring& path, const std::string& content) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    const bool ok = WriteFile(h, content.data(), DWORD(content.size()), &wrote, nullptr) && wrote == content.size();
    CloseHandle(h);
    return ok;
}

std::optional<std::string> readFileW(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    std::string out;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0) out.append(buf, got);
    CloseHandle(h);
    return out;
}

bool exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// The volume and file id of the file or folder at `path` (not followed).
std::optional<fsw::FileId> fileIdAt(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::nullopt;
    fsw::FileId id;
    const bool ok = fsw::fileIdOf(h, id);
    CloseHandle(h);
    return ok ? std::optional<fsw::FileId>(id) : std::nullopt;
}

// A junction (mount point) at `link` to the folder `target`: no privilege needed.
bool makeJunction(const std::wstring& link, const std::wstring& target) {
    if (!CreateDirectoryW(link.c_str(), nullptr)) return false;
    HANDLE h = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const std::wstring sub = L"\\??\\" + target;
    const WORD subBytes = WORD(sub.size() * sizeof(wchar_t));
    const WORD printBytes = WORD(target.size() * sizeof(wchar_t));
    // REPARSE_DATA_BUFFER, MountPointReparseBuffer.
    std::vector<uint8_t> buf(8 + 8 + subBytes + 2 + printBytes + 2, 0);
    const auto put16 = [&](size_t at, WORD v) { std::memcpy(buf.data() + at, &v, 2); };
    const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    std::memcpy(buf.data(), &tag, 4);
    put16(4, WORD(buf.size() - 8));
    put16(8, 0);
    put16(10, subBytes);
    put16(12, WORD(subBytes + 2));
    put16(14, printBytes);
    std::memcpy(buf.data() + 16, sub.data(), subBytes);
    std::memcpy(buf.data() + 16 + subBytes + 2, target.data(), printBytes);
    DWORD ret = 0;
    const BOOL ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, buf.data(), DWORD(buf.size()), nullptr, 0, &ret, nullptr);
    CloseHandle(h);
    return ok != FALSE;
}

std::wstring tempRoot() {
    wchar_t tmp[MAX_PATH + 1] = {};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring base(tmp);
    if (!base.empty() && base.back() == L'\\') base.pop_back();
    const std::wstring name = L"jlh5test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    const std::wstring root = base + L"\\" + name;
    return CreateDirectoryW(root.c_str(), nullptr) ? root : std::wstring();
}

void testPrimitives() {
    CHECK(fsw::validName(L"a.txt") && fsw::validName(L"name (2).ext"));
    for (const wchar_t* bad : {L"", L".", L"..", L"a\\b", L"a/b", L"a:b", L"a:Zone.Identifier", L"a*", L"a?",
                               L"a\x01"})
        CHECK(!fsw::validName(bad));

    fsw::Handle root = fsw::openRoot(gRoot);
    CHECK(bool(root));
    if (!root) return;
    // newFile never writes over a name; renameTo never replaces.
    CHECK(writeFileW(gRoot + L"\\old.txt", "keep"));
    CHECK(!fsw::newFile(root.get(), L"old.txt") && fsw::lastStatus() == fsw::kNameCollision);
    {
        fsw::Handle n = fsw::newFile(root.get(), L"new.txt");
        CHECK(bool(n));
        CHECK(n && !fsw::renameTo(n.get(), root.get(), L"old.txt") && fsw::lastStatus() == fsw::kNameCollision);
        CHECK(n && fsw::renameTo(n.get(), root.get(), L"moved.txt"));
    }
    CHECK(readFileW(gRoot + L"\\old.txt") == std::optional<std::string>("keep"));
    CHECK(exists(gRoot + L"\\moved.txt") && !exists(gRoot + L"\\new.txt"));
    // A stream name never reaches the disk.
    CHECK(!fsw::newFile(root.get(), L"old.txt:evil") && fsw::lastStatus() == fsw::kBadName);

    // A junction is refused by dir(), seen as itself by openName, deleted as
    // itself by removeTree (the target keeps its files).
    CHECK(CreateDirectoryW((gRoot + L"\\real").c_str(), nullptr));
    CHECK(writeFileW(gRoot + L"\\real\\keep.txt", "target"));
    const bool jn = makeJunction(gRoot + L"\\jn", gRoot + L"\\real");
    CHECK(jn);
    if (jn) {
        CHECK(exists(gRoot + L"\\jn\\keep.txt"));  // a real junction
        CHECK(!fsw::dir(root.get(), L"jn", fsw::Make::Open) && fsw::lastStatus() == fsw::kRefusedLink);
        CHECK(!fsw::dir(root.get(), L"jn", fsw::Make::OpenOrCreate));
        fsw::Handle self = fsw::openName(root.get(), L"jn", FILE_READ_ATTRIBUTES);
        CHECK(self && fsw::isReparse(self.get()));
        self.reset();
        CHECK(fsw::removeTree(root.get(), L"jn"));
        CHECK(!exists(gRoot + L"\\jn"));
        CHECK(readFileW(gRoot + L"\\real\\keep.txt") == std::optional<std::string>("target"));
    }
    // removeTree of a real folder takes everything in it.
    CHECK(CreateDirectoryW((gRoot + L"\\tree").c_str(), nullptr));
    CHECK(CreateDirectoryW((gRoot + L"\\tree\\sub").c_str(), nullptr));
    CHECK(writeFileW(gRoot + L"\\tree\\sub\\x.txt", "x"));
    CHECK(fsw::removeTree(root.get(), L"tree") && !exists(gRoot + L"\\tree"));
}

// The host's real disk with the clipboard and Explorer injected.
struct WinFixture {
    jlh::SelfContext user;
    fw::Memory memory;
    std::vector<std::wstring> clipboard;
    std::vector<std::wstring> opened;
    std::vector<std::string> log;
    fw::DiskConfig config() {
        fw::DiskConfig c;
        c.incoming = gRoot + L"\\inc";
        c.sendFolder = gRoot + L"\\send";
        c.setClipboardFiles = [this](const std::vector<std::wstring>& p) {
            clipboard = p;
            return DWORD(4242);
        };
        c.openFolder = [this](const std::wstring& f) { opened.push_back(f); };
        c.shellCheck = shellFit;
        c.ledgerKey = testKey(0x42);
        return c;
    }
};

std::vector<Message> upload(jf::UploadReceiver& rx, uint32_t t, uint8_t purpose, const std::string& path,
                            const std::string& content) {
    std::vector<Message> out;
    const auto take = [&](const jf::UploadReceiver::Step& s) {
        out.insert(out.end(), s.send.begin(), s.send.end());
        CHECK(s.close == nullptr);
    };
    take(rx.handle(wire::Offer{t, purpose, 1, content.size()}));
    take(rx.handle(fileEntry(t, 0, path, content.size())));
    if (!find<wire::Reply>(out) || find<wire::Reply>(out)->status != wire::status::kOk) return out;
    take(rx.handle(wire::Data{t, 0, 0, bytes(content)}));
    take(rx.handle(wire::FileEnd{t, 0, digestOf(content)}));
    return out;
}

void testDisk() {
    CHECK(CreateDirectoryW((gRoot + L"\\inc").c_str(), nullptr));
    CHECK(CreateDirectoryW((gRoot + L"\\send").c_str(), nullptr));
    WinFixture fx;
    std::printf("  (user context token=%s)\n", fx.user.tokenKind());
    fw::Disk disk(fx.user, fx.memory, fx.config(), [] { return true; },
                  [&](const std::string& s) { fx.log.push_back(s); });
    jf::UploadReceiver rx(disk, fw::sha256(), [] { return true; }, nullptr);

    // Names the rules refuse never reach the disk.
    for (const char* bad : {"../x.txt", "a/../../x.txt", "..\\x.txt", "C:\\x.txt", "\\\\server\\x", "a:b.txt",
                            "x.txt:Zone.Identifier", "CON", "con.txt", "NUL", "COM1.log", "a/LPT1", "a\\b.txt"}) {
        CHECK(!disk.checkPath(bytes(bad)));
        const auto out = upload(rx, 101, wire::purpose::kPaste, bad, "x");
        const auto* r = find<wire::Reply>(out);
        CHECK(r && r->status == wire::status::kBadPath);
        if (!r || r->status != wire::status::kBadPath) std::printf("  (not refused: %s)\n", bad);
    }
    CHECK(disk.checkPath(bytes("ok/name (1).txt")).has_value());

    // A paste stages and the clipboard gets the top-level path.
    {
        jf::UploadReceiver px(disk, fw::sha256(), [] { return true; }, nullptr);
        px.handle(wire::Offer{103, wire::purpose::kPaste, 2, 5});
        px.handle(dirEntry(103, 0, "d"));
        px.handle(fileEntry(103, 1, "d/a.txt", 5));
        px.handle(wire::Data{103, 1, 0, bytes("hello")});
        const auto s = px.handle(wire::FileEnd{103, 1, digestOf("hello")});
        const auto* res = find<wire::Result>(s.send);
        CHECK(res && res->status == wire::status::kOk && res->filesOk == 1);
        CHECK(fx.clipboard.size() == 1);
        if (fx.clipboard.size() == 1) {
            const std::wstring top = fx.clipboard[0];
            CHECK(top.size() > 2 && top.substr(top.size() - 2) == L"\\d");
            CHECK(readFileW(top + L"\\a.txt") == std::optional<std::string>("hello"));
            // Mark of the Web on the landed file.
            const auto zone = readFileW(top + L"\\a.txt:Zone.Identifier");
            CHECK(zone && zone->find("ZoneId=3") != std::string::npos);
        }
        CHECK(fx.memory.ownWrite(4242));
    }
    // A send lands in the send folder; a clash becomes "name (2).ext"; the
    // file already there is never written over.
    {
        const auto out = upload(rx, 105, wire::purpose::kSend, "r.txt", "first");
        const auto* res = find<wire::Result>(out);
        CHECK(res && res->status == wire::status::kOk);
        CHECK(readFileW(gRoot + L"\\send\\r.txt") == std::optional<std::string>("first"));
        const auto zone = readFileW(gRoot + L"\\send\\r.txt:Zone.Identifier");
        CHECK(zone && zone->find("ZoneId=3") != std::string::npos);
        const auto out2 = upload(rx, 107, wire::purpose::kSend, "r.txt", "second");
        const auto* res2 = find<wire::Result>(out2);
        CHECK(res2 && res2->status == wire::status::kOk);
        CHECK(readFileW(gRoot + L"\\send\\r.txt") == std::optional<std::string>("first"));
        CHECK(readFileW(gRoot + L"\\send\\r (2).txt") == std::optional<std::string>("second"));
        CHECK(fx.opened.size() == 2);
        // The staging is hidden and left empty but for the ledger of what the
        // host made there.
        const DWORD attrs = GetFileAttributesW((gRoot + L"\\send\\.jlstaging").c_str());
        CHECK(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_HIDDEN));
        fsw::Handle st = fsw::openRoot(gRoot + L"\\send\\.jlstaging");
        std::vector<fsw::Child> kids;
        CHECK(st && fsw::list(st.get(), kids) && kids.size() == 1 && kids[0].name == fw::ledgerName(testKey(0x42)));
        rx.reveal(107);
        CHECK(fx.opened.size() == 3);
    }
    // A junction planted where the send folder's staging goes is refused,
    // not followed: nothing lands in its target.
    {
        CHECK(CreateDirectoryW((gRoot + L"\\send2").c_str(), nullptr));
        CHECK(CreateDirectoryW((gRoot + L"\\elsewhere").c_str(), nullptr));
        CHECK(makeJunction(gRoot + L"\\send2\\.jlstaging", gRoot + L"\\elsewhere"));
        fw::DiskConfig c = fx.config();
        c.sendFolder = gRoot + L"\\send2";
        fw::Disk disk2(fx.user, fx.memory, c, [] { return true; }, nullptr);
        jf::UploadReceiver rx2(disk2, fw::sha256(), [] { return true; }, nullptr);
        const auto out = upload(rx2, 109, wire::purpose::kSend, "z.txt", "zzz");
        const auto* r = find<wire::Reply>(out);
        CHECK(r && r->status == wire::status::kDenied);
        fsw::Handle el = fsw::openRoot(gRoot + L"\\elsewhere");
        std::vector<fsw::Child> kids;
        CHECK(el && fsw::list(el.get(), kids) && kids.empty());
        CHECK(!exists(gRoot + L"\\send2\\z.txt"));
    }
}

void testManifestAndPush() {
    jlh::SelfContext user;
    CHECK(CreateDirectoryW((gRoot + L"\\copy").c_str(), nullptr));
    CHECK(writeFileW(gRoot + L"\\copy\\a.txt", "abc"));
    CHECK(CreateDirectoryW((gRoot + L"\\target").c_str(), nullptr));
    CHECK(writeFileW(gRoot + L"\\target\\secret.txt", "secret"));
    CHECK(makeJunction(gRoot + L"\\copy\\jn", gRoot + L"\\target"));
    // The junction is skipped, never walked through.
    const jf::Manifest m = fw::buildManifest(user, {gRoot + L"\\copy"});
    CHECK(m.refused == nullptr);
    CHECK(m.items.size() == 2 && m.skipped == 1 && m.total == 3);
    for (const auto& it : m.items) CHECK(std::string(it.path.begin(), it.path.end()).find("secret") == std::string::npos);
    // Only a junction: refused as only_links.
    const jf::Manifest only = fw::buildManifest(user, {gRoot + L"\\copy\\jn"});
    CHECK(only.refused && std::string(only.refused) == "only_links" && only.items.empty());
    // Missing and a stream path.
    const jf::Manifest gone = fw::buildManifest(user, {gRoot + L"\\nope.txt"});
    CHECK(gone.refused && std::string(gone.refused) == "missing");
    const jf::Manifest stream = fw::buildManifest(user, {gRoot + L"\\copy\\a.txt:Zone.Identifier"});
    CHECK(stream.refused != nullptr);

    // The opener serves the copied file, but not once it was swapped for
    // another of the same name and size.
    const jf::Manifest one = fw::buildManifest(user, {gRoot + L"\\copy\\a.txt"});
    CHECK(one.refused == nullptr && one.items.size() == 1);
    if (one.items.size() == 1) {
        const jf::Opener open = fw::announceOpener(user);
        auto r = open(one.items[0]);
        CHECK(r != nullptr);
        uint8_t buf[8] = {};
        CHECK(r && r->read(buf, sizeof(buf)) == 3 && std::memcmp(buf, "abc", 3) == 0);
        r.reset();
        CHECK(DeleteFileW((gRoot + L"\\copy\\a.txt").c_str()));
        CHECK(writeFileW(gRoot + L"\\copy\\a.txt", "xyz"));
        CHECK(open(one.items[0]) == nullptr);
    }
    // Send to items: plain files only, as themselves.
    CHECK(writeFileW(gRoot + L"\\push.txt", "hello"));
    {
        fw::PushBuild b = fw::buildPush(user, {gRoot + L"\\push.txt"});
        CHECK(!b.refused && b.files.size() == 1 && b.step == nullptr);
        if (b.files.size() == 1) {
            CHECK(b.files[0].size == 5 && b.files[0].name == bytes("push.txt"));
            auto job = std::make_shared<jf::PushJob>(std::move(b.files));
            jf::PushSender ps(job, jf::pushTransferId(9), fw::sha256(), nullptr, nullptr);
            ps.start();
            ps.reply(wire::status::kOk);
            std::vector<Message> sent;
            CHECK(ps.serve(0, 0, 100, [&](const Message& msg) {
                sent.push_back(msg);
                return true;
            }));
            const auto* fe = find<wire::FileEnd>(sent);
            CHECK(fe && fe->sha256 == digestOf("hello"));
            job->release();
        }
    }
    for (const std::wstring& bad : {gRoot + L"\\copy", gRoot + L"\\copy\\jn", std::wstring(L"relative.txt"),
                                    gRoot + L"\\nope.txt"}) {
        const fw::PushBuild b = fw::buildPush(user, {bad});
        CHECK(b.refused && *b.refused == jl::sendto::Reply::BadRequest && b.files.empty());
        CHECK(b.step != nullptr && b.item == 0);
    }
    // The step that refused it (sendto.request step= status=).
    {
        const fw::PushBuild rel = fw::buildPush(user, {std::wstring(L"relative.txt")});
        CHECK(rel.step && std::string(rel.step) == "path");
        const fw::PushBuild gone = fw::buildPush(user, {gRoot + L"\\push.txt", gRoot + L"\\nope.txt"});
        CHECK(gone.step && std::string(gone.step) == "open" && gone.item == 1 && gone.status == fsw::kNameNotFound);
        CHECK(gone.files.empty());
    }
    CHECK(fw::pipeReply(jf::PushReply::Ok) == jl::sendto::Reply::Started);
    CHECK(fw::pipeReply(jf::PushReply::NotConnected) == jl::sendto::Reply::NotConnected);
    CHECK(!fw::hostPipeName().empty() && fw::hostPipeName().find(L"\\\\.\\pipe\\JerisLinkHost.SendTo.") == 0);
}

// ---------------------------------------------------------------- the user's rights (Pepper r1)

bool gElevated = false;  // this test runs elevated (the host does)

bool processElevated() {
    HANDLE t = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    TOKEN_ELEVATION e{};
    DWORD got = 0;
    const bool ok = GetTokenInformation(t, TokenElevation, &e, sizeof(e), &got) && e.TokenIsElevated;
    CloseHandle(t);
    return ok;
}

std::wstring sidText(PSID sid) {
    LPWSTR text = nullptr;
    if (!sid || !ConvertSidToStringSidW(sid, &text) || !text) return {};
    std::wstring s = text;
    LocalFree(text);
    return s;
}

std::wstring processUserSid() {
    HANDLE t = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return {};
    std::vector<uint8_t> buf(512);
    DWORD got = 0;
    std::wstring s;
    if (GetTokenInformation(t, TokenUser, buf.data(), DWORD(buf.size()), &got))
        s = sidText(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid);
    CloseHandle(t);
    return s;
}

// This process's elevation type and whether it is the built-in
// Administrator (RID 500).
const char* processElevationType() {
    HANDLE t = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return "unknown";
    TOKEN_ELEVATION_TYPE type = TokenElevationTypeDefault;
    DWORD got = 0;
    const bool ok = GetTokenInformation(t, TokenElevationType, &type, sizeof(type), &got);
    CloseHandle(t);
    if (!ok) return "unknown";
    return type == TokenElevationTypeFull ? "full" : type == TokenElevationTypeLimited ? "limited" : "default";
}

bool processIsRid500() {
    const std::wstring sid = processUserSid();
    const size_t cut = sid.find_last_of(L'-');
    return cut != std::wstring::npos && sid.substr(cut + 1) == L"500";
}

// The host process's own token, as r1 and r2 used it when there was no
// linked token (the built-in Administrator, UAC off). Never the host's: it
// only shows what the user context refuses.
class ProcessContext final : public jlh::UserContext {
public:
    const char* name() const override { return "process"; }
    bool run(const std::function<void()>& f) override {
        f();
        return true;
    }
    std::wstring knownFolder(const KNOWNFOLDERID&) override { return {}; }
    bool may(HANDLE, ACCESS_MASK) override { return true; }
    bool isUser(PSID) override { return false; }
    std::wstring userSid() override { return {}; }
};

// A folder or file made with the security descriptor `sddl`.
bool makeDirSddl(const std::wstring& path, const std::wstring& sddl) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) return false;
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    const BOOL ok = CreateDirectoryW(path.c_str(), &sa);
    LocalFree(sd);
    return ok != FALSE;
}

bool makeFileSddl(const std::wstring& path, const std::wstring& sddl, const std::string& content) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) return false;
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    LocalFree(sd);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wrote = 0;
    const bool ok = WriteFile(h, content.data(), DWORD(content.size()), &wrote, nullptr) && wrote == content.size();
    CloseHandle(h);
    return ok;
}

std::wstring ownerOf(const std::wstring& path) {
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr,
                              nullptr, &sd) != ERROR_SUCCESS)
        return {};
    std::wstring s = sidText(owner);
    LocalFree(sd);
    return s;
}

// Names in a folder ("." and ".." left out), by path.
std::vector<std::wstring> namesIn(const std::wstring& folder) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd{};
    HANDLE f = FindFirstFileW((folder + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return out;
    do {
        const std::wstring n = fd.cFileName;
        if (n != L"." && n != L"..") out.push_back(n);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return out;
}

std::wstring startingWith(const std::vector<std::wstring>& names, const std::wstring& prefix) {
    for (const auto& n : names)
        if (n.rfind(prefix, 0) == 0) return n;
    return {};
}

bool logHas(const std::vector<std::string>& log, const std::string& part) {
    for (const auto& l : log)
        if (l.find(part) != std::string::npos) return true;
    return false;
}

void printLog(const std::vector<std::string>& log) {
    for (const auto& l : log) std::printf("    log: %s\n", l.c_str());
}

int64_t systemUnixNow() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return fsw::unixTime((int64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
}

// A config with the clipboard and Explorer injected.
fw::DiskConfig quietConfig(const std::wstring& incoming, const std::wstring& sendFolder) {
    fw::DiskConfig c;
    c.incoming = incoming;
    c.sendFolder = sendFolder;
    c.setClipboardFiles = [](const std::vector<std::wstring>&) { return DWORD(77); };
    c.openFolder = [](const std::wstring&) {};
    c.shellCheck = shellFit;
    c.ledgerKey = testKey(0x42);
    return c;
}

// The kinds the host's context may be: never the host's own token.
bool userKind(jlh::SelfContext& c) {
    const std::string k = c.tokenKind();
    return k == "filtered" || k == "linked";
}

// r3 Point 1: the context the host uses is never the host's own token. With
// no linked token (the built-in Administrator, UAC off, not elevated) it is
// made from the host's token ("filtered"); inside run() the thread's token
// is no administrator, Medium at most, with no privilege but
// SeChangeNotifyPrivilege enabled.
void testContextToken() {
    jlh::SelfContext user;
    const std::string kind = user.tokenKind();
    const char* type = processElevationType();
    std::printf("  (process: elevated=%d elevation_type=%s rid500=%d; user context token=%s%s%s)\n", int(gElevated),
                type, int(processIsRid500()), kind.c_str(), user.failure().empty() ? "" : " failed=",
                user.failure().c_str());
    CHECK(kind == (std::string(type) == "full" ? "linked" : "filtered"));
    bool admin = true, read = false;
    DWORD level = 0xFFFFFFFF, others = 0xFFFFFFFF;
    CHECK(user.run([&] {
        HANDLE t = nullptr;
        if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &t)) return;
        uint8_t adminsBuf[SECURITY_MAX_SID_SIZE];
        DWORD n = sizeof(adminsBuf);
        BOOL member = TRUE;
        if (CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, adminsBuf, &n) &&
            CheckTokenMembership(nullptr, adminsBuf, &member))
            admin = member != FALSE;
        std::vector<uint8_t> il(256), pv(4096);
        DWORD got = 0;
        if (GetTokenInformation(t, TokenIntegrityLevel, il.data(), DWORD(il.size()), &got)) {
            PSID s = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(il.data())->Label.Sid;
            level = *GetSidSubAuthority(s, *GetSidSubAuthorityCount(s) - 1);
        }
        if (GetTokenInformation(t, TokenPrivileges, pv.data(), DWORD(pv.size()), &got)) {
            const auto* p = reinterpret_cast<const TOKEN_PRIVILEGES*>(pv.data());
            LUID change{};
            LookupPrivilegeValueW(nullptr, SE_CHANGE_NOTIFY_NAME, &change);
            others = 0;
            for (DWORD i = 0; i < p->PrivilegeCount; ++i) {
                const LUID& l = p->Privileges[i].Luid;
                if ((p->Privileges[i].Attributes & SE_PRIVILEGE_ENABLED) &&
                    !(l.LowPart == change.LowPart && l.HighPart == change.HighPart))
                    ++others;
            }
        }
        read = true;
        CloseHandle(t);
    }));
    std::printf("  (inside the user context: administrator=%d integrity=0x%lx other_enabled_privileges=%lu)\n",
                int(admin), (unsigned long)level, (unsigned long)others);
    CHECK(read && !admin && level <= SECURITY_MANDATORY_MEDIUM_RID && others == 0);
}

// Point 2: every file action of an upload runs with the user's rights,
// below the folder it starts from too.
void testUserRights() {
    jlh::SelfContext user;
    CHECK(userKind(user));
    if (!userKind(user)) return;
    const std::wstring sid = processUserSid();
    CHECK(!sid.empty());
    std::vector<std::string> log;
    const auto logTo = [&log](const std::string& s) { log.push_back(s); };

    // A send folder the user may write into, and in it a staging folder
    // only administrators may add to (the user may read it and set
    // attributes, so a run that is not elevated can still clean it up).
    const std::wstring ro = gRoot + L"\\ro";
    CHECK(CreateDirectoryW(ro.c_str(), nullptr));
    CHECK(makeDirSddl(ro + L"\\.jlstaging", L"D:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;0x1201a9;;;" + sid + L")"));
    const fw::DiskConfig roConfig = quietConfig(gRoot + L"\\inc", ro);
    {
        fw::Memory mem;
        fw::Disk disk(user, mem, roConfig, [] { return true; }, logTo);
        jf::UploadReceiver rx(disk, fw::sha256(), [] { return true; }, nullptr);
        const auto out = upload(rx, 201, wire::purpose::kSend, "u.txt", "user");
        const auto* r = find<wire::Reply>(out);
        CHECK(r && r->status == wire::status::kDenied);
        CHECK(!exists(ro + L"\\u.txt"));
        CHECK(namesIn(ro + L"\\.jlstaging").empty());
    }
    // The host's own elevated token writes there: what r1 and r2 did with no
    // linked token (win01's built-in Administrator).
    if (gElevated) {
        ProcessContext proc;
        fw::Memory mem;
        fw::Disk disk(proc, mem, roConfig, [] { return true; }, nullptr);
        jf::UploadReceiver rx(disk, fw::sha256(), [] { return true; }, nullptr);
        const auto out = upload(rx, 203, wire::purpose::kSend, "u.txt", "admin");
        const auto* res = find<wire::Result>(out);
        CHECK(res && res->status == wire::status::kOk);
        CHECK(readFileW(ro + L"\\u.txt") == std::optional<std::string>("admin"));
    } else {
        std::printf("  (elevated contrast skipped: not elevated)\n");
    }

    // What lands belongs to the user.
    const std::wstring mine = gRoot + L"\\send5";
    CHECK(CreateDirectoryW(mine.c_str(), nullptr));
    {
        fw::Memory mem;
        fw::Disk disk(user, mem, quietConfig(gRoot + L"\\inc", mine), [] { return true; }, logTo);
        jf::UploadReceiver rx(disk, fw::sha256(), [] { return true; }, nullptr);
        const auto out = upload(rx, 205, wire::purpose::kSend, "o.txt", "owned");
        const auto* res = find<wire::Result>(out);
        CHECK(res && res->status == wire::status::kOk);
        CHECK(readFileW(mine + L"\\o.txt") == std::optional<std::string>("owned"));
        const std::wstring owner = ownerOf(mine + L"\\o.txt");
        CHECK(owner == sid);
        if (owner != sid) std::printf("  (owner %ls, user %ls)\n", owner.c_str(), sid.c_str());
    }
}

// Point 3: staging is removed only through the handle it was made with, and
// at start only what the ledger lists that is still that very folder.
void testStagingLedger() {
    const std::wstring inc = gRoot + L"\\inc3";
    CHECK(CreateDirectoryW(inc.c_str(), nullptr));
    jlh::SelfContext user;
    int64_t clock = systemUnixNow();
    std::vector<std::string> log;
    const auto logTo = [&log](const std::string& s) { log.push_back(s); };
    fw::DiskConfig c = quietConfig(inc, gRoot + L"\\send");
    c.now = [&clock] { return clock; };
    const std::wstring ledgerFile = inc + L"\\" + fw::ledgerName(*c.ledgerKey);
    // A ledger's lines: all but its header.
    const auto bodyOf = [](const std::optional<std::string>& text) {
        const size_t cut = text ? text->find('\n') : std::string::npos;
        return cut == std::string::npos ? std::string() : text->substr(cut + 1);
    };
    fw::Memory first;
    fw::Disk d1(user, first, c, [] { return true; }, logTo);

    // A transfer in flight: nobody can rename its staging away (and put
    // another folder under the name); cancelled, it goes through its handle.
    {
        uint8_t status = 0;
        auto stg = d1.begin(301, wire::purpose::kPaste, {}, status);
        CHECK(stg != nullptr);
        const std::wstring s301 = startingWith(namesIn(inc), L"t301-");
        CHECK(!s301.empty());
        CHECK(!MoveFileW((inc + L"\\" + s301).c_str(), (gRoot + L"\\moved301").c_str()));
        CHECK(!exists(gRoot + L"\\moved301"));
        if (stg) stg->discard();
        CHECK(!exists(inc + L"\\" + s301));
    }
    // A paste kept for Explorer.
    {
        jf::UploadReceiver rx(d1, fw::sha256(), [] { return true; }, nullptr);
        const auto out = upload(rx, 303, wire::purpose::kPaste, "k.txt", "kept");
        const auto* res = find<wire::Result>(out);
        CHECK(res && res->status == wire::status::kOk);
    }
    const std::wstring kept = startingWith(namesIn(inc), L"t303-");
    CHECK(!kept.empty());
    fsw::Handle base = fsw::openRoot(inc);
    CHECK(bool(base));
    if (!base || kept.empty()) return;
    const auto made = [&](const std::wstring& name) {
        fsw::Handle h = fsw::dir(base.get(), name, fsw::Make::Create);
        fsw::FileId id;
        CHECK(h && fsw::fileIdOf(h.get(), id) && d1.record(base.get(), name, id));
        h.reset();
        CHECK(writeFileW(inc + L"\\" + name + L"\\x.txt", "x"));
    };
    // Made and recorded by this host, then left a day: swept.
    made(L"t1-100");
    // Recorded, then another folder put under the name: left alone.
    made(L"t2-200");
    CHECK(MoveFileW((inc + L"\\t2-200").c_str(), (inc + L"\\t2-200-old").c_str()));
    CHECK(CreateDirectoryW((inc + L"\\t2-200").c_str(), nullptr));
    CHECK(writeFileW(inc + L"\\t2-200\\mine.txt", "mine"));
    // Recorded, then a junction under the name: left alone, its target too.
    made(L"t3-300");
    CHECK(MoveFileW((inc + L"\\t3-300").c_str(), (inc + L"\\t3-300-old").c_str()));
    CHECK(CreateDirectoryW((gRoot + L"\\real3").c_str(), nullptr));
    CHECK(writeFileW(gRoot + L"\\real3\\r.txt", "r"));
    CHECK(makeJunction(inc + L"\\t3-300", gRoot + L"\\real3"));
    // Never recorded, named and dated like old staging: left alone (r1
    // removed it by name and age).
    CHECK(CreateDirectoryW((inc + L"\\t99-1").c_str(), nullptr));
    CHECK(writeFileW(inc + L"\\t99-1\\d.txt", "d"));
    {
        HANDLE h = CreateFileW((inc + L"\\t99-1").c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        if (h != INVALID_HANDLE_VALUE) {
            const int64_t t = fsw::fileTime(systemUnixNow() - 3 * 86400);
            FILETIME ft{DWORD(t & 0xFFFFFFFF), DWORD(t >> 32)};
            CHECK(SetFileTime(h, &ft, &ft, &ft));
            CloseHandle(h);
        }
    }
    // An edited ledger: lines naming paths or streams are never used; a
    // line naming the decoy with an id it does not have is dropped.
    {
        HANDLE h = CreateFileW(ledgerFile.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        if (h != INVALID_HANDLE_VALUE) {
            const std::string bad =
                "..\t0000000000000000\t00000000000000000000000000000000\t0\n"
                "t99-1\\..\\..\t0000000000000000\t00000000000000000000000000000000\t0\n"
                "t99-1:s\t0000000000000000\t00000000000000000000000000000000\t0\n"
                "t99-1\t0000000000000000\t00000000000000000000000000000000\t0\n";
            DWORD wrote = 0;
            CHECK(WriteFile(h, bad.data(), DWORD(bad.size()), &wrote, nullptr) && wrote == bad.size());
            CloseHandle(h);
        }
    }
    // r3: a line is used only when the host signed it, for this ledger, with
    // its key. Each folder below is real, at its name with the very id its
    // line gives, and two days old by its line: all would go if the line
    // were taken.
    const auto idOf = [](const std::wstring& path) {
        fsw::FileId id;
        fsw::Handle h = fsw::openRoot(path);
        CHECK(h && fsw::fileIdOf(h.get(), id));
        return id;
    };
    const auto idText = [](const fsw::FileId& id) {
        char t[64];
        std::snprintf(t, sizeof(t), "%016llx\t", (unsigned long long)id.volume);
        std::string s = t;
        for (int i = 0; i < 16; ++i) {
            std::snprintf(t, sizeof(t), "%02x", id.id[i]);
            s += t;
        }
        return s;
    };
    const auto appendLedger = [&](const std::string& text) {
        HANDLE h = CreateFileW(ledgerFile.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD wrote = 0;
        CHECK(WriteFile(h, text.data(), DWORD(text.size()), &wrote, nullptr) && wrote == text.size());
        CloseHandle(h);
    };
    {
        // Written by a user program with the right id: once with a made-up
        // mac, once in r2's format (no mac).
        CHECK(CreateDirectoryW((inc + L"\\t4-400").c_str(), nullptr));
        CHECK(writeFileW(inc + L"\\t4-400\\x.txt", "x"));
        const std::string line = "t4-400\t" + idText(idOf(inc + L"\\t4-400")) + "\t" + std::to_string(clock);
        appendLedger(line + "\t" + std::string(64, '0') + "\n" + line + "\n");
    }
    {
        // Signed, but with another key (another machine's or run's).
        fw::DiskConfig other = c;
        other.ledgerKey = fw::LedgerKey{};
        other.ledgerKey->bytes.fill(0x5a);
        other.ledgerKey->source = "machine";
        fw::Memory mem;
        fw::Disk dOther(user, mem, other, [] { return true; }, nullptr);
        fsw::Handle h = fsw::dir(base.get(), L"t6-600", fsw::Make::Create);
        fsw::FileId id;
        CHECK(h && fsw::fileIdOf(h.get(), id) && dOther.record(base.get(), L"t6-600", id));
        h.reset();
        CHECK(writeFileW(inc + L"\\t6-600\\x.txt", "x"));
        // That key keeps a ledger of its own here; its line copied into
        // this one.
        const std::wstring otherFile = inc + L"\\" + fw::ledgerName(*other.ledgerKey);
        CHECK(otherFile != ledgerFile);
        const std::string line6 = bodyOf(readFileW(otherFile));
        CHECK(line6.find("t6-600\t") == 0);
        appendLedger(line6);
    }
    {
        // Signed by this host with its key, for another ledger: the line
        // and its folder moved here from there.
        const std::wstring inc6 = gRoot + L"\\inc6";
        CHECK(CreateDirectoryW(inc6.c_str(), nullptr));
        fsw::Handle base6 = fsw::openRoot(inc6);
        fsw::Handle h = base6 ? fsw::dir(base6.get(), L"t5-500", fsw::Make::Create) : fsw::Handle();
        fsw::FileId id;
        CHECK(h && fsw::fileIdOf(h.get(), id) && d1.record(base6.get(), L"t5-500", id));
        h.reset();
        CHECK(writeFileW(inc6 + L"\\t5-500\\x.txt", "x"));
        CHECK(MoveFileW((inc6 + L"\\t5-500").c_str(), (inc + L"\\t5-500").c_str()));
        CHECK(idOf(inc + L"\\t5-500").volume == id.volume);
        const std::string there = bodyOf(readFileW(inc6 + L"\\" + fw::ledgerName(*c.ledgerKey)));
        CHECK(there.find("t5-500\t") == 0);
        appendLedger(there);
    }

    // Two days later, the next run (the sweep runs once per run).
    clock += 2 * 86400;
    log.clear();
    {
        fw::Memory second;
        fw::Disk d2(user, second, c, [] { return true; }, logTo);
        CHECK(d2.freeBytes(wire::purpose::kPaste).has_value());
    }
    printLog(log);
    CHECK(!exists(inc + L"\\t1-100"));
    CHECK(readFileW(inc + L"\\t2-200\\mine.txt") == std::optional<std::string>("mine"));
    CHECK(exists(inc + L"\\t2-200-old\\x.txt"));
    {
        fsw::Handle j = fsw::openName(base.get(), L"t3-300", FILE_READ_ATTRIBUTES);
        CHECK(j && fsw::isReparse(j.get()));
    }
    CHECK(readFileW(gRoot + L"\\real3\\r.txt") == std::optional<std::string>("r"));
    CHECK(exists(inc + L"\\t3-300-old\\x.txt"));
    CHECK(exists(inc + L"\\t99-1\\d.txt"));
    CHECK(exists(inc + L"\\" + kept + L"\\files\\k.txt"));   // held by the first run
    CHECK(exists(inc + L"\\t4-400\\x.txt"));
    CHECK(exists(inc + L"\\t5-500\\x.txt"));
    CHECK(exists(inc + L"\\t6-600\\x.txt"));
    // t1-100 removed; t301 (gone), t2-200 (another folder) and t3-300 (a
    // link) dropped; the lines of t99-1, t4-400 (twice), t5-500 and t6-600
    // do not verify and are dropped unopened.
    CHECK(logHas(log, "file.stage=swept where=incoming removed=1 dropped=3 unverified=5 failed=0"));
    const auto ledger = readFileW(ledgerFile);
    CHECK(ledger && ledger->find(fsw::narrow(kept)) != std::string::npos);
    // Rewritten after its header, which stays: the file's own id, signed.
    {
        const auto selfId = fileIdAt(ledgerFile);
        CHECK(selfId.has_value());
        if (selfId) CHECK(ledger && ledger->rfind("jlledger2\t" + idText(*selfId) + "\t", 0) == 0 && ledger->find('\n') == 124);
    }
    CHECK(ledger && ledger->find("t1-100") == std::string::npos && ledger->find("t2-200") == std::string::npos &&
          ledger->find("t3-300") == std::string::npos && ledger->find("t99-1") == std::string::npos &&
          ledger->find("t4-400") == std::string::npos && ledger->find("t5-500") == std::string::npos &&
          ledger->find("t6-600") == std::string::npos && ledger->find("..") == std::string::npos);

    // Once the first run has let go of its paste (as a host that quit), a
    // later run sweeps it.
    first.keepPaste(fsw::Handle()).reset();
    log.clear();
    {
        fw::Memory third;
        fw::Disk d3(user, third, c, [] { return true; }, logTo);
        CHECK(d3.freeBytes(wire::purpose::kPaste).has_value());
    }
    printLog(log);
    CHECK(!exists(inc + L"\\" + kept));
    CHECK(logHas(log, "file.stage=swept where=incoming removed=1 dropped=0 unverified=0 failed=0"));
    CHECK(exists(inc + L"\\t99-1\\d.txt"));
    CHECK(exists(inc + L"\\t4-400\\x.txt") && exists(inc + L"\\t5-500\\x.txt") && exists(inc + L"\\t6-600\\x.txt"));

    // Removal runs with the user's rights: a folder only administrators may
    // delete, put inside a cancelled staging, stays.
    if (gElevated && userKind(user)) {
        const std::wstring inc5 = gRoot + L"\\inc5";
        CHECK(CreateDirectoryW(inc5.c_str(), nullptr));
        fw::Memory mem;
        log.clear();
        fw::Disk d4(user, mem, quietConfig(inc5, gRoot + L"\\send"), [] { return true; }, logTo);
        uint8_t status = 0;
        auto stg = d4.begin(311, wire::purpose::kPaste, {}, status);
        CHECK(stg != nullptr);
        const std::wstring s311 = startingWith(namesIn(inc5), L"t311-");
        CHECK(!s311.empty());
        const std::wstring adm = inc5 + L"\\" + s311 + L"\\files\\adm";
        CHECK(makeDirSddl(adm, L"D:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)"));
        CHECK(writeFileW(adm + L"\\a.txt", "admin"));
        if (stg) stg->discard();
        printLog(log);
        CHECK(exists(adm + L"\\a.txt"));
        CHECK(logHas(log, "file.stage=cleanup_failed transfer=311"));
    } else {
        std::printf("  (user-rights removal skipped: elevated=%d)\n", int(gElevated));
    }
}

// r3 Point 2: the ledger key. Elevated, it is the machine's, kept in HKLM
// where the user context cannot open it at all; not elevated it is this
// run's own.
void testLedgerKey() {
    jlh::SelfContext user;
    const fw::LedgerKey& key = fw::ledgerKey(user);
    std::printf("  (ledger key source=%s%s%s)\n", key.source.c_str(), key.why.empty() ? "" : " why=", key.why.c_str());
    CHECK(&fw::ledgerKey(user) == &key);   // one key for the run
    if (!gElevated) {
        CHECK(key.source == "run");
        return;
    }
    CHECK(key.source == "machine");
    if (key.source != "machine") return;
    const wchar_t* path = L"SOFTWARE\\JerisLinkHost\\Ledger";
    LSTATUS asUser = ERROR_SUCCESS;
    CHECK(user.run([&] {
        HKEY u = nullptr;
        asUser = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, MAXIMUM_ALLOWED, &u);
        if (u) RegCloseKey(u);
    }));
    CHECK(asUser == ERROR_ACCESS_DENIED);
    HKEY h = nullptr;
    CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_QUERY_VALUE, &h) == ERROR_SUCCESS);
    if (!h) return;
    uint8_t stored[32] = {};
    DWORD type = 0, size = sizeof(stored);
    CHECK(RegQueryValueExW(h, L"Key", nullptr, &type, stored, &size) == ERROR_SUCCESS && type == REG_BINARY &&
          size == sizeof(stored) && std::memcmp(stored, key.bytes.data(), sizeof(stored)) == 0);
    SecureZeroMemory(stored, sizeof(stored));
    RegCloseKey(h);
}

// r3 Point 2: a ledger that is a second name of another file (a hard link)
// is neither read nor written, and nothing is staged without it.
void testLedgerLink() {
    const std::wstring inc7 = gRoot + L"\\inc7";
    CHECK(CreateDirectoryW(inc7.c_str(), nullptr));
    CHECK(writeFileW(gRoot + L"\\target7.txt", "target"));
    const fw::DiskConfig c = quietConfig(inc7, gRoot + L"\\send");
    CHECK(CreateHardLinkW((inc7 + L"\\" + fw::ledgerName(*c.ledgerKey)).c_str(), (gRoot + L"\\target7.txt").c_str(),
                          nullptr));
    jlh::SelfContext user;
    std::vector<std::string> log;
    fw::Memory mem;
    fw::Disk d(user, mem, c, [] { return true; }, [&log](const std::string& s) { log.push_back(s); });
    CHECK(d.freeBytes(wire::purpose::kPaste).has_value());
    uint8_t status = 0;
    auto stg = d.begin(701, wire::purpose::kPaste, {}, status);
    CHECK(stg == nullptr);
    printLog(log);
    CHECK(logHas(log, "file.ledger=refused where=incoming reason=links"));
    CHECK(logHas(log, "file.ledger=refused reason=links"));
    CHECK(readFileW(gRoot + L"\\target7.txt") == std::optional<std::string>("target"));
    CHECK(startingWith(namesIn(inc7), L"t701-").empty());
}

// r4 Point 1: the ledger is used only while it is the very file the host
// made for this folder: its header gives the file's own volume and file id,
// signed with the key for this folder. Any other file under its name (a
// plain one, a byte copy of the real one, another folder's real ledger
// moved here, a folder) is never written, truncated or read past the
// header: it keeps every byte, and nothing is staged while it is there.
void testLedgerIdentity() {
    const std::wstring inc = gRoot + L"\\inc8", other = gRoot + L"\\inc8b";
    CHECK(CreateDirectoryW(inc.c_str(), nullptr) && CreateDirectoryW(other.c_str(), nullptr));
    jlh::SelfContext user;
    int64_t clock = systemUnixNow();
    std::vector<std::string> log;
    const auto logTo = [&log](const std::string& s) { log.push_back(s); };
    fw::DiskConfig c = quietConfig(inc, gRoot + L"\\send");
    c.now = [&clock] { return clock; };
    const std::wstring name = fw::ledgerName(*c.ledgerKey);
    const std::wstring ledgerFile = inc + L"\\" + name;
    // Named from the key: ".jlledger-" and 16 hex digits; another key,
    // another name; no key, no name.
    CHECK(name.size() == 26 && name.rfind(L".jlledger-", 0) == 0 &&
          name.find_first_not_of(L"0123456789abcdef", 10) == std::wstring::npos);
    CHECK(fw::ledgerName(testKey(0x5a)) != name && fw::ledgerName(testKey(0x5a)).size() == 26);
    {
        fw::LedgerKey none;
        none.source = "none";
        CHECK(fw::ledgerName(none).empty());
    }
    fsw::Handle base = fsw::openRoot(inc), base2 = fsw::openRoot(other);
    CHECK(base && base2);
    if (!base || !base2) return;
    {
        fw::Memory mem;
        fw::Disk d(user, mem, c, [] { return true; }, nullptr);
        const auto made = [&](HANDLE b, const std::wstring& dir, const std::wstring& n) {
            fsw::Handle h = fsw::dir(b, n, fsw::Make::Create);
            fsw::FileId id;
            CHECK(h && fsw::fileIdOf(h.get(), id) && d.record(b, n, id));
            h.reset();
            CHECK(writeFileW(dir + L"\\" + n + L"\\x.txt", "x"));
        };
        made(base.get(), inc, L"t1-100");
        made(base2.get(), other, L"t2-200");   // the other folder's ledger, same key
    }
    const auto real = readFileW(ledgerFile);
    CHECK(real && real->size() > 125 && real->find("t1-100\t") == 125);
    if (!real) return;
    // Made under a temporary name and renamed: hidden, nothing left behind.
    const DWORD attrs = GetFileAttributesW(ledgerFile.c_str());
    CHECK(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_HIDDEN));
    for (const auto& n : namesIn(inc)) CHECK(n.find(L".new-") == std::wstring::npos);
    for (const auto& n : namesIn(other)) CHECK(n.find(L".new-") == std::wstring::npos);
    // The real one is kept aside under another name (a rename keeps its id).
    const std::wstring aside = inc + L"\\ledger-aside";
    CHECK(MoveFileW(ledgerFile.c_str(), aside.c_str()));

    // A run two days later with `what` under the ledger's name: refused by
    // the sweep and by record; the file is the same file with the same bytes.
    const auto refusedWith = [&](const char* what, const char* reason) {
        std::printf("  (ledger replaced by %s)\n", what);
        const auto bytesBefore = readFileW(ledgerFile);
        const auto idBefore = fileIdAt(ledgerFile);
        CHECK(idBefore.has_value());
        clock += 2 * 86400;
        log.clear();
        {
            fw::Memory mem;
            fw::Disk d(user, mem, c, [] { return true; }, logTo);
            CHECK(d.freeBytes(wire::purpose::kPaste).has_value());
            uint8_t status = 0;
            auto stg = d.begin(801, wire::purpose::kPaste, {}, status);
            CHECK(stg == nullptr);
            if (stg) stg->discard();
        }
        printLog(log);
        CHECK(logHas(log, std::string("file.ledger=refused where=incoming reason=") + reason));
        CHECK(logHas(log, std::string("file.ledger=refused reason=") + reason));
        CHECK(logHas(log, "file.ledger=failed transfer=801"));
        CHECK(!logHas(log, "file.stage=swept"));
        CHECK(readFileW(ledgerFile) == bytesBefore);
        const auto idAfter = fileIdAt(ledgerFile);
        CHECK(idBefore && idAfter && fsw::sameId(*idAfter, idBefore->volume, idBefore->id));
        CHECK(exists(inc + L"\\t1-100\\x.txt"));
        CHECK(startingWith(namesIn(inc), L"t801-").empty());
        for (const auto& n : namesIn(inc)) CHECK(n.find(L".new-") == std::wstring::npos);
    };
    // A plain file holding the real ledger's lines (each signed for this
    // folder): were it read past its first line, t1-100 would go.
    const std::string plain = "a file of the user's own\n" + real->substr(125);
    CHECK(writeFileW(ledgerFile, plain));
    refusedWith("a plain file", "other_file");
    CHECK(readFileW(ledgerFile) == std::optional<std::string>(plain));
    CHECK(MoveFileW(ledgerFile.c_str(), (inc + L"\\replaced-plain").c_str()));
    // A byte copy of the real one: the same header, but another file.
    CHECK(CopyFileW(aside.c_str(), ledgerFile.c_str(), TRUE));
    refusedWith("a byte copy", "other_file");
    CHECK(readFileW(ledgerFile) == real);
    CHECK(MoveFileW(ledgerFile.c_str(), (inc + L"\\replaced-copy").c_str()));
    // The other folder's real ledger, moved here (same key, same file id,
    // made for that folder).
    const std::wstring otherFile = other + L"\\" + name;
    const auto otherBytes = readFileW(otherFile);
    CHECK(otherBytes && otherBytes->find("t2-200\t") == 125);
    CHECK(MoveFileW(otherFile.c_str(), ledgerFile.c_str()));
    refusedWith("another folder's ledger", "other_file");
    CHECK(readFileW(ledgerFile) == otherBytes);
    CHECK(MoveFileW(ledgerFile.c_str(), otherFile.c_str()));
    // A folder under the name.
    CHECK(CreateDirectoryW(ledgerFile.c_str(), nullptr));
    CHECK(writeFileW(ledgerFile + L"\\in.txt", "in"));
    clock += 2 * 86400;
    log.clear();
    {
        fw::Memory mem;
        fw::Disk d(user, mem, c, [] { return true; }, logTo);
        CHECK(d.freeBytes(wire::purpose::kPaste).has_value());
        uint8_t status = 0;
        auto stg = d.begin(802, wire::purpose::kPaste, {}, status);
        CHECK(stg == nullptr);
        if (stg) stg->discard();
    }
    printLog(log);
    CHECK(logHas(log, "file.ledger=refused where=incoming reason=folder"));
    CHECK(logHas(log, "file.ledger=refused reason=folder"));
    CHECK(readFileW(ledgerFile + L"\\in.txt") == std::optional<std::string>("in"));
    CHECK(MoveFileW(ledgerFile.c_str(), (inc + L"\\replaced-folder").c_str()));

    // The real ledger back under its name: it is the host's again, and the
    // old line is swept.
    CHECK(MoveFileW(aside.c_str(), ledgerFile.c_str()));
    clock += 2 * 86400;
    log.clear();
    {
        fw::Memory mem;
        fw::Disk d(user, mem, c, [] { return true; }, logTo);
        CHECK(d.freeBytes(wire::purpose::kPaste).has_value());
        uint8_t status = 0;
        auto stg = d.begin(803, wire::purpose::kPaste, {}, status);
        CHECK(stg != nullptr);
        if (stg) stg->discard();
    }
    printLog(log);
    CHECK(logHas(log, "file.stage=swept where=incoming removed=1 dropped=0 unverified=0 failed=0"));
    CHECK(!exists(inc + L"\\t1-100"));
    CHECK(!logHas(log, "file.ledger=refused") && !logHas(log, "file.ledger=failed"));
    // The other folder's ledger, back in its folder, is that folder's again.
    log.clear();
    {
        fw::Memory mem;
        fw::Disk d(user, mem, quietConfig(other, gRoot + L"\\send"), [] { return true; }, logTo);
        uint8_t status = 0;
        auto stg = d.begin(804, wire::purpose::kPaste, {}, status);
        CHECK(stg != nullptr);
        if (stg) stg->discard();
    }
    printLog(log);
    CHECK(!logHas(log, "file.ledger=refused") && !logHas(log, "file.ledger=failed"));
    // What was put under the name, renamed away, is as it was put.
    CHECK(readFileW(inc + L"\\replaced-plain") == std::optional<std::string>(plain));
    CHECK(readFileW(inc + L"\\replaced-copy") == real);
}

// r4 Point 2: while the key is this run's own (the machine key cannot be
// used), the machine key's ledger is left exactly as it is: not read,
// dropped from, rewritten or made, and no ledger of the run key's own is
// made. Staging still works (removed through its handle). Once the machine
// key is back, what it recorded is swept. Without any key nothing is staged.
void testLedgerRunKey() {
    const std::wstring inc = gRoot + L"\\inc9";
    CHECK(CreateDirectoryW(inc.c_str(), nullptr));
    jlh::SelfContext user;
    int64_t clock = systemUnixNow();
    std::vector<std::string> log;
    const auto logTo = [&log](const std::string& s) { log.push_back(s); };
    fw::DiskConfig m = quietConfig(inc, gRoot + L"\\send");
    m.now = [&clock] { return clock; };
    const std::wstring ledgerFile = inc + L"\\" + fw::ledgerName(*m.ledgerKey);
    fsw::Handle base = fsw::openRoot(inc);
    CHECK(bool(base));
    if (!base) return;
    {
        fw::Memory mem;
        fw::Disk d(user, mem, m, [] { return true; }, nullptr);
        fsw::Handle h = fsw::dir(base.get(), L"t1-100", fsw::Make::Create);
        fsw::FileId id;
        CHECK(h && fsw::fileIdOf(h.get(), id) && d.record(base.get(), L"t1-100", id));
        h.reset();
        CHECK(writeFileW(inc + L"\\t1-100\\x.txt", "x"));
    }
    const auto before = readFileW(ledgerFile);
    const auto beforeId = fileIdAt(ledgerFile);
    CHECK(before && before->find("t1-100\t") == 125 && beforeId.has_value());
    // Runs two days later with a key of their own: the run key, and none.
    fw::DiskConfig r = m;
    r.ledgerKey = testKey(0x77);
    r.ledgerKey->source = "run";
    fw::DiskConfig n = m;
    n.ledgerKey = fw::LedgerKey{};
    n.ledgerKey->source = "none";
    n.ledgerKey->why = "test";
    clock += 2 * 86400;
    for (const fw::DiskConfig* cfg : {&r, &n}) {
        const bool run = cfg == &r;
        std::printf("  (ledger key source=%s)\n", cfg->ledgerKey->source.c_str());
        log.clear();
        {
            fw::Memory mem;
            fw::Disk d(user, mem, *cfg, [] { return true; }, logTo);
            CHECK(d.freeBytes(wire::purpose::kPaste).has_value());
            uint8_t status = 0;
            auto stg = d.begin(run ? 901 : 902, wire::purpose::kPaste, {}, status);
            CHECK(run == (stg != nullptr));
            if (run) CHECK(!startingWith(namesIn(inc), L"t901-").empty());
            if (stg) stg->discard();
        }
        printLog(log);
        CHECK(logHas(log, run ? "file.ledger=kept where=incoming reason=run_key"
                              : "file.ledger=kept where=incoming reason=none_key"));
        if (!run) CHECK(logHas(log, "file.ledger=refused reason=no_key"));
        CHECK(!logHas(log, "file.stage=swept"));
        CHECK(readFileW(ledgerFile) == before);
        const auto id = fileIdAt(ledgerFile);
        CHECK(id && beforeId && fsw::sameId(*id, beforeId->volume, beforeId->id));
        CHECK(!exists(inc + L"\\" + fw::ledgerName(testKey(0x77))));
        CHECK(exists(inc + L"\\t1-100\\x.txt"));
        CHECK(startingWith(namesIn(inc), L"t901-").empty() && startingWith(namesIn(inc), L"t902-").empty());
        for (const auto& f : namesIn(inc)) CHECK(f.find(L".new-") == std::wstring::npos);
    }
    // The machine key back.
    log.clear();
    {
        fw::Memory mem;
        fw::Disk d(user, mem, m, [] { return true; }, logTo);
        CHECK(d.freeBytes(wire::purpose::kPaste).has_value());
    }
    printLog(log);
    CHECK(logHas(log, "file.stage=swept where=incoming removed=1 dropped=0 unverified=0 failed=0"));
    CHECK(!exists(inc + L"\\t1-100"));
}

// The trust verdict for the security descriptor `sddl`.
const char* trustOfSddl(const wchar_t* sddl) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr)) {
        std::printf("  bad sddl %ls\n", sddl);
        return "bad_sddl";
    }
    const char* v = fw::ledgerKeyTrust(sd);
    LocalFree(sd);
    return v;
}

bool sameVerdict(const char* got, const char* want) {
    return got == want || (got && want && std::strcmp(got, want) == 0);
}

const char* orOk(const char* v) { return v ? v : "ok"; }

// A registry key made with `sddl` (the value Key left out).
bool makeKeySddl(const std::wstring& path, const std::wstring& sddl) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) return false;
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HKEY h = nullptr;
    DWORD disposition = 0;
    const LSTATUS made = RegCreateKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
                                         KEY_READ, &sa, &h, &disposition);
    LocalFree(sd);
    if (h) RegCloseKey(h);
    return made == ERROR_SUCCESS && disposition == REG_CREATED_NEW_KEY;
}

// The value Key of HKLM\`path`: its bytes, or the error.
std::optional<std::vector<uint8_t>> keyValue(const std::wstring& path, LSTATUS& error) {
    HKEY h = nullptr;
    error = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_QUERY_VALUE, &h);
    if (error != ERROR_SUCCESS) return std::nullopt;
    std::vector<uint8_t> v(64);
    DWORD type = 0, size = DWORD(v.size());
    error = RegQueryValueExW(h, L"Key", nullptr, &type, v.data(), &size);
    RegCloseKey(h);
    if (error != ERROR_SUCCESS) return std::nullopt;
    v.resize(size);
    return v;
}

// r4 Point 2: the machine key is used only while its owner is
// Administrators or SYSTEM and its DACL allows nobody else, not merely while
// the user context cannot open it. Otherwise the key is this run's own
// (why=untrusted_owner / untrusted_dacl) and nothing is written to it.
void testLedgerKeyTrust() {
    struct Case {
        const wchar_t* sddl;
        const char* want;
    };
    const Case cases[] = {
        {L"O:BAG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)", nullptr},
        {L"O:SYG:SYD:P(A;;KA;;;SY)", nullptr},
        {L"O:BAD:P(A;;KA;;;SY)(A;;KA;;;BA)", nullptr},
        {L"O:BAG:BAD:P(D;;KA;;;WD)(A;;KA;;;BA)(A;;KA;;;SY)", nullptr},
        {L"O:BUG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)", "untrusted_owner"},
        {L"O:S-1-5-21-1-2-3-500G:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)", "untrusted_owner"},
        {L"O:WDG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)", "untrusted_owner"},
        {L"G:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)", "untrusted_owner"},
        {L"O:BAG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)(A;;KR;;;BU)", "untrusted_dacl"},
        {L"O:BAG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)(A;;KR;;;IU)", "untrusted_dacl"},
        {L"O:BAG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)(A;;0x1;;;S-1-5-21-1-2-3-1001)", "untrusted_dacl"},
        {L"O:BAG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)(A;;WD;;;CO)", "untrusted_dacl"},
        {L"O:BAG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)(A;CIIO;KA;;;BU)", "untrusted_dacl"},
        {L"O:BAG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)(A;;KR;;;WD)", "untrusted_dacl"},
        {L"O:BAG:BAD:NO_ACCESS_CONTROL", "untrusted_dacl"},
        {L"O:BAG:BA", "untrusted_dacl"},
    };
    for (const Case& t : cases) {
        const char* got = trustOfSddl(t.sddl);
        if (!sameVerdict(got, t.want)) std::printf("  FAIL trust %ls: %s, want %s\n", t.sddl, orOk(got), orOk(t.want));
        CHECK(sameVerdict(got, t.want));
    }
    CHECK(sameVerdict(fw::ledgerKeyTrust(nullptr), "untrusted_owner"));

    // Real keys, made by this (elevated) test under a scratch key of its own
    // and removed at the end.
    if (!gElevated) {
        std::printf("  (ledger key trust on real keys skipped: not elevated)\n");
        return;
    }
    jlh::SelfContext user;
    const std::wstring top = L"SOFTWARE\\JerisLinkHostTest", scratch = top + L"\\" + std::to_wstring(GetCurrentProcessId());
    const std::wstring me = processUserSid();
    CHECK(!me.empty());
    // Made by loadLedgerKey: the machine kind, the same key again next time.
    const fw::LedgerKey good = fw::loadLedgerKey(user, scratch + L"\\good");
    std::printf("  (good: source=%s why=%s)\n", good.source.c_str(), good.why.c_str());
    CHECK(good.source == "machine");
    const fw::LedgerKey again = fw::loadLedgerKey(user, scratch + L"\\good");
    CHECK(again.source == "machine" && again.bytes == good.bytes);
    // Not as the host makes it: run, and the value is not written.
    struct Bad {
        const wchar_t* leaf;
        std::wstring sddl;
        const char* why;
    };
    const Bad bad[] = {
        {L"users", L"O:BAG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)(A;;KR;;;BU)", "untrusted_dacl"},
        {L"world", L"O:BAG:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)(A;;0x1;;;WD)", "untrusted_dacl"},
        {L"owner", L"O:" + me + L"G:BAD:P(A;;KA;;;BA)(A;;KA;;;SY)", "untrusted_owner"},
    };
    for (const Bad& b : bad) {
        const std::wstring path = scratch + L"\\" + b.leaf;
        CHECK(makeKeySddl(path, b.sddl));
        const fw::LedgerKey k = fw::loadLedgerKey(user, path);
        std::printf("  (%ls: source=%s why=%s)\n", b.leaf, k.source.c_str(), k.why.c_str());
        CHECK(k.source == "run" && k.why == b.why);
        LSTATUS e = ERROR_SUCCESS;
        CHECK(!keyValue(path, e) && e == ERROR_FILE_NOT_FOUND);
    }
    // The machine key, then its DACL widened: run, and the value stays.
    {
        const std::wstring path = scratch + L"\\widened";
        const fw::LedgerKey first = fw::loadLedgerKey(user, path);
        CHECK(first.source == "machine");
        HKEY h = nullptr;
        CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, WRITE_DAC, &h) == ERROR_SUCCESS);
        PSECURITY_DESCRIPTOR sd = nullptr;
        CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;KA;;;BA)(A;;KA;;;SY)(A;;KR;;;IU)",
                                                                    SDDL_REVISION_1, &sd, nullptr));
        if (h && sd) CHECK(RegSetKeySecurity(h, DACL_SECURITY_INFORMATION, sd) == ERROR_SUCCESS);
        if (sd) LocalFree(sd);
        if (h) RegCloseKey(h);
        const fw::LedgerKey later = fw::loadLedgerKey(user, path);
        std::printf("  (widened: source=%s why=%s)\n", later.source.c_str(), later.why.c_str());
        CHECK(later.source == "run" && later.why == "untrusted_dacl" && later.bytes != first.bytes);
        LSTATUS e = ERROR_SUCCESS;
        const auto v = keyValue(path, e);
        CHECK(v && v->size() == 32 && std::memcmp(v->data(), first.bytes.data(), 32) == 0);
    }
    CHECK(RegDeleteTreeW(HKEY_LOCAL_MACHINE, scratch.c_str()) == ERROR_SUCCESS);
    RegDeleteKeyW(HKEY_LOCAL_MACHINE, scratch.c_str());   // in case the tree call left the key itself
    HKEY gone = nullptr;
    CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, scratch.c_str(), 0, KEY_READ, &gone) == ERROR_FILE_NOT_FOUND);
    if (gone) RegCloseKey(gone);
    RegDeleteKeyW(HKEY_LOCAL_MACHINE, top.c_str());   // only when no other run's is in it
}

// r5 Point 2: hosts started at once, before any of them has the port, each
// load the machine key for the first time. They take turns: exactly one
// writes it, every other one reads that value, and all of them use the
// value the registry holds. Threads of this test and processes of it
// (--ledger-key) start together on one event.
struct SeenKey {
    std::string source, why;
    bool made = false;
    std::string bytes;   // hex
};

std::string keyHex(const std::array<uint8_t, 32>& b) { return hex(std::vector<uint8_t>(b.begin(), b.end())); }

// --ledger-key <path> <go event> <ready semaphore>: one load of the key at
// HKLM\<path> once the event is set; prints what it got.
int runLedgerKeyChild(const std::wstring& path, const std::wstring& go, const std::wstring& ready) {
    jlh::SelfContext user;
    (void)user.tokenKind();   // made before the start, so all start alike
    HANDLE goEvent = OpenEventW(SYNCHRONIZE, FALSE, go.c_str());
    HANDLE readySem = OpenSemaphoreW(SEMAPHORE_MODIFY_STATE, FALSE, ready.c_str());
    if (!goEvent || !readySem) {
        std::printf("ledgerkey error=open %lu\n", (unsigned long)GetLastError());
        return 1;
    }
    ReleaseSemaphore(readySem, 1, nullptr);
    const DWORD w = WaitForSingleObject(goEvent, 30000);
    const fw::LedgerKey k = fw::loadLedgerKey(user, path);
    std::printf("ledgerkey wait=%lu source=%s made=%d hex=%s why=%s\n", (unsigned long)w, k.source.c_str(), int(k.made),
                keyHex(k.bytes).c_str(), k.why.c_str());
    std::fflush(stdout);
    CloseHandle(goEvent);
    CloseHandle(readySem);
    return 0;
}

// The value of "name=" in a child's line (up to the next space).
std::string fieldOf(const std::string& line, const std::string& name) {
    const size_t at = line.find(" " + name + "=");
    if (at == std::string::npos) return {};
    const size_t from = at + name.size() + 2, to = line.find_first_of(" \r\n", from);
    return line.substr(from, to == std::string::npos ? std::string::npos : to - from);
}

void testLedgerKeyRace() {
    if (!gElevated) {
        std::printf("  (ledger key race skipped: not elevated)\n");
        return;
    }
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::wstring top = L"SOFTWARE\\JerisLinkHostTest",
                       scratch = top + L"\\" + std::to_wstring(GetCurrentProcessId()) + L"-race";
    const int rounds = 12, threads = 6, children = 3;
    int sameEverywhere = 0;
    for (int round = 0; round < rounds; ++round) {
        const std::wstring path = scratch + L"\\r" + std::to_wstring(round);
        const std::wstring tag = std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(round);
        const std::wstring goName = L"Local\\JerisLinkHostTest.LedgerGo." + tag,
                           readyName = L"Local\\JerisLinkHostTest.LedgerReady." + tag;
        HANDLE go = CreateEventW(nullptr, TRUE, FALSE, goName.c_str());
        HANDLE ready = CreateSemaphoreW(nullptr, 0, threads + children, readyName.c_str());
        CHECK(go && ready);
        if (!go || !ready) return;
        // The processes, each with its stdout on a pipe of its own.
        struct Child {
            PROCESS_INFORMATION pi{};
            HANDLE out = nullptr;
        };
        std::vector<Child> kids(children);
        for (Child& c : kids) {
            SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
            HANDLE write = nullptr;
            CHECK(CreatePipe(&c.out, &write, &inherit, 0));
            SetHandleInformation(c.out, HANDLE_FLAG_INHERIT, 0);
            std::wstring cmd = L"\"" + std::wstring(self) + L"\" --ledger-key \"" + path + L"\" " + goName + L" " + readyName;
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
            si.hStdOutput = write;
            si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
            CHECK(CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &c.pi));
            CloseHandle(write);
        }
        // The threads, each with a user context of its own.
        std::vector<SeenKey> seen(threads);
        std::vector<std::thread> ts;
        for (int i = 0; i < threads; ++i) {
            ts.emplace_back([&, i] {
                jlh::SelfContext user;
                (void)user.tokenKind();
                ReleaseSemaphore(ready, 1, nullptr);
                WaitForSingleObject(go, 30000);
                const fw::LedgerKey k = fw::loadLedgerKey(user, path);
                seen[i] = {k.source, k.why, k.made, keyHex(k.bytes)};
            });
        }
        // All ready (or 10 s), then one start for all.
        {
            int got = 0;
            const ULONGLONG until = GetTickCount64() + 10000;
            while (got < threads + children && GetTickCount64() < until)
                if (WaitForSingleObject(ready, 50) == WAIT_OBJECT_0) ++got;
            CHECK(got == threads + children);
        }
        Sleep(20);
        SetEvent(go);
        for (std::thread& t : ts) t.join();
        for (Child& c : kids) {
            if (!c.pi.hProcess) continue;
            CHECK(WaitForSingleObject(c.pi.hProcess, 30000) == WAIT_OBJECT_0);
            std::string text;
            char buf[512];
            DWORD n = 0;
            while (ReadFile(c.out, buf, sizeof(buf), &n, nullptr) && n > 0) text.append(buf, n);
            const size_t at = text.find("ledgerkey ");
            const std::string line = at == std::string::npos ? std::string() : " " + text.substr(at + 10);
            CHECK(fieldOf(line, "wait") == "0");
            seen.push_back({fieldOf(line, "source"), fieldOf(line, "why"), fieldOf(line, "made") == "1", fieldOf(line, "hex")});
            CloseHandle(c.out);
            CloseHandle(c.pi.hThread);
            CloseHandle(c.pi.hProcess);
        }
        CloseHandle(go);
        CloseHandle(ready);
        LSTATUS e = ERROR_SUCCESS;
        const auto stored = keyValue(path, e);
        const std::string inRegistry = stored ? hex(*stored) : std::string();
        CHECK(inRegistry.size() == 64);
        int writers = 0;
        bool same = !inRegistry.empty() && seen.size() == size_t(threads + children);
        for (const SeenKey& s : seen) {
            if (s.source != "machine" || !s.why.empty() || s.bytes != inRegistry) {
                same = false;
                std::printf("  FAIL race round %d: source=%s why=%s made=%d same_as_registry=%d\n", round, s.source.c_str(),
                            s.why.c_str(), int(s.made), int(s.bytes == inRegistry));
            }
            writers += s.made ? 1 : 0;
        }
        CHECK(same);
        CHECK(writers == 1);
        if (same && writers == 1) ++sameEverywhere;
    }
    std::printf("  (ledger key race: %d of %d rounds of %d threads + %d processes: one writer, one key, the registry's)\n",
                sameEverywhere, rounds, threads, children);

    // The lock itself. Held by another host: this one waits, and when the
    // wait runs out it is "run" and nothing is written.
    jlh::SelfContext user;
    {
        const std::wstring path = scratch + L"\\held";
        HANDLE taken = CreateEventW(nullptr, TRUE, FALSE, nullptr), done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread holder([&] {
            HANDLE m = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, fw::ledgerKeyLockName(path).c_str());
            if (!m) {
                PSECURITY_DESCRIPTOR sd = nullptr;
                ConvertStringSecurityDescriptorToSecurityDescriptorW(L"O:BAG:BAD:P(A;;GA;;;BA)(A;;GA;;;SY)", SDDL_REVISION_1,
                                                                     &sd, nullptr);
                SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
                m = CreateMutexW(&sa, FALSE, fw::ledgerKeyLockName(path).c_str());
                if (sd) LocalFree(sd);
            }
            if (m && WaitForSingleObject(m, 5000) == WAIT_OBJECT_0) {
                SetEvent(taken);
                WaitForSingleObject(done, 30000);
                ReleaseMutex(m);
            } else {
                SetEvent(taken);
            }
            if (m) CloseHandle(m);
        });
        WaitForSingleObject(taken, 10000);
        const ULONGLONG t0 = GetTickCount64();
        const fw::LedgerKey k = fw::loadLedgerKey(user, path, 300);
        const ULONGLONG waited = GetTickCount64() - t0;
        std::printf("  (held lock: source=%s why=%s after %llu ms)\n", k.source.c_str(), k.why.c_str(), waited);
        CHECK(k.source == "run" && k.why == "lock_timeout" && !k.made && waited >= 250);
        LSTATUS e = ERROR_SUCCESS;
        CHECK(!keyValue(path, e));
        SetEvent(done);
        holder.join();
        CloseHandle(taken);
        CloseHandle(done);
        const fw::LedgerKey later = fw::loadLedgerKey(user, path);
        CHECK(later.source == "machine" && later.made);
    }
    // A lock under the name that is not the host's (here: Everyone may use
    // it; a user who made it first would own it): never waited on, "run",
    // nothing written.
    {
        const std::wstring path = scratch + L"\\squat";
        PSECURITY_DESCRIPTOR sd = nullptr;
        CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;BA)(A;;GA;;;SY)(A;;GA;;;WD)",
                                                                    SDDL_REVISION_1, &sd, nullptr));
        SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
        HANDLE squat = CreateMutexW(&sa, FALSE, fw::ledgerKeyLockName(path).c_str());
        if (sd) LocalFree(sd);
        CHECK(squat != nullptr);
        const fw::LedgerKey k = fw::loadLedgerKey(user, path);
        std::printf("  (other lock: source=%s why=%s)\n", k.source.c_str(), k.why.c_str());
        // untrusted_dacl; untrusted_owner where objects an administrator makes are
        // owned by the user (the owner policy)
        CHECK(k.source == "run" && k.why.rfind("lock_untrusted_", 0) == 0);
        LSTATUS e = ERROR_SUCCESS;
        CHECK(!keyValue(path, e) && e == ERROR_FILE_NOT_FOUND);
        if (squat) CloseHandle(squat);
        const fw::LedgerKey later = fw::loadLedgerKey(user, path);
        CHECK(later.source == "machine" && later.made);
    }
    CHECK(fw::ledgerKeyLockName(L"SOFTWARE\\JerisLinkHost\\Ledger") == L"Global\\JerisLinkHost.LedgerKey:SOFTWARE/JerisLinkHost/Ledger");
    CHECK(RegDeleteTreeW(HKEY_LOCAL_MACHINE, scratch.c_str()) == ERROR_SUCCESS);
    RegDeleteKeyW(HKEY_LOCAL_MACHINE, scratch.c_str());
    HKEY gone = nullptr;
    CHECK(RegOpenKeyExW(HKEY_LOCAL_MACHINE, scratch.c_str(), 0, KEY_READ, &gone) == ERROR_FILE_NOT_FOUND);
    if (gone) RegCloseKey(gone);
    RegDeleteKeyW(HKEY_LOCAL_MACHINE, top.c_str());   // only when no other run's is in it
}

// r3 Point 3: a send folder is shown only while it is still the folder the
// send landed in, opened again without following a link and held so that
// neither it nor a folder above it can be renamed while it is shown.
void testReveal() {
    const std::wstring up = gRoot + L"\\up6", send = up + L"\\send6";
    CHECK(CreateDirectoryW(up.c_str(), nullptr) && CreateDirectoryW(send.c_str(), nullptr));
    jlh::SelfContext user;
    std::vector<std::string> log;
    std::vector<std::wstring> opened;
    bool heldSend = true, heldUp = true;
    fw::DiskConfig c = quietConfig(gRoot + L"\\inc", send);
    c.openFolder = [&](const std::wstring& f) {
        opened.push_back(f);
        heldSend = heldSend && !MoveFileW(send.c_str(), (gRoot + L"\\send6-moved").c_str());
        heldUp = heldUp && !MoveFileW(up.c_str(), (gRoot + L"\\up6-moved").c_str());
    };
    fw::Memory mem;
    fw::Disk disk(user, mem, c, [] { return true; }, [&log](const std::string& s) { log.push_back(s); });
    jf::UploadReceiver rx(disk, fw::sha256(), [] { return true; }, nullptr);
    const auto out = upload(rx, 601, wire::purpose::kSend, "r.txt", "reveal");
    const auto* res = find<wire::Result>(out);
    CHECK(res && res->status == wire::status::kOk);
    CHECK(logHas(log, "file.send_open=ok transfer=601"));
    CHECK(opened.size() == 1);
    if (opened.size() == 1) CHECK(readFileW(opened[0] + L"\\r.txt") == std::optional<std::string>("reveal"));
    const auto revealIs = [&](uint32_t transfer, const std::string& expect) {
        log.clear();
        disk.reveal(transfer);
        printLog(log);
        CHECK(logHas(log, expect));
    };
    revealIs(601, "file.reveal=ok transfer=601");
    CHECK(opened.size() == 2);
    CHECK(heldSend && heldUp && !exists(gRoot + L"\\send6-moved") && !exists(gRoot + L"\\up6-moved"));
    // Not held otherwise: swapped for a junction to it.
    CHECK(MoveFileW(send.c_str(), (up + L"\\send6-real").c_str()));
    CHECK(makeJunction(send, up + L"\\send6-real"));
    revealIs(601, "file.reveal=refused transfer=601 reason=link");
    // A file under the name.
    CHECK(RemoveDirectoryW(send.c_str()));
    CHECK(exists(up + L"\\send6-real\\r.txt"));
    CHECK(writeFileW(send, "file"));
    revealIs(601, "file.reveal=refused transfer=601 reason=not_folder");
    // Another folder under the name.
    CHECK(DeleteFileW(send.c_str()) && CreateDirectoryW(send.c_str(), nullptr));
    revealIs(601, "file.reveal=refused transfer=601 reason=other_folder");
    // Nothing there.
    CHECK(RemoveDirectoryW(send.c_str()));
    revealIs(601, "file.reveal=refused transfer=601 reason=missing");
    CHECK(opened.size() == 2);
    // The folder back: shown again; an unknown transfer gets the last send.
    CHECK(MoveFileW((up + L"\\send6-real").c_str(), send.c_str()));
    revealIs(601, "file.reveal=ok transfer=601");
    revealIs(999, "file.reveal=unknown transfer=999");
    CHECK(opened.size() == 4);
}

// Point 4: a copied path or Send to item is walked from its root, every
// folder on the way opened as itself (a junction there is refused), with the
// user's rights.
void testPathWalk() {
    jlh::SelfContext user;
    CHECK(CreateDirectoryW((gRoot + L"\\deep").c_str(), nullptr));
    CHECK(CreateDirectoryW((gRoot + L"\\deep\\in").c_str(), nullptr));
    CHECK(writeFileW(gRoot + L"\\deep\\in\\f.txt", "deep"));
    CHECK(makeJunction(gRoot + L"\\via", gRoot + L"\\deep"));
    CHECK(readFileW(gRoot + L"\\via\\in\\f.txt") == std::optional<std::string>("deep"));   // a path open walks through
    {
        fsw::Handle h = fsw::openPath(gRoot + L"\\via\\in\\f.txt", FILE_READ_ATTRIBUTES);
        CHECK(!h && fsw::lastStatus() == fsw::kRefusedLink);
    }
    const jf::Manifest m = fw::buildManifest(user, {gRoot + L"\\via\\in\\f.txt"});
    CHECK(m.refused && std::string(m.refused) == "unreadable" && m.items.empty());
    const jf::Manifest md = fw::buildManifest(user, {gRoot + L"\\via\\in"});
    CHECK(md.refused && std::string(md.refused) == "unreadable" && md.items.empty());
    const fw::PushBuild b = fw::buildPush(user, {gRoot + L"\\via\\in\\f.txt"});
    CHECK(b.refused && *b.refused == jl::sendto::Reply::BadRequest && b.files.empty());
    CHECK(b.step && std::string(b.step) == "open" && b.status == fsw::kRefusedLink);
    // The same file by its real path is taken.
    const jf::Manifest real = fw::buildManifest(user, {gRoot + L"\\deep\\in\\f.txt"});
    CHECK(real.refused == nullptr && real.items.size() == 1);

    // A folder on the way swapped for a junction to it after the copy: the
    // file behind it is the same file (same id), and is not served.
    CHECK(CreateDirectoryW((gRoot + L"\\swap").c_str(), nullptr));
    CHECK(CreateDirectoryW((gRoot + L"\\swap\\in").c_str(), nullptr));
    CHECK(writeFileW(gRoot + L"\\swap\\in\\s.txt", "swap"));
    const jf::Manifest sm = fw::buildManifest(user, {gRoot + L"\\swap\\in\\s.txt"});
    CHECK(sm.refused == nullptr && sm.items.size() == 1);
    if (sm.items.size() == 1) {
        const jf::Opener open = fw::announceOpener(user);
        CHECK(open(sm.items[0]) != nullptr);
        CHECK(MoveFileW((gRoot + L"\\swap").c_str(), (gRoot + L"\\swap-real").c_str()));
        CHECK(makeJunction(gRoot + L"\\swap", gRoot + L"\\swap-real"));
        CHECK(readFileW(gRoot + L"\\swap\\in\\s.txt") == std::optional<std::string>("swap"));
        CHECK(open(sm.items[0]) == nullptr);
    }

    // With the user's rights: a file only administrators may read is
    // refused, the open itself denied.
    if (gElevated && userKind(user)) {
        ProcessContext proc;
        CHECK(CreateDirectoryW((gRoot + L"\\adm2").c_str(), nullptr));
        const std::wstring secret = gRoot + L"\\adm2\\secret.txt";
        CHECK(makeFileSddl(secret, L"D:P(A;;FA;;;BA)(A;;FA;;;SY)", "secret"));
        // The host's own token reads it (r1, and r2 with no linked token).
        CHECK(fw::buildManifest(proc, {secret}).refused == nullptr);
        const jf::Manifest fm = fw::buildManifest(user, {secret});
        CHECK(fm.refused && std::string(fm.refused) == "unreadable");
        const fw::PushBuild fb = fw::buildPush(user, {secret});
        CHECK(fb.refused && *fb.refused == jl::sendto::Reply::BadRequest);
        CHECK(fb.step && std::string(fb.step) == "open" && fb.status == long(0xC0000022));
        long status = 0;
        bool opened = true;
        CHECK(user.run([&] {
            fsw::Handle h = fsw::openPath(secret, GENERIC_READ);
            opened = bool(h);
            status = fsw::lastStatus();
        }));
        CHECK(!opened && status == long(0xC0000022));   // STATUS_ACCESS_DENIED
        // Announced while readable, then made admin-only: not served.
        const std::wstring later = gRoot + L"\\adm2\\later.txt";
        CHECK(writeFileW(later, "later"));
        const jf::Manifest lm = fw::buildManifest(user, {later});
        CHECK(lm.refused == nullptr && lm.items.size() == 1);
        if (lm.items.size() == 1) {
            PSECURITY_DESCRIPTOR sd = nullptr;
            CHECK(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;BA)(A;;FA;;;SY)", SDDL_REVISION_1,
                                                                        &sd, nullptr));
            BOOL present = FALSE, defaulted = FALSE;
            PACL acl = nullptr;
            CHECK(sd && GetSecurityDescriptorDacl(sd, &present, &acl, &defaulted));
            CHECK(SetNamedSecurityInfoW(const_cast<LPWSTR>(later.c_str()), SE_FILE_OBJECT,
                                        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
                                        nullptr, acl, nullptr) == ERROR_SUCCESS);
            if (sd) LocalFree(sd);
            CHECK(fw::announceOpener(user)(lm.items[0]) == nullptr);
            CHECK(fw::announceOpener(proc)(lm.items[0]) != nullptr);
        }
    } else {
        std::printf("  (user-rights reads skipped: elevated=%d)\n", int(gElevated));
    }
}

// One request with no check of the server (what any program of the user's
// can send); the reply, Failed when there is none.
jl::sendto::Reply rawAsk(const std::wstring& name, const std::vector<std::wstring>& items, DWORD* error = nullptr) {
    // The pipe has one instance: right after another client it may be busy
    // for a moment.
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 25 && h == INVALID_HANDLE_VALUE; ++i) {
        h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) {
            WaitNamedPipeW(name.c_str(), 200);
            continue;
        }
        break;
    }
    if (h == INVALID_HANDLE_VALUE) {
        if (error) *error = GetLastError();
        return jl::sendto::Reply::Failed;
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
    const auto req = jl::sendto::encodeRequest(items);
    DWORD wrote = 0, got = 0;
    uint8_t buf[16] = {};
    jl::sendto::Reply r = jl::sendto::Reply::Failed;
    if (!WriteFile(h, req.data(), DWORD(req.size()), &wrote, nullptr) || wrote != req.size() ||
        !ReadFile(h, buf, sizeof(buf), &got, nullptr) || !jl::sendto::decodeReply(buf, got, r)) {
        if (error) *error = GetLastError();
        r = jl::sendto::Reply::Failed;
    }
    CloseHandle(h);
    return r;
}

// Point 5: the host takes a request only from its own user in its own
// session; "--send-to" talks only to a pipe Administrators own whose server
// runs this exe.
void testPipeTrust() {
    using R = jl::sendto::Reply;
    const std::wstring item = gRoot + L"\\push.txt";
    const std::wstring stem = L"\\\\.\\pipe\\JerisLinkHost.SendTo.test." + std::to_wstring(GetCurrentProcessId());
    std::atomic<int> handled{0};
    const auto handler = [&handled](std::vector<std::wstring>&&) {
        ++handled;
        return R::Busy;
    };
    // As the host serves it (it runs elevated: only then can it own the pipe
    // as Administrators).
    if (gElevated) {
        jl::sendto::Server s;
        jl::sendto::ServerOptions o;
        o.owner = L"BA";
        o.trustClient = [](HANDLE p) { return fw::clientIsUser(p); };
        CHECK(s.start(stem + L".host", handler, std::move(o)));
        std::string why;
        CHECK(fw::askHost(stem + L".host", {item}, 5000, &why) == R::Busy);
        if (!why.empty()) std::printf("  (askHost refused: %s)\n", why.c_str());
        CHECK(handled == 1);
        // From the user's unelevated rights (Explorer's Send to): trusted
        // both ways.
        jlh::SelfContext user;
        R r = R::Failed;
        why.clear();
        CHECK(user.run([&] { r = fw::askHost(stem + L".host", {item}, 5000, &why); }));
        std::printf("  (askHost as the user context (%s%s%s): %s%s%s)\n", user.tokenKind(),
                    user.failure().empty() ? "" : " failed=", user.failure().c_str(), jl::sendto::name(r),
                    why.empty() ? "" : " ", why.c_str());
        CHECK(r == R::Busy);
        CHECK(handled == 2);
        s.stop();
    } else {
        std::printf("  (host pipe skipped: not elevated)\n");
    }
    // A squatter: the user's own pipe under the name, owned by the user: the
    // client asks nothing.
    {
        jl::sendto::Server s;
        jl::sendto::ServerOptions o;
        o.owner = processUserSid();
        CHECK(s.start(stem + L".squat", handler, std::move(o)));
        const int before = handled;
        std::string why;
        CHECK(fw::askHost(stem + L".squat", {item}, 5000, &why) == R::NotTrusted);
        CHECK(why.rfind("not_admin_owned", 0) == 0);
        std::printf("  (squatter refused: %s)\n", why.c_str());
        CHECK(handled == before);
        CHECK(rawAsk(stem + L".squat", {item}) == R::Busy);   // the same pipe does answer an unchecked client
        s.stop();
    }
    // A server that does not trust the client (as the host for another
    // session or user): NotTrusted, the handler never runs.
    {
        jl::sendto::Server s;
        jl::sendto::ServerOptions o;
        o.trustClient = [](HANDLE) { return false; };
        CHECK(s.start(stem + L".refuse", handler, std::move(o)));
        const int before = handled;
        CHECK(rawAsk(stem + L".refuse", {item}) == R::NotTrusted);
        CHECK(handled == before);
        s.stop();
    }
    // No server: not connected.
    CHECK(fw::askHost(stem + L".none", {item}, 2000) == R::NotConnected);
}

// Point 1, no clipboard contents touched: the owner window is this
// process's.
void testClipboardOwnerWindow() {
    const HWND w = fw::clip::ownerWindow();
    CHECK(w != nullptr);
    DWORD pid = 0;
    CHECK(w && GetWindowThreadProcessId(w, &pid) != 0 && pid == GetCurrentProcessId());
    wchar_t cls[64] = {};
    CHECK(w && GetClassNameW(w, cls, 64) > 0 && std::wstring(cls) == L"JerisLinkHostClipboard");
}

// Review of #106 r3 (item 3), no clipboard contents touched: a write is
// taken back only while the clipboard is still that write (its owner the
// host's window, its sequence number the one the write left).
void testClipboardUndoMatches() {
    const HWND host = reinterpret_cast<HWND>(uintptr_t(0x1000));
    const HWND other = reinterpret_cast<HWND>(uintptr_t(0x2000));
    CHECK(fw::clip::undoMatches(host, host, 41, 41));
    CHECK(!fw::clip::undoMatches(other, host, 41, 41));    // another program wrote
    CHECK(!fw::clip::undoMatches(nullptr, host, 41, 41));  // emptied with no owner
    CHECK(!fw::clip::undoMatches(host, host, 42, 41));     // the host wrote again
    CHECK(!fw::clip::undoMatches(host, host, 0, 0));       // the write's number unknown
    CHECK(!fw::clip::undoMatches(nullptr, nullptr, 41, 41));
}

// A program that copies text with delayed rendering: it owns the clipboard
// with CF_UNICODETEXT announced but no data, and renders it only when a
// reader asks (WM_RENDERFORMAT), after `delayMs`. While it renders it
// tries `gate` (the stand-in for the desktop gate's lock) to see whether
// the reader holds it.
// Review of #106 r8: with `late` set, the text is copied with its data
// and `late` alone is announced with none: rendered when asked
// (lateBytes(), unless `renderLate` is false: then nothing is set, and
// the reader gets no data), after `onRender` ran on this program's
// thread. CF_OWNERDISPLAY is never asked for.
class LateRenderer {
public:
    LateRenderer(std::string text, DWORD delayMs, std::mutex* gate, UINT late = 0, bool renderLate = true,
                 std::function<void()> onRender = nullptr)
        : text_(std::move(text)), delayMs_(delayMs), gate_(gate), late_(late), renderLate_(renderLate),
          onRender_(std::move(onRender)) {}
    static std::vector<uint8_t> lateBytes() { return {'j', 'l', ' ', 'r', '8', 0, 'l', 'a', 't', 'e'}; }
    ~LateRenderer() { stop(); }

    bool start() {
        thread_ = std::thread([this] { run(); });
        std::unique_lock<std::mutex> g(m_);
        cv_.wait(g, [this] { return ready_; });
        return hwnd_ != nullptr && copied_;
    }
    void stop() {
        if (!thread_.joinable()) return;
        if (hwnd_) PostMessageW(hwnd_, WM_CLOSE, 0, 0);
        thread_.join();
    }
    // Renders answered (with or without data).
    int renders() const { return renders_.load(); }
    // Renders begun (a reader asked; the render may still be waiting).
    int renderStarted() const { return started_.load(); }
    HWND hwnd() const { return hwnd_; }
    // Renders during which `gate` was free (try_lock took it).
    int rendersGateFree() const { return gateFree_.load(); }

private:
    static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<LateRenderer*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_RENDERFORMAT && self && UINT(wp) == (self->late_ ? self->late_ : UINT(CF_UNICODETEXT))) {
            self->render(true);
            return 0;
        }
        if (msg == WM_RENDERALLFORMATS && self) {
            if (OpenClipboard(h)) {
                if (GetClipboardOwner() == h) self->render(false);
                CloseClipboard();
            }
            return 0;
        }
        if (msg == WM_CLOSE) {
            DestroyWindow(h);
            return 0;
        }
        if (msg == WM_DESTROY) {
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    static HGLOBAL global(const void* p, size_t n) {
        HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n);
        if (!g) return nullptr;
        if (void* d = GlobalLock(g)) {
            std::memcpy(d, p, n);
            GlobalUnlock(g);
            return g;
        }
        GlobalFree(g);
        return nullptr;
    }

    void render(bool asked) {
        ++started_;
        if (asked && onRender_) onRender_();
        Sleep(delayMs_);
        if (gate_ && gate_->try_lock()) {
            gate_->unlock();
            ++gateFree_;
        }
        if (late_) {
            const std::vector<uint8_t> b = lateBytes();
            if (renderLate_ && late_ != CF_OWNERDISPLAY) {
                HGLOBAL g = global(b.data(), b.size());
                if (g && !SetClipboardData(late_, g)) GlobalFree(g);
            }
            ++renders_;
            return;
        }
        const std::wstring w = jlh::fsw::widen(text_);
        HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
        if (g) {
            if (void* p = GlobalLock(g)) {
                std::memcpy(p, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
                GlobalUnlock(g);
                if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
            } else {
                GlobalFree(g);
            }
        }
        ++renders_;
    }

    void run() {
        WNDCLASSW wc{};
        wc.lpfnWndProc = proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"JerisLinkTestLateRenderer";
        RegisterClassW(&wc);  // a second start finds it registered
        HWND h = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        bool copied = false;
        if (h) {
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            for (int i = 0; i < 25 && !copied; ++i) {
                if (OpenClipboard(h)) {
                    // No data: the owner renders it when asked.
                    const bool emptied = EmptyClipboard() != FALSE;
                    bool set = true;
                    if (late_) {
                        const std::wstring w = jlh::fsw::widen(text_);
                        HGLOBAL g = global(w.c_str(), (w.size() + 1) * sizeof(wchar_t));
                        set = g && SetClipboardData(CF_UNICODETEXT, g);
                        if (g && !set) GlobalFree(g);
                        SetClipboardData(late_, nullptr);
                    } else {
                        SetClipboardData(CF_UNICODETEXT, nullptr);
                    }
                    CloseClipboard();
                    copied = emptied && set && GetClipboardOwner() == h &&
                             IsClipboardFormatAvailable(late_ ? late_ : UINT(CF_UNICODETEXT));
                } else {
                    Sleep(20);
                }
            }
        }
        {
            std::lock_guard<std::mutex> g(m_);
            hwnd_ = h;
            copied_ = copied;
            ready_ = true;
        }
        cv_.notify_all();
        if (!h) return;
        MSG m;
        while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
    }

    std::string text_;
    DWORD delayMs_;
    std::mutex* gate_;
    UINT late_;
    bool renderLate_;
    std::function<void()> onRender_;
    std::thread thread_;
    std::mutex m_;
    std::condition_variable cv_;
    bool ready_ = false;
    bool copied_ = false;
    HWND hwnd_ = nullptr;
    std::atomic<int> renders_{0}, gateFree_{0}, started_{0};
};

// Review of #106 r5 (item 2): the text the clipboard held is read with no
// gate lock, so a program that renders late holds up only the clipboard
// thread; the write lands only while the sequence number is still the one
// read with that text. Review of #106 r6 (item 2): the checks (here a
// stand-in for the gate's lock) are taken only around the text being set.
void testClipboardLateRender() {
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    std::mutex gate;
    constexpr DWORD kRenderMs = 400;
    // Checks that take `gate` as the host's take the gate's lock; they
    // count their calls and the longest hold.
    int mays = 0, commits = 0;
    double heldMax = 0.0;
    auto may = [&] {
        std::lock_guard<std::mutex> g(gate);
        ++mays;
        return true;
    };
    auto land = [&](const std::function<void()>& set) {
        std::lock_guard<std::mutex> g(gate);
        ++commits;
        const auto t0 = Clock::now();
        set();
        heldMax = std::max(heldMax, ms(Clock::now() - t0));
        return true;
    };
    // r4's way, for the comparison: the whole call under the lock.
    auto hold = [&](const std::function<void()>& f) {
        std::lock_guard<std::mutex> g(gate);
        const auto t0 = Clock::now();
        f();
        heldMax = std::max(heldMax, ms(Clock::now() - t0));
    };

    // The two steps by hand: the backup and the number from one open, then
    // the write while the number is unchanged.
    CHECK(fw::clip::writeText("jl r5 before"));
    fw::clip::TextBefore b = fw::clip::readTextBefore();
    CHECK(b.ok && b.seq == GetClipboardSequenceNumber() && b.text == std::optional<std::string>("jl r5 before"));
    fw::clip::TextWrite tw = fw::clip::replaceTextIfUnchanged("jl r5 after", b);
    CHECK(tw.ok && tw.wrote && !tw.stale && tw.seq != 0 && tw.seq == GetClipboardSequenceNumber());
    CHECK(tw.before == std::optional<std::string>("jl r5 before"));
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r5 after"));
    // The same text: nothing written.
    b = fw::clip::readTextBefore();
    const DWORD same = GetClipboardSequenceNumber();
    tw = fw::clip::replaceTextIfUnchanged("jl r5 after", b);
    CHECK(tw.ok && !tw.wrote && !tw.stale && tw.seq == same && GetClipboardSequenceNumber() == same);
    // A copy between the read and the write: nothing written, that copy
    // stays (its text is not the backup the read took).
    b = fw::clip::readTextBefore();
    CHECK(fw::clip::writeText("jl r5 copied between"));
    const DWORD between = GetClipboardSequenceNumber();
    tw = fw::clip::replaceTextIfUnchanged("jl r5 lost", b);
    CHECK(!tw.ok && !tw.wrote && tw.stale && tw.seq == 0);
    CHECK(GetClipboardSequenceNumber() == between &&
          fw::clip::readText() == std::optional<std::string>("jl r5 copied between"));
    // landText starts over after such a copy: the second read takes the
    // newer text as the backup. A stale write asks no check.
    mays = commits = 0;
    int gaps = 0;
    fw::clip::landText("jl r5 landed", tw, may, land, 3, [&] {
        if (gaps++ == 0) fw::clip::writeText("jl r5 copy in the gap");
    });
    // may() before the backup and again after it (review of #106 r8, item 2).
    CHECK(gaps == 2 && mays == 2 && commits == 1 && tw.ok && tw.wrote && !tw.stale && !tw.withheld);
    CHECK(tw.before == std::optional<std::string>("jl r5 copy in the gap"));
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r5 landed"));
    // A copy in every gap: after `tries` the newer copy stays, stale.
    mays = commits = 0;
    int n = 0;
    fw::clip::landText("jl r5 never", tw, may, land, 3,
                       [&] { fw::clip::writeText("jl r5 busy " + std::to_string(++n)); });
    CHECK(n == 3 && mays == 0 && commits == 0 && tw.stale && !tw.ok && !tw.wrote);
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r5 busy 3"));

    // The late renderer. Before (r4, replaceText under the lock): the read
    // waits for the render with the lock held.
    double oldHeld = 0.0, oldTotal = 0.0;
    int oldFree = -1;
    {
        LateRenderer late("jl r5 late old", kRenderMs, &gate);
        CHECK(late.start());
        heldMax = 0.0;
        const auto t0 = Clock::now();
        hold([&] { tw = fw::clip::replaceText("jl r5 over late old"); });
        oldTotal = ms(Clock::now() - t0);
        oldHeld = heldMax;
        oldFree = late.rendersGateFree();
        CHECK(late.renders() == 1 && tw.ok && tw.wrote && tw.before == std::optional<std::string>("jl r5 late old"));
        late.stop();
    }
    // After (landText): the render happens with the lock free, and the
    // lock is held only for the write.
    double newHeld = 0.0, newTotal = 0.0;
    int newFree = -1, newCommits = 0;
    {
        LateRenderer late("jl r5 late new", kRenderMs, &gate);
        CHECK(late.start());
        heldMax = 0.0;
        commits = 0;
        const auto t0 = Clock::now();
        fw::clip::landText("jl r5 over late new", tw, may, land);
        newTotal = ms(Clock::now() - t0);
        newHeld = heldMax;
        newFree = late.rendersGateFree();
        newCommits = commits;
        CHECK(newCommits == 1 && late.renders() == 1 && newFree == 1);
        CHECK(tw.ok && tw.wrote && !tw.stale && tw.before == std::optional<std::string>("jl r5 late new"));
        CHECK(fw::clip::readText() == std::optional<std::string>("jl r5 over late new"));
        CHECK(newHeld < kRenderMs / 2.0);
        late.stop();
    }
    CHECK(oldFree == 0 && oldHeld >= kRenderMs * 0.9);
    std::printf("  r5: a %lu ms late render: r4 held the gate lock %.1f ms (call %.1f ms, render saw it free: %d); "
                "now %.1f ms (call %.1f ms, render saw it free: %d, commits %d)\n",
                (unsigned long)kRenderMs, oldHeld, oldTotal, oldFree, newHeld, newTotal, newFree, newCommits);
}

// Review of #106 r6 (item 2): what the checks of a write (clip::Landing)
// see and do. They run on the clipboard's thread with the clipboard open.
// may() saying no touches nothing; land() saying no, after the clipboard
// was emptied, puts back what it held in the same open (review of #106
// r7, item 1: every format, files too); a text already there asks land()
// around nothing.
void testClipboardLanding() {
    const HWND owner = fw::clip::ownerWindow();
    const DWORD ownerThread = GetWindowThreadProcessId(owner, nullptr);
    int mays = 0, lands = 0;
    bool onOwner = true;
    bool mayAnswer = true, landAnswer = true;
    auto may = [&] {
        ++mays;
        onOwner = onOwner && GetCurrentThreadId() == ownerThread && GetOpenClipboardWindow() == owner;
        return mayAnswer;
    };
    auto land = [&](const std::function<void()>& set) {
        ++lands;
        onOwner = onOwner && GetCurrentThreadId() == ownerThread && GetOpenClipboardWindow() == owner;
        if (landAnswer) set();
        return landAnswer;
    };
    fw::clip::TextWrite tw;
    // Both yes: written.
    CHECK(fw::clip::writeText("jl r6 before"));
    fw::clip::landText("jl r6 one", tw, may, land);
    // may() before the backup and again after it (review of #106 r8, item 2).
    CHECK(tw.ok && tw.wrote && !tw.withheld && tw.restored == 0 && mays == 2 && lands == 1);
    CHECK(tw.seq == GetClipboardSequenceNumber() && fw::clip::readText() == std::optional<std::string>("jl r6 one"));
    // may() no: nothing touched, land() not asked.
    mays = lands = 0;
    mayAnswer = false;
    DWORD seq = GetClipboardSequenceNumber();
    fw::clip::landText("jl r6 two", tw, may, land);
    CHECK(tw.withheld && !tw.ok && !tw.wrote && tw.restored == 0 && mays == 1 && lands == 0);
    CHECK(GetClipboardSequenceNumber() == seq && fw::clip::readText() == std::optional<std::string>("jl r6 one"));
    CHECK(GetClipboardOwner() == owner);
    // land() no after the clipboard was emptied: the text before is back,
    // with the number that left.
    mays = lands = 0;
    mayAnswer = true;
    landAnswer = false;
    fw::clip::landText("jl r6 three", tw, may, land);
    CHECK(tw.withheld && !tw.ok && !tw.wrote && mays == 2 && lands == 1);
    CHECK(tw.restored != 0 && tw.restored != seq && tw.restored == GetClipboardSequenceNumber());
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r6 one"));
    // No text before (files): r6 left it empty; r7 (item 1) puts the
    // files back.
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    CHECK(fw::clip::writeFiles({std::wstring(self)}));
    fw::clip::landText("jl r6 four", tw, may, land);
    CHECK(tw.withheld && !tw.wrote && !tw.before && tw.restored != 0 && tw.restored == GetClipboardSequenceNumber());
    CHECK(!fw::clip::readText() && fw::clip::readFiles() == std::vector<std::wstring>{std::wstring(self)});
    CHECK(tw.lost == 0);
    // The text already there: land() asked around nothing; no, withheld.
    landAnswer = true;
    CHECK(fw::clip::writeText("jl r6 same"));
    seq = GetClipboardSequenceNumber();
    mays = lands = 0;
    fw::clip::landText("jl r6 same", tw, may, land);
    CHECK(tw.ok && !tw.wrote && !tw.withheld && tw.seq == seq && mays == 0 && lands == 1);
    landAnswer = false;
    fw::clip::landText("jl r6 same", tw, may, land);
    CHECK(tw.withheld && !tw.ok && !tw.wrote && tw.restored == 0 && GetClipboardSequenceNumber() == seq);
    // Files the same way (a paste's write): may() no, nothing touched;
    // land() no after the empty, what was there put back (r7, item 1);
    // both yes, written.
    fw::clip::Landing fl;
    fl.may = may;
    fl.land = [&](const std::function<void()>& set) { return fw::clip::asLanded(land(set)); };
    const std::vector<std::wstring> files{std::wstring(self)};
    CHECK(fw::clip::writeText("jl r6 under files"));
    seq = GetClipboardSequenceNumber();
    mays = lands = 0;
    mayAnswer = false;
    landAnswer = true;
    fw::clip::HeldBack held;
    DWORD fseq = 0;
    CHECK(!fw::clip::writeFiles(files, &fseq, fl, &held) && held.withheld && held.restored == 0 && fseq == 0 &&
          mays == 1 && lands == 0);
    CHECK(GetClipboardSequenceNumber() == seq);
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r6 under files"));
    mayAnswer = true;
    landAnswer = false;
    CHECK(!fw::clip::writeFiles(files, &fseq, fl, &held) && held.withheld && fseq == 0 && mays == 3 && lands == 1);
    CHECK(held.restored != 0 && held.restored != seq && held.restored == GetClipboardSequenceNumber() &&
          held.lost == 0);
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r6 under files") && !fw::clip::hasFiles());
    landAnswer = true;
    CHECK(fw::clip::writeFiles(files, &fseq, fl, &held) && !held.withheld && held.restored == 0 && mays == 5 &&
          lands == 2);
    CHECK(fseq != 0 && fseq == GetClipboardSequenceNumber() && fw::clip::readFiles() == files);
    CHECK(onOwner);
    std::printf("  r6: write checks on the clipboard thread, clipboard open; held back after the empty: what was "
                "there put back (r7), text and files\n");
}

// Review of #106 r6 (item 2): two sessions on the one clipboard thread. A
// write comes while another session's read waits on a program that
// renders late. The write waits its turn holding no lock (the render sees
// the stand-in gate free), its checks run only once the read is through
// (calls are posted and run one at a time, never inside another call's
// wait for the render), and it lands over the rendered text.
void testClipboardConcurrentReadWrite() {
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    std::mutex gate;
    constexpr DWORD kRenderMs = 400;
    std::optional<std::string> readBack;
    int mays = 0, lands = 0, gaps = 0;
    bool afterRead = true;
    double heldMax = 0.0;
    std::optional<LateRenderer> late;
    std::thread reader;
    auto may = [&] {
        std::lock_guard<std::mutex> g(gate);
        ++mays;
        afterRead = afterRead && late && late->renders() == 1;
        return true;
    };
    auto land = [&](const std::function<void()>& set) {
        std::lock_guard<std::mutex> g(gate);
        ++lands;
        afterRead = afterRead && late && late->renders() == 1;
        const auto t0 = Clock::now();
        set();
        heldMax = std::max(heldMax, ms(Clock::now() - t0));
        return true;
    };
    CHECK(fw::clip::writeText("jl r6 plain"));
    bool renderBegun = false;
    fw::clip::TextWrite tw;
    const auto t0 = Clock::now();
    fw::clip::landText("jl r6 write", tw, may, land, 3, [&] {
        if (gaps++ != 0) return;
        // Between this write's read and its write: a program copies with
        // delayed rendering, and another session reads that.
        late.emplace("jl r6 late", kRenderMs, &gate);
        if (!late->start()) return;
        reader = std::thread([&] {
            readBack = fw::clip::readText();
        });
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        while (late->renderStarted() == 0 && Clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        renderBegun = late->renderStarted() == 1;
    });
    const double total = ms(Clock::now() - t0);
    if (reader.joinable()) reader.join();
    CHECK(renderBegun && late && late->renders() == 1 && late->rendersGateFree() == 1);
    CHECK(readBack == std::optional<std::string>("jl r6 late"));
    // The render moved the number: the write read again, once.
    CHECK(gaps == 2 && mays == 2 && lands == 1 && afterRead);  // may(): before and after the backup (r8)
    CHECK(tw.ok && tw.wrote && !tw.stale && !tw.withheld && tw.before == std::optional<std::string>("jl r6 late"));
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r6 write"));
    CHECK(heldMax < kRenderMs / 2.0 && total >= kRenderMs * 0.9);
    if (late) late->stop();
    std::printf("  r6: a write during another session's %lu ms late read: waited %.1f ms, stand-in gate held %.1f ms, "
                "free during the render: %d\n",
                (unsigned long)kRenderMs, total, heldMax, late ? late->rendersGateFree() : -1);
}

// tags for a SessionBroker that never seals or verifies a datagram.
class NoUdpTags : public jlh::auth::UdpTags {
public:
    size_t seal(const uint8_t*, size_t, uint8_t*) const override { return 0; }
    bool verify(const uint8_t*, size_t) const override { return false; }
};

// Review of #106 r6 (item 3): a new viewer takes over while the old
// viewer's write waits on a program that renders late. The old one's
// connection was live when its frame came in; by its write it is void, so
// nothing lands: the program's text stays, nothing is emptied. The checks
// are the host's (serveClipboard) without the desktop gate: the
// connection before EmptyClipboard, and again under the fence the
// takeover waits on. The takeover does not wait for the render.
void testClipboardTakeoverDuringRender() {
    namespace au = jlh::auth;
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    au::SessionBroker b(
        [](const au::Key&) -> std::shared_ptr<const au::UdpTags> { return std::make_shared<NoUdpTags>(); }, {});
    au::VoidFence fence;
    b.onVoid([&] { fence.voided(); });
    au::Key k1, k2;
    k1.fill(1);
    k2.fill(2);
    au::SessionId s1, s2;
    s1.fill(1);
    s2.fill(2);
    const auto pol = b.policyGeneration();
    const auto a = b.admit("100.64.0.1", au::Channel::Control, k1, s1, std::nullopt, false, pol, {});
    const auto clipA = b.admit("100.64.0.1", au::Channel::Clipboard, std::nullopt, std::nullopt, s1, false, pol, {});
    CHECK(a.refused == au::SessionBroker::Refusal::None && clipA.refused == au::SessionBroker::Refusal::None);
    const auto liveA = [&] { return b.live(clipA.token); };
    std::atomic<bool> voided{false};
    std::atomic<int> mays{0}, lands{0};
    auto may = [&] {
        ++mays;
        if (!liveA()) {
            voided = true;
            return false;
        }
        return true;
    };
    auto land = [&](const std::function<void()>& set) {
        ++lands;
        bool ran = false;
        if (!fence.whileLive(liveA, [&] {
                set();
                ran = true;
            }))
            voided = true;
        return ran;
    };
    constexpr DWORD kRenderMs = 400;
    LateRenderer late("jl r6 renderer", kRenderMs, nullptr);
    CHECK(late.start());
    const DWORD seqBefore = GetClipboardSequenceNumber();
    CHECK(liveA());  // as the frame came in
    fw::clip::TextWrite tw;
    std::thread writer([&] { fw::clip::landText("jl r6 old viewer", tw, may, land); });
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (late.renderStarted() == 0 && Clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(late.renderStarted() == 1);
    // The takeover, while the write's read waits on the render.
    const auto t0 = Clock::now();
    const auto nb = b.admit("100.64.0.2", au::Channel::Control, k2, s2, std::nullopt, false, pol, {});
    const double takeoverMs = ms(Clock::now() - t0);
    const bool renderedBefore = late.renders() != 0;
    writer.join();
    CHECK(nb.refused == au::SessionBroker::Refusal::None && fence.voids() == 1 && !liveA());
    CHECK(!renderedBefore && takeoverMs < kRenderMs / 2.0 && late.renders() == 1);
    CHECK(voided && mays == 1 && lands == 0);
    CHECK(tw.withheld && !tw.ok && !tw.wrote && tw.restored == 0);
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r6 renderer"));
    CHECK(GetClipboardOwner() == late.hwnd());
    std::printf("  r6: takeover during a %lu ms late render: took %.1f ms, the old viewer's write held back "
                "(clipboard number %lu -> %lu, the render's own)\n",
                (unsigned long)kRenderMs, takeoverMs, (unsigned long)seqBefore,
                (unsigned long)GetClipboardSequenceNumber());
    late.stop();
    b.flushClosesForTest();
    b.end(a.token);
    b.end(clipA.token);
    b.end(nb.token);
}

// The formats the clipboard holds now, in its order, opened from this
// thread with no window.
std::vector<UINT> clipFormatsNow() {
    std::vector<UINT> out;
    bool opened = false;
    for (int i = 0; i < 25 && !opened; ++i) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(20);
    }
    if (!opened) return out;
    for (UINT f = EnumClipboardFormats(0); f != 0; f = EnumClipboardFormats(f)) out.push_back(f);
    CloseClipboard();
    return out;
}

// What one format holds now, read from this thread: global memory as bytes
// ({} when none); CF_BITMAP as "WxH"; CF_ENHMETAFILE as its bits.
std::vector<uint8_t> clipDataNow(UINT format) {
    std::vector<uint8_t> out;
    bool opened = false;
    for (int i = 0; i < 25 && !opened; ++i) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(20);
    }
    if (!opened) return out;
    if (HANDLE h = GetClipboardData(format)) {
        if (format == CF_BITMAP) {
            BITMAP bm{};
            if (GetObjectW(h, int(sizeof(bm)), &bm) == int(sizeof(bm))) {
                const std::string s = std::to_string(bm.bmWidth) + "x" + std::to_string(bm.bmHeight);
                out.assign(s.begin(), s.end());
            }
        } else if (format == CF_ENHMETAFILE) {
            const UINT n = GetEnhMetaFileBits(static_cast<HENHMETAFILE>(h), 0, nullptr);
            out.resize(n);
            if (n == 0 || GetEnhMetaFileBits(static_cast<HENHMETAFILE>(h), n, out.data()) != n) out.clear();
        } else if (const SIZE_T n = GlobalSize(h)) {
            if (const auto* p = static_cast<const uint8_t*>(GlobalLock(h))) {
                out.assign(p, p + n);
                GlobalUnlock(h);
            }
        }
    }
    CloseClipboard();
    return out;
}

// A program's copy of many kinds at once, set from this thread with no
// window: text, a registered format of its own, a bitmap and an enhanced
// metafile. Windows adds the forms it makes of them (CF_TEXT, CF_OEMTEXT,
// CF_LOCALE, CF_DIB, CF_DIBV5, CF_METAFILEPICT).
bool copyRich(UINT own, const std::vector<uint8_t>& ownBytes) {
    bool opened = false;
    for (int i = 0; i < 25 && !opened; ++i) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(20);
    }
    if (!opened) return false;
    bool ok = EmptyClipboard() != FALSE;
    const std::wstring t = L"jl r7 rich text";
    auto global = [](const void* p, size_t n) -> HGLOBAL {
        HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, n);
        if (!g) return nullptr;
        std::memcpy(GlobalLock(g), p, n);
        GlobalUnlock(g);
        return g;
    };
    HGLOBAL g = global(t.c_str(), (t.size() + 1) * sizeof(wchar_t));
    ok = ok && g && SetClipboardData(CF_UNICODETEXT, g);
    HGLOBAL o = global(ownBytes.data(), ownBytes.size());
    ok = ok && o && SetClipboardData(own, o);
    const uint32_t px[6] = {0xFF0000u, 0x00FF00u, 0x0000FFu, 0xFFFFFFu, 0x123456u, 0x654321u};
    HBITMAP bmp = CreateBitmap(3, 2, 1, 32, px);
    ok = ok && bmp && SetClipboardData(CF_BITMAP, bmp);
    HDC dc = CreateEnhMetaFileW(nullptr, nullptr, nullptr, nullptr);
    if (dc) {
        ::Rectangle(dc, 1, 2, 30, 40);
        ::Ellipse(dc, 5, 5, 25, 35);
    }
    HENHMETAFILE emf = dc ? CloseEnhMetaFile(dc) : nullptr;
    ok = ok && emf && SetClipboardData(CF_ENHMETAFILE, emf);
    CloseClipboard();
    return ok;
}

// What the clipboard holds now: its formats in order, and the data of
// those the r7 and r8 tests copy (and `extra`, if given).
struct ClipPicture {
    std::vector<UINT> formats;
    std::map<UINT, std::vector<uint8_t>> data;
};
ClipPicture clipPicture(UINT extra = 0) {
    const UINT own = RegisterClipboardFormatW(L"JerisLinkTestRich");
    const UINT effect = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    ClipPicture p;
    p.formats = clipFormatsNow();
    for (UINT f : {UINT(CF_UNICODETEXT), UINT(CF_TEXT), UINT(CF_LOCALE), own, UINT(CF_BITMAP), UINT(CF_DIB),
                   UINT(CF_ENHMETAFILE), UINT(CF_HDROP), effect})
        p.data[f] = clipDataNow(f);
    if (extra) p.data[extra] = clipDataNow(extra);
    return p;
}
// Every format `before` held is in `after`, with the same data.
bool clipKeeps(const ClipPicture& before, const ClipPicture& after) {
    bool all = !before.formats.empty();
    for (UINT f : before.formats)
        all = all && std::find(after.formats.begin(), after.formats.end(), f) != after.formats.end();
    return all && before.data == after.data;
}

// Review of #106 r7 (item 1): a write its last check (land()) holds back
// after EmptyClipboard puts back all the clipboard held, every format, for
// text (replaceTextIfUnchanged) and files (writeFiles) alike: a program's
// copy of text, a registered format, a bitmap and a metafile (and the
// forms Windows made of them), files with their drop effect, and text over
// files. r6 put back the text only, and left files empty.
void testClipboardHeldBackKeepsAll() {
    const HWND owner = fw::clip::ownerWindow();
    const UINT own = RegisterClipboardFormatW(L"JerisLinkTestRich");
    const UINT effect = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    const std::vector<uint8_t> ownBytes{'j', 'l', 0, 7, 0xFE, 0x01, 0x80, 'r', '7'};
    int mays = 0, lands = 0;
    auto may = [&] {
        ++mays;
        return true;
    };
    auto land = [&](const std::function<void()>&) {
        ++lands;
        return false;  // the last check says no, after the empty
    };
    fw::clip::Landing no;
    no.may = may;
    no.land = [&](const std::function<void()>& set) { return fw::clip::asLanded(land(set)); };
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::vector<std::wstring> mine{std::wstring(self)};
    const std::vector<std::wstring> theirs{std::wstring(self) + L".r7-paste"};
    // Every format there before is there again, with the same data.
    using Picture = ClipPicture;
    auto picture = [] { return clipPicture(); };
    const auto keeps = clipKeeps;
    int cases = 0, kept = 0;
    size_t formats = 0;
    // Text over a rich copy.
    CHECK(copyRich(own, ownBytes));
    Picture rich = picture();
    for (UINT f : {UINT(CF_UNICODETEXT), own, UINT(CF_BITMAP), UINT(CF_ENHMETAFILE)})
        CHECK(std::find(rich.formats.begin(), rich.formats.end(), f) != rich.formats.end());
    CHECK(rich.data[own].size() >= ownBytes.size() &&
          std::equal(ownBytes.begin(), ownBytes.end(), rich.data[own].begin()));
    CHECK(rich.data[CF_BITMAP] == std::vector<uint8_t>({'3', 'x', '2'}) && !rich.data[CF_ENHMETAFILE].empty());
    formats = rich.formats.size();
    DWORD seq = GetClipboardSequenceNumber();
    fw::clip::TextWrite tw;
    fw::clip::landText("jl r7 held back", tw, may, land);
    ++cases;
    CHECK(tw.withheld && !tw.ok && !tw.wrote && tw.restored != 0 && tw.restored != seq);
    CHECK(tw.restored == GetClipboardSequenceNumber() && tw.lost == 0 && GetClipboardOwner() == owner);
    if (keeps(rich, picture())) ++kept;
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r7 rich text"));
    // Files over a rich copy.
    CHECK(copyRich(own, ownBytes));
    rich = picture();
    seq = GetClipboardSequenceNumber();
    fw::clip::HeldBack held;
    DWORD fseq = 0;
    CHECK(!fw::clip::writeFiles(theirs, &fseq, no, &held));
    ++cases;
    CHECK(held.withheld && held.restored != 0 && held.restored != seq && fseq == 0 && held.lost == 0);
    CHECK(held.restored == GetClipboardSequenceNumber() && !fw::clip::hasFiles());
    if (keeps(rich, picture())) ++kept;
    // Files over files (the host's own paste before: CF_HDROP and its drop
    // effect).
    CHECK(fw::clip::writeFiles(mine));
    Picture files = picture();
    CHECK(!files.data[CF_HDROP].empty() && !files.data[effect].empty());
    CHECK(!fw::clip::writeFiles(theirs, &fseq, no, &held));
    ++cases;
    CHECK(held.withheld && held.restored != 0 && held.lost == 0 && fw::clip::readFiles() == mine);
    if (keeps(files, picture())) ++kept;
    // Text over files.
    fw::clip::landText("jl r7 text over files", tw, may, land);
    ++cases;
    CHECK(tw.withheld && tw.restored != 0 && tw.lost == 0 && !tw.before && fw::clip::readFiles() == mine);
    if (keeps(files, picture())) ++kept;
    CHECK(cases == 4 && kept == 4 && mays == 8 && lands == 4);  // may(): before and after the backup (r8)
    std::printf("  r7: held back after the empty, all put back: %d of %d writes (text and files), a rich copy of "
                "%zu formats, files with their drop effect\n",
                kept, cases, formats);
}

// Review of #106 r7 (item 2): a paste's files wait their turn on the
// clipboard's thread (another session's read waits on a program that
// renders late) while a new viewer takes over. The paste's checks are the
// host's own (clip::viewerLanding, as serveFiles makes them; the desktop
// gate is left out): its file connection is asked before EmptyClipboard,
// found void, and nothing of the paste lands, nothing is emptied. Then a
// takeover between the last check before EmptyClipboard (review of #106
// r8, item 2: the second, after the backup) and the files being set: under
// the fence the connection is asked again, the files are held back, and
// what the clipboard held goes back. The takeovers do not wait on the
// clipboard.
void testFilePasteTakeoverWhileQueued() {
    namespace au = jlh::auth;
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    au::SessionBroker b(
        [](const au::Key&) -> std::shared_ptr<const au::UdpTags> { return std::make_shared<NoUdpTags>(); }, {});
    au::VoidFence fence;
    b.onVoid([&] { fence.voided(); });
    au::Key k1, k2, k3;
    k1.fill(1);
    k2.fill(2);
    k3.fill(3);
    au::SessionId s1, s2, s3;
    s1.fill(1);
    s2.fill(2);
    s3.fill(3);
    const auto pol = b.policyGeneration();
    const auto a = b.admit("100.64.0.1", au::Channel::Control, k1, s1, std::nullopt, false, pol, {});
    const auto fileA = b.admit("100.64.0.1", au::Channel::File, std::nullopt, std::nullopt, s1, false, pol, {});
    CHECK(a.refused == au::SessionBroker::Refusal::None && fileA.refused == au::SessionBroker::Refusal::None);
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::vector<std::wstring> pasted{std::wstring(self) + L".r7-old-viewer"};

    // 1. Queued behind a late render; the takeover meanwhile.
    int desks = 0, commits = 0;
    bool voided = false;
    const fw::clip::Landing queued = fw::clip::viewerLanding(
        fence, [&] { return b.live(fileA.token); },
        [&] {
            ++desks;
            return true;
        },
        [&](const std::function<void()>& set) {
            ++commits;
            set();
            return true;
        },
        &voided);
    constexpr DWORD kRenderMs = 400;
    LateRenderer late("jl r7 renderer", kRenderMs, nullptr);
    CHECK(late.start());
    std::optional<std::string> readBack;
    std::thread reader([&] { readBack = fw::clip::readText(); });
    auto deadline = Clock::now() + std::chrono::seconds(5);
    while (late.renderStarted() == 0 && Clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(late.renderStarted() == 1);
    CHECK(b.live(fileA.token));  // as the paste's upload finished
    bool wrote = true;
    DWORD seq = 0;
    fw::clip::HeldBack held;
    std::thread writer([&] { wrote = fw::clip::writeFiles(pasted, &seq, queued, &held); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // posted, waiting its turn
    const auto t0 = Clock::now();
    const auto nb = b.admit("100.64.0.2", au::Channel::Control, k2, s2, std::nullopt, false, pol, {});
    const double takeoverMs = ms(Clock::now() - t0);
    const bool renderedBefore = late.renders() != 0;
    reader.join();
    writer.join();
    CHECK(nb.refused == au::SessionBroker::Refusal::None && fence.voids() == 1 && !b.live(fileA.token));
    CHECK(!renderedBefore && takeoverMs < kRenderMs / 2.0 && late.renders() == 1);
    CHECK(readBack == std::optional<std::string>("jl r7 renderer"));
    CHECK(voided && desks == 0 && commits == 0);
    CHECK(!wrote && seq == 0 && held.withheld && held.restored == 0);
    CHECK(!fw::clip::hasFiles() && fw::clip::readText() == std::optional<std::string>("jl r7 renderer"));
    CHECK(GetClipboardOwner() == late.hwnd());
    late.stop();

    // 2. The takeover between the last may() and the files being set.
    const auto fileB = b.admit("100.64.0.2", au::Channel::File, std::nullopt, std::nullopt, s2, false, pol, {});
    CHECK(fileB.refused == au::SessionBroker::Refusal::None && b.live(fileB.token));
    const std::vector<std::wstring> before{std::wstring(self)};
    CHECK(fw::clip::writeFiles(before));
    const DWORD seqBefore = GetClipboardSequenceNumber();
    desks = commits = 0;
    bool voidedB = false;
    double lateTakeoverMs = 0.0;
    std::optional<au::SessionBroker::Admitted> nc;
    const fw::clip::Landing between = fw::clip::viewerLanding(
        fence, [&] { return b.live(fileB.token); },
        [&] {
            // On the clipboard's thread, the clipboard open, at the check
            // after the backup (r8, item 2): a third viewer takes over
            // right after the check of the connection.
            if (++desks < 2) return true;
            const auto t1 = Clock::now();
            nc = b.admit("100.64.0.3", au::Channel::Control, k3, s3, std::nullopt, false, pol, {});
            lateTakeoverMs = ms(Clock::now() - t1);
            return true;
        },
        [&](const std::function<void()>& set) {
            ++commits;
            set();
            return true;
        },
        &voidedB);
    wrote = fw::clip::writeFiles({std::wstring(self) + L".r7-viewer-b"}, &seq, between, &held);
    CHECK(nc && nc->refused == au::SessionBroker::Refusal::None && fence.voids() == 2 && !b.live(fileB.token));
    CHECK(voidedB && desks == 2 && commits == 0);
    CHECK(!wrote && seq == 0 && held.withheld && held.restored != 0 && held.restored != seqBefore &&
          held.lost == 0);
    CHECK(held.restored == GetClipboardSequenceNumber() && fw::clip::readFiles() == before);
    std::printf("  r7: paste queued behind a %lu ms late render, takeover took %.1f ms: old viewer's files held "
                "back, nothing emptied; takeover after the check (%.1f ms): held back under the fence, files "
                "before put back\n",
                (unsigned long)kRenderMs, takeoverMs, lateTakeoverMs);
    b.flushClosesForTest();
    b.end(a.token);
    b.end(fileA.token);
    b.end(nb.token);
    b.end(fileB.token);
    if (nc) b.end(nc->token);
}

// A copy from this thread with no window: text, then `extra` with `h`.
bool copyTextWith(const std::wstring& t, UINT extra, HANDLE h) {
    bool opened = false;
    for (int i = 0; i < 25 && !opened; ++i) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(20);
    }
    if (!opened) return false;
    bool ok = EmptyClipboard() != FALSE;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (t.size() + 1) * sizeof(wchar_t));
    if (g) {
        if (void* p = GlobalLock(g)) {
            std::memcpy(p, t.c_str(), (t.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(g);
        }
    }
    ok = ok && g && SetClipboardData(CF_UNICODETEXT, g);
    ok = ok && SetClipboardData(extra, h);
    CloseClipboard();
    return ok;
}

// `p` with `format` taken out (what a put-back that lost it leaves).
ClipPicture withoutFormat(ClipPicture p, UINT format) {
    p.formats.erase(std::remove(p.formats.begin(), p.formats.end(), format), p.formats.end());
    if (p.data.count(format)) p.data[format].clear();
    return p;
}

// Review of #106 r8 (item 1): a write that could be held back (its
// Landing's land() set) starts only with a whole backup of what the
// clipboard holds. A format the backup cannot copy refuses the write
// before EmptyClipboard, land() never asked: the clipboard is left as it
// was (its owner, formats and data), for text and files alike. The
// formats: the private range, the GDI object range, owner display, a late
// format its program renders with no data, and more than the limit (lowered
// for the test: backupLimitForTest).
// A format SetClipboardData will not take back when the backup is put back
// is counted (`lost`), the others all back.
void testClipboardRefusesPartialBackup() {
    int mays = 0, lands = 0;
    auto may = [&] {
        ++mays;
        return true;
    };
    auto land = [&](const std::function<void()>& set) {
        ++lands;
        set();
        return true;
    };
    fw::clip::Landing yes;
    yes.may = may;
    yes.land = [&](const std::function<void()>& set) { return fw::clip::asLanded(land(set)); };
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::vector<std::wstring> files{std::wstring(self) + L".r8-refused"};
    const UINT lateFmt = RegisterClipboardFormatW(L"JerisLinkTestLate");
    const UINT bigFmt = RegisterClipboardFormatW(L"JerisLinkTestBig");
    int cases = 0, refused = 0;
    // What the clipboard holds now is refused, text then files; `holder`
    // still owns it after.
    auto refuses = [&](const char* name, UINT expect, HWND holder) {
        ++cases;
        const ClipPicture before = clipPicture();
        const DWORD seqBefore = GetClipboardSequenceNumber();
        mays = lands = 0;
        fw::clip::TextWrite tw;
        fw::clip::landText("jl r8 refused", tw, may, land);
        const ClipPicture afterText = clipPicture();
        bool ok = tw.refused && tw.uncopied == expect && !tw.ok && !tw.wrote && !tw.withheld && !tw.changed &&
                  tw.restored == 0 && mays == 1 && lands == 0;
        ok = ok && clipKeeps(before, afterText) && before.formats == afterText.formats &&
             GetClipboardOwner() == holder;
        fw::clip::HeldBack held;
        DWORD fseq = 1;
        const bool wrote = fw::clip::writeFiles(files, &fseq, yes, &held);
        const ClipPicture afterFiles = clipPicture();
        ok = ok && !wrote && fseq == 0 && held.refused && held.uncopied == expect && !held.withheld &&
             !held.changed && !held.wrote && held.restored == 0 && mays == 2 && lands == 0;
        ok = ok && clipKeeps(before, afterFiles) && before.formats == afterFiles.formats &&
             GetClipboardOwner() == holder && !fw::clip::hasFiles();
        CHECK(ok);
        if (ok) ++refused;
        std::printf("  r8: %s (format 0x%x): text and files refused, clipboard untouched (%zu formats, owner "
                    "kept; number %lu -> %lu)\n",
                    name, expect, before.formats.size(), (unsigned long)seqBefore,
                    (unsigned long)GetClipboardSequenceNumber());
    };
    // The private range: handles only their owner reads. Windows frees
    // neither its data nor the GDI object range's when the clipboard is
    // emptied (the owner would, on WM_DESTROYCLIPBOARD); a copy with no
    // owner window has none: 16 bytes each, left for the test's run, never
    // freed here.
    HGLOBAL priv = GlobalAlloc(GMEM_MOVEABLE, 16);
    CHECK(priv && copyTextWith(L"jl r8 private", CF_PRIVATEFIRST, priv));
    refuses("private format", CF_PRIVATEFIRST, nullptr);
    CHECK(fw::clip::writeText("jl r8 cleared"));
    // The GDI object range: as SetClipboardData's documentation has it, the
    // handle is global memory (GMEM_MOVEABLE), not a GDI object.
    HGLOBAL gdiMem = GlobalAlloc(GMEM_MOVEABLE, 16);
    CHECK(gdiMem && copyTextWith(L"jl r8 gdi object", CF_GDIOBJFIRST, gdiMem));
    refuses("GDI object format", CF_GDIOBJFIRST, nullptr);
    // Owner display: its owner draws it.
    {
        LateRenderer od("jl r8 owner display", 0, nullptr, CF_OWNERDISPLAY, false);
        CHECK(od.start());
        refuses("owner display", CF_OWNERDISPLAY, od.hwnd());
        CHECK(od.renderStarted() == 0);
        od.stop();
    }
    // A late format its program renders with no data.
    {
        LateRenderer none("jl r8 rendered empty", 0, nullptr, lateFmt, false);
        CHECK(none.start());
        refuses("late format rendered with no data", lateFmt, none.hwnd());
        CHECK(none.renderStarted() == 2 && none.renders() == 2);  // once for each write
        none.stop();
    }
    // More than the backup's limit: 64 KiB for the test, 256 MiB the host's.
    constexpr size_t kTestLimit = size_t(64) << 10;
    fw::clip::backupLimitForTest(kTestLimit);
    HGLOBAL big = GlobalAlloc(GMEM_MOVEABLE, kTestLimit + 1);
    CHECK(big && copyTextWith(L"jl r8 big", bigFmt, big));
    refuses("over the backup's limit", bigFmt, nullptr);
    fw::clip::backupLimitForTest(0);
    CHECK(fw::clip::writeText("jl r8 cleared"));  // frees it
    CHECK(cases == 5 && refused == 5);

    // The put-back: SetClipboardData refuses one format. Counted; the
    // others all back. Text, then files.
    const UINT own = RegisterClipboardFormatW(L"JerisLinkTestRich");
    const std::vector<uint8_t> ownBytes{'j', 'l', 0, 8, 0xFE, 'r', '8'};
    fw::clip::Landing no;
    no.may = may;
    no.land = [&](const std::function<void()>&) {
        ++lands;
        return fw::clip::Landed::withheld;
    };
    CHECK(copyRich(own, ownBytes));
    ClipPicture rich = clipPicture();
    fw::clip::failRestoreForTest(own);
    fw::clip::TextWrite tw;
    fw::clip::landText("jl r8 one lost", tw, no.may, no.land);
    ClipPicture after = clipPicture();
    CHECK(tw.withheld && tw.restored != 0 && tw.restored == GetClipboardSequenceNumber() && tw.lost == 1 &&
          tw.formats == rich.formats.size());
    const bool textLostOne = std::find(after.formats.begin(), after.formats.end(), own) == after.formats.end() &&
                             clipKeeps(withoutFormat(rich, own), after);
    CHECK(textLostOne && fw::clip::readText() == std::optional<std::string>("jl r7 rich text"));
    CHECK(copyRich(own, ownBytes));
    rich = clipPicture();
    fw::clip::HeldBack held;
    DWORD fseq = 1;
    CHECK(!fw::clip::writeFiles(files, &fseq, no, &held) && fseq == 0);
    fw::clip::failRestoreForTest(0);
    after = clipPicture();
    CHECK(held.withheld && held.restored != 0 && held.lost == 1 && held.formats == rich.formats.size());
    const bool filesLostOne = std::find(after.formats.begin(), after.formats.end(), own) == after.formats.end() &&
                              clipKeeps(withoutFormat(rich, own), after) && !fw::clip::hasFiles();
    CHECK(filesLostOne);
    std::printf("  r8: backup not whole: %d of %d refused before EmptyClipboard; put-back refused for 1 of %zu "
                "formats: lost=%zu (text), lost=%zu (files) recorded, the others back: %d/%d\n",
                refused, cases, rich.formats.size(), tw.lost, held.lost, textLostOne ? 1 : 0,
                filesLostOne ? 1 : 0);
}

// What the backup counts toward its limit for what the clipboard holds now
// (review of #106 r9): each format in global memory by its size, and each
// bitmap, enhanced metafile (its bits), metafile picture (the picture and
// its metafile's bits) and palette (its entries), told as the backup tells
// them before it copies them. A bitmap (review of #106 r11) by its copy's
// size, the copy the same bitmap: its bits. Review of #106 r12: only a
// bitmap that is not a DIB section, with room for its bits twice more
// while it is copied (read out, copied in, read back); a DIB section is
// refused, so not counted.
struct BackupBytes {
    size_t global = 0;  // formats in global memory
    size_t gdi = 0;     // bitmaps' copies, metafiles, metafile pictures, palettes
    size_t room = 0;    // more while a bitmap is copied
};
BackupBytes backupBytesNow() {
    BackupBytes b;
    bool opened = false;
    for (int i = 0; i < 25 && !opened; ++i) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(20);
    }
    if (!opened) return b;
    for (UINT f = EnumClipboardFormats(0); f != 0; f = EnumClipboardFormats(f)) {
        const HANDLE h = GetClipboardData(f);
        if (!h) continue;
        switch (f) {
        case CF_BITMAP:
        case CF_DSPBITMAP: {
            DIBSECTION ds{};
            const int got = GetObjectW(h, int(sizeof(ds)), &ds);
            const size_t bits = size_t(ds.dsBm.bmWidthBytes) * size_t(ds.dsBm.bmHeight);
            if (got == int(sizeof(BITMAP))) {
                b.gdi += bits;
                b.room += 2 * bits;
            }
            break;
        }
        case CF_ENHMETAFILE:
        case CF_DSPENHMETAFILE: b.gdi += GetEnhMetaFileBits(static_cast<HENHMETAFILE>(h), 0, nullptr); break;
        case CF_PALETTE: {
            WORD n = 0;
            if (GetObjectW(h, int(sizeof(n)), &n) == int(sizeof(n)))
                b.gdi += sizeof(LOGPALETTE) + n * sizeof(PALETTEENTRY);
            break;
        }
        case CF_METAFILEPICT:
        case CF_DSPMETAFILEPICT:
            if (const auto* p = static_cast<const METAFILEPICT*>(GlobalLock(h))) {
                b.gdi += sizeof(METAFILEPICT) + GetMetaFileBitsEx(p->hMF, 0, nullptr);
                GlobalUnlock(h);
            }
            break;
        default: b.global += GlobalSize(h); break;
        }
    }
    CloseClipboard();
    return b;
}

// A bitmap as it is (review of #106 r11): a DIB section or not, its size,
// bits a pixel and planes, its colour table (a DIB section of 8 bits a
// pixel or fewer, each entry 0x00RRGGBB) and its pixels as it holds them
// (a DIB section's from its own bits, this process's; any other's by
// GetBitmapBits), none converted; and (review of #106 r12) its dimension.
struct BitmapLook {
    bool read = false;
    bool dib = false;
    LONG width = 0, height = 0;
    WORD bits = 0, planes = 0;
    SIZE dim{};
    std::vector<uint32_t> table;
    std::vector<uint8_t> pixels;
};
bool sameLook(const BitmapLook& a, const BitmapLook& b) {
    return a.read && b.read && a.dib == b.dib && a.width == b.width && a.height == b.height && a.bits == b.bits &&
           a.planes == b.planes && a.dim.cx == b.dim.cx && a.dim.cy == b.dim.cy && a.table == b.table &&
           a.pixels == b.pixels;
}
BitmapLook lookAt(HANDLE h) {
    BitmapLook l;
    DIBSECTION ds{};
    const int got = GetObjectW(h, int(sizeof(ds)), &ds);
    if (got != int(sizeof(BITMAP)) && got != int(sizeof(ds))) return l;
    const BITMAP& bm = ds.dsBm;
    l.dib = got == int(sizeof(ds));
    l.width = bm.bmWidth;
    l.height = bm.bmHeight;
    l.bits = bm.bmBitsPixel;
    l.planes = bm.bmPlanes;
    GetBitmapDimensionEx(static_cast<HBITMAP>(h), &l.dim);
    const size_t bytes = size_t(bm.bmWidthBytes) * size_t(bm.bmHeight < 0 ? -bm.bmHeight : bm.bmHeight) * bm.bmPlanes;
    if (bytes == 0) return l;
    l.pixels.resize(bytes);
    if (!l.dib) {
        l.read = GetBitmapBits(static_cast<HBITMAP>(h), LONG(bytes), l.pixels.data()) == LONG(bytes);
        return l;
    }
    GdiFlush();
    if (!bm.bmBits) return l;
    std::memcpy(l.pixels.data(), bm.bmBits, bytes);
    l.read = true;
    if (l.bits <= 8) {
        l.read = false;
        if (HDC dc = CreateCompatibleDC(nullptr)) {
            const HGDIOBJ was = SelectObject(dc, h);
            if (was && was != HGDI_ERROR) {
                RGBQUAD t[256]{};
                const UINT n = GetDIBColorTable(dc, 0, 256, t);
                for (UINT k = 0; k < n; ++k)
                    l.table.push_back(uint32_t(t[k].rgbRed) << 16 | uint32_t(t[k].rgbGreen) << 8 | t[k].rgbBlue);
                l.read = n != 0;
                SelectObject(dc, was);
            }
            DeleteDC(dc);
        }
    }
    return l;
}
// Review of #106 r11: `mask` (`w` x `h`) as MaskBlt's mask, a red source
// onto black, its 1 bits drawing the source and its 0 bits leaving the
// black: how many pixels come out red (-1: MaskBlt refused it, as it does
// a mask that is not monochrome).
int redThroughMask(HBITMAP mask, int w, int h) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* toBits = nullptr;
    void* fromBits = nullptr;
    HBITMAP to = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &toBits, nullptr, 0);
    HBITMAP from = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &fromBits, nullptr, 0);
    HDC toDc = CreateCompatibleDC(nullptr);
    HDC fromDc = CreateCompatibleDC(nullptr);
    int red = -1;
    if (to && from && toBits && fromBits && toDc && fromDc) {
        const size_t n = size_t(w) * size_t(h);
        auto* t = static_cast<uint32_t*>(toBits);
        auto* f = static_cast<uint32_t*>(fromBits);
        std::fill(f, f + n, 0x00FF0000u);
        std::fill(t, t + n, 0u);
        const HGDIOBJ wasTo = SelectObject(toDc, to);
        const HGDIOBJ wasFrom = SelectObject(fromDc, from);
        // Foreground (mask 1): SRCCOPY; background (mask 0): the
        // destination as it is (D, 0x00AA0029).
        if (MaskBlt(toDc, 0, 0, w, h, fromDc, 0, 0, mask, 0, 0, MAKEROP4(SRCCOPY, 0x00AA0029))) {
            GdiFlush();
            red = int(std::count(t, t + n, 0x00FF0000u));
        }
        SelectObject(toDc, wasTo);
        SelectObject(fromDc, wasFrom);
    }
    if (toDc) DeleteDC(toDc);
    if (fromDc) DeleteDC(fromDc);
    if (to) DeleteObject(to);
    if (from) DeleteObject(from);
    return red;
}
// The bitmap the clipboard holds as `format` now, as it is, and the red
// pixels it lets through as a mask (`asMask`; -2: not tried).
BitmapLook clipBitmapNow(UINT format, bool asMask, int* red) {
    BitmapLook out;
    *red = -2;
    bool opened = false;
    for (int i = 0; i < 25 && !opened; ++i) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(20);
    }
    if (!opened) return out;
    if (HANDLE h = GetClipboardData(format)) {
        out = lookAt(h);
        if (asMask) *red = redThroughMask(static_cast<HBITMAP>(h), int(out.width), int(out.height));
    }
    CloseClipboard();
    return out;
}
// A DIB section `w` x `h` at `bpp` bits a pixel with `table` as its colour
// table, each byte of row y `row(y, i)` (i: the byte in the row).
HBITMAP dibWith(int w, int h, WORD bpp, const std::vector<RGBQUAD>& table,
                const std::function<uint8_t(int, int)>& row) {
    std::vector<uint8_t> info(sizeof(BITMAPINFOHEADER) + 256 * sizeof(RGBQUAD));
    auto* bi = reinterpret_cast<BITMAPINFO*>(info.data());
    bi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi->bmiHeader.biWidth = w;
    bi->bmiHeader.biHeight = h;
    bi->bmiHeader.biPlanes = 1;
    bi->bmiHeader.biBitCount = bpp;
    bi->bmiHeader.biCompression = BI_RGB;
    bi->bmiHeader.biClrUsed = DWORD(table.size());
    if (!table.empty()) std::memcpy(bi->bmiColors, table.data(), table.size() * sizeof(RGBQUAD));
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(nullptr, bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) return dib;
    GdiFlush();
    const int stride = ((w * bpp + 31) / 32) * 4;
    auto* px = static_cast<uint8_t*>(bits);
    for (int y = 0; y < h; ++y)
        for (int i = 0; i < stride; ++i) px[y * stride + i] = row(y, i);
    return dib;
}

// A 1-bit bitmap (not a DIB section), 128 x 64, each row 0xF0 repeated:
// four 1 bits, four 0 bits (as a mask: 64 of each row's 128 pixels drawn,
// 4096 in all).
HBITMAP monoBitmap() {
    const std::vector<uint8_t> rows(16 * 64, 0xF0);
    return CreateBitmap(128, 64, 1, 1, rows.data());
}
// Review of #106 r12: a V5 header with colour data of its own, `w` x `h`,
// 32 bits a pixel: BI_BITFIELDS with an alpha mask, a calibrated RGB
// colour space (its end points and gamma) and a rendering intent.
BITMAPV5HEADER v5Header(int w, int h) {
    const auto fx = [](double v) { return FXPT2DOT30(v * double(1 << 30)); };
    BITMAPV5HEADER v{};
    v.bV5Size = sizeof(v);
    v.bV5Width = w;
    v.bV5Height = h;
    v.bV5Planes = 1;
    v.bV5BitCount = 32;
    v.bV5Compression = BI_BITFIELDS;
    v.bV5SizeImage = DWORD(w) * DWORD(h) * 4;
    v.bV5RedMask = 0x00FF0000u;
    v.bV5GreenMask = 0x0000FF00u;
    v.bV5BlueMask = 0x000000FFu;
    v.bV5AlphaMask = 0xFF000000u;
    v.bV5CSType = LCS_CALIBRATED_RGB;
    v.bV5Endpoints.ciexyzRed = {fx(0.4361), fx(0.2225), fx(0.0139)};
    v.bV5Endpoints.ciexyzGreen = {fx(0.3851), fx(0.7169), fx(0.0971)};
    v.bV5Endpoints.ciexyzBlue = {fx(0.1431), fx(0.0606), fx(0.7141)};
    v.bV5GammaRed = 0x00023333u;  // 2.2 (16.16)
    v.bV5GammaGreen = 0x00023333u;
    v.bV5GammaBlue = 0x00023333u;
    v.bV5Intent = LCS_GM_IMAGES;
    return v;
}
// Pixel (x, y) of a V5 test bitmap: 0xAARRGGBB, half alpha.
uint32_t v5Pixel(int x, int y) {
    return 0x80000000u | (uint32_t((x * 4) & 0xFF) << 16) | (uint32_t((y * 8) & 0xFF) << 8) | 0x40u;
}
// Review of #106 r12: a DIB section made from v5Header(w, h), its pixels
// v5Pixel.
HBITMAP dibV5(int w, int h) {
    BITMAPV5HEADER v = v5Header(w, h);
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(nullptr, reinterpret_cast<BITMAPINFO*>(&v), DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) return dib;
    GdiFlush();
    auto* px = static_cast<uint32_t*>(bits);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) px[size_t(y) * size_t(w) + size_t(x)] = v5Pixel(x, y);
    return dib;
}
// Review of #106 r12: the handle the clipboard holds as `format` now
// (null: none, or the clipboard could not be opened).
HANDLE clipHandleNow(UINT format) {
    bool opened = false;
    for (int i = 0; i < 25 && !opened; ++i) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(20);
    }
    if (!opened) return nullptr;
    const HANDLE h = GetClipboardData(format);
    CloseClipboard();
    return h;
}
// Review of #106 r12: two DIBSECTIONs as GetObjectW told them, the same
// field by field.
bool sameDibSection(const DIBSECTION& a, const DIBSECTION& b) {
    const BITMAP& x = a.dsBm;
    const BITMAP& y = b.dsBm;
    return x.bmType == y.bmType && x.bmWidth == y.bmWidth && x.bmHeight == y.bmHeight &&
           x.bmWidthBytes == y.bmWidthBytes && x.bmPlanes == y.bmPlanes && x.bmBitsPixel == y.bmBitsPixel &&
           x.bmBits == y.bmBits && std::memcmp(&a.dsBmih, &b.dsBmih, sizeof(a.dsBmih)) == 0 &&
           std::memcmp(a.dsBitfields, b.dsBitfields, sizeof(a.dsBitfields)) == 0 && a.dshSection == b.dshSection &&
           a.dsOffset == b.dsOffset;
}

// Review of #106 r9: the backup's limit counts bitmaps, metafiles (with
// the metafile picture Windows makes of an enhanced one) and palettes as
// well as the formats in global memory, each before it is copied. A copy
// of long text with one of them, whose formats in global memory fit the
// limit and whose bitmap, metafile or palette fits it too, but not the
// two together, is refused, text and files, before EmptyClipboard: the
// clipboard left as it was (its formats, data, owner and sequence number).
// r8 counted global memory only, and wrote it. With the limit at the two
// together, the backup is taken (a write held back after the empty puts
// it all back, none lost), and text and files are written.
// Review of #106 r11: a bitmap's copy is the same bitmap. Put back, a
// 1-bit bitmap is still 1 bit a pixel, not a DIB section, with the same
// pixels, and as MaskBlt's mask lets through what the source let
// through. Any change (bits a pixel, kind, pixels: r10's copy, in the
// screen's colour format, changed the bits a pixel) fails. A bitmap whose
// copy differs from it is refused, text and files, before EmptyClipboard,
// the clipboard and the bitmap left as they were.
// Review of #106 r12: the bitmaps here are not DIB sections (those are
// refused: testClipboardDibSectionRefused), each put back byte for byte,
// its dimension too (the 32-bit one has one of its own), and counted with
// room for its bits three times while it is copied.
void testClipboardGdiCountsInLimit() {
    int mays = 0, lands = 0;
    auto may = [&] {
        ++mays;
        return true;
    };
    auto land = [&](const std::function<void()>& set) {
        ++lands;
        set();
        return true;
    };
    fw::clip::Landing yes;
    yes.may = may;
    yes.land = [&](const std::function<void()>& set) { return fw::clip::asLanded(land(set)); };
    auto withheld = [&](const std::function<void()>&) {
        ++lands;
        return fw::clip::Landed::withheld;
    };
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::vector<std::wstring> mine{std::wstring(self)};
    // Long enough that its forms in global memory (CF_UNICODETEXT, CF_TEXT,
    // CF_OEMTEXT, CF_LOCALE) outweigh half of each GDI copy below, and the
    // room a bitmap takes while it is copied.
    const std::wstring text(8192, L'r');
    struct Case {
        const char* review;
        const char* name;
        UINT kind;
        std::function<HANDLE()> make;
        WORD bits = 0;  // a bitmap (not a DIB section): its bits a pixel
        int red = -2;   // as a mask: red pixels (-2: not a mask)
    };
    const auto monoRows = [] () -> HANDLE { return monoBitmap(); };
    std::vector<Case> all;
    all.push_back({"r9, r12", "a 32-bit bitmap with a dimension of its own", CF_BITMAP,
                   [] () -> HANDLE {
                       const std::vector<uint32_t> px(64 * 64, 0x336699u);
                       HBITMAP b = CreateBitmap(64, 64, 1, 32, px.data());
                       if (b && !SetBitmapDimensionEx(b, 169, 171, nullptr)) {
                           DeleteObject(b);
                           b = nullptr;
                       }
                       return b;
                   },
                   32, -2});
    all.push_back({"r11", "a 1-bit bitmap (a monochrome mask)", CF_BITMAP, monoRows, 1, 4096});
    all.push_back({"r9", "an enhanced metafile", CF_ENHMETAFILE, [] () -> HANDLE {
                       HDC dc = CreateEnhMetaFileW(nullptr, nullptr, nullptr, nullptr);
                       if (!dc) return nullptr;
                       for (int k = 0; k < 64; ++k) ::Rectangle(dc, k, k, k + 30, k + 40);
                       return CloseEnhMetaFile(dc);
                   }});
    all.push_back({"r9", "a palette", CF_PALETTE, [] () -> HANDLE {
                       std::vector<uint8_t> lp(sizeof(LOGPALETTE) + 256 * sizeof(PALETTEENTRY));
                       auto* pal = reinterpret_cast<LOGPALETTE*>(lp.data());
                       pal->palVersion = 0x300;
                       pal->palNumEntries = 256;
                       PALETTEENTRY* e = pal->palPalEntry;
                       for (int k = 0; k < 256; ++k) e[k] = PALETTEENTRY{BYTE(k), BYTE(255 - k), BYTE(k / 2), 0};
                       return CreatePalette(pal);
                   }});
    int refused = 0, putBack = 0, written = 0, bitmaps = 0, sameBitmaps = 0, masks = 0, sameMasks = 0;
    for (const Case& c : all) {
        HANDLE h = c.make();
        const bool isBitmap = c.kind == CF_BITMAP || c.kind == CF_DSPBITMAP;
        // The source as it is, and as a mask, before the clipboard has it.
        BitmapLook src;
        int srcRed = -2;
        if (isBitmap) {
            CHECK(h != nullptr);
            src = lookAt(h);
            if (c.red != -2) srcRed = redThroughMask(static_cast<HBITMAP>(h), int(src.width), int(src.height));
            CHECK(src.read && !src.dib && src.bits == c.bits && src.planes == 1 && src.table.empty());
        }
        CHECK(h && copyTextWith(text, c.kind, h));
        const BackupBytes b = backupBytesNow();
        const size_t over = b.global + b.gdi / 2;  // each fits, not the two
        const ClipPicture before = clipPicture();
        const DWORD seqBefore = GetClipboardSequenceNumber();
        const HWND holder = GetClipboardOwner();
        bool ok = b.global != 0 && b.gdi != 0 && b.global <= over && b.gdi + b.room <= over &&
                  b.global + b.gdi > over &&
                  std::find(before.formats.begin(), before.formats.end(), c.kind) != before.formats.end();
        fw::clip::backupLimitForTest(over);
        mays = lands = 0;
        fw::clip::TextWrite tw;
        fw::clip::landText("jl r9 refused", tw, may, land);
        const ClipPicture afterText = clipPicture();
        ok = ok && tw.refused && tw.uncopied != 0 && !tw.ok && !tw.wrote && !tw.withheld && !tw.changed &&
             tw.restored == 0 && mays == 1 && lands == 0;
        ok = ok && clipKeeps(before, afterText) && before.formats == afterText.formats &&
             GetClipboardOwner() == holder;
        fw::clip::HeldBack held;
        DWORD fseq = 1;
        const bool wrote = fw::clip::writeFiles(mine, &fseq, yes, &held);
        const ClipPicture afterFiles = clipPicture();
        const DWORD seqAfter = GetClipboardSequenceNumber();
        ok = ok && !wrote && fseq == 0 && held.refused && held.uncopied == tw.uncopied && !held.withheld &&
             !held.changed && !held.wrote && held.restored == 0 && mays == 2 && lands == 0;
        ok = ok && clipKeeps(before, afterFiles) && before.formats == afterFiles.formats &&
             GetClipboardOwner() == holder && !fw::clip::hasFiles() && seqAfter == seqBefore;
        CHECK(ok);
        if (ok) ++refused;
        std::printf("  %s: text with %s: %zu bytes in global memory + %zu in GDI copies (+%zu while copied), "
                    "limit %zu (each under it, not the two): text and files refused (crossed at format 0x%x), "
                    "clipboard untouched (%zu formats; number %lu -> %lu)\n",
                    c.review, c.name, b.global, b.gdi, b.room, over, tw.uncopied, before.formats.size(),
                    (unsigned long)seqBefore, (unsigned long)seqAfter);

        // The limit at the two together (and the room while a bitmap is
        // copied): the backup is taken. A write held back after the empty
        // puts it all back; a bitmap's copy is then on the clipboard.
        const size_t both = b.global + b.gdi + b.room;
        fw::clip::backupLimitForTest(both);
        lands = 0;
        fw::clip::TextWrite back;
        fw::clip::landText("jl r11 held back", back, may, withheld);
        const ClipPicture afterBack = clipPicture();
        bool backOk = back.withheld && !back.refused && back.restored != 0 && back.lost == 0 &&
                      back.formats == before.formats.size() && lands == 1 && clipKeeps(before, afterBack);
        if (isBitmap) {
            // The same bitmap: any change in kind, bits a pixel, dimension
            // or pixels fails; a mask lets through what its source did.
            int red = -2;
            const BitmapLook now = clipBitmapNow(c.kind, c.red != -2, &red);
            const bool same = sameLook(src, now) && !now.dib && now.bits == c.bits;
            ++bitmaps;
            if (same) ++sameBitmaps;
            bool maskOk = true;
            if (c.red != -2) {
                ++masks;
                maskOk = red == srcRed && red == c.red;
                if (maskOk) ++sameMasks;
            }
            backOk = backOk && same && maskOk;
            const size_t samePixels = now.pixels == src.pixels ? now.pixels.size() : 0;
            std::printf("  %s: text with %s, limit %zu: backup taken; held back after the empty, all %zu formats "
                        "put back, lost=%zu; the bitmap put back: %s, %u bits a pixel (was %u), dimension %ldx%ld "
                        "(was %ldx%ld), %zu of %zu bytes of pixels the same",
                        c.review, c.name, both, back.formats, back.lost,
                        now.dib ? "a DIB section" : "not a DIB section", unsigned(now.bits), unsigned(src.bits),
                        long(now.dim.cx), long(now.dim.cy), long(src.dim.cx), long(src.dim.cy), samePixels,
                        src.pixels.size());
            if (c.red != -2)
                std::printf("; as a mask: %d red pixels (its source: %d)", red, srcRed);
            std::printf("\n");
        }
        CHECK(backOk);
        if (backOk) ++putBack;

        // Written, text, then files.
        h = c.make();
        CHECK(h && copyTextWith(text, c.kind, h));
        const BackupBytes again = backupBytesNow();
        fw::clip::backupLimitForTest(again.global + again.gdi + again.room);
        lands = 0;
        fw::clip::TextWrite fits;
        fw::clip::landText("jl r9 fits", fits, may, land);
        bool fit = again.global == b.global && again.gdi == b.gdi && fits.ok && fits.wrote && !fits.refused &&
                   fits.uncopied == 0 && lands == 1 &&
                   fw::clip::readText() == std::optional<std::string>("jl r9 fits");
        h = c.make();
        CHECK(h && copyTextWith(text, c.kind, h));
        fw::clip::HeldBack heldFits;
        fseq = 0;
        fit = fit && fw::clip::writeFiles(mine, &fseq, yes, &heldFits) && !heldFits.refused && fseq != 0 &&
              fw::clip::readFiles() == mine;
        fw::clip::backupLimitForTest(0);
        CHECK(fit);
        if (fit) ++written;
        std::printf("  %s: text with %s, limit %zu (the two together): text and files written\n", c.review, c.name,
                    both);
    }

    // Review of #106 r11: a bitmap whose copy differs from it (as the test
    // hook makes every copy) is refused, text and files, before
    // EmptyClipboard; the clipboard keeps it as it was, still 1 bit a pixel
    // and still a mask.
    HANDLE mono = monoRows();
    CHECK(mono != nullptr);
    const BitmapLook monoSrc = lookAt(mono);
    CHECK(mono && copyTextWith(text, CF_BITMAP, mono));
    const ClipPicture before = clipPicture();
    const DWORD seqBefore = GetClipboardSequenceNumber();
    const HWND holder = GetClipboardOwner();
    fw::clip::bitmapCopyDiffersForTest(true);
    mays = lands = 0;
    fw::clip::TextWrite tw;
    fw::clip::landText("jl r11 differs", tw, may, land);
    fw::clip::HeldBack held;
    DWORD fseq = 1;
    const bool wrote = fw::clip::writeFiles(mine, &fseq, yes, &held);
    fw::clip::bitmapCopyDiffersForTest(false);
    const ClipPicture after = clipPicture();
    const DWORD seqAfter = GetClipboardSequenceNumber();
    int monoRed = -2;
    const BitmapLook monoNow = clipBitmapNow(CF_BITMAP, true, &monoRed);
    const bool differsRefused =
        tw.refused && tw.uncopied == CF_BITMAP && !tw.ok && !tw.wrote && !tw.withheld && !tw.changed &&
        tw.restored == 0 && !wrote && fseq == 0 && held.refused && held.uncopied == CF_BITMAP && !held.wrote &&
        held.restored == 0 && mays == 2 && lands == 0 && clipKeeps(before, after) && before.formats == after.formats &&
        GetClipboardOwner() == holder && seqAfter == seqBefore && sameLook(monoSrc, monoNow) && monoNow.bits == 1 &&
        monoRed == 4096;
    CHECK(differsRefused);
    std::printf("  r11: text with a 1-bit bitmap whose copy differs from it (test hook): text and files refused "
                "before EmptyClipboard (format 0x%x, 0x%x), clipboard untouched (%zu formats; number %lu -> %lu); "
                "the bitmap as it was: %u bits a pixel, as a mask %d red pixels\n",
                tw.uncopied, held.uncopied, before.formats.size(), (unsigned long)seqBefore,
                (unsigned long)seqAfter, unsigned(monoNow.bits), monoRed);

    const int cases = int(all.size());
    CHECK(cases == 4 && refused == cases && putBack == cases && written == cases && bitmaps == 2 &&
          sameBitmaps == 2 && masks == 1 && sameMasks == 1);
    std::printf("  r9-r12: bitmaps (each copied as the same bitmap, byte for byte), metafiles and palettes counted in "
                "the backup's limit: %d of %d refused over it, %d of %d taken and put back whole within it (%d of %d "
                "bitmaps the same: kind, bits a pixel, dimension, pixels; %d of %d masks still masks), %d of %d "
                "written; a copy that differs: %s\n",
                refused, cases, putBack, cases, sameBitmaps, bitmaps, sameMasks, masks, written, cases,
                differsRefused ? "refused" : "NOT refused");
}

// Review of #106 r12: a DIB section on the clipboard is refused, text and
// files, before EmptyClipboard, whatever header it was made from: the
// clipboard is left as it was (the same handle, formats, data, owner and
// sequence number), and so is the DIB section (its DIBSECTION, colour
// table and pixels, and as a mask what it lets through). The backup cannot
// read back its full format (GetObjectW tells a BITMAPINFOHEADER and three
// colour masks, not a V4 or V5 header's colour data), so no copy of it
// could be checked whole; r11 copied the first two here. At the backup's
// own limit: a 1-bit DIB section with two colours of its own, an 8-bit
// display bitmap (CF_DSPBITMAP) with a grey colour table, and a DIB
// section made from a V5 header with colour data (an alpha mask, a
// calibrated colour space with its end points and gamma, an intent).
void testClipboardDibSectionRefused() {
    int mays = 0, lands = 0;
    auto may = [&] {
        ++mays;
        return true;
    };
    auto land = [&](const std::function<void()>& set) {
        ++lands;
        set();
        return true;
    };
    fw::clip::Landing yes;
    yes.may = may;
    yes.land = [&](const std::function<void()>& set) { return fw::clip::asLanded(land(set)); };
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::vector<std::wstring> mine{std::wstring(self)};
    struct Case {
        const char* review;
        const char* name;
        UINT kind;
        std::function<HBITMAP()> make;
        WORD bits;
        size_t colours;  // its colour table's entries
        bool mask;       // checked as MaskBlt's mask too
    };
    std::vector<Case> all;
    // Rows 0x33 and 0xCC in turn.
    all.push_back({"r11", "a 1-bit DIB section with its own two colours", CF_BITMAP,
                   [] {
                       return dibWith(128, 64, 1, {RGBQUAD{0x60, 0x40, 0x20, 0}, RGBQUAD{0xA0, 0xC0, 0xE0, 0}},
                                      [](int y, int) { return uint8_t(y % 2 ? 0xCC : 0x33); });
                   },
                   1, 2, true});
    // Each pixel the grey 2 * x.
    all.push_back({"r11", "an 8-bit display bitmap (CF_DSPBITMAP, a DIB section)", CF_DSPBITMAP,
                   [] {
                       std::vector<RGBQUAD> grey(256);
                       for (int k = 0; k < 256; ++k) grey[k] = RGBQUAD{BYTE(k), BYTE(k), BYTE(k), 0};
                       return dibWith(128, 64, 8, grey, [](int, int x) { return uint8_t(2 * x); });
                   },
                   8, 256, false});
    all.push_back({"r12", "a DIB section made from a V5 header with colour data", CF_BITMAP,
                   [] { return dibV5(64, 32); }, 32, 0, false});
    fw::clip::backupLimitForTest(0);
    int refused = 0;
    for (const Case& c : all) {
        HBITMAP h = c.make();
        CHECK(h != nullptr);
        if (!h) continue;
        DIBSECTION ds{};
        const bool isDib = GetObjectW(h, int(sizeof(ds)), &ds) == int(sizeof(ds));
        const BitmapLook src = lookAt(h);
        const int srcRed = c.mask ? redThroughMask(h, int(src.width), int(src.height)) : -2;
        CHECK(isDib && src.read && src.dib && src.bits == c.bits && src.table.size() == c.colours);
        CHECK(copyTextWith(L"jl r12 DIB section", c.kind, h));
        const ClipPicture before = clipPicture(CF_DIBV5);
        const DWORD seqBefore = GetClipboardSequenceNumber();
        const HWND holder = GetClipboardOwner();
        mays = lands = 0;
        fw::clip::TextWrite tw;
        fw::clip::landText("jl r12 refused", tw, may, land);
        fw::clip::HeldBack held;
        DWORD fseq = 1;
        const bool wrote = fw::clip::writeFiles(mine, &fseq, yes, &held);
        const ClipPicture after = clipPicture(CF_DIBV5);
        const DWORD seqAfter = GetClipboardSequenceNumber();
        int red = -2;
        const BitmapLook now = clipBitmapNow(c.kind, c.mask, &red);
        DIBSECTION dsNow{};
        const bool sameDs =
            GetObjectW(h, int(sizeof(dsNow)), &dsNow) == int(sizeof(dsNow)) && sameDibSection(ds, dsNow);
        const bool sameHandle = clipHandleNow(c.kind) == h;
        const bool ok = tw.refused && tw.uncopied == c.kind && !tw.ok && !tw.wrote && !tw.withheld && !tw.changed &&
                        tw.restored == 0 && !wrote && fseq == 0 && held.refused && held.uncopied == c.kind &&
                        !held.withheld && !held.wrote && held.restored == 0 && mays == 2 && lands == 0 &&
                        clipKeeps(before, after) && before.formats == after.formats &&
                        GetClipboardOwner() == holder && seqAfter == seqBefore && sameHandle && sameDs &&
                        sameLook(src, now) && red == srcRed;
        CHECK(ok);
        if (ok) ++refused;
        const size_t samePixels = now.pixels == src.pixels ? now.pixels.size() : 0;
        std::printf("  %s: text with %s (%u bits a pixel, compression %lu, %zu colours): text and files refused "
                    "before EmptyClipboard (format 0x%x, 0x%x), clipboard untouched (%zu formats, its handle the "
                    "same: %s; number %lu -> %lu); the DIB section as it was: DIBSECTION the same: %s, %zu of %zu "
                    "bytes of pixels the same",
                    c.review, c.name, unsigned(src.bits), (unsigned long)ds.dsBmih.biCompression, src.table.size(),
                    tw.uncopied, held.uncopied, before.formats.size(), sameHandle ? "yes" : "no",
                    (unsigned long)seqBefore, (unsigned long)seqAfter, sameDs ? "yes" : "no", samePixels,
                    src.pixels.size());
        if (c.mask) std::printf("; as a mask: %d red pixels (before: %d)", red, srcRed);
        std::printf("\n");
    }
    const int cases = int(all.size());
    CHECK(cases == 3 && refused == cases);
    std::printf("  r12: DIB sections (their full format cannot be read back) refused before EmptyClipboard, the "
                "clipboard and the DIB section untouched: %d of %d\n",
                refused, cases);
}

// Review of #106 r12: a DIB in global memory with colour data of its own
// (CF_DIBV5: a V5 header with an alpha mask, a calibrated RGB colour space
// with its end points and gamma, and an intent) is copied as bytes. A
// write held back after EmptyClipboard puts it back byte for byte, its
// colour data with it, and every other format (among them the bitmap and
// the DIB Windows makes of it), none lost: text, then files. Were a form
// Windows makes of it one the backup cannot copy (its bitmap a DIB
// section), the write would be refused instead, the clipboard left as it
// was; either passes, and the line says which, with the format.
void testClipboardDibV5KeepsColour() {
    int lands = 0;
    auto may = [] { return true; };
    auto withheld = [&](const std::function<void()>&) {
        ++lands;
        return fw::clip::Landed::withheld;
    };
    fw::clip::Landing no;
    no.may = may;
    no.land = withheld;
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::vector<std::wstring> mine{std::wstring(self)};
    const int w = 64, h = 32;
    const BITMAPV5HEADER v5 = v5Header(w, h);
    std::vector<uint8_t> block(sizeof(v5) + size_t(w) * size_t(h) * 4);
    std::memcpy(block.data(), &v5, sizeof(v5));
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const uint32_t p = v5Pixel(x, y);
            std::memcpy(block.data() + sizeof(v5) + (size_t(y) * size_t(w) + size_t(x)) * 4, &p, sizeof(p));
        }
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, block.size());
    if (g) {
        if (void* p = GlobalLock(g)) {
            std::memcpy(p, block.data(), block.size());
            GlobalUnlock(g);
        }
    }
    CHECK(g && copyTextWith(L"jl r12 V5 text", CF_DIBV5, g));
    // The clipboard's CF_DIBV5 is the block, byte for byte.
    const auto holdsBlock = [&](const ClipPicture& p) {
        const auto it = p.data.find(CF_DIBV5);
        return it != p.data.end() && it->second.size() >= block.size() &&
               std::equal(block.begin(), block.end(), it->second.begin());
    };
    const auto headerOf = [](const ClipPicture& p) {
        BITMAPV5HEADER v{};
        const auto it = p.data.find(CF_DIBV5);
        if (it != p.data.end() && it->second.size() >= sizeof(v)) std::memcpy(&v, it->second.data(), sizeof(v));
        return v;
    };
    fw::clip::backupLimitForTest(0);
    const ClipPicture before = clipPicture(CF_DIBV5);
    const DWORD seqBefore = GetClipboardSequenceNumber();
    const bool made = holdsBlock(before) &&
                      std::find(before.formats.begin(), before.formats.end(), UINT(CF_BITMAP)) != before.formats.end();
    CHECK(made);
    lands = 0;
    fw::clip::TextWrite tw;
    fw::clip::landText("jl r12 V5 held back", tw, may, withheld);
    const ClipPicture afterText = clipPicture(CF_DIBV5);
    const bool textBack = tw.withheld && !tw.refused && tw.restored != 0 && tw.lost == 0 &&
                          tw.formats == before.formats.size() && lands == 1 && clipKeeps(before, afterText);
    const bool textRefused = tw.refused && tw.uncopied != 0 && !tw.withheld && tw.restored == 0 &&
                             lands == 0 && clipKeeps(before, afterText) && before.formats == afterText.formats &&
                             GetClipboardSequenceNumber() == seqBefore;
    lands = 0;
    const ClipPicture mid = clipPicture(CF_DIBV5);
    fw::clip::HeldBack held;
    DWORD fseq = 1;
    const bool wrote = fw::clip::writeFiles(mine, &fseq, no, &held);
    const ClipPicture afterFiles = clipPicture(CF_DIBV5);
    const bool filesBack = !wrote && fseq == 0 && held.withheld && !held.refused && held.restored != 0 &&
                           held.lost == 0 && held.formats == mid.formats.size() && lands == 1 &&
                           clipKeeps(mid, afterFiles) && !fw::clip::hasFiles();
    const bool filesRefused = !wrote && fseq == 0 && held.refused && held.uncopied == tw.uncopied && !held.withheld &&
                              held.restored == 0 && lands == 0 && clipKeeps(mid, afterFiles) &&
                              mid.formats == afterFiles.formats;
    const BITMAPV5HEADER now = headerOf(afterFiles);
    const bool colour = holdsBlock(afterText) && holdsBlock(afterFiles) && now.bV5CSType == v5.bV5CSType &&
                        now.bV5AlphaMask == v5.bV5AlphaMask &&
                        std::memcmp(&now.bV5Endpoints, &v5.bV5Endpoints, sizeof(v5.bV5Endpoints)) == 0 &&
                        now.bV5GammaRed == v5.bV5GammaRed && now.bV5GammaGreen == v5.bV5GammaGreen &&
                        now.bV5GammaBlue == v5.bV5GammaBlue && now.bV5Intent == v5.bV5Intent;
    const bool putBack = textBack && filesBack;
    const bool refused = textRefused && filesRefused;
    CHECK(made && colour && (putBack || refused));
    std::printf("  r12: text with a DIB in global memory with colour data (CF_DIBV5, %zu bytes: a V5 header, alpha "
                "mask 0x%08lx, colour space %lu with end points and gamma 0x%08lx, intent %lu; %zu formats with "
                "what Windows makes of it): a write held back after the empty: %s (text: formats=%zu lost=%zu "
                "uncopied=0x%x; files: formats=%zu lost=%zu uncopied=0x%x); CF_DIBV5 the same byte for byte, its "
                "colour data too: %s\n",
                block.size(), (unsigned long)now.bV5AlphaMask, (unsigned long)now.bV5CSType,
                (unsigned long)now.bV5GammaRed, (unsigned long)now.bV5Intent, before.formats.size(),
                putBack   ? "all put back"
                : refused ? "refused before EmptyClipboard, clipboard untouched"
                          : "NEITHER put back nor refused",
                tw.formats, tw.lost, tw.uncopied, held.formats, held.lost, held.uncopied, colour ? "yes" : "no");
}

// Review of #106 r12: the bitmap on the clipboard is another process's
// (this test run again as --clip-owner), copied there with text. A DIB
// section made from a V5 header with colour data: text and files refused
// before EmptyClipboard (format CF_BITMAP), the clipboard left as it was
// (the same handle, formats, data, owner and sequence number), and that
// process finds its DIB section still there as it was (exit 0). A 1-bit
// bitmap (not a DIB section): the backup copies it, and a write held back
// after the empty puts everything back, none lost, the bitmap a copy byte
// for byte: still 1 bit a pixel, not a DIB section, its 1024 bytes all
// 0xF0, and as a mask 4096 red pixels.
void testClipboardOtherProcess() {
    int mays = 0, lands = 0;
    auto may = [&] {
        ++mays;
        return true;
    };
    auto land = [&](const std::function<void()>& set) {
        ++lands;
        set();
        return true;
    };
    auto withheld = [&](const std::function<void()>&) {
        ++lands;
        return fw::clip::Landed::withheld;
    };
    fw::clip::Landing yes;
    yes.may = may;
    yes.land = [&](const std::function<void()>& set) { return fw::clip::asLanded(land(set)); };
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::vector<std::wstring> mine{std::wstring(self)};
    fw::clip::backupLimitForTest(0);
    int passed = 0;
    for (const wchar_t* kindName : {L"dib", L"mono"}) {
        const std::wstring kind(kindName);
        const bool dib = kind == L"dib";
        const std::wstring tag = std::to_wstring(GetCurrentProcessId()) + L"." + kind;
        const std::wstring readyName = L"Local\\JerisLinkHostTest.ClipReady." + tag,
                           goName = L"Local\\JerisLinkHostTest.ClipGo." + tag;
        HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, readyName.c_str());
        HANDLE go = CreateEventW(nullptr, TRUE, FALSE, goName.c_str());
        CHECK(ready && go);
        std::wstring cmd = L"\"" + std::wstring(self) + L"\" --clip-owner " + kind + L" " + readyName + L" " + goName;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        const bool started = ready && go &&
                             CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si,
                                            &pi) != FALSE;
        CHECK(started);
        const bool set = started && WaitForSingleObject(ready, 15000) == WAIT_OBJECT_0;
        CHECK(set);
        bool ok = false;
        size_t formats = 0;
        DWORD seqBefore = 0, seqAfter = 0;
        fw::clip::TextWrite tw;
        fw::clip::HeldBack held;
        BitmapLook now;
        int red = -2;
        bool sameHandle = false, allF0 = false;
        if (set) {
            const ClipPicture before = clipPicture();
            formats = before.formats.size();
            seqBefore = GetClipboardSequenceNumber();
            const HWND holder = GetClipboardOwner();
            const HANDLE theirs = clipHandleNow(CF_BITMAP);
            mays = lands = 0;
            if (dib) {
                fw::clip::landText("jl r12 other process refused", tw, may, land);
                DWORD fseq = 1;
                const bool wrote = fw::clip::writeFiles(mine, &fseq, yes, &held);
                const ClipPicture after = clipPicture();
                seqAfter = GetClipboardSequenceNumber();
                sameHandle = theirs != nullptr && clipHandleNow(CF_BITMAP) == theirs;
                ok = tw.refused && tw.uncopied == CF_BITMAP && !tw.ok && !tw.wrote && !tw.withheld && !tw.changed &&
                     tw.restored == 0 && !wrote && fseq == 0 && held.refused && held.uncopied == CF_BITMAP &&
                     !held.withheld && !held.wrote && held.restored == 0 && mays == 2 && lands == 0 &&
                     clipKeeps(before, after) && before.formats == after.formats && GetClipboardOwner() == holder &&
                     seqAfter == seqBefore && sameHandle;
            } else {
                fw::clip::landText("jl r12 other process held back", tw, may, withheld);
                const ClipPicture after = clipPicture();
                seqAfter = GetClipboardSequenceNumber();
                now = clipBitmapNow(CF_BITMAP, true, &red);
                const HANDLE ours = clipHandleNow(CF_BITMAP);
                sameHandle = theirs != nullptr && ours == theirs;
                allF0 = now.pixels.size() == 1024 &&
                        std::all_of(now.pixels.begin(), now.pixels.end(), [](uint8_t b) { return b == 0xF0; });
                ok = theirs != nullptr && tw.withheld && !tw.refused && tw.restored != 0 && tw.restored == seqAfter &&
                     tw.lost == 0 && tw.formats == formats && lands == 1 && clipKeeps(before, after) && now.read &&
                     !now.dib && now.bits == 1 && now.planes == 1 && now.width == 128 && now.height == 64 && allF0 &&
                     red == 4096 && ours != nullptr && !sameHandle;
            }
        }
        if (go) SetEvent(go);
        DWORD code = 99;
        if (started) {
            if (WaitForSingleObject(pi.hProcess, 10000) != WAIT_OBJECT_0) {
                TerminateProcess(pi.hProcess, 98);
                WaitForSingleObject(pi.hProcess, 5000);
            }
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        if (ready) CloseHandle(ready);
        if (go) CloseHandle(go);
        ok = ok && code == 0;
        CHECK(ok);
        if (ok) ++passed;
        if (dib)
            std::printf("  r12: text with another process's DIB section (made from a V5 header with colour data): "
                        "text and files refused before EmptyClipboard (format 0x%x, 0x%x), clipboard untouched (%zu "
                        "formats, its handle the same: %s; number %lu -> %lu); that process found its DIB section "
                        "there as it was (exit %lu)\n",
                        tw.uncopied, held.uncopied, formats, sameHandle ? "yes" : "no", (unsigned long)seqBefore,
                        (unsigned long)seqAfter, (unsigned long)code);
        else
            std::printf("  r12: text with another process's 1-bit bitmap: backup taken; held back after the empty, "
                        "all %zu formats put back, lost=%zu; the bitmap put back a copy (its handle new: %s): %s, %u "
                        "bits a pixel, %zu bytes of pixels, all 0xF0: %s; as a mask %d red pixels (that process: "
                        "exit %lu)\n",
                        tw.formats, tw.lost, sameHandle ? "no" : "yes",
                        now.dib ? "a DIB section" : "not a DIB section", unsigned(now.bits), now.pixels.size(),
                        allF0 ? "yes" : "no", red, (unsigned long)code);
    }
    CHECK(passed == 2);
    std::printf("  r12: another process's bitmap: %d of 2 as required (its DIB section refused, untouched; its "
                "1-bit bitmap put back byte for byte)\n",
                passed);
}

// --clip-owner <dib|mono> <ready event> <go event> (review of #106 r12): a
// copy of text with a bitmap from this process, not the test's, set with
// no window: a DIB section made from a V5 header with colour data (dib) or
// a 1-bit bitmap, rows 0xF0 (mono). Sets `ready` once it is on the
// clipboard, then waits for `go` (30 s). dib: exit 0 when the clipboard
// still holds that DIB section, its number unmoved and its DIBSECTION and
// pixels as they were; the clipboard is emptied before this process ends,
// so no DIB section of a process that is gone is left on it. mono: exit 0
// once told. Else: 2 (arguments), 3 (events), 4 (the bitmap), 5 (the
// copy), 6 (no go), 7 (no longer on the clipboard), 8 (changed).
int runClipOwnerChild(const std::wstring& kind, const std::wstring& ready, const std::wstring& go) {
    const bool dib = kind == L"dib";
    if (!dib && kind != L"mono") return 2;
    HANDLE readyEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, ready.c_str());
    HANDLE goEvent = OpenEventW(SYNCHRONIZE, FALSE, go.c_str());
    if (!readyEvent || !goEvent) return 3;
    HBITMAP h = dib ? dibV5(64, 32) : monoBitmap();
    if (!h) return 4;
    DIBSECTION ds{};
    const int got = GetObjectW(h, int(sizeof(ds)), &ds);
    const BitmapLook was = lookAt(h);
    if (!was.read || (got == int(sizeof(ds))) != dib) return 4;
    if (!copyTextWith(L"jl r12 another process's copy", CF_BITMAP, h)) return 5;
    const DWORD seq = GetClipboardSequenceNumber();
    SetEvent(readyEvent);
    if (WaitForSingleObject(goEvent, 30000) != WAIT_OBJECT_0) return 6;
    if (!dib) return 0;
    const bool held = clipHandleNow(CF_BITMAP) == h && GetClipboardSequenceNumber() == seq;
    DIBSECTION now{};
    const bool same = held && GetObjectW(h, int(sizeof(now)), &now) == int(sizeof(now)) && sameDibSection(ds, now) &&
                      sameLook(was, lookAt(h));
    if (held && OpenClipboard(nullptr)) {
        EmptyClipboard();
        CloseClipboard();
    }
    return !held ? 7 : !same ? 8 : 0;
}

// Review of #106 r8 (item 2): the backup reads every format and may wait
// on a program that renders one late; a takeover or a lock meanwhile is
// seen by the checks made again after it, before EmptyClipboard: nothing
// of the old viewer's lands and nothing is emptied (the program still owns
// the clipboard, with its text and its late format as it rendered it).
// Text with the checks as serveClipboard makes them, files with
// clip::viewerLanding as serveFiles makes them; the desktop gate is a
// stand-in that says no once "locked". r7 checked only before the backup,
// so such a write emptied the clipboard, then put it back.
void testClipboardRecheckAfterBackup() {
    namespace au = jlh::auth;
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    au::SessionBroker b(
        [](const au::Key&) -> std::shared_ptr<const au::UdpTags> { return std::make_shared<NoUdpTags>(); }, {});
    au::VoidFence fence;
    b.onVoid([&] { fence.voided(); });
    au::Key k1, k2, k3;
    k1.fill(1);
    k2.fill(2);
    k3.fill(3);
    au::SessionId s1, s2, s3;
    s1.fill(1);
    s2.fill(2);
    s3.fill(3);
    const auto pol = b.policyGeneration();
    const auto a = b.admit("100.64.0.1", au::Channel::Control, k1, s1, std::nullopt, false, pol, {});
    const auto clipA = b.admit("100.64.0.1", au::Channel::Clipboard, std::nullopt, std::nullopt, s1, false, pol, {});
    CHECK(a.refused == au::SessionBroker::Refusal::None && clipA.refused == au::SessionBroker::Refusal::None);
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const UINT lateFmt = RegisterClipboardFormatW(L"JerisLinkTestLate");
    const std::vector<uint8_t> lb = LateRenderer::lateBytes();
    constexpr DWORD kRenderMs = 300;
    std::atomic<bool> locked{false};
    struct Case {
        bool voided = false;
        int mays = 0, desks = 0, lands = 0, renders = 0;
        bool heldBack = false;   // withheld, nothing written, nothing put back
        bool untouched = false;  // the program's: owner, text, late format as rendered
    };
    auto untouched = [&](const LateRenderer& late, const char* copied) {
        const std::vector<uint8_t> d = clipDataNow(lateFmt);
        return GetClipboardOwner() == late.hwnd() && fw::clip::readText() == std::optional<std::string>(copied) &&
               d.size() >= lb.size() && std::equal(lb.begin(), lb.end(), d.begin()) && !fw::clip::hasFiles();
    };
    auto textCase = [&](uint64_t token, const char* copied, const std::function<void()>& during) {
        Case c;
        locked = false;
        LateRenderer late(copied, kRenderMs, nullptr, lateFmt, true, during);
        CHECK(late.start());
        const auto live = [&] { return b.live(token); };
        CHECK(live());  // as the frame came in
        fw::clip::TextWrite tw;
        fw::clip::landText(
            "jl r8 old viewer", tw,
            [&] {
                ++c.mays;
                if (!live()) {
                    c.voided = true;
                    return false;
                }
                ++c.desks;
                return !locked.load();
            },
            [&](const std::function<void()>& set) {
                ++c.lands;
                bool ran = false;
                if (!fence.whileLive(live, [&] {
                        set();
                        ran = true;
                    }))
                    c.voided = true;
                return ran;
            });
        c.heldBack = tw.withheld && !tw.ok && !tw.wrote && tw.restored == 0 && !tw.refused && !tw.changed;
        c.untouched = untouched(late, copied);
        c.renders = late.renders();
        late.stop();
        return c;
    };
    auto filesCase = [&](uint64_t token, const char* copied, const std::function<void()>& during) {
        Case c;
        locked = false;
        LateRenderer late(copied, kRenderMs, nullptr, lateFmt, true, during);
        CHECK(late.start());
        CHECK(b.live(token));  // as the paste's upload finished
        const fw::clip::Landing l = fw::clip::viewerLanding(
            fence, [&b, token] { return b.live(token); },
            [&] {
                ++c.desks;
                return !locked.load();
            },
            [&](const std::function<void()>& set) {
                ++c.lands;
                set();
                return true;
            },
            &c.voided);
        fw::clip::HeldBack held;
        DWORD seq = 1;
        const bool wrote = fw::clip::writeFiles({std::wstring(self) + L".r8-old-viewer"}, &seq, l, &held);
        c.heldBack = !wrote && seq == 0 && held.withheld && !held.wrote && held.restored == 0 && !held.refused &&
                     !held.changed;
        c.untouched = untouched(late, copied);
        c.renders = late.renders();
        late.stop();
        return c;
    };
    int passed = 0;
    // 1. Text, a takeover during the backup.
    std::optional<au::SessionBroker::Admitted> nb, nc;
    double takeoverText = -1.0, takeoverFiles = -1.0;
    Case c = textCase(clipA.token, "jl r8 renderer text takeover", [&] {
        const auto t0 = Clock::now();
        nb = b.admit("100.64.0.2", au::Channel::Control, k2, s2, std::nullopt, false, pol, {});
        takeoverText = ms(Clock::now() - t0);
    });
    bool ok = nb && nb->refused == au::SessionBroker::Refusal::None && !b.live(clipA.token) && fence.voids() == 1;
    ok = ok && c.voided && c.mays == 2 && c.desks == 1 && c.lands == 0 && c.renders == 1 && c.heldBack &&
         c.untouched && takeoverText < kRenderMs / 2.0;
    CHECK(ok);
    if (ok) ++passed;
    // 2. Text, a lock during the backup.
    const auto clipB = b.admit("100.64.0.2", au::Channel::Clipboard, std::nullopt, std::nullopt, s2, false, pol, {});
    CHECK(clipB.refused == au::SessionBroker::Refusal::None);
    c = textCase(clipB.token, "jl r8 renderer text lock", [&] { locked = true; });
    ok = !c.voided && c.mays == 2 && c.desks == 2 && c.lands == 0 && c.renders == 1 && c.heldBack && c.untouched &&
         b.live(clipB.token);
    CHECK(ok);
    if (ok) ++passed;
    // 3. Files, a lock during the backup.
    const auto fileB = b.admit("100.64.0.2", au::Channel::File, std::nullopt, std::nullopt, s2, false, pol, {});
    CHECK(fileB.refused == au::SessionBroker::Refusal::None);
    c = filesCase(fileB.token, "jl r8 renderer files lock", [&] { locked = true; });
    ok = !c.voided && c.desks == 2 && c.lands == 0 && c.renders == 1 && c.heldBack && c.untouched &&
         b.live(fileB.token);
    CHECK(ok);
    if (ok) ++passed;
    // 4. Files, a takeover during the backup.
    c = filesCase(fileB.token, "jl r8 renderer files takeover", [&] {
        const auto t0 = Clock::now();
        nc = b.admit("100.64.0.3", au::Channel::Control, k3, s3, std::nullopt, false, pol, {});
        takeoverFiles = ms(Clock::now() - t0);
    });
    ok = nc && nc->refused == au::SessionBroker::Refusal::None && !b.live(fileB.token) && fence.voids() == 2;
    ok = ok && c.voided && c.desks == 1 && c.lands == 0 && c.renders == 1 && c.heldBack && c.untouched &&
         takeoverFiles < kRenderMs / 2.0;
    CHECK(ok);
    if (ok) ++passed;
    std::printf("  r8: takeover or lock while the backup waited on a %lu ms late render: held back at the check "
                "after it, nothing emptied (the program's text and late format kept, it still the owner): %d of 4 "
                "(text and files; takeovers took %.1f and %.1f ms)\n",
                (unsigned long)kRenderMs, passed, takeoverText, takeoverFiles);
    b.flushClosesForTest();
    b.end(a.token);
    b.end(clipA.token);
    b.end(clipB.token);
    b.end(fileB.token);
    if (nb) b.end(nb->token);
    if (nc) b.end(nc->token);
}

// Review of #106 r8 (item 3): land() sets the write, then finds the
// desktop changed (desktopgate::Commit::changed, as landedOf maps it for
// the host). In that same open, before CloseClipboard, the write is taken
// back: the clipboard emptied again and all it held put back, every
// format, for text (replaceTextIfUnchanged) and files (writeFiles, through
// clip::viewerLanding as serveFiles builds it): over a rich copy, files
// over files, text over files. No program can see the write: the clipboard
// is never closed with it on. r7 took text back as text only and files by
// emptying, each in a second open after the write was out.
void testClipboardChangedTakesBack() {
    const HWND owner = fw::clip::ownerWindow();
    enum class GateAnswer { committed, withheld, changed };  // desktopgate::Commit's names
    CHECK(fw::clip::landedOf(GateAnswer::committed) == fw::clip::Landed::landed);
    CHECK(fw::clip::landedOf(GateAnswer::withheld) == fw::clip::Landed::withheld);
    CHECK(fw::clip::landedOf(GateAnswer::changed) == fw::clip::Landed::changed);
    const UINT own = RegisterClipboardFormatW(L"JerisLinkTestRich");
    const std::vector<uint8_t> ownBytes{'j', 'l', 0, 8, 0xFE, 'c', 'h', 'g'};
    int mays = 0, lands = 0;
    auto may = [&] {
        ++mays;
        return true;
    };
    auto changed = [&](const std::function<void()>& set) {
        ++lands;
        set();
        return fw::clip::landedOf(GateAnswer::changed);
    };
    jlh::auth::VoidFence fence;
    const fw::clip::Landing filesChanged = fw::clip::viewerLanding(
        fence, [] { return true; },
        [&] {
            ++mays;
            return true;
        },
        changed);
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::vector<std::wstring> mine{std::wstring(self)};
    const std::vector<std::wstring> theirs{std::wstring(self) + L".r8-changed"};
    int cases = 0, kept = 0;
    // 1. Text over a rich copy.
    CHECK(copyRich(own, ownBytes));
    ClipPicture rich = clipPicture();
    const size_t formats = rich.formats.size();
    DWORD seq = GetClipboardSequenceNumber();
    fw::clip::TextWrite tw;
    fw::clip::landText("jl r8 changed", tw, may, changed);
    ++cases;
    CHECK(tw.changed && tw.wrote && !tw.ok && !tw.withheld && tw.seq == 0 && tw.restored != 0 && tw.restored != seq);
    CHECK(tw.restored == GetClipboardSequenceNumber() && tw.lost == 0 && tw.formats == formats &&
          GetClipboardOwner() == owner);
    if (clipKeeps(rich, clipPicture())) ++kept;
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r7 rich text"));
    // 2. Files over a rich copy.
    CHECK(copyRich(own, ownBytes));
    rich = clipPicture();
    seq = GetClipboardSequenceNumber();
    fw::clip::HeldBack held;
    DWORD fseq = 1;
    CHECK(!fw::clip::writeFiles(theirs, &fseq, filesChanged, &held));
    ++cases;
    CHECK(held.changed && held.wrote && !held.withheld && fseq == 0 && held.restored != 0 && held.restored != seq);
    CHECK(held.restored == GetClipboardSequenceNumber() && held.lost == 0 && held.formats == rich.formats.size() &&
          !fw::clip::hasFiles());
    if (clipKeeps(rich, clipPicture())) ++kept;
    // 3. Files over files.
    CHECK(fw::clip::writeFiles(mine));
    const ClipPicture files = clipPicture();
    CHECK(!fw::clip::writeFiles(theirs, &fseq, filesChanged, &held));
    ++cases;
    CHECK(held.changed && held.wrote && held.restored != 0 && held.lost == 0 && fw::clip::readFiles() == mine);
    if (clipKeeps(files, clipPicture())) ++kept;
    // 4. Text over files.
    fw::clip::landText("jl r8 changed over files", tw, may, changed);
    ++cases;
    CHECK(tw.changed && tw.wrote && tw.restored != 0 && tw.lost == 0 && !tw.before &&
          fw::clip::readFiles() == mine && !fw::clip::readText());
    if (clipKeeps(files, clipPicture())) ++kept;
    // 5. The text already there: nothing written, nothing to take back.
    CHECK(fw::clip::writeText("jl r8 same"));
    seq = GetClipboardSequenceNumber();
    fw::clip::landText("jl r8 same", tw, may, changed);
    const bool sameUntouched = tw.changed && !tw.wrote && !tw.ok && tw.restored == 0 &&
                               GetClipboardSequenceNumber() == seq &&
                               fw::clip::readText() == std::optional<std::string>("jl r8 same");
    CHECK(sameUntouched);
    // 6. On the way back SetClipboardData refuses one format: counted.
    CHECK(copyRich(own, ownBytes));
    rich = clipPicture();
    fw::clip::failRestoreForTest(own);
    fw::clip::landText("jl r8 changed, one lost", tw, may, changed);
    fw::clip::failRestoreForTest(0);
    const ClipPicture partial = clipPicture();
    const bool lostOne = tw.changed && tw.restored != 0 && tw.lost == 1 && tw.formats == rich.formats.size() &&
                         clipKeeps(withoutFormat(rich, own), partial) &&
                         std::find(partial.formats.begin(), partial.formats.end(), own) == partial.formats.end();
    CHECK(lostOne && fw::clip::readText() == std::optional<std::string>("jl r7 rich text"));
    CHECK(cases == 4 && kept == 4 && lands == 6 && mays == 10);
    std::printf("  r8: desktop changed once the write was set: taken back in the same open, all put back: %d of %d "
                "(text and files, a rich copy of %zu formats, files); text already there: untouched %d; one format "
                "refused on the way back: lost=%zu recorded\n",
                kept, cases, formats, sameUntouched ? 1 : 0, tw.lost);
}

// --clipboard: the real clipboard of this session.
int runClipboard() {
    const auto before = fw::clip::readText();
    // Why r1's text and CF_HDROP writes worked: OpenClipboard(NULL), then
    // EmptyClipboard leaves the clipboard with no owner, yet SetClipboardData
    // with the data in hand still succeeds. Delayed rendering (no data, the
    // owner renders on request) is what needs an owner.
    bool opened = false;
    for (int i = 0; i < 25 && !opened; ++i) {
        opened = OpenClipboard(nullptr) != FALSE;
        if (!opened) Sleep(20);
    }
    CHECK(opened);
    if (opened) {
        CHECK(EmptyClipboard());
        const HWND ownerAfterEmpty = GetClipboardOwner();
        const std::wstring t = L"jl-null-owner";
        HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (t.size() + 1) * sizeof(wchar_t));
        if (g) {
            std::memcpy(GlobalLock(g), t.c_str(), (t.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(g);
        }
        SetLastError(0);
        const HANDLE withData = SetClipboardData(CF_UNICODETEXT, g);
        const DWORD dataErr = GetLastError();
        if (!withData && g) GlobalFree(g);
        SetLastError(0);
        const HANDLE delayed = SetClipboardData(RegisterClipboardFormatW(L"JerisLinkTestDelayed"), nullptr);
        const DWORD delayedErr = GetLastError();
        const HWND ownerAfterSet = GetClipboardOwner();
        CloseClipboard();
        std::printf("  null-owner open: owner after EmptyClipboard=%p, SetClipboardData(text)=%s err=%lu, "
                    "delayed SetClipboardData=%s err=%lu, owner after=%p\n",
                    (void*)ownerAfterEmpty, withData ? "ok" : "failed", (unsigned long)dataErr,
                    delayed ? "ok" : "failed", (unsigned long)delayedErr, (void*)ownerAfterSet);
        CHECK(ownerAfterEmpty == nullptr);
        CHECK(withData != nullptr);
        CHECK(fw::clip::readText() == std::optional<std::string>("jl-null-owner"));
        CHECK(GetClipboardOwner() == nullptr);
    }
    // The host's way: its own window owns what it writes.
    const HWND w = fw::clip::ownerWindow();
    CHECK(w != nullptr);
    const std::string text = "jl owner \xE2\x9C\x93";
    CHECK(fw::clip::writeText(text));
    CHECK(w && GetClipboardOwner() == w);
    CHECK(fw::clip::readText() == std::optional<std::string>(text));
    wchar_t self[MAX_PATH + 1] = {};
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::vector<std::wstring> paths = {std::wstring(self), L"C:\\Windows\\win.ini"};
    CHECK(fw::clip::writeFiles(paths));
    CHECK(w && GetClipboardOwner() == w);
    CHECK(fw::clip::hasFiles());
    CHECK(fw::clip::readFiles() == paths);
    DWORD ownerPid = 0;
    GetWindowThreadProcessId(GetClipboardOwner(), &ownerPid);
    std::printf("  host way: owner=%p (pid %lu, this pid %lu), text and CF_HDROP read back\n", (void*)GetClipboardOwner(),
                (unsigned long)ownerPid, (unsigned long)GetCurrentProcessId());
    // Review of #106 r3 (item 3): undoWrite takes back the host's own write
    // (and puts the text before back), and leaves a copy made since.
    DWORD seq = 0;
    CHECK(fw::clip::writeText("jl undo one", &seq) && seq != 0 && seq == GetClipboardSequenceNumber());
    const std::optional<std::string> prior("jl prior");
    CHECK(fw::clip::undoWrite(seq, &prior) == fw::clip::Undo::done);
    CHECK(fw::clip::readText() == prior);
    CHECK(fw::clip::writeText("jl undo two", &seq) && seq != 0);
    CHECK(fw::clip::undoWrite(seq, nullptr) == fw::clip::Undo::done);
    CHECK(!fw::clip::readText());
    // Another write after the host's (here a NULL-owner one, as another
    // program's): skipped, that copy stays.
    CHECK(fw::clip::writeText("jl undo three", &seq) && seq != 0);
    bool open2 = false;
    for (int i = 0; i < 25 && !open2; ++i) {
        open2 = OpenClipboard(nullptr) != FALSE;
        if (!open2) Sleep(20);
    }
    CHECK(open2);
    if (open2) {
        EmptyClipboard();
        const std::wstring t = L"jl someone else";
        HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (t.size() + 1) * sizeof(wchar_t));
        if (g) {
            std::memcpy(GlobalLock(g), t.c_str(), (t.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(g);
            if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
        }
        CloseClipboard();
        CHECK(fw::clip::undoWrite(seq, &prior) == fw::clip::Undo::skipped);
        CHECK(fw::clip::readText() == std::optional<std::string>("jl someone else"));
    }
    // The host wrote again since: the older write is not taken back.
    DWORD first = 0, second = 0;
    CHECK(fw::clip::writeText("jl undo four", &first) && fw::clip::writeText("jl undo five", &second));
    CHECK(first != second && fw::clip::undoWrite(first, nullptr) == fw::clip::Undo::skipped);
    CHECK(fw::clip::readText() == std::optional<std::string>("jl undo five"));
    // Review of #106 r4 (item 3): a write's number is read before its
    // CloseClipboard; with nobody else writing it is the clipboard's number
    // once the write is closed, and still a moment later, for files too.
    // For text that holds because the write sets CF_LOCALE, CF_TEXT and
    // CF_OEMTEXT itself: with CF_UNICODETEXT alone, the close adds those
    // three and moves the number three more (seen on this runner). The
    // narrow forms on the clipboard are the write's own.
    DWORD textSeq = 0;
    CHECK(fw::clip::writeText("jl r4 text", &textSeq) && textSeq != 0 && textSeq == GetClipboardSequenceNumber());
    Sleep(100);
    CHECK(textSeq == GetClipboardSequenceNumber());
    {
        bool open3 = false;
        for (int i = 0; i < 25 && !open3; ++i) {
            open3 = OpenClipboard(nullptr) != FALSE;
            if (!open3) Sleep(20);
        }
        CHECK(open3);
        if (open3) {
            auto narrowText = [](UINT format) {
                std::string s;
                if (HANDLE h = GetClipboardData(format)) {
                    if (const auto* p = static_cast<const char*>(GlobalLock(h))) {
                        const SIZE_T cap = GlobalSize(h);
                        size_t n = 0;
                        while (n < cap && p[n]) ++n;
                        s.assign(p, n);
                        GlobalUnlock(h);
                    }
                }
                return s;
            };
            LCID locale = 0;
            if (HANDLE h = GetClipboardData(CF_LOCALE)) {
                if (const auto* p = static_cast<const LCID*>(GlobalLock(h))) {
                    if (GlobalSize(h) >= sizeof(LCID)) locale = *p;
                    GlobalUnlock(h);
                }
            }
            CHECK(locale != 0);
            CHECK(narrowText(CF_TEXT) == "jl r4 text");
            CHECK(narrowText(CF_OEMTEXT) == "jl r4 text");
            CloseClipboard();
        }
        CHECK(textSeq == GetClipboardSequenceNumber());
    }
    DWORD filesSeq = 0;
    CHECK(fw::clip::writeFiles(paths, &filesSeq) && filesSeq != 0 && filesSeq == GetClipboardSequenceNumber());
    // replaceText: the text before, the same-text check, the write and its
    // number in one OpenClipboard.
    CHECK(fw::clip::writeText("jl r4 before"));
    fw::clip::TextWrite tw = fw::clip::replaceText("jl r4 after");
    CHECK(tw.ok && tw.wrote && tw.seq != 0 && tw.seq == GetClipboardSequenceNumber());
    CHECK(tw.before == std::optional<std::string>("jl r4 before"));
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r4 after") && GetClipboardOwner() == w);
    // The same text again: nothing written, its number as it was.
    const DWORD held = GetClipboardSequenceNumber();
    tw = fw::clip::replaceText("jl r4 after");
    CHECK(tw.ok && !tw.wrote && tw.seq == held && GetClipboardSequenceNumber() == held);
    CHECK(tw.before == std::optional<std::string>("jl r4 after"));
    // Taken back with the text from that same open; the undo's own number.
    tw = fw::clip::replaceText("jl r4 third");
    DWORD undoSeq = 0;
    CHECK(tw.ok && tw.wrote && fw::clip::undoWrite(tw.seq, &tw.before, &undoSeq) == fw::clip::Undo::done);
    CHECK(undoSeq != 0 && undoSeq != tw.seq && undoSeq == GetClipboardSequenceNumber());
    CHECK(fw::clip::readText() == std::optional<std::string>("jl r4 after"));
    // No text before (files on the clipboard): nothing to put back; the
    // undo empties it.
    CHECK(fw::clip::writeFiles(paths));
    tw = fw::clip::replaceText("jl r4 over files");
    CHECK(tw.ok && tw.wrote && !tw.before);
    CHECK(fw::clip::undoWrite(tw.seq, &tw.before, &undoSeq) == fw::clip::Undo::done && undoSeq != 0);
    CHECK(!fw::clip::readText() && !fw::clip::hasFiles());
    // Skipped: no number.
    CHECK(fw::clip::writeText("jl r4 newer"));
    CHECK(fw::clip::undoWrite(tw.seq, &tw.before, &undoSeq) == fw::clip::Undo::skipped && undoSeq == 0);
    std::printf("  r4: write numbers read before CloseClipboard match the clipboard's after it; backup and write "
                "in one open\n");
    testClipboardLateRender();
    testClipboardLanding();
    testClipboardConcurrentReadWrite();
    testClipboardTakeoverDuringRender();
    testClipboardHeldBackKeepsAll();
    testFilePasteTakeoverWhileQueued();
    testClipboardRefusesPartialBackup();
    testClipboardGdiCountsInLimit();
    testClipboardDibSectionRefused();
    testClipboardDibV5KeepsColour();
    testClipboardOtherProcess();
    testClipboardRecheckAfterBackup();
    testClipboardChangedTakesBack();
    // Files the same way.
    CHECK(fw::clip::writeFiles(paths, &seq) && seq != 0);
    CHECK(fw::clip::undoWrite(seq, nullptr) == fw::clip::Undo::done && !fw::clip::hasFiles());
    std::printf("  undo: own write taken back (text restored), a later copy left as it was\n");
    // The text that was there before, back.
    if (before) CHECK(fw::clip::writeText(*before));
    return 0;
}

DWORD integrityOf(DWORD pid) {
    DWORD level = 0;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return 0;
    HANDLE t = nullptr;
    if (OpenProcessToken(p, TOKEN_QUERY, &t)) {
        std::vector<uint8_t> il(256);
        DWORD got = 0;
        if (GetTokenInformation(t, TokenIntegrityLevel, il.data(), DWORD(il.size()), &got)) {
            PSID s = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(il.data())->Label.Sid;
            level = *GetSidSubAuthority(s, *GetSidSubAuthorityCount(s) - 1);
        }
        CloseHandle(t);
    }
    CloseHandle(p);
    return level;
}

std::wstring imageOf(DWORD pid) {
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return L"?";
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = DWORD(sizeof(buf) / sizeof(buf[0]));
    std::wstring out = QueryFullProcessImageNameW(p, 0, buf, &n) ? std::wstring(buf, n) : std::wstring(L"?");
    CloseHandle(p);
    const size_t cut = out.find_last_of(L'\\');
    return cut == std::wstring::npos ? out : out.substr(cut + 1);
}

// The folder a shell window shows ("" for none or not a file folder).
std::wstring shellWindowPath(IDispatch* d) {
    static const GUID kTopLevelBrowser = {0x4c96be40, 0x915c, 0x11cf, {0x99, 0xd3, 0x00, 0xaa, 0x00, 0x4a, 0xe8, 0x37}};
    std::wstring out;
    IServiceProvider* sp = nullptr;
    if (FAILED(d->QueryInterface(__uuidof(IServiceProvider), reinterpret_cast<void**>(&sp))) || !sp) return out;
    IShellBrowser* sb = nullptr;
    if (SUCCEEDED(sp->QueryService(kTopLevelBrowser, __uuidof(IShellBrowser), reinterpret_cast<void**>(&sb))) && sb) {
        IShellView* sv = nullptr;
        if (SUCCEEDED(sb->QueryActiveShellView(&sv)) && sv) {
            IFolderView* fv = nullptr;
            if (SUCCEEDED(sv->QueryInterface(__uuidof(IFolderView), reinterpret_cast<void**>(&fv))) && fv) {
                IPersistFolder2* pf = nullptr;
                if (SUCCEEDED(fv->GetFolder(__uuidof(IPersistFolder2), reinterpret_cast<void**>(&pf))) && pf) {
                    PIDLIST_ABSOLUTE pidl = nullptr;
                    if (SUCCEEDED(pf->GetCurFolder(&pidl)) && pidl) {
                        wchar_t p[MAX_PATH * 4] = {};
                        if (SHGetPathFromIDListEx(pidl, p, DWORD(sizeof(p) / sizeof(p[0])), GPFIDL_DEFAULT)) out = p;
                        CoTaskMemFree(pidl);
                    }
                    pf->Release();
                }
                fv->Release();
            }
            sv->Release();
        }
        sb->Release();
    }
    sp->Release();
    return out;
}

// r4 Point 3: a send folder is handed to the desktop shell only when that
// shell runs as this user, in this session and not elevated (not High, no
// administrators group enabled); otherwise the open and REVEAL are skipped
// (reason=shell_elevated / shell_unverified) and the files stay where they
// landed.
void testShellVerdict() {
    DWORD session = DWORD(-1);
    CHECK(ProcessIdToSessionId(GetCurrentProcessId(), &session));
    HANDLE self = nullptr;
    CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &self));
    fsw::Handle holdSelf(self);
    std::vector<uint8_t> userBuf(512);
    DWORD got = 0;
    CHECK(GetTokenInformation(self, TokenUser, userBuf.data(), DWORD(userBuf.size()), &got));
    const PSID me = reinterpret_cast<TOKEN_USER*>(userBuf.data())->User.Sid;
    uint8_t systemBuf[SECURITY_MAX_SID_SIZE];
    DWORD systemSize = sizeof(systemBuf);
    CHECK(CreateWellKnownSid(WinLocalSystemSid, nullptr, systemBuf, &systemSize));
    // Not this user, not this session, no token: unverified.
    CHECK(sameVerdict(fw::shellTokenVerdict(nullptr, me, session), "shell_unverified"));
    CHECK(sameVerdict(fw::shellTokenVerdict(self, nullptr, session), "shell_unverified"));
    CHECK(sameVerdict(fw::shellTokenVerdict(self, me, session + 1), "shell_unverified"));
    CHECK(sameVerdict(fw::shellTokenVerdict(self, me, DWORD(-1)), "shell_unverified"));
    CHECK(sameVerdict(fw::shellTokenVerdict(self, systemBuf, session), "shell_unverified"));
    // This process: elevated, or a plain user's.
    const char* mine = fw::shellTokenVerdict(self, me, session);
    std::printf("  (this process: elevated=%d integrity=0x%lx verdict=%s)\n", int(gElevated),
                (unsigned long)integrityOf(GetCurrentProcessId()), orOk(mine));
    CHECK(sameVerdict(mine, gElevated ? "shell_elevated" : nullptr));
    // The user context's token (administrators deny-only, Medium): this
    // user, this session.
    jlh::SelfContext user;
    HANDLE ctx = nullptr;
    CHECK(user.run([&] {
        if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &ctx)) ctx = nullptr;
    }));
    CHECK(ctx != nullptr);
    if (ctx) {
        fsw::Handle holdCtx(ctx);
        TOKEN_ELEVATION e{};
        GetTokenInformation(ctx, TokenElevation, &e, sizeof(e), &got);
        const char* v = fw::shellTokenVerdict(ctx, me, session);
        std::printf("  (user context token=%s: TokenIsElevated=%lu verdict=%s)\n", user.tokenKind(),
                    (unsigned long)e.TokenIsElevated, orOk(v));
        CHECK(!sameVerdict(v, "shell_unverified"));
        if (!e.TokenIsElevated) CHECK(v == nullptr);
    }
    // The desktop shell of this session, as the host asks.
    DWORD pid = 0;
    const char* desk = fw::desktopShellVerdict(pid);
    std::printf("  (desktop shell: pid %lu %ls integrity=0x%lx verdict=%s)\n", (unsigned long)pid, imageOf(pid).c_str(),
                (unsigned long)integrityOf(pid), orOk(desk));
    CHECK(desk == nullptr || sameVerdict(desk, "shell_elevated") || sameVerdict(desk, "shell_unverified"));
    if (!desk) CHECK(pid != 0 && integrityOf(pid) < SECURITY_MANDATORY_HIGH_RID);
    if (pid != 0 && integrityOf(pid) >= SECURITY_MANDATORY_HIGH_RID) CHECK(desk != nullptr);
    // Never yes while impersonating.
    DWORD inPid = 1;
    const char* inside = nullptr;
    CHECK(user.run([&] { inside = fw::desktopShellVerdict(inPid); }));
    CHECK(sameVerdict(inside, "shell_unverified") && inPid == 0);

    // A skip: the send lands, its folder is neither opened nor revealed.
    for (const char* forced : {"shell_elevated", "shell_unverified"}) {
        const std::wstring send = gRoot + L"\\send10-" + fsw::widen(forced + 6);
        CHECK(CreateDirectoryW(send.c_str(), nullptr));
        std::vector<std::string> log;
        int opened = 0;
        fw::DiskConfig c = quietConfig(gRoot + L"\\inc", send);
        c.openFolder = [&opened](const std::wstring&) { ++opened; };
        c.shellCheck = [forced](DWORD& p) {
            p = 0;
            return forced;
        };
        fw::Memory mem;
        fw::Disk disk(user, mem, c, [] { return true; }, [&log](const std::string& s) { log.push_back(s); });
        jf::UploadReceiver rx(disk, fw::sha256(), [] { return true; }, nullptr);
        const auto out = upload(rx, 611, wire::purpose::kSend, "s.txt", "skipped");
        const auto* res = find<wire::Result>(out);
        CHECK(res && res->status == wire::status::kOk);
        disk.reveal(611);
        printLog(log);
        CHECK(logHas(log, std::string("file.send_open=skipped transfer=611 reason=") + forced));
        CHECK(logHas(log, std::string("file.reveal=skipped transfer=611 reason=") + forced));
        CHECK(readFileW(send + L"\\s.txt") == std::optional<std::string>("skipped"));
        CHECK(opened == 0);
        // A folder that is not the send's is still refused for what it is.
        CHECK(MoveFileW(send.c_str(), (send + L"-real").c_str()) && CreateDirectoryW(send.c_str(), nullptr));
        log.clear();
        disk.reveal(611);
        printLog(log);
        CHECK(logHas(log, "file.reveal=refused transfer=611 reason=other_folder"));
    }

    // H7b r2 (review of #106 r2, item 3): the step that hands the folder to
    // the shell runs inside openUnder, which makes the last check right
    // then. Held back: never opened, and skipped; let through, then the
    // desktop moved: skipped as well (the agent's Explorer is ended at
    // once; an injected open has nothing to undo); let through: opened.
    struct Way {
        const char* says;
        bool opens;
    };
    uint32_t transfer = 620;
    for (const Way w : {Way{"shell_not_user_desktop", false}, Way{"shell_desktop_changed", true},
                        Way{nullptr, true}}) {
        const std::wstring send = gRoot + L"\\send11-" + std::to_wstring(transfer);
        CHECK(CreateDirectoryW(send.c_str(), nullptr));
        std::vector<std::string> log;
        int opened = 0, asked = 0;
        fw::DiskConfig c = quietConfig(gRoot + L"\\inc", send);
        c.openFolder = [&opened](const std::wstring&) { ++opened; };
        c.shellCheck = shellFit;
        c.openUnder = [&](const std::function<void()>& open, const std::function<void()>& undo) -> const char* {
            ++asked;
            if (w.opens) open();
            if (w.says && w.opens) undo();
            return w.says;
        };
        fw::Memory mem;
        fw::Disk disk(user, mem, c, [] { return true; }, [&log](const std::string& s) { log.push_back(s); });
        jf::UploadReceiver rx(disk, fw::sha256(), [] { return true; }, nullptr);
        const auto out = upload(rx, transfer, wire::purpose::kSend, "s.txt", "under");
        const auto* res = find<wire::Result>(out);
        CHECK(res && res->status == wire::status::kOk);
        printLog(log);
        if (w.says)
            CHECK(logHas(log, "file.send_open=skipped transfer=" + std::to_string(transfer) + " reason=" + w.says));
        else
            CHECK(logHas(log, "file.send_open=ok transfer=" + std::to_string(transfer)));
        CHECK(readFileW(send + L"\\s.txt") == std::optional<std::string>("under"));
        CHECK(asked == 1 && opened == (w.opens ? 1 : 0));
        ++transfer;
    }
}

int finish();

// The desktop's shell windows, listed; those showing the folder `want` are
// marked and, with `quit`, closed. How many show it, and the process of the
// first (`pid`).
int shellWindowsOn(const fsw::FileId& want, bool quit, DWORD& shownBy, std::wstring& image) {
    int shown = 0;
    shownBy = 0;
    const CLSID kShellWindows = {0x9ba05972, 0xf6a8, 0x11cf, {0xa4, 0x42, 0x00, 0xa0, 0xc9, 0x0a, 0x8f, 0x39}};
    IShellWindows* windows = nullptr;
    const HRESULT made =
        CoCreateInstance(kShellWindows, nullptr, CLSCTX_ALL, __uuidof(IShellWindows), reinterpret_cast<void**>(&windows));
    CHECK(SUCCEEDED(made) && windows);
    if (FAILED(made) || !windows) return 0;
    long n = 0;
    windows->get_Count(&n);
    for (long i = 0; i < n; ++i) {
        VARIANT at;
        VariantInit(&at);
        at.vt = VT_I4;
        at.lVal = i;
        IDispatch* d = nullptr;
        if (windows->Item(at, &d) != S_OK || !d) continue;
        const std::wstring path = shellWindowPath(d);
        IWebBrowserApp* app = nullptr;
        SHANDLE_PTR hwnd = 0;
        if (SUCCEEDED(d->QueryInterface(__uuidof(IWebBrowserApp), reinterpret_cast<void**>(&app))) && app)
            app->get_HWND(&hwnd);
        d->Release();
        DWORD pid = 0;
        GetWindowThreadProcessId(reinterpret_cast<HWND>(hwnd), &pid);
        bool same = false;
        if (!path.empty()) {
            fsw::Handle h = fsw::openRoot(path);
            fsw::FileId id;
            same = h && fsw::fileIdOf(h.get(), id) && fsw::sameId(id, want.volume, want.id);
        }
        std::printf("  window %ld: pid %lu %ls integrity=0x%lx%s\n", i, (unsigned long)pid, imageOf(pid).c_str(),
                    (unsigned long)integrityOf(pid), same ? "  <- this send's folder" : "");
        if (same) {
            if (++shown == 1) {
                shownBy = pid;
                image = imageOf(pid);
            }
            if (quit && app) app->Quit();   // a window this run opened
        }
        if (app) app->Release();
    }
    windows->Release();
    return shown;
}

// --reveal (r3/r4 Point 3 by hand, on a real desktop). Three sends, each
// to a folder of its own:
//   801 the host's own way: opened and revealed by the desktop shell only
//       when desktopShellVerdict says it is fit (this user, this session,
//       not elevated); otherwise both are skipped with its reason and no
//       window shows the folder (win01: Explorer at High, shell_elevated).
//   802 told the shell is fit but given another process (pid 4): the shell
//       is not asked (open_folder failed step=shell_changed), no window.
//   803 told the shell is fit, given the desktop shell's own pid (a test
//       override, whatever its verdict): Explorer opens the folder, not this
//       process. The window is closed again.
int runReveal() {
    gElevated = processElevated();
    const std::wstring root = tempRoot();
    CHECK(!root.empty());
    if (root.empty()) return finish();
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    jlh::SelfContext user;
    DWORD session = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    std::printf("  (this process: pid %lu session %lu integrity=0x%lx elevated=%d; user context token=%s)\n",
                (unsigned long)GetCurrentProcessId(), (unsigned long)session,
                (unsigned long)integrityOf(GetCurrentProcessId()), int(gElevated), user.tokenKind());
    DWORD shellPid = 0;
    const char* verdict = fw::desktopShellVerdict(shellPid);
    std::printf("  (desktop shell: pid %lu %ls integrity=0x%lx verdict=%s)\n", (unsigned long)shellPid,
                imageOf(shellPid).c_str(), (unsigned long)integrityOf(shellPid), orOk(verdict));
    std::mutex m;
    std::vector<std::string> log;
    const auto logged = [&] {
        std::lock_guard<std::mutex> lock(m);
        printLog(log);
        return log;
    };
    // A send of its own to `leaf`, with `check` (empty: the host's own);
    // `andReveal` asks for REVEAL too. The send folder's id.
    const auto sendOnce = [&](const wchar_t* leaf, uint32_t transfer, std::function<const char*(DWORD&)> check,
                              bool andReveal) {
        const std::wstring send = root + L"\\" + leaf;
        CHECK(CreateDirectoryW(send.c_str(), nullptr));
        fw::DiskConfig c;
        c.incoming = root;
        c.sendFolder = send;
        c.setClipboardFiles = [](const std::vector<std::wstring>&) { return DWORD(77); };
        c.ledgerKey = testKey(0x42);
        c.shellCheck = std::move(check);
        // openFolder not set: the host's own way.
        fw::Memory mem;
        fw::Disk disk(user, mem, c, [] { return true; }, [&](const std::string& s) {
            std::lock_guard<std::mutex> lock(m);
            log.push_back(s);
        });
        jf::UploadReceiver rx(disk, fw::sha256(), [] { return true; }, nullptr);
        const auto out = upload(rx, transfer, wire::purpose::kSend, "reveal.txt", "reveal");
        const auto* res = find<wire::Result>(out);
        CHECK(res && res->status == wire::status::kOk);
        if (andReveal) disk.reveal(transfer);
        CHECK(readFileW(send + L"\\reveal.txt") == std::optional<std::string>("reveal"));
        fsw::FileId id;
        fsw::Handle h = fsw::openRoot(send);
        CHECK(h && fsw::fileIdOf(h.get(), id));
        return id;
    };
    DWORD by = 0;
    std::wstring image;

    std::printf(" 801: the host's own way\n");
    const fsw::FileId id801 = sendOnce(L"send801", 801, nullptr, true);
    Sleep(5000);   // a window would open; the folder is held for 3 s
    {
        const auto l = logged();
        if (verdict) {
            CHECK(logHas(l, std::string("file.send_open=skipped transfer=801 reason=") + verdict));
            CHECK(logHas(l, std::string("file.reveal=skipped transfer=801 reason=") + verdict));
        } else {
            CHECK(logHas(l, "file.send_open=ok transfer=801"));
            CHECK(logHas(l, "file.reveal=ok transfer=801"));
        }
        CHECK(!logHas(l, "file.open_folder=failed"));
    }
    const int shown801 = shellWindowsOn(id801, true, by, image);
    if (verdict) {
        CHECK(shown801 == 0);
    } else {
        CHECK(shown801 >= 1 && by != 0 && by != GetCurrentProcessId() && _wcsicmp(image.c_str(), L"explorer.exe") == 0);
    }

    std::printf(" 802: another process than the shell\n");
    {
        std::lock_guard<std::mutex> lock(m);
        log.clear();
    }
    const fsw::FileId id802 = sendOnce(
        L"send802", 802,
        [](DWORD& p) -> const char* {
            p = 4;
            return nullptr;
        },
        false);
    Sleep(3000);
    {
        const auto l = logged();
        CHECK(logHas(l, "file.send_open=ok transfer=802"));
        CHECK(logHas(l, "file.open_folder=failed transfer=802 step=shell_changed hr=0x80070005"));
    }
    CHECK(shellWindowsOn(id802, true, by, image) == 0);

    if (shellPid != 0) {
        std::printf(" 803: the desktop shell's own pid (test override)\n");
        {
            std::lock_guard<std::mutex> lock(m);
            log.clear();
        }
        const DWORD pid = shellPid;
        const fsw::FileId id803 = sendOnce(
            L"send803", 803,
            [pid](DWORD& p) -> const char* {
                p = pid;
                return nullptr;
            },
            false);
        Sleep(5000);
        {
            const auto l = logged();
            CHECK(logHas(l, "file.send_open=ok transfer=803"));
            CHECK(!logHas(l, "file.open_folder=failed"));
        }
        CHECK(shellWindowsOn(id803, true, by, image) >= 1);
        CHECK(by != 0 && by != GetCurrentProcessId() && _wcsicmp(image.c_str(), L"explorer.exe") == 0);
    } else {
        std::printf("  (803 skipped: no desktop shell)\n");
    }
    if (SUCCEEDED(co)) CoUninitialize();
    std::printf("  (left for a look: %ls)\n", root.c_str());
    return finish();
}

void testBcrypt() {
    auto d = fw::sha256()();
    CHECK(d != nullptr);
    if (!d) return;
    d->update(reinterpret_cast<const uint8_t*>("abc"), 3);
    CHECK(hex(d->finish()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

void runWindows(bool keep) {
    gRoot = tempRoot();
    CHECK(!gRoot.empty());
    if (gRoot.empty()) return;
    gElevated = processElevated();
    {
        jlh::SelfContext user;
        std::printf("  (elevated=%d, user context token=%s)\n", int(gElevated), user.tokenKind());
    }
    testBcrypt();
    testPrimitives();
    testDisk();
    testManifestAndPush();
    testClipboardOwnerWindow();
    testClipboardUndoMatches();  // H7b r3
    testContextToken();
    testUserRights();
    testStagingLedger();
    testLedgerKey();
    testLedgerKeyTrust();
    testLedgerKeyRace();
    testLedgerLink();
    testLedgerIdentity();
    testLedgerRunKey();
    testReveal();
    testShellVerdict();
    testPathWalk();
    testPipeTrust();
    if (keep) {
        std::printf("  (kept %ls)\n", gRoot.c_str());
        return;
    }
    // Clean up (the junctions go as themselves).
    const size_t cut = gRoot.find_last_of(L'\\');
    fsw::Handle parent = fsw::openRoot(gRoot.substr(0, cut));
    CHECK(parent && fsw::removeTree(parent.get(), gRoot.substr(cut + 1)));
}

// The command line, as UTF-16.
std::vector<std::wstring> wideArgs() {
    std::vector<std::wstring> out;
    int n = 0;
    LPWSTR* v = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!v) return out;
    for (int i = 0; i < n; ++i) out.push_back(v[i]);
    LocalFree(v);
    return out;
}
#endif

int finish() {
    if (gFailures) {
        std::printf("JerisLinkHostFileTest: %d of %d checks FAILED\n", gFailures, gChecks);
        return 1;
    }
    std::printf("JerisLinkHostFileTest: all %d checks passed\n", gChecks);
    return 0;
}

#ifdef _WIN32
// A crash says what it was before Windows ends the run.
LONG WINAPI reportCrash(EXCEPTION_POINTERS* e) {
    std::printf("CRASH: exception 0x%08lx at %p\n", (unsigned long)e->ExceptionRecord->ExceptionCode,
                e->ExceptionRecord->ExceptionAddress);
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

}  // namespace

int main() {
    bool keep = false;
    // Unbuffered: a run that ends early (a crash) still shows each line it
    // printed, and where it got to.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    SetUnhandledExceptionFilter(reportCrash);
    const std::vector<std::wstring> args = wideArgs();
    const std::wstring mode = args.size() > 1 ? args[1] : std::wstring();
    if (mode == L"--clipboard" && args.size() == 2) {
        runClipboard();
        return finish();
    }
    if (mode == L"--reveal" && args.size() == 2) return runReveal();
    if (mode == L"--ledger-key" && args.size() == 5) return runLedgerKeyChild(args[2], args[3], args[4]);
    if (mode == L"--clip-owner" && args.size() == 5) return runClipOwnerChild(args[2], args[3], args[4]);
    if ((mode == L"--pipe-raw" || mode == L"--ask-host") && args.size() == 4) {
        DWORD error = 0;
        const jl::sendto::Reply r =
            mode == L"--pipe-raw" ? rawAsk(args[2], {args[3]}, &error) : fw::askHost(args[2], {args[3]}, 10000);
        DWORD session = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session);
        std::printf("%ls session=%lu reply=%s error=%lu\n", mode.c_str() + 2, (unsigned long)session,
                    jl::sendto::name(r), (unsigned long)error);
        return 0;
    }
    keep = mode == L"--keep" && args.size() == 2;
    if (!mode.empty() && !keep) {
        std::printf("usage: JerisLinkHostFileTest [--keep | --clipboard | --reveal | --pipe-raw <pipe> <path> | "
                    "--ask-host <pipe> <path>]\n");
        return 2;
    }
#endif
    CHECK(hex(digestOf("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(hex(digestOf("hello")) == "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824");
    testReceiver();
    testAnnouncer();
    testPush();
    testSendBatch();     // H7b r3
    testAnnouncePlan();  // H7b r3
    testPushPutBack();   // H7b r3
#ifdef _WIN32
    runWindows(keep);
#endif
    (void)keep;
    return finish();
}
