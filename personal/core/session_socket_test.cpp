// The transport of the viewer's clipboard and file sessions
// (session_socket.hpp), the socket calls the control channel makes through
// net_compat.hpp, and the SHA-256 a file upload is hashed with
// (crypto_compat.hpp). Loopback only; the same on Windows and macOS.
//
// connectBound: bound to the local (tailnet) address, a short non-blocking
// connect, then blocking I/O with a send/receive timeout. A bad or foreign
// local address, a bad remote address or a closed port gives no socket.
// MRC1 framing: 'M' 'R' 'C' '1' 1 type len_hi len_lo, then the payload; a
// payload over the caller's limit is neither sent nor read.
// On macOS (POSIX) a signal during a wait does not end it early: the wait
// goes on until its socket is ready or its own time is up.

#include "session_socket.hpp"
#include "crypto_compat.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#endif

namespace {

namespace net = jl::net;
namespace session = jl::session;
using Socket = net::Socket;
using Clock = std::chrono::steady_clock;

int gPass = 0;
int gFail = 0;

void expect(bool cond, const std::string& what) {
    if (cond) { ++gPass; std::printf("PASS %s\n", what.c_str()); }
    else { ++gFail; std::printf("FAIL %s\n", what.c_str()); }
}

double msSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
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
    ~Listener() { close(); }
    void close() {
        net::closeSocket(ls);
        ls = net::kInvalidSocket;
    }
    Socket accept(int timeoutMs) {
        if (net::waitReadableMs(ls, timeoutMs) != net::Wait::Ready) return net::kInvalidSocket;
        Socket s = ::accept(ls, nullptr, nullptr);
        if (s != net::kInvalidSocket) net::noSigPipe(s);
        return s;
    }
};

// A connected pair: c from connectBound, a the host side.
struct Pair {
    Listener l;
    Socket c = net::kInvalidSocket;
    Socket a = net::kInvalidSocket;
    explicit Pair(uint32_t ioTimeoutMs = 2000) {
        c = session::connectBound("127.0.0.1", "127.0.0.1", l.port, ioTimeoutMs, 250);
        if (c != net::kInvalidSocket) a = l.accept(2000);
    }
    ~Pair() {
        session::closeBoth(c);
        session::closeBoth(a);
    }
    bool ok() const { return c != net::kInvalidSocket && a != net::kInvalidSocket; }
};

std::vector<uint8_t> bytes(const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); }

void connectTests() {
    {
        Pair p(500);
        expect(p.ok(), "connectBound: a listening loopback port connects, the host side accepts it");
        sockaddr_in la{};
        net::SockLen n = sizeof(la);
        getsockname(p.c, reinterpret_cast<sockaddr*>(&la), &n);
        expect(la.sin_addr.s_addr == htonl(INADDR_LOOPBACK), "  bound to the local address");
        int nd = 0;
        net::SockLen ndLen = sizeof(nd);
        getsockopt(p.c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<char*>(&nd), &ndLen);
        expect(nd != 0, "  TCP_NODELAY on");
        uint8_t b = 0;
        const auto t0 = Clock::now();
        const bool got = session::recvExact(p.c, &b, 1);
        const double ms = msSince(t0);
        expect(!got && ms >= 300 && ms < 3000,
               "  blocking again; the receive timeout (500 ms) ends a silent read (" + std::to_string(int(ms)) + " ms)");
    }
    Listener l;
    expect(session::connectBound("not-an-ip", "127.0.0.1", l.port, 500, 250) == net::kInvalidSocket,
           "connectBound: a bad local address gives no socket");
    expect(session::connectBound("127.0.0.1", "not-an-ip", l.port, 500, 250) == net::kInvalidSocket,
           "connectBound: a bad remote address gives no socket");
    // 192.0.2.1 (TEST-NET-1) is on no interface here: bind fails, as when
    // the tailnet address went away.
    expect(session::connectBound("192.0.2.1", "127.0.0.1", l.port, 500, 250) == net::kInvalidSocket,
           "connectBound: a local address this machine does not have gives no socket");
    uint16_t closedPort = 0;
    {
        Listener gone;
        closedPort = gone.port;
    }
    const auto t0 = Clock::now();
    Socket refused = session::connectBound("127.0.0.1", "127.0.0.1", closedPort, 500, 250);
    const double ms = msSince(t0);
    expect(refused == net::kInvalidSocket && ms < 1500,
           "connectBound: a closed port gives no socket within the connect timeout (" + std::to_string(int(ms)) + " ms)");
    session::closeBoth(refused);
}

