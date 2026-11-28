// glsl_scalarize.h - the uber-shader's small light arrays as plain variables (new platform code, perf).
//
// The translated stages keep the Cg's light arrays: the vertex outputs / pixel inputs m_af4LightTS[N] (N = 1..4), the
// pixel stage's g_af4PointLight[N] / g_af4DirLight[N], filled and read in loops with a constant count
// ("for ((i = 0); (i < N); (i++))"). Adreno phone GPUs (seen on an Adreno 730 under Chrome/ANGLE, 2026-11-28) shade such a
// pixel program several times more slowly than the same program without them: LVL010's arena after the first fight's
// cutscene, whose world draws with PointLight=1 (one g_af4PointLight[1]), ran at 25 fps where the fight's world without
// point lights ran at 100.
//
// Scalarize rewrites both stages of a variant the same way, without changing what they compute:
//   1. every loop over `i` with a literal count up to 16 is unrolled (the body once per value of i, i given the
//      literal; afterwards i holds the count, as after the loop);
//   2. "[(a + b)]" with two literals becomes "[a+b]";
//   3. every non-uniform vec4 array (a global, a struct member, a vertex output / pixel input) whose every use is a
//      literal index or a whole-array copy becomes N variables name_0 .. name_N-1.
// When an array has another use (in either stage), step 3 leaves every array of the variant as it is. Uniform arrays
// and the bone palette (indexed by the vertex's bone indices) are never touched.
//
// Measured on that phone (2026-11-28): the arena at the display's 120 fps with it, 25-37 fps without. On by default on
// the web build, off natively (desktop GPUs do not need it; the native pictures stay as they were); DOTD_SCALARIZE=0 / 1
// (a URL parameter on the web) wins (README "Light arrays").
#pragma once
#include <string>

namespace dotd::gfx::cg {

bool ScalarizeEnabled();
// Rewrites the two stages' GLSL in place (see above). False when step 3 had to leave the arrays (logged once).
bool Scalarize(std::string* vertexGlsl, std::string* pixelGlsl);

}  // namespace dotd::gfx::cg
