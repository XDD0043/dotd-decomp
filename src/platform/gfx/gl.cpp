#include "platform/gfx/gl.h"

#include <cstdlib>
#include <cstring>

#include "platform/log.h"

namespace dotd::gfx::gl {

#define DOTD_GL_DEFINE(ret, name, args) PFN_##name name = nullptr;
DOTD_GL_FUNCTIONS(DOTD_GL_DEFINE)
#undef DOTD_GL_DEFINE
PFN_glInvalidateFramebuffer glInvalidateFramebuffer = nullptr;
PFN_glFramebufferTexture2DMultisampleEXT glFramebufferTexture2DMultisampleEXT = nullptr;
PFN_glRenderbufferStorageMultisampleEXT glRenderbufferStorageMultisampleEXT = nullptr;
PFN_glBufferStorageEXT glBufferStorageEXT = nullptr;
PFN_glMapBufferRange glMapBufferRange = nullptr;
PFN_glUnmapBuffer glUnmapBuffer = nullptr;
PFN_glFlushMappedBufferRange glFlushMappedBufferRange = nullptr;
PFN_glFenceSync glFenceSync = nullptr;
PFN_glClientWaitSync glClientWaitSync = nullptr;
PFN_glDeleteSync glDeleteSync = nullptr;
PFN_glShadingRateQCOM glShadingRateQCOM = nullptr;

bool Load(void* (*getProc)(const char* name)) {
    bool ok = true;
#define DOTD_GL_LOAD(ret, name, args)                                    \
    name = reinterpret_cast<PFN_##name>(getProc(#name));                 \
    if (!name) {                                                          \
        DOTD_LOG("gl: missing entry point %s", #name);                    \
        ok = false;                                                       \
    }
    DOTD_GL_FUNCTIONS(DOTD_GL_LOAD)
#undef DOTD_GL_LOAD
    glInvalidateFramebuffer = reinterpret_cast<PFN_glInvalidateFramebuffer>(getProc("glInvalidateFramebuffer"));
    glFramebufferTexture2DMultisampleEXT =
        reinterpret_cast<PFN_glFramebufferTexture2DMultisampleEXT>(getProc("glFramebufferTexture2DMultisampleEXT"));
    glRenderbufferStorageMultisampleEXT =
        reinterpret_cast<PFN_glRenderbufferStorageMultisampleEXT>(getProc("glRenderbufferStorageMultisampleEXT"));
    glBufferStorageEXT = reinterpret_cast<PFN_glBufferStorageEXT>(getProc("glBufferStorageEXT"));
    if (!glBufferStorageEXT) glBufferStorageEXT = reinterpret_cast<PFN_glBufferStorageEXT>(getProc("glBufferStorage"));
    glMapBufferRange = reinterpret_cast<PFN_glMapBufferRange>(getProc("glMapBufferRange"));
    glUnmapBuffer = reinterpret_cast<PFN_glUnmapBuffer>(getProc("glUnmapBuffer"));
    glFlushMappedBufferRange = reinterpret_cast<PFN_glFlushMappedBufferRange>(getProc("glFlushMappedBufferRange"));
    glFenceSync = reinterpret_cast<PFN_glFenceSync>(getProc("glFenceSync"));
    glClientWaitSync = reinterpret_cast<PFN_glClientWaitSync>(getProc("glClientWaitSync"));
    glDeleteSync = reinterpret_cast<PFN_glDeleteSync>(getProc("glDeleteSync"));
    glShadingRateQCOM = reinterpret_cast<PFN_glShadingRateQCOM>(getProc("glShadingRateQCOM"));
    return ok;
}

std::string ShaderSourceForContext(const char* glsl330) {
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
    static const char kDesktop[] = "#version 330 core\n";
    static const char kEs[] =
        "#version 300 es\n"
        "precision highp float;\n"
        "precision highp int;\n"
        "precision highp sampler2D;\n"
        "precision highp sampler3D;\n"
        "precision highp samplerCube;\n"
        "precision highp sampler2DShadow;\n";
    const size_t n = sizeof(kDesktop) - 1;
    if (std::strncmp(glsl330, kDesktop, n) == 0) {
        std::string text = std::string(kEs) + (glsl330 + n);
        // DEV (?DOTD_SHADER_SALT=word): a constant no shader uses, named after the word, so the browser's shader
        // cache has never seen any of the texts: the timings of a first visit.
        static const char* const salt = std::getenv("DOTD_SHADER_SALT");
        if (salt != nullptr && *salt != 0) text += std::string("const float dotd_salt_") + salt + " = 1.0;";
        return text;
    }
#else
    // DEV (DOTD_SHADER_SALT=word): the same natively: the driver's shader cache has never seen the texts (a first run,
    // or the first run after a driver update).
    static const char* const salt = std::getenv("DOTD_SHADER_SALT");
    if (salt != nullptr && *salt != 0) return std::string(glsl330) + "\nconst float dotd_salt_" + salt + " = 1.0;\n";
#endif
    return glsl330;
}

}  // namespace dotd::gfx::gl
