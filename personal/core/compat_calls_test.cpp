// Platform calls of the shared core that a behaviour test cannot see. Each
// check swaps one OS call for a recording stand-in (a macro in this file
// only, which is why this is its own executable) and checks what the compat
// layer passed on and returned.
//
// Windows: randomBytes makes exactly the CNG call the viewer made before the
// shared core, a zero-length request included, and returns CNG's status.
// POSIX: closeSocket calls close() once, even when it reports EINTR (a retry
// could close a socket another thread has just been given the same number
// for); startup() leaves the process's SIGPIPE handling alone, and a send to
// a peer that has gone returns an error instead of raising SIGPIPE.

#include <cstdint>
#include <cstdio>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

namespace {
struct GenRandomCall {
    int calls = 0;
    BCRYPT_ALG_HANDLE alg = reinterpret_cast<BCRYPT_ALG_HANDLE>(uintptr_t(1));
    PUCHAR buf = nullptr;
    ULONG len = 0xFFFFFFFFu;
    ULONG flags = 0;
    NTSTATUS answer = 0;
};
GenRandomCall gGen;

NTSTATUS WINAPI recordGenRandom(BCRYPT_ALG_HANDLE alg, PUCHAR buf, ULONG len, ULONG flags) {
    ++gGen.calls;
    gGen.alg = alg;
    gGen.buf = buf;
    gGen.len = len;
    gGen.flags = flags;
    return gGen.answer;
}
}  // namespace

#define BCryptGenRandom recordGenRandom
#include "crypto_compat.hpp"
#undef BCryptGenRandom
#else
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <chrono>
#include <thread>
#include <unistd.h>

namespace {
int gCloseCalls = 0;
bool gEintrNext = false;
int gReused = -1;

// close(), except that when gEintrNext is set it reports EINTR after the
// descriptor is released (as Linux does), and another thread's socket takes
// the freed number at once (POSIX hands out the lowest free one).
int recordClose(int fd) {
    ++gCloseCalls;
    const int r = close(fd);
    if (!gEintrNext) return r;
    gEintrNext = false;
    gReused = socket(AF_INET, SOCK_STREAM, 0);
    errno = EINTR;
    return -1;
}
}  // namespace

#define close recordClose
#include "net_compat.hpp"
#undef close
#endif

namespace {

int gPass = 0;
int gFail = 0;

void expect(bool cond, const std::string& what) {
    if (cond) { ++gPass; std::printf("PASS %s\n", what.c_str()); }
    else { ++gFail; std::printf("FAIL %s\n", what.c_str()); }
    std::fflush(stdout);
}

#ifdef _WIN32

void randomTests() {
    uint8_t buf[16]{};
    const NTSTATUS kOk = 0;
    const NTSTATUS kInvalidParameter = NTSTATUS(0xC000000DL);
    const NTSTATUS kUnsuccessful = NTSTATUS(0xC0000001L);

    gGen = GenRandomCall{};
    gGen.answer = kOk;
    bool ok = jl::crypto::randomBytes(buf, 0);
    expect(ok && gGen.calls == 1, "randomBytes(0): one CNG call (" + std::to_string(gGen.calls) + "), its success returned");
    expect(gGen.alg == nullptr && gGen.buf == buf && gGen.len == 0 && gGen.flags == BCRYPT_USE_SYSTEM_PREFERRED_RNG,
           "randomBytes(0): system RNG, the caller's buffer, length 0");

    gGen = GenRandomCall{};
    gGen.answer = kInvalidParameter;
    ok = jl::crypto::randomBytes(buf, 0);
    expect(!ok && gGen.calls == 1, "randomBytes(0): CNG's failure status returned");

    gGen = GenRandomCall{};
    gGen.answer = kOk;
    ok = jl::crypto::randomBytes(buf, sizeof(buf));
    expect(ok && gGen.calls == 1 && gGen.alg == nullptr && gGen.buf == buf && gGen.len == sizeof(buf) &&
               gGen.flags == BCRYPT_USE_SYSTEM_PREFERRED_RNG,
           "randomBytes(16): one CNG call, system RNG, 16 bytes into the caller's buffer");

    gGen = GenRandomCall{};
    gGen.answer = kUnsuccessful;
    ok = jl::crypto::randomBytes(buf, sizeof(buf));
    expect(!ok && gGen.calls == 1, "randomBytes(16): CNG's failure status returned");
}

#else

void closeTests() {
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    expect(s >= 0, "close: a socket to close");
    gCloseCalls = 0;
    gEintrNext = true;
    jl::net::closeSocket(s);
    expect(gCloseCalls == 1, "closeSocket: close() once after EINTR (" + std::to_string(gCloseCalls) + " calls)");
    expect(gReused == s, "close: the freed number went to another socket (" + std::to_string(gReused) + ")");
    expect(gReused >= 0 && fcntl(gReused, F_GETFD) != -1, "closeSocket: the other socket with that number is still open");
    if (gReused >= 0) close(gReused);

    gCloseCalls = 0;
    jl::net::closeSocket(jl::net::kInvalidSocket);
    expect(gCloseCalls == 0, "closeSocket(invalid): no close()");
}

// A connected loopback pair: `client` from tcpSocket, `server` from a plain
// accept() (no socket option of ours on it).
bool loopbackPair(int& client, int& server) {
    client = server = -1;
    const int ls = jl::net::tcpSocket();
    if (ls < 0) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    jl::net::SockLen n = sizeof(a);
    if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(ls, 1) != 0 ||
        getsockname(ls, reinterpret_cast<sockaddr*>(&a), &n) != 0) {
        jl::net::closeSocket(ls);
        return false;
    }
    client = jl::net::tcpSocket();
    if (client >= 0 && connect(client, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0) server = accept(ls, nullptr, nullptr);
    jl::net::closeSocket(ls);
    return client >= 0 && server >= 0;
}

// Sends until the stack reports the peer gone. A SIGPIPE would end the
// process here: the default action is in force.
long sendUntilError(int s) {
    const uint8_t b[512]{};
    for (int i = 0; i < 100; ++i) {
        const long r = jl::net::sendSome(s, b, sizeof(b));
        if (r < 0) return r;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return 0;
}

void sigpipeTests() {
    struct sigaction before {};
    sigaction(SIGPIPE, nullptr, &before);
    jl::net::startup();
    struct sigaction after {};
    sigaction(SIGPIPE, nullptr, &after);
    expect(after.sa_handler == before.sa_handler, "startup: the process's SIGPIPE handling is left as it was");

    std::signal(SIGPIPE, SIG_DFL);
    for (const bool fromAccept : {true, false}) {
        const std::string which = fromAccept ? "an accepted socket" : "a tcpSocket";
        int client = -1;
        int server = -1;
        const bool paired = loopbackPair(client, server);
        expect(paired, "sigpipe: loopback pair for " + which);
        if (!paired) {
            jl::net::closeSocket(client);
            jl::net::closeSocket(server);
            continue;
        }
        const int sender = fromAccept ? server : client;
        jl::net::closeSocket(fromAccept ? client : server);
        const long r = sendUntilError(sender);
        const int err = errno;
        expect(r < 0 && (err == EPIPE || err == ECONNRESET),
               "sendSome on " + which + " to a peer that has gone: an error (" + std::to_string(err) + "), no SIGPIPE");
        jl::net::closeSocket(sender);
    }
}

#endif

}  // namespace

int main() {
#ifdef _WIN32
    randomTests();
#else
    sigpipeTests();
    closeTests();
#endif
    std::printf("%d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
