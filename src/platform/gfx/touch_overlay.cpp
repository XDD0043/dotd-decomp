// touch_overlay.cpp - In-game OpenGL ES touch controls renderer (see touch_overlay.h).
#include "platform/gfx/touch_overlay.h"

#ifdef __ANDROID__
#include <cstring>
#include <mutex>
#include <vector>

#include "platform/gfx/gl.h"
#include "platform/gfx/mesh.h"
#include "platform/log.h"

using namespace dotd::gfx::gl;

namespace dotd::gfx::touch_overlay {
namespace {

constexpr int kRingSlots = 4;
constexpr int kMaxQuads = 24;  // 14 buttons + 4 stick sprites + headroom
constexpr int kMaxVerts = kMaxQuads * 6;

struct OverlayVert {
    float x, y;
    float u, v;
};

std::mutex g_mutex;
bool g_visible = true;
bool g_hasAtlas = false;
bool g_atlasDirty = false;
int g_atlasW = 0;
int g_atlasH = 0;
std::vector<uint8_t> g_atlasRgba;  // retained so EGL context recreation re-uploads cleanly
std::vector<ButtonDesc> g_buttons;
StickAtlas g_stick{};

uint16_t g_d1 = 0, g_d2 = 0;
bool g_leftActive = false;
float g_leftBx = 0.0f, g_leftBy = 0.0f, g_leftKx = 0.0f, g_leftKy = 0.0f;
bool g_rightActive = false;
float g_rightBx = 0.0f, g_rightBy = 0.0f, g_rightKx = 0.0f, g_rightKy = 0.0f;

// GL resources (owned by the GL thread).
GLuint g_prog = 0;
GLint g_texLoc = -1;
GLuint g_atlasTex = 0;
GLuint g_vao[kRingSlots] = {};
GLuint g_vbo[kRingSlots] = {};
int g_slot = 0;
bool g_glInitTried = false;

const char* kOverlayVS =
    "#version 300 es\n"
    "layout(location = 0) in vec2 aPos;\n"
    "layout(location = 1) in vec2 aUV;\n"
    "out vec2 vUV;\n"
    "void main() {\n"
    "  vUV = aUV;\n"
    "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
    "}\n";

const char* kOverlayFS =
    "#version 300 es\n"
    "precision mediump float;\n"
    "uniform sampler2D uTex;\n"
    "in vec2 vUV;\n"
    "out vec4 oColor;\n"
    "void main() {\n"
    "  oColor = texture(uTex, vUV);\n"
    "}\n";

GLuint CompileShader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        DOTD_LOG("touch_overlay: shader compile failed: %s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

bool EnsureGl() {
    if (g_prog != 0) return true;
    if (g_glInitTried) return false;
    g_glInitTried = true;
    GLuint vs = CompileShader(GL_VERTEX_SHADER, kOverlayVS);
    GLuint fs = CompileShader(GL_FRAGMENT_SHADER, kOverlayFS);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return false;
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof log, nullptr, log);
        DOTD_LOG("touch_overlay: program link failed: %s", log);
        glDeleteProgram(p);
        return false;
    }
    g_prog = p;
    g_texLoc = glGetUniformLocation(g_prog, "uTex");
    GlUseProgram(g_prog);
    glUniform1i(g_texLoc, 0);

    glGenVertexArrays(kRingSlots, g_vao);
    glGenBuffers(kRingSlots, g_vbo);
    const GLsizeiptr bufBytes = static_cast<GLsizeiptr>(kMaxVerts * sizeof(OverlayVert));
    for (int i = 0; i < kRingSlots; ++i) {
        GlBindVertexArray(g_vao[i]);
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo[i]);
        glBufferData(GL_ARRAY_BUFFER, bufBytes, nullptr, GL_STREAM_DRAW);
        glVertexAttribPointer(0, 2, GL_FLOAT, 0, sizeof(OverlayVert), reinterpret_cast<const void*>(0));
        glVertexAttribPointer(1, 2, GL_FLOAT, 0, sizeof(OverlayVert), reinterpret_cast<const void*>(8));
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
    }
    return true;
}

inline void EmitQuad(OverlayVert* verts, int& count, float x0, float y0, float x1, float y1,
                     float u0, float v0, float u1, float v1) {
    if (count + 6 > kMaxVerts) return;
    // Normalized top-down [0..1] -> OpenGL NDC [-1..1] (Y flipped).
    const float lx = x0 * 2.0f - 1.0f;
    const float rx = x1 * 2.0f - 1.0f;
    const float ty = 1.0f - y0 * 2.0f;
    const float by = 1.0f - y1 * 2.0f;
    verts[count + 0] = {lx, ty, u0, v0};
    verts[count + 1] = {lx, by, u0, v1};
    verts[count + 2] = {rx, ty, u1, v0};
    verts[count + 3] = {rx, ty, u1, v0};
    verts[count + 4] = {lx, by, u0, v1};
    verts[count + 5] = {rx, by, u1, v1};
    count += 6;
}

}  // namespace

