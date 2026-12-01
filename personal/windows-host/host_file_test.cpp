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

#include "host_files.hpp"
#ifdef _WIN32
#include "host_files_win.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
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

#ifdef _WIN32
// ---------------------------------------------------------------- Windows

namespace fsw = jlh::fsw;
namespace fw = jlh::fileswin;

std::wstring gRoot;  // this run's folder under %TEMP%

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
        // The staging is hidden and left empty.
        const DWORD attrs = GetFileAttributesW((gRoot + L"\\send\\.jlstaging").c_str());
        CHECK(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_HIDDEN));
        fsw::Handle st = fsw::openRoot(gRoot + L"\\send\\.jlstaging");
        std::vector<fsw::Child> kids;
        CHECK(st && fsw::list(st.get(), kids) && kids.empty());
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
        CHECK(!b.refused && b.files.size() == 1);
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
    }
    CHECK(fw::pipeReply(jf::PushReply::Ok) == jl::sendto::Reply::Started);
    CHECK(fw::pipeReply(jf::PushReply::NotConnected) == jl::sendto::Reply::NotConnected);
    CHECK(!fw::hostPipeName().empty() && fw::hostPipeName().find(L"\\\\.\\pipe\\JerisLinkHost.SendTo.") == 0);
}

void testBcrypt() {
    auto d = fw::sha256()();
    CHECK(d != nullptr);
    if (!d) return;
    d->update(reinterpret_cast<const uint8_t*>("abc"), 3);
    CHECK(hex(d->finish()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

void runWindows() {
    gRoot = tempRoot();
    CHECK(!gRoot.empty());
    if (gRoot.empty()) return;
    testBcrypt();
    testPrimitives();
    testDisk();
    testManifestAndPush();
    // Clean up (the junctions go as themselves).
    const size_t cut = gRoot.find_last_of(L'\\');
    fsw::Handle parent = fsw::openRoot(gRoot.substr(0, cut));
    CHECK(parent && fsw::removeTree(parent.get(), gRoot.substr(cut + 1)));
}
#endif

}  // namespace

int main() {
    CHECK(hex(digestOf("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(hex(digestOf("hello")) == "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824");
    testReceiver();
    testAnnouncer();
    testPush();
#ifdef _WIN32
    runWindows();
#endif
    if (gFailures) {
        std::printf("JerisLinkHostFileTest: %d of %d checks FAILED\n", gFailures, gChecks);
        return 1;
    }
    std::printf("JerisLinkHostFileTest: all %d checks passed\n", gChecks);
    return 0;
}
