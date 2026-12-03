// webrtc_transport.h - WebRTC DataChannel (ICE/STUN/TURN) transport for 2P P2P co-op.
// Desktop builds use libdatachannel (pure C++17 + MbedTLS + WinHTTP); WebAssembly builds bridge
// directly to the browser's built-in RTCPeerConnection / RTCDataChannel so Desktop <-> Web cross-play works!
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "platform/net/coop_transport.h"

namespace dotd::platform::net {

class WebRtcTransport final : public CoopTransport {
public:
    using PumpFn = void (*)();
    using AbortFn = bool (*)();
    using RoomReadyFn = void (*)(const std::string& roomCode);

    WebRtcTransport();
    ~WebRtcTransport() override;

    // Host: gathers ICE candidates, creates a Room Code on signalUrl, invokes onRoomReady(code),
    // polls for Guest's SDP answer, and opens the unreliable DataChannel ("dotd-d2p1").
    bool ConnectHost(const std::string& signalUrl, const std::string& requestedCode, int timeoutSec,
                     std::string* outRoomCode, RoomReadyFn onRoomReady, PumpFn pumpFn, AbortFn abortFn);

    // Guest: fetches Host's SDP offer for roomCode from signalUrl, gathers ICE candidates, posts SDP answer,
    // and opens the unreliable DataChannel ("dotd-d2p1").
    bool ConnectGuest(const std::string& signalUrl, const std::string& roomCode, int timeoutSec, PumpFn pumpFn,
                      AbortFn abortFn);

    // True if WebRTC support is compiled into this binary (libdatachannel on desktop, browser API on WASM).
    static bool IsSupported();

    bool Send(const void* data, size_t len) override;
    int Recv(void* buf, size_t cap, Endpoint* from) override;
    bool IsOpen() const override;
    std::string PeerLabel() const override;
    void Close() override;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}  // namespace dotd::platform::net
