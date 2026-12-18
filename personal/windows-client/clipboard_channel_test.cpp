// Clipboard text sync (clipboard_channel.cpp) against a loopback fake host
// and an in-memory clipboard, the same on Windows and macOS (M0). The OS
// clipboard is behind TextClipboard; this file's FakeClipboard stands in.
//
// On connect the channel sends CLIPBOARD_HELLO and not the text already on
// the clipboard. A copy goes out once as CLIPBOARD_TEXT (the same text
// copied again does not); text from the host is put on the clipboard and
// not echoed back; text the clipboard refuses (bad UTF-8, a failed write)
// is logged and not counted; resendCurrent sends the current text again;
// text over 60 KiB is skipped and counted. A dropped connection is made
// again with a new HELLO; stop() ends the worker promptly.

#include "clipboard_channel.hpp"
#include "../core/session_socket.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

constexpr uint8_t kHello = 0x30;
constexpr uint8_t kText = 0x31;

class FakeClipboard : public TextClipboard {
public:
    uint64_t changeCount() override {
        std::lock_guard<std::mutex> g(m_);
        return count_;
    }
    bool readText(std::string& utf8) override {
        std::lock_guard<std::mutex> g(m_);
        if (!hasText_) return false;
        utf8 = text_;
        return true;
    }
    Write writeText(const std::string& utf8) override {
        std::lock_guard<std::mutex> g(m_);
        if (writeResult_ != Write::Applied) return writeResult_;
        text_ = utf8;
        hasText_ = true;
        ++count_;
        return Write::Applied;
    }
    // The user copies text (or something that is not text) in some app.
    void copy(const std::string& text) {
        std::lock_guard<std::mutex> g(m_);
        text_ = text;
        hasText_ = true;
        ++count_;
    }
    void copyNonText() {
        std::lock_guard<std::mutex> g(m_);
        hasText_ = false;
        ++count_;
    }
    void setWriteResult(Write w) {
        std::lock_guard<std::mutex> g(m_);
        writeResult_ = w;
    }
    std::string text() {
        std::lock_guard<std::mutex> g(m_);
        return text_;
    }

private:
    std::mutex m_;
    uint64_t count_ = 1;
    bool hasText_ = false;
    std::string text_;
    Write writeResult_ = Write::Applied;
};

struct Log {
    std::mutex m;
    std::vector<std::string> lines;
    void add(const std::string& s) {
        std::lock_guard<std::mutex> g(m);
        lines.push_back(s);
    }
    int count(const std::string& s) {
        std::lock_guard<std::mutex> g(m);
        int n = 0;
        for (const auto& l : lines) n += l == s ? 1 : 0;
        return n;
    }
    bool waitFor(const std::string& s, int n = 1, int ms = 3000) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
        while (Clock::now() < deadline) {
            if (count(s) >= n) return true;
            sleepMs(10);
        }
        return count(s) >= n;
    }
};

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
        if (s != net::kInvalidSocket) {
            net::noSigPipe(s);
            net::setRecvTimeoutMs(s, 3000);
        }
        return s;
    }
};

// The host reads one packet, or none within ms.
bool hostRecv(Socket s, uint8_t& type, std::string& payload, int ms) {
    if (net::waitReadableMs(s, ms) != net::Wait::Ready) return false;
    return session::recvPacket(s, type, payload, 0xffff);
}

bool hostSend(Socket s, uint8_t type, const std::string& payload) {
    return session::sendPacket(s, type, reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), 0xffff);
}

bool quiet(Socket s, int ms) { return net::waitReadableMs(s, ms) == net::Wait::Timeout; }

