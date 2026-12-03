// upnp.cpp - see upnp.h. Zero-dependency SSDP + HTTP/SOAP UPnP IGD client + RFC 5389 STUN Binding Request.
#include "platform/net/upnp.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "platform/log.h"

namespace dotd::platform::net {

bool IsPrivateOrCgnatIpv4(uint32_t netOrderIpv4) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(&netOrderIpv4);
    if (b[0] == 0) return true;                                  // 0.0.0.0/8
    if (b[0] == 10) return true;                                 // 10.0.0.0/8 (RFC 1918)
    if (b[0] == 127) return true;                                // 127.0.0.0/8 (loopback)
    if (b[0] == 100 && (b[1] >= 64 && b[1] <= 127)) return true; // 100.64.0.0/10 (RFC 6598 CGNAT)
    if (b[0] == 169 && b[1] == 254) return true;                 // 169.254.0.0/16 (link-local)
    if (b[0] == 172 && (b[1] >= 16 && b[1] <= 31)) return true;  // 172.16.0.0/12 (RFC 1918)
    if (b[0] == 192 && b[1] == 168) return true;                 // 192.168.0.0/16 (RFC 1918)
    if (b[0] >= 224) return true;                                // multicast / reserved
    return false;
}

namespace {

std::string ToLowerAscii(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string TrimAscii(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

uint16_t ReadBe16(const uint8_t* p) { return static_cast<uint16_t>((uint16_t(p[0]) << 8) | p[1]); }
uint32_t ReadBe32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

}  // namespace

bool ExtractXmlTagValue(const std::string& xml, const char* tagName, std::string* outValue) {
    if (!tagName || !outValue) return false;
    const std::string lowerXml = ToLowerAscii(xml);
    const std::string target = ToLowerAscii(tagName);
    size_t pos = 0;
    while (pos < lowerXml.size()) {
        const size_t open = lowerXml.find('<', pos);
        if (open == std::string::npos) return false;
        const size_t gt = lowerXml.find('>', open + 1);
        if (gt == std::string::npos) return false;
        std::string inside = TrimAscii(lowerXml.substr(open + 1, gt - open - 1));
        if (!inside.empty() && inside[0] != '/' && inside[0] != '?' && inside[0] != '!') {
            const size_t space = inside.find_first_of(" \t\r\n/");
            std::string name = space == std::string::npos ? inside : inside.substr(0, space);
            const size_t colon = name.rfind(':');
            const std::string local = colon == std::string::npos ? name : name.substr(colon + 1);
            if (local == target && (inside.empty() || inside.back() != '/')) {
                const std::string closeA = "</" + name + ">";
                const std::string closeB = "</" + target + ">";
                size_t closePos = lowerXml.find(closeA, gt + 1);
                if (closePos == std::string::npos) closePos = lowerXml.find(closeB, gt + 1);
                if (closePos != std::string::npos) {
                    *outValue = TrimAscii(xml.substr(gt + 1, closePos - (gt + 1)));
                    return true;
                }
            }
        }
        pos = gt + 1;
    }
    return false;
}

bool ParseStunBindingResponse(const uint8_t* data, size_t len, const uint8_t txId[12], Endpoint* outEndpoint) {
    if (!data || !outEndpoint || len < 20) return false;
    if (ReadBe16(data) != 0x0101u) return false;           // Binding Success Response
    if (ReadBe32(data + 4) != 0x2112A442u) return false;   // RFC 5389 Magic Cookie
    if (std::memcmp(data + 8, txId, 12) != 0) return false;

    const size_t msgLen = ReadBe16(data + 2);
    const size_t end = std::min(len, static_cast<size_t>(20) + msgLen);
    size_t offset = 20;
    bool haveMapped = false;
    Endpoint mapped = {};
    while (offset + 4 <= end) {
        const uint16_t attrType = ReadBe16(data + offset);
        const uint16_t attrLen = ReadBe16(data + offset + 2);
        offset += 4;
        if (offset + attrLen > end) break;
        if (attrType == 0x0020u && attrLen >= 8 && data[offset + 1] == 0x01u) {
            // XOR-MAPPED-ADDRESS (IPv4)
            const uint16_t xPort = static_cast<uint16_t>(ReadBe16(data + offset + 2) ^ 0x2112u);
            uint8_t ipBytes[4] = {
                static_cast<uint8_t>(data[offset + 4] ^ 0x21u),
                static_cast<uint8_t>(data[offset + 5] ^ 0x12u),
                static_cast<uint8_t>(data[offset + 6] ^ 0xA4u),
                static_cast<uint8_t>(data[offset + 7] ^ 0x42u),
            };
            std::memcpy(&outEndpoint->ipv4, ipBytes, 4);
            outEndpoint->port = xPort;
            return outEndpoint->Valid();
        }
        if (attrType == 0x0001u && attrLen >= 8 && data[offset + 1] == 0x01u) {
            // MAPPED-ADDRESS fallback
            mapped.port = ReadBe16(data + offset + 2);
            std::memcpy(&mapped.ipv4, data + offset + 4, 4);
            haveMapped = mapped.Valid();
        }
        offset += (attrLen + 3u) & ~3u;
    }
    if (haveMapped) {
        *outEndpoint = mapped;
        return true;
    }
    return false;
}

#ifdef __EMSCRIPTEN__

UpnpResult UpnpMapUdpPort(uint16_t, UdpSocket*, const char*) {
    UpnpResult r;
    r.status = UpnpStatus::kNoGateway;
    r.detail = "UPnP unavailable in browser";
    return r;
}
void UpnpUnmapUdpPort(uint16_t) {}
bool QueryStunPublicEndpoint(UdpSocket&, Endpoint*, int) { return false; }

#else

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

#ifdef _WIN32
using TcpSock = SOCKET;
constexpr TcpSock kInvalidTcp = INVALID_SOCKET;
inline void CloseTcp(TcpSock s) { closesocket(s); }
#else
using TcpSock = int;
constexpr TcpSock kInvalidTcp = -1;
inline void CloseTcp(TcpSock s) { close(s); }
#endif

struct ParsedUrl {
    std::string host;
    uint16_t port = 80;
    std::string path = "/";
};

bool ParseHttpUrl(const std::string& url, ParsedUrl* out) {
    if (!out) return false;
    const std::string prefix = "http://";
    if (url.size() <= prefix.size() || ToLowerAscii(url.substr(0, prefix.size())) != prefix) return false;
    const std::string rest = url.substr(prefix.size());
    const size_t slash = rest.find('/');
    const std::string hostPort = slash == std::string::npos ? rest : rest.substr(0, slash);
    out->path = slash == std::string::npos ? "/" : rest.substr(slash);
    const size_t colon = hostPort.rfind(':');
    if (colon != std::string::npos) {
        out->host = hostPort.substr(0, colon);
        const unsigned long p = std::strtoul(hostPort.substr(colon + 1).c_str(), nullptr, 10);
        if (p == 0 || p > 65535) return false;
        out->port = static_cast<uint16_t>(p);
    } else {
        out->host = hostPort;
        out->port = 80;
    }
    return !out->host.empty();
}

bool HttpRequest(const ParsedUrl& url, const std::string& rawRequest, int timeoutMs, int* outHttpCode,
                 std::string* outBody) {
    if (outHttpCode) *outHttpCode = 0;
    if (outBody) outBody->clear();

    addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char portStr[16];
    std::snprintf(portStr, sizeof(portStr), "%u", static_cast<unsigned>(url.port));
    addrinfo* res = nullptr;
    if (getaddrinfo(url.host.c_str(), portStr, &hints, &res) != 0 || !res) return false;

    TcpSock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kInvalidTcp) {
        freeaddrinfo(res);
        return false;
    }
#ifdef _WIN32
    DWORD tv = static_cast<DWORD>(timeoutMs);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    timeval tv = {timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    const bool connected = connect(s, res->ai_addr, static_cast<int>(res->ai_addrlen)) == 0;
    freeaddrinfo(res);
    if (!connected) {
        CloseTcp(s);
        return false;
    }

    size_t sentTotal = 0;
    while (sentTotal < rawRequest.size()) {
        const int n = static_cast<int>(
            send(s, rawRequest.data() + sentTotal, static_cast<int>(rawRequest.size() - sentTotal), 0));
        if (n <= 0) {
            CloseTcp(s);
            return false;
        }
        sentTotal += static_cast<size_t>(n);
    }

    std::string response;
    char chunk[2048];
    while (response.size() < 256 * 1024) {
        const int n = static_cast<int>(recv(s, chunk, sizeof(chunk), 0));
        if (n <= 0) break;
        response.append(chunk, static_cast<size_t>(n));
    }
    CloseTcp(s);
    if (response.empty()) return false;

    const size_t lineEnd = response.find("\r\n");
    if (lineEnd != std::string::npos && outHttpCode) {
        const std::string statusLine = response.substr(0, lineEnd);
        const size_t sp = statusLine.find(' ');
        if (sp != std::string::npos) *outHttpCode = std::atoi(statusLine.c_str() + sp + 1);
    }
    const size_t bodySep = response.find("\r\n\r\n");
    if (outBody) {
        *outBody = bodySep == std::string::npos ? response : response.substr(bodySep + 4);
    }
    return true;
}

bool ExtractHeaderValue(const std::string& headers, const char* headerName, std::string* outValue) {
    const std::string lower = ToLowerAscii(headers);
    const std::string needle = ToLowerAscii(headerName) + ":";
    size_t pos = 0;
    while (pos < lower.size()) {
        size_t lineEnd = lower.find('\n', pos);
        if (lineEnd == std::string::npos) lineEnd = lower.size();
        const std::string lineLower = lower.substr(pos, lineEnd - pos);
        if (lineLower.compare(0, needle.size(), needle) == 0) {
            *outValue = TrimAscii(headers.substr(pos + needle.size(), lineEnd - (pos + needle.size())));
            return !outValue->empty();
        }
        pos = lineEnd + 1;
    }
    return false;
}

struct IgdGateway {
    ParsedUrl controlUrl;
    std::string serviceType;
    bool valid = false;
};

IgdGateway g_lastGateway;

bool FindControlUrlInXml(const std::string& xml, const ParsedUrl& baseUrl, IgdGateway* out) {
    static const char* const kServices[] = {
        "urn:schemas-upnp-org:service:WANIPConnection:2",
        "urn:schemas-upnp-org:service:WANIPConnection:1",
        "urn:schemas-upnp-org:service:WANPPPConnection:1",
    };
    const std::string lowerXml = ToLowerAscii(xml);
    for (const char* svc : kServices) {
        const std::string svcLower = ToLowerAscii(svc);
        const size_t idx = lowerXml.find(svcLower);
        if (idx == std::string::npos) continue;
        const size_t svcEnd = lowerXml.find("</service>", idx);
        const std::string slice = xml.substr(idx, svcEnd == std::string::npos ? 1024 : (svcEnd - idx));
        std::string ctrl;
        if (!ExtractXmlTagValue(slice, "controlURL", &ctrl) || ctrl.empty()) continue;
        if (ToLowerAscii(ctrl.substr(0, 7)) == "http://") {
            if (!ParseHttpUrl(ctrl, &out->controlUrl)) continue;
        } else {
            out->controlUrl = baseUrl;
            out->controlUrl.path = ctrl[0] == '/' ? ctrl : ("/" + ctrl);
        }
        out->serviceType = svc;
        out->valid = true;
        return true;
    }
    return false;
}

bool DiscoverIgdGateway(IgdGateway* out) {
    UdpSocket sock;
    if (!sock.Open(0)) return false;

    Endpoint mcast = {};
    if (!ParseEndpoint("239.255.255.250:1900", 1900, &mcast)) return false;

    static const char* const kSearchTargets[] = {
        "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
        "urn:schemas-upnp-org:service:WANIPConnection:1",
        "urn:schemas-upnp-org:service:WANPPPConnection:1",
    };
    for (const char* st : kSearchTargets) {
        char req[512];
        const int n = std::snprintf(
            req, sizeof(req),
            "M-SEARCH * HTTP/1.1\r\n"
            "HOST: 239.255.255.250:1900\r\n"
            "MAN: \"ssdp:discover\"\r\n"
            "MX: 1\r\n"
            "ST: %s\r\n\r\n",
            st);
        sock.SendTo(mcast, req, static_cast<size_t>(n));
    }

    std::vector<std::string> locations;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    char buf[2048];
    while (std::chrono::steady_clock::now() < deadline) {
        Endpoint from = {};
        const int got = sock.RecvFrom(buf, sizeof(buf) - 1, &from);
        if (got > 0) {
            buf[got] = 0;
            std::string loc;
            if (ExtractHeaderValue(buf, "location", &loc)) {
                if (std::find(locations.begin(), locations.end(), loc) == locations.end()) {
                    locations.push_back(loc);
                    ParsedUrl descUrl;
                    if (ParseHttpUrl(loc, &descUrl)) {
                        const std::string httpReq = "GET " + descUrl.path + " HTTP/1.0\r\nHost: " + descUrl.host +
                                                    ":" + std::to_string(descUrl.port) + "\r\nConnection: close\r\n\r\n";
                        int code = 0;
                        std::string body;
                        if (HttpRequest(descUrl, httpReq, 1200, &code, &body) && code >= 200 && code < 300) {
                            if (FindControlUrlInXml(body, descUrl, out)) return true;
                        }
                    }
                }
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }
    return false;
}

bool SoapCall(const IgdGateway& gw, const char* action, const std::string& innerArgs, int* outHttpCode,
              std::string* outBody) {
    const std::string soap =
        "<?xml version=\"1.0\"?>\r\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:" +
        std::string(action) + " xmlns:u=\"" + gw.serviceType + "\">" + innerArgs + "</u:" + std::string(action) +
        "></s:Body></s:Envelope>";
    const std::string req = "POST " + gw.controlUrl.path + " HTTP/1.1\r\nHost: " + gw.controlUrl.host + ":" +
                            std::to_string(gw.controlUrl.port) +
                            "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nSOAPACTION: \"" + gw.serviceType + "#" +
                            std::string(action) + "\"\r\nContent-Length: " + std::to_string(soap.size()) +
                            "\r\nConnection: close\r\n\r\n" + soap;
    return HttpRequest(gw.controlUrl, req, 1500, outHttpCode, outBody);
}

}  // namespace

bool QueryStunPublicEndpoint(UdpSocket& sock, Endpoint* outPublic, int timeoutMs) {
    if (!sock.IsOpen() || !outPublic) return false;
    static const char* const kStunServers[] = {
        "stun.l.google.com:19302",
        "stun.cloudflare.com:3478",
    };
    uint8_t req[20] = {};
    req[0] = 0x00;
    req[1] = 0x01;  // Binding Request
    req[4] = 0x21;
    req[5] = 0x12;
    req[6] = 0xA4;
    req[7] = 0x42;  // RFC 5389 Magic Cookie
    const uint64_t nowNs = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    for (int i = 0; i < 12; ++i) req[8 + i] = static_cast<uint8_t>((nowNs >> ((i % 8) * 8)) ^ (0x5Au + i * 17u));

    for (const char* server : kStunServers) {
        Endpoint ep = {};
        if (!ParseEndpoint(server, 3478, &ep)) continue;
        sock.SendTo(ep, req, sizeof(req));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        uint8_t buf[512];
        while (std::chrono::steady_clock::now() < deadline) {
            Endpoint from = {};
            const int got = sock.RecvFrom(buf, sizeof(buf), &from);
            if (got > 0 && ParseStunBindingResponse(buf, static_cast<size_t>(got), req + 8, outPublic)) {
                return true;
            }
            if (got <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    return false;
}

UpnpResult UpnpMapUdpPort(uint16_t port, UdpSocket* stunSock, const char* description) {
    UpnpResult result;
    const std::string localIp = GetLocalLanIpv4();
    if (localIp.empty()) {
        result.status = UpnpStatus::kNoGateway;
        result.detail = "could not determine local LAN IP";
        return result;
    }

    IgdGateway gw;
    if (!DiscoverIgdGateway(&gw)) {
        result.status = UpnpStatus::kNoGateway;
        result.detail = "no UPnP router responded within 1.5s";
        return result;
    }

    auto tryAddMapping = [&](int leaseSec, int* outCode, std::string* outBody) {
        const std::string args =
            "<NewRemoteHost></NewRemoteHost>"
            "<NewExternalPort>" + std::to_string(port) + "</NewExternalPort>"
            "<NewProtocol>UDP</NewProtocol>"
            "<NewInternalPort>" + std::to_string(port) + "</NewInternalPort>"
            "<NewInternalClient>" + localIp + "</NewInternalClient>"
            "<NewEnabled>1</NewEnabled>"
            "<NewPortMappingDescription>" + std::string(description ? description : "DotD Co-op") +
            "</NewPortMappingDescription>"
            "<NewLeaseDuration>" + std::to_string(leaseSec) + "</NewLeaseDuration>";
        return SoapCall(gw, "AddPortMapping", args, outCode, outBody);
    };

    int httpCode = 0;
    std::string body;
    bool ok = tryAddMapping(3600, &httpCode, &body) && httpCode >= 200 && httpCode < 300;
    if (!ok) {
        std::string errCode;
        if (ExtractXmlTagValue(body, "errorCode", &errCode) && errCode == "725") {
            // 725 OnlyPermanentLeasesSupported: retry with lease 0.
            ok = tryAddMapping(0, &httpCode, &body) && httpCode >= 200 && httpCode < 300;
        }
    }
    if (!ok) {
        std::string errCode, errDesc;
        ExtractXmlTagValue(body, "errorCode", &errCode);
        ExtractXmlTagValue(body, "errorDescription", &errDesc);
        result.status = UpnpStatus::kRejected;
        result.detail = "HTTP " + std::to_string(httpCode) +
                        (errCode.empty() ? "" : (" SOAP " + errCode + " " + errDesc));
        return result;
    }

    g_lastGateway = gw;
    result.mappedPort = port;

    int ipHttp = 0;
    std::string ipBody;
    if (SoapCall(gw, "GetExternalIPAddress", "", &ipHttp, &ipBody) && ipHttp >= 200 && ipHttp < 300) {
        ExtractXmlTagValue(ipBody, "NewExternalIPAddress", &result.externalIp);
    }

    // Sanity check external IP for RFC 1918 / RFC 6598 CGNAT and cross-check against STUN if a socket was given.
    uint32_t extNet = 0;
    const bool validExt = ParseIpv4String(result.externalIp, &extNet);
    if (!validExt || IsPrivateOrCgnatIpv4(extNet)) {
        result.status = UpnpStatus::kCgnatOrDoubleNat;
        result.detail = "router external IP '" + result.externalIp + "' is private or ISP CGNAT";
        return result;
    }

    if (stunSock != nullptr && stunSock->IsOpen()) {
        Endpoint stunEp = {};
        if (QueryStunPublicEndpoint(*stunSock, &stunEp, 500)) {
            result.stunIp = stunEp.IpString();
            if (stunEp.ipv4 != extNet) {
                result.status = UpnpStatus::kCgnatOrDoubleNat;
                result.detail = "router external IP (" + result.externalIp + ") differs from internet STUN IP (" +
                                result.stunIp + ")";
                return result;
            }
        }
    }

    result.status = UpnpStatus::kOk;
    result.detail = "mapped UDP " + std::to_string(port) + " -> " + localIp + ":" + std::to_string(port);
    return result;
}

void UpnpUnmapUdpPort(uint16_t port) {
    if (!g_lastGateway.valid || port == 0) return;
    const std::string args =
        "<NewRemoteHost></NewRemoteHost>"
        "<NewExternalPort>" + std::to_string(port) + "</NewExternalPort>"
        "<NewProtocol>UDP</NewProtocol>";
    int httpCode = 0;
    std::string body;
    SoapCall(g_lastGateway, "DeletePortMapping", args, &httpCode, &body);
    DOTD_LOG("coop: UPnP DeletePortMapping(UDP %u) -> HTTP %d", static_cast<unsigned>(port), httpCode);
    g_lastGateway.valid = false;
}

#endif

}  // namespace dotd::platform::net
