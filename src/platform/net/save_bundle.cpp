// save_bundle.cpp - see save_bundle.h.
#include "platform/net/save_bundle.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#define DOTD_COOP_GETPID _getpid
#else
#include <unistd.h>
#define DOTD_COOP_GETPID getpid
#endif

#include "platform/log.h"

namespace dotd::platform::net {

namespace fs = std::filesystem;

namespace {

constexpr uint32_t kSaveBundleMagic = 0x31565344u;  // 'DSV1'

void AppendU16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
}
void AppendU32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xffu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xffu));
}
bool ReadU16(const std::vector<uint8_t>& in, size_t* pos, uint16_t* out) {
    if (*pos + 2 > in.size()) return false;
    *out = static_cast<uint16_t>(in[*pos] | (uint16_t(in[*pos + 1]) << 8));
    *pos += 2;
    return true;
}
bool ReadU32(const std::vector<uint8_t>& in, size_t* pos, uint32_t* out) {
    if (*pos + 4 > in.size()) return false;
    *out = static_cast<uint32_t>(in[*pos]) | (static_cast<uint32_t>(in[*pos + 1]) << 8) |
           (static_cast<uint32_t>(in[*pos + 2]) << 16) | (static_cast<uint32_t>(in[*pos + 3]) << 24);
    *pos += 4;
    return true;
}

bool IsSafeRelativePath(const std::string& rel) {
    if (rel.empty() || rel.size() > 260) return false;
    if (rel[0] == '/' || rel[0] == '\\') return false;
    if (rel.find(':') != std::string::npos) return false;
    if (rel.find('\\') != std::string::npos) return false;
    size_t pos = 0;
    while (pos < rel.size()) {
        size_t slash = rel.find('/', pos);
        if (slash == std::string::npos) slash = rel.size();
        const std::string seg = rel.substr(pos, slash - pos);
        if (seg.empty() || seg == "." || seg == "..") return false;
        pos = slash + 1;
    }
    return true;
}

}  // namespace

uint32_t Crc32(const void* data, size_t bytes) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < bytes; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xedb88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

bool PackSaveFolder(const std::string& rootDir, std::vector<uint8_t>* outBytes, uint32_t* outCrc32) {
    if (!outBytes || !outCrc32) return false;
    outBytes->clear();

    struct Entry {
        std::string rel;
        fs::path full;
    };
    std::vector<Entry> entries;

    std::error_code ec;
    if (!rootDir.empty() && fs::exists(rootDir, ec) && fs::is_directory(rootDir, ec)) {
        const fs::path root(rootDir);
        for (const auto& it : fs::recursive_directory_iterator(root, ec)) {
            if (ec) break;
            if (!it.is_regular_file(ec)) continue;
            fs::path relPath = fs::relative(it.path(), root, ec);
            if (ec) continue;
            std::string rel = relPath.generic_string();
            if (!IsSafeRelativePath(rel)) continue;
            entries.push_back({std::move(rel), it.path()});
        }
    }
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.rel < b.rel; });

    AppendU32(*outBytes, kSaveBundleMagic);
    AppendU32(*outBytes, static_cast<uint32_t>(entries.size()));

    for (const Entry& e : entries) {
        std::ifstream f(e.full, std::ios::binary | std::ios::ate);
        if (!f) return false;
        const std::streamoff sz = f.tellg();
        if (sz < 0) return false;
        const size_t fileSize = static_cast<size_t>(sz);
        if (outBytes->size() + 2 + e.rel.size() + 4 + fileSize > kMaxSaveBundleBytes) {
            DOTD_LOG("coop: save folder exceeds %u byte limit", static_cast<unsigned>(kMaxSaveBundleBytes));
            return false;
        }
        AppendU16(*outBytes, static_cast<uint16_t>(e.rel.size()));
        outBytes->insert(outBytes->end(), e.rel.begin(), e.rel.end());
        AppendU32(*outBytes, static_cast<uint32_t>(fileSize));
        if (fileSize > 0) {
            const size_t start = outBytes->size();
            outBytes->resize(start + fileSize);
            f.seekg(0, std::ios::beg);
            if (!f.read(reinterpret_cast<char*>(outBytes->data() + start), static_cast<std::streamsize>(fileSize))) {
                return false;
            }
        }
    }

    *outCrc32 = Crc32(outBytes->data(), outBytes->size());
    return true;
}

bool UnpackSaveFolder(const std::vector<uint8_t>& bytes, uint32_t expectedCrc32, const std::string& destDir) {
    if (destDir.empty() || bytes.size() < 8 || bytes.size() > kMaxSaveBundleBytes) return false;
    if (Crc32(bytes.data(), bytes.size()) != expectedCrc32) {
        DOTD_LOG("coop: save bundle CRC32 mismatch");
        return false;
    }

    size_t pos = 0;
    uint32_t magic = 0, count = 0;
    if (!ReadU32(bytes, &pos, &magic) || magic != kSaveBundleMagic) return false;
    if (!ReadU32(bytes, &pos, &count) || count > 4096u) return false;

    std::error_code ec;
    fs::remove_all(destDir, ec);
    fs::create_directories(destDir, ec);
    if (ec) return false;

    for (uint32_t i = 0; i < count; ++i) {
        uint16_t relLen = 0;
        if (!ReadU16(bytes, &pos, &relLen) || pos + relLen > bytes.size()) return false;
        std::string rel(reinterpret_cast<const char*>(bytes.data() + pos), relLen);
        pos += relLen;
        if (!IsSafeRelativePath(rel)) return false;

        uint32_t fileSize = 0;
        if (!ReadU32(bytes, &pos, &fileSize) || pos + fileSize > bytes.size()) return false;

        const fs::path target = fs::path(destDir) / fs::path(rel);
        fs::create_directories(target.parent_path(), ec);
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        if (fileSize > 0) {
            out.write(reinterpret_cast<const char*>(bytes.data() + pos), static_cast<std::streamsize>(fileSize));
            if (!out) return false;
        }
        pos += fileSize;
    }
    return pos == bytes.size();
}

std::string CreateGuestTempSaveDir() {
    std::error_code ec;
    const uint64_t nonce = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count() & 0xffffffull);
    const fs::path dir = fs::temp_directory_path(ec) /
                         ("dotd-coop-guest-" + std::to_string(static_cast<long long>(DOTD_COOP_GETPID())) + "-" +
                          std::to_string(static_cast<unsigned long long>(nonce)));
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir.string();
}

void CleanupGuestTempSaveDir(const std::string& dir) {
    if (dir.empty()) return;
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace dotd::platform::net
