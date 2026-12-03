// coop_replay.cpp - see coop_replay.h.
#include "platform/net/coop_replay.h"

#include <algorithm>
#include <cstring>

#include "platform/net/save_bundle.h"

namespace dotd::platform::net {
namespace {

constexpr uint8_t kRejoinMagic[4] = {'D', '2', 'R', 'J'};
constexpr uint32_t kRejoinFormatVersion = 1u;
constexpr size_t kRunEntryBytes = 2u + sizeof(CompactPad) * 2u + 2u;  // count(2) + p1(10) + p2(10) + hz(1) + flags(1)

void PutU16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
}

void PutU32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
}

bool GetU16(const std::vector<uint8_t>& in, size_t* pos, uint16_t* out) {
    if (*pos + 2u > in.size()) return false;
    *out = static_cast<uint16_t>(in[*pos]) | (static_cast<uint16_t>(in[*pos + 1u]) << 8);
    *pos += 2u;
    return true;
}

bool GetU32(const std::vector<uint8_t>& in, size_t* pos, uint32_t* out) {
    if (*pos + 4u > in.size()) return false;
    *out = static_cast<uint32_t>(in[*pos]) | (static_cast<uint32_t>(in[*pos + 1u]) << 8) |
           (static_cast<uint32_t>(in[*pos + 2u]) << 16) | (static_cast<uint32_t>(in[*pos + 3u]) << 24);
    *pos += 4u;
    return true;
}

}  // namespace

bool IsRejoinBundle(const std::vector<uint8_t>& bytes) {
    return bytes.size() >= 4u && std::memcmp(bytes.data(), kRejoinMagic, 4u) == 0;
}

bool PackRejoinBundle(uint32_t targetFrame, const std::vector<uint8_t>& initialSaveBytes, uint32_t initialSaveCrc,
                      const std::vector<RecordedFrame>& history, std::vector<uint8_t>* outBytes, uint32_t* outCrc32) {
    if (!outBytes || !outCrc32) return false;
    if (targetFrame > history.size() || targetFrame > kMaxRecordedFrames) return false;
    if (initialSaveBytes.size() > kMaxSaveBundleBytes) return false;

    // First pass: encode RLE runs of consecutive identical RecordedFrames.
    std::vector<uint8_t> rle;
    rle.reserve(std::min<size_t>(targetFrame * 8u, 256u * 1024u));
    uint32_t runCount = 0;
    uint32_t idx = 0;
    while (idx < targetFrame) {
        const RecordedFrame& cur = history[idx];
        uint16_t run = 1;
        while (idx + run < targetFrame && run < 65535u && history[idx + run] == cur) {
            ++run;
        }
        PutU16(rle, run);
        const size_t base = rle.size();
        rle.resize(base + sizeof(CompactPad) * 2u + 2u);
        std::memcpy(rle.data() + base, &cur.p1, sizeof(CompactPad));
        std::memcpy(rle.data() + base + sizeof(CompactPad), &cur.p2, sizeof(CompactPad));
        rle[base + sizeof(CompactPad) * 2u] = cur.hz;
        rle[base + sizeof(CompactPad) * 2u + 1u] = cur.flags;
        ++runCount;
        idx += run;
    }

    const size_t totalSize = 24u + initialSaveBytes.size() + rle.size();
    if (totalSize > kMaxRejoinBundleBytes) return false;

    outBytes->clear();
    outBytes->reserve(totalSize);
    outBytes->insert(outBytes->end(), kRejoinMagic, kRejoinMagic + 4u);
    PutU32(*outBytes, kRejoinFormatVersion);
    PutU32(*outBytes, targetFrame);
    PutU32(*outBytes, static_cast<uint32_t>(initialSaveBytes.size()));
    PutU32(*outBytes, initialSaveCrc);
    PutU32(*outBytes, runCount);
    outBytes->insert(outBytes->end(), initialSaveBytes.begin(), initialSaveBytes.end());
    outBytes->insert(outBytes->end(), rle.begin(), rle.end());

    *outCrc32 = Crc32(outBytes->data(), outBytes->size());
    return true;
}

bool UnpackRejoinBundle(const std::vector<uint8_t>& bytes, uint32_t expectedCrc32, uint32_t* outTargetFrame,
                        std::vector<uint8_t>* outInitialSaveBytes, uint32_t* outInitialSaveCrc,
                        std::vector<RecordedFrame>* outHistory) {
    if (!outTargetFrame || !outInitialSaveBytes || !outInitialSaveCrc || !outHistory) return false;
    if (!IsRejoinBundle(bytes) || bytes.size() < 24u || bytes.size() > kMaxRejoinBundleBytes) return false;
    if (Crc32(bytes.data(), bytes.size()) != expectedCrc32) return false;

    size_t pos = 4u;
    uint32_t version = 0, targetFrame = 0, saveSize = 0, saveCrc = 0, runCount = 0;
    if (!GetU32(bytes, &pos, &version) || version != kRejoinFormatVersion) return false;
    if (!GetU32(bytes, &pos, &targetFrame) || targetFrame > kMaxRecordedFrames) return false;
    if (!GetU32(bytes, &pos, &saveSize) || saveSize > kMaxSaveBundleBytes) return false;
    if (!GetU32(bytes, &pos, &saveCrc)) return false;
    if (!GetU32(bytes, &pos, &runCount)) return false;
    if (pos + saveSize + static_cast<size_t>(runCount) * kRunEntryBytes != bytes.size()) return false;

    outInitialSaveBytes->assign(bytes.begin() + static_cast<std::ptrdiff_t>(pos),
                                bytes.begin() + static_cast<std::ptrdiff_t>(pos + saveSize));
    pos += saveSize;

    outHistory->clear();
    outHistory->reserve(targetFrame);
    for (uint32_t r = 0; r < runCount; ++r) {
        uint16_t run = 0;
        if (!GetU16(bytes, &pos, &run) || run == 0) return false;
        if (pos + sizeof(CompactPad) * 2u + 2u > bytes.size()) return false;
        RecordedFrame f = {};
        std::memcpy(&f.p1, bytes.data() + pos, sizeof(CompactPad));
        std::memcpy(&f.p2, bytes.data() + pos + sizeof(CompactPad), sizeof(CompactPad));
        f.hz = bytes[pos + sizeof(CompactPad) * 2u];
        f.flags = bytes[pos + sizeof(CompactPad) * 2u + 1u];
        pos += sizeof(CompactPad) * 2u + 2u;
        if (outHistory->size() + run > targetFrame) return false;
        for (uint16_t k = 0; k < run; ++k) outHistory->push_back(f);
    }
    if (outHistory->size() != targetFrame) return false;

    *outTargetFrame = targetFrame;
    *outInitialSaveCrc = saveCrc;
    return true;
}

}  // namespace dotd::platform::net
