// pack_cache.cpp - Native Android site/ asset downloader & content-addressed disk cache (see pack_cache.h).
#include "platform/android/pack_cache.h"

#if defined(__ANDROID__) || defined(DOTD_PACK_CACHE_TEST)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "platform/log.h"

#if defined(DOTD_HAVE_ZSTD) && DOTD_HAVE_ZSTD
#define ZSTD_STATIC_LINKING_ONLY
#include "zstd.h"
#endif

namespace dotd::platform::pack_cache {
namespace {

namespace fs = std::filesystem;

// ---- Manifest v2 data model -------------------------------------------------------------------------

struct StreamInfo {
    uint64_t totalSize = 0;
    uint64_t partSize = 0;
    uint64_t firstSize = 0;
};

struct Loc {
    std::string stream;
    uint64_t offset = 0;
    uint64_t length = 0;
    bool valid() const { return !stream.empty() && length > 0; }
};

struct DeltaInfo {
    std::string base;
    uint64_t zsize = 0;
    Loc loc;
};

struct FileEntry {
    std::string path;   // canonical relative path from manifest (e.g. "LVL010/LVL010.KP3")
    uint64_t size = 0;
    uint64_t zsize = 0;
    int64_t mtime = 0;
    uint64_t head = 0;  // non-zero for MUSIC/*.RWS (only first `head` bytes exist in stream; rest are zeros)
    std::string blob;   // 20-hex zstd-compressed blob id
    std::string store;  // 20-hex raw stored video/voice id
    bool isRaw = false;
    bool isVideo = false;
    bool isMusic = false;
    Loc loc;
    bool hasDelta = false;
    DeltaInfo delta;

    // Content-addressed cache key inside pack-cache/blobs/.
    std::string cacheId() const {
        if (!blob.empty()) return blob;
        if (!store.empty()) return store;
        if (loc.valid()) {
            return "m_" + loc.stream + "_" + std::to_string(loc.offset);
        }
        return std::string();
    }
    uint64_t cachedDiskSize() const {
        if (head > 0) return std::min(head, size);
        return size;
    }
};

struct QueueItem {
    std::string path;
    std::string cacheId;
    int priority = 50;  // 0=urgent, 10=boot, 15=frontend, 20=curLevel, 30=nextLevel, 40=nextVideo, 50=downloadAll
    uint64_t order = 0;
    int tries = 0;
    std::chrono::steady_clock::time_point readyAt = std::chrono::steady_clock::time_point::min();
};

struct ActiveItem {
    std::string path;
    uint64_t got = 0;
    uint64_t total = 0;
    int priority = 0;
};

// ---- Minimal strict JSON parser for pack/manifest.json v2 -------------------------------------------

struct JsonVal {
    enum Type { kNull, kBool, kNum, kStr, kArr, kObj } type = kNull;
    bool b = false;
    double num = 0.0;
    int64_t i64 = 0;
    std::string str;
    std::vector<JsonVal> arr;
    std::map<std::string, JsonVal> obj;

    const JsonVal* get(const char* key) const {
        if (type != kObj) return nullptr;
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }
};

class JsonParser {
public:
    explicit JsonParser(const char* data, size_t len) : p_(data), end_(data + len) {}

    bool Parse(JsonVal* out) {
        SkipWs();
        if (!ParseValue(out)) return false;
        SkipWs();
        return p_ == end_;
    }

private:
    const char* p_;
    const char* end_;

    void SkipWs() {
        while (p_ < end_ && (*p_ == ' ' || *p_ == '\t' || *p_ == '\r' || *p_ == '\n')) ++p_;
    }