void UploadAtlas(int atlasW, int atlasH, const uint8_t* rgba, int buttonCount, const ButtonDesc* buttons,
                 const StickAtlas& stick) {
    if (atlasW <= 0 || atlasH <= 0 || rgba == nullptr) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_atlasW = atlasW;
    g_atlasH = atlasH;
    const size_t bytes = static_cast<size_t>(atlasW) * static_cast<size_t>(atlasH) * 4u;
    g_atlasRgba.assign(rgba, rgba + bytes);
    if (buttonCount > 0 && buttons != nullptr) {
        g_buttons.assign(buttons, buttons + buttonCount);
    } else {
        g_buttons.clear();
    }
    g_stick = stick;
    g_hasAtlas = true;
    g_atlasDirty = true;
}

void SetState(uint16_t d1, uint16_t d2, bool leftActive, float leftBx, float leftBy, float leftKx, float leftKy,
              bool rightActive, float rightBx, float rightBy, float rightKx, float rightKy) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_d1 = d1;
    g_d2 = d2;
    g_leftActive = leftActive;
    g_leftBx = leftBx;
    g_leftBy = leftBy;
    g_leftKx = leftKx;
    g_leftKy = leftKy;
    g_rightActive = rightActive;
    g_rightBx = rightBx;
    g_rightBy = rightBy;
    g_rightKx = rightKx;
    g_rightKy = rightKy;
}

void SetVisible(bool visible) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_visible = visible;
}

