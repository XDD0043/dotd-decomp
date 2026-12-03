// udp_socket.cpp - see udp_socket.h.
#include "platform/net/udp_socket.h"

#include <cstdio>
#include <cstring>

#include "platform/log.h"

#ifdef __EMSCRIPTEN__

namespace dotd::platform::net {
std::string Endpoint::IpString() const { return FormatIpv4(ipv4); }
std::string Endpoint::ToString() const { return IpString() + ":" + std::to_string(port); }
bool ParseEndpoint(const std::string&, uint16_t, Endpoint*) { return false; }
bool ParseIpv4String(const std::string&, uint32_t*) { return false; }
std::string FormatIpv4(uint32_t netOrderIpv4) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&netOrderIpv4);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return buf;
}
std::string GetLocalLanIpv4() { return std::string(); }
UdpSocket::UdpSocket() = default;
UdpSocket::~UdpSocket() = default;
bool UdpSocket::Open(uint16_t) { return false; }
void UdpSocket::Close() {}
bool UdpSocket::IsOpen() const { return false; }
bool UdpSocket::SendTo(const Endpoint&, const void*, size_t) { return false; }
int UdpSocket::RecvFrom(void*, size_t, Endpoint*) { return -1; }
}  // namespace dotd::platform::net

#else

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace dotd::platform::net {

namespace {

#ifdef _WIN32
bool EnsureSocketsInit() {
    static bool s_ready = []() {
        WSADATA wsa = {};
        const int rc = WSAStartup(MAKEWORD(2, 2), &wsa);
        if (rc != 0) {
            DOTD_LOG("net: WSAStartup failed (%d)", rc);
            return false;
        }
        return true;
    }();
    return s_ready;
}
using NativeSock = SOCKET;
constexpr NativeSock kInvalidSock = INVALID_SOCKET;
inline void CloseNative(NativeSock s) { closesocket(s); }
#else
bool EnsureSocketsInit() { return true; }
using NativeSock = int;
constexpr NativeSock kInvalidSock = -1;
inline void CloseNative(NativeSock s) { close(s); }
#endif

}  // namespace

std::string FormatIpv4(uint32_t netOrderIpv4) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&netOrderIpv4);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return buf;
}

std::string Endpoint::IpString() const { return FormatIpv4(ipv4); }

std::string Endpoint::ToString() const {
    char buf[48];
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&ipv4);
    std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u:%u", b[0], b[1], b[2], b[3], static_cast<unsigned>(port));
    return buf;
}

bool ParseIpv4String(const std::string& ipText, uint32_t* outNetOrder) {
    if (!outNetOrder || ipText.empty()) return false;
    in_addr addr = {};
    if (inet_pton(AF_INET, ipText.c_str(), &addr) != 1) return false;
    *outNetOrder = addr.s_addr;
    return true;
}

bool ParseEndpoint(const std::string& text, uint16_t defaultPort, Endpoint* out) {
    if (!out || text.empty()) return false;
    if (!EnsureSocketsInit()) return false;
    std::string host = text;
    uint16_t port = defaultPort;
    const size_t colon = text.rfind(':');
    if (colon != std::string::npos) {
        host = text.substr(0, colon);
        const unsigned long parsed = std::strtoul(text.substr(colon + 1).c_str(), nullptr, 10);
        if (parsed == 0 || parsed > 65535) return false;
        port = static_cast<uint16_t>(parsed);
    }
    if (host.empty() || port == 0) return false;

    uint32_t ip = 0;
    if (ParseIpv4String(host, &ip)) {
        out->ipv4 = ip;
        out->port = port;
        return true;
    }

    addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || res == nullptr) return false;
    const auto* sin = reinterpret_cast<const sockaddr_in*>(res->ai_addr);
    out->ipv4 = sin->sin_addr.s_addr;
    out->port = port;
    freeaddrinfo(res);
    return out->Valid();
}