    bool ParseValue(JsonVal* out) {
        SkipWs();
        if (p_ >= end_) return false;
        const char c = *p_;
        if (c == '{') return ParseObject(out);
        if (c == '[') return ParseArray(out);
        if (c == '"') {
            out->type = JsonVal::kStr;
            return ParseString(&out->str);
        }
        if (c == 't' && end_ - p_ >= 4 && std::memcmp(p_, "true", 4) == 0) {
            p_ += 4;
            out->type = JsonVal::kBool;
            out->b = true;
            return true;
        }
        if (c == 'f' && end_ - p_ >= 5 && std::memcmp(p_, "false", 5) == 0) {
            p_ += 5;
            out->type = JsonVal::kBool;
            out->b = false;
            return true;
        }
        if (c == 'n' && end_ - p_ >= 4 && std::memcmp(p_, "null", 4) == 0) {
            p_ += 4;
            out->type = JsonVal::kNull;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(out);
        return false;
    }

    bool ParseString(std::string* out) {
        if (p_ >= end_ || *p_ != '"') return false;
        ++p_;
        out->clear();
        while (p_ < end_) {
            char c = *p_++;
            if (c == '"') return true;
            if (c == '\\') {
                if (p_ >= end_) return false;
                char esc = *p_++;
                switch (esc) {
                    case '"': out->push_back('"'); break;
                    case '\\': out->push_back('\\'); break;
                    case '/': out->push_back('/'); break;
                    case 'b': out->push_back('\b'); break;
                    case 'f': out->push_back('\f'); break;
                    case 'n': out->push_back('\n'); break;
                    case 'r': out->push_back('\r'); break;
                    case 't': out->push_back('\t'); break;
                    case 'u': {
                        if (end_ - p_ < 4) return false;
                        unsigned code = 0;
                        for (int i = 0; i < 4; ++i) {
                            char h = p_[i];
                            code <<= 4;
                            if (h >= '0' && h <= '9') code |= (h - '0');
                            else if (h >= 'a' && h <= 'f') code |= (h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') code |= (h - 'A' + 10);
                            else return false;
                        }
                        p_ += 4;
                        if (code < 0x80) out->push_back(static_cast<char>(code));
                        else if (code < 0x800) {
                            out->push_back(static_cast<char>(0xc0 | (code >> 6)));
                            out->push_back(static_cast<char>(0x80 | (code & 0x3f)));
                        } else {
                            out->push_back(static_cast<char>(0xe0 | (code >> 12)));
                            out->push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
                            out->push_back(static_cast<char>(0x80 | (code & 0x3f)));
                        }
                        break;
                    }
                    default: return false;
                }
            } else {
                out->push_back(c);
            }
        }
        return false;
    }

    bool ParseNumber(JsonVal* out) {
        const char* start = p_;
        if (*p_ == '-') ++p_;
        bool isFloat = false;
        while (p_ < end_ && *p_ >= '0' && *p_ <= '9') ++p_;
        if (p_ < end_ && *p_ == '.') {
            isFloat = true;
            ++p_;
            while (p_ < end_ && *p_ >= '0' && *p_ <= '9') ++p_;
        }
        if (p_ < end_ && (*p_ == 'e' || *p_ == 'E')) {
            isFloat = true;
            ++p_;
            if (p_ < end_ && (*p_ == '+' || *p_ == '-')) ++p_;
            while (p_ < end_ && *p_ >= '0' && *p_ <= '9') ++p_;
        }
        if (p_ == start) return false;
        std::string tmp(start, static_cast<size_t>(p_ - start));
        out->type = JsonVal::kNum;
        if (isFloat) {
            out->num = std::strtod(tmp.c_str(), nullptr);
            out->i64 = static_cast<int64_t>(out->num);
        } else {
            out->i64 = std::strtoll(tmp.c_str(), nullptr, 10);
            out->num = static_cast<double>(out->i64);
        }
        return true;
    }

    bool ParseArray(JsonVal* out) {
        ++p_;
        out->type = JsonVal::kArr;
        out->arr.clear();
        SkipWs();
        if (p_ < end_ && *p_ == ']') {
            ++p_;
            return true;
        }
        while (p_ < end_) {
            JsonVal elem;
            if (!ParseValue(&elem)) return false;
            out->arr.push_back(std::move(elem));
            SkipWs();
            if (p_ >= end_) return false;
            if (*p_ == ']') {
                ++p_;
                return true;
            }
            if (*p_ != ',') return false;
            ++p_;
        }
        return false;
    }

    bool ParseObject(JsonVal* out) {
        ++p_;
        out->type = JsonVal::kObj;
        out->obj.clear();
        SkipWs();
        if (p_ < end_ && *p_ == '}') {
            ++p_;
            return true;
        }
        while (p_ < end_) {
            SkipWs();
            std::string key;
            if (!ParseString(&key)) return false;
            SkipWs();
            if (p_ >= end_ || *p_ != ':') return false;
            ++p_;
            JsonVal val;
            if (!ParseValue(&val)) return false;
            out->obj.emplace(std::move(key), std::move(val));
            SkipWs();
            if (p_ >= end_) return false;
            if (*p_ == '}') {
                ++p_;
                return true;
            }
            if (*p_ != ',') return false;
            ++p_;
        }
        return false;
    }
};

// ---- Helpers ----------------------------------------------------------------------------------------

std::string ToLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string NormalizeSlashes(std::string s) {
    for (char& c : s) {
        if (c == '\\') c = '/';
    }
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

bool IsHex20(const std::string& s) {
    if (s.size() != 20) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

// Matches either a 20-hex SHA-1 blob/store name or a music cache key "m_<20-hex>_<digits>".
bool IsManagedCacheId(const std::string& id) {
    if (IsHex20(id)) return true;
    if (id.size() > 23 && id[0] == 'm' && id[1] == '_' && id[22] == '_' && IsHex20(id.substr(2, 20))) {
        for (size_t i = 23; i < id.size(); ++i) {
            if (id[i] < '0' || id[i] > '9') return false;
        }
        return true;
    }
    return false;
}

bool ParseLoc(const JsonVal* v, Loc* out) {
    if (!v || v->type != JsonVal::kArr || v->arr.size() < 3) return false;
    if (v->arr[0].type != JsonVal::kStr || v->arr[1].type != JsonVal::kNum || v->arr[2].type != JsonVal::kNum)
        return false;
    out->stream = v->arr[0].str;
    out->offset = static_cast<uint64_t>(std::max<int64_t>(0, v->arr[1].i64));
    out->length = static_cast<uint64_t>(std::max<int64_t>(0, v->arr[2].i64));
    return true;
}

bool WriteFileAtomic(const fs::path& dst, const void* data, size_t len) {
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    const fs::path tmp = dst.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        if (len > 0) out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(len));
        out.flush();
        if (!out.good()) return false;
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        fs::remove(dst, ec);
        ec.clear();
        fs::rename(tmp, dst, ec);
        if (ec) {
            fs::remove(tmp, ec);
            return false;
        }
    }
    return true;
}

bool ReadWholeFile(const fs::path& path, std::vector<uint8_t>* out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const auto sz = in.tellg();
    if (sz < 0) return false;
    in.seekg(0, std::ios::beg);
    out->resize(static_cast<size_t>(sz));
    if (sz > 0 && !in.read(reinterpret_cast<char*>(out->data()), sz)) return false;
    return true;
}

// ---- Global pack cache state ------------------------------------------------------------------------

std::mutex g_mutex;
std::condition_variable g_cv;

bool g_active = false;
bool g_offlineMode = false;
bool g_shutdown = false;
bool g_downloadingAll = false;
std::atomic<bool> g_cancelBg{false};

std::string g_usrdir;       // normalized, no trailing slash
std::string g_usrdirLower;
fs::path g_cacheRoot;       // <extFilesDir>/pack-cache
fs::path g_blobsDir;        // <extFilesDir>/pack-cache/blobs
std::string g_baseUrl = "https://spyro-dotd.pages.dev";
std::string g_lastError;

// Parsed manifest v2
std::vector<std::string> g_levels;
std::unordered_map<std::string, StreamInfo> g_streams;
std::unordered_map<std::string, FileEntry> g_files;       // canonical path -> entry
std::unordered_map<std::string, std::string> g_lowerPath; // lowercase rel path -> canonical path
std::unordered_map<std::string, std::vector<std::string>> g_dirs;  // lowercase dir ("", "lvl010", ...) -> child names
std::unordered_set<std::string> g_dirSet;                 // lowercase dir paths
std::vector<std::string> g_storyPaths;

// Cache inventory & download queues
std::unordered_set<std::string> g_have;         // cacheIds with .ok marker on disk
std::deque<QueueItem> g_queue;
std::unordered_map<std::string, ActiveItem> g_activeMap;  // cacheId -> active progress
uint64_t g_nextOrder = 0;

// Smart prefetch tracking (mirrors pack-worker.js)
std::string g_lang;
std::string g_level;
std::string g_voice;
int g_furthestStory = -1;
std::vector<std::string> g_bootPaths;
bool g_bootDone = false;

// In-memory 4-part LRU cache for shared small streams & on-demand video streaming
struct CachedPart {
    std::string key;
    std::vector<uint8_t> data;
};
constexpr size_t kMaxCachedParts = 6;
std::mutex g_partMutex;
std::list<CachedPart> g_partLru;

// Workers
std::thread g_workers[2];
bool g_workersStarted = false;

// Transport & UI hooks
HttpFetchFn g_httpFetch = nullptr;
HttpStreamFn g_httpStream = nullptr;
ProgressFn g_progressCb = nullptr;
std::chrono::steady_clock::time_point g_lastProgressReport = std::chrono::steady_clock::time_point::min();

// Front-end videos (identical order to pack-worker.js)
const char* const kFrontEndVideos[] = {
    "MOVIE/00/PS3_005.VID", "MOVIE/06/PS3_065.VID", "MOVIE/07/PS3_071.VID",
    "MOVIE/07/PS3_072.VID", "MOVIE/07/PS3_073.VID", "MOVIE/00/PS3_003.VID", "MOVIE/00/PS3_004.VID",
};

// ---- Streaming HTTP chunk context -------------------------------------------------------------------

struct StreamChunkCtx {
    std::function<bool(const uint8_t*, size_t)> onChunk;
};

// ---- Internal manifest / directory / queue helpers (caller holds g_mutex where noted) ---------------

std::string PackBaseUrlLocked() {
    std::string u = g_baseUrl;
    while (!u.empty() && u.back() == '/') u.pop_back();
    return u + "/pack/";
}

bool RelPathFromHost(const std::string& fullPath, std::string* relOut) {
    if (g_usrdir.empty()) return false;
    std::string norm = NormalizeSlashes(fullPath);
    if (norm.size() < g_usrdir.size()) return false;
    if (ToLower(norm.substr(0, g_usrdir.size())) != g_usrdirLower) return false;
    if (norm.size() == g_usrdir.size()) {
        relOut->clear();
        return true;
    }
    if (norm[g_usrdir.size()] != '/') return false;
    *relOut = norm.substr(g_usrdir.size() + 1);
    while (!relOut->empty() && relOut->front() == '/') relOut->erase(relOut->begin());
    return true;
}

void RegisterPathInDirsLocked(const std::string& relPath) {
    g_dirSet.insert("");
    size_t pos = 0;
    std::string curDir;
    while (true) {
        const size_t slash = relPath.find('/', pos);
        const std::string seg = (slash == std::string::npos) ? relPath.substr(pos) : relPath.substr(pos, slash - pos);
        if (!seg.empty()) {
            const std::string dirKey = ToLower(curDir);
            auto& children = g_dirs[dirKey];
            const std::string segLow = ToLower(seg);
            bool exists = false;
            for (const auto& existing : children) {
                if (ToLower(existing) == segLow) {
                    exists = true;
                    break;
                }
            }
            if (!exists) children.push_back(seg);
        }
        if (slash == std::string::npos) break;
        curDir = curDir.empty() ? seg : (curDir + "/" + seg);
        g_dirSet.insert(ToLower(curDir));
        pos = slash + 1;
    }
}

bool ParseManifestLocked(const std::vector<uint8_t>& jsonBytes) {
    JsonVal root;
    JsonParser parser(reinterpret_cast<const char*>(jsonBytes.data()), jsonBytes.size());
    if (!parser.Parse(&root) || root.type != JsonVal::kObj) return false;
    const JsonVal* ver = root.get("version");
    if (!ver || ver->type != JsonVal::kNum || ver->i64 != 2) return false;
    const JsonVal* streamsObj = root.get("streams");
    const JsonVal* filesObj = root.get("files");
    if (!streamsObj || streamsObj->type != JsonVal::kObj || !filesObj || filesObj->type != JsonVal::kObj) return false;

    std::vector<std::string> newLevels;
    if (const JsonVal* lv = root.get("levels"); lv && lv->type == JsonVal::kArr) {
        for (const auto& item : lv->arr) {
            if (item.type == JsonVal::kStr) newLevels.push_back(item.str);
        }
    }

    std::unordered_map<std::string, StreamInfo> newStreams;
    for (const auto& kv : streamsObj->obj) {
        if (kv.second.type != JsonVal::kArr || kv.second.arr.size() < 3) continue;
        StreamInfo si;
        si.totalSize = static_cast<uint64_t>(std::max<int64_t>(0, kv.second.arr[0].i64));
        si.partSize = static_cast<uint64_t>(std::max<int64_t>(1, kv.second.arr[1].i64));
        si.firstSize = static_cast<uint64_t>(std::max<int64_t>(0, kv.second.arr[2].i64));
        newStreams.emplace(kv.first, si);
    }

    std::unordered_map<std::string, FileEntry> newFiles;
    std::unordered_map<std::string, std::string> newLower;
    for (const auto& kv : filesObj->obj) {
        if (kv.second.type != JsonVal::kObj) continue;
        FileEntry e;
        e.path = kv.first;
        if (const auto* v = kv.second.get("size"); v && v->type == JsonVal::kNum)
            e.size = static_cast<uint64_t>(std::max<int64_t>(0, v->i64));
        if (const auto* v = kv.second.get("zsize"); v && v->type == JsonVal::kNum)
            e.zsize = static_cast<uint64_t>(std::max<int64_t>(0, v->i64));
        if (const auto* v = kv.second.get("mtime"); v && v->type == JsonVal::kNum) e.mtime = v->i64;
        if (const auto* v = kv.second.get("head"); v && v->type == JsonVal::kNum)
            e.head = static_cast<uint64_t>(std::max<int64_t>(0, v->i64));
        if (const auto* v = kv.second.get("blob"); v && v->type == JsonVal::kStr) e.blob = v->str;
        if (const auto* v = kv.second.get("store"); v && v->type == JsonVal::kStr) e.store = v->str;
        if (const auto* v = kv.second.get("raw"); v && v->type == JsonVal::kBool) e.isRaw = v->b;
        if (const auto* v = kv.second.get("video"); v && v->type == JsonVal::kBool) e.isVideo = v->b;
        if (const auto* v = kv.second.get("music"); v && v->type == JsonVal::kBool) e.isMusic = v->b;
        ParseLoc(kv.second.get("loc"), &e.loc);
        if (const auto* dv = kv.second.get("delta"); dv && dv->type == JsonVal::kObj) {
            const auto* bv = dv->get("base");
            const auto* zv = dv->get("zsize");
            if (bv && bv->type == JsonVal::kStr && zv && zv->type == JsonVal::kNum && ParseLoc(dv->get("loc"), &e.delta.loc)) {
                e.hasDelta = true;
                e.delta.base = bv->str;
                e.delta.zsize = static_cast<uint64_t>(std::max<int64_t>(0, zv->i64));
            }
        }
        newLower[ToLower(e.path)] = e.path;
        newFiles.emplace(e.path, std::move(e));
    }

    if (newLower.find("game.kp3") == newLower.end() || newStreams.empty()) return false;

    g_levels = std::move(newLevels);
    g_streams = std::move(newStreams);
    g_files = std::move(newFiles);
    g_lowerPath = std::move(newLower);
    g_dirs.clear();
    g_dirSet.clear();
    for (const auto& kv : g_files) RegisterPathInDirsLocked(kv.first);

    g_storyPaths.clear();
    for (const auto& kv : g_files) {
        const std::string& p = kv.first;
        const FileEntry& e = kv.second;
        if (!e.store.empty() && p.size() > 4 && ToLower(p.substr(p.size() - 4)) == ".vid") {
            if (g_lowerPath.find(ToLower(p + ".a01")) != g_lowerPath.end()) {
                g_storyPaths.push_back(p);
            }
        }
    }
    std::sort(g_storyPaths.begin(), g_storyPaths.end());
    return true;
}

void ParseUsrdirManifestLocked(const std::vector<uint8_t>& textBytes) {
    // usrdir.manifest lines: "D\t<path>" or "F\t<size>\t<mtime>\t<path>"
    std::istringstream ss(std::string(reinterpret_cast<const char*>(textBytes.data()), textBytes.size()));
    std::string line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() < 3) continue;
        if (line[0] == 'D' && line[1] == '\t') {
            std::string dir = NormalizeSlashes(line.substr(2));
            if (!dir.empty()) {
                RegisterPathInDirsLocked(dir);
                g_dirSet.insert(ToLower(dir));
            }
        } else if (line[0] == 'F' && line[1] == '\t') {
            const size_t t2 = line.find('\t', 2);
            if (t2 == std::string::npos) continue;
            const size_t t3 = line.find('\t', t2 + 1);
            if (t3 == std::string::npos) continue;
            std::string rel = NormalizeSlashes(line.substr(t3 + 1));
            if (!rel.empty()) RegisterPathInDirsLocked(rel);
        }
    }
}

void ScanAndGcCacheLocked(bool runGc) {
    g_have.clear();
    std::error_code ec;
    fs::create_directories(g_blobsDir, ec);

    std::vector<std::string> existing;
    for (const auto& de : fs::directory_iterator(g_blobsDir, ec)) {
        if (!de.is_regular_file(ec)) continue;
        const std::string name = de.path().filename().string();
        existing.push_back(name);
        if (name.size() > 3 && name.compare(name.size() - 3, 3, ".ok") == 0) {
            g_have.insert(name.substr(0, name.size() - 3));
        }
    }

    if (!runGc || g_files.empty() || g_lowerPath.find("game.kp3") == g_lowerPath.end()) return;

    std::unordered_set<std::string> wanted;
    for (const auto& kv : g_files) {
        const FileEntry& e = kv.second;
        const std::string cid = e.cacheId();
        if (!cid.empty()) wanted.insert(cid);
        if (e.hasDelta && !e.delta.base.empty()) wanted.insert(e.delta.base);
    }
    if (wanted.empty()) return;

    int removedFiles = 0;
    uint64_t removedBytes = 0;
    for (const std::string& name : existing) {
        const bool isTmp = (name.size() > 4 && name.compare(name.size() - 4, 4, ".tmp") == 0);
        const bool isMarker = (!isTmp && name.size() > 3 && name.compare(name.size() - 3, 3, ".ok") == 0);
        std::string id = name;
        if (isTmp) id = name.substr(0, name.size() - 4);
        else if (isMarker) id = name.substr(0, name.size() - 3);
        if (!IsManagedCacheId(id)) continue;

        const bool stale = (wanted.find(id) == wanted.end());
        const bool partial = (!isMarker && !isTmp && g_have.find(id) == g_have.end());
        if (!isTmp && !stale && !partial) continue;

        const fs::path fp = g_blobsDir / name;
        if (!isMarker) {
            const uint64_t sz = fs::file_size(fp, ec);
            if (!ec) removedBytes += sz;
            ec.clear();
        }
        fs::remove(fp, ec);
        if (!ec) ++removedFiles;
        ec.clear();
        if (stale) g_have.erase(id);
    }
    if (removedFiles > 0) {
        DOTD_LOG("pack_cache: GC removed %d stale/incomplete cache file(s) (%.1f MB)",
                 removedFiles, static_cast<double>(removedBytes) / 1048576.0);
    }
}

Stats ComputeStatsLocked() {
    Stats st;
    st.active = g_active;
    st.offlineMode = g_offlineMode;
    st.downloadingAll = g_downloadingAll;
    st.busy = !g_activeMap.empty();
    st.activeQueued = static_cast<int>(g_queue.size());
    st.baseUrl = g_baseUrl;
    st.error = g_lastError;

    std::unordered_set<std::string> seenIds;
    for (const auto& kv : g_files) {
        const FileEntry& e = kv.second;
        const std::string cid = e.cacheId();
        if (cid.empty() || !seenIds.insert(cid).second) continue;
        ++st.totalFiles;
        const uint64_t sz = e.cachedDiskSize();
        st.totalBytes += sz;
        if (g_have.find(cid) != g_have.end()) {
            ++st.cachedFiles;
            st.cachedBytes += sz;
        }
    }
    // Report highest-priority active item if any.
    int bestPrio = 999;
    for (const auto& kv : g_activeMap) {
        if (kv.second.priority < bestPrio) {
            bestPrio = kv.second.priority;
            st.activePath = kv.second.path;
            st.activeGot = kv.second.got;
            st.activeTotal = kv.second.total;
        }
    }
    return st;
}

void ReportProgressLocked(const char* phase, const char* overrideDetail, bool force) {
    if (!g_progressCb) return;
    const auto now = std::chrono::steady_clock::now();
    if (!force && (now - g_lastProgressReport) < std::chrono::milliseconds(150)) return;
    g_lastProgressReport = now;

    const Stats st = ComputeStatsLocked();
    std::string detail;
    uint64_t doneBytes = st.cachedBytes;
    uint64_t totalBytes = st.totalBytes;

    if (overrideDetail && *overrideDetail) {
        detail = overrideDetail;
    } else if (std::strcmp(phase, "boot") == 0) {
        uint64_t bootDone = 0, bootTotal = 0;
        for (const auto& bp : g_bootPaths) {
            auto it = g_files.find(bp);
            if (it == g_files.end()) continue;
            const uint64_t sz = it->second.zsize > 0 ? it->second.zsize : it->second.cachedDiskSize();
            bootTotal += sz;
            const std::string cid = it->second.cacheId();
            if (g_have.find(cid) != g_have.end()) {
                bootDone += sz;
            } else if (auto ait = g_activeMap.find(cid); ait != g_activeMap.end()) {
                bootDone += std::min(sz, ait->second.got);
            }
        }
        doneBytes = bootDone;
        totalBytes = bootTotal;
        detail = st.activePath.empty() ? "Preparing game files..." : ("Downloading " + st.activePath);
    } else if (!st.activePath.empty()) {
        detail = st.activePath;
        if (!st.downloadingAll) {
            doneBytes = st.activeGot;
            totalBytes = st.activeTotal;
        }
    }

    const ProgressFn cb = g_progressCb;
    // Copy strings before unlocking would be safer if callback re-enters; callback only posts to UI thread.
    cb(phase, detail.c_str(), doneBytes, totalBytes, st.cachedFiles, st.totalFiles, st.downloadingAll);
}

void EnqueueLocked(const std::string& path, int priority) {
    auto lit = g_lowerPath.find(ToLower(path));
    if (lit == g_lowerPath.end()) return;
    const std::string& real = lit->second;
    const FileEntry& e = g_files[real];
    const std::string cid = e.cacheId();
    if (cid.empty() || g_have.find(cid) != g_have.end()) return;
    if (auto ait = g_activeMap.find(cid); ait != g_activeMap.end()) {
        ait->second.priority = std::min(ait->second.priority, priority);
        return;
    }
    for (auto& q : g_queue) {
        if (q.cacheId == cid) {
            q.priority = std::min(q.priority, priority);
            if (priority <= 10) q.readyAt = std::chrono::steady_clock::time_point::min();
            return;
        }
    }
    QueueItem qi;
    qi.path = real;
    qi.cacheId = cid;
    qi.priority = priority;
    qi.order = g_nextOrder++;
    g_queue.push_back(std::move(qi));
}

std::vector<std::string> LevelPathsLocked(const std::string& lvl) {
    const std::string prefix = "lvl" + ToLower(lvl) + "/";
    std::vector<std::string> small, mainFiles, sectors;
    const int langNum = g_lang.empty() ? -1 : std::atoi(g_lang.c_str());
    for (const auto& kv : g_files) {
        const std::string& p = kv.first;
        const FileEntry& e = kv.second;
        if (e.isRaw && !e.isMusic) continue;
        const std::string low = ToLower(p);
        if (low.size() <= prefix.size() || low.compare(0, prefix.size(), prefix) != 0) continue;
        const std::string rest = low.substr(prefix.size());
        const bool isKp3 = rest.size() > 4 && rest.compare(rest.size() - 4, 4, ".kp3") == 0;
        if (isKp3 && rest.compare(0, 3, "lvl") == 0) {
            mainFiles.push_back(p);
        } else if (isKp3 && rest.compare(0, 3, "str") == 0) {
            sectors.push_back(p);
        } else if (isKp3 && rest.size() >= 9 && std::isdigit(static_cast<unsigned char>(rest[0])) &&
                   std::isdigit(static_cast<unsigned char>(rest[1])) && rest.compare(2, 3, "llc") == 0) {
            if (!g_lang.empty() && rest.compare(0, 2, g_lang) == 0) small.push_back(p);
        } else if (rest.compare(0, 7, "speech/") == 0) {
            if (langNum >= 0) {
                const std::string sp = std::to_string(langNum) + "_";
                if (rest.compare(7, sp.size(), sp) == 0) small.push_back(p);
            }
        } else {
            small.push_back(p);
        }
    }
    std::sort(small.begin(), small.end());
    std::sort(mainFiles.begin(), mainFiles.end());
    std::sort(sectors.begin(), sectors.end());
    small.insert(small.end(), mainFiles.begin(), mainFiles.end());
    small.insert(small.end(), sectors.begin(), sectors.end());
    return small;
}

void SchedulePrefetchLocked() {
    // Drop old level/video prefetch items (keep urgent/boot/frontend and offline download-all).
    for (auto it = g_queue.begin(); it != g_queue.end();) {
        if (it->priority >= 20 && it->priority < 50) it = g_queue.erase(it);
        else ++it;
    }
    if (!g_level.empty()) {
        for (const auto& p : LevelPathsLocked(g_level)) EnqueueLocked(p, 20);
        auto it = std::find(g_levels.begin(), g_levels.end(), g_level);
        if (it != g_levels.end() && (it + 1) != g_levels.end()) {
            for (const auto& p : LevelPathsLocked(*(it + 1))) EnqueueLocked(p, 30);
        }
    }
    if (g_furthestStory + 1 < static_cast<int>(g_storyPaths.size())) {
        const std::string& vpath = g_storyPaths[static_cast<size_t>(g_furthestStory + 1)];
        EnqueueLocked(vpath, 40);
        std::string side = g_voice;
        if (side.empty() && !g_lang.empty()) {
            char buf[8];
            std::snprintf(buf, sizeof buf, ".A%02d", std::atoi(g_lang.c_str()) + 1);
            side = buf;
        }
        if (!side.empty()) EnqueueLocked(vpath + side, 40);
    }
    g_cv.notify_all();
}

void OnFileSeenLocked(const std::string& realPath) {
    const std::string low = ToLower(realPath);
    bool changed = false;

    // Detect language from "XXGLC.KP3" or "LVLxxx/XXLLCxxx.KP3"
    if (low.size() == 9 && std::isdigit(static_cast<unsigned char>(low[0])) &&
        std::isdigit(static_cast<unsigned char>(low[1])) && low.compare(2, 7, "glc.kp3") == 0) {
        const std::string newLang = low.substr(0, 2);
        if (g_lang != newLang) {
            g_lang = newLang;
            changed = true;
        }
    } else if (low.compare(0, 3, "lvl") == 0) {
        const size_t sl = low.find('/');
        if (sl != std::string::npos && sl + 6 < low.size()) {
            const std::string sub = low.substr(sl + 1);
            if (std::isdigit(static_cast<unsigned char>(sub[0])) && std::isdigit(static_cast<unsigned char>(sub[1])) &&
                sub.compare(2, 3, "llc") == 0) {
                const std::string newLang = sub.substr(0, 2);
                if (g_lang != newLang) {
                    g_lang = newLang;
                    changed = true;
                }
            } else if (sub.compare(0, 3, "lvl") == 0 && sub.size() > 7 && sub.compare(sub.size() - 4, 4, ".kp3") == 0) {
                const std::string lvl = low.substr(3, sl - 3);
                if (g_level != lvl) {
                    g_level = lvl;
                    DOTD_LOG("pack_cache: level %s opened -> prefetching sectors + next level", lvl.c_str());
                    changed = true;
                }
            }
        }
    }

    // Track story video progress & cancel background download of a video already being streamed
    const auto fit = g_files.find(realPath);
    if (fit != g_files.end() && fit->second.isVideo) {
        for (auto it = g_queue.begin(); it != g_queue.end();) {
            if (it->path == realPath && it->priority < 50) it = g_queue.erase(it);
            else ++it;
        }
        const size_t dotA = low.rfind(".vid.a");
        if (dotA != std::string::npos && dotA + 8 == low.size()) {
            const std::string v = realPath.substr(dotA + 4);
            if (g_voice != v) {
                g_voice = v;
                changed = true;
            }
        } else {
            auto sit = std::find(g_storyPaths.begin(), g_storyPaths.end(), realPath);
            if (sit != g_storyPaths.end()) {
                const int idx = static_cast<int>(sit - g_storyPaths.begin());
                if (idx > g_furthestStory) {
                    g_furthestStory = idx;
                    changed = true;
                }
            }
        }
    }

    if (changed) SchedulePrefetchLocked();
}

void CheckBootDoneLocked() {
    if (g_bootDone) return;
    for (const auto& bp : g_bootPaths) {
        auto it = g_files.find(bp);
        if (it == g_files.end()) continue;
        const std::string cid = it->second.cacheId();
        if (!cid.empty() && g_have.find(cid) == g_have.end()) return;
    }
    g_bootDone = true;
    DOTD_LOG("pack_cache: boot set complete");
    ReportProgressLocked("boot-done", "", true);
    g_cv.notify_all();
}

// ---- Stream part fetching (with 6-part LRU cache for shared small streams & video streaming) --------

bool FetchStreamPart(const std::string& packBase, const std::string& streamName, uint64_t partIndex,
                     std::vector<uint8_t>* out) {
    const std::string key = streamName + "." + std::to_string(partIndex);
    {
        std::lock_guard<std::mutex> lock(g_partMutex);
        for (auto it = g_partLru.begin(); it != g_partLru.end(); ++it) {
            if (it->key == key) {
                *out = it->data;
                g_partLru.splice(g_partLru.begin(), g_partLru, it);
                return true;
            }
        }
    }
    if (!g_httpFetch) return false;
    int status = 0;
    std::vector<uint8_t> fetched;
    if (!g_httpFetch(packBase + "s/" + key, &fetched, &status) || status != 200) {
        DOTD_LOG("pack_cache: HTTP %d fetching part %s", status, key.c_str());
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_partMutex);
        g_partLru.push_front(CachedPart{key, fetched});
        while (g_partLru.size() > kMaxCachedParts) g_partLru.pop_back();
    }
    *out = std::move(fetched);
    return true;
}

// Iterates byte ranges of `loc` across pack/s/<stream>.<n>, calling `sink(ptr, len)`.
// Uses streaming HTTP for large files (>= partSize/2) and the in-RAM LRU for small shared-stream files.
bool StreamLocChunks(const std::string& packBase, const StreamInfo& si, const Loc& loc,
                     const std::function<bool(const uint8_t*, size_t)>& sink) {
    const uint64_t end = loc.offset + loc.length;
    uint64_t at = loc.offset;
    while (at < end) {
        uint64_t n = 0;
        uint64_t start = 0;
        uint64_t thisPartSize = si.partSize;
        if (si.firstSize > 0) {
            if (at < si.firstSize) {
                n = 0;
                start = 0;
                thisPartSize = si.firstSize;
            } else {
                n = 1 + (at - si.firstSize) / si.partSize;
                start = si.firstSize + (n - 1) * si.partSize;
                thisPartSize = si.partSize;
            }
        } else {
            n = at / si.partSize;
            start = n * si.partSize;
        }
        const uint64_t partEnd = std::min(si.totalSize, start + thisPartSize);
        const uint64_t stop = std::min(end, partEnd);

        if (loc.length < si.partSize / 2 || !g_httpStream) {
            std::vector<uint8_t> part;
            if (!FetchStreamPart(packBase, loc.stream, n, &part)) return false;
            if (part.size() < static_cast<size_t>(stop - start)) return false;
            if (!sink(part.data() + static_cast<size_t>(at - start), static_cast<size_t>(stop - at))) return false;
        } else {
            uint64_t pos = start;
            bool sinkErr = false;
            StreamChunkCtx ctx;
            ctx.onChunk = [&](const uint8_t* data, size_t len) -> bool {
                const uint64_t chunkStart = pos;
                const uint64_t chunkEnd = pos + len;
                pos = chunkEnd;
                const uint64_t from = std::max(at, chunkStart);
                const uint64_t to = std::min(stop, chunkEnd);
                if (to > from) {
                    if (!sink(data + static_cast<size_t>(from - chunkStart), static_cast<size_t>(to - from))) {
                        sinkErr = true;
                        return false;
                    }
                }
                return pos < stop;  // stop early once slice is complete
            };
            int status = 0;
            const std::string url = packBase + "s/" + loc.stream + "." + std::to_string(n);
            const bool ok = g_httpStream(url, reinterpret_cast<intptr_t>(&ctx), &status);
            if (sinkErr || (!ok && pos < stop) || (status != 200 && status != 0)) {
                DOTD_LOG("pack_cache: stream part %s.%llu failed (status=%d, pos=%llu/%llu)",
                         loc.stream.c_str(), static_cast<unsigned long long>(n), status,
                         static_cast<unsigned long long>(pos), static_cast<unsigned long long>(stop));
                return false;
            }
            if (pos < stop) return false;
        }
        at = stop;
    }
    return true;
}

// ---- Download + Zstd decompress one cache item ------------------------------------------------------

bool DownloadItem(const QueueItem& item) {
    FileEntry entry;
    StreamInfo streamInfo;
    Loc loc;
    bool useDelta = false;
    std::string deltaBasePath;
    std::string packBase;
    uint64_t downloadTotal = 0;

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto fit = g_files.find(item.path);
        if (fit == g_files.end()) return true;
        entry = fit->second;
        if (g_have.find(item.cacheId) != g_have.end()) return true;
        packBase = PackBaseUrlLocked();

        if (!entry.blob.empty() && entry.hasDelta && g_have.find(entry.delta.base) != g_have.end()) {
            useDelta = true;
            loc = entry.delta.loc;
            downloadTotal = entry.delta.zsize;
            deltaBasePath = (g_blobsDir / entry.delta.base).string();
        } else {
            loc = entry.loc;
            downloadTotal = !entry.blob.empty() ? entry.zsize : entry.loc.length;
        }
        auto sit = g_streams.find(loc.stream);
        if (sit == g_streams.end()) return false;
        streamInfo = sit->second;

        g_activeMap[item.cacheId] = ActiveItem{item.path, 0, downloadTotal, item.priority};
        ReportProgressLocked(g_bootDone ? "progress" : "boot", nullptr, true);
    }

