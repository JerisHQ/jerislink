#pragma once
// TCP socket basics shared by the Windows viewer and the Mac viewer (M0).
//
// Winsock on Windows, POSIX (BSD sockets) everywhere else. What the
// viewer's AUTH exchange, control channel and clipboard / file sessions
// need: the socket type, close, shutdown, socket options (TCP_NODELAY,
// send / receive timeouts, non-blocking), waits for readable / writable /
// connected, and send / recv / peek that retry EINTR and never raise
// SIGPIPE. On POSIX a signal does not cut a wait short: the wait goes on
// for what is left of its time. On Windows each call is the Winsock call
// the viewer made before.
//
// On Windows the includes are the ones conn_auth.hpp always had (winsock2
// before windows.h), so every file that took Winsock and Win32 through
// conn_auth.hpp or udp_tag.hpp still gets them.

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>

#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif

namespace jl::net {

#ifdef _WIN32
using Socket = SOCKET;
using SockLen = int;
inline constexpr Socket kInvalidSocket = INVALID_SOCKET;
#else
using Socket = int;
using SockLen = socklen_t;
inline constexpr Socket kInvalidSocket = -1;
#endif

// Once per process, before the first socket. Windows: WSAStartup.
// POSIX: nothing. The process's SIGPIPE handling is left to the app: a send
// to a peer that has gone returns an error because sendSome passes
// MSG_NOSIGNAL, and sockets from tcpSocket also carry SO_NOSIGPIPE (Apple).
inline bool startup() {
#ifdef _WIN32
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
    return true;
#endif
}

inline void cleanup() {
#ifdef _WIN32
    WSACleanup();
#endif
}

inline void closeSocket(Socket s) {
    if (s == kInvalidSocket) return;
#ifdef _WIN32
    closesocket(s);
#else
    // Once, even after EINTR: Linux has already released the descriptor by
    // then and POSIX leaves it unspecified, so a second close() could close
    // a socket another thread has just been given the same number for.
    (void)close(s);
#endif
}

inline void shutdownSend(Socket s) {
#ifdef _WIN32
    shutdown(s, SD_SEND);
#else
    shutdown(s, SHUT_WR);
#endif
}

inline void shutdownBoth(Socket s) {
#ifdef _WIN32
    shutdown(s, SD_BOTH);
#else
    shutdown(s, SHUT_RDWR);
#endif
}

inline bool setNoDelay(Socket s) {
#ifdef _WIN32
    BOOL on = TRUE;
#else
    int on = 1;
#endif
    return setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on)) == 0;
}

// SO_SNDTIMEO / SO_RCVTIMEO: a blocking send or recv fails after ms
// (0: waits for ever). Windows takes a DWORD of ms, POSIX a timeval.
inline bool setTimeoutOpt(Socket s, int opt, uint32_t ms) {
#ifdef _WIN32
    DWORD v = ms;
#else
    timeval v{};
    v.tv_sec = time_t(ms / 1000);
    v.tv_usec = suseconds_t((ms % 1000) * 1000);
#endif
    return setsockopt(s, SOL_SOCKET, opt, reinterpret_cast<const char*>(&v), sizeof(v)) == 0;
}
inline bool setSendTimeoutMs(Socket s, uint32_t ms) { return setTimeoutOpt(s, SO_SNDTIMEO, ms); }
inline bool setRecvTimeoutMs(Socket s, uint32_t ms) { return setTimeoutOpt(s, SO_RCVTIMEO, ms); }

inline bool setNonBlocking(Socket s, bool on) {
#ifdef _WIN32
    u_long v = on ? 1 : 0;
    return ioctlsocket(s, FIONBIO, &v) == 0;
#else
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(s, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK)) == 0;
#endif
}

// The last socket call on this thread failed because a non-blocking socket
// would have had to wait.
inline bool lastWouldBlock() {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

// After connect() on a non-blocking socket failed: the connect is under way
// (wait with waitConnectMs, then read socketError).
inline bool connectPending() {
#ifdef _WIN32
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINVAL;
#else
    // EINTR: the connect goes on in the background, as with EINPROGRESS.
    return errno == EINPROGRESS || errno == EINTR;
#endif
}

// SO_ERROR: 0 when the socket has no pending error (a connect succeeded).
// -1 when it cannot be read.
inline int socketError(Socket s) {
    int e = 0;
    SockLen n = sizeof(e);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&e), &n) != 0) return -1;
    return e;
}

// A send on this socket never raises SIGPIPE (Apple: SO_NOSIGPIPE).
inline void noSigPipe(Socket s) {
#if defined(SO_NOSIGPIPE)
    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#else
    (void)s;
#endif
}

// A TCP socket (IPv4 or IPv6), with noSigPipe applied.
inline Socket tcpSocket(int family = AF_INET) {
    Socket s = socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (s != kInvalidSocket) noSigPipe(s);
    return s;
}

