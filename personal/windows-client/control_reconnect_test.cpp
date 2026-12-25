// Control channel reconnect off the UI thread (control_channel.hpp): while
// the connection and its connection password are re-made, sendKey and the
// mouse calls return at once (the UI thread also presents video), events
// wait in order and go out once connected, and an answer that ends the
// attempt (Locked) reaches the viewer from the background thread.
// r3: stop() cancels a reconnect in progress and joins the worker; input
// queued before focus left is discarded; a queued click carries its pointer
// position.
// r4: focus loss also cancels an event the worker already took from the
// queue but has not sent; a click and its position are one queue item
// (pushed out of a full queue and aged out together).
// r5: the generation check and the start of the send are one step under the
// lock focus loss takes (the socket is non-blocking while flushing); a
// background NoChallenge on control is retried with backoff, never probing,
// and never ends the session.
// r6: a key or button whose down reached the Mac is released on focus loss
// (at once when live, else first after the reconnect), and its later up is
// not sent twice; a down that never went out (dropped from the queue, or
// its send failed) is dropped with its up. Once the retries ran out only a
// fresh key press starts a new round (pointer moves and auto-repeat do not).
// r7: input dropped unsent on any path (aged out, full queue, paused, a
// flush that failed before any byte went out) keeps downs and ups paired on
// the Mac; a button up not sent again takes its queued position along.
// r8: an up that ages out after the reconnect still goes before the next
// key (at once when nothing else waits); a down the worker took but has not
// sent is cancelled when its up is dropped.
// PR-C r4: a reconnect that missed the "replaced" notice (none of it arrived,
// its tail came > 250 ms late, or none was sent) names its old session and
// the Mac refuses it, so the attempt halts and the session is not retaken.
// PR-C r4: a read-only view ends a NoChallenge pause on its own after a gap
// (read_only_session.hpp).
// PR-C r5: a read-only view renegotiates its video configuration on every
// new control session, on the worker; a failed send hands the socket to the
// worker, which reads the "replaced" notice (the UI thread never waits).
// H2 (Pepper's H2 review, items 1, 4 and 5): VIDEO_CONFIG asks for HOST_INFO
// (caps 0x08); a Windows host answers with an 11-byte ACK and the HOST_INFO
// behind it, read right there however late or split; a 0.4.x viewer that
// does not ask gets the ACK alone, so its read-only view still sees the host
// close and comes back (a784cd7's unasked HOST_INFO stopped that). An
// interactive view whose start-up exchange failed renegotiates on the next
// control session; with POINTER_SYNC each button goes behind an MRC1 0x27.
// H2 r9 (Pepper's review of 0d74abe, items 1 and 2): to a Windows host the
// channel sends liveness pings (the existing MRC1 ping: two ahead of a new
// connection's input, then one a second from the UI thread) and drops their
// pongs; it names the MRM1 socket (0x27 then 0x24) once per connection and
// port. A macOS host gets neither.
// M0 (Mac viewer): the same test on Windows and macOS; sockets through
// jl::net (core/net_compat.hpp).
//
// A loopback fake host with a password. The viewer already knows the Mac wants
// one (makeClient), so it sends no transition probe and waits up to 2 s for
// the challenge: 150 ms on most first connections, 600 ms on slow reconnects.
#include "control_channel.hpp"
#include "read_only_session.hpp"
#include "video_datagram.hpp"
#include "udp_plan.hpp"
#include "wait_status.hpp"
#include "../windows-host/host_protocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif

namespace {

using namespace jl::auth;
namespace net = jl::net;
using Socket = net::Socket;

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

int gPass = 0;
int gFail = 0;

void expect(bool cond, const std::string& what) {
    if (cond) { ++gPass; std::printf("PASS %s\n", what.c_str()); }
    else { ++gFail; std::printf("FAIL %s\n", what.c_str()); }
}

constexpr int kSlowAuthMs = 600;
constexpr int kFirstAuthMs = 150;
constexpr double kUiBudgetMs = 50.0;  // a UI-thread call never waits longer
const wchar_t* kPw = L"reconnect-test-1";

struct Secret {
    Key key;
    Salt salt{};
    HostId hostId{};
    uint32_t iter = kMinIterations;
};

Bytes challengeFor(const Secret& sec, std::array<uint8_t, kNonceBytes>& hn) {
    randomBytes(hn.data(), hn.size());
    Bytes p(hn.begin(), hn.end());
    p.insert(p.end(), sec.salt.begin(), sec.salt.end());
    p.insert(p.end(), {uint8_t(sec.iter >> 24), uint8_t(sec.iter >> 16), uint8_t(sec.iter >> 8), uint8_t(sec.iter)});
    p.push_back(kKdfPbkdf2Sha256);
    p.insert(p.end(), sec.hostId.begin(), sec.hostId.end());
    return p;
}

enum class Answer { Ok, Locked };

// One host-side connection: slow challenge, check the proof, answer.
bool hostAuth(Socket s, const Secret& sec, Answer ans, int delayMs = kSlowAuthMs) {
    sleepMs(int(delayMs));
    std::array<uint8_t, kNonceBytes> hn{};
    const Bytes ch = challengeFor(sec, hn);
    if (!sendAllBytes(s, frame(kTypeChallenge, ch.data(), ch.size()))) return false;
    uint8_t type = 0;
    Bytes p;
    if (recvFrame(s, Clock::now() + std::chrono::seconds(10), type, p) != Io::Ok ||
        type != kTypeResponse || (p.size() != kResponseBytes && p.size() != kResumeResponseBytes)) return false;
    auto want = macClient(sec.key, hn.data(), p.data(), Channel::Control, sec.hostId.data(),
                          p.size() == kResumeResponseBytes ? p.data() + kResponseBytes : nullptr);  // r5
    if (!want || !constantTimeEqual(want->data(), p.data() + kNonceBytes, kMacBytes)) return false;
    Bytes res;
    if (ans == Answer::Locked) {
        res = {2, 0, 0, 0, 90};
    } else {
        auto mh = *macHost(sec.key, hn.data(), p.data(), Channel::Control);
        res.push_back(0);
        res.insert(res.end(), mh.begin(), mh.end());
        res.insert(res.end(), {1, 2, 3, 4, 5, 6, 7, 8});
    }
    if (!sendAllBytes(s, frame(kTypeResult, res.data(), res.size()))) return false;
    return ans == Answer::Ok;
}

struct Listener {
    Socket ls = net::kInvalidSocket;
    uint16_t port = 0;
    Listener() {
        ls = net::tcpSocket();
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        listen(ls, 4);
        net::SockLen n = sizeof(a);
        getsockname(ls, reinterpret_cast<sockaddr*>(&a), &n);
        port = ntohs(a.sin_port);
    }
    ~Listener() { net::closeSocket(ls); }
    Socket accept(int timeoutMs) {
        if (net::waitReadableMs(ls, timeoutMs) != net::Wait::Ready) return net::kInvalidSocket;
        Socket s = ::accept(ls, nullptr, nullptr);
        if (s != net::kInvalidSocket) net::noSigPipe(s);
        return s;
    }
};

// Reads control frames (type + payload) until `n` arrived or the deadline.
std::vector<std::pair<uint8_t, Bytes>> readFrames(Socket s, size_t n, int ms) {
    std::vector<std::pair<uint8_t, Bytes>> out;
    const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
    while (out.size() < n) {
        uint8_t type = 0;
        Bytes p;
        if (recvFrame(s, deadline, type, p) != Io::Ok) break;
        out.emplace_back(type, std::move(p));
    }
    return out;
}

struct UiClock {
    double maxMs = 0.0;
    template <typename F> bool call(F f) {
        const auto t0 = Clock::now();
        const bool r = f();
        maxMs = std::max(maxMs, msSince(t0));
        return r;
    }
};

// The viewer already knows that the host wants a password, as after an
// earlier login. An unknown host is probed when its challenge has not come
// within 300 ms; the fake host here does not answer a probe as a Mac does, it
// closes, and the attempt ends (RaceUnanswered). So a first challenge that
// came late failed the test (seen in prc r14 retry cap on a macOS runner).
// conn_auth_test covers unknown hosts and the probe.
std::shared_ptr<Client> makeClient(std::atomic<int>& terminals, std::atomic<int>& lastOutcome,
                                   const std::string& hostKey = "127.0.0.1:test",
                                   LoginIntent intent = LoginIntent::UserConnect) {
    rememberMode(hostKey, HostMode::Password);
    Client::Options o;
    o.hostKey = hostKey;
    // r15: as the viewer's Connect does; its first control AUTH is manual.
    o.intent = intent;
    o.password = kPw;
    o.remember = false;
    o.storeDir = (std::filesystem::temp_directory_path() / "jl-reconnect-test").wstring();
    auto c = std::make_shared<Client>(std::move(o));
    c->setTerminalHandler([&](const Report& r) { ++terminals; lastOutcome = int(r.outcome); });
    return c;
}

void reconnectTests() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);

    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);

    Listener l;
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);

    // 1. Not connected yet: the first events start a reconnect whose AUTH
    // takes > 150 ms plus PBKDF2 (600k iterations). The calls return at once.
    std::vector<std::pair<uint8_t, Bytes>> got1;
    bool auth1 = false;
    Socket hs1 = net::kInvalidSocket;
    std::thread host1([&] {
        hs1 = l.accept(5000);
        if (hs1 == net::kInvalidSocket) return;
        auth1 = hostAuth(hs1, sec, Answer::Ok, kFirstAuthMs);
        if (auth1) got1 = readFrames(hs1, 3, 8000);
    });
    UiClock ui;
    ui.call([&] { return control.sendKey(true, 0x0041); });
    for (uint16_t x = 100; x <= 500; x += 100) {
        ui.call([&] { return control.sendMouseMoveAbsolute(x, 200); });
        sleepMs(5);
    }
    ui.call([&] { return control.sendKey(false, 0x0041); });
    expect(ui.maxMs < kUiBudgetMs, "reconnect in background: UI calls return at once (max " + std::to_string(int(ui.maxMs)) + " ms)");
    expect(control.reconnectStats().connecting, "  reconnect running on its own thread");
    host1.join();
    expect(auth1, "  background reconnect passed the connection password");
    expect(got1.size() == 3 && got1[0].first == 0x10 && got1[0].second.size() == 3 && got1[0].second[0] == 1,
           "  queued key down delivered first");
    expect(got1.size() == 3 && got1[1].first == 0x23 && got1[1].second.size() == 4 && got1[1].second[0] == 0x01 &&
               got1[1].second[1] == 0xF4,
           "  pointer moves coalesced to the latest (x=500)");
    expect(got1.size() == 3 && got1[2].first == 0x10 && got1[2].second[0] == 0, "  key up delivered last, in order");
    auto st = control.reconnectStats();
    expect(st.reconnects == 1 && st.flushed == 3 && st.dropped == 0, "  stats: 1 reconnect, 3 flushed, 0 dropped");
    // Connected: an event goes straight out.
    ui.maxMs = 0;
    ui.call([&] { return control.sendKey(true, 0x0042); });
    auto direct = readFrames(hs1, 1, 2000);
    expect(direct.size() == 1 && direct[0].first == 0x10 && ui.maxMs < kUiBudgetMs, "connected: sent at once");

    // 2. The host drops the connection mid-session. Input keeps flowing every
    // 16 ms (one frame) while the reconnect runs; no call stalls.
    std::atomic<bool> got2{false};
    bool auth2 = false;
    std::thread host2([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        auth2 = hostAuth(s, sec, Answer::Ok);
        if (auth2 && !readFrames(s, 1, 4000).empty()) got2 = true;
        sleepMs(100);
        net::closeSocket(s);
    });
    net::shutdownBoth(hs1);
    net::closeSocket(hs1);
    ui.maxMs = 0;
    int calls = 0;
    const auto t0 = Clock::now();
    while (!got2 && msSince(t0) < 6000) {
        ui.call([&] { return control.sendMouseMoveAbsolute(uint16_t(calls % 1000), 300); });
        ++calls;
        sleepMs(16);
    }
    host2.join();
    expect(auth2 && got2, "disconnect: reconnected in the background and input arrives again");
    expect(ui.maxMs < kUiBudgetMs, "disconnect: no UI call stalled during the reconnect (max " + std::to_string(int(ui.maxMs)) +
                                       " ms over " + std::to_string(calls) + " calls)");
    expect(control.reconnectStats().reconnects == 2, "  stats: 2 reconnects");

    // 3. The next reconnect is answered Locked (a background channel hits
    // the lockout): the viewer is told from that thread, the queue is
    // dropped, and later calls return false at once without connecting.
    bool lockedSent = false;
    std::thread host3([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        hostAuth(s, sec, Answer::Locked);
        lockedSent = true;
        sleepMs(200);
        net::closeSocket(s);
    });
    // Our end of the last connection is gone too (host2 closed it).
    ui.maxMs = 0;
    const auto t1 = Clock::now();
    while (terminals.load() == 0 && msSince(t1) < 6000) {
        ui.call([&] { return control.sendKey(true, 0x0043); });
        sleepMs(16);
    }
    host3.join();
    expect(lockedSent && terminals.load() == 1 && lastOutcome.load() == int(Outcome::Locked),
           "locked via background channel: viewer told once (Locked)");
    expect(client->lastTerminal().retrySeconds == 90, "  deadline kept for the launch screen (90 s)");
    expect(ui.maxMs < kUiBudgetMs, "  no UI call stalled (max " + std::to_string(int(ui.maxMs)) + " ms)");
    sleepMs(100);
    ui.maxMs = 0;
    const bool sent = ui.call([&] { return control.sendKey(false, 0x0043); });
    expect(!sent && ui.maxMs < kUiBudgetMs && !mayConnect(), "  after the lockout: calls fail fast, no new connection");
    expect(l.accept(300) == net::kInvalidSocket, "  no further connection attempt");
    setCurrent(nullptr);
}

// Pepper's PR-B review r2, blocker 2: closing the session while a
// reconnect runs. The host accepts and never answers; stop() must cut the
// attempt short and join the worker (no thread left using a socket).
void stopTests() {
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    // A host known to need a password: the worker waits the full 2 s for a
    // challenge, so only the cancel flag can end that wait early.
    jl::auth::rememberMode("127.0.0.1:stop", jl::auth::HostMode::Password);
    auto client = makeClient(terminals, lastOutcome, "127.0.0.1:stop");
    setCurrent(client);
    Listener l;
    auto control = std::make_unique<ControlChannel>("127.0.0.1", "127.0.0.1", l.port);
    control->setIoTimeoutMs(3000);
    control->setBackgroundReconnect(true);
    std::atomic<bool> accepted{false};
    std::thread host([&] {
        Socket s = l.accept(3000);
        if (s == net::kInvalidSocket) return;
        accepted = true;
        sleepMs(2500);  // silent host
        net::closeSocket(s);
    });
    UiClock ui;
    ui.call([&] { return control->sendKey(true, 0x0041); });
    for (int i = 0; i < 50 && !accepted; ++i) sleepMs(10);
    sleepMs(100);
    expect(accepted && control->reconnectStats().connecting, "stop: a reconnect is running (host silent)");
    const double joinMs = control->stop();
    const auto st = control->reconnectStats();
    expect(joinMs >= 0.0 && st.joined, "stop: worker joined (" + std::to_string(int(joinMs)) + " ms)");
    expect(joinMs < 1000.0, "  join did not wait for the challenge timeout (host known to need a password)");
    expect(st.reconnects == 0 && !st.connecting, "  attempt cancelled, nothing connected");
    const bool sent = ui.call([&] { return control->sendKey(false, 0x0041); });
    expect(!sent && ui.maxMs < kUiBudgetMs, "  after stop: calls fail fast");
    control.reset();  // destructor after stop(): no second join, no crash
    expect(l.accept(300) == net::kInvalidSocket, "  no further connection attempt");
    host.join();
    // Destroyed without stop() while a reconnect runs: the destructor joins.
    auto c2 = std::make_unique<ControlChannel>("127.0.0.1", "127.0.0.1", l.port);
    c2->setIoTimeoutMs(3000);
    c2->setBackgroundReconnect(true);
    std::thread host2([&] {
        Socket s = l.accept(3000);
        if (s == net::kInvalidSocket) return;
        sleepMs(2500);
        net::closeSocket(s);
    });
    c2->sendKey(true, 0x0041);
    sleepMs(150);
    const auto t0 = Clock::now();
    c2.reset();
    expect(msSince(t0) < 1000.0, "destructor during a reconnect: joined (" + std::to_string(int(msSince(t0))) + " ms)");
    host2.join();
    setCurrent(nullptr);
    jl::auth::clearKnownModesForTest();
}

// Blocker 3: stale input. Keys and clicks queued before the viewer lost
// focus never reach the Mac; a queued click goes out with its position.
void staleInputTests() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    Listener l;
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);

    Socket hs = net::kInvalidSocket;
    bool auth1 = false;
    std::vector<std::pair<uint8_t, Bytes>> early;
    std::thread host1([&] {
        hs = l.accept(5000);
        if (hs == net::kInvalidSocket) return;
        auth1 = hostAuth(hs, sec, Answer::Ok, kFirstAuthMs);
        if (auth1) early = readFrames(hs, 1, 800);
    });
    control.sendKey(true, 0x0041);
    control.sendMouseButtonExtended(0, true, 1);
    const size_t dropped = control.discardQueuedInput();  // WM_KILLFOCUS
    host1.join();
    expect(auth1 && dropped == 2, "focus lost: 2 queued events discarded");
    expect(early.empty(), "  nothing replayed after the reconnect");
    for (int i = 0; i < 100 && control.reconnectStats().reconnects == 0; ++i) sleepMs(10);
    expect(control.reconnectStats().discarded == 2 && control.reconnectStats().reconnects == 1, "  stats: discarded=2, reconnected");
    control.sendKey(true, 0x0042);
    auto fresh = readFrames(hs, 1, 2000);
    expect(fresh.size() == 1 && fresh[0].first == 0x10 && fresh[0].second[2] == 0x42, "  new input after focus returns goes out");

    // Click queued during a reconnect: its position (sent by UDP in the
    // viewer) is queued right in front of it.
    control.notePointer(0x1234, 0xABCD);
    control.close();
    net::shutdownBoth(hs);
    net::closeSocket(hs);
    std::vector<std::pair<uint8_t, Bytes>> got;
    bool auth2 = false;
    std::thread host2([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        auth2 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
        if (auth2) got = readFrames(s, 4, 3000);
        sleepMs(100);
        net::closeSocket(s);
    });
    control.sendMouseButtonExtended(0, true, 1);
    control.sendMouseButtonExtended(0, false, 1);
    host2.join();
    const Bytes pos{0x12, 0x34, 0xAB, 0xCD};
    expect(auth2 && got.size() == 4 && got[0].first == 0x24 && got[0].second == pos && got[1].first == 0x25 &&
               got[1].second[1] == 1 && got[2].first == 0x24 && got[3].first == 0x25 && got[3].second[1] == 0,
           "queued click: position, down, position, up (" + std::to_string(got.size()) + " frames)");
    expect(control.reconnectStats().positioned == 2, "  stats: positioned=2");
    control.stop();
    setCurrent(nullptr);
}

// Pepper's r3 review, item 2.
void r4InputTests() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    Listener l;

    // (a) In flight: the worker has taken key A down from the queue (held
    // in the test hook) when focus leaves. Neither it nor key A up reaches
    // the Mac.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        std::atomic<bool> entered{false}, release{false};
        control.setBeforeFlushSendForTest([&] {
            entered = true;
            for (int i = 0; i < 400 && !release; ++i) sleepMs(5);
        });
        Socket hs = net::kInvalidSocket;
        bool auth = false;
        std::vector<std::pair<uint8_t, Bytes>> got;
        std::thread host([&] {
            hs = l.accept(5000);
            if (hs == net::kInvalidSocket) return;
            auth = hostAuth(hs, sec, Answer::Ok, kFirstAuthMs);
            if (auth) got = readFrames(hs, 1, 1500);
        });
        control.sendKey(true, 0x0041);
        control.sendKey(false, 0x0041);
        for (int i = 0; i < 600 && !entered; ++i) sleepMs(5);
        const size_t queued = control.discardQueuedInput();  // WM_KILLFOCUS while key A down is in flight
        release = true;
        host.join();
        for (int i = 0; i < 100 && control.reconnectStats().reconnects == 0; ++i) sleepMs(10);
        const auto st = control.reconnectStats();
        expect(entered && auth && queued == 1, "r4 in flight: worker held key A down when focus left (1 more queued)");
        expect(got.empty(), "  nothing reached the Mac (" + std::to_string(got.size()) + " frames)");
        expect(st.discarded == 2 && st.flushed == 0 && st.reconnects == 1, "  stats: discarded=2 (1 in flight), flushed=0");
        control.setBeforeFlushSendForTest(nullptr);
        control.sendKey(true, 0x0042);
        auto fresh = readFrames(hs, 1, 2000);
        expect(fresh.size() == 1 && fresh[0].second[2] == 0x42, "  new input after focus returns goes out");
        control.stop();
        net::closeSocket(hs);
    }

    // (b) Full queue: a queued click with its position is at the front when
    // the queue overflows. Both go; no lone click and no lone position.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        std::atomic<bool> release{false};
        control.setBeforeFlushSendForTest([&] { for (int i = 0; i < 400 && !release; ++i) sleepMs(5); });
        std::vector<std::pair<uint8_t, Bytes>> got;
        bool auth = false;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) return;
            auth = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth) got = readFrames(s, ControlChannel::kQueueMax + 2, 4000);
            sleepMs(100);
            net::closeSocket(s);
        });
        control.notePointer(0x1111, 0x2222);
        control.sendMouseButtonExtended(0, true, 1);  // one item: 0x24 + 0x25
        for (size_t i = 0; i < ControlChannel::kQueueMax; ++i) control.sendKey(i % 2 == 0, 0x0041);
        release = true;
        host.join();
        size_t keys = 0, pointer = 0;
        for (auto& f : got) {
            if (f.first == 0x10) ++keys;
            if (f.first == 0x24 || f.first == 0x25) ++pointer;
        }
        const auto st = control.reconnectStats();
        expect(auth && keys == ControlChannel::kQueueMax && pointer == 0,
               "r4 full queue: click and its position pushed out together (" + std::to_string(keys) + " keys, " +
                   std::to_string(pointer) + " pointer frames)");
        expect(st.positioned == 1 && st.dropped == 1 && st.flushed == ControlChannel::kQueueMax,
               "  stats: positioned=1, dropped=1 item, flushed=" + std::to_string(st.flushed));
        control.stop();
    }

    // (c) Too old: the click and its position age out as one item, behind
    // a key the worker holds past kQueueMaxAgeMs.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        std::atomic<int> calls{0};
        control.setBeforeFlushSendForTest([&] {
            if (calls++ == 0) sleepMs(int(ControlChannel::kQueueMaxAgeMs + 300));
        });
        std::vector<std::pair<uint8_t, Bytes>> got;
        bool auth = false;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) return;
            auth = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth) got = readFrames(s, 3, ControlChannel::kQueueMaxAgeMs + 2500);
            sleepMs(100);
            net::closeSocket(s);
        });
        control.notePointer(0x3333, 0x4444);
        control.sendKey(true, 0x0041);
        control.sendMouseButtonExtended(0, true, 1);
        host.join();
        const auto st = control.reconnectStats();
        expect(auth && got.size() == 1 && got[0].first == 0x10,
               "r4 too old: click and its position aged out together (" + std::to_string(got.size()) + " frames)");
        expect(st.dropped == 1 && st.flushed == 1, "  stats: dropped=1 item, flushed=1");
        control.stop();
    }
    setCurrent(nullptr);
}

// A host connection that sends no challenge for `ms` (then a late one),
// watching for anything the viewer sends (a probe or an answer).
bool silentConn(Socket s, const Secret& sec, int ms) {
    uint8_t type = 0;
    Bytes p;
    const Io io = recvFrame(s, Clock::now() + std::chrono::milliseconds(ms), type, p);
    if (io == Io::Ok) return true;
    std::array<uint8_t, kNonceBytes> hn{};
    const Bytes ch = challengeFor(sec, hn);
    sendAllBytes(s, frame(kTypeChallenge, ch.data(), ch.size()));
    return recvFrame(s, Clock::now() + std::chrono::milliseconds(300), type, p) == Io::Ok;
}