    const auto started = std::chrono::steady_clock::now();
    bool ok = false;
    const fs::path dstPath = g_blobsDir / item.cacheId;
    const fs::path okPath = g_blobsDir / (item.cacheId + ".ok");

    auto updateGot = [&](size_t deltaBytes) -> bool {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_shutdown) return false;
        if (item.priority >= 50 && g_cancelBg.load()) return false;
        if (auto it = g_activeMap.find(item.cacheId); it != g_activeMap.end()) {
            it->second.got += deltaBytes;
        }
        ReportProgressLocked(g_bootDone ? "progress" : "boot", nullptr, false);
        return true;
    };

    if (!entry.blob.empty()) {
#if defined(DOTD_HAVE_ZSTD) && DOTD_HAVE_ZSTD
        std::vector<uint8_t> outBuf(static_cast<size_t>(std::max<uint64_t>(entry.size, 1)));
        std::vector<uint8_t> prefixBuf;
        if (useDelta) {
            if (!ReadWholeFile(deltaBasePath, &prefixBuf)) {
                useDelta = false;
                loc = entry.loc;
                std::lock_guard<std::mutex> lock(g_mutex);
                auto sit = g_streams.find(loc.stream);
                if (sit != g_streams.end()) streamInfo = sit->second;
            }
        }
        ZSTD_DCtx* dctx = ZSTD_createDCtx();
        if (dctx != nullptr) {
            ZSTD_DCtx_reset(dctx, ZSTD_reset_session_and_parameters);
            size_t zr = ZSTD_DCtx_setParameter(dctx, ZSTD_d_windowLogMax, ZSTD_WINDOWLOG_MAX);
            if (!ZSTD_isError(zr)) zr = ZSTD_DCtx_setParameter(dctx, ZSTD_d_stableOutBuffer, 1);
            if (!ZSTD_isError(zr) && useDelta && !prefixBuf.empty()) {
                zr = ZSTD_DCtx_refPrefix(dctx, prefixBuf.data(), prefixBuf.size());
            }
            if (!ZSTD_isError(zr)) {
                ZSTD_outBuffer zout{outBuf.data(), static_cast<size_t>(entry.size), 0};
                size_t lastRet = 1;
                bool zstdErr = false;
                const bool streamed = StreamLocChunks(packBase, streamInfo, loc, [&](const uint8_t* ptr, size_t len) -> bool {
                    ZSTD_inBuffer zin{ptr, len, 0};
                    while (zin.pos < zin.size) {
                        lastRet = ZSTD_decompressStream(dctx, &zout, &zin);
                        if (ZSTD_isError(lastRet)) {
                            DOTD_LOG("pack_cache: zstd error on %s: %s", entry.path.c_str(), ZSTD_getErrorName(lastRet));
                            zstdErr = true;
                            return false;
                        }
                    }
                    return updateGot(len);
                });
                if (streamed && !zstdErr && lastRet == 0 && zout.pos == entry.size) {
                    ok = WriteFileAtomic(dstPath, outBuf.data(), static_cast<size_t>(entry.size));
                }
            }
            ZSTD_freeDCtx(dctx);
        }
#else
        DOTD_LOG("pack_cache: built without zstd_dec, cannot decode %s", entry.path.c_str());
#endif
    } else {
        // Raw stream (re-encoded video/voice or music .OGV / 2 KB music head) -> stream straight to temp file.
        std::error_code ec;
        fs::create_directories(g_blobsDir, ec);
        const fs::path tmpPath = dstPath.string() + ".tmp";
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        uint64_t written = 0;
        if (out) {
            const bool streamed = StreamLocChunks(packBase, streamInfo, loc, [&](const uint8_t* ptr, size_t len) -> bool {
                out.write(reinterpret_cast<const char*>(ptr), static_cast<std::streamsize>(len));
                if (!out.good()) return false;
                written += len;
                return updateGot(len);
            });
            out.flush();
            out.close();
            if (streamed && written == loc.length) {
                fs::rename(tmpPath, dstPath, ec);
                if (ec) {
                    fs::remove(dstPath, ec);
                    ec.clear();
                    fs::rename(tmpPath, dstPath, ec);
                }
                ok = !ec;
            }
        }
        if (!ok) fs::remove(tmpPath, ec);
    }

    if (ok) {
        std::ofstream marker(okPath, std::ios::binary | std::ios::trunc);
        ok = marker.good();
    }

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_activeMap.erase(item.cacheId);
        if (ok) {
            g_have.insert(item.cacheId);
            const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            DOTD_LOG("pack_cache: %s (%.2f MB%s -> %.2f MB) in %.2f s",
                     entry.path.c_str(), static_cast<double>(downloadTotal) / 1048576.0,
                     useDelta ? " delta" : "", static_cast<double>(entry.cachedDiskSize()) / 1048576.0, sec);
            CheckBootDoneLocked();
        }
        // Check if Download All finished.
        if (g_downloadingAll && g_queue.empty() && g_activeMap.empty()) {
            g_downloadingAll = false;
        }
        ReportProgressLocked(g_bootDone ? (g_activeMap.empty() && g_queue.empty() ? "idle" : "progress") : "boot",
                             nullptr, true);
        g_cv.notify_all();
    }
    return ok;
}