std::string GetLocalLanIpv4() {
    if (!EnsureSocketsInit()) return std::string();
    NativeSock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kInvalidSock) return std::string();
    sockaddr_in remote = {};
    remote.sin_family = AF_INET;
    remote.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &remote.sin_addr);
    std::string result;
    if (connect(s, reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) == 0) {
        sockaddr_in local = {};
        socklen_t len = sizeof(local);
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0 && local.sin_addr.s_addr != 0) {
            result = FormatIpv4(local.sin_addr.s_addr);
        }
    }
    CloseNative(s);
    return result;
}

UdpSocket::UdpSocket() = default;
UdpSocket::~UdpSocket() { Close(); }

bool UdpSocket::IsOpen() const { return static_cast<NativeSock>(m_fd) != kInvalidSock; }

bool UdpSocket::Open(uint16_t bindPort) {
    Close();
    if (!EnsureSocketsInit()) return false;
    NativeSock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kInvalidSock) {
        DOTD_LOG("net: socket() failed");
        return false;
    }

#ifdef _WIN32
    // Prevent Windows ICMP Port Unreachable from breaking subsequent recvfrom() calls with WSAECONNRESET (10054).
    BOOL newBehavior = FALSE;
    DWORD bytesReturned = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &newBehavior, sizeof(newBehavior), nullptr, 0, &bytesReturned, nullptr, nullptr);
    u_long nonBlocking = 1;
    if (ioctlsocket(s, FIONBIO, &nonBlocking) != 0) {
        CloseNative(s);
        return false;
    }
#else
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0 || fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0) {
        CloseNative(s);
        return false;
    }
#endif

    // Larger buffers help absorb save-chunk bursts cleanly without drops.
    const int bufSize = 256 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(bindPort);
    if (bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        DOTD_LOG("net: bind(UDP %u) failed", static_cast<unsigned>(bindPort));
        CloseNative(s);
        return false;
    }

    sockaddr_in bound = {};
    socklen_t len = sizeof(bound);
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
        m_localPort = ntohs(bound.sin_port);
    } else {
        m_localPort = bindPort;
    }
    m_fd = static_cast<intptr_t>(s);
    return true;
}

void UdpSocket::Close() {
    if (IsOpen()) {
        CloseNative(static_cast<NativeSock>(m_fd));
        m_fd = static_cast<intptr_t>(kInvalidSock);
        m_localPort = 0;
    }
}

bool UdpSocket::SendTo(const Endpoint& to, const void* data, size_t bytes) {
    if (!IsOpen() || !to.Valid() || data == nullptr || bytes == 0) return false;
    sockaddr_in dst = {};
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = to.ipv4;
    dst.sin_port = htons(to.port);
    const int sent = static_cast<int>(
        sendto(static_cast<NativeSock>(m_fd), static_cast<const char*>(data), static_cast<int>(bytes), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)));
    return sent == static_cast<int>(bytes);
}

int UdpSocket::RecvFrom(void* buffer, size_t maxBytes, Endpoint* from) {
    if (!IsOpen() || buffer == nullptr || maxBytes == 0) return -1;
    sockaddr_in src = {};
    socklen_t srcLen = sizeof(src);
    const int got = static_cast<int>(
        recvfrom(static_cast<NativeSock>(m_fd), static_cast<char*>(buffer), static_cast<int>(maxBytes), 0,
                 reinterpret_cast<sockaddr*>(&src), &srcLen));
    if (got > 0) {
        if (from != nullptr) {
            from->ipv4 = src.sin_addr.s_addr;
            from->port = ntohs(src.sin_port);
        }
        return got;
    }
    if (got == 0) return 0;
#ifdef _WIN32
    const int err = WSAGetLastError();
    if (err == WSAEWOULDBLOCK || err == WSAECONNRESET || err == WSAEMSGSIZE) return 0;
#else
    if (errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR) return 0;
#endif
    return -1;
}

}  // namespace dotd::platform::net

#endif
