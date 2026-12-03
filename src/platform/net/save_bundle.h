// save_bundle.h - packs Host's SaveDataRoot() into a deterministic byte blob for Guest handshake,
// and unpacks it into a temporary directory on Guest (never overwriting Guest's real saves).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace dotd::platform::net {

constexpr size_t kMaxSaveBundleBytes = 4u * 1024u * 1024u;  // 4 MiB safety cap

uint32_t Crc32(const void* data, size_t bytes);

// Packs all files under `rootDir` (sorted by relative path). Missing/empty folder packs cleanly as 0 files.
bool PackSaveFolder(const std::string& rootDir, std::vector<uint8_t>* outBytes, uint32_t* outCrc32);

// Verifies CRC32 + header, validates relative paths (no ".."/drive roots), clears `destDir`, and writes files.
bool UnpackSaveFolder(const std::vector<uint8_t>& bytes, uint32_t expectedCrc32, const std::string& destDir);

// Creates a unique temp save directory for Guest (`<temp>/dotd-coop-guest-<pid>-<nonce>`) and cleans it on exit.
std::string CreateGuestTempSaveDir();
void CleanupGuestTempSaveDir(const std::string& dir);

}  // namespace dotd::platform::net