enum class Wait { Ready, Timeout, Error };

#ifndef _WIN32
// poll() on one socket for up to ms. A signal on this thread makes poll()
// fail with EINTR (it is never restarted); that does not end the wait: poll
// runs again for what is left of the same deadline. > 0 ready, 0 the time
// is up, < 0 an error (errno says which, never EINTR).
inline int pollMs(pollfd& p, int ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        const int rc = poll(&p, 1, ms);
        if (rc >= 0 || errno != EINTR) return rc;
        const auto left =
            std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        ms = left > 0 ? int(left) : 0;
    }
}
#endif

// Waits up to ms (0: just look) for data, a close or an error to read.
inline Wait waitReadableMs(Socket s, int ms) {
    if (ms < 0) ms = 0;
#ifdef _WIN32
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(s, &rs);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    const int rc = select(0, &rs, nullptr, nullptr, &tv);
    if (rc > 0) return Wait::Ready;
    return rc == 0 ? Wait::Timeout : Wait::Error;
#else
    pollfd p{};
    p.fd = s;
    p.events = POLLIN;
    const int rc = pollMs(p, ms);
    if (rc > 0) return Wait::Ready;  // POLLIN, POLLHUP or POLLERR: the next recv says which
    return rc == 0 ? Wait::Timeout : Wait::Error;
#endif
}

// Waits up to ms (0: just look) until a send would not block.
inline Wait waitWritableMs(Socket s, int ms) {
    if (ms < 0) ms = 0;
#ifdef _WIN32
    fd_set ws;
    FD_ZERO(&ws);
    FD_SET(s, &ws);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    const int rc = select(0, nullptr, &ws, nullptr, &tv);
    if (rc > 0) return Wait::Ready;
    return rc == 0 ? Wait::Timeout : Wait::Error;
#else
    pollfd p{};
    p.fd = s;
    p.events = POLLOUT;
    const int rc = pollMs(p, ms);
    if (rc > 0) return Wait::Ready;  // POLLOUT, POLLHUP or POLLERR: the next send says which
    return rc == 0 ? Wait::Timeout : Wait::Error;
#endif
}

// Waits up to ms for a non-blocking connect to end. Ready: it ended without
// an error the wait could see (read socketError to be sure). Error: it
// failed (Windows: the except set; POSIX: POLLERR, POLLHUP or POLLNVAL).
inline Wait waitConnectMs(Socket s, int ms) {
    if (ms < 0) ms = 0;
#ifdef _WIN32
    fd_set ws, es;
    FD_ZERO(&ws);
    FD_ZERO(&es);
    FD_SET(s, &ws);
    FD_SET(s, &es);
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    const int rc = select(0, nullptr, &ws, &es, &tv);
    if (rc < 0 || FD_ISSET(s, &es)) return Wait::Error;
    return rc == 0 ? Wait::Timeout : Wait::Ready;
#else
    pollfd p{};
    p.fd = s;
    p.events = POLLOUT;
    const int rc = pollMs(p, ms);
    if (rc < 0) return Wait::Error;
    if (rc == 0) return Wait::Timeout;
    if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) return Wait::Error;
    return Wait::Ready;
#endif
}

// One recv. > 0 bytes, 0 the peer closed, < 0 an error. EINTR is retried.
inline long recvSome(Socket s, uint8_t* p, size_t n) {
#ifdef _WIN32
    return recv(s, reinterpret_cast<char*>(p), int(n > size_t(INT_MAX) ? size_t(INT_MAX) : n), 0);
#else
    for (;;) {
        const ssize_t r = recv(s, p, n, 0);
        if (r >= 0 || errno != EINTR) return long(r);
    }
#endif
}

// One send. > 0 bytes sent, <= 0 an error. EINTR is retried; no SIGPIPE.
inline long sendSome(Socket s, const uint8_t* p, size_t n) {
#ifdef _WIN32
    return send(s, reinterpret_cast<const char*>(p), int(n > size_t(INT_MAX) ? size_t(INT_MAX) : n), 0);
#else
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;  // an SDK without it: the socket needs noSigPipe
#endif
    for (;;) {
        const ssize_t r = send(s, p, n, flags);
        if (r >= 0 || errno != EINTR) return long(r);
    }
#endif
}

// One recv with MSG_PEEK: the bytes stay to be read. As recvSome.
inline long peekSome(Socket s, uint8_t* p, size_t n) {
#ifdef _WIN32
    return recv(s, reinterpret_cast<char*>(p), int(n > size_t(INT_MAX) ? size_t(INT_MAX) : n), MSG_PEEK);
#else
    for (;;) {
        const ssize_t r = recv(s, p, n, MSG_PEEK);
        if (r >= 0 || errno != EINTR) return long(r);
    }
#endif
}

}  // namespace jl::net
