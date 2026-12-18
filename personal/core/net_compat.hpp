#pragma once
// TCP socket basics shared by the Windows viewer and the Mac viewer (M0).
//
// Winsock on Windows, POSIX (BSD sockets) everywhere else. Only what the
// viewer's AUTH exchange and its tests need: the socket type, close,
// shutdown of the send side, a wait for readable data, and send / recv that
// retry EINTR and never raise SIGPIPE.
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
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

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
    const int rc = poll(&p, 1, ms);
    if (rc > 0) return Wait::Ready;  // POLLIN, POLLHUP or POLLERR: the next recv says which
    if (rc == 0) return Wait::Timeout;
    // EINTR: as a timeout; the caller's deadline loop waits again for what is left.
    return errno == EINTR ? Wait::Timeout : Wait::Error;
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

}  // namespace jl::net
