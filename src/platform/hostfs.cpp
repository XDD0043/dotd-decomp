// hostfs.cpp - the native host file access (the web build's is web/hostfs_web.cpp).
#include "platform/hostfs.h"

#ifndef __EMSCRIPTEN__

#include <SDL3/SDL.h>

#ifdef __ANDROID__
#include "platform/android/pack_cache.h"
#endif
#include "platform/log.h"

namespace dotd::platform::hostfs {

struct File {
    SDL_IOStream* io = nullptr;
#ifdef __ANDROID__
    pack_cache::VirtualFile* vfile = nullptr;
#endif
};

bool Stat(const std::string& path, Info* info) {
#ifdef __ANDROID__
    if (pack_cache::IsActive() && pack_cache::Stat(path, info)) return true;
#endif
    SDL_PathInfo sdl;
    if (!SDL_GetPathInfo(path.c_str(), &sdl) || sdl.type == SDL_PATHTYPE_NONE) return false;
    info->isDir = sdl.type == SDL_PATHTYPE_DIRECTORY;
    info->size = info->isDir ? 0 : sdl.size;
    info->atime = static_cast<int64_t>(sdl.access_time / SDL_NS_PER_SECOND);
    info->mtime = static_cast<int64_t>(sdl.modify_time / SDL_NS_PER_SECOND);
    info->ctime = static_cast<int64_t>(sdl.create_time / SDL_NS_PER_SECOND);
    return true;
}

namespace {
SDL_EnumerationResult CollectName(void* userdata, const char*, const char* fname) {
    static_cast<std::vector<std::string>*>(userdata)->push_back(fname);
    return SDL_ENUM_CONTINUE;
}
}  // namespace

bool List(const std::string& dir, std::vector<std::string>* names) {
#ifdef __ANDROID__
    if (pack_cache::IsActive() && pack_cache::List(dir, names)) return true;
#endif
    return SDL_EnumerateDirectory(dir.c_str(), CollectName, names);
}

File* Open(const std::string& path) {
    std::string openPath = path;
#ifdef __ANDROID__
    if (pack_cache::IsActive()) {
        bool handled = false;
        std::string cachedPath;
        pack_cache::VirtualFile* vf = pack_cache::OpenVirtual(path, &handled, &cachedPath);
        if (handled) {
            if (vf != nullptr) {
                File* file = new File();
                file->vfile = vf;
                return file;
            }
            if (cachedPath.empty()) return nullptr;
            openPath = cachedPath;
        }
    }
#endif
    SDL_IOStream* io = SDL_IOFromFile(openPath.c_str(), "rb");
    if (!io) {
        DOTD_LOG("fs: cannot open %s: %s", openPath.c_str(), SDL_GetError());
        return nullptr;
    }
    File* file = new File();
    file->io = io;
    return file;
}

size_t Read(File* file, void* buffer, size_t bytes) {
#ifdef __ANDROID__
    if (file && file->vfile) return pack_cache::ReadVirtual(file->vfile, buffer, bytes);
#endif
    return bytes ? SDL_ReadIO(file->io, buffer, bytes) : 0;
}

bool Seek(File* file, uint64_t position) {
#ifdef __ANDROID__
    if (file && file->vfile) return pack_cache::SeekVirtual(file->vfile, position);
#endif
    return SDL_SeekIO(file->io, static_cast<Sint64>(position), SDL_IO_SEEK_SET) >= 0;
}

void Close(File* file) {
    if (!file) return;
#ifdef __ANDROID__
    if (file->vfile) {
        pack_cache::CloseVirtual(file->vfile);
        delete file;
        return;
    }
#endif
    SDL_CloseIO(file->io);
    delete file;
}

std::FILE* OpenStdio(const std::string& path) {
#ifdef __ANDROID__
    if (pack_cache::IsActive()) {
        bool handled = false;
        std::FILE* fp = pack_cache::OpenStdio(path, &handled);
        if (handled) return fp;
    }
#endif
    return std::fopen(path.c_str(), "rb");
}

}  // namespace dotd::platform::hostfs

#endif  // !__EMSCRIPTEN__