void WorkerLoop(int laneIndex) {
    const int maxPriority = (laneIndex == 0) ? 15 : 99;  // Lane 0 stays dedicated to urgent/boot/front-end
    for (;;) {
        QueueItem picked;
        bool hasItem = false;
        {
            std::unique_lock<std::mutex> lock(g_mutex);
            for (;;) {
                if (g_shutdown) return;
                const auto now = std::chrono::steady_clock::now();
                int bestIdx = -1;
                auto earliestWait = std::chrono::steady_clock::time_point::max();
                for (int i = 0; i < static_cast<int>(g_queue.size()); ++i) {
                    const auto& q = g_queue[static_cast<size_t>(i)];
                    if (q.priority > maxPriority) continue;
                    if (g_have.find(q.cacheId) != g_have.end()) continue;
                    if (q.readyAt > now) {
                        if (q.readyAt < earliestWait) earliestWait = q.readyAt;
                        continue;
                    }
                    if (bestIdx < 0 || q.priority < g_queue[static_cast<size_t>(bestIdx)].priority ||
                        (q.priority == g_queue[static_cast<size_t>(bestIdx)].priority &&
                         q.order < g_queue[static_cast<size_t>(bestIdx)].order)) {
                        bestIdx = i;
                    }
                }
                if (bestIdx >= 0) {
                    picked = std::move(g_queue[static_cast<size_t>(bestIdx)]);
                    g_queue.erase(g_queue.begin() + bestIdx);
                    hasItem = true;
                    break;
                }
                if (earliestWait != std::chrono::steady_clock::time_point::max()) {
                    g_cv.wait_until(lock, earliestWait);
                } else {
                    g_cv.wait(lock);
                }
            }
        }
        if (!hasItem) continue;
        if (!DownloadItem(picked)) {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!g_shutdown && !(picked.priority >= 50 && g_cancelBg.load()) &&
                g_have.find(picked.cacheId) == g_have.end()) {
                ++picked.tries;
                const int delayMs = (picked.tries < 3) ? 500 : 3000;
                picked.readyAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(delayMs);
                g_queue.push_back(std::move(picked));
                g_cv.notify_all();
            }
        }
    }
}