// Pepper's r4 review: item 1 (focus loss between check and send) and item 2
// (background NoChallenge on control).
void r5Tests() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    Listener l;

    // (d) The gap between the check and the send: the worker took key A
    // down, the generation matched, and the send found no room (nothing
    // written). Focus leaves exactly then, while the worker waits without
    // the lock. Before the next send the check runs again: nothing goes.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        std::atomic<int> gaps{0};
        size_t queued = 99;
        control.setFlushWouldBlockForTest(1, [&] {
            ++gaps;
            queued = control.discardQueuedInput();  // WM_KILLFOCUS in the gap
        });
        Socket hs = net::kInvalidSocket;
        bool auth = false;
        std::vector<std::pair<uint8_t, Bytes>> got;
        std::thread host([&] {
            hs = l.accept(5000);
            if (hs == net::kInvalidSocket) return;
            auth = hostAuth(hs, sec, Answer::Ok, kFirstAuthMs);
            if (auth) got = readFrames(hs, 1, 1500);
        });
        control.sendKey(true, 0x0041);
        control.sendKey(false, 0x0041);
        host.join();
        for (int i = 0; i < 100 && control.reconnectStats().reconnects == 0; ++i) sleepMs(10);
        const auto st = control.reconnectStats();
        expect(auth && gaps == 1 && queued == 1, "r5 gap: focus left while key A down waited for room (1 more queued)");
        expect(got.empty(), "  nothing reached the Mac (" + std::to_string(got.size()) + " frames)");
        expect(st.discarded == 2 && st.flushed == 0 && st.flushWaits == 1,
               "  stats: discarded=2 (1 rechecked after the gap), flushed=0, flushWaits=1");
        control.sendKey(true, 0x0042);
        auto fresh = readFrames(hs, 1, 2000);
        expect(fresh.size() == 1 && fresh[0].second[2] == 0x42, "  new input after focus returns goes out (blocking again)");
        control.stop();
        net::closeSocket(hs);
    }

    // (e) The commit point: the check passed and send() is next, under the
    // lock. Focus loss now waits for that send (it cannot slip in between),
    // then drops what is still queued. r6: key A down did reach the Mac, so
    // A is released: the Mac gets a pair, never a held key.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        std::atomic<int> commits{0};
        std::atomic<bool> discardDone{false};
        std::atomic<bool> blockedAtCommit{false};
        std::atomic<size_t> queued{99};
        std::thread focus;
        control.setAtCommitForTest([&] {
            if (commits++ != 0) return;
            focus = std::thread([&] { queued = control.discardQueuedInput(); discardDone = true; });
            sleepMs(150);
            blockedAtCommit = !discardDone;  // still waiting for the lock
        });
        Socket hs = net::kInvalidSocket;
        bool auth = false;
        std::vector<std::pair<uint8_t, Bytes>> got;
        std::thread host([&] {
            hs = l.accept(5000);
            if (hs == net::kInvalidSocket) return;
            auth = hostAuth(hs, sec, Answer::Ok, kFirstAuthMs);
            if (auth) got = readFrames(hs, 3, 1500);
        });
        control.sendKey(true, 0x0041);
        control.sendKey(false, 0x0041);
        host.join();
        if (focus.joinable()) focus.join();
        for (int i = 0; i < 100 && control.reconnectStats().reconnects == 0; ++i) sleepMs(10);
        const auto st = control.reconnectStats();
        expect(auth && commits == 1 && blockedAtCommit && queued <= 1,
               "r5 commit: focus loss waited for the send already committed");
        expect(got.size() == 2 && got[0].first == 0x10 && got[0].second[0] == 1 && got[0].second[2] == 0x41 &&
                   got[1].first == 0x10 && got[1].second[0] == 0 && got[1].second[2] == 0x41,
               "  r6: the Mac got key A down and then key A up, a pair, nothing held (" +
                   std::to_string(got.size()) + " frames)");
        expect(st.flushed == 1 && st.discarded == 1 && st.released == 1,
               "  stats: flushed=1, discarded=1 (the queued up), released=1 (sent for the down)");
        control.setAtCommitForTest(nullptr);
        control.stop();
        net::closeSocket(hs);
    }

    // (f) Background NoChallenge: the session is up (authenticated), the
    // control socket drops, and the reconnect's challenge comes 2.5 s late.
    // The worker tries again on control after 0.5 s; no probe, Password
    // mode kept, the session is not ended, the queued key goes out.
    {
        clearKnownModesForTest();
        std::atomic<int> terms{0};
        std::atomic<int> lastO{-1};
        auto c = makeClient(terms, lastO, "127.0.0.1:" + std::to_string(l.port));
        setCurrent(c);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> probed{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) return;
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 1, 2000);
            net::closeSocket(s);  // the control connection drops
            s = l.accept(5000);
            if (s == net::kInvalidSocket) return;
            if (silentConn(s, sec, 2500)) probed = true;
            net::closeSocket(s);
            s = l.accept(5000);
            if (s == net::kInvalidSocket) return;
            auth2 = hostAuth(s, sec, Answer::Ok, 100);
            if (auth2) got = readFrames(s, 64, 2000);
            net::closeSocket(s);
        });
        control.sendKey(true, 0x0041);
        for (int i = 0; i < 300 && control.reconnectStats().reconnects == 0; ++i) sleepMs(10);
        sleepMs(200);
        // Input until the worker sees the dropped socket and reconnects.
        for (int i = 0; i < 200 && !control.reconnectStats().connecting; ++i) {
            control.sendKey(true, 0x0043);
            sleepMs(16);
        }
        for (int i = 0; i < 500 && control.reconnectStats().noChallengeRetries == 0; ++i) sleepMs(10);
        control.sendKey(true, 0x0046);  // typed while the retry waits: queued for it
        host.join();
        const auto st = control.reconnectStats();
        const bool sawF = !got.empty() && got.back().first == 0x10 && got.back().second[2] == 0x46;
        expect(auth1 && first.size() == 1, "r5 background: session up, first key delivered");
        expect(!probed && c->mode() == Client::Mode::Password && knownMode("127.0.0.1:" + std::to_string(l.port)) == HostMode::Password,
               "  late challenge: no probe, nothing sent, Password mode kept");
        expect(terms == 0 && !c->halted(), "  session not ended (no terminal answer, client not halted)");
        expect(st.noChallengeRetries == 1 && auth2 && sawF,
               "  retried on control after backoff, then the queued key went out (" +
                   std::to_string(st.noChallengeRetries) + " retries, " + std::to_string(got.size()) + " frames)");
        control.stop();
        setCurrent(nullptr);
        clearKnownModesForTest();
    }

    // (g) The Mac stays silent through every retry: control pauses (queue
    // dropped, reported once) and the session still goes on. r6: pointer
    // moves and auto-repeat start no new round (no connection reaches the
    // host); a fresh key press does, and that attempt goes through.
    {
        clearKnownModesForTest();
        std::atomic<int> terms{0};
        std::atomic<int> lastO{-1};
        auto c = makeClient(terms, lastO, "127.0.0.1:" + std::to_string(l.port));
        setCurrent(c);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<int> silent{0}, probes{0}, noiseConns{0};
        std::atomic<bool> noiseDone{false}, noiseOver{false};
        std::vector<std::pair<uint8_t, Bytes>> got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) return;
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) readFrames(s, 1, 2000);
            net::closeSocket(s);
            for (int i = 0; i < 1 + kNoChallengeRetries; ++i) {
                s = l.accept(8000);
                if (s == net::kInvalidSocket) return;
                ++silent;
                if (silentConn(s, sec, 2300)) ++probes;
                net::closeSocket(s);
            }
            // Paused: any connection now is a new round nobody asked for.
            while (!noiseDone) {
                s = l.accept(50);
                if (s != net::kInvalidSocket) { ++noiseConns; net::closeSocket(s); }
            }
            noiseOver = true;  // the fresh key's connection is not taken for noise
            s = l.accept(15000);
            if (s == net::kInvalidSocket) return;
            auth2 = hostAuth(s, sec, Answer::Ok, 100);
            if (auth2) got = readFrames(s, 64, 2000);
            net::closeSocket(s);
        });
        control.sendKey(true, 0x0041);
        for (int i = 0; i < 300 && control.reconnectStats().reconnects == 0; ++i) sleepMs(10);
        sleepMs(200);
        for (int i = 0; i < 200 && !control.reconnectStats().connecting; ++i) {
            control.sendKey(true, 0x0044);
            sleepMs(16);
        }
        for (int i = 0; i < 3000 && control.reconnectStats().paused == 0; ++i) sleepMs(10);
        sleepMs(300);  // past the normal retry gap
        const auto mid = control.reconnectStats();
        const uint32_t pausedBits = c->takePausedChannels();
        expect(mid.paused == 1 && mid.noChallengeRetries == uint64_t(kNoChallengeRetries) && silent == 1 + kNoChallengeRetries,
               "r5 retries spent: control paused after " + std::to_string(mid.noChallengeRetries) + " retries");
        expect(probes == 0 && pausedBits == (1u << unsigned(Channel::Control)) && terms == 0 && !c->halted(),
               "  no probe, only control reported paused, session not ended");
        // r6: pointer moves and a held key's auto-repeat (the viewer does
        // not call resumeOnUserKey for those) for 1.5 s, then past the gap.
        UiClock ui;
        for (int i = 0; i < 90; ++i) {
            ui.call([&] { return control.sendMouseMoveAbsolute(uint16_t(100 + i), 200); });
            ui.call([&] { return control.sendKey(true, 0x0044); });  // auto-repeat
            sleepMs(16);
        }
        sleepMs(600);
        noiseDone = true;
        const auto quiet = control.reconnectStats();
        expect(noiseConns == 0 && !quiet.connecting && quiet.pausedNow && quiet.pausedDrops >= 180 &&
                   quiet.noChallengeRetries == uint64_t(kNoChallengeRetries) && quiet.paused == 1,
               "  r6: moves and auto-repeat after the pause start no new round (" + std::to_string(noiseConns) +
                   " connections, " + std::to_string(quiet.pausedDrops) + " dropped)");
        expect(ui.maxMs < kUiBudgetMs && c->takePausedChannels() == 0,
               "  r6: UI calls return at once while paused, no second paused report");
        for (int i = 0; i < 100 && !noiseOver; ++i) sleepMs(10);
        const bool resumed = control.resumeOnUserKey();  // a fresh key press
        control.sendKey(true, 0x0045);
        host.join();
        for (int i = 0; i < 300 && control.reconnectStats().reconnects < 2; ++i) sleepMs(10);
        const auto after = control.reconnectStats();
        expect(resumed && after.resumes == 1 && !after.pausedNow && !control.resumeOnUserKey(),
               "  r6: a fresh key press ends the pause (once)");
        expect(auth2 && got.size() == 1 && got[0].first == 0x10 && got[0].second[2] == 0x45 && after.reconnects == 2,
               "  that key starts a new round, reconnects and goes out; the stale ones were dropped (" +
                   std::to_string(got.size()) + " frames)");
        control.stop();
        setCurrent(nullptr);
        clearKnownModesForTest();
    }
    setCurrent(nullptr);
}

// Pepper's r5 review: item 1 (a key or button down that reached the Mac
// is released on focus loss) and item 2's helper.
void r6Tests() {
    expect(ControlChannel::isFreshKeyDown(0x001E0001) && ControlChannel::isFreshKeyDown(0x20380001),
           "r6 fresh key: WM_KEYDOWN / WM_SYSKEYDOWN with lParam bit 30 clear counts");
    expect(!ControlChannel::isFreshKeyDown(0x401E0001) && !ControlChannel::isFreshKeyDown(0x60380001),
           "  auto-repeat (bit 30 set) does not");

    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    Listener l;
    auto isKey = [](const std::pair<uint8_t, Bytes>& f, int down, uint8_t k) {
        return f.first == 0x10 && f.second.size() == 3 && f.second[0] == down && f.second[2] == k;
    };

    // (h) Handoff: the worker commits key A down at the moment focus leaves
    // (the reconnect hands over right after). The up comes from the viewer
    // only after the focus loss (WM_KEYUP or its own cleanup): the Mac gets
    // A down, the release for it, and that later up is not sent again.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        std::atomic<int> commits{0};
        std::atomic<bool> discardDone{false};
        std::thread focus;
        control.setAtCommitForTest([&] {
            if (commits++ != 0) return;
            focus = std::thread([&] { control.discardQueuedInput(); discardDone = true; });
            sleepMs(50);
        });
        Socket hs = net::kInvalidSocket;
        bool auth = false;
        std::vector<std::pair<uint8_t, Bytes>> got;
        std::thread host([&] {
            hs = l.accept(5000);
            if (hs == net::kInvalidSocket) return;
            auth = hostAuth(hs, sec, Answer::Ok, kFirstAuthMs);
            if (auth) got = readFrames(hs, 4, 2500);
        });
        control.sendKey(true, 0x0041);
        for (int i = 0; i < 300 && !discardDone; ++i) sleepMs(10);
        if (focus.joinable()) focus.join();
        for (int i = 0; i < 300 && control.reconnectStats().reconnects == 0; ++i) sleepMs(10);
        control.sendKey(false, 0x0041);  // after the focus loss
        control.sendKey(true, 0x0042);   // focus back: new input
        control.sendKey(false, 0x0042);
        host.join();
        const auto st = control.reconnectStats();
        expect(auth && discardDone && got.size() == 4 && isKey(got[0], 1, 0x41) && isKey(got[1], 0, 0x41) &&
                   isKey(got[2], 1, 0x42) && isKey(got[3], 0, 0x42),
               "r6 handoff: A down sent at the handoff, up queued after focus loss: one A pair, then B (" +
                   std::to_string(got.size()) + " frames)");
        expect(st.released == 1 && st.swallowed == 1, "  stats: released=1, swallowed=1 (the later A up)");
        control.setAtCommitForTest(nullptr);
        control.stop();
        net::closeSocket(hs);
    }

    // (i) Live: key A and the right button (0x21) went out on the live
    // connection; focus leaves: both ups go at once. The viewer's own ups
    // that follow are not sent again; new input goes after them.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        Socket hs = net::kInvalidSocket;
        bool auth = false;
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::atomic<bool> firstIn{false};
        std::thread host([&] {
            hs = l.accept(5000);
            if (hs == net::kInvalidSocket) return;
            auth = hostAuth(hs, sec, Answer::Ok, kFirstAuthMs);
            if (auth) first = readFrames(hs, 1, 2000);
            firstIn = true;
            if (auth) got = readFrames(hs, 6, 2500);
        });
        control.sendKey(true, 0x0050);  // starts the connection
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        control.sendKey(false, 0x0050);
        control.sendKey(true, 0x0041);
        control.sendMouseButton(1, true);
        sleepMs(100);
        const size_t n = control.discardQueuedInput();
        const auto mid = control.reconnectStats();
        control.sendKey(false, 0x0041);    // viewer: WM_KEYUP after the focus loss
        control.sendMouseButton(1, false);  // viewer: releaseRemoteButtons
        control.sendKey(true, 0x0042);
        host.join();
        const auto st = control.reconnectStats();
        auto isBtn = [](const std::pair<uint8_t, Bytes>& f, int down) {
            return f.first == 0x21 && f.second.size() == 2 && f.second[0] == 1 && f.second[1] == down;
        };
        expect(auth && first.size() == 1 && n == 0 && mid.released == 2 && got.size() == 6 &&
                   isKey(got[0], 0, 0x50) && isKey(got[1], 1, 0x41) && isBtn(got[2], 1) && isKey(got[3], 0, 0x41) &&
                   isBtn(got[4], 0) && isKey(got[5], 1, 0x42),
               "r6 live: focus left with A and the right button down: both ups sent at once, then new input (" +
                   std::to_string(got.size()) + " frames)");
        expect(st.released == 2 && st.swallowed == 2, "  stats: released=2, swallowed=2 (the viewer's later ups)");
        control.stop();
        net::closeSocket(hs);
    }

    // (j) Reconnect: key A and the left button with a click count (0x25)
    // went out live, then the connection dropped. The viewer's A up waits for
    // the reconnect, and focus leaves before it is back. The new connection
    // gets A up and the button up (same frame type and click count) before
    // anything else; the viewer's later button up is not sent again.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> firstIn{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) return;
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 2, 2000);
            firstIn = true;
            Socket s2 = l.accept(5000);
            net::closeSocket(s);
            if (s2 == net::kInvalidSocket) return;
            auth2 = hostAuth(s2, sec, Answer::Ok);  // 600 ms: focus leaves meanwhile
            if (auth2) got = readFrames(s2, 4, 2000);
            net::closeSocket(s2);
        });
        control.sendKey(true, 0x0041);
        for (int i = 0; i < 300 && control.reconnectStats().reconnects == 0; ++i) sleepMs(10);
        control.sendMouseButtonExtended(0, true, 2);
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        control.close();                 // the connection dropped
        control.sendKey(false, 0x0041);  // waits for the reconnect
        for (int i = 0; i < 100 && !control.reconnectStats().connecting; ++i) sleepMs(10);
        const size_t n = control.discardQueuedInput();
        const auto mid = control.reconnectStats();
        for (int i = 0; i < 300 && control.reconnectStats().reconnects < 2; ++i) sleepMs(10);
        control.sendMouseButtonExtended(0, false, 2);  // viewer: releaseRemoteButtons
        control.sendKey(true, 0x0042);
        host.join();
        const auto st = control.reconnectStats();
        const bool btnUp = got.size() >= 2 && got[1].first == 0x25 && got[1].second.size() == 3 &&
                           got[1].second[0] == 0 && got[1].second[1] == 0 && got[1].second[2] == 2;
        expect(auth1 && first.size() == 2 && mid.connecting && n == 1 && mid.released == 0,
               "r6 reconnect: A and the left button were down when the connection dropped; focus left during the reconnect");
        expect(auth2 && got.size() == 3 && isKey(got[0], 0, 0x41) && btnUp && isKey(got[2], 1, 0x42),
               "  the new connection got A up and the button up (0x25, 2 clicks) first, then B; nothing more (" +
                   std::to_string(got.size()) + " frames)");
        expect(st.released == 2 && st.swallowed == 1, "  stats: released=2, swallowed=1 (the viewer's later button up)");
        control.stop();
    }

    // (k) Found in the win01 hand test: key X and the right button went
    // down while control was reconnecting, so they waited in the queue, and
    // focus left before the reconnect was back: both downs are dropped. The
    // viewer handles X's WM_KEYUP (still in its message queue) and the
    // button up only after that: their downs never reached the Mac, so they
    // are not sent either. B goes out as usual.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> firstIn{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) return;
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 2, 2000);
            firstIn = true;
            Socket s2 = l.accept(5000);
            net::closeSocket(s);
            if (s2 == net::kInvalidSocket) return;
            auth2 = hostAuth(s2, sec, Answer::Ok);  // 600 ms: focus leaves meanwhile
            if (auth2) got = readFrames(s2, 4, 2000);
            net::closeSocket(s2);
        });
        control.sendKey(true, 0x0041);
        control.sendKey(false, 0x0041);
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        control.close();                 // the connection dropped
        control.sendKey(true, 0x0058);   // starts the reconnect, waits for it
        control.sendMouseButton(1, true);
        for (int i = 0; i < 100 && !control.reconnectStats().connecting; ++i) sleepMs(10);
        const size_t n = control.discardQueuedInput();
        const auto mid = control.reconnectStats();
        control.sendKey(false, 0x0058);  // the WM_KEYUP handled after the focus change
        control.sendMouseButton(1, false);
        for (int i = 0; i < 300 && control.reconnectStats().reconnects < 2; ++i) sleepMs(10);
        control.sendKey(true, 0x0042);
        control.sendKey(false, 0x0042);
        host.join();
        const auto st = control.reconnectStats();
        expect(auth1 && first.size() == 2 && mid.connecting && n == 2 && mid.released == 0,
               "r6 dropped downs: X and the right button waited for the reconnect when focus left (2 dropped)");
        expect(auth2 && got.size() == 2 && isKey(got[0], 1, 0x42) && isKey(got[1], 0, 0x42),
               "  their later ups were not sent: the new connection got only B down and up (" +
                   std::to_string(got.size()) + " frames)");
        expect(st.released == 0 && st.swallowed == 2, "  stats: released=0, swallowed=2 (X up, button up)");
        control.stop();
    }

    // (l) Found in the win01 hand test: key A is held on the live
    // connection, the Mac resets it, and the viewer's next key X still sees
    // it as live. Its send fails, so X down waits for the reconnect; focus
    // leaves before that. The Mac must get A up (A was down) but no X up:
    // X down never reached it.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> reset{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) { reset = true; return; }
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 1, 2000);
            linger lg{1, 0};  // the close sends RST
            setsockopt(s, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&lg), sizeof(lg));
            net::closeSocket(s);
            reset = true;
            Socket s2 = l.accept(5000);
            if (s2 == net::kInvalidSocket) return;
            auth2 = hostAuth(s2, sec, Answer::Ok);  // 600 ms: focus leaves meanwhile
            if (auth2) got = readFrames(s2, 4, 2000);
            net::closeSocket(s2);
        });
        control.sendKey(true, 0x0041);
        for (int i = 0; i < 300 && !reset; ++i) sleepMs(10);
        sleepMs(200);                      // the RST has arrived
        control.sendKey(true, 0x0058);   // the send fails: waits for the reconnect
        for (int i = 0; i < 100 && !control.reconnectStats().connecting; ++i) sleepMs(10);
        const size_t n = control.discardQueuedInput();
        const auto mid = control.reconnectStats();
        control.sendKey(false, 0x0058);
        for (int i = 0; i < 300 && control.reconnectStats().reconnects < 2; ++i) sleepMs(10);
        control.sendKey(true, 0x0042);
        control.sendKey(false, 0x0042);
        host.join();
        const auto st = control.reconnectStats();
        expect(auth1 && first.size() == 1 && isKey(first[0], 1, 0x41) && mid.connecting && n == 1,
               "r6 failed send: A held, the Mac reset the connection, X's send failed and X waited; focus left");
        expect(auth2 && got.size() == 3 && isKey(got[0], 0, 0x41) && isKey(got[1], 1, 0x42) && isKey(got[2], 0, 0x42),
               "  the new connection got A up, then B; no X up (" + std::to_string(got.size()) + " frames)");
        expect(st.released == 1 && st.swallowed == 1, "  stats: released=1 (A), swallowed=1 (X up)");
        control.stop();
    }
    setCurrent(nullptr);
}

// Host side of the r7 checks: every key or button the Mac gets down also
// gets its up, and no up arrives for something it does not hold. `held` is
// what it already holds when these frames start.
bool pairedOnly(const std::vector<std::pair<uint8_t, Bytes>>& got, std::set<int> held, std::string& why) {
    for (size_t i = 0; i < got.size(); ++i) {
        const auto& f = got[i];
        int id = -1, down = 0;
        if (f.first == 0x10 && f.second.size() == 3) { id = (f.second[1] << 8) | f.second[2]; down = f.second[0]; }
        else if (f.first == 0x21 && f.second.size() == 2) { id = 0x10000 | f.second[0]; down = f.second[1]; }
        else if (f.first == 0x25 && f.second.size() == 3) { id = 0x10000 | f.second[0]; down = f.second[1]; }
        else continue;
        if (down) { held.insert(id); continue; }
        if (!held.erase(id)) { why = "lone up at frame " + std::to_string(i); return false; }
    }
    if (!held.empty()) { why = std::to_string(held.size()) + " left held"; return false; }
    why = "paired";
    return true;
}

