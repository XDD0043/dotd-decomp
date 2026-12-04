// pack_cache.h - Native Android site/ asset downloader & content-addressed disk cache (pack/manifest.json v2).
//
// Reuses the exact Cloudflare Pages / static site folder format produced by dotd/web/make_site.py:
//   - pack/manifest.json (version 2: streams + files with zstd blobs, delta prefixes, videos, and music heads)
//   - pack/usrdir.manifest (virtual directory listing so Stat/List cost zero network requests)
//   - pack/s/<stream>.<n> (immutable hashed stream parts)
//
// Backwards-compatible: if a local USRDIR/GAME.KP3 already exists on disk (e.g. adb push), stays inactive unless
// DOTD_PACK_FORCE=1 is set, so existing developer installs incur zero overhead.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "platform/hostfs.h"

namespace dotd::platform::pack_cache {

struct Stats {
    bool active = false;          // true = remote pack cache mode; false = local USRDIR mode
    bool offlineMode = false;     // true = booted from cached manifest while offline
    bool downloadingAll = false;  // true = "Download All for Offline" is running
    bool busy = false;            // true = any lane currently downloading
    int cachedFiles = 0;
    int totalFiles = 0;
    uint64_t cachedBytes = 0;     // uncompressed bytes cached on disk
    uint64_t totalBytes = 0;      // total uncompressed bytes across all cacheable files
    int activeQueued = 0;
    std::string activePath;
    uint64_t activeGot = 0;
    uint64_t activeTotal = 0;
    std::string baseUrl;
    std::string error;
};

// Initializes the pack cache during startup (called from main.cpp on Android right after LoadConfig).
// If <usrdir>/GAME.KP3 exists locally and DOTD_PACK_FORCE != 1, stays inactive and returns true immediately.
// Otherwise fetches/loads manifest.json + usrdir.manifest, runs stale/partial blob GC, starts 2 worker threads,
// and waits for the minimal boot set (GAME.KP3, EBOOT.elf, 00GLC.KP3, LVL000) to be ready.
bool Init(const std::string& usrdir, const std::string& cacheRoot, const std::string& baseUrl);

// Stops worker threads cleanly (called at process exit).
void Shutdown();

// True when Remote Pack Cache mode is active (local USRDIR is absent or DOTD_PACK_FORCE=1).
bool IsActive();

// ---- hostfs integration (called from platform/hostfs.cpp on Android) ---------------------------------
// All functions return false / nullptr if `fullPath` is outside the configured usrdir or not in the manifest.
bool Stat(const std::string& fullPath, hostfs::Info* info);
bool List(const std::string& fullDir, std::vector<std::string>* names);

struct VirtualFile;
// Opens a file from the pack cache (or streams an uncached video/music-head).
// Sets *handled = true if the path belongs to the pack cache (even on error).
// If the file is cached locally on disk as a plain file, writes *localPathOut and returns nullptr so hostfs opens it natively.
VirtualFile* OpenVirtual(const std::string& fullPath, bool* handled, std::string* localPathOut);
size_t ReadVirtual(VirtualFile* vf, void* buffer, size_t bytes);
bool SeekVirtual(VirtualFile* vf, uint64_t position);
void CloseVirtual(VirtualFile* vf);

// Opens a file as a standard C FILE* (uses fopen on cached blobs/videos, or Bionic funopen() for streamed videos / music heads).
std::FILE* OpenStdio(const std::string& fullPath, bool* handled);

// ---- UI controls (called from Android settings menu via JNI) -----------------------------------------
void SetBaseUrl(const std::string& url);
std::string GetBaseUrl();
void StartDownloadAll();
void PauseDownloadAll();
bool ClearCache();
Stats GetStats();

// ---- JNI HTTP streaming hook (called from DotdPackHttp.java during httpStreamToNative) ---------------
bool OnHttpChunk(intptr_t ctxPtr, const uint8_t* data, size_t len);

// ---- Optional HTTP transport hooks (wired to Java DotdPackHttp on Android, or local files in unit tests)
using HttpFetchFn = bool (*)(const std::string& url, std::vector<uint8_t>* out, int* httpStatus);
using HttpStreamFn = bool (*)(const std::string& url, intptr_t ctxPtr, int* httpStatus);
using ProgressFn = void (*)(const char* phase, const char* detail, uint64_t doneBytes, uint64_t totalBytes,
                            int cachedFiles, int totalFiles, bool downloadingAll);

void SetTransportHooks(HttpFetchFn fetchFn, HttpStreamFn streamFn, ProgressFn progressFn);

}  // namespace dotd::platform::pack_cache
