// upnp.h - automatic UPnP IGD UDP port forwarding + RFC 5389 STUN CGNAT/Double-NAT detection.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

#include "platform/net/udp_socket.h"

namespace dotd::platform::net {

enum class UpnpStatus : uint8_t {
    kOk,                // Mapping succeeded AND external IP is a real routable public IPv4 (verified vs STUN if reachable)
    kNoGateway,         // No UPnP router answered SSDP M-SEARCH within timeout
    kRejected,          // Router rejected AddPortMapping (SOAP error)
    kCgnatOrDoubleNat,  // Router mapped port, but external IP is RFC 6598 CGNAT, RFC 1918 private, or disagrees with STUN
};

struct UpnpResult {
    UpnpStatus status = UpnpStatus::kNoGateway;
    std::string externalIp;
    std::string stunIp;
    uint16_t mappedPort = 0;
    std::string detail;
};

// Discovers a local UPnP IGD router via SSDP, opens UDP `port` -> local LAN IP:`port`, queries GetExternalIPAddress,
// and optionally cross-checks against a 20-byte STUN Binding Request on `stunSock` (if non-null & open) to detect CGNAT.
UpnpResult UpnpMapUdpPort(uint16_t port, UdpSocket* stunSock = nullptr, const char* description = "DotD Co-op");

// Removes the previously mapped UDP port on shutdown (best-effort, fast no-op if nothing was mapped).
void UpnpUnmapUdpPort(uint16_t port);

// Lightweight RFC 5389 STUN Binding Request (tries stun.l.google.com:19302, then stun.cloudflare.com:3478).
bool QueryStunPublicEndpoint(UdpSocket& sock, Endpoint* outPublic, int timeoutMs = 600);

// ---- Pure parsing helpers (unit-tested in platform_test.cpp) ---------------------------------------------------
// True for RFC 1918 (10/8, 172.16/12, 192.168/16), RFC 6598 CGNAT (100.64/10), loopback (127/8), link-local (169.254/16), 0/8.
bool IsPrivateOrCgnatIpv4(uint32_t netOrderIpv4);
// Extracts the text inside `<tag>...</tag>` (case-insensitive tag match; ignores namespace prefixes like `<u:tag>`).
bool ExtractXmlTagValue(const std::string& xml, const char* tagName, std::string* outValue);
// Decodes an RFC 5389 STUN Binding Success Response (XOR-MAPPED-ADDRESS or MAPPED-ADDRESS) matching `txId[12]`.
bool ParseStunBindingResponse(const uint8_t* data, size_t len, const uint8_t txId[12], Endpoint* outEndpoint);

}  // namespace dotd::platform::net