// Pepper's r6 review. Item 1: every path that drops input unsent follows one
// rule (a down that never went out takes its up with it; an up whose down
// reached the Mac is still delivered). Focus loss and a failed live send
// are (h)-(l) above; these are the queue's own drops. Item 2: a button up
// that is not sent again takes its queued pointer position along.
void r7Tests() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    auto isKey = [](const std::pair<uint8_t, Bytes>& f, int down, uint8_t k) {
        return f.first == 0x10 && f.second.size() == 3 && f.second[0] == down && f.second[2] == k;
    };
    const std::string hostKey = "127.0.0.1:" + std::to_string(l.port);

    // (m) Aged out: A reached the Mac down, then the connection dropped. A up and
    // X down wait while the Mac's challenge is late twice (background
    // NoChallenge retries), and age out when X up is queued 3.3 s later.
    // The Mac still gets A up (first, owed) and never a lone X up.
    {
        clearKnownModesForTest();
        std::atomic<int> terms{0};
        std::atomic<int> lastO{-1};
        auto c = makeClient(terms, lastO, hostKey);
        setCurrent(c);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> firstIn{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) { firstIn = true; return; }
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 1, 2000);
            firstIn = true;
            for (int i = 0; i < 2; ++i) {
                Socket q = l.accept(5000);
                if (i == 0) net::closeSocket(s);
                if (q == net::kInvalidSocket) return;
                silentConn(q, sec, 2300);
                net::closeSocket(q);
            }
            s = l.accept(8000);
            if (s == net::kInvalidSocket) return;
            auth2 = hostAuth(s, sec, Answer::Ok, 100);
            if (auth2) got = readFrames(s, 4, 2000);
            net::closeSocket(s);
        });
        control.sendKey(true, 0x0041);
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        control.close();                 // the connection dropped
        control.sendKey(false, 0x0041);  // waits for the reconnect
        control.sendKey(true, 0x0058);
        sleepMs(int(ControlChannel::kQueueMaxAgeMs + 300));
        const auto mid = control.reconnectStats();
        control.sendKey(false, 0x0058);  // A up and X down age out here
        control.sendKey(true, 0x0042);
        control.sendKey(false, 0x0042);
        host.join();
        const auto st = control.reconnectStats();
        std::string why;
        const bool paired = pairedOnly(got, {0x41}, why);
        expect(auth1 && first.size() == 1 && isKey(first[0], 1, 0x41) && mid.connecting && mid.reconnects == 1,
               "r7 aged: A down reached the Mac; A up and X down still waited for the reconnect after 3.3 s");
        expect(auth2 && got.size() == 3 && isKey(got[0], 0, 0x41) && isKey(got[1], 1, 0x42) && isKey(got[2], 0, 0x42) && paired,
               "  aged out: the Mac got A up first, then B; no lone X up (" + std::to_string(got.size()) + " frames, " + why + ")");
        expect(st.owedOnDrop == 1 && st.swallowed == 1, "  stats: owedOnDrop=1 (A up), swallowed=1 (X up)");
        control.stop();
        setCurrent(nullptr);
        clearKnownModesForTest();
    }

    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);

    // (n) Full queue: A reached the Mac down, the connection dropped, and while it
    // is re-made the queue overflows. A up, X down and the first C down are
    // pushed out. The Mac gets A up first, the C presses that are whole,
    // and no lone X up or C up.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> firstIn{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) { firstIn = true; return; }
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 1, 2000);
            firstIn = true;
            Socket s2 = l.accept(5000);
            net::closeSocket(s);
            if (s2 == net::kInvalidSocket) return;
            auth2 = hostAuth(s2, sec, Answer::Ok);  // 600 ms: the queue fills meanwhile
            if (auth2) got = readFrames(s2, 300, 2500);
            net::closeSocket(s2);
        });
        control.sendKey(true, 0x0041);
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        control.close();
        control.sendKey(false, 0x0041);
        control.sendKey(true, 0x0058);
        for (size_t i = 0; i + 2 < ControlChannel::kQueueMax; ++i) control.sendKey(i % 2 == 0, 0x0043);
        control.sendKey(false, 0x0058);  // pushes out A up
        control.sendKey(true, 0x0042);   // pushes out X down
        control.sendKey(false, 0x0042);  // pushes out the first C down
        host.join();
        const auto st = control.reconnectStats();
        std::string why;
        const bool paired = pairedOnly(got, {0x41}, why);
        size_t x = 0, cPairs = 0;
        for (size_t i = 0; i < got.size(); ++i) {
            if (got[i].first == 0x10 && got[i].second.size() == 3 && got[i].second[2] == 0x58) ++x;
            if (isKey(got[i], 1, 0x43)) ++cPairs;
        }
        const size_t pairs = (ControlChannel::kQueueMax - 2) / 2 - 1;
        expect(auth1 && auth2 && got.size() == 1 + 2 * pairs + 2 && isKey(got[0], 0, 0x41) && x == 0 && cPairs == pairs &&
                   isKey(got[got.size() - 2], 1, 0x42) && isKey(got.back(), 0, 0x42) && paired,
               "r7 full queue: A up first, " + std::to_string(cPairs) + " whole C presses, B; no X, no lone C up (" +
                   std::to_string(got.size()) + " frames, " + why + ")");
        expect(st.owedOnDrop == 1 && st.swallowed == 2, "  stats: owedOnDrop=1 (A up), swallowed=2 (X up, first C up)");
        control.stop();
    }

    // (o) A flush that fails before any byte goes out (send buffer full
    // for 2 s): X down is dropped there, so X up queued behind it is not
    // sent on the next connection; A up (A reached the Mac down) still is.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false, auth3 = false;
        std::atomic<bool> firstIn{false};
        std::vector<std::pair<uint8_t, Bytes>> first, mid, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) { firstIn = true; return; }
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 1, 2000);
            firstIn = true;
            Socket s2 = l.accept(5000);
            net::closeSocket(s);
            if (s2 == net::kInvalidSocket) return;
            auth2 = hostAuth(s2, sec, Answer::Ok, 100);
            if (auth2) mid = readFrames(s2, 1, 3500);  // the viewer gives up on it
            net::closeSocket(s2);
            Socket s3 = l.accept(8000);
            if (s3 == net::kInvalidSocket) return;
            auth3 = hostAuth(s3, sec, Answer::Ok, 100);
            if (auth3) got = readFrames(s3, 4, 2000);
            net::closeSocket(s3);
        });
        control.sendKey(true, 0x0041);
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        control.setFlushWouldBlockForTest(1000000, [] { sleepMs(60); });
        control.close();
        const auto before = control.reconnectStats();
        control.sendKey(true, 0x0058);   // the flush of this one fails
        control.sendKey(false, 0x0041);
        control.sendKey(false, 0x0058);
        for (int i = 0; i < 600 && control.reconnectStats().dropped == before.dropped; ++i) sleepMs(10);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        control.setFlushWouldBlockForTest(0, nullptr);
        sleepMs(int(ControlChannel::kRetryGapMs + 50));  // B may start the next attempt
        const auto failed = control.reconnectStats();
        control.sendKey(true, 0x0042);
        control.sendKey(false, 0x0042);
        host.join();
        const auto st = control.reconnectStats();
        std::string why;
        const bool paired = pairedOnly(got, {0x41}, why);
        expect(auth1 && auth2 && mid.empty() && failed.dropped == before.dropped + 1 && failed.flushWaits > 0,
               "r7 failed flush: nothing of X down went out in 2 s; it was dropped and the connection given up");
        expect(auth3 && got.size() == 3 && isKey(got[0], 0, 0x41) && isKey(got[1], 1, 0x42) && isKey(got[2], 0, 0x42) && paired,
               "  next connection: A up, then B; no lone X up (" + std::to_string(got.size()) + " frames, " + why + ")");
        expect(st.swallowed == 1, "  stats: swallowed=1 (X up)");
        control.stop();
    }

    // (p) Item 2: the left button went down live with the pointer known
    // (notePointer, as the viewer does for its UDP moves), behind its 0x24
    // position (no POINTER_SYNC: a Mac host), the connection
    // dropped, and focus left: the button up is owed. The viewer's own
    // button up (releaseRemoteButtons) is queued as a positioned click.
    // After the reconnect the Mac gets the owed up, and neither that later
    // up nor its old position: the Mac cursor does not move.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> firstIn{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) { firstIn = true; return; }
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 4, 2000);
            firstIn = true;
            Socket s2 = l.accept(5000);
            net::closeSocket(s);
            if (s2 == net::kInvalidSocket) return;
            auth2 = hostAuth(s2, sec, Answer::Ok);
            if (auth2) got = readFrames(s2, 4, 2000);
            net::closeSocket(s2);
        });
        control.sendKey(true, 0x0050);  // starts the connection
        control.sendKey(false, 0x0050);
        for (int i = 0; i < 300 && control.reconnectStats().reconnects == 0; ++i) sleepMs(10);
        control.notePointer(0x5555, 0x6666);
        control.sendMouseButton(0, true);   // live, behind its 0x24: the Mac has it down
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        control.close();                    // the connection dropped
        control.discardQueuedInput();       // focus leaves: button up owed
        control.sendMouseButton(0, false);  // viewer: releaseRemoteButtons, queued with 0x24
        for (int i = 0; i < 300 && control.reconnectStats().reconnects < 2; ++i) sleepMs(10);
        control.sendKey(true, 0x0042);
        control.sendKey(false, 0x0042);
        host.join();
        const auto st = control.reconnectStats();
        size_t positions = 0;
        for (const auto& f : got) if (f.first == 0x24) ++positions;
        std::string why;
        const bool paired = pairedOnly(got, {0x10000}, why);
        const bool btnUp = !got.empty() && got[0].first == 0x21 && got[0].second.size() == 2 && got[0].second[0] == 0 &&
                           got[0].second[1] == 0;
        const Bytes livePos{0x55, 0x55, 0x66, 0x66};
        expect(auth1 && first.size() == 4 && first[2].first == 0x24 && first[2].second == livePos &&
                   first[3].first == 0x21 && st.positioned == 1,
               "r7 position: left button down went out live behind its 0x24; its later up was queued with the pointer position");
        expect(auth2 && got.size() == 3 && btnUp && positions == 0 && isKey(got[1], 1, 0x42) && isKey(got[2], 0, 0x42) && paired,
               "  after the reconnect: the owed button up, then B; no 0x24, the Mac cursor did not move (" +
                   std::to_string(got.size()) + " frames, " + why + ")");
        expect(st.released == 1 && st.swallowed == 1 && st.positionsSkipped == 1,
               "  stats: released=1, swallowed=1, positionsSkipped=1");
        control.stop();
    }
    setCurrent(nullptr);

    // (q) Paused: A and B reached the Mac down, then the Mac stays silent through
    // every retry. A up waited in the queue (dropped when control paused);
    // B up and a whole X press come while paused. A fresh key press
    // reconnects: the Mac gets A up and B up first, then E; no X.
    {
        clearKnownModesForTest();
        std::atomic<int> terms{0};
        std::atomic<int> lastO{-1};
        auto c = makeClient(terms, lastO, hostKey);
        setCurrent(c);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> firstIn{false};
        std::atomic<int> silent{0};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) { firstIn = true; return; }
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 2, 2000);
            firstIn = true;
            for (int i = 0; i < 1 + kNoChallengeRetries; ++i) {
                Socket q = l.accept(8000);
                if (i == 0) net::closeSocket(s);
                if (q == net::kInvalidSocket) return;
                ++silent;
                silentConn(q, sec, 2300);
                net::closeSocket(q);
            }
            s = l.accept(20000);
            if (s == net::kInvalidSocket) return;
            auth2 = hostAuth(s, sec, Answer::Ok, 100);
            if (auth2) got = readFrames(s, 5, 2000);
            net::closeSocket(s);
        });
        control.sendKey(true, 0x0041);
        control.sendKey(true, 0x0042);
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        control.close();
        control.sendKey(false, 0x0041);  // waits through the retries
        for (int i = 0; i < 3000 && control.reconnectStats().paused == 0; ++i) sleepMs(10);
        control.sendKey(false, 0x0042);  // paused: dropped, B up owed
        control.sendKey(true, 0x0058);   // paused: a whole press dropped
        control.sendKey(false, 0x0058);
        control.sendMouseMoveAbsolute(300, 300);
        const auto mid = control.reconnectStats();
        const bool resumed = control.resumeOnUserKey();
        control.sendKey(true, 0x0045);
        control.sendKey(false, 0x0045);
        host.join();
        const auto st = control.reconnectStats();
        std::string why;
        const bool paired = pairedOnly(got, {0x41, 0x42}, why);
        expect(auth1 && first.size() == 2 && silent == 1 + kNoChallengeRetries && mid.pausedNow && mid.owedOnDrop == 2 &&
                   mid.pausedDrops == 4,
               "r7 paused: A up dropped at the pause and B up while paused are owed (" + std::to_string(mid.owedOnDrop) +
                   "), X press and a move dropped");
        expect(resumed && auth2 && got.size() == 4 && isKey(got[0], 0, 0x41) && isKey(got[1], 0, 0x42) &&
                   isKey(got[2], 1, 0x45) && isKey(got[3], 0, 0x45) && paired,
               "  fresh key: the Mac got A up and B up first, then E; no X (" + std::to_string(got.size()) + " frames, " +
                   why + ")");
        expect(st.released == 2, "  stats: released=2");
        control.stop();
        setCurrent(nullptr);
        clearKnownModesForTest();
    }
}

// Pepper's r7 review. Item 1: the worker drops what aged out before it
// sends owed releases, and both before the next input or the socket
// handover, so an up that ages out only after the reconnect still reaches
// the Mac before the next key, and at once when nothing else waits.
// Item 2: an item the worker took from the queue but has not sent (send
// buffer full) follows the drop rule too: when its up is dropped, it is
// cancelled, and the Mac gets neither.
void r8Tests() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    auto isKey = [](const std::pair<uint8_t, Bytes>& f, int down, uint8_t k) {
        return f.first == 0x10 && f.second.size() == 3 && f.second[0] == down && f.second[2] == k;
    };
    auto count = [](const std::vector<std::pair<uint8_t, Bytes>>& got, uint8_t k) {
        size_t n = 0;
        for (const auto& f : got) if (f.first == 0x10 && f.second.size() == 3 && f.second[2] == k) ++n;
        return n;
    };
    const std::string hostKey = "127.0.0.1:" + std::to_string(l.port);
    constexpr uint16_t kShift = 0x0038;

    // (r) Shift went down live, then the connection dropped. Shift up waits
    // for the reconnect, K (a whole press) 2 s later. Nothing else is
    // queued, so Shift up is found aged only by the worker, after the new
    // connection is up (the Mac's challenge is late once: about 3.5 s).
    // The Mac gets Shift up before K, never K with Shift held.
    for (int empty = 0; empty < 2; ++empty) {
        clearKnownModesForTest();
        std::atomic<int> terms{0};
        std::atomic<int> lastO{-1};
        auto c = makeClient(terms, lastO, hostKey);
        setCurrent(c);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> firstIn{false}, upIn{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got1, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) { firstIn = true; upIn = true; return; }
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 1, 2000);
            firstIn = true;
            Socket q = l.accept(5000);
            net::closeSocket(s);
            if (q == net::kInvalidSocket) { upIn = true; return; }
            silentConn(q, sec, 2300);
            net::closeSocket(q);
            s = l.accept(8000);
            if (s == net::kInvalidSocket) { upIn = true; return; }
            auth2 = hostAuth(s, sec, Answer::Ok, 1000);
            if (auth2 && empty) got1 = readFrames(s, 1, 1000);  // with no other input
            upIn = true;
            if (auth2) got = readFrames(s, empty ? 2 : 3, 3000);
            net::closeSocket(s);
        });
        control.sendKey(true, kShift);
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        control.close();                    // the connection dropped
        control.sendKey(false, kShift);     // waits for the reconnect
        if (!empty) {
            sleepMs(2000);
            const auto mid = control.reconnectStats();
            control.sendKey(true, 0x004B);  // K: queued before Shift up ages
            control.sendKey(false, 0x004B);
            host.join();
            const auto st = control.reconnectStats();
            std::string why;
            const bool paired = pairedOnly(got, {kShift}, why);
            expect(auth1 && first.size() == 1 && isKey(first[0], 1, 0x38) && mid.connecting && mid.reconnects == 1,
                   "r8 aged after reconnect: Shift down reached the Mac; Shift up and K waited for the reconnect");
            expect(auth2 && got.size() == 3 && isKey(got[0], 0, 0x38) && isKey(got[1], 1, 0x4B) && isKey(got[2], 0, 0x4B) &&
                       paired,
                   "  Shift up aged out after the reconnect: the Mac got Shift up before K (" + std::to_string(got.size()) +
                       " frames, " + why + ")");
            expect(st.owedOnDrop == 1 && st.released == 1 && st.swallowed == 0,
                   "  stats: owedOnDrop=1 (found by the worker), released=1");
        } else {
            for (int i = 0; i < 1000 && !upIn; ++i) sleepMs(10);
            const auto mid = control.reconnectStats();
            control.sendKey(true, 0x004B);  // only after the Mac got Shift up (or gave up waiting)
            control.sendKey(false, 0x004B);
            host.join();
            const auto st = control.reconnectStats();
            std::string why;
            std::vector<std::pair<uint8_t, Bytes>> all = got1;
            all.insert(all.end(), got.begin(), got.end());
            const bool paired = pairedOnly(all, {kShift}, why);
            expect(auth1 && auth2 && got1.size() == 1 && isKey(got1[0], 0, 0x38) && mid.owedOnDrop == 1 && mid.released == 1,
                   "r8 aged after reconnect, queue empty: Shift up went at once, with no other input (" +
                       std::to_string(got1.size()) + " frames)");
            expect(got.size() == 2 && isKey(got[0], 1, 0x4B) && isKey(got[1], 0, 0x4B) && paired && st.reconnects == 2,
                   "  then K live on the same connection (" + std::to_string(got.size()) + " frames, " + why + ")");
        }
        control.stop();
        setCurrent(nullptr);
        clearKnownModesForTest();
    }

    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);

    // (s) Full queue, item 2: D down is taken by the worker after the
    // reconnect and waits with the send buffer full. D up is queued behind
    // it and pushed out of the full queue by 256 C events. D down is
    // cancelled: the Mac gets the whole C presses and no D at all.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> firstIn{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) { firstIn = true; return; }
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 2, 2000);
            firstIn = true;
            Socket s2 = l.accept(5000);
            net::closeSocket(s);
            if (s2 == net::kInvalidSocket) return;
            auth2 = hostAuth(s2, sec, Answer::Ok, 100);
            if (auth2) got = readFrames(s2, ControlChannel::kQueueMax + 4, 3000);
            net::closeSocket(s2);
        });
        control.sendKey(true, 0x0050);
        control.sendKey(false, 0x0050);
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        control.setFlushWouldBlockForTest(1000000, [] { sleepMs(20); });
        control.close();
        const auto before = control.reconnectStats();
        control.sendKey(true, 0x0044);  // D down: taken by the worker, cannot go out
        for (int i = 0; i < 300 && control.reconnectStats().flushWaits == before.flushWaits; ++i) sleepMs(10);
        const auto inFlight = control.reconnectStats();
        control.sendKey(false, 0x0044);  // D up: queued behind it
        for (size_t i = 0; i < ControlChannel::kQueueMax; ++i) control.sendKey(i % 2 == 0, 0x0043);  // pushes D up out
        const auto mid = control.reconnectStats();
        control.setFlushWouldBlockForTest(0, nullptr);
        host.join();
        const auto st = control.reconnectStats();
        std::string why;
        const bool paired = pairedOnly(got, {}, why);
        size_t cDown = 0;
        for (const auto& f : got) if (isKey(f, 1, 0x43)) ++cDown;
        expect(auth1 && first.size() == 2 && inFlight.flushWaits > before.flushWaits && inFlight.connecting &&
                   mid.dropped == before.dropped + 1,
               "r8 in flight, full queue: D down waited with the send buffer full; D up was pushed out of the queue");
        expect(auth2 && count(got, 0x44) == 0 && cDown == ControlChannel::kQueueMax / 2 &&
                   got.size() == ControlChannel::kQueueMax && paired,
               "  D down was cancelled: the Mac got " + std::to_string(cDown) + " whole C presses and no D (" +
                   std::to_string(got.size()) + " frames, " + why + ")");
        expect(st.cancelledInFlight == 1 && st.owedOnDrop == 0, "  stats: cancelledInFlight=1, owedOnDrop=0");
        control.stop();
    }

    // (t) Aged out, item 2: D down and D up wait for the reconnect. The
    // worker takes D down and is slow to send it (3.3 s, then the send
    // buffer is full); B down comes meanwhile and D up is found aged out.
    // D down is cancelled: the Mac gets B and no D.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> firstIn{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) { firstIn = true; return; }
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 2, 2000);
            firstIn = true;
            Socket s2 = l.accept(5000);
            net::closeSocket(s);
            if (s2 == net::kInvalidSocket) return;
            auth2 = hostAuth(s2, sec, Answer::Ok, 100);
            if (auth2) got = readFrames(s2, 3, 7000);
            net::closeSocket(s2);
        });
        control.sendKey(true, 0x0050);
        control.sendKey(false, 0x0050);
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        std::atomic<bool> slow{false};
        control.setBeforeFlushSendForTest([&] {
            if (!slow.exchange(true)) sleepMs(int(ControlChannel::kQueueMaxAgeMs + 300));
        });
        control.setFlushWouldBlockForTest(1000000, [] { sleepMs(20); });
        control.close();
        const auto before = control.reconnectStats();
        control.sendKey(true, 0x0044);
        control.sendKey(false, 0x0044);
        for (int i = 0; i < 600 && control.reconnectStats().flushWaits == before.flushWaits; ++i) sleepMs(10);
        const auto inFlight = control.reconnectStats();
        control.sendKey(true, 0x0042);   // D up (3.3 s old) ages out here
        const auto mid = control.reconnectStats();
        control.setFlushWouldBlockForTest(0, nullptr);
        control.sendKey(false, 0x0042);
        host.join();
        control.setBeforeFlushSendForTest(nullptr);
        const auto st = control.reconnectStats();
        std::string why;
        const bool paired = pairedOnly(got, {}, why);
        expect(auth1 && first.size() == 2 && slow && inFlight.flushWaits > before.flushWaits && inFlight.connecting &&
                   mid.dropped == before.dropped + 1,
               "r8 in flight, aged: D down waited 3.3 s and then with the send buffer full; D up aged out");
        expect(auth2 && got.size() == 2 && isKey(got[0], 1, 0x42) && isKey(got[1], 0, 0x42) && count(got, 0x44) == 0 && paired,
               "  D down was cancelled: the Mac got B and no D (" + std::to_string(got.size()) + " frames, " + why + ")");
        expect(st.cancelledInFlight == 1 && st.owedOnDrop == 0, "  stats: cancelledInFlight=1, owedOnDrop=0");
        control.stop();
    }
    setCurrent(nullptr);
}

// Pepper's r8 review: the worker lets the lock go while it waits for room
// in the send buffer. An up the UI thread drops meanwhile (aged out) makes
// a release owed; that release must reach the Mac before the item the
// worker is holding, never after it.
void r9Tests() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    auto isKey = [](const std::pair<uint8_t, Bytes>& f, int down, uint8_t k) {
        return f.first == 0x10 && f.second.size() == 3 && f.second[0] == down && f.second[2] == k;
    };
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    constexpr uint16_t kShift = 0x0038;

    // (u) Shift went down live, then the connection dropped. K down (K is
    // still held) and Shift up wait for the reconnect. The worker takes K
    // down, is slow (2 s) and then finds the send buffer full; while it
    // waits without the lock, B down comes and Shift up is found aged out
    // by the UI thread. The Mac must get Shift up before K down.
    {
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<bool> firstIn{false};
        std::vector<std::pair<uint8_t, Bytes>> first, got;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) { firstIn = true; return; }
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            if (auth1) first = readFrames(s, 1, 2000);
            firstIn = true;
            Socket s2 = l.accept(5000);
            net::closeSocket(s);
            if (s2 == net::kInvalidSocket) return;
            auth2 = hostAuth(s2, sec, Answer::Ok, 100);
            if (auth2) got = readFrames(s2, 5, 7000);
            net::closeSocket(s2);
        });
        control.sendKey(true, kShift);
        for (int i = 0; i < 300 && !firstIn; ++i) sleepMs(10);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        std::atomic<bool> slow{false};
        control.setBeforeFlushSendForTest([&] {
            if (!slow.exchange(true)) sleepMs(2000);
        });
        control.setFlushWouldBlockForTest(1000000, [] { sleepMs(20); });
        control.close();                        // the connection dropped
        const auto before = control.reconnectStats();
        control.sendKey(true, 0x004B);          // K down: taken by the worker
        control.sendKey(false, kShift);         // Shift up: queued behind it
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 600 && control.reconnectStats().flushWaits == before.flushWaits; ++i) sleepMs(10);
        const auto inFlight = control.reconnectStats();  // K down waits for room, lock let go
        std::this_thread::sleep_until(t0 + std::chrono::milliseconds(ControlChannel::kQueueMaxAgeMs + 300));
        control.sendKey(true, 0x0042);          // B down: Shift up (3.3 s old) ages out here
        const auto mid = control.reconnectStats();
        control.setFlushWouldBlockForTest(0, nullptr);
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
        control.sendKey(false, 0x004B);
        control.sendKey(false, 0x0042);
        host.join();
        control.setBeforeFlushSendForTest(nullptr);
        const auto st = control.reconnectStats();
        std::string why;
        const bool paired = pairedOnly(got, {kShift}, why);
        expect(auth1 && first.size() == 1 && isKey(first[0], 1, 0x38) && slow &&
                   inFlight.flushWaits > before.flushWaits && inFlight.connecting && mid.connecting &&
                   mid.owedOnDrop == before.owedOnDrop + 1 && mid.flushed == before.flushed,
               "r9 owed while in flight: K down waited for room without the lock; Shift up aged out meanwhile");
        expect(auth2 && got.size() == 5 && isKey(got[0], 0, 0x38) && isKey(got[1], 1, 0x4B) && isKey(got[2], 1, 0x42) &&
                   isKey(got[3], 0, 0x4B) && isKey(got[4], 0, 0x42) && paired,
               "  the Mac got Shift up before K down, then B, K up, B up (" + std::to_string(got.size()) + " frames, " +
                   why + ")");
        expect(st.owedBeforeInput == 1 && st.released == 1 && st.cancelledInFlight == 0 && st.swallowed == 0,
               "  stats: owedBeforeInput=1, released=1, cancelledInFlight=0");
        control.stop();
    }
    setCurrent(nullptr);
}

