#pragma once
// The TCP transport of the viewer's clipboard and file sessions, shared by
// the Windows viewer and the Mac viewer (M0): a connect bound to the local
// (tailnet) address with a short non-blocking connect, then blocking I/O
// with a send / receive timeout; exact send / receive; and MRC1 framing.
//
// MRC1 frame: 'M' 'R' 'C' '1', version 1, type, payload length (16 bits,
// big-endian), then the payload. Each session sets its own payload limit.
//
// On Windows the calls are the ones ClipboardChannel and FileSession made
// before (socket options, bind, FIONBIO, connect, select on the write and
// except sets, SO_ERROR). Sockets also get SO_NOSIGPIPE where it exists.

#include "net_compat.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace jl::session {

using net::Socket;

constexpr size_t kMaxFramePayload = 0xffff;

inline void closeBoth(Socket& s) {
    if (s == net::kInvalidSocket) return;
    net::shutdownBoth(s);
    net::closeSocket(s);
    s = net::kInvalidSocket;
}

// An IPv4 TCP connection from localIp (port 0) to remoteIp:port. The
// connect may take connectTimeoutMs; after it the socket is blocking with
// TCP_NODELAY and send / receive timeouts of ioTimeoutMs. kInvalidSocket on
// any failure (bad address, bind, refused, timeout).
inline Socket connectBound(const std::string& localIp, const std::string& remoteIp, uint16_t port, uint32_t ioTimeoutMs,
                           int connectTimeoutMs) {
    Socket s = net::tcpSocket(AF_INET);
    if (s == net::kInvalidSocket) return net::kInvalidSocket;
    const auto fail = [&s] {
        net::closeSocket(s);
        return net::kInvalidSocket;
    };

    net::setNoDelay(s);
    net::setSendTimeoutMs(s, ioTimeoutMs);
    net::setRecvTimeoutMs(s, ioTimeoutMs);

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = 0;
    if (inet_pton(AF_INET, localIp.c_str(), &local.sin_addr) != 1 ||
        bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0)
        return fail();

    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(port);
    if (inet_pton(AF_INET, remoteIp.c_str(), &remote.sin_addr) != 1) return fail();

    if (!net::setNonBlocking(s, true)) return fail();
    if (connect(s, reinterpret_cast<sockaddr*>(&remote), sizeof(remote)) != 0) {
        if (!net::connectPending()) return fail();
        if (net::waitConnectMs(s, connectTimeoutMs) != net::Wait::Ready) return fail();
        if (net::socketError(s) != 0) return fail();
    }
    if (!net::setNonBlocking(s, false)) return fail();
    return s;
}

inline bool sendAll(Socket s, const uint8_t* data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        const long n = net::sendSome(s, data + offset, size - offset);
        if (n <= 0) return false;
        offset += size_t(n);
    }
    return true;
}

inline bool recvExact(Socket s, uint8_t* data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        const long n = net::recvSome(s, data + offset, size - offset);
        if (n <= 0) return false;
        offset += size_t(n);
    }
    return true;
}

// One MRC1 frame. False, and nothing sent, when n is over maxPayload or
// over what the 16-bit length can say.
inline bool sendPacket(Socket s, uint8_t type, const uint8_t* payload, size_t n, size_t maxPayload) {
    if (n > maxPayload || n > kMaxFramePayload) return false;
    const uint16_t len = uint16_t(n);
    std::vector<uint8_t> packet{'M', 'R', 'C', '1', 1, type, uint8_t(len >> 8), uint8_t(len)};
    if (n) packet.insert(packet.end(), payload, payload + n);
    return sendAll(s, packet.data(), packet.size());
}

// One MRC1 frame into `payload` (std::string or std::vector<uint8_t>).
// False on a short read, a bad header or a length over maxPayload.
template <typename Buffer>
bool recvPacket(Socket s, uint8_t& type, Buffer& payload, size_t maxPayload) {
    uint8_t header[8]{};
    if (!recvExact(s, header, sizeof(header))) return false;
    if (header[0] != 'M' || header[1] != 'R' || header[2] != 'C' || header[3] != '1' || header[4] != 1) return false;
    const uint16_t len = uint16_t((uint16_t(header[6]) << 8) | header[7]);
    if (len > maxPayload) return false;
    type = header[5];
    payload.assign(len, 0);
    return len == 0 || recvExact(s, reinterpret_cast<uint8_t*>(payload.data()), len);
}

}  // namespace jl::session
