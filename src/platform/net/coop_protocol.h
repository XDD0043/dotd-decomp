// coop_protocol.h - wire protocol definitions for 2P deterministic P2P co-op (D2P1).
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "platform/cell/pad.h"

namespace dotd::platform::net {

constexpr uint32_t kCoopMagic = 0x31503244u;  // 'D2P1'
constexpr uint16_t kCoopProtocolVersion = 1u;
constexpr uint16_t kSaveChunkMaxBytes = 1024u;
constexpr uint32_t kSyncCheckIntervalFrames = 30u;  // 0.5 s at 60 Hz

enum class MsgType : uint8_t {
    kHello = 1,
    kWelcome = 2,
    kSaveChunk = 3,
    kSaveAck = 4,
    kStartGo = 5,
    kInputFrame = 6,
    kLoadBarrier = 7,
    kPing = 8,
    kPong = 9,
    kSyncDiag = 10,
    kGoodbye = 11,
};

#pragma pack(push, 1)
struct PacketHeader {
    uint32_t magic;
    uint16_t version;
    uint8_t type;
    uint8_t flags;
    uint32_t sessionId;
};

struct HelloPacket {
    PacketHeader hdr;
    uint32_t buildTag;
    uint8_t requestedDelay;
    uint8_t reserved[3];
};

struct WelcomePacket {
    PacketHeader hdr;
    uint32_t buildTag;
    uint8_t accepted;     // 1 = ok, 0 = rejected (buildTag mismatch)
    uint8_t delayFrames;
    uint8_t language;
    uint8_t enterButton;
    uint32_t saveTotalBytes;
    uint32_t saveCrc32;
    uint16_t saveChunkCount;
    uint8_t fpsMode;      // Config::CoopFpsMode (0=lock60, 1=lock30, 2=auto60, 3=auto120)
    uint8_t initialHz;    // initial tick rate (30 or 60)
};

struct SaveChunkPacket {
    PacketHeader hdr;
    uint16_t chunkIndex;
    uint16_t chunkLen;
    uint8_t data[kSaveChunkMaxBytes];
};

struct SaveAckPacket {
    PacketHeader hdr;
    uint16_t chunkIndex;
    uint8_t complete;  // 1 = all chunks verified and unpacked
    uint8_t reserved;
};

struct StartGoPacket {
    PacketHeader hdr;
    uint8_t ack;  // 0 = ready, 1 = acknowledged peer ready
    uint8_t reserved[3];
};

struct CompactPad {
    uint16_t digital1;  // CellPadData.button[2]
    uint16_t digital2;  // CellPadData.button[3]
    uint8_t rx, ry;     // button[4..5] (centre 128)
    uint8_t lx, ly;     // button[6..7] (centre 128)
    uint8_t l2, r2;     // button[18..19] analog triggers (0..255)
};

struct InputPacket {
    PacketHeader hdr;
    uint32_t latestFrame;
    uint8_t frameCount;       // 1..4 (frames[i] is for latestFrame - i)
    uint8_t localFps;         // sender's displayed local FPS (0..240)
    uint8_t localCapFpsDiv2;  // sender's pure CPU+GPU FPS headroom / 2 (0..500 FPS), excluding pacing & net waits
    uint8_t targetHz;         // Host->Guest: scheduled target Hz (30/60/120/240), 0 = none
    uint32_t rateSwitchFrame; // Host->Guest: exact simFrame at which targetHz activates
    CompactPad frames[4];
    uint32_t syncFrame;
    uint64_t syncHash;
};

struct LoadBarrierPacket {
    PacketHeader hdr;
    uint32_t frame;
    uint32_t barrierId;
};

struct PingPacket {
    PacketHeader hdr;
    uint64_t timestampUs;
};

struct SyncDiagPacket {
    PacketHeader hdr;
    uint32_t frame;
    uint64_t hRng;
    uint64_t hHeroes;
    uint64_t hWorld;
    float hero0Pos[3];
    float hero1Pos[3];
};

struct GoodbyePacket {
    PacketHeader hdr;
    uint8_t reason;  // 0 = normal exit, 1 = desync abort, 2 = user cancel
    uint8_t reserved[3];
};
#pragma pack(pop)

static_assert(sizeof(PacketHeader) == 12, "PacketHeader size");
static_assert(sizeof(CompactPad) == 10, "CompactPad size");
static_assert(sizeof(InputPacket) == 76, "InputPacket size");

inline CompactPad NeutralCompactPad() { return {0u, 0u, 128u, 128u, 128u, 128u, 0u, 0u}; }

inline CompactPad EncodeCompactPad(const uint16_t words[24]) {
    CompactPad p = {};
    p.digital1 = words[CELL_PAD_BTN_OFFSET_DIGITAL1];
    p.digital2 = words[CELL_PAD_BTN_OFFSET_DIGITAL2];
    p.rx = static_cast<uint8_t>(words[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X] & 0xffu);
    p.ry = static_cast<uint8_t>(words[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y] & 0xffu);
    p.lx = static_cast<uint8_t>(words[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X] & 0xffu);
    p.ly = static_cast<uint8_t>(words[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y] & 0xffu);
    p.l2 = static_cast<uint8_t>(words[18] & 0xffu);
    p.r2 = static_cast<uint8_t>(words[19] & 0xffu);
    if ((p.digital2 & CELL_PAD_CTRL_L2) != 0 && p.l2 == 0) p.l2 = 255u;
    if ((p.digital2 & CELL_PAD_CTRL_R2) != 0 && p.r2 == 0) p.r2 = 255u;
    return p;
}

inline void DecodeCompactPad(const CompactPad& p, uint16_t words[24]) {
    std::memset(words, 0, sizeof(uint16_t) * 24);
    words[CELL_PAD_BTN_OFFSET_DIGITAL1] = p.digital1;
    words[CELL_PAD_BTN_OFFSET_DIGITAL2] = p.digital2;
    words[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_X] = p.rx;
    words[CELL_PAD_BTN_OFFSET_ANALOG_RIGHT_Y] = p.ry;
    words[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_X] = p.lx;
    words[CELL_PAD_BTN_OFFSET_ANALOG_LEFT_Y] = p.ly;
    // Reconstruct digital pressure words deterministically, matching sdl/app.cpp ReadGamepad().
    if (p.digital1 & CELL_PAD_CTRL_RIGHT) words[8] = 255;
    if (p.digital1 & CELL_PAD_CTRL_LEFT) words[9] = 255;
    if (p.digital1 & CELL_PAD_CTRL_UP) words[10] = 255;
    if (p.digital1 & CELL_PAD_CTRL_DOWN) words[11] = 255;
    if (p.digital2 & CELL_PAD_CTRL_TRIANGLE) words[12] = 255;
    if (p.digital2 & CELL_PAD_CTRL_CIRCLE) words[13] = 255;
    if (p.digital2 & CELL_PAD_CTRL_CROSS) words[14] = 255;
    if (p.digital2 & CELL_PAD_CTRL_SQUARE) words[15] = 255;
    if (p.digital2 & CELL_PAD_CTRL_L1) words[16] = 255;
    if (p.digital2 & CELL_PAD_CTRL_R1) words[17] = 255;
    words[18] = p.l2;
    words[19] = p.r2;
}

inline uint64_t Fnv1a64Init() { return 14695981039346656037ull; }
inline uint64_t Fnv1a64Mix(uint64_t h, const void* data, size_t bytes) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < bytes; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}
template <typename T>
inline uint64_t Fnv1a64Value(uint64_t h, const T& v) {
    return Fnv1a64Mix(h, &v, sizeof(T));
}

}  // namespace dotd::platform::net