// Pepper's PR-C review r2, items 2 and 5. A read-only viewer (--no-control)
// sends no input, so keepSession() is what makes (and re-makes) its
// authenticated connection; and the Mac's "replaced" notice halts the
// attempt so nothing reconnects and takes the session back.
void prcR2Tests() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);

    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    const uint8_t notice[ControlChannel::kHostNoticeBytes] = {'M', 'R', 'C', '1', 1, kTypeResult, 0, 1, 6};
    expect(ControlChannel::isReplacedNotice(notice, ControlChannel::kHostNoticeBytes) &&
               !ControlChannel::isReplacedNotice(notice, ControlChannel::kHostNoticeBytes - 1),
           "prc r2: replaced notice recognised, a partial one not");

    // (a) No input at all: keepSession connects and authenticates.
    bool auth1 = false, auth2 = false;
    std::atomic<bool> dropNow{false}, dropped{false}, sendNotice{false}, noticeSent{false};
    std::thread host([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        auth1 = hostAuth(s, sec, Answer::Ok, 100);
        while (!dropNow) sleepMs(10);
        net::shutdownBoth(s);
        net::closeSocket(s);  // the Mac dropped it without a notice
        dropped = true;
        Socket s2 = l.accept(8000);
        if (s2 == net::kInvalidSocket) return;
        auth2 = hostAuth(s2, sec, Answer::Ok, 100);
        while (!sendNotice) sleepMs(10);
        const Bytes p{6};
        noticeSent = sendAllBytes(s2, frame(kTypeResult, p.data(), p.size()));
        sleepMs(300);
        net::closeSocket(s2);
    });
    const bool started = control.keepSession();
    for (int i = 0; i < 500 && (control.reconnectStats().connecting || control.reconnectStats().reconnects == 0); ++i) sleepMs(10);
    expect(started && auth1 && control.reconnectStats().reconnects == 1 && control.sentEvents() == 0,
           "prc r2 read-only: keepSession made the authenticated session, no input sent");
    expect(!control.keepSession(), "  connected: keepSession does nothing");

    // (b) The Mac dropped the connection: the poll sees the close, and the
    // next keepSession brings the session back.
    dropNow = true;
    for (int i = 0; i < 300 && !dropped; ++i) sleepMs(10);
    bool reStarted = false;
    for (int i = 0; i < 300 && !reStarted; ++i) {
        control.pollHostNotice();
        reStarted = control.keepSession();
        sleepMs(10);
    }
    for (int i = 0; i < 500 && (control.reconnectStats().connecting || control.reconnectStats().reconnects < 2); ++i) sleepMs(10);
    expect(reStarted && auth2 && control.reconnectStats().reconnects == 2 && terminals == 0,
           "  dropped: seen by the poll, keepSession reconnected");

    // (c) Another viewer took the session: the notice halts the attempt.
    sendNotice = true;
    bool seen = false;
    for (int i = 0; i < 300 && !seen; ++i) {
        seen = control.pollHostNotice();
        sleepMs(10);
    }
    host.join();
    expect(noticeSent && seen && terminals == 1 && lastOutcome == int(Outcome::Replaced) && !mayConnect(),
           "prc r2 replaced: notice read, viewer told once (Replaced), attempt halted");
    expect(!control.keepSession() && !control.sendKey(true, 0x0041), "  no reconnect: keepSession and input do nothing");
    expect(l.accept(500) == net::kInvalidSocket, "  no further connection attempt");
    control.stop();
    setCurrent(nullptr);
}


// A split "replaced" notice (the two tests below): the fake host sends the
// notice's tail this long after the UI thread's failed call returned. It
// wakes on that return at once (CallReturned, no sleep-and-check loop) and
// sleeps once. The worker waits up to ControlChannel::kNoticeWaitMs
// (250 ms) for the tail from about then, so the tail comes part way into
// that wait. A sleep on a loaded macOS CI runner can end tens of ms late (a
// 10 ms poll ended 46-72 ms late in #115 CI), so the delay is kept short:
// the tail used to go on a 200 ms sleep after the first part (~70 ms to
// spare; the worker gave up once), then 100 ms after a 5 ms poll loop
// (measured 179-183 ms on macOS, ~67 ms to spare). The tail only goes after
// the call returned, so a UI thread that waited for it would wait the full
// 250 ms ("returns at once" fails). A tail later than the wait stays
// covered by "prc r4 notice tail > 250 ms late".
constexpr int kNoticeTailAfterMs = 50;

// Set by the UI thread once its failed call returned; the fake host's
// thread wakes on it with no polling delay.
struct CallReturned {
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    void set() {
        {
            std::lock_guard<std::mutex> lk(m);
            done = true;
        }
        cv.notify_all();
    }
    void waitMs(int ms) {
        std::unique_lock<std::mutex> lk(m);
        cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return done; });
    }
};

// r3 (Pepper's r2 review, item 1): the "replaced" notice arrives in two
// parts and the input send in between fails. The viewer reads the rest of
// the notice before closing, so the attempt halts and nothing reconnects.
void prcR3Tests() {
    // r3 (item 2): a read-only view keeps the UDP channel for picture and
    // sound (keep-alive ping even without NACK support, audio request),
    // and only pointer input is off.
    {
        using jl::viewer::udpPlan;
        const auto ro = udpPlan(false, "udp", false, true, true, false);
        const auto roTcp = udpPlan(false, "tcp", false, true, true, false);
        const auto roNoAudio = udpPlan(false, "udp", true, false, true, false);
        const auto rw = udpPlan(true, "udp", true, true, true, true);
        const auto rwOldHost = udpPlan(true, "udp", false, true, false, false);
        const auto rwTcp = udpPlan(true, "tcp", true, true, true, true);
        // Viewer RTT r2: ABR reports on, the host runs --nack off.
        const auto rwAbrNoNack = udpPlan(true, "udp", false, true, true, true);
        expect(ro.channel && !ro.input && ro.keepAlive && ro.audio,
               "prc r3 read-only: UDP channel, keep-alive and audio on, input off");
        expect(roTcp.channel && !roTcp.input && roTcp.keepAlive && roTcp.audio,
               "  read-only with --mouse-move-transport tcp: the same");
        expect(roNoAudio.channel && roNoAudio.keepAlive && !roNoAudio.audio, "  read-only, audio off: no audio request");
        expect(rw.channel && rw.input && rw.keepAlive && rw.audio, "  with control: as before");
        expect(rwOldHost.channel && rwOldHost.input && !rwOldHost.keepAlive && !rwOldHost.audio,
               "  with control, old host: no ping, no audio (as before)");
        expect(!rwTcp.channel && !rwTcp.input && !rwTcp.keepAlive && !rwTcp.audio, "  with control over TCP: no UDP channel (as before)");
        expect(rwAbrNoNack.channel && rwAbrNoNack.input && rwAbrNoNack.keepAlive && rwAbrNoNack.audio,
               "  with control, ABR reports, host NACK off: the ping still runs (its echo is rtt_ms)");
    }

    const uint8_t notice[ControlChannel::kHostNoticeBytes] = {'M', 'R', 'C', '1', 1, kTypeResult, 0, 1, 6};
    const uint8_t other[4] = {'M', 'R', 'C', '1'};
    const uint8_t wrong[2] = {'M', 'X'};
    expect(ControlChannel::isNoticePrefix(notice, 4) && ControlChannel::isNoticePrefix(other, 4) &&
               !ControlChannel::isNoticePrefix(wrong, 2) && !ControlChannel::isNoticePrefix(notice, 0),
           "prc r3: notice prefix recognised, other bytes not");

    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);

    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    bool auth = false;
    std::atomic<bool> go{false}, partSent{false}, restSent{false};
    CallReturned failed;
    std::atomic<int> terminalsAtTail{-1}, tailAfterMs{-1};
    std::atomic<Clock::rep> failedAt{0};
    std::thread host([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        auth = hostAuth(s, sec, Answer::Ok, 100);
        while (!go) sleepMs(10);
        const Bytes all(notice, notice + sizeof(notice));
        partSent = sendAllBytes(s, Bytes(all.begin(), all.begin() + 4));
        // The viewer's send fails in this gap (r5: the tail comes well
        // after it returned, kNoticeTailAfterMs).
        failed.waitMs(6000);
        sleepMs(kNoticeTailAfterMs);
        terminalsAtTail = terminals.load();
        tailAfterMs = int(msSince(Clock::time_point(Clock::duration(failedAt.load()))));
        restSent = sendAllBytes(s, Bytes(all.begin() + 4, all.end()));
        net::shutdownSend(s);
        sleepMs(1200);  // like the Mac: FIN, then linger, no RST
        net::closeSocket(s);
    });
    control.keepSession();
    for (int i = 0; i < 500 && (control.reconnectStats().connecting || control.reconnectStats().reconnects == 0); ++i) sleepMs(10);
    expect(auth && control.reconnectStats().reconnects == 1, "prc r3: session authenticated");

    go = true;
    for (int i = 0; i < 300 && !partSent; ++i) sleepMs(5);
    sleepMs(20);  // the first 4 bytes are in the viewer's receive buffer
    control.setFailLiveSendsForTest(1);
    const auto t0 = std::chrono::steady_clock::now();
    const bool sent = control.sendKey(true, 0x0041);
    const auto waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    failedAt = Clock::now().time_since_epoch().count();
    failed.set();
    // r5 (Pepper's r4 review, item 1): the UI thread does not wait for the
    // tail (kNoticeTailAfterMs later here); the worker reads it.
    const bool notYet = terminals == 0;
    for (int i = 0; i < 300 && (terminals == 0 || control.reconnectStats().connecting); ++i) sleepMs(10);
    const auto stats = control.reconnectStats();
    expect(!sent && waitedMs < 100 && notYet,
           "prc r5 notice: the failed send returns at once (" + std::to_string(waitedMs) + " ms), the UI thread does not wait for the notice");
    expect(partSent && restSent && terminalsAtTail == 0 && terminals == 1 && lastOutcome == int(Outcome::Replaced) &&
               !mayConnect() && stats.noticeReads == 1,
           "prc r3 split notice + failed send: rest of the notice read (r5: by the worker), Replaced, attempt halted (tail " +
               std::to_string(tailAfterMs.load()) + " ms after the failed send; halted before it: " +
               std::to_string(terminalsAtTail.load()) + ", after: " + std::to_string(terminals.load()) + ", outcome " +
               std::to_string(lastOutcome.load()) + ", notice reads " + std::to_string(stats.noticeReads) + ", connections " +
               std::to_string(stats.reconnects) + ")");
    expect(stats.reconnects == 1 && stats.dropped >= 1, "prc r5 notice: the queued key is dropped, no reconnect was made");
    expect(!control.keepSession() && !control.sendKey(true, 0x0042), "  no reconnect: keepSession and input do nothing");
    expect(l.accept(500) == net::kInvalidSocket, "  no further connection attempt (no AUTH taking the session back)");
    host.join();
    control.stop();
    setCurrent(nullptr);
}

// r4 (Pepper's r3 review, item 1): the viewer reconnects without having
// read the "replaced" notice (none of it arrived when its send failed, the
// tail came more than 250 ms late, or the Mac never sent one). Its
// reconnect names its old session; the Mac refuses it (REPLACED), so the
// attempt halts there and nothing takes the session back.
using SessionId = std::array<uint8_t, kSessionIdBytes>;

// One host-side AUTH that hands out `give`. With `live` set (another viewer
// holds the session), a reconnect is refused. r14 (Pepper's r13 review,
// item 4): as on the Mac, any control AUTH flagged "auto" (the 8 bytes after
// mac_c) is refused while another viewer is connected, whatever it holds.
// Returns 1 (OK sent), 2 (REPLACED sent), 0 (no proof). `named` gets what
// the viewer appended (empty: a plain 64-byte answer).
int hostAuthSession(Socket s, const Secret& sec, const SessionId& give, const SessionId* live, Bytes& named) {
    std::array<uint8_t, kNonceBytes> hn{};
    const Bytes ch = challengeFor(sec, hn);
    if (!sendAllBytes(s, frame(kTypeChallenge, ch.data(), ch.size()))) return 0;
    uint8_t type = 0;
    Bytes p;
    if (recvFrame(s, Clock::now() + std::chrono::seconds(10), type, p) != Io::Ok || type != kTypeResponse ||
        (p.size() != kResponseBytes && p.size() != kResumeResponseBytes)) return 0;
    auto want = macClient(sec.key, hn.data(), p.data(), Channel::Control, sec.hostId.data(),
                          p.size() == kResumeResponseBytes ? p.data() + kResponseBytes : nullptr);  // r5
    if (!want || !constantTimeEqual(want->data(), p.data() + kNonceBytes, kMacBytes)) return 0;
    named.assign(p.begin() + kResponseBytes, p.end());
    if (live && !named.empty()) {
        const Bytes r{6};
        sendAllBytes(s, frame(kTypeResult, r.data(), r.size()));
        return 2;
    }
    auto mh = *macHost(sec.key, hn.data(), p.data(), Channel::Control);
    Bytes res{0};
    res.insert(res.end(), mh.begin(), mh.end());
    res.insert(res.end(), give.begin(), give.end());
    return sendAllBytes(s, frame(kTypeResult, res.data(), res.size())) ? 1 : 0;
}

enum class Missed { NothingArrived, LateTail, NeverSent };

void prcR4Case(Missed how, const char* label) {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);

    const SessionId mine{1, 2, 3, 4, 5, 6, 7, 8}, other{9, 9, 9, 9, 9, 9, 9, 9};
    const uint8_t notice[ControlChannel::kHostNoticeBytes] = {'M', 'R', 'C', '1', 1, kTypeResult, 0, 1, 6};
    int first = 0, again = -1;
    Bytes firstNamed, againNamed;
    std::atomic<bool> taken{false}, partSent{false}, closedByHost{false};
    std::thread host([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        first = hostAuthSession(s, sec, mine, nullptr, firstNamed);
        while (!taken) sleepMs(10);
        // Another viewer authenticated (session `other`). This connection
        // then misses its notice in one of three ways.
        const Bytes all(notice, notice + sizeof(notice));
        if (how == Missed::LateTail) {
            partSent = sendAllBytes(s, Bytes(all.begin(), all.begin() + 4));
        } else if (how == Missed::NeverSent) {
            net::shutdownBoth(s);
            net::closeSocket(s);
            s = net::kInvalidSocket;
            closedByHost = true;
        }
        Socket s2 = l.accept(8000);
        if (s2 != net::kInvalidSocket) {
            again = hostAuthSession(s2, sec, other, &other, againNamed);
            sleepMs(300);
            net::closeSocket(s2);
        }
        if (s != net::kInvalidSocket) {
            // The rest of the notice, long after the viewer gave up on it
            // (or the whole notice, after the viewer's send already failed).
            sendAllBytes(s, how == Missed::LateTail ? Bytes(all.begin() + 4, all.end()) : all);
            net::closeSocket(s);
        }
    });
    control.keepSession();
    for (int i = 0; i < 500 && (control.reconnectStats().connecting || control.reconnectStats().reconnects == 0); ++i) sleepMs(10);
    expect(first == 1 && firstNamed.empty() && control.reconnectStats().reconnects == 1,
           std::string("prc r4 ") + label + ": first AUTH of the attempt names no session");

    taken = true;
    if (how == Missed::LateTail) {
        for (int i = 0; i < 300 && !partSent; ++i) sleepMs(5);
        sleepMs(20);  // 4 bytes in the viewer's receive buffer; the tail comes > 250 ms later
    }
    if (how == Missed::NeverSent) {
        for (int i = 0; i < 300 && !closedByHost; ++i) sleepMs(5);
    } else {
        control.setFailLiveSendsForTest(1);
        const auto t0 = std::chrono::steady_clock::now();
        const bool sent = control.sendKey(true, 0x0041);
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        expect(!sent && terminals == 0 && waited < ControlChannel::kNoticeWaitMs + 200,
               std::string("  ") + label + ": send failed, notice not read (" + std::to_string(waited) + " ms), not halted yet");
    }
    // The viewer reconnects on its own (read-only keepSession, or the
    // queued key): that AUTH names `mine` and is refused.
    for (int i = 0; i < 600 && terminals == 0; ++i) {
        control.pollHostNotice();
        control.keepSession();
        sleepMs(10);
    }
    host.join();
    // r14: the control reconnect carries the "auto" flag, never its old id.
    const bool flaggedAuto = againNamed.size() == kSessionIdBytes && std::equal(againNamed.begin(), againNamed.end(), kAutoMarker);
    expect(again == 2 && flaggedAuto,
           std::string("  ") + label + ": the reconnect is flagged auto (72-byte answer, no old id) and got REPLACED (no takeover)");
    expect(terminals == 1 && lastOutcome == int(Outcome::Replaced) && !mayConnect(),
           std::string("  ") + label + ": viewer told once (Replaced), attempt halted");
    expect(!control.keepSession() && !control.sendKey(true, 0x0042) && l.accept(500) == net::kInvalidSocket,
           std::string("  ") + label + ": no further connection attempt (the session is not taken back)");
    control.stop();
    setCurrent(nullptr);
}

void prcR4Tests() {
    prcR4Case(Missed::NothingArrived, "0 bytes of the notice arrived");
    prcR4Case(Missed::LateTail, "notice tail > 250 ms late");
    prcR4Case(Missed::NeverSent, "no notice at all");
}

// r4 (Pepper's r3 review, item 2): a read-only view (--no-control) gets its
// session back on its own: a new round after the NoChallenge retries ran
// out (paused), which only a fresh key press starts in a view with input.
// r5 (Pepper's r4 review, item 3): its video configuration is negotiated
// again on every new control session, by the reconnect worker (prcR5Tests).
void prcR4ReadOnlyTests() {
    using jl::viewer::ReadOnlyRecovery;
    {
        ReadOnlyRecovery r;
        const bool first = !r.wantResume(false, 0) && !r.wantResume(true, 0) && !r.wantResume(true, 4999) &&
                           r.wantResume(true, 5000) && r.resumes() == 1;
        // Paused again right away: twice the gap.
        const bool second = !r.wantResume(true, 5100) && !r.wantResume(true, 15099) && r.wantResume(true, 15100);
        for (int i = 0; i < 8; ++i) {
            r.wantResume(true, 0);
            r.wantResume(true, 1e9);
        }
        const bool capped = r.resumeGapMs() == ReadOnlyRecovery::kResumeMaxGapMs;
        r.sessionBack();
        expect(first && second && capped && r.resumeGapMs() == ReadOnlyRecovery::kResumeFirstGapMs,
               "prc r4 read-only paused: a new round after 5 s, 10 s ... 60 s; back to 5 s once a round authenticates");
    }

    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;

    // (b) The NoChallenge retries run out in a read-only view: keepSession
    // alone starts no round while paused; after the gap the recovery ends
    // the pause and the next round authenticates.
    {
        clearKnownModesForTest();
        std::atomic<int> terms{0};
        std::atomic<int> lastO{-1};
        auto c = makeClient(terms, lastO, "127.0.0.1:" + std::to_string(l.port));
        setCurrent(c);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        bool auth1 = false, auth2 = false;
        std::atomic<int> silent{0}, noiseConns{0};
        std::atomic<bool> noiseDone{false};
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s == net::kInvalidSocket) return;
            auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
            sleepMs(200);
            net::closeSocket(s);
            for (int i = 0; i < 1 + kNoChallengeRetries; ++i) {
                s = l.accept(8000);
                if (s == net::kInvalidSocket) return;
                ++silent;
                silentConn(s, sec, 2300);
                net::closeSocket(s);
            }
            while (!noiseDone) {
                s = l.accept(50);
                if (s != net::kInvalidSocket) { ++noiseConns; net::closeSocket(s); }
            }
            s = l.accept(15000);
            if (s == net::kInvalidSocket) return;
            auth2 = hostAuth(s, sec, Answer::Ok, 100);
            sleepMs(300);
            net::closeSocket(s);
        });
        ReadOnlyRecovery ro(1500);
        const auto t0 = Clock::now();
        // The viewer loop, every 250 ms (here 25 ms): resume when due, keepSession.
        auto tick = [&] {
            const auto rs = control.reconnectStats();
            if (ro.wantResume(rs.pausedNow, msSince(t0))) control.resumeOnUserKey();
            control.pollHostNotice();
            control.keepSession();
        };
        for (int i = 0; i < 3000 && control.reconnectStats().paused == 0; ++i) {
            control.pollHostNotice();
            if (!control.reconnectStats().pausedNow) control.keepSession();
            sleepMs(10);
        }
        const double pausedAtMs = msSince(t0);
        const auto mid = control.reconnectStats();
        // Paused: keepSession alone does nothing for 1 s.
        for (int i = 0; i < 40; ++i) {
            control.keepSession();
            sleepMs(25);
        }
        noiseDone = true;
        const auto quiet = control.reconnectStats();
        for (int i = 0; i < 800 && control.reconnectStats().reconnects < 2; ++i) {
            tick();
            sleepMs(25);
        }
        host.join();
        const auto after = control.reconnectStats();
        // What each part saw goes in the line, so a failure says which
        // (#115 CI: this pair failed once on a macOS runner, no values).
        expect(auth1 && mid.paused == 1 && silent == 1 + kNoChallengeRetries && quiet.pausedNow && noiseConns == 0,
               "  (b) retries spent: paused, and keepSession alone starts no round (" + std::to_string(noiseConns) +
                   " connections; auth " + std::to_string(auth1) + ", paused " + std::to_string(mid.paused) + " after " +
                   std::to_string(int(pausedAtMs)) + " ms, silent " + std::to_string(silent.load()) + "/" +
                   std::to_string(1 + kNoChallengeRetries) + ", retries " + std::to_string(mid.noChallengeRetries) +
                   ", still paused " + std::to_string(quiet.pausedNow) + ")");
        expect(auth2 && after.resumes == 1 && after.reconnects == 2 && !after.pausedNow && ro.resumes() == 1 &&
                   terms == 0 && !c->halted(),
               "  (b) after the gap the read-only recovery ends the pause; the next round authenticates (auth " +
                   std::to_string(auth2) + ", resumes " + std::to_string(after.resumes) + "/" + std::to_string(ro.resumes()) +
                   ", connections " + std::to_string(after.reconnects) + ", paused " + std::to_string(after.pausedNow) +
                   ", ends " + std::to_string(terms.load()) + ", halted " + std::to_string(c->halted()) + ")");
        control.stop();
        setCurrent(nullptr);
        clearKnownModesForTest();
    }
}

// PR-C r5 (Pepper's r4 review, item 3): a read-only view renegotiates its
// video configuration on every new control session, on the reconnect
// worker. The ACK comes 300 ms late; the UI thread never waits for it. The
// Mac's audio offer changes between sessions (on, off, on) and each answer
// reaches the viewer (takeRenegotiated), which starts or stops audio by it.
// A session without an ACK is closed and the next keepSession asks again.
// H2: caps 0x08, this viewer reads a HOST_INFO behind the ACK (a Mac ignores it).
// 2026-11-30: caps 0x10, it reads MR02 capture times (A/V sync; a host that
// does not know the bit ignores it).
// H7b: caps 0x20, it sends FRAME_SHOWN to a host that asks for it.
const Bytes kRenegotiateRequest{1, 1, 0x01 | 0x04 | 0x08 | 0x10 | 0x20, 0, 0, 25};  // h264, h264 decoder, audio wanted, 25 Mbps