void framingTests() {
    Pair p;
    expect(p.ok(), "framing: connected");
    if (!p.ok()) return;

    const std::string abc = "abc";
    expect(session::sendPacket(p.c, 0x31, reinterpret_cast<const uint8_t*>(abc.data()), abc.size(), 0xffff),
           "sendPacket: sent");
    uint8_t wire[11]{};
    expect(session::recvExact(p.a, wire, sizeof(wire)), "  the host reads header and payload");
    const uint8_t want[11] = {'M', 'R', 'C', '1', 1, 0x31, 0, 3, 'a', 'b', 'c'};
    expect(std::memcmp(wire, want, sizeof(want)) == 0, "  MRC1 1 type len_hi len_lo, then the payload");

    expect(session::sendPacket(p.a, 0x30, nullptr, 0, 0xffff), "sendPacket: an empty payload");
    uint8_t type = 0;
    std::string text = "stale";
    expect(session::recvPacket(p.c, type, text, 60 * 1024) && type == 0x30 && text.empty(),
           "recvPacket: an empty payload arrives as type and no bytes");

    std::vector<uint8_t> big(0xffff);
    for (size_t i = 0; i < big.size(); ++i) big[i] = uint8_t(i * 31 + 7);
    std::thread sender([&] { session::sendPacket(p.a, 0x41, big.data(), big.size(), 0xffff); });
    std::vector<uint8_t> got;
    const bool bigOk = session::recvPacket(p.c, type, got, 0xffff);
    sender.join();
    expect(bigOk && type == 0x41 && got == big, "recvPacket: 65535 bytes, the frame maximum, arrive whole");

    expect(!session::sendPacket(p.c, 0x31, big.data(), 1001, 1000), "sendPacket: over the caller's limit is refused");
    expect(net::waitReadableMs(p.a, 150) == net::Wait::Timeout, "  and nothing went out");
    std::vector<uint8_t> tooBig(0x10000);
    expect(!session::sendPacket(p.c, 0x31, tooBig.data(), tooBig.size(), 0x10000),
           "sendPacket: over 65535 bytes is refused whatever the limit (the length field is 16 bits)");
    expect(net::waitReadableMs(p.a, 150) == net::Wait::Timeout, "  and nothing went out");

    const auto rawThenRecv = [&](std::vector<uint8_t> raw, size_t limit) {
        if (!session::sendAll(p.a, raw.data(), raw.size())) return true;
        uint8_t t = 0;
        std::vector<uint8_t> pl;
        return session::recvPacket(p.c, t, pl, limit);
    };
    expect(!rawThenRecv({'M', 'R', 'C', '2', 1, 0x31, 0, 0}, 0xffff), "recvPacket: wrong magic is refused");
    {
        Pair q;
        const std::vector<uint8_t> raw{'M', 'R', 'C', '1', 2, 0x31, 0, 0};
        session::sendAll(q.a, raw.data(), raw.size());
        uint8_t t = 0;
        std::vector<uint8_t> pl;
        expect(q.ok() && !session::recvPacket(q.c, t, pl, 0xffff), "recvPacket: version 2 is refused");
    }
    // Header and the whole payload, filled with 0x5a.
    const auto frame = [](size_t len) {
        std::vector<uint8_t> f{'M', 'R', 'C', '1', 1, 0x31, uint8_t(len >> 8), uint8_t(len & 0xff)};
        f.resize(8 + len, 0x5a);
        return f;
    };
    {
        Pair q;
        net::setSendTimeoutMs(q.a, 3000);
        const auto raw = frame(60 * 1024);
        std::thread sender([&] { session::sendAll(q.a, raw.data(), raw.size()); });
        uint8_t t = 0;
        std::string pl;
        const bool ok = session::recvPacket(q.c, t, pl, 60 * 1024);
        sender.join();
        expect(q.ok() && ok && t == 0x31 && pl == std::string(60 * 1024, '\x5a'),
               "recvPacket: a payload of exactly the limit is read whole");
    }
    {
        // The whole frame is there before recvPacket runs, so only the
        // length check can refuse it; without it the read would succeed.
        Pair q;
        net::setSendTimeoutMs(q.a, 3000);
        const auto raw = frame(60 * 1024 + 1);
        bool sent = false;
        std::thread sender([&] { sent = session::sendAll(q.a, raw.data(), raw.size()); });
        sender.join();
        expect(q.ok() && sent, "recvPacket: the whole frame, the limit + 1 byte, went out");
        uint8_t t = 0;
        std::string pl;
        const auto t0 = Clock::now();
        const bool ok = session::recvPacket(q.c, t, pl, 60 * 1024);
        const double ms = msSince(t0);
        expect(!ok && ms < 1000, "recvPacket: a length over the limit is refused at once (" + std::to_string(int(ms)) + " ms)");
        uint8_t first = 0;
        expect(net::waitReadableMs(q.c, 1000) == net::Wait::Ready && net::peekSome(q.c, &first, 1) == 1 && first == 0x5a,
               "  from the header: the payload is left unread");
    }

    Pair r;
    expect(r.ok(), "closeBoth: connected");
    session::closeBoth(r.c);
    expect(r.c == net::kInvalidSocket, "closeBoth: the socket is marked closed");
    uint8_t b = 0;
    expect(!session::recvExact(r.a, &b, 1), "  the host sees the close");
    session::closeBoth(r.c);  // again: nothing
}

