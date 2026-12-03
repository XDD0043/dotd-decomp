// udp_socket.h - non-blocking IPv4 UDP socket wrapper for P2P co-op (Winsock2 / POSIX; stubbed on Emscripten).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace dotd::platform::net {

struct Endpoint {
    uint32_t ipv4 = 0;  // network byte order
    uint16_t port = 0;  // host byte order

    bool Valid() const { return ipv4 != 0 && port != 0; }
    bool operator==(const Endpoint& o) const { return ipv4 == o.ipv4 && port == o.port; }
    bool operator!=(const Endpoint& o) const { return !(*this == o); }
    std::string IpString() const;
    std::string ToString() const;
};

// Parses "ip", "ip:port", "hostname", or "hostname:port" into an IPv4 Endpoint.
bool ParseEndpoint(const std::string& text, uint16_t defaultPort, Endpoint* out);
bool ParseIpv4String(const std::string& ipText, uint32_t* outNetOrder);
std::string FormatIpv4(uint32_t netOrderIpv4);
// Best-effort local LAN IPv4 (by routing a UDP socket toward 8.8.8.8 without sending packets). Empty on failure.
std::string GetLocalLanIpv4();

class UdpSocket {
public:
    UdpSocket();
    ~UdpSocket();
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    // Binds to INADDR_ANY:bindPort (0 = OS ephemeral port). Enables non-blocking mode.
    bool Open(uint16_t bindPort);
    void Close();
    bool IsOpen() const;
    uint16_t LocalPort() const { return m_localPort; }

    bool SendTo(const Endpoint& to, const void* data, size_t bytes);
    // Returns >0 bytes received, 0 if no packet available, -1 on fatal socket error.
    int RecvFrom(void* buffer, size_t maxBytes, Endpoint* from);

private:
    intptr_t m_fd = -1;
    uint16_t m_localPort = 0;
};

}  // namespace dotd::platform::net