void prcR5RenegotiateTest() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, true);

    // Sessions: ACK with audio, no ACK (closed), ACK without audio, ACK with audio.
    struct Session { bool ack; bool audio; };
    const Session plan[4] = {{true, true}, {false, false}, {true, false}, {true, true}};
    bool auth[4] = {};
    std::vector<std::pair<uint8_t, Bytes>> req[4];
    std::atomic<bool> done{false};
    std::thread host([&] {
        for (int i = 0; i < 4; ++i) {
            Socket s = l.accept(8000);
            if (s == net::kInvalidSocket) return;
            auth[i] = hostAuth(s, sec, Answer::Ok, 50);
            req[i] = readFrames(s, 1, 3000);
            if (plan[i].ack) {
                sleepMs(300);  // the Mac applying the configuration
                const Bytes ack{1, 0, 1, uint8_t(0x20 | (plan[i].audio ? 0x80 : 0)), 0, 25};
                sendAllBytes(s, frame(0x41, ack.data(), ack.size()));
                if (i == 3) {
                    while (!done) sleepMs(10);
                } else {
                    sleepMs(400);  // live for a while, then the Mac goes away
                }
            }
            net::closeSocket(s);
        }
    });
    UiClock ui;
    std::vector<VideoConfigResult> answers;
    bool audioOn = false;
    std::vector<bool> audioSeen;
    for (int i = 0; i < 1200 && answers.size() < 3; ++i) {
        ui.call([&] {
            control.pollHostNotice();
            control.keepSession();
            if (auto r = control.takeRenegotiated()) {
                answers.push_back(*r);
                // As viewer.cpp does with the answer.
                const auto p = jl::viewer::udpPlan(false, "udp", r->hostSupportsNack, true, r->hostSupportsAudio, false);
                audioOn = p.audio;
                audioSeen.push_back(audioOn);
            }
            return true;
        });
        sleepMs(10);
    }
    done = true;
    host.join();
    const auto st = control.reconnectStats();
    bool requests = true;
    for (int i = 0; i < 4; ++i) {
        requests = requests && auth[i] && req[i].size() == 1 && req[i][0].first == 0x40 && req[i][0].second == kRenegotiateRequest;
    }
    expect(requests, "prc r5 renegotiate: every new control session sends VIDEO_CONFIG (same codec and bitrate, audio wanted)");
    expect(answers.size() == 3 && audioSeen == std::vector<bool>{true, false, true} && answers[0].negotiated &&
               answers[0].codec == "h264" && answers[0].bitrateMbps == 25 && answers[0].hostSupportsNack,
           "prc r5 renegotiate: audio follows each ACK (on, off, on)");
    expect(st.renegotiations == 3 && st.renegotiateFailures == 1 && st.reconnects == 3,
           "prc r5 renegotiate: a session without an ACK is not used; the next keepSession asks again (" +
               std::to_string(st.renegotiations) + " ok, " + std::to_string(st.renegotiateFailures) + " failed, " +
               std::to_string(st.reconnects) + " reconnects)");
    expect(ui.maxMs < kUiBudgetMs,
           "prc r5 renegotiate: the UI thread never waits for the ACK (max " + std::to_string(ui.maxMs) + " ms)");
    expect(terminals == 0 && mayConnect() && control.connected(), "prc r5 renegotiate: the session goes on");
    control.stop();
    setCurrent(nullptr);
}

// PR-C r5: the Mac sends the "replaced" notice in place of the ACK (another
// viewer took the session while this one renegotiated): the attempt halts
// and nothing connects again.
void prcR5ReplacedInsteadOfAckTest() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, true);
    const uint8_t notice[ControlChannel::kHostNoticeBytes] = {'M', 'R', 'C', '1', 1, kTypeResult, 0, 1, 6};
    bool auth = false;
    std::vector<std::pair<uint8_t, Bytes>> req;
    std::thread host([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        auth = hostAuth(s, sec, Answer::Ok, 50);
        req = readFrames(s, 1, 3000);
        sendAllBytes(s, Bytes(notice, notice + sizeof(notice)));
        net::shutdownSend(s);
        sleepMs(1000);
        net::closeSocket(s);
    });
    UiClock ui;
    for (int i = 0; i < 500 && terminals == 0; ++i) {
        ui.call([&] {
            control.pollHostNotice();
            control.keepSession();
            return true;
        });
        sleepMs(10);
    }
    for (int i = 0; i < 100 && control.reconnectStats().connecting; ++i) sleepMs(10);
    host.join();
    const auto st = control.reconnectStats();
    expect(auth && req.size() == 1 && terminals == 1 && lastOutcome == int(Outcome::Replaced) && !mayConnect(),
           "prc r5 renegotiate: a replaced notice in place of the ACK halts the attempt (Replaced)");
    expect(st.renegotiations == 0 && st.renegotiateFailures == 1 && st.reconnects == 0 && !control.takeRenegotiated() &&
               !control.connected(),
           "  the connection is not used and no answer reaches the viewer");
    expect(!control.keepSession() && l.accept(500) == net::kInvalidSocket && ui.maxMs < kUiBudgetMs,
           "  no further connection attempt; the UI thread never waited (max " + std::to_string(ui.maxMs) + " ms)");
    control.stop();
    setCurrent(nullptr);
}

// PR-C r5: stop() during a renegotiation (the Mac has not answered yet)
// cuts the exchange short and joins the worker at once.
void prcR5StopDuringRenegotiateTest() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, false);
    std::atomic<bool> started{false}, release{false};
    control.setBeforeRenegotiateForTest([&] { started = true; });
    std::thread host([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        hostAuth(s, sec, Answer::Ok, 50);
        readFrames(s, 1, 3000);
        while (!release) sleepMs(10);  // no ACK
        net::closeSocket(s);
    });
    control.keepSession();
    for (int i = 0; i < 500 && !started; ++i) sleepMs(10);
    sleepMs(100);  // the worker waits for the ACK (up to 1.5 s)
    const double joinMs = control.stop();
    release = true;
    host.join();
    expect(started && joinMs >= 0 && joinMs < 300 && terminals == 0,
           "prc r5 renegotiate: stop() during the exchange joins at once (" + std::to_string(joinMs) + " ms)");
    setCurrent(nullptr);
}

// PR-C r5 (item 1): focus loss with a key down whose release send fails:
// discardQueuedInput returns at once and the worker reads the "replaced"
// notice (its tail kNoticeTailAfterMs later), so the attempt halts without a
// reconnect.
void prcR5DiscardNoticeTest() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    const uint8_t notice[ControlChannel::kHostNoticeBytes] = {'M', 'R', 'C', '1', 1, kTypeResult, 0, 1, 6};
    bool auth = false;
    std::atomic<bool> go{false}, partSent{false}, restSent{false}, gotKey{false};
    CallReturned failed;
    std::atomic<int> terminalsAtTail{-1}, tailAfterMs{-1};
    std::atomic<Clock::rep> failedAt{0};
    std::vector<std::pair<uint8_t, Bytes>> keys;
    std::thread host([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        auth = hostAuth(s, sec, Answer::Ok, 100);
        keys = readFrames(s, 1, 3000);  // the key down
        gotKey = true;
        while (!go) sleepMs(10);
        const Bytes all(notice, notice + sizeof(notice));
        partSent = sendAllBytes(s, Bytes(all.begin(), all.begin() + 4));
        // The tail: kNoticeTailAfterMs after the failed release returned.
        failed.waitMs(6000);
        sleepMs(kNoticeTailAfterMs);
        terminalsAtTail = terminals.load();
        tailAfterMs = int(msSince(Clock::time_point(Clock::duration(failedAt.load()))));
        restSent = sendAllBytes(s, Bytes(all.begin() + 4, all.end()));
        net::shutdownSend(s);
        sleepMs(1200);
        net::closeSocket(s);
    });
    control.keepSession();
    for (int i = 0; i < 500 && (control.reconnectStats().connecting || control.reconnectStats().reconnects == 0); ++i) sleepMs(10);
    const bool down = control.sendKey(true, 0x0041);
    for (int i = 0; i < 300 && !gotKey; ++i) sleepMs(10);
    go = true;
    for (int i = 0; i < 300 && !partSent; ++i) sleepMs(5);
    sleepMs(20);
    control.setFailLiveSendsForTest(1);
    const auto t0 = Clock::now();
    control.discardQueuedInput();  // focus lost: the release of 0x41 is owed, its send fails
    const double waited = msSince(t0);
    failedAt = Clock::now().time_since_epoch().count();
    failed.set();
    const bool notYet = terminals == 0;
    for (int i = 0; i < 300 && terminals == 0; ++i) sleepMs(10);
    const auto st = control.reconnectStats();
    expect(auth && down && keys.size() == 1 && waited < 100 && notYet,
           "prc r5 notice (focus loss): the failed release returns at once (" + std::to_string(int(waited)) + " ms)");
    expect(restSent && terminalsAtTail == 0 && terminals == 1 && lastOutcome == int(Outcome::Replaced) && !mayConnect() &&
               st.noticeReads == 1 && st.reconnects == 1,
           "  the worker reads the notice: Replaced, attempt halted, no reconnect (tail " + std::to_string(tailAfterMs.load()) +
               " ms after the failed release; halted before it: " + std::to_string(terminalsAtTail.load()) + ", after: " +
               std::to_string(terminals.load()) + ", outcome " + std::to_string(lastOutcome.load()) + ", notice reads " +
               std::to_string(st.noticeReads) + ", connections " + std::to_string(st.reconnects) + ")");
    const bool keep = control.keepSession();
    Socket extra = l.accept(500);
    const bool another = extra != net::kInvalidSocket;
    if (another) net::closeSocket(extra);
    expect(!keep && !another, "  no further connection attempt (keepSession " + std::to_string(keep) + ", another connection " +
                                  std::to_string(another) + ")");
    host.join();
    control.stop();
    setCurrent(nullptr);
}

// PR-C r6 (Pepper's r5 review, side note): stop() while the worker is
// half way through reading the ACK (3 of its 8 header bytes arrived, the
// rest never does) ends the read at once and joins the worker.
void prcR6StopMidAckTest() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, false);
    std::atomic<bool> started{false}, partSent{false}, release{false};
    control.setBeforeRenegotiateForTest([&] { started = true; });
    std::vector<std::pair<uint8_t, Bytes>> req;
    std::thread host([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        hostAuth(s, sec, Answer::Ok, 50);
        req = readFrames(s, 1, 3000);
        const uint8_t head[3] = {'M', 'R', 'C'};
        partSent = sendAllBytes(s, Bytes(head, head + sizeof(head)));
        while (!release) sleepMs(10);  // the rest of the ACK never comes
        net::closeSocket(s);
    });
    control.keepSession();
    for (int i = 0; i < 500 && !partSent; ++i) sleepMs(10);
    sleepMs(100);  // the worker holds 3 bytes and waits for the other 5
    const double joinMs = control.stop();
    release = true;
    host.join();
    expect(started && partSent && req.size() == 1 && joinMs >= 0 && joinMs < 300 && terminals == 0,
           "prc r6 renegotiate: stop() half way through the ACK joins at once (" + std::to_string(joinMs) + " ms)");
    setCurrent(nullptr);
}

void prcR5Tests() {
    prcR5RenegotiateTest();
    prcR5ReplacedInsteadOfAckTest();
    prcR5StopDuringRenegotiateTest();
    prcR5DiscardNoticeTest();
    prcR6StopMidAckTest();
}

// PR-C r9 (Morris's simpler design): the Mac takes the session over as
// soon as the password is right, before AUTH_OK goes out. When that OK is
// lost (the connection ends with no result), the viewer is not halted: it
// reconnects and gets in, with no id the first time and with the id it had
// on its own reconnect. Once replaced (REPLACED notice), it never
// reconnects on its own.
// Reads the RESPONSE of one AUTH, then closes with no result (the Mac
// took over, but its AUTH_OK did not go out). `named`: the id it carried.
bool hostAuthOkLost(Socket s, const Secret& sec, Bytes& named) {
    std::array<uint8_t, kNonceBytes> hn{};
    const Bytes ch = challengeFor(sec, hn);
    bool ok = sendAllBytes(s, frame(kTypeChallenge, ch.data(), ch.size()));
    uint8_t type = 0;
    Bytes p;
    ok = ok && recvFrame(s, Clock::now() + std::chrono::seconds(10), type, p) == Io::Ok && type == kTypeResponse &&
         (p.size() == kResponseBytes || p.size() == kResumeResponseBytes);
    if (ok) named.assign(p.begin() + kResponseBytes, p.end());
    net::shutdownBoth(s);
    net::closeSocket(s);
    return ok;
}

void prcR9OkLostTest() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);

    const SessionId mine{1, 2, 3, 4, 5, 6, 7, 8}, mine2{2, 3, 4, 5, 6, 7, 8, 9};
    const uint8_t notice[ControlChannel::kHostNoticeBytes] = {'M', 'R', 'C', '1', 1, kTypeResult, 0, 1, 6};
    bool lost1 = false, lost2 = false;
    int ok1 = 0, ok2 = 0;
    Bytes named1, named2, named3, named4;
    std::atomic<int> stage{0};
    std::atomic<bool> dropNow{false}, noticeNow{false};
    std::thread host([&] {
        Socket s1 = l.accept(5000);
        if (s1 == net::kInvalidSocket) return;
        lost1 = hostAuthOkLost(s1, sec, named1);
        Socket s2 = l.accept(8000);
        if (s2 == net::kInvalidSocket) return;
        ok1 = hostAuthSession(s2, sec, mine, nullptr, named2);
        stage = 1;
        while (!dropNow) sleepMs(10);
        // The connection drops; the viewer's own reconnect takes over again
        // and that OK is lost too.
        net::shutdownBoth(s2);
        net::closeSocket(s2);
        Socket s3 = l.accept(8000);
        if (s3 == net::kInvalidSocket) return;
        lost2 = hostAuthOkLost(s3, sec, named3);
        Socket s4 = l.accept(8000);
        if (s4 == net::kInvalidSocket) return;
        ok2 = hostAuthSession(s4, sec, mine2, nullptr, named4);
        stage = 2;
        while (!noticeNow) sleepMs(10);
        // Another viewer took over: the REPLACED notice, then the close.
        sendAllBytes(s4, Bytes(notice, notice + sizeof(notice)));
        sleepMs(300);
        net::closeSocket(s4);
    });
    auto drive = [&](int until) {
        for (int i = 0; i < 1000 && stage < until && terminals == 0; ++i) {
            control.pollHostNotice();
            control.keepSession();
            sleepMs(10);
        }
        for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
    };
    drive(1);
    // r15 (Pepper's r14 review, item 1): the user's Connect sent the one
    // manual AUTH (named1 empty); its AUTH_OK was lost, so the retry is the
    // viewer's own and carries the "auto" flag. No other viewer is connected
    // here, so the Mac lets it in.
    const bool retryAuto = named2.size() == kSessionIdBytes && std::equal(named2.begin(), named2.end(), kAutoMarker);
    expect(lost1 && named1.empty() && ok1 == 1 && retryAuto && terminals == 0 && mayConnect(),
           "prc r9 OK lost: the takeover's AUTH_OK never came (connection closed), the viewer is not halted and its reconnect (flagged auto) gets in");
    dropNow = true;
    drive(2);
    // r14: the control reconnects carry the "auto" flag (no id); with no
    // other viewer connected the Mac lets them in.
    const bool carried = named3.size() == kSessionIdBytes && std::equal(named3.begin(), named3.end(), kAutoMarker) &&
                         named4.size() == kSessionIdBytes && std::equal(named4.begin(), named4.end(), kAutoMarker);
    expect(lost2 && ok2 == 1 && carried && terminals == 0 && mayConnect(),
           "prc r9 OK lost: on its own reconnect (flagged auto) the lost OK is retried, and gets in");
    noticeNow = true;
    for (int i = 0; i < 300 && terminals == 0; ++i) {
        control.pollHostNotice();
        control.keepSession();
        sleepMs(10);
    }
    host.join();
    expect(terminals == 1 && lastOutcome == int(Outcome::Replaced) && !mayConnect() && !control.keepSession() &&
               l.accept(500) == net::kInvalidSocket,
           "prc r9 replaced: the replaced viewer is told once (Replaced) and does not reconnect on its own");
    control.stop();
    setCurrent(nullptr);
}

void prcR9Tests() {
    prcR9OkLostTest();
}

// PR-C r15 (Pepper's r14 review, item 1): a user's Connect allows exactly
// one control AUTH without the "auto" flag. Its AUTH_OK is lost (the Mac
// took over, the OK never arrived); meanwhile another viewer connects. The
// viewer's retry carries the flag, so the Mac answers REPLACED and the
// other viewer keeps the session: the attempt halts (Replaced) and nothing
// reconnects. A Client not made for a user's Connect (LoginIntent::Auto)
// never sends an unflagged control AUTH at all.
void prcR15LostOkTest() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    {
        Listener l;
        std::atomic<int> terminals{0};
        std::atomic<int> lastOutcome{-1};
        auto client = makeClient(terminals, lastOutcome);
        setCurrent(client);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);

        const SessionId other{9, 9, 9, 9, 9, 9, 9, 9};
        bool lost = false;
        std::atomic<int> retry{-1};
        Bytes named1, named2;
        std::atomic<bool> hostDone{false};
        std::thread host([&] {
            Socket s1 = l.accept(5000);
            if (s1 != net::kInvalidSocket) {
                lost = hostAuthOkLost(s1, sec, named1);
                // Another viewer connects now and holds the session (other).
                Socket s2 = l.accept(8000);
                if (s2 != net::kInvalidSocket) {
                    retry = hostAuthSession(s2, sec, other, &other, named2);
                    sleepMs(200);
                    net::closeSocket(s2);
                }
            }
            hostDone = true;
        });
        for (int i = 0; i < 1000 && !hostDone && terminals == 0; ++i) {
            control.pollHostNotice();
            control.keepSession();
            sleepMs(10);
        }
        for (int i = 0; i < 300 && terminals == 0; ++i) {
            control.pollHostNotice();
            control.keepSession();
            sleepMs(10);
        }
        host.join();
        const bool flagged = named2.size() == kSessionIdBytes && std::equal(named2.begin(), named2.end(), kAutoMarker);
        expect(lost && named1.empty() && flagged && retry == 2,
               "prc r15 lost OK: the Connect's one manual AUTH lost its OK; the retry after another viewer connected is flagged auto and gets REPLACED (no takeover)");
        expect(terminals == 1 && lastOutcome == int(Outcome::Replaced) && !mayConnect() && !control.keepSession() &&
                   l.accept(500) == net::kInvalidSocket,
               "prc r15 lost OK: the attempt halts (Replaced) and nothing reconnects on its own");
        control.stop();
        setCurrent(nullptr);
    }
    {
        Listener l;
        std::atomic<int> terminals{0};
        std::atomic<int> lastOutcome{-1};
        auto client = makeClient(terminals, lastOutcome, "127.0.0.1:test", LoginIntent::Auto);
        setCurrent(client);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        const SessionId mine{1, 2, 3, 4, 5, 6, 7, 8};
        std::atomic<int> got{-1};
        Bytes named;
        std::thread host([&] {
            Socket s = l.accept(5000);
            if (s != net::kInvalidSocket) {
                got = hostAuthSession(s, sec, mine, nullptr, named);
                sleepMs(200);
                net::closeSocket(s);
            }
        });
        for (int i = 0; i < 500 && got < 0; ++i) {
            control.keepSession();
            sleepMs(10);
        }
        host.join();
        const bool flagged = named.size() == kSessionIdBytes && std::equal(named.begin(), named.end(), kAutoMarker);
        expect(got == 1 && flagged,
               "prc r15 intent: a Client not made for a user's Connect sends its first control AUTH flagged auto");
        control.stop();
        setCurrent(nullptr);
    }
}

// PR-C r14 (Pepper's r13 review, item 4): the automatic retries of a
// read-only view have a total budget (ReadOnlyRecovery::kAutoRetryCapMs, 2
// min). (a) The arithmetic. (b) End to end with a short budget: the Mac
// lets the first session in, then refuses every reconnect by closing it;
// once the budget is spent the loop stops, the attempt halts (RetryCapped)
// and no connection is made any more.
void prcR14RetryCapTests() {
    using jl::viewer::ReadOnlyRecovery;
    {
        ReadOnlyRecovery r;
        const bool up = !r.retryExpired(true, 0) && !r.retryExpired(true, 500000);
        const bool budget = !r.retryExpired(false, 1000) && !r.retryExpired(false, 1000 + 119999) &&
                            r.retryExpired(false, 1000 + 120000) && r.retryExpired(false, 1000 + 500000);
        // Back up: the budget starts again from the next drop.
        const bool reset = !r.retryExpired(true, 600000) && !r.retryExpired(false, 600001) &&
                           !r.retryExpired(false, 600001 + 119999) && r.retryExpired(false, 600001 + 120000);
        r.retryExpired(false, 700000);
        r.sessionBack();
        const bool back = r.downMs(800000) == 0 && !r.retryExpired(false, 800000);
        expect(ReadOnlyRecovery::kAutoRetryCapMs == 120000 && up && budget && reset && back,
               "prc r14 retry cap: retries stop after 2 min down in total; the budget starts again once the session is back");
    }

    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    Listener l;
    clearKnownModesForTest();
    std::atomic<int> terms{0};
    std::atomic<int> lastO{-1};
    auto c = makeClient(terms, lastO, "127.0.0.1:" + std::to_string(l.port));
    setCurrent(c);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    bool auth1 = false;
    std::atomic<int> refusedConns{0};
    std::atomic<bool> hostDone{false};
    std::thread host([&] {
        Socket s = l.accept(5000);
        if (s == net::kInvalidSocket) return;
        auth1 = hostAuth(s, sec, Answer::Ok, kFirstAuthMs);
        sleepMs(200);
        net::closeSocket(s);
        // Every reconnect is closed at once (the Mac is unreachable).
        while (!hostDone) {
            Socket r = l.accept(50);
            if (r != net::kInvalidSocket) { ++refusedConns; net::closeSocket(r); }
        }
    });
    const double capMs = 1500;
    ReadOnlyRecovery ro(200, capMs);
    const auto t0 = Clock::now();
    // The viewer loop (viewer.cpp), every 25 ms here.
    bool stopped = false;
    double stoppedAt = 0;
    double firstLiveMs = -1;
    for (int i = 0; i < 600 && !stopped; ++i) {
        const double nowMs = msSince(t0);
        const auto rs = control.reconnectStats();
        if (rs.live && firstLiveMs < 0) firstLiveMs = nowMs;
        control.pollHostNotice();
        if (ro.retryExpired(rs.live, nowMs) && mayConnect()) {
            c->autoRetryStopped(ro.downMs(nowMs));
            stopped = true;
            stoppedAt = nowMs;
        } else {
            if (ro.wantResume(rs.pausedNow, nowMs)) control.resumeOnUserKey();
            control.keepSession();
        }
        sleepMs(25);
    }
    for (int i = 0; i < 300 && control.reconnectStats().connecting; ++i) sleepMs(10);
    const int triedBefore = refusedConns;
    // Nothing reconnects any more, even when asked.
    for (int i = 0; i < 40; ++i) {
        control.keepSession();
        control.resumeOnUserKey();
        sleepMs(25);
    }
    const int triedAfter = refusedConns;
    hostDone = true;
    host.join();
    // What each part saw goes in the line, so a failure says which.
    expect(auth1 && stopped && triedBefore > 0 && stoppedAt >= capMs && stoppedAt < capMs + 3000,
           "prc r14 retry cap (e2e): retried while down (" + std::to_string(triedBefore) + " connections), stopped after the budget (" +
               std::to_string(int(stoppedAt)) + " ms; auth " + std::to_string(auth1) + ", stopped " + std::to_string(stopped) +
               ", first live after " + std::to_string(int(firstLiveMs)) + " ms)");
    expect(terms == 1 && lastO == int(Outcome::RetryCapped) && c->halted() && !mayConnect() && triedAfter == triedBefore,
           "prc r14 retry cap (e2e): the attempt halts (RetryCapped), no connection after it (ends " +
               std::to_string(terms.load()) + ", outcome " + std::to_string(lastO.load()) + ", halted " +
               std::to_string(c->halted()) + ", connections after " + std::to_string(triedAfter - triedBefore) + ")");
    control.stop();
    setCurrent(nullptr);
    clearKnownModesForTest();
}
// H2: the Windows host's own VIDEO_CONFIG answer (host_protocol.hpp), so
// these tests run the reply the host sends. Its HOST_INFO: Windows, caps
// keyboard, pointer, cursor shape, Task Manager and POINTER_SYNC.
const Bytes kWinInfo = jlh::hostInfoPayload(jlh::kPlatformWindows, 0x2F, 1, "0.4.1-h2dev");
Bytes winReply(const Bytes& request) {
    const auto d = jlh::decideVideoConfig(request.data(), request.size(), 25, 1024, 768);
    return jlh::videoConfigReply(d, kWinInfo);
}
bool isWinInfo(const jl::hostinfo::Info& h) {
    return h.format == 1 && h.windows() && h.caps == 0x2F && h.monitors == 1 && h.version == "0.4.1-h2dev";
}
Secret h2Secret() {
    Secret sec;
    randomBytes(sec.salt.data(), sec.salt.size());
    randomBytes(sec.hostId.data(), sec.hostId.size());
    sec.key = *deriveKey(kPw, sec.salt.data(), sec.salt.size(), sec.iter);
    return sec;
}
bool isFrame(const std::pair<uint8_t, Bytes>& f, uint8_t type, const Bytes& payload) {
    return f.first == type && f.second == payload;
}
Bytes be16x2(uint16_t a, uint16_t b) { return {uint8_t(a >> 8), uint8_t(a), uint8_t(b >> 8), uint8_t(b)}; }
// H2: MRC1 0x27 POINTER_SYNC payload, [nx, ny, MRM1 seq, MRM1 UDP port].
constexpr uint16_t kUdpPort = 50000;
Bytes syncPayload(uint16_t nx, uint16_t ny, uint32_t seq, uint16_t port = kUdpPort) {
    Bytes p = be16x2(nx, ny);
    p.insert(p.end(), {uint8_t(seq >> 24), uint8_t(seq >> 16), uint8_t(seq >> 8), uint8_t(seq), uint8_t(port >> 8),
                       uint8_t(port)});
    return p;
}
// H2 r9: control frames without the liveness pings (0x01) a Windows host
// gets; `pings` counts the ones skipped.
std::vector<std::pair<uint8_t, Bytes>> readInput(Socket s, size_t n, int ms, int* pings = nullptr) {
    std::vector<std::pair<uint8_t, Bytes>> out;
    const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
    while (out.size() < n) {
        uint8_t type = 0;
        Bytes p;
        if (recvFrame(s, deadline, type, p) != Io::Ok) break;
        if (type == 0x01) {
            if (pings) ++*pings;
            continue;
        }
        out.emplace_back(type, std::move(p));
    }
    return out;
}
template <typename F> bool waitFor(F f, int ms) {
    const auto t0 = Clock::now();
    while (!f()) {
        if (msSince(t0) > ms) return false;
        sleepMs(5);
    }
    return true;
}
}  // namespace