void netTests() {
    Pair p;
    expect(p.ok(), "net: connected");
    if (!p.ok()) return;
    expect(net::setNonBlocking(p.a, true), "setNonBlocking: on");
    uint8_t buf[4]{};
    const long r = net::recvSome(p.a, buf, sizeof(buf));
    expect(r < 0 && net::lastWouldBlock(), "  a recv with nothing there would block");
    expect(net::setNonBlocking(p.a, false), "setNonBlocking: off");
    expect(net::waitWritableMs(p.c, 100) == net::Wait::Ready, "waitWritableMs: a connected socket is writable");
    expect(net::socketError(p.c) == 0, "socketError: none on a good socket");
    expect(net::setNoDelay(p.a), "setNoDelay");
    expect(net::setRecvTimeoutMs(p.a, 300) && net::setSendTimeoutMs(p.a, 300), "setRecvTimeoutMs, setSendTimeoutMs");
    const auto t0 = Clock::now();
    const long timedOut = net::recvSome(p.a, buf, 1);
    const double ms = msSince(t0);
    expect(timedOut < 0 && ms >= 150 && ms < 3000, "  a silent recv ends after the timeout (" + std::to_string(int(ms)) + " ms)");

    const uint8_t xy[2] = {'x', 'y'};
    expect(net::sendSome(p.c, xy, 2) == 2, "sendSome");
    net::waitReadableMs(p.a, 1000);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    expect(net::peekSome(p.a, buf, 2) == 2 && buf[0] == 'x' && buf[1] == 'y', "peekSome: sees the bytes");
    std::memset(buf, 0, sizeof(buf));
    expect(net::recvSome(p.a, buf, 2) == 2 && buf[0] == 'x' && buf[1] == 'y', "  and leaves them to read");

    net::shutdownBoth(p.c);
    expect(net::waitReadableMs(p.a, 1000) == net::Wait::Ready && net::recvSome(p.a, buf, 1) == 0,
           "shutdownBoth: the peer reads the close");

    // waitConnectMs: a non-blocking connect to a listener is Ready.
    Listener l;
    Socket s = net::tcpSocket();
    net::setNonBlocking(s, true);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(l.port);
    const int rc = connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    expect(rc == 0 || net::connectPending(), "connectPending: a non-blocking connect is under way");
    expect(rc == 0 || (net::waitConnectMs(s, 1000) == net::Wait::Ready && net::socketError(s) == 0),
           "waitConnectMs: Ready, and no socket error");
    net::closeSocket(s);
}