void Draw(int viewportW, int viewportH) {
    if (viewportW <= 0 || viewportH <= 0) return;

    OverlayVert verts[kMaxVerts];
    int vertCount = 0;
    bool uploadNow = false;
    int uploadW = 0, uploadH = 0;
    std::vector<uint8_t> uploadPixels;

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_visible || !g_hasAtlas) return;
        if (g_atlasDirty && !g_atlasRgba.empty()) {
            uploadNow = true;
            uploadW = g_atlasW;
            uploadH = g_atlasH;
            uploadPixels = g_atlasRgba;
            g_atlasDirty = false;
        }
        // Buttons
        for (const ButtonDesc& b : g_buttons) {
            const bool down = (((b.word == 1) ? g_d1 : g_d2) & b.bit) != 0;
            if (down) {
                EmitQuad(verts, vertCount, b.x0, b.y0, b.x1, b.y1, b.pressU0, b.pressV0, b.pressU1, b.pressV1);
            } else {
                EmitQuad(verts, vertCount, b.x0, b.y0, b.x1, b.y1, b.idleU0, b.idleV0, b.idleU1, b.idleV1);
            }
        }
        // Left stick (active or resting hint)
        if (g_leftActive) {
            EmitQuad(verts, vertCount,
                     g_leftBx - g_stick.leftRingRx, g_leftBy - g_stick.leftRingRy,
                     g_leftBx + g_stick.leftRingRx, g_leftBy + g_stick.leftRingRy,
                     g_stick.ringActiveUv[0], g_stick.ringActiveUv[1], g_stick.ringActiveUv[2], g_stick.ringActiveUv[3]);
            EmitQuad(verts, vertCount,
                     g_leftKx - g_stick.leftKnobRx, g_leftKy - g_stick.leftKnobRy,
                     g_leftKx + g_stick.leftKnobRx, g_leftKy + g_stick.leftKnobRy,
                     g_stick.knobActiveUv[0], g_stick.knobActiveUv[1], g_stick.knobActiveUv[2], g_stick.knobActiveUv[3]);
        } else {
            EmitQuad(verts, vertCount,
                     g_stick.leftHintX - g_stick.leftRingRx, g_stick.leftHintY - g_stick.leftRingRy,
                     g_stick.leftHintX + g_stick.leftRingRx, g_stick.leftHintY + g_stick.leftRingRy,
                     g_stick.ringIdleUv[0], g_stick.ringIdleUv[1], g_stick.ringIdleUv[2], g_stick.ringIdleUv[3]);
            EmitQuad(verts, vertCount,
                     g_stick.leftHintX - g_stick.leftKnobRx, g_stick.leftHintY - g_stick.leftKnobRy,
                     g_stick.leftHintX + g_stick.leftKnobRx, g_stick.leftHintY + g_stick.leftKnobRy,
                     g_stick.knobIdleUv[0], g_stick.knobIdleUv[1], g_stick.knobIdleUv[2], g_stick.knobIdleUv[3]);
        }
        // Right stick (shown only while dragging camera)
        if (g_rightActive) {
            EmitQuad(verts, vertCount,
                     g_rightBx - g_stick.rightRingRx, g_rightBy - g_stick.rightRingRy,
                     g_rightBx + g_stick.rightRingRx, g_rightBy + g_stick.rightRingRy,
                     g_stick.ringActiveUv[0], g_stick.ringActiveUv[1], g_stick.ringActiveUv[2], g_stick.ringActiveUv[3]);
            EmitQuad(verts, vertCount,
                     g_rightKx - g_stick.rightKnobRx, g_rightKy - g_stick.rightKnobRy,
                     g_rightKx + g_stick.rightKnobRx, g_rightKy + g_stick.rightKnobRy,
                     g_stick.knobActiveUv[0], g_stick.knobActiveUv[1], g_stick.knobActiveUv[2], g_stick.knobActiveUv[3]);
        }
    }

    if (vertCount == 0 || !EnsureGl()) return;

    if (uploadNow) {
        if (g_atlasTex == 0) glGenTextures(1, &g_atlasTex);
        GlActiveTexture(0);
        GlBindTexture2D(g_atlasTex);
        GlFlushActiveTexture();
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, uploadW, uploadH, 0, GL_RGBA, GL_UNSIGNED_BYTE, uploadPixels.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        GlTexParameter2D(GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        GlTexParameter2D(GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        GlTexParameter2D(GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        GlTexParameter2D(GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        DOTD_LOG("touch_overlay: uploaded %dx%d atlas (%zu KB)", uploadW, uploadH, uploadPixels.size() / 1024);
    }
    if (g_atlasTex == 0) return;

    const int slot = g_slot;
    g_slot = (g_slot + 1) % kRingSlots;

    GlCap(GL_DEPTH_TEST, false);
    GlCap(GL_CULL_FACE, false);
    GlDepthMask(false);
    GlCap(GL_BLEND, true);
    // Android Bitmap.Config.ARGB_8888 copyPixelsToBuffer delivers premultiplied RGBA.
    GlBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    GlShadingRate(GL_SHADING_RATE_1X1_PIXELS_QCOM);
    ApplyAlphaCoverage();

    GlUseProgram(g_prog);
    GlActiveTexture(0);
    GlBindTexture2D(g_atlasTex);
    GlBindVertexArray(g_vao[slot]);

    const GLsizeiptr bytes = static_cast<GLsizeiptr>(vertCount * sizeof(OverlayVert));
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo[slot]);
    void* dst = gl::glMapBufferRange != nullptr
                    ? gl::glMapBufferRange(GL_ARRAY_BUFFER, 0, bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT)
                    : nullptr;
    if (dst != nullptr) {
        std::memcpy(dst, verts, static_cast<size_t>(bytes));
        glUnmapBuffer(GL_ARRAY_BUFFER);
    } else {
        glBufferSubData(GL_ARRAY_BUFFER, 0, bytes, verts);
    }

    glDrawArrays(GL_TRIANGLES, 0, vertCount);
}

void Shutdown() {
    if (g_atlasTex != 0) {
        GlDeleteTexture(g_atlasTex);
        g_atlasTex = 0;
    }
    if (g_prog != 0) {
        glDeleteProgram(g_prog);
        g_prog = 0;
    }
    for (int i = 0; i < kRingSlots; ++i) {
        if (g_vao[i] != 0) {
            GlDeleteVertexArray(g_vao[i]);
            g_vao[i] = 0;
        }
        if (g_vbo[i] != 0) {
            glDeleteBuffers(1, &g_vbo[i]);
            g_vbo[i] = 0;
        }
    }
    g_glInitTried = false;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_hasAtlas) g_atlasDirty = true;  // re-upload cleanly if GL context is recreated
}

}  // namespace dotd::gfx::touch_overlay
#else
namespace dotd::gfx::touch_overlay {
void UploadAtlas(int, int, const uint8_t*, int, const ButtonDesc*, const StickAtlas&) {}
void SetState(uint16_t, uint16_t, bool, float, float, float, float, bool, float, float, float, float) {}
void SetVisible(bool) {}
void Draw(int, int) {}
void Shutdown() {}
}  // namespace dotd::gfx::touch_overlay
#endif