void StartWorkersLocked() {
    if (g_workersStarted) return;
    g_shutdown = false;
    g_workers[0] = std::thread(WorkerLoop, 0);
    g_workers[1] = std::thread(WorkerLoop, 1);
    g_workersStarted = true;
}

bool EnsureBlobReadyLocked(std::unique_lock<std::mutex>& lock, const FileEntry& entry) {
    const std::string cid = entry.cacheId();
    if (cid.empty()) return false;
    if (g_have.find(cid) != g_have.end()) return true;
    EnqueueLocked(entry.path, 0);
    g_cv.notify_all();
    DOTD_LOG("pack_cache: waiting for on-demand file %s", entry.path.c_str());
    ReportProgressLocked("progress", ("Loading " + entry.path).c_str(), true);
    while (!g_shutdown && g_have.find(cid) == g_have.end()) {
        g_cv.wait_for(lock, std::chrono::milliseconds(250));
    }
    return g_have.find(cid) != g_have.end();
}

}  // namespace

// ---- VirtualFile for streamed videos and zero-padded music heads ------------------------------------

struct VirtualFile {
    bool isHeadZeroPad = false;
    uint64_t pos = 0;
    uint64_t size = 0;
    std::vector<uint8_t> headBytes;  // populated when isHeadZeroPad == true
    // Streamed video fields:
    std::string packBase;
    StreamInfo streamInfo;
    Loc loc;
};

