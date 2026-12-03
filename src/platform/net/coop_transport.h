// coop_transport.h - pluggable packet transport abstraction for 2P P2P co-op (D2P1).
// Two implementations share the exact same lockstep engine in coop_session.cpp:
//   1. UdpTransport    - Direct IP / LAN / UPnP raw UDP (desktop, zero external servers).
//   2. WebRtcTransport - ICE/STUN/TURN WebRTC DataChannel via Room Code signaling
//                        (libdatachannel on desktop + browser RTCPeerConnection on WASM,
//                         enabling NAT/CGNAT hole punching AND Desktop <-> Web cross-play!).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

#include "platform/net/udp_socket.h"

namespace dotd::platform::net {

class CoopTransport {
public:
    virtual ~CoopTransport() = default;

    // Sends a datagram (<= 1200 bytes) to the active peer (or explicit endpoint for UDP pre-accept).
    virtual bool Send(const void* data, size_t len) = 0;
    virtual bool SendTo(const Endpoint& to, const void* data, size_t len) {
        (void)to;
        return Send(data, len);
    }

    // Non-blocking receive: returns >0 bytes read, 0 if no packet available, <0 on fatal close/error.
    // For point-to-point transports (WebRTC), `from` is filled with a stable synthetic endpoint.
    virtual int Recv(void* buf, size_t cap, Endpoint* from) = 0;

    // Locks the active peer endpoint (used by UdpTransport once Guest is accepted; no-op for WebRTC).
    virtual void SetPeer(const Endpoint& peer) { (void)peer; }
    virtual Endpoint Peer() const { return {}; }

    // True while the underlying channel/socket is open and usable.
    virtual bool IsOpen() const = 0;

    // Human-readable peer/channel label for logs (e.g. "192.168.1.5:7777" or "WebRTC(SPY49K)").
    virtual std::string PeerLabel() const = 0;

    // Tears down socket / DataChannel / UPnP mapping cleanly.
    virtual void Close() = 0;
};

// Direct IP / UPnP UDP transport wrapping UdpSocket.
class UdpTransport final : public CoopTransport {
public:
    bool Open(uint16_t localPort) { return m_sock.Open(localPort); }
    uint16_t LocalPort() const { return m_sock.LocalPort(); }
    UdpSocket& Socket() { return m_sock; }

    bool Send(const void* data, size_t len) override {
        return m_peer.Valid() && m_sock.SendTo(m_peer, data, len);
    }
    bool SendTo(const Endpoint& to, const void* data, size_t len) override {
        return m_sock.SendTo(to, data, len);
    }
    int Recv(void* buf, size_t cap, Endpoint* from) override {
        return m_sock.RecvFrom(buf, cap, from);
    }
    void SetPeer(const Endpoint& peer) override { m_peer = peer; }
    Endpoint Peer() const override { return m_peer; }
    bool IsOpen() const override { return m_sock.IsOpen(); }
    std::string PeerLabel() const override { return m_peer.ToString(); }
    void Close() override {
        m_sock.Close();
        m_peer = {};
    }

private:
    UdpSocket m_sock;
    Endpoint m_peer = {};
};

}  // namespace dotd::platform::net