// H2 (Pepper's H2 review, item 1): a viewer of 0.4.x in read-only mode
// (--no-control): its VIDEO_CONFIG has no caps 0x08. The Windows host
// answers with the ACK only, so when the host closes the connection the
// viewer sees it (pollHostNotice) and the session comes back, each time.
// The second round replays what a784cd7's host did, HOST_INFO behind the
// ACK anyway: the frame stays unread in front of the close, the viewer
// never sees it and never reconnects. That is the bug the first round
// shows is gone.
void h2OldViewerReconnectTest() {
    const Secret sec = h2Secret();
    for (int round = 0; round < 2; ++round) {
        const bool unasked = round == 1;
        Listener l;
        std::atomic<int> terminals{0};
        std::atomic<int> lastOutcome{-1};
        auto client = makeClient(terminals, lastOutcome);
        setCurrent(client);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(100);
        control.setBackgroundReconnect(true);
        Bytes old = ControlChannel::videoConfigPayload("h264", true, false, 25, true);
        // 0.4.x knows none of caps 0x08, 0x10 (MR02 capture times) and 0x20 (FRAME_SHOWN).
        old[2] = uint8_t(old[2] & ~(jl::hostinfo::kViewerCapHostInfo | jl::hostinfo::kViewerCapCaptureTime |
                                     jl::hostinfo::kViewerCapFrameShown));
        control.setRenegotiatePayloadForTest(old);
        constexpr int kSessions = 3;
        std::atomic<int> accepted{0};
        int asked = 0;
        size_t replyBytes[kSessions] = {};
        std::thread host([&] {
            for (int i = 0; i < kSessions; ++i) {
                Socket s = l.accept(unasked ? 2500 : 8000);
                if (s == net::kInvalidSocket) return;
                ++accepted;
                std::vector<std::pair<uint8_t, Bytes>> req;
                if (hostAuth(s, sec, Answer::Ok, 50)) req = readFrames(s, 1, 3000);
                if (req.size() != 1 || req[0].first != 0x40) { net::closeSocket(s); return; }
                if (req[0].second.size() > 2 && (req[0].second[2] & jl::hostinfo::kViewerCapHostInfo)) ++asked;
                Bytes out = winReply(req[0].second);
                if (unasked) {
                    const Bytes hi = frame(jl::hostinfo::kType, kWinInfo.data(), kWinInfo.size());
                    out.insert(out.end(), hi.begin(), hi.end());
                }
                replyBytes[i] = out.size();
                sendAllBytes(s, out);
                sleepMs(300);
                net::closeSocket(s);  // the host goes away
            }
        });
        UiClock ui;
        std::vector<VideoConfigResult> answers;
        const auto t0 = Clock::now();
        while (msSince(t0) < (unasked ? 3000 : 10000) && (unasked || answers.size() < size_t(kSessions))) {
            ui.call([&] {
                if (auto r = control.takeRenegotiated()) answers.push_back(*r);
                control.pollHostNotice();
                control.keepSession();
                return true;
            });
            sleepMs(10);
        }
        host.join();
        bool allAcked = !answers.empty();
        for (const auto& a : answers) allAcked = allAcked && a.acked && a.negotiated && !a.hostInfo;
        if (!unasked) {
            expect(accepted == kSessions && answers.size() == size_t(kSessions) && allAcked,
                   "h2 old viewer: the host closes three times, the read-only view comes back each time (" +
                       std::to_string(accepted.load()) + " sessions, " + std::to_string(answers.size()) + " ACKs)");
            expect(asked == 0 && replyBytes[0] == 18 && replyBytes[1] == 18 && replyBytes[2] == 18,
                   "h2 old viewer: it did not ask, and the host sent the 10-byte ACK only (no HOST_INFO)");
        } else {
            expect(accepted == 1 && answers.size() == 1 && replyBytes[0] == 18 + 8 + kWinInfo.size(),
                   "h2 old viewer: a784cd7's unasked HOST_INFO stays unread and the view never comes back (" +
                       std::to_string(accepted.load()) + " session in 3 s): the bug the host fix removes");
        }
        expect(ui.maxMs < kUiBudgetMs, "h2 old viewer: the UI thread never waits (max " + std::to_string(int(ui.maxMs)) + " ms)");
        control.stop();
        setCurrent(nullptr);
        clearKnownModesForTest();
    }
}

// H2 (Pepper's H2 review, items 1 and 4): this viewer asks (caps 0x08) and
// reads the HOST_INFO the ACK announces right there, whole, however it
// arrives. A read-only view renegotiates on every new control session, so
// each session is one case: (0) ACK and HOST_INFO in one write, the host's
// own reply; (1) the same bytes in three pieces, the HOST_INFO 200 ms
// late (a784cd7 waited 50 ms and then left it for a poll); (2) a Mac: it
// ignores the bit and sends a 10-byte ACK, which says "a Mac" at once;
// (3) the host's reply, then the "replaced" notice on the live socket: it
// is not hidden behind anything and halts the attempt.
void h2HostInfoTest() {
    const Secret sec = h2Secret();
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, true);
    const Bytes macAck{1, 0, 1, 0x20, 0, 25, 0, 0, 0, 0};
    const uint8_t notice[ControlChannel::kHostNoticeBytes] = {'M', 'R', 'C', '1', 1, kTypeResult, 0, 1, 6};
    bool auth[4] = {};
    int asked = 0;
    size_t ackBytes[4] = {};
    std::thread host([&] {
        for (int i = 0; i < 4; ++i) {
            Socket s = l.accept(8000);
            if (s == net::kInvalidSocket) return;
            auth[i] = hostAuth(s, sec, Answer::Ok, 50);
            const auto req = readFrames(s, 1, 3000);
            if (req.size() != 1 || req[0].first != 0x40) { net::closeSocket(s); return; }
            if (req[0].second.size() > 2 && (req[0].second[2] & jl::hostinfo::kViewerCapHostInfo)) ++asked;
            const Bytes reply = i == 2 ? frame(0x41, macAck.data(), macAck.size()) : winReply(req[0].second);
            ackBytes[i] = size_t((reply[6] << 8) | reply[7]);
            if (i == 1) {
                const size_t ackEnd = 8 + ackBytes[i];
                sendAllBytes(s, Bytes(reply.begin(), reply.begin() + ackEnd));
                sleepMs(100);
                sendAllBytes(s, Bytes(reply.begin() + ackEnd, reply.begin() + ackEnd + 5));
                sleepMs(100);
                sendAllBytes(s, Bytes(reply.begin() + ackEnd + 5, reply.end()));
            } else {
                sendAllBytes(s, reply);
            }
            if (i == 3) {
                sleepMs(300);  // live for a while first
                sendAllBytes(s, Bytes(notice, notice + sizeof(notice)));
                net::shutdownSend(s);
                sleepMs(1000);
            } else {
                sleepMs(400);  // live for a while, then the host goes away
            }
            net::closeSocket(s);
        }
    });
    UiClock ui;
    std::vector<VideoConfigResult> answers;
    for (int i = 0; i < 1500 && terminals == 0; ++i) {
        ui.call([&] {
            if (auto r = control.takeRenegotiated()) answers.push_back(*r);
            control.pollHostNotice();
            control.keepSession();
            return true;
        });
        sleepMs(10);
    }
    host.join();
    const bool four = answers.size() == 4;
    expect(auth[0] && auth[1] && auth[2] && auth[3] && four && asked == 4,
           "h2 host info: four sessions, each asks (caps 0x08) and its ACK reaches the viewer (" +
               std::to_string(answers.size()) + ")");
    expect(four && ackBytes[0] == 11 && answers[0].acked && answers[0].negotiated && answers[0].hostInfo &&
               isWinInfo(*answers[0].hostInfo),
           "h2 host info: the host's reply (11-byte ACK, then HOST_INFO): read with the ACK (Windows, caps 0x2f, version)");
    expect(four && answers[1].acked && answers[1].hostInfo && isWinInfo(*answers[1].hostInfo),
           "h2 host info: in three pieces, HOST_INFO 200 ms after its ACK: still read with the ACK, nothing left behind");
    expect(four && ackBytes[2] == 10 && answers[2].acked && answers[2].negotiated && !answers[2].hostInfo,
           "h2 host info: a Mac (10-byte ACK, no HOST_INFO): acked, the answer says Mac");
    expect(four && answers[3].acked && answers[3].hostInfo && isWinInfo(*answers[3].hostInfo),
           "h2 host info: the fourth session's HOST_INFO read with its ACK too");
    expect(terminals == 1 && lastOutcome == int(Outcome::Replaced) && !mayConnect(),
           "h2 host info: the replaced notice later on the live socket halts the attempt");
    expect(ui.maxMs < kUiBudgetMs, "h2 host info: the UI thread never waits (max " + std::to_string(int(ui.maxMs)) + " ms)");
    control.stop();
    setCurrent(nullptr);
    clearKnownModesForTest();
}

// H2 (Pepper's H2 review, items 4 and 5), interactive. The start-up
// exchange got no ACK, so (as viewer.cpp does) the next control session
// renegotiates: the host gets VIDEO_CONFIG before the click that started
// the reconnect, and the answer says what the host is. The channel turns
// POINTER_SYNC on from that ACK (cap 0x20) before the queue goes out
// (Pepper's review of 8f8a33b, item 5b), so even the click queued before
// the platform was known goes behind a 0x27. Each button then goes behind
// a 0x27 with the position the viewer last showed, its MRM1 seq and the
// UDP socket's port, live and queued. Off again (a Mac host): no 0x27;
// the live button goes behind its 0x24 position, as a queued click does,
// so a Mac whose UDP pointer path is down still presses where the viewer
// showed the pointer (it used to go alone). A button up
// released on focus loss and its later (swallowed) up leave no stray 0x27.
void h2InteractiveTest() {
    const Secret sec = h2Secret();
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, false);
    control.notePointer(1000, 2000, 41, kUdpPort);
    std::atomic<int> step{0};
    std::vector<std::pair<uint8_t, Bytes>> f0, f1, f2, f3, f4, f5, f6, f7;
    int pings[4] = {};
    bool auth0 = false, auth1 = false;
    std::thread host([&] {
        Socket s = l.accept(8000);
        if (s == net::kInvalidSocket) return;
        auth0 = hostAuth(s, sec, Answer::Ok, 50);
        f0 = readFrames(s, 1, 3000);
        if (f0.size() == 1 && f0[0].first == 0x40) sendAllBytes(s, winReply(f0[0].second));
        f1 = readInput(s, 2, 3000, &pings[0]);  // H2 r9: two pings go first
        f2 = readInput(s, 2, 5000, &pings[1]);
        net::closeSocket(s);
        step = 1;
        s = l.accept(8000);
        if (s == net::kInvalidSocket) return;
        auth1 = hostAuth(s, sec, Answer::Ok, 50);
        f3 = readInput(s, 2, 5000, &pings[2]);
        step = 2;
        f4 = readInput(s, 2, 3000, &pings[3]);
        step = 3;
        f5 = readInput(s, 3, 3000, &pings[3]);
        step = 4;
        f6 = readInput(s, 1, 500, &pings[3]);
        step = 5;
        net::closeSocket(s);
    });
    UiClock ui;
    ui.call([&] { return control.sendMouseButtonExtended(0, true, 1); });  // queued: starts the reconnect
    std::optional<VideoConfigResult> vc;
    waitFor([&] {
        ui.call([&] { control.pollHostNotice(); vc = control.takeRenegotiated(); return true; });
        return vc.has_value();
    }, 8000);
    const bool win = vc && vc->acked && vc->hostInfo && isWinInfo(*vc->hostInfo);
    control.clearRenegotiateOnReconnect();
    const bool syncFromAck = control.pointerSync();  // the channel set it from that ACK
    waitFor([&] { const auto rs = control.reconnectStats(); return rs.live && !rs.connecting; }, 3000);
    control.notePointer(3000, 4000, 42, kUdpPort);
    ui.call([&] { return control.sendMouseButtonExtended(0, false, 1); });  // live
    waitFor([&] { return step >= 1; }, 8000);
    sleepMs(150);  // the close has arrived
    control.notePointer(5000, 6000, 43, kUdpPort);
    ui.call([&] { return control.sendMouseButtonExtended(0, true, 1); });  // sees the close: queued
    waitFor([&] { return step >= 2; }, 8000);
    waitFor([&] { const auto rs = control.reconnectStats(); return rs.live && !rs.connecting; }, 3000);
    control.setPointerSync(false);
    ui.call([&] { return control.sendMouseButtonExtended(0, false, 1); });
    waitFor([&] { return step >= 3; }, 5000);
    control.setPointerSync(true);
    control.notePointer(7000, 8000, 44, kUdpPort);
    ui.call([&] { return control.sendMouseButtonExtended(0, true, 1); });
    ui.call([&] { control.discardQueuedInput(); return true; });  // focus left: the down is released now
    ui.call([&] { return control.sendMouseButtonExtended(0, false, 1); });  // the user's up: not sent again
    host.join();
    const Bytes down{0, 1, 1}, up{0, 0, 1};
    expect(auth0 && f0.size() == 1 && f0[0].first == 0x40 && f0[0].second.size() == 6 &&
               (f0[0].second[2] & jl::hostinfo::kViewerCapHostInfo),
           "h2 interactive: no start-up ACK: the reconnect sends VIDEO_CONFIG (caps 0x08) before the queued click");
    expect(win && syncFromAck,
           "h2 interactive: the renegotiated answer says Windows (HOST_INFO read with the ACK), POINTER_SYNC on from it");
    expect(f1.size() == 2 && isFrame(f1[0], 0x27, syncPayload(1000, 2000, 41)) && isFrame(f1[1], 0x25, down),
           "h2 interactive: the click queued before the platform was known gets its 0x27 from that ACK, at the flush "
           "(item 5b)");
    expect(f2.size() == 2 && isFrame(f2[0], 0x27, syncPayload(3000, 4000, 42)) && isFrame(f2[1], 0x25, up),
           "h2 interactive: POINTER_SYNC on, live: 0x27 (position, seq 42, UDP port) right in front of the button");
    expect(auth1 && f3.size() == 2 && isFrame(f3[0], 0x27, syncPayload(5000, 6000, 43)) && isFrame(f3[1], 0x25, down),
           "h2 interactive: queued for the reconnect: 0x27 then the button, and no VIDEO_CONFIG once the platform is known");
    expect(f4.size() == 2 && isFrame(f4[0], 0x24, Bytes{0x13, 0x88, 0x17, 0x70}) && isFrame(f4[1], 0x25, up),
           "h2 interactive: POINTER_SYNC off (a Mac host), live: the button behind its 0x24 position (5000, 6000), "
           "the same bytes as a queued click");
    expect(f5.size() == 3 && isFrame(f5[0], 0x27, syncPayload(7000, 8000, 44)) && isFrame(f5[1], 0x25, down) &&
               isFrame(f5[2], 0x25, up) && f6.empty(),
           "h2 interactive: released on focus loss; the later up and its 0x27 are not sent (" +
               std::to_string(f6.size()) + " stray frames)");
    expect(pings[0] == 2 && pings[1] == 0 && pings[2] == 2 && pings[3] == 0,
           "h2 interactive: H2 r9: two liveness pings ahead of each new connection's input, none else here (no UI tick)");
    expect(ui.maxMs < kUiBudgetMs, "h2 interactive: the UI thread never waits (max " + std::to_string(int(ui.maxMs)) + " ms)");
    control.stop();
    setCurrent(nullptr);
    clearKnownModesForTest();
}

// Pepper's review of 8f8a33b, items 4b and 5b. POINTER_SYNC was on (a
// Windows host before) and a click waits for the reconnect.
// Session 1: an 11-byte ACK promising HOST_INFO, then a HOST_INFO frame
// whose payload does not decode (format 0): no ACK (4b), the connection is
// closed and the click not sent on it. Session 2: a Mac's 10-byte ACK: the
// channel turns POINTER_SYNC off from it before the queue goes out, so the
// click goes as 0x24 then the button, no 0x27 to a Mac (5b).
void h2ReviewR2Test() {
    const Secret sec = h2Secret();
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, false);
    control.setPointerSync(true);
    control.notePointer(1000, 2000, 7, kUdpPort);
    const Bytes macAck{1, 0, 1, 0x20, 0, 25, 0, 0, 0, 0};
    const Bytes badInfo{0, jl::hostinfo::kPlatformWindows, 0, 0, 0, 0x2F, 1, 0};  // format 0
    bool auth0 = false, auth1 = false, asked0 = false, sent0 = false;
    std::vector<std::pair<uint8_t, Bytes>> r0, r1, after0, f1;
    std::atomic<bool> done{false};
    std::thread host([&] {
        Socket s = l.accept(8000);
        if (s == net::kInvalidSocket) { done = true; return; }
        auth0 = hostAuth(s, sec, Answer::Ok, 50);
        r0 = readFrames(s, 1, 3000);
        if (r0.size() == 1 && r0[0].first == 0x40) {
            asked0 = r0[0].second.size() > 2 && (r0[0].second[2] & jl::hostinfo::kViewerCapHostInfo);
            const Bytes good = winReply(r0[0].second);
            const size_t ackEnd = 8 + size_t((good[6] << 8) | good[7]);
            Bytes reply(good.begin(), good.begin() + ackEnd);
            const Bytes bad = frame(jl::hostinfo::kType, badInfo.data(), badInfo.size());
            reply.insert(reply.end(), bad.begin(), bad.end());
            sent0 = ackEnd == 8 + 11 && sendAllBytes(s, reply);
        }
        after0 = readFrames(s, 1, 1000);  // the viewer closes it: nothing comes
        net::closeSocket(s);
        s = l.accept(8000);
        if (s == net::kInvalidSocket) { done = true; return; }
        auth1 = hostAuth(s, sec, Answer::Ok, 50);
        r1 = readFrames(s, 1, 3000);
        if (r1.size() == 1 && r1[0].first == 0x40) sendAllBytes(s, frame(0x41, macAck.data(), macAck.size()));
        f1 = readFrames(s, 2, 3000);
        net::closeSocket(s);
        done = true;
    });
    UiClock ui;
    ui.call([&] { return control.sendMouseButtonExtended(0, true, 1); });  // queued: starts the reconnect
    std::vector<VideoConfigResult> answers;
    const auto t0 = Clock::now();
    while (!done && msSince(t0) < 15000) {
        ui.call([&] {
            if (auto r = control.takeRenegotiated()) answers.push_back(*r);
            control.pollHostNotice();
            control.keepSession();
            return true;
        });
        sleepMs(10);
    }
    host.join();
    ui.call([&] {
        if (auto r = control.takeRenegotiated()) answers.push_back(*r);
        return true;
    });
    const auto rs = control.reconnectStats();
    const Bytes down{0, 1, 1};
    expect(auth0 && asked0 && sent0 && after0.empty() && rs.renegotiateFailures == 1,
           "h2 r2 item 4b: an 11-byte ACK with a HOST_INFO that does not decode is no ACK: connection closed, "
           "nothing sent on it (" + std::to_string(rs.renegotiateFailures) + " failed renegotiations)");
    expect(auth1 && r1.size() == 1 && r1[0].first == 0x40 && answers.size() == 1 && answers[0].acked &&
               !answers[0].hostInfo,
           "h2 r2 item 4b: the next session asks again; only the Mac's ACK reaches the viewer (" +
               std::to_string(answers.size()) + " answers)");
    expect(f1.size() == 2 && isFrame(f1[0], 0x24, be16x2(1000, 2000)) && isFrame(f1[1], 0x25, down) &&
               !control.pointerSync(),
           "h2 r2 item 5b: the Mac's ACK turns POINTER_SYNC off before the flush: the queued click goes as 0x24 then "
           "0x25");
    expect(ui.maxMs < kUiBudgetMs, "h2 r2: the UI thread never waits (max " + std::to_string(int(ui.maxMs)) + " ms)");
    control.stop();
    setCurrent(nullptr);
    clearKnownModesForTest();
}

// H2 r9 (Pepper's review of 0d74abe, item 1): to a Windows host the
// channel sends liveness pings, the existing MRC1 ping (0x01): two on a new
// connection before its input (the host does not count a connection's
// first frame), then one a second from the UI thread (livenessTick), never
// sooner, and none once liveness is off. The host's pongs are read and
// dropped without closing anything, and a "replaced" notice behind a pong
// is still seen and halts the attempt.
void h2R9LivenessTest() {
    const Secret sec = h2Secret();
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, false);
    const Bytes live{'L', 'I', 'V', 'E'};
    const Bytes pong = frame(0x02, live.data(), live.size());
    const uint8_t notice[ControlChannel::kHostNoticeBytes] = {'M', 'R', 'C', '1', 1, kTypeResult, 0, 1, 6};
    std::atomic<int> step{0};
    std::vector<std::pair<uint8_t, Bytes>> first, ticked, off;
    double tickGapMs = 0.0;
    bool auth0 = false;
    std::thread host([&] {
        Socket s = l.accept(8000);
        if (s == net::kInvalidSocket) { step = 9; return; }
        auth0 = hostAuth(s, sec, Answer::Ok, 50);
        const auto req = readFrames(s, 1, 3000);
        if (req.size() != 1 || req[0].first != 0x40) { net::closeSocket(s); step = 9; return; }
        sendAllBytes(s, winReply(req[0].second));
        first = readFrames(s, 3, 3000);  // the worker's two pings, then the key
        Bytes two = pong;
        two.insert(two.end(), pong.begin(), pong.end());
        sendAllBytes(s, two);
        step = 1;
        const auto deadline = Clock::now() + std::chrono::milliseconds(4000);
        Clock::time_point at[2];
        while (ticked.size() < 2) {
            uint8_t type = 0;
            Bytes p;
            if (recvFrame(s, deadline, type, p) != Io::Ok) break;
            at[ticked.size()] = Clock::now();
            ticked.emplace_back(type, std::move(p));
        }
        if (ticked.size() == 2) tickGapMs = std::chrono::duration<double, std::milli>(at[1] - at[0]).count();
        step = 2;
        off = readFrames(s, 1, 1500);  // liveness off: nothing
        Bytes tail = pong;
        tail.insert(tail.end(), notice, notice + sizeof(notice));
        sendAllBytes(s, tail);  // a pong, then the notice, in one write
        net::shutdownSend(s);
        step = 3;
        sleepMs(1000);
        net::closeSocket(s);
    });
    UiClock ui;
    ui.call([&] { return control.sendKey(true, 0x0041); });  // queued: starts the reconnect
    uint64_t pongsAtTwo = 0;
    bool liveAtTwo = false, livenessOn = false;
    const auto t0 = Clock::now();
    while (terminals == 0 && step != 9 && msSince(t0) < 12000) {
        ui.call([&] {
            control.pollHostNotice();
            control.takeRenegotiated();
            control.livenessTick(std::chrono::steady_clock::now());
            return true;
        });
        if (step == 2 && control.liveness()) {
            livenessOn = true;
            const auto rs = control.reconnectStats();
            pongsAtTwo = rs.pongs;
            liveAtTwo = rs.live;
            control.setLiveness(false);
        }
        sleepMs(10);
    }
    host.join();
    const auto rs = control.reconnectStats();
    expect(auth0 && first.size() == 3 && isFrame(first[0], 0x01, live) && isFrame(first[1], 0x01, live) &&
               isFrame(first[2], 0x10, Bytes{1, 0, 0x41}),
           "h2 r9 liveness: a Windows ACK: two pings on the new connection, then the queued key");
    expect(ticked.size() == 2 && isFrame(ticked[0], 0x01, live) && isFrame(ticked[1], 0x01, live) &&
               tickGapMs >= 950.0 && tickGapMs < 1600.0,
           "h2 r9 liveness: then one ping a second from the UI thread (gap " + std::to_string(int(tickGapMs)) +
               " ms)");
    expect(livenessOn && pongsAtTwo == 2 && liveAtTwo,
           "h2 r9 liveness: the two pongs are read and dropped, the connection stays live (" +
               std::to_string(pongsAtTwo) + " pongs)");
    expect(off.empty(), "h2 r9 liveness: off: no ping in 1.5 s");
    expect(terminals == 1 && lastOutcome == int(Outcome::Replaced) && !mayConnect() && rs.pongs == 3,
           "h2 r9 liveness: a notice behind a pong is still seen and halts the attempt (" +
               std::to_string(rs.pongs) + " pongs)");
    expect(rs.livenessPings == 4, "h2 r9 liveness: four pings in all (" + std::to_string(rs.livenessPings) + ")");
    expect(ui.maxMs < kUiBudgetMs, "h2 r9 liveness: the UI thread never waits (max " + std::to_string(int(ui.maxMs)) + " ms)");
    control.stop();
    setCurrent(nullptr);
    clearKnownModesForTest();
}