static size_t ReadFromVirtual(VirtualFile* vf, void* buffer, size_t bytes) {
    if (!vf || !buffer || bytes == 0 || vf->pos >= vf->size) return 0;
    const size_t avail = static_cast<size_t>(std::min<uint64_t>(bytes, vf->size - vf->pos));
    uint8_t* dst = static_cast<uint8_t*>(buffer);
    if (vf->isHeadZeroPad) {
        size_t done = 0;
        if (vf->pos < vf->headBytes.size()) {
            const size_t fromHead = static_cast<size_t>(std::min<uint64_t>(avail, vf->headBytes.size() - vf->pos));
            std::memcpy(dst, vf->headBytes.data() + static_cast<size_t>(vf->pos), fromHead);
            done += fromHead;
        }
        if (done < avail) std::memset(dst + done, 0, avail - done);
        vf->pos += avail;
        return avail;
    }

    // Streamed video/voice from pack/s/<stream>.<n> via 6-part LRU cache.
    const uint64_t streamStart = vf->loc.offset + vf->pos;
    const uint64_t streamEnd = std::min(vf->loc.offset + vf->loc.length, streamStart + avail);
    size_t written = 0;
    uint64_t at = streamStart;
    while (at < streamEnd) {
        uint64_t n = 0, partStart = 0;
        if (vf->streamInfo.firstSize > 0) {
            if (at < vf->streamInfo.firstSize) {
                n = 0;
                partStart = 0;
            } else {
                n = 1 + (at - vf->streamInfo.firstSize) / vf->streamInfo.partSize;
                partStart = vf->streamInfo.firstSize + (n - 1) * vf->streamInfo.partSize;
            }
        } else {
            n = at / vf->streamInfo.partSize;
            partStart = n * vf->streamInfo.partSize;
        }
        std::vector<uint8_t> part;
        if (!FetchStreamPart(vf->packBase, vf->loc.stream, n, &part)) break;
        const uint64_t inPartOff = at - partStart;
        if (inPartOff >= part.size()) break;
        const size_t take = static_cast<size_t>(std::min<uint64_t>(streamEnd - at, part.size() - inPartOff));
        std::memcpy(dst + written, part.data() + static_cast<size_t>(inPartOff), take);
        written += take;
        at += take;
    }
    vf->pos += written;
    return written;
}

