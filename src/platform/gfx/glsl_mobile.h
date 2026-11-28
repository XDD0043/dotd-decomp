// glsl_mobile.h - rewrites of the translated uber-shader for simpler phone GPU compilers (new platform code, perf).
//
// Each rewrite keeps what the shaders compute; each has its own switch, off by default everywhere (a URL parameter on
// the web), until a phone has measured it. Audit and measurements: work/scratch-mobile-shaders/report.md.
//
// DOTD_DISCARD_SPLIT=1: a second GL program per variant without the alpha-test tail that cg_to_glsl.cpp appends to
// every pixel shader's main (the uniform-controlled `discard` and the alpha-to-coverage branch with fwidth). A draw
// whose alpha test cannot change anything (the RenderWare function outside 1..7: 8 = always, the opaque queues' state)
// uses it (cg_program.h AlphaTestFreeProgram): the tail of such a draw takes neither branch, so the pixels are the
// same. Why: a GPU compiler cannot know that the uniform never takes the discard branch, so every pixel shader is a
// "may discard" shader. ARM Mali then does no Forward Pixel Kill with it and updates depth late (after the shader), and
// the opaque queue draws far to near (the original's sort), so the overdraw is shaded in full; tile-based GPUs of other
// vendors (Adreno's LRZ, PowerVR's HSR) lose their early depth work the same way.
//
// DOTD_UNROLL_SKIN=1: the skinning loop "for ((wi = 0); (wi < numWeights); (wi++))", whose count the translated Cg
// assigns as literals just before it ("int numWeights = 0; (numWeights = 2); (numWeights = 4);"), unrolled: the
// weights' and indices' components become constant swizzles; the bone palette stays indexed by the vertex's indices.
// The same additions in the same order. (A compiler that does not propagate the constant keeps a dynamic loop with
// dynamically indexed vec4 components.)
//
// DOTD_TRIM_VARYINGS=1: the texture coordinate varying v_m_f4basetex as a vec2. The vertex stage writes its .xy from
// the texture coordinates and its .zw as the literal vec2(0.0, 0.0), the pixel stage reads only .xy; the pixel stage
// rebuilds the struct member as vec4(v, 0.0, 0.0) (an interpolated constant 0 is exactly 0). Two of the world shader's
// nine interpolated components fewer: the varying interpolation is a fixed cost per pixel (ARM: use the smallest
// varying types), large next to the world's pixel shader (two texture reads and a few multiplies).
#pragma once
#include <string>

namespace dotd::gfx::cg {

bool DiscardSplitEnabled();
// The pixel GLSL without the alpha-test tail; empty when `pixelGlsl` has none (DOTD_ALPHATEST=0, no colour output).
std::string WithoutAlphaTestTail(const std::string& pixelGlsl);

bool UnrollSkinEnabled();
// The vertex GLSL with the skinning loop unrolled (unchanged when it has none or it is not of the expected form).
std::string UnrollSkinLoop(const std::string& vertexGlsl);

bool TrimVaryingsEnabled();
// Both stages with v_m_f4basetex as a vec2 (unchanged, false, when either stage is not of the expected form).
bool TrimVaryings(std::string* vertexGlsl, std::string* pixelGlsl);

}  // namespace dotd::gfx::cg