// H2 r9 (Pepper's review of 0d74abe, item 2): a Windows host takes MRM1
// moves only from the UDP socket its owner named in a POINTER_SYNC. The
// channel names it once per connection and port, at the first move sent
// by UDP: 0x27 (that move's position, seq and port) then 0x24 there. A
// second move on the same connection and port sends nothing; a new port
// is named again. The host closes the connection: the next move asks for
// a reconnect, and the first move on the new connection names it again.
void h2R9PointerBindTest() {
    const Secret sec = h2Secret();
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, false);
    control.setPointerSync(true);  // a Windows host before
    const uint16_t port2 = kUdpPort + 1;
    std::atomic<int> step{0};
    std::vector<std::pair<uint8_t, Bytes>> c1, c2, c2after;
    int pings1 = 0, pings2 = 0;
    bool auth0 = false, auth1 = false, renegotiated2 = false;
    std::thread host([&] {
        Socket s = l.accept(8000);
        if (s == net::kInvalidSocket) { step = 9; return; }
        auth0 = hostAuth(s, sec, Answer::Ok, 50);
        const auto req = readFrames(s, 1, 3000);
        if (req.size() != 1 || req[0].first != 0x40) { net::closeSocket(s); step = 9; return; }
        sendAllBytes(s, winReply(req[0].second));
        c1 = readInput(s, 4, 5000, &pings1);
        net::closeSocket(s);  // the host goes away
        step = 1;
        s = l.accept(8000);
        if (s == net::kInvalidSocket) { step = 9; return; }
        auth1 = hostAuth(s, sec, Answer::Ok, 50);
        c2 = readInput(s, 2, 5000, &pings2);
        renegotiated2 = !c2.empty() && c2[0].first == 0x40;
        step = 2;
        c2after = readInput(s, 1, 700);
        net::closeSocket(s);
        step = 3;
    });
    UiClock ui;
    auto waitLive = [&] {
        return waitFor([&] {
            ui.call([&] { control.pollHostNotice(); control.takeRenegotiated(); return true; });
            const auto rs = control.reconnectStats();
            return rs.live && !rs.connecting;
        }, 8000);
    };
    // No connection yet: the move asks for one.
    ui.call([&] { return control.notePointerUdp(1000, 2000, 5, kUdpPort); });
    const bool live1 = waitLive();
    control.clearRenegotiateOnReconnect();
    const bool liveness1 = control.liveness();
    bool b1 = false, b2 = false, b3 = false, b4 = false, b5 = false;
    ui.call([&] { return b1 = control.notePointerUdp(1100, 2100, 6, kUdpPort); });
    ui.call([&] { return b2 = control.notePointerUdp(1200, 2200, 7, kUdpPort); });   // named already
    ui.call([&] { return b3 = control.notePointerUdp(1300, 2300, 8, port2); });      // a new UDP socket
    waitFor([&] { return step >= 1; }, 8000);
    sleepMs(150);  // the close has arrived
    ui.call([&] { control.pollHostNotice(); return true; });
    ui.call([&] { return control.notePointerUdp(1400, 2400, 9, port2); });  // no connection: asks for one
    const bool live2 = waitLive();
    ui.call([&] { return b4 = control.notePointerUdp(1500, 2500, 10, port2); });
    waitFor([&] { return step >= 2; }, 8000);
    ui.call([&] { return b5 = control.notePointerUdp(1600, 2600, 11, port2); });
    host.join();
    const auto rs = control.reconnectStats();
    expect(auth0 && live1 && liveness1 && pings1 == 2 && b1 && !b2 && b3 && c1.size() == 4 &&
               isFrame(c1[0], 0x27, syncPayload(1100, 2100, 6)) && isFrame(c1[1], 0x24, be16x2(1100, 2100)) &&
               isFrame(c1[2], 0x27, syncPayload(1300, 2300, 8, port2)) && isFrame(c1[3], 0x24, be16x2(1300, 2300)),
           "h2 r9 pointer bind: named at the first move (0x27, 0x24), not at the next, again for a new UDP port");
    expect(auth1 && live2 && !renegotiated2 && pings2 == 2 && b4 && c2.size() == 2 &&
               isFrame(c2[0], 0x27, syncPayload(1500, 2500, 10, port2)) && isFrame(c2[1], 0x24, be16x2(1500, 2500)),
           "h2 r9 pointer bind: the host closed it; a move asked for a reconnect, and the new connection is named "
           "afresh");
    expect(!b5 && c2after.empty() && rs.pointerBinds == 3,
           "h2 r9 pointer bind: once per connection and port (" + std::to_string(rs.pointerBinds) + " binds)");
    expect(ui.maxMs < kUiBudgetMs,
           "h2 r9 pointer bind: the UI thread never waits (max " + std::to_string(int(ui.maxMs)) + " ms)");
    control.stop();
    setCurrent(nullptr);
    clearKnownModesForTest();
}

// H2 r9: a macOS host (its 10-byte ACK, no HOST_INFO) gets none of it. With
// liveness and POINTER_SYNC on from a Windows host before, the Mac's ACK
// turns both off before the queue goes out: no ping on the new connection
// or from the UI thread, and no 0x27 for a UDP move. Its control
// connection carries the key alone, as before r9.
void h2R9MacUnchangedTest() {
    const Secret sec = h2Secret();
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, false);
    control.setPointerSync(true);  // a Windows host before
    control.setLiveness(true);
    const Bytes macAck{1, 0, 1, 0x20, 0, 25, 0, 0, 0, 0};
    std::atomic<bool> done{false};
    std::vector<std::pair<uint8_t, Bytes>> got;
    bool auth0 = false;
    std::thread host([&] {
        Socket s = l.accept(8000);
        if (s == net::kInvalidSocket) { done = true; return; }
        auth0 = hostAuth(s, sec, Answer::Ok, 50);
        const auto req = readFrames(s, 1, 3000);
        if (req.size() == 1 && req[0].first == 0x40) sendAllBytes(s, frame(0x41, macAck.data(), macAck.size()));
        got = readFrames(s, 2, 2500);
        net::closeSocket(s);
        done = true;
    });
    UiClock ui;
    ui.call([&] { return control.sendKey(true, 0x0041); });
    const auto t0 = Clock::now();
    uint16_t x = 0;
    while (!done && msSince(t0) < 10000) {
        ui.call([&] {
            control.pollHostNotice();
            control.takeRenegotiated();
            control.livenessTick(std::chrono::steady_clock::now());
            control.notePointerUdp(x, x, x, kUdpPort);
            return true;
        });
        ++x;
        sleepMs(10);
    }
    host.join();
    const auto rs = control.reconnectStats();
    expect(auth0 && got.size() == 1 && isFrame(got[0], 0x10, Bytes{1, 0, 0x41}) && !control.liveness() &&
               !control.pointerSync() && rs.livenessPings == 0 && rs.pointerBinds == 0,
           "h2 r9 mac: the Mac's ACK turns liveness and POINTER_SYNC off: the key alone, no ping, no 0x27 (" +
               std::to_string(got.size()) + " frames)");
    expect(ui.maxMs < kUiBudgetMs, "h2 r9 mac: the UI thread never waits (max " + std::to_string(int(ui.maxMs)) + " ms)");
    control.stop();
    setCurrent(nullptr);
    clearKnownModesForTest();
}

// H2 r10 (Pepper's review of f919167, item 1): the start-up connection
// (connect, ping, VIDEO_CONFIG on the UI thread, as viewer.cpp does) gets a
// liveness ping as background reconnects take it over, before the UI
// thread can send any input on it. A Windows host times the connection
// from its VIDEO_CONFIG, so a viewer that hangs right after start-up with
// a key down loses the key 5 s later. A Mac's ACK turns liveness off: no
// ping.
void h2R10StartupPingTest() {
    for (const bool windows : {true, false}) {
        const std::string name = windows ? "h2 r10 start-up ping, Windows" : "h2 r10 start-up ping, Mac";
        const Secret sec = h2Secret();
        Listener l;
        std::atomic<int> terminals{0};
        std::atomic<int> lastOutcome{-1};
        auto client = makeClient(terminals, lastOutcome);
        setCurrent(client);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(1000);
        const Bytes macAck{1, 0, 1, 0x20, 0, 25, 0, 0, 0, 0};
        const Bytes live{'L', 'I', 'V', 'E'};
        std::vector<std::pair<uint8_t, Bytes>> startup, got;
        bool auth0 = false;
        std::thread host([&] {
            Socket s = l.accept(8000);
            if (s == net::kInvalidSocket) return;
            auth0 = hostAuth(s, sec, Answer::Ok, 50);
            startup = readFrames(s, 1, 3000);  // the start-up ping
            if (startup.size() == 1 && startup[0].first == 0x01)
                sendAllBytes(s, frame(0x02, startup[0].second.data(), startup[0].second.size()));
            const auto req = readFrames(s, 1, 3000);
            if (req.size() == 1 && req[0].first == 0x40) {
                startup.push_back(req[0]);
                sendAllBytes(s, windows ? winReply(req[0].second) : frame(0x41, macAck.data(), macAck.size()));
            }
            got = readFrames(s, windows ? 3 : 2, 3000);
            sleepMs(200);
            net::closeSocket(s);
        });
        const bool pinged = control.ping();
        const auto vc = control.negotiateVideo("h264", true, false, 25, false);
        sleepMs(300);  // the window and the video pipeline
        control.setBackgroundReconnect(true);
        const auto rs0 = control.reconnectStats();
        const bool down = control.sendKey(true, 0x0041);
        const bool up = control.sendKey(false, 0x0041);
        host.join();
        const bool started = auth0 && pinged && vc.acked && startup.size() == 2 && startup[0].first == 0x01 &&
                             startup[1].first == 0x40;
        if (windows) {
            expect(started && vc.hostInfo && down && up && rs0.livenessPings == 1 && got.size() == 3 &&
                       isFrame(got[0], 0x01, live) && isFrame(got[1], 0x10, Bytes{1, 0, 0x41}) &&
                       isFrame(got[2], 0x10, Bytes{0, 0, 0x41}),
                   name + ": one liveness ping as the connection is taken over, before the first key (" +
                       std::to_string(got.size()) + " frames, " + std::to_string(rs0.livenessPings) + " pings)");
        } else {
            expect(started && !vc.hostInfo && down && up && rs0.livenessPings == 0 && got.size() == 2 &&
                       isFrame(got[0], 0x10, Bytes{1, 0, 0x41}) && isFrame(got[1], 0x10, Bytes{0, 0, 0x41}),
                   name + ": no ping, the keys alone (" + std::to_string(got.size()) + " frames, " +
                       std::to_string(rs0.livenessPings) + " pings)");
        }
        control.stop();
        setCurrent(nullptr);
        clearKnownModesForTest();
    }
}

// H7b (review of #106 r1, item 2): to a Windows host whose HOST_INFO has
// cap 0x40 the channel sends MRC1 0x28 FRAME_SHOWN [frame id BE64] from the
// UI thread (frameShownTick), on the connection keys go on: only for a
// frame id other than the one last told (an older one: the host started
// again, review of cf10212), at most every kFrameShownGapMs, never counted
// as input.
// To a host without the cap, none.
void h7bFrameShownTest() {
    for (const bool reads : {true, false}) {
        const std::string name = reads ? "h7b frame shown, host reads it" : "h7b frame shown, host without the cap";
        const Secret sec = h2Secret();
        Listener l;
        std::atomic<int> terminals{0};
        std::atomic<int> lastOutcome{-1};
        auto client = makeClient(terminals, lastOutcome);
        setCurrent(client);
        ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
        control.setIoTimeoutMs(1000);
        const Bytes info = jlh::hostInfoPayload(jlh::kPlatformWindows, reads ? 0x6F : 0x2F, 1, "0.4.1-h7b");
        const Bytes live{'L', 'I', 'V', 'E'};
        std::vector<std::pair<uint8_t, Bytes>> got;
        bool auth0 = false, asked = false;
        std::thread host([&] {
            Socket s = l.accept(8000);
            if (s == net::kInvalidSocket) return;
            auth0 = hostAuth(s, sec, Answer::Ok, 50);
            const auto ping = readFrames(s, 1, 3000);  // the start-up ping
            if (ping.size() == 1 && ping[0].first == 0x01)
                sendAllBytes(s, frame(0x02, ping[0].second.data(), ping[0].second.size()));
            const auto req = readFrames(s, 1, 3000);
            if (req.size() == 1 && req[0].first == 0x40) {
                asked = (req[0].second[2] & jl::hostinfo::kViewerCapFrameShown) != 0;
                const auto d = jlh::decideVideoConfig(req[0].second.data(), req[0].second.size(), 25, 1024, 768);
                sendAllBytes(s, jlh::videoConfigReply(d, info));
            }
            got = readFrames(s, reads ? 6 : 2, 3000);
            sleepMs(200);
            net::closeSocket(s);
        });
        const bool pinged = control.ping();
        const auto vc = control.negotiateVideo("h264", true, false, 25, false);
        control.setBackgroundReconnect(true);  // one liveness ping as it adopts the connection
        const uint64_t events0 = control.sentEvents();
        const auto t = std::chrono::steady_clock::now();
        const auto ms = [&](int n) { return t + std::chrono::milliseconds(n); };
        // #106 r13 item 1, r15: frames checked against the UDP session this
        // connection's AUTH published.
        const uint64_t g = jl::udptag::generation();
        const bool sent[] = {
            control.frameShownTick(ms(0), 5, g),    // the first
            control.frameShownTick(ms(10), 6, g),   // too soon
            control.frameShownTick(ms(60), 6, g),
            control.frameShownTick(ms(120), 6, g),  // the same
            control.frameShownTick(ms(180), 0, g),  // none on screen
            control.frameShownTick(ms(240), 9, g),
            control.frameShownTick(ms(300), 2, g),  // older: the host started again
        };
        const uint64_t events1 = control.sentEvents();
        const bool down = control.sendKey(true, 0x0041);
        host.join();
        const auto rs = control.reconnectStats();
        const bool started = auth0 && pinged && vc.acked && vc.hostInfo && asked;
        if (reads) {
            expect(started && control.frameShown() && sent[0] && !sent[1] && sent[2] && !sent[3] && !sent[4] &&
                       sent[5] && sent[6] && rs.framesShown == 4,
                   name + ": frames 5, 6, 9 and then 2 (older: the host started again) told, nothing too soon, "
                          "the same or none (" +
                       std::to_string(rs.framesShown) + " sent)");
            expect(down && got.size() == 6 && isFrame(got[0], 0x01, live) &&
                       isFrame(got[1], 0x28, jl::hostinfo::frameShownPayload(5)) &&
                       isFrame(got[2], 0x28, Bytes{0, 0, 0, 0, 0, 0, 0, 6}) &&
                       isFrame(got[3], 0x28, jl::hostinfo::frameShownPayload(9)) &&
                       isFrame(got[4], 0x28, jl::hostinfo::frameShownPayload(2)) &&
                       isFrame(got[5], 0x10, Bytes{1, 0, 0x41}),
                   name + ": on the control connection, in order with the key (" + std::to_string(got.size()) +
                       " frames)");
        } else {
            expect(started && !control.frameShown() && !sent[0] && !sent[2] && !sent[5] && !sent[6] &&
                       rs.framesShown == 0,
                   name + ": none sent");
            expect(down && got.size() == 2 && isFrame(got[0], 0x01, live) && isFrame(got[1], 0x10, Bytes{1, 0, 0x41}),
                   name + ": the key alone (" + std::to_string(got.size()) + " frames)");
        }
        expect(events1 == events0, name + ": not counted as input");
        expect(g > 1 && jl::udptag::current()->mode == jl::udptag::Mode::Keyed,
               name + ": the adopted connection is bound to the keyed session its AUTH published (" +
                   std::to_string(g) + ")");
        control.stop();
        setCurrent(nullptr);
        clearKnownModesForTest();
    }
}

// Review of #106 r13 (item 1): the host process starts again and numbers
// its frames from 1 again. The old process's frame 5 was told and is still
// on screen when the channel connects again; the new process's frame 5 has
// the same id but is not on screen yet. Ticks with the old frame (its
// generation: the UDP session the first connection's AUTH published, r15)
// send nothing on the new connection; the new frame 5 (the session the new
// connection's AUTH published) is told there, once. Before r13 the old
// frame 5 was told on the new connection at once, and the new host took it
// as proof of its own frame 5.
void h7bFrameShownGenerationTest() {
    const std::string name = "h7b r13 frame shown generation";
    const Secret sec = h2Secret();
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    // As the viewer for a host that reads FRAME_SHOWN (cf10212): VIDEO_CONFIG
    // on every new connection.
    control.setRenegotiateOnReconnect("h264", true, false, 25, false);
    const Bytes info = jlh::hostInfoPayload(jlh::kPlatformWindows, 0x6F, 1, "0.4.1-h7b");
    const auto reply = [&](const Bytes& req) {
        return jlh::videoConfigReply(jlh::decideVideoConfig(req.data(), req.size(), 25, 1024, 768), info);
    };
    std::atomic<int> step{0};
    std::vector<std::pair<uint8_t, Bytes>> c1, c2, c2after;
    bool auth0 = false, auth1 = false, asked1 = false, asked2 = false;
    std::thread host([&] {
        Socket s = l.accept(8000);
        if (s == net::kInvalidSocket) { step = 9; return; }
        auth0 = hostAuth(s, sec, Answer::Ok, 50);
        auto req = readFrames(s, 1, 3000);
        asked1 = req.size() == 1 && req[0].first == 0x40 &&
                 (req[0].second[2] & jl::hostinfo::kViewerCapFrameShown) != 0;
        if (!asked1) { net::closeSocket(s); step = 9; return; }
        sendAllBytes(s, reply(req[0].second));
        c1 = readInput(s, 2, 5000);  // the key, the old process's frame 5
        net::closeSocket(s);              // the host process goes away
        step = 1;
        s = l.accept(8000);
        if (s == net::kInvalidSocket) { step = 9; return; }
        auth1 = hostAuth(s, sec, Answer::Ok, 50);
        req = readFrames(s, 1, 3000);
        asked2 = req.size() == 1 && req[0].first == 0x40 &&
                 (req[0].second[2] & jl::hostinfo::kViewerCapFrameShown) != 0;
        if (asked2) sendAllBytes(s, reply(req[0].second));
        c2 = readInput(s, 2, 5000);  // the key, the new process's frame 5
        step = 2;
        c2after = readInput(s, 1, 700);
        net::closeSocket(s);
        step = 3;
    });
    UiClock ui;
    auto waitLive = [&] {
        return waitFor([&] {
            ui.call([&] { control.pollHostNotice(); control.takeRenegotiated(); return true; });
            const auto rs = control.reconnectStats();
            return rs.live && !rs.connecting;
        }, 8000);
    };
    const auto t = std::chrono::steady_clock::now();
    const auto ms = [&](int n) { return t + std::chrono::milliseconds(n); };
    bool down = false, up = false, s1 = false, s2 = false, s3 = false, s4 = false, s5 = false, s6 = false;
    // No connection yet: the key is queued (sendKey false: not sent at
    // once) and asks for one.
    ui.call([&] { return down = control.sendKey(true, 0x0041); });
    const bool live1 = waitLive();
    const uint64_t g1 = jl::udptag::generation();  // r15: its AUTH's session
    ui.call([&] { return s1 = control.frameShownTick(ms(0), 5, g1); });  // the old process's frame 5
    waitFor([&] { return step >= 1; }, 8000);
    sleepMs(150);  // the close has arrived
    ui.call([&] { control.pollHostNotice(); return true; });
    ui.call([&] { return up = control.sendKey(false, 0x0041); });  // queued: asks for a connection
    const bool live2 = waitLive();
    const uint64_t g2 = jl::udptag::generation();
    // The old frame 5 still on screen: the same id as the new process's
    // frame 5, never told on the new connection.
    ui.call([&] { return s2 = control.frameShownTick(ms(100), 5, g1); });
    ui.call([&] { return s3 = control.frameShownTick(ms(200), 5, g1); });
    // The new process's frame 5 on screen: told, once.
    ui.call([&] { return s4 = control.frameShownTick(ms(300), 5, g2); });
    ui.call([&] { return s5 = control.frameShownTick(ms(400), 5, g2); });
    waitFor([&] { return step >= 2; }, 8000);
    // A frame of the old connection, whatever its id: never.
    ui.call([&] { return s6 = control.frameShownTick(ms(500), 6, g1); });
    host.join();
    const auto rs = control.reconnectStats();
    expect(auth0 && asked1 && live1 && !down && s1 && c1.size() == 2 && isFrame(c1[0], 0x10, Bytes{1, 0, 0x41}) &&
               isFrame(c1[1], 0x28, jl::hostinfo::frameShownPayload(5)),
           name + ": the old process's frame 5 told on the first connection (" + std::to_string(c1.size()) +
               " frames; auth " + std::to_string(auth0) + ", asked " + std::to_string(asked1) + ", live " +
               std::to_string(live1) + ", key sent at once " + std::to_string(down) + ", told " +
               std::to_string(s1) + ")");
    expect(auth1 && asked2 && live2 && !up && g2 > g1,
           name + ": connected again, a new UDP session " + std::to_string(g1) + " -> " + std::to_string(g2) + " (auth " +
               std::to_string(auth1) + ", asked " + std::to_string(asked2) + ", live " + std::to_string(live2) +
               ", key sent at once " + std::to_string(up) + ")");
    expect(!s2 && !s3, name + ": the old frame 5 (the same id) not told on the new connection");
    expect(s4 && !s5 && c2.size() == 2 && isFrame(c2[0], 0x10, Bytes{0, 0, 0x41}) &&
               isFrame(c2[1], 0x28, jl::hostinfo::frameShownPayload(5)),
           name + ": the new frame 5 told once it is on screen, after the key (" + std::to_string(c2.size()) +
               " frames)");
    expect(!s6 && c2after.empty() && rs.framesShown == 2,
           name + ": nothing else (" + std::to_string(rs.framesShown) + " sent)");
    expect(ui.maxMs < kUiBudgetMs, name + ": the UI thread never waits (max " + std::to_string(int(ui.maxMs)) + " ms)");
    control.stop();
    setCurrent(nullptr);
    clearKnownModesForTest();
}