#ifdef __ANDROID__
static int VirtualStdioRead(void* cookie, char* buf, int n) {
    if (n <= 0) return 0;
    return static_cast<int>(ReadFromVirtual(static_cast<VirtualFile*>(cookie), buf, static_cast<size_t>(n)));
}
static fpos_t VirtualStdioSeek(void* cookie, fpos_t offset, int whence) {
    VirtualFile* vf = static_cast<VirtualFile*>(cookie);
    int64_t base = 0;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = static_cast<int64_t>(vf->pos);
    else if (whence == SEEK_END) base = static_cast<int64_t>(vf->size);
    else return -1;
    const int64_t target = base + static_cast<int64_t>(offset);
    if (target < 0) return -1;
    vf->pos = static_cast<uint64_t>(target);
    return static_cast<fpos_t>(vf->pos);
}
static int VirtualStdioClose(void* cookie) {
    delete static_cast<VirtualFile*>(cookie);
    return 0;
}
#endif

// ---- Public API -------------------------------------------------------------------------------------

void SetTransportHooks(HttpFetchFn fetchFn, HttpStreamFn streamFn, ProgressFn progressFn) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_httpFetch = fetchFn;
    g_httpStream = streamFn;
    g_progressCb = progressFn;
}

bool OnHttpChunk(intptr_t ctxPtr, const uint8_t* data, size_t len) {
    if (ctxPtr == 0 || !data || len == 0) return true;
    auto* ctx = reinterpret_cast<StreamChunkCtx*>(ctxPtr);
    return ctx->onChunk(data, len);
}

bool Init(const std::string& usrdir, const std::string& cacheRoot, const std::string& baseUrl) {
    std::unique_lock<std::mutex> lock(g_mutex);
    g_usrdir = NormalizeSlashes(usrdir);
    g_usrdirLower = ToLower(g_usrdir);
    g_cacheRoot = fs::path(cacheRoot);
    g_blobsDir = g_cacheRoot / "blobs";
    if (!baseUrl.empty()) g_baseUrl = baseUrl;
    if (const char* envUrl = std::getenv("DOTD_PACK_URL"); envUrl && *envUrl) g_baseUrl = envUrl;

    const char* forceEnv = std::getenv("DOTD_PACK_FORCE");
    const bool forcePack = (forceEnv != nullptr && std::strcmp(forceEnv, "1") == 0);

    std::error_code ec;
    const bool hasLocalGame = !g_usrdir.empty() && fs::is_regular_file(fs::path(g_usrdir) / "GAME.KP3", ec);
    if (hasLocalGame && !forcePack) {
        g_active = false;
        g_bootDone = true;
        DOTD_LOG("pack_cache: local USRDIR detected at %s (remote pack cache inactive)", g_usrdir.c_str());
        ReportProgressLocked("local", "Local USRDIR", true);
        return true;
    }

    DOTD_LOG("pack_cache: remote pack mode active (server=%s, cache=%s)", g_baseUrl.c_str(), cacheRoot.c_str());
    g_active = true;
    g_bootDone = false;
    g_lastError.clear();
    ReportProgressLocked("boot", "Connecting to asset server...", true);

    const std::string packBase = PackBaseUrlLocked();
    const fs::path manifestPath = g_cacheRoot / "manifest.json";
    const fs::path usrdirManifestPath = g_cacheRoot / "usrdir.manifest";
    const HttpFetchFn fetchFn = g_httpFetch;

    // Fetch manifest.json (retry briefly on startup if online; fall back to cached copy if offline).
    lock.unlock();
    std::vector<uint8_t> manifestBytes;
    std::vector<uint8_t> usrdirBytes;
    bool fetchedRemote = false;
    if (fetchFn) {
        int status = 0;
        if (fetchFn(packBase + "manifest.json", &manifestBytes, &status) && status == 200 && !manifestBytes.empty()) {
            fetchedRemote = true;
            int uStatus = 0;
            if (!fetchFn(packBase + "usrdir.manifest", &usrdirBytes, &uStatus) || uStatus != 200) {
                usrdirBytes.clear();
            }
        }
    }
    lock.lock();

    bool parsed = false;
    if (fetchedRemote) {
        parsed = ParseManifestLocked(manifestBytes);
        if (parsed) {
            WriteFileAtomic(manifestPath, manifestBytes.data(), manifestBytes.size());
            if (!usrdirBytes.empty()) {
                WriteFileAtomic(usrdirManifestPath, usrdirBytes.data(), usrdirBytes.size());
                ParseUsrdirManifestLocked(usrdirBytes);
            } else if (ReadWholeFile(usrdirManifestPath, &usrdirBytes)) {
                ParseUsrdirManifestLocked(usrdirBytes);
            }
            g_offlineMode = false;
            ScanAndGcCacheLocked(/*runGc=*/true);
        }
    }
    if (!parsed) {
        std::vector<uint8_t> cachedManifest;
        if (ReadWholeFile(manifestPath, &cachedManifest) && ParseManifestLocked(cachedManifest)) {
            if (ReadWholeFile(usrdirManifestPath, &usrdirBytes)) ParseUsrdirManifestLocked(usrdirBytes);
            g_offlineMode = true;
            ScanAndGcCacheLocked(/*runGc=*/false);
            parsed = true;
            DOTD_LOG("pack_cache: offline mode (using cached manifest.json)");
        }
    }

    if (!parsed) {
        g_lastError = "Unable to download pack/manifest.json from " + g_baseUrl;
        DOTD_LOG("pack_cache: ERROR: %s", g_lastError.c_str());
        ReportProgressLocked("error", g_lastError.c_str(), true);
        return false;
    }

    // Boot set (same as pack-worker.js)
    g_bootPaths = {"GAME.KP3", "EBOOT.elf", "00GLC.KP3"};
    if (!g_levels.empty()) {
        const std::string& l0 = g_levels[0];
        g_bootPaths.push_back("LVL" + l0 + "/LVL" + l0 + ".KP3");
        g_bootPaths.push_back("LVL" + l0 + "/00LLC" + l0 + ".KP3");
    }

    StartWorkersLocked();
    for (const auto& bp : g_bootPaths) EnqueueLocked(bp, 10);
    for (const char* fe : kFrontEndVideos) EnqueueLocked(fe, 15);
    for (const auto& kv : g_files) {
        const FileEntry& e = kv.second;
        if (!e.store.empty() && e.isVideo && e.size < 262144) EnqueueLocked(kv.first, 15);
    }
    CheckBootDoneLocked();
    g_cv.notify_all();

    // Wait for boot set to finish (instant if already cached!).
    while (!g_shutdown && !g_bootDone) {
        ReportProgressLocked("boot", nullptr, false);
        g_cv.wait_for(lock, std::chrono::milliseconds(200));
    }
    const Stats st = ComputeStatsLocked();
    DOTD_LOG("pack_cache: ready (%d/%d files cached, %.1f/%.1f MB)",
             st.cachedFiles, st.totalFiles,
             static_cast<double>(st.cachedBytes) / 1048576.0, static_cast<double>(st.totalBytes) / 1048576.0);
    return g_bootDone;
}