#ifndef _WIN32
// A signal while a wait is under way (POSIX): poll() then fails with EINTR.
// The wait goes on for what is left of its own time; it does not come back
// as a timeout early. Another thread sends SIGUSR1 to the waiting thread at
// 100 ms and, for the Ready cases, makes the socket ready at 400 ms.
std::atomic<int> gSignals{0};

void onSignal(int) { gSignals.fetch_add(1); }

// A connected pair whose sending side cannot send: small fixed buffers (no
// auto-sizing), the sender non-blocking and filled until it would block,
// the receiver not reading.
struct FullPair {
    Socket ls = net::kInvalidSocket;
    Socket c = net::kInvalidSocket;
    Socket a = net::kInvalidSocket;
    FullPair() {
        const int small = 16 * 1024;
        ls = net::tcpSocket();
        setsockopt(ls, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        listen(ls, 1);
        net::SockLen n = sizeof(addr);
        getsockname(ls, reinterpret_cast<sockaddr*>(&addr), &n);
        c = net::tcpSocket();
        setsockopt(c, SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
        if (connect(c, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return;
        a = ::accept(ls, nullptr, nullptr);
        if (a == net::kInvalidSocket) return;
        net::noSigPipe(a);
        net::setNonBlocking(c, true);
        net::setNonBlocking(a, true);
        std::vector<uint8_t> chunk(64 * 1024, 0x5a);
        // Up to 1 s for the buffers to fill: the stack moves data on as it fills.
        const auto until = Clock::now() + std::chrono::seconds(1);
        bool blocked = false;
        while (Clock::now() < until) {
            const long r = net::sendSome(c, chunk.data(), chunk.size());
            if (r > 0) continue;
            if (r < 0 && net::lastWouldBlock()) {
                blocked = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                if (net::waitWritableMs(c, 0) == net::Wait::Timeout) break;
                continue;
            }
            blocked = false;
            break;
        }
        full = blocked && net::waitWritableMs(c, 0) == net::Wait::Timeout;
    }
    ~FullPair() {
        net::closeSocket(c);
        net::closeSocket(a);
        net::closeSocket(ls);
    }
    // Reads what the receiver has until stop is set, so the sender has room.
    void drainUntil(const std::atomic<bool>& stop) {
        std::vector<uint8_t> buf(64 * 1024);
        while (!stop) {
            if (net::recvSome(a, buf.data(), buf.size()) <= 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    bool full = false;
};

// Runs wait() (up to 1200 ms) on this thread; at 100 ms SIGUSR1 interrupts
// it, at 400 ms ready() runs on the helper thread (if given). Returns what
// the wait returned, how long it took and how many signals it saw.
struct Interrupted {
    net::Wait w = net::Wait::Error;
    double ms = 0;
    int signals = 0;
};

template <typename WaitFn>
Interrupted interruptedWait(WaitFn wait, const std::function<void()>& ready) {
    const pthread_t self = pthread_self();
    const int before = gSignals.load();
    std::thread helper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        pthread_kill(self, SIGUSR1);
        if (!ready) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        ready();
    });
    const auto t0 = Clock::now();
    Interrupted r;
    r.w = wait();
    r.ms = msSince(t0);
    helper.join();
    r.signals = gSignals.load() - before;
    return r;
}

void eintrTests() {
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // no SA_RESTART; poll() is not restarted either way
    struct sigaction old{};
    sigaction(SIGUSR1, &sa, &old);

    {
        FullPair f;
        expect(f.full, "EINTR: a sender with a full send buffer is not writable");
        const auto r = interruptedWait([&] { return net::waitConnectMs(f.c, 1200); }, nullptr);
        expect(r.signals == 1 && r.w == net::Wait::Timeout && r.ms >= 1100 && r.ms < 3000,
               "waitConnectMs: a signal at 100 ms, never ready: Timeout only after the full 1200 ms (" +
                   std::to_string(int(r.ms)) + " ms, signals " + std::to_string(r.signals) + ")");
    }
    {
        FullPair f;
        std::atomic<bool> stop{false};
        std::thread drain;
        const auto r = interruptedWait([&] { return net::waitConnectMs(f.c, 1200); },
                                       [&] { drain = std::thread([&] { f.drainUntil(stop); }); });
        stop = true;
        if (drain.joinable()) drain.join();
        expect(f.full && r.signals == 1 && r.w == net::Wait::Ready && r.ms >= 300 && r.ms < 1200,
               "waitConnectMs: a signal at 100 ms, ready at 400 ms: Ready (" + std::to_string(int(r.ms)) + " ms)");
    }
    {
        FullPair f;
        std::atomic<bool> stop{false};
        std::thread drain;
        const auto r = interruptedWait([&] { return net::waitWritableMs(f.c, 1200); },
                                       [&] { drain = std::thread([&] { f.drainUntil(stop); }); });
        stop = true;
        if (drain.joinable()) drain.join();
        expect(f.full && r.signals == 1 && r.w == net::Wait::Ready && r.ms >= 300 && r.ms < 1200,
               "waitWritableMs: a signal at 100 ms, writable at 400 ms: Ready (" + std::to_string(int(r.ms)) + " ms)");
    }
    {
        Pair p;
        const uint8_t one = 1;
        const auto r = interruptedWait([&] { return net::waitReadableMs(p.c, 1200); },
                                       [&] { net::sendSome(p.a, &one, 1); });
        expect(p.ok() && r.signals == 1 && r.w == net::Wait::Ready && r.ms >= 300 && r.ms < 1200,
               "waitReadableMs: a signal at 100 ms, data at 400 ms: Ready (" + std::to_string(int(r.ms)) + " ms)");
    }

    sigaction(SIGUSR1, &old, nullptr);
}
#endif

std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}

std::string sha256Hex(const std::vector<std::string>& parts) {
    jl::crypto::Sha256 h;
    if (!h.ok()) return "not ok";
    for (const auto& part : parts)
        if (!h.update(reinterpret_cast<const uint8_t*>(part.data()), part.size())) return "update failed";
    std::vector<uint8_t> out;
    if (!h.finish(out) || out.size() != 32) return "finish failed";
    return hex(out.data(), out.size());
}

// FIPS 180-2 vectors, fed whole and in pieces.
void sha256Tests() {
    expect(sha256Hex({}) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "Sha256: empty");
    expect(sha256Hex({"abc"}) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "Sha256: abc");
    expect(sha256Hex({"abcdbcdecdefdefgefghfghighij", "", "hijkijkljklmklmnlmnomnopnopq"}) ==
               "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
           "Sha256: 448 bits in pieces");
    std::vector<std::string> million(1000, std::string(1000, 'a'));
    expect(sha256Hex(million) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
           "Sha256: a million 'a' in 1000-byte updates");
}

}  // namespace

int main() {
    net::startup();
    connectTests();
    framingTests();
    netTests();
#ifndef _WIN32
    eintrTests();
#endif
    sha256Tests();
    net::cleanup();
    std::printf("%d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