// Review of #106 r15: a video datagram of the old host process is checked
// against the old connection's UDP session, and the reconnect to the new
// process completes before the viewer gives it its stream generation
// (checkVideoDatagram, the viewer's own step, with the reconnect in
// afterCheck). The new process numbers its frames from 1 again and has
// its own frame 5. The old frame 5 on screen is never told on the new
// connection; the new frame 5 is told there once it is on screen. In r13
// the generation was read after the check (the connection live by then),
// so the old frame took the new connection's and was told at once.
void h7bFrameShownCheckRaceTest() {
    const std::string name = "h7b r15 reconnect between the tag check and the generation";
    const Secret sec = h2Secret();
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    control.setRenegotiateOnReconnect("h264", true, false, 25, false);
    const Bytes info = jlh::hostInfoPayload(jlh::kPlatformWindows, 0x6F, 1, "0.4.1-h7b");
    const auto reply = [&](const Bytes& req) {
        return jlh::videoConfigReply(jlh::decideVideoConfig(req.data(), req.size(), 25, 1024, 768), info);
    };
    std::atomic<int> step{0};
    std::atomic<bool> checked{false};
    std::atomic<bool> seen1{false};
    std::vector<std::pair<uint8_t, Bytes>> c1, c2, c2after;
    bool auth0 = false, auth1 = false, asked1 = false, asked2 = false;
    std::thread host([&] {
        Socket s = l.accept(8000);
        if (s == net::kInvalidSocket) { step = 9; return; }
        auth0 = hostAuth(s, sec, Answer::Ok, 50);
        auto req = readFrames(s, 1, 3000);
        asked1 = req.size() == 1 && req[0].first == 0x40 &&
                 (req[0].second[2] & jl::hostinfo::kViewerCapFrameShown) != 0;
        if (!asked1) { net::closeSocket(s); step = 9; return; }
        sendAllBytes(s, reply(req[0].second));
        c1 = readInput(s, 1, 5000);  // the key
        // Open until the viewer has seen this connection live and taken its
        // UDP key, then the host process goes away.
        waitFor([&] { return seen1.load(); }, 8000);
        net::closeSocket(s);
        step = 1;
        s = l.accept(8000);
        if (s == net::kInvalidSocket) { step = 9; return; }
        // The new process answers once the viewer checked the old datagram:
        // its AUTH (the new UDP key) lands between the check and the rest.
        waitFor([&] { return checked.load(); }, 8000);
        auth1 = hostAuth(s, sec, Answer::Ok, 50);
        req = readFrames(s, 1, 3000);
        asked2 = req.size() == 1 && req[0].first == 0x40 &&
                 (req[0].second[2] & jl::hostinfo::kViewerCapFrameShown) != 0;
        if (asked2) sendAllBytes(s, reply(req[0].second));
        c2 = readInput(s, 2, 5000);  // the key, the new process's frame 5
        step = 2;
        c2after = readInput(s, 1, 700);
        net::closeSocket(s);
        step = 3;
    });
    UiClock ui;
    auto waitLive = [&] {
        return waitFor([&] {
            ui.call([&] { control.pollHostNotice(); control.takeRenegotiated(); return true; });
            const auto rs = control.reconnectStats();
            return rs.live && !rs.connecting;
        }, 8000);
    };
    const auto t = std::chrono::steady_clock::now();
    const auto ms = [&](int n) { return t + std::chrono::milliseconds(n); };
    // The receiver as the viewer's: each frame it gives out, with its
    // stream generation (what the decoder and presenter carry to the tick).
    std::vector<std::pair<uint64_t, uint64_t>> frames;
    jl::ReceiverHooks hooks;
    hooks.streamGeneration = [&frames](uint64_t fid, uint64_t gen) { frames.push_back({fid, gen}); };
    jl::VideoReceiver receiver(jl::ReceiverConfig{}, hooks);
    receiver.start();
    jl::udptag::View view;
    // A one-packet key frame, sealed with the h2v key of `s` as the host
    // seals it (empty when `s` is not keyed).
    const auto datagram = [](uint64_t fid, const std::shared_ptr<const jl::udptag::Session>& s) {
        Bytes raw{'M', 'R', '0', '2', 1, 0x03};
        for (int i = 7; i >= 0; --i) raw.push_back(uint8_t(fid >> (8 * i)));
        raw.insert(raw.end(), {0, 0, 0, 1, 0, 8});
        for (uint8_t i = 0; i < 8; ++i) raw.push_back(uint8_t(fid + i));
        Bytes sealed(raw.size() + jl::udptag::kTagBytes);
        const size_t n = s && s->mode == jl::udptag::Mode::Keyed
                             ? s->verifier->seal(raw.data(), raw.size(), sealed.data())
                             : 0;
        sealed.resize(n);
        return sealed;
    };
    // As viewer.cpp onDatagram: the check, then the receiver.
    const auto take = [&](Bytes d, double nowMs, long long gapMs, const std::function<void()>& afterCheck) {
        int n = int(d.size());
        const auto v = jl::checkVideoDatagram(view, receiver, d.data(), n, afterCheck);
        if (v != jl::udptag::Verdict::Ok) return false;
        receiver.onPacket(d.data(), size_t(n), nowMs, gapMs);
        return true;
    };
    bool down = false, up = false, live2 = false, s1 = false, s2 = false, s3 = false, s4 = false;
    ui.call([&] { return down = control.sendKey(true, 0x0041); });  // queued: asks for a connection
    const bool live1 = waitLive();
    const auto session1 = jl::udptag::current();  // connection 1's AUTH: its UDP key
    seen1 = true;
    // The old process's frame 5, sent just before it went away.
    const Bytes oldFive = datagram(5, session1);
    waitFor([&] { return step >= 1; }, 8000);
    sleepMs(150);  // the close has arrived
    ui.call([&] { control.pollHostNotice(); return true; });
    ui.call([&] { return up = control.sendKey(false, 0x0041); });  // queued: asks for a connection
    // The old frame 5 arrives now: checked against connection 1's session,
    // and the new connection is live before the viewer goes on with it.
    const bool tookOld = take(oldFive, 100, 0, [&] {
        checked = true;
        live2 = waitLive();
    });
    const auto session2 = jl::udptag::current();  // connection 2's AUTH
    const uint64_t oldGen = frames.size() == 1 && frames[0].first == 5 ? frames[0].second : 0;
    // The old frame 5 on screen, the new process's frame 5 not yet: nothing
    // told on the new connection.
    ui.call([&] { return s1 = control.frameShownTick(ms(0), 5, oldGen); });
    ui.call([&] { return s2 = control.frameShownTick(ms(100), 5, oldGen); });
    // The new process's frames 1 to 5; its frame 5 on screen: told, once.
    bool tookNew = true;
    for (uint64_t f = 1; f <= 5; ++f)
        tookNew = take(datagram(f, session2), 400.0 + 20.0 * double(f), f == 1 ? 300 : 20, {}) && tookNew;
    const uint64_t newGen = frames.size() == 6 && frames[5].first == 5 ? frames[5].second : 0;
    ui.call([&] { return s3 = control.frameShownTick(ms(200), 5, newGen); });
    ui.call([&] { return s4 = control.frameShownTick(ms(300), 5, newGen); });
    waitFor([&] { return step >= 2; }, 8000);
    host.join();
    const auto rs = control.reconnectStats();
    expect(auth0 && asked1 && live1 && !down && c1.size() == 1 && isFrame(c1[0], 0x10, Bytes{1, 0, 0x41}) &&
               session1 && session1->mode == jl::udptag::Mode::Keyed && !oldFive.empty(),
           name + ": connected, the UDP key published (" + std::to_string(c1.size()) + " frames; auth " +
               std::to_string(auth0) + ", asked " + std::to_string(asked1) + ", live " + std::to_string(live1) + ")");
    expect(auth1 && asked2 && live2 && !up && session1 && session2 && session2->mode == jl::udptag::Mode::Keyed &&
               session2->generation > session1->generation,
           name + ": connected again, a new UDP key (auth " + std::to_string(auth1) + ", asked " +
               std::to_string(asked2) + ", live " + std::to_string(live2) + ", key sent at once " +
               std::to_string(up) + ")");
    expect(tookOld && tookNew && frames.size() == 6,
           name + ": the old frame 5 and the new frames 1 to 5 taken (" + std::to_string(frames.size()) + ")");
    expect(oldGen != newGen, name + ": the old frame 5 keeps the session it was checked against (old " +
                                 std::to_string(oldGen) + ", new " + std::to_string(newGen) + ")");
    expect(!s1 && !s2, name + ": the old frame 5 (the same id) not told on the new connection");
    expect(s3 && !s4 && c2.size() == 2 && isFrame(c2[0], 0x10, Bytes{0, 0, 0x41}) &&
               isFrame(c2[1], 0x28, jl::hostinfo::frameShownPayload(5)),
           name + ": the new frame 5 told once it is on screen, after the key (" + std::to_string(c2.size()) +
               " frames)");
    expect(c2after.empty() && rs.framesShown == 1,
           name + ": nothing else (" + std::to_string(rs.framesShown) + " sent)");
    control.stop();
    setCurrent(nullptr);
    clearKnownModesForTest();
}

// A live click to a Mac host (no POINTER_SYNC) goes behind its 0x24
// position. What that costs, on loopback, against the old wire (the button
// alone): two live channels to one fake Mac host, one with the pointer
// noted (0x24 + button, 22 bytes) and one never noted (the button alone, 10
// bytes, what a Mac host got before). Clicks alternate between them, in
// alternating order, one at a time; each is timed from the UI call to the
// host reading the button frame, and the UI call on its own. Both go out in
// one send call. Numbers are printed for the record; the check only fails
// on a gap far beyond loopback noise.
struct ClickReader {
    Socket s = net::kInvalidSocket;
    std::vector<int64_t> atNs;           // when the host read each button frame
    std::atomic<size_t> buttons{0};
    std::atomic<size_t> positions{0};
    std::atomic<bool> failed{false};
    Bytes lastPos;
};

int64_t steadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

void readClicks(ClickReader& r, size_t want) {
    while (r.buttons.load(std::memory_order_relaxed) < want) {
        uint8_t type = 0;
        Bytes p;
        if (recvFrame(r.s, Clock::now() + std::chrono::seconds(5), type, p) != Io::Ok) {
            r.failed = true;
            return;
        }
        const int64_t now = steadyNs();
        if (type == 0x24) {
            r.lastPos = p;
            r.positions.fetch_add(1, std::memory_order_relaxed);
        } else if (type == 0x21) {
            const size_t i = r.buttons.load(std::memory_order_relaxed);
            if (i < r.atNs.size()) r.atNs[i] = now;
            r.buttons.store(i + 1, std::memory_order_release);
        }
    }
}

double percentileUs(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t i = std::min(v.size() - 1, size_t(p * double(v.size())));
    return v[i];
}

void macClickWireBench() {
    const Secret sec = h2Secret();
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    constexpr size_t kWarm = 200, kRuns = 2000, kTotal = kWarm + kRuns;
    ControlChannel withPos("127.0.0.1", "127.0.0.1", l.port);  // the pointer noted: 0x24 + button
    ControlChannel alone("127.0.0.1", "127.0.0.1", l.port);    // never noted: the button alone
    ClickReader rPos, rAlone;
    rPos.atNs.assign(kTotal, 0);
    rAlone.atNs.assign(kTotal, 0);
    bool authed[2] = {false, false};
    // Connects one channel (a key starts it, as in the other tests) and
    // reads its key frames, so only clicks follow on that socket.
    auto bringUp = [&](ControlChannel& c, ClickReader& r, int i) {
        c.setIoTimeoutMs(100);
        c.setBackgroundReconnect(true);
        std::thread host([&] {
            r.s = l.accept(8000);
            if (r.s == net::kInvalidSocket) return;
            authed[i] = hostAuth(r.s, sec, Answer::Ok, 20);
            if (authed[i]) authed[i] = readFrames(r.s, 2, 3000).size() == 2;
        });
        c.sendKey(true, 0x0050);
        c.sendKey(false, 0x0050);
        host.join();
        waitFor([&] { const auto rs = c.reconnectStats(); return rs.live && !rs.connecting; }, 3000);
    };
    bringUp(withPos, rPos, 0);
    bringUp(alone, rAlone, 1);
    withPos.notePointer(0x4000, 0x8000);
    std::thread readPos([&] { if (authed[0]) readClicks(rPos, kTotal); });
    std::thread readAlone([&] { if (authed[1]) readClicks(rAlone, kTotal); });
    std::vector<double> latPos, latAlone, uiPos, uiAlone;
    bool timedOut = false;
    auto click = [&](ControlChannel& c, ClickReader& r, size_t i, std::vector<double>& lat, std::vector<double>& ui) {
        const int64_t t0 = steadyNs();
        c.sendMouseButton(0, i % 2 == 0);
        const int64_t tCall = steadyNs();
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        while (r.buttons.load(std::memory_order_acquire) <= i) {
            if (r.failed || Clock::now() > deadline) { timedOut = true; return; }
            std::this_thread::yield();
        }
        if (i < kWarm) return;
        lat.push_back(double(r.atNs[i] - t0) / 1000.0);
        ui.push_back(double(tCall - t0) / 1000.0);
    };
    if (authed[0] && authed[1]) {
        for (size_t i = 0; i < kTotal && !timedOut; ++i) {
            if (i % 2 == 0) { click(withPos, rPos, i, latPos, uiPos); click(alone, rAlone, i, latAlone, uiAlone); }
            else { click(alone, rAlone, i, latAlone, uiAlone); click(withPos, rPos, i, latPos, uiPos); }
        }
    }
    net::shutdownBoth(rPos.s);
    net::shutdownBoth(rAlone.s);
    readPos.join();
    readAlone.join();
    const bool complete = !timedOut && latPos.size() == kRuns && latAlone.size() == kRuns;
    expect(authed[0] && authed[1] && complete,
           "mac click bench: " + std::to_string(kRuns) + " timed clicks on each channel (after " + std::to_string(kWarm) +
               " warm-up)");
    expect(rPos.positions.load() == kTotal && rPos.lastPos == Bytes{0x40, 0x00, 0x80, 0x00} &&
               rAlone.positions.load() == 0,
           "mac click bench: each live click went behind its 0x24 (" + std::to_string(rPos.positions.load()) +
               "), the old wire had none (" + std::to_string(rAlone.positions.load()) + ")");
    const double p50a = percentileUs(latAlone, 0.50), p95a = percentileUs(latAlone, 0.95), p99a = percentileUs(latAlone, 0.99);
    const double p50p = percentileUs(latPos, 0.50), p95p = percentileUs(latPos, 0.95), p99p = percentileUs(latPos, 0.99);
    const double u50a = percentileUs(uiAlone, 0.50), u99a = percentileUs(uiAlone, 0.99);
    const double u50p = percentileUs(uiPos, 0.50), u99p = percentileUs(uiPos, 0.99);
    std::printf("BENCH mac click wire: button alone (10 B/frame): UI call to host read p50 %.1f us, p95 %.1f us, "
                "p99 %.1f us; UI call p50 %.1f us, p99 %.1f us\n", p50a, p95a, p99a, u50a, u99a);
    std::printf("BENCH mac click wire: 0x24 + button (22 B/frame): UI call to host read p50 %.1f us, p95 %.1f us, "
                "p99 %.1f us; UI call p50 %.1f us, p99 %.1f us\n", p50p, p95p, p99p, u50p, u99p);
    std::printf("BENCH mac click wire: difference p50 %+.1f us, p95 %+.1f us, p99 %+.1f us; UI call p50 %+.1f us "
                "(%zu clicks each, interleaved)\n", p50p - p50a, p95p - p95a, p99p - p99a, u50p - u50a, kRuns);
    expect(complete && p50p - p50a < 100.0 && u50p - u50a < 50.0,
           "mac click bench: the 0x24 adds well under 100 us at the median (" + std::to_string(p50p - p50a) +
               " us; UI call " + std::to_string(u50p - u50a) + " us)");
    withPos.stop();
    alone.stop();
    net::closeSocket(rPos.s);
    net::closeSocket(rAlone.s);
    setCurrent(nullptr);
    clearKnownModesForTest();
}

// #115 review, item 2: a Mac host scrolls where its cursor is, and the
// pointer reaches it by UDP through its control relay. r2 (item 1): every
// scroll notch to a Mac host goes behind the 0x24 of the position the
// viewer last noted, live or queued: the host pins only the message right
// behind a 0x24, and between two notches a late relayed move or the Mac's
// own mouse can move its cursor. A move between two notches (by UDP or by
// TCP) gives the next notch the new position. A host with POINTER_SYNC
// (Windows) gets the scroll alone, live or queued, as before.
void macScrollPositionTest() {
    const Secret sec = h2Secret();
    Listener l;
    std::atomic<int> terminals{0};
    std::atomic<int> lastOutcome{-1};
    auto client = makeClient(terminals, lastOutcome);
    setCurrent(client);
    ControlChannel control("127.0.0.1", "127.0.0.1", l.port);
    control.setIoTimeoutMs(100);
    control.setBackgroundReconnect(true);
    std::atomic<int> step{0};
    std::vector<std::pair<uint8_t, Bytes>> f0, f1, f2, f3, f3more;
    bool auth[3] = {false, false, false};
    std::thread host([&] {
        Socket s = l.accept(8000);
        if (s == net::kInvalidSocket) return;
        auth[0] = hostAuth(s, sec, Answer::Ok, 20);
        f0 = readFrames(s, 2, 3000);
        step = 1;
        f1 = readFrames(s, 19, 5000);
        net::closeSocket(s);
        step = 2;
        s = l.accept(8000);
        if (s == net::kInvalidSocket) return;
        auth[1] = hostAuth(s, sec, Answer::Ok, 20);
        f2 = readFrames(s, 4, 5000);
        net::closeSocket(s);
        step = 3;
        s = l.accept(8000);
        if (s == net::kInvalidSocket) return;
        auth[2] = hostAuth(s, sec, Answer::Ok, 20);
        f3 = readFrames(s, 1, 5000);
        f3more = readFrames(s, 1, 300);
        net::closeSocket(s);
        step = 4;
    });
    UiClock ui;
    ui.call([&] { control.sendKey(true, 0x0050); return control.sendKey(false, 0x0050); });
    waitFor([&] { return step >= 1; }, 8000);
    waitFor([&] { const auto rs = control.reconnectStats(); return rs.live && !rs.connecting; }, 3000);
    // Live, a Mac host (no POINTER_SYNC).
    ui.call([&] { control.notePointerUdp(0x4000, 0x8000, 1, kUdpPort); return control.sendScroll(0, 120); });  // A
    ui.call([&] { return control.sendScroll(0, 120); });                                                       // B
    // C: a UDP move between two notches.
    ui.call([&] { control.notePointerUdp(0x5000, 0x6000, 2, kUdpPort); return control.sendScroll(0, -120); });
    ui.call([&] { return control.sendMouseButton(0, true); });                                                 // D
    ui.call([&] { return control.sendScroll(3, 0); });
    ui.call([&] { return control.sendMouseButton(0, false); });
    control.setPointerSync(true);                                                                              // F
    ui.call([&] { control.notePointer(0x7000, 0x7000); return control.sendScroll(0, 120); });
    control.setPointerSync(false);
    // G: TCP moves (no UDP input), one before a notch and one between two.
    ui.call([&] { control.notePointer(0x1000, 0x2000); return control.sendMouseMoveNormalized(0x1000, 0x2000); });
    ui.call([&] { return control.sendScroll(0, 120); });
    ui.call([&] { control.notePointer(0x3000, 0x7000); return control.sendMouseMoveNormalized(0x3000, 0x7000); });
    ui.call([&] { return control.sendScroll(0, 120); });
    waitFor([&] { return step >= 2; }, 8000);
    sleepMs(150);  // the close has arrived
    // H: queued while the connection is down, flushed on the next one.
    ui.call([&] { control.notePointerUdp(0x6000, 0x3000, 4, kUdpPort); return control.sendScroll(0, 120); });
    waitFor([&] { const auto rs = control.reconnectStats(); return rs.live && !rs.connecting && rs.reconnects >= 2; },
            8000);
    ui.call([&] { return control.sendScroll(0, 120); });  // I: a new connection gets the position again
    waitFor([&] { return step >= 3; }, 8000);
    sleepMs(150);
    control.setPointerSync(true);  // J: a Windows host, queued
    ui.call([&] { control.notePointer(0x2000, 0x2000); return control.sendScroll(0, 120); });
    waitFor([&] { return step >= 4; }, 8000);
    host.join();
    const Bytes p1 = be16x2(0x4000, 0x8000), p2 = be16x2(0x5000, 0x6000), p3 = be16x2(0x1000, 0x2000),
                p4 = be16x2(0x6000, 0x3000), p5 = be16x2(0x3000, 0x7000);
    const Bytes up120{0, 0, 0, 120}, down120{0, 0, 0xff, 0x88}, right3{0, 3, 0, 0};
    const auto& f = f1;
    expect(auth[0] && f0.size() == 2 && f.size() == 19, "mac scroll: live frames read (" + std::to_string(f.size()) + ")");
    if (f.size() == 19) {
        expect(isFrame(f[0], 0x24, p1) && isFrame(f[1], 0x22, up120),
               "mac scroll: the first scroll goes behind the pointer position it was made at");
        expect(isFrame(f[2], 0x24, p1) && isFrame(f[3], 0x22, up120),
               "mac scroll: the next notch in the same place carries its position again");
        expect(isFrame(f[4], 0x24, p2) && isFrame(f[5], 0x22, down120),
               "mac scroll: a UDP move between two notches: the second notch carries the new position");
        expect(isFrame(f[6], 0x24, p2) && isFrame(f[7], 0x21, Bytes{0, 1}) && isFrame(f[8], 0x24, p2) &&
                   isFrame(f[9], 0x22, right3) && isFrame(f[10], 0x24, p2) && isFrame(f[11], 0x21, Bytes{0, 0}),
               "mac scroll: a scroll right after a positioned click carries its position too");
        expect(isFrame(f[12], 0x22, up120), "mac scroll: with POINTER_SYNC (a Windows host) the scroll goes alone");
        expect(isFrame(f[13], 0x24, p3) && isFrame(f[14], 0x24, p3) && isFrame(f[15], 0x22, up120),
               "mac scroll: after a TCP move the notch still carries its position");
        expect(isFrame(f[16], 0x24, p5) && isFrame(f[17], 0x24, p5) && isFrame(f[18], 0x22, up120),
               "mac scroll: a TCP move between two notches: the second notch carries the new position");
        int bare = 0;
        for (size_t i = 0; i < f.size(); ++i)
            if (f[i].first == 0x22 && i != 12 && !(i > 0 && f[i - 1].first == 0x24)) ++bare;
        expect(bare == 0, "mac scroll: no notch to the Mac host goes without a 0x24 right in front (" +
                              std::to_string(bare) + " bare)");
    }
    expect(auth[1] && f2.size() == 4 && isFrame(f2[0], 0x24, p4) && isFrame(f2[1], 0x22, up120) &&
               isFrame(f2[2], 0x24, p4) && isFrame(f2[3], 0x22, up120),
           "mac scroll: a queued scroll keeps the position it was made at; the next live one on the new connection "
           "carries it again (" + std::to_string(f2.size()) + " frames)");
    expect(auth[2] && f3.size() == 1 && isFrame(f3[0], 0x22, up120) && f3more.empty(),
           "mac scroll: a scroll queued for a host with POINTER_SYNC goes alone at the flush (" +
               std::to_string(f3.size() + f3more.size()) + " frames)");
    expect(ui.maxMs < kUiBudgetMs, "mac scroll: the UI thread never waits (max " + std::to_string(int(ui.maxMs)) + " ms)");
    control.stop();
    setCurrent(nullptr);
    clearKnownModesForTest();
}

// The viewer window before its first picture (wait_status.hpp).
void waitStatusTests() {
    using jl::viewer::WaitStatus;
    using jl::viewer::waitStatusFor;
    using jl::viewer::waitStatusName;
    expect(waitStatusFor(0, false, false, 0) == WaitStatus::connecting, "wait: connecting at first");
    expect(waitStatusFor(0, false, false, 4999) == WaitStatus::connecting, "wait: connecting up to 5 s");
    expect(waitStatusFor(0, false, false, 5000) == WaitStatus::unreachable, "wait: unreachable after 5 s");
    expect(waitStatusFor(0, false, true, 0) == WaitStatus::unreachable, "wait: start-up failed is unreachable at once");
    expect(waitStatusFor(0, true, true, 60000) == WaitStatus::waiting_picture, "wait: control back, no picture yet");
    expect(waitStatusFor(0, true, false, 0) == WaitStatus::waiting_picture, "wait: control up, no picture yet");
    expect(waitStatusFor(1, false, true, 60000) == WaitStatus::none, "wait: none once a picture was shown");
    expect(waitStatusFor(1, true, false, 0) == WaitStatus::none, "wait: none with control and a picture");
    expect(std::string(waitStatusName(WaitStatus::unreachable)) == "unreachable" &&
               std::string(waitStatusName(WaitStatus::waiting_picture)) == "waiting_picture" &&
               std::string(waitStatusName(WaitStatus::connecting)) == "connecting" &&
               std::string(waitStatusName(WaitStatus::none)) == "none",
           "wait: names");
}

int main() {
    net::startup();
    waitStatusTests();
    reconnectTests();
    stopTests();
    staleInputTests();
    r4InputTests();
    r5Tests();
    r6Tests();
    r7Tests();
    r8Tests();
    r9Tests();
    prcR2Tests();
    prcR3Tests();
    prcR4Tests();
    prcR4ReadOnlyTests();
    prcR5Tests();
    prcR9Tests();
    prcR14RetryCapTests();
    prcR15LostOkTest();
    h2OldViewerReconnectTest();
    h2HostInfoTest();
    h2InteractiveTest();
    h2ReviewR2Test();
    h2R9LivenessTest();
    h2R9PointerBindTest();
    h2R9MacUnchangedTest();
    h2R10StartupPingTest();
    h7bFrameShownTest();
    h7bFrameShownGenerationTest();
    h7bFrameShownCheckRaceTest();
    macClickWireBench();
    macScrollPositionTest();
    net::cleanup();
    std::printf("%d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