void Shutdown() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_shutdown = true;
        g_cancelBg.store(true);
        g_cv.notify_all();
    }
    if (g_workersStarted) {
        for (auto& t : g_workers) {
            if (t.joinable()) t.join();
        }
        g_workersStarted = false;
    }
}

bool IsActive() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_active;
}

bool Stat(const std::string& fullPath, hostfs::Info* info) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_active || !info) return false;
    std::string rel;
    if (!RelPathFromHost(fullPath, &rel)) return false;
    const std::string low = ToLower(rel);
    if (g_dirSet.find(low) != g_dirSet.end()) {
        info->isDir = true;
        info->size = 0;
        info->atime = info->mtime = info->ctime = 0;
        return true;
    }
    auto lit = g_lowerPath.find(low);
    if (lit == g_lowerPath.end()) return false;
    const FileEntry& e = g_files[lit->second];
    info->isDir = false;
    info->size = e.size;
    info->atime = info->mtime = info->ctime = e.mtime;
    return true;
}

bool List(const std::string& fullDir, std::vector<std::string>* names) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_active || !names) return false;
    std::string rel;
    if (!RelPathFromHost(fullDir, &rel)) return false;
    const std::string low = ToLower(rel);
    if (g_dirSet.find(low) == g_dirSet.end()) return false;
    auto it = g_dirs.find(low);
    if (it != g_dirs.end()) {
        for (const auto& child : it->second) names->push_back(child);
    }
    return true;
}

VirtualFile* OpenVirtual(const std::string& fullPath, bool* handled, std::string* localPathOut) {
    *handled = false;
    if (localPathOut) localPathOut->clear();

    std::unique_lock<std::mutex> lock(g_mutex);
    if (!g_active) return nullptr;
    std::string rel;
    if (!RelPathFromHost(fullPath, &rel)) return nullptr;
    *handled = true;

    auto lit = g_lowerPath.find(ToLower(rel));
    if (lit == g_lowerPath.end()) return nullptr;
    const FileEntry entry = g_files[lit->second];
    OnFileSeenLocked(entry.path);

    const std::string cid = entry.cacheId();
    // Case 1: Video / voice not yet cached -> stream directly from pack/s/<stream>.<n> via LRU without blocking!
    if (!entry.store.empty() && g_have.find(cid) == g_have.end()) {
        auto sit = g_streams.find(entry.loc.stream);
        if (sit == g_streams.end()) return nullptr;
        auto* vf = new VirtualFile();
        vf->isHeadZeroPad = false;
        vf->size = entry.size;
        vf->packBase = PackBaseUrlLocked();
        vf->streamInfo = sit->second;
        vf->loc = entry.loc;
        return vf;
    }

    // Case 2: Must be cached locally (zstd blob, music .OGV, music 2KB head, or already-cached video).
    if (!EnsureBlobReadyLocked(lock, entry)) return nullptr;
    const fs::path blobFile = g_blobsDir / cid;

    if (entry.head > 0) {
        auto* vf = new VirtualFile();
        vf->isHeadZeroPad = true;
        vf->size = entry.size;
        lock.unlock();
        if (!ReadWholeFile(blobFile, &vf->headBytes)) {
            delete vf;
            return nullptr;
        }
        return vf;
    }

    if (localPathOut) *localPathOut = blobFile.string();
    return nullptr;  // caller opens *localPathOut directly via native SDL_IOFromFile / fopen
}

size_t ReadVirtual(VirtualFile* vf, void* buffer, size_t bytes) { return ReadFromVirtual(vf, buffer, bytes); }

bool SeekVirtual(VirtualFile* vf, uint64_t position) {
    if (!vf) return false;
    vf->pos = position;
    return true;
}

void CloseVirtual(VirtualFile* vf) { delete vf; }

std::FILE* OpenStdio(const std::string& fullPath, bool* handled) {
    std::string localPath;
    VirtualFile* vf = OpenVirtual(fullPath, handled, &localPath);
    if (!*handled) return nullptr;
    if (!localPath.empty()) return std::fopen(localPath.c_str(), "rb");
    if (!vf) return nullptr;
#ifdef __ANDROID__
    std::FILE* fp = funopen(vf, VirtualStdioRead, nullptr, VirtualStdioSeek, VirtualStdioClose);
    if (!fp) delete vf;
    return fp;
#else
    delete vf;
    return nullptr;
#endif
}

void SetBaseUrl(const std::string& url) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!url.empty()) g_baseUrl = url;
}

std::string GetBaseUrl() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_baseUrl;
}

void StartDownloadAll() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_active) return;
    g_cancelBg.store(false);
    g_downloadingAll = true;
    StartWorkersLocked();
    // Enqueue every remaining blob, music file, and video at Priority 50 (sorted for clean progress).
    std::vector<std::string> allPaths;
    allPaths.reserve(g_files.size());
    for (const auto& kv : g_files) allPaths.push_back(kv.first);
    std::sort(allPaths.begin(), allPaths.end());
    for (const auto& p : allPaths) EnqueueLocked(p, 50);
    g_cv.notify_all();
    ReportProgressLocked("progress", "Downloading all game data...", true);
}

void PauseDownloadAll() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_downloadingAll = false;
    g_cancelBg.store(true);
    for (auto it = g_queue.begin(); it != g_queue.end();) {
        if (it->priority >= 50) it = g_queue.erase(it);
        else ++it;
    }
    ReportProgressLocked("idle", "", true);
}

bool ClearCache() {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_downloadingAll = false;
        g_cancelBg.store(true);
        g_queue.clear();
    }
    // Wait briefly for any active download to stop cleanly.
    for (int i = 0; i < 40; ++i) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (g_activeMap.empty()) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    std::error_code ec;
    if (!g_blobsDir.empty() && fs::exists(g_blobsDir, ec)) {
        for (const auto& de : fs::directory_iterator(g_blobsDir, ec)) {
            fs::remove(de.path(), ec);
            ec.clear();
        }
    }
    g_have.clear();
    g_cancelBg.store(false);
    {
        std::lock_guard<std::mutex> plock(g_partMutex);
        g_partLru.clear();
    }
    DOTD_LOG("pack_cache: cache cleared (saves untouched)");
    ReportProgressLocked("idle", "Cache cleared", true);
    return true;
}

Stats GetStats() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return ComputeStatsLocked();
}

}  // namespace dotd::platform::pack_cache

#else  // Non-Android desktop/web builds: lightweight stubs

namespace dotd::platform::pack_cache {
bool Init(const std::string&, const std::string&, const std::string&) { return true; }
void Shutdown() {}
bool IsActive() { return false; }
bool Stat(const std::string&, hostfs::Info*) { return false; }
bool List(const std::string&, std::vector<std::string>*) { return false; }
VirtualFile* OpenVirtual(const std::string&, bool* handled, std::string*) {
    if (handled) *handled = false;
    return nullptr;
}
size_t ReadVirtual(VirtualFile*, void*, size_t) { return 0; }
bool SeekVirtual(VirtualFile*, uint64_t) { return false; }
void CloseVirtual(VirtualFile*) {}
std::FILE* OpenStdio(const std::string&, bool* handled) {
    if (handled) *handled = false;
    return nullptr;
}
void SetBaseUrl(const std::string&) {}
std::string GetBaseUrl() { return {}; }
void StartDownloadAll() {}
void PauseDownloadAll() {}
bool ClearCache() { return false; }
Stats GetStats() { return {}; }
bool OnHttpChunk(intptr_t, const uint8_t*, size_t) { return true; }
void SetTransportHooks(HttpFetchFn, HttpStreamFn, ProgressFn) {}
}  // namespace dotd::platform::pack_cache

#endif
