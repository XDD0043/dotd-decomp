// coop_replay.h - compact RLE-encoded frame input log for deterministic Co-op Hot Rejoin and gameplay replays.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

#include "platform/net/coop_protocol.h"

namespace dotd::platform::net {

constexpr uint8_t kRecordedFlagSoloAi = 1u;  // Host continued in Solo AI mode (Port 1 disconnected)
constexpr size_t kMaxRecordedFrames = 216000u;  // ~1 hour @ 60 Hz (~4.7 MB raw in RAM)
constexpr size_t kMaxRejoinBundleBytes = 12u * 1024u * 1024u;  // 12 MiB cap (save + RLE history)

struct RecordedFrame {
    CompactPad p1;
    CompactPad p2;
    uint8_t hz;
    uint8_t flags;

    bool operator==(const RecordedFrame& o) const {
        return hz == o.hz && flags == o.flags && p1.digital1 == o.p1.digital1 && p1.digital2 == o.p1.digital2 &&
               p1.rx == o.p1.rx && p1.ry == o.p1.ry && p1.lx == o.p1.lx && p1.ly == o.p1.ly && p1.l2 == o.p1.l2 &&
               p1.r2 == o.p1.r2 && p2.digital1 == o.p2.digital1 && p2.digital2 == o.p2.digital2 && p2.rx == o.p2.rx &&
               p2.ry == o.p2.ry && p2.lx == o.p2.lx && p2.ly == o.p2.ly && p2.l2 == o.p2.l2 && p2.r2 == o.p2.r2;
    }
};

bool IsRejoinBundle(const std::vector<uint8_t>& bytes);

// Packs initialSaveBytes + RLE(history[0..targetFrame-1]) into a self-contained "D2RJ" bundle with CRC32.
bool PackRejoinBundle(uint32_t targetFrame, const std::vector<uint8_t>& initialSaveBytes, uint32_t initialSaveCrc,
                      const std::vector<RecordedFrame>& history, std::vector<uint8_t>* outBytes, uint32_t* outCrc32);

// Verifies CRC32 and unpacks a "D2RJ" bundle back into initialSaveBytes + expanded RecordedFrame history.
bool UnpackRejoinBundle(const std::vector<uint8_t>& bytes, uint32_t expectedCrc32, uint32_t* outTargetFrame,
                        std::vector<uint8_t>* outInitialSaveBytes, uint32_t* outInitialSaveCrc,
                        std::vector<RecordedFrame>* outHistory);

}  // namespace dotd::platform::net