void clipboardTests() {
    Listener l;
    auto clip = std::make_shared<FakeClipboard>();
    clip->copy("already there");
    Log log;
    ClipboardChannel ch("127.0.0.1", "127.0.0.1", l.port, clip, [&](const std::string& s) { log.add(s); });
    ch.start();

    Socket s = l.accept(5000);
    expect(s != net::kInvalidSocket, "connect: the channel connects to the host");
    if (s == net::kInvalidSocket) return;
    uint8_t type = 0;
    std::string payload;
    expect(hostRecv(s, type, payload, 2000) && type == kHello && payload.empty(), "  CLIPBOARD_HELLO first, empty");
    expect(log.waitFor("clipboard.connected"), "  logged clipboard.connected");
    expect(quiet(s, 400), "  the text already on the clipboard is not sent");

    const std::string hello = "h\xC3\xA9llo \xE4\xB8\x96\xE7\x95\x8C";  // "héllo 世界"
    clip->copy(hello);
    expect(hostRecv(s, type, payload, 2000) && type == kText && payload == hello, "copy: sent as CLIPBOARD_TEXT, UTF-8");
    // The host can have the frame before the worker counts it: the log line
    // comes after the count, so wait for it first.
    expect(log.waitFor("clipboard.tx bytes=" + std::to_string(hello.size())) && ch.sent() == 1, "  counted and logged");
    clip->copy(hello);
    expect(quiet(s, 400), "  the same text copied again is not sent again");

    expect(hostSend(s, kText, "from host"), "host text: sent");
    expect(log.waitFor("clipboard.rx bytes=9") && clip->text() == "from host" && ch.received() == 1,
           "  put on the clipboard, counted, logged");
    expect(quiet(s, 400), "  not echoed back");

    ch.resendCurrent();
    expect(hostRecv(s, type, payload, 2000) && type == kText && payload == "from host", "resendCurrent: the current text again");
    expect(log.waitFor("clipboard.tx_resend bytes=9") && ch.sent() == 2, "  counted, logged as tx_resend");

    clip->setWriteResult(TextClipboard::Write::BadText);
    expect(hostSend(s, kText, "\xFF\xFE"), "host bad UTF-8: sent");
    expect(log.waitFor("clipboard.remote_invalid_utf8") && ch.received() == 1, "  refused: logged, not counted");
    clip->setWriteResult(TextClipboard::Write::Failed);
    expect(hostSend(s, kText, "x"), "host text the clipboard cannot take: sent");
    expect(log.waitFor("clipboard.remote_apply_failed") && ch.received() == 1 && clip->text() == "from host",
           "  logged, not counted, the clipboard unchanged");
    clip->setWriteResult(TextClipboard::Write::Applied);
    expect(quiet(s, 300), "  nothing sent back");

    clip->copyNonText();
    expect(quiet(s, 400), "a copy that is not text: nothing sent");

    const std::string over(60 * 1024 + 1, 'a');
    clip->copy(over);
    expect(log.waitFor("clipboard.skip_oversize bytes=61441") && ch.skippedOversize() == 1, "61441 bytes: skipped, counted");
    expect(quiet(s, 300), "  nothing sent");
    const std::string atLimit(60 * 1024, 'b');
    clip->copy(atLimit);
    expect(hostRecv(s, type, payload, 3000) && type == kText && payload == atLimit, "61440 bytes, the limit: sent whole");

    // The host drops the connection: the channel connects again.
    session::closeBoth(s);
    expect(log.waitFor("clipboard.disconnected recv_error"), "host close: logged clipboard.disconnected recv_error");
    s = l.accept(5000);
    expect(s != net::kInvalidSocket && hostRecv(s, type, payload, 2000) && type == kHello,
           "  connects again with a new HELLO");
    expect(log.waitFor("clipboard.connected", 2) && ch.reconnects() == 1, "  counted as a reconnect");
    clip->copy("after");
    expect(hostRecv(s, type, payload, 2000) && type == kText && payload == "after", "  a copy goes out on the new connection");

    const auto t0 = Clock::now();
    ch.stop();
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    expect(ms < 1000 && log.count("clipboard.stopped") == 1, "stop: the worker ends promptly (" + std::to_string(int(ms)) + " ms), logged");
    uint8_t b = 0;
    expect(net::waitReadableMs(s, 1000) == net::Wait::Ready && net::recvSome(s, &b, 1) == 0, "  the host sees the close");
    session::closeBoth(s);
}

}  // namespace

int main() {
    net::startup();
    clipboardTests();
    net::cleanup();
    std::printf("%d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
