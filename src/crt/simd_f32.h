// simd_f32.h - Minimal bit-exact IEEE-754 float SIMD abstraction for x86 (SSE4.1/AVX2+FMA3) and ARM64 (NEON).
//
// Used by hot simulation/RenderWare loops (Bezier_SampleCurvePoints, RwMatrixMultiply, RpPTankAtomicRender) that require
// exact single-rounding fused multiply-add (matching PowerPC fmadds / VMX vmaddfp). Every lane computes the exact same
// IEEE-754 operation in the exact same order as the scalar code; callers check AnyMask(nan) and fall back to the scalar
// path on NaN so NaN payloads remain library-identical.
//
// Targets without mandatory hardware single-rounding FMA SIMD (e.g. WebAssembly simd128) leave DOTD_SIMD_F32 == 0 and
// use the scalar path.
#pragma once

#include <cstdint>

#include "crt/ppc_ops.h"

#if DOTD_PPC_HW_FMA
#define DOTD_SIMD_F32 1
#define DOTD_SIMD_X86 1
#define DOTD_SIMD_NEON 0
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define DOTD_SIMD_F32 1
#define DOTD_SIMD_X86 0
#define DOTD_SIMD_NEON 1
#else
#define DOTD_SIMD_F32 0
#define DOTD_SIMD_X86 0
#define DOTD_SIMD_NEON 0
#endif

#if DOTD_SIMD_F32

namespace dotd::simd {

inline bool Available() {
#if DOTD_SIMD_X86
    return ppc::detail::g_hardwareFma;
#else
    return true;  // AArch64 NEON with hardware FMA (vfmaq_f32) is mandatory on all ARM64 CPUs
#endif
}

// =================================================================================================
// 4-lane float vector (SSE4.1+FMA3 / ARM64 NEON)
// =================================================================================================
#if DOTD_SIMD_X86

using F32x4 = __m128;
using Mask4 = __m128;

inline F32x4 Load4(const float* p) { return _mm_loadu_ps(p); }
inline void Store4(float* p, F32x4 v) { _mm_storeu_ps(p, v); }
inline F32x4 Splat4(float x) { return _mm_set1_ps(x); }
inline F32x4 Zero4() { return _mm_setzero_ps(); }
template <int Lane>
inline F32x4 SplatLane4(F32x4 v) {
    return _mm_shuffle_ps(v, v, _MM_SHUFFLE(Lane, Lane, Lane, Lane));
}

inline F32x4 Add4(F32x4 a, F32x4 b) { return _mm_add_ps(a, b); }
inline F32x4 Sub4(F32x4 a, F32x4 b) { return _mm_sub_ps(a, b); }
// Single-rounding a * b + c (IEEE-754 fusedMultiplyAdd).
inline F32x4 Fmadd4(F32x4 a, F32x4 b, F32x4 c) { return _mm_fmadd_ps(a, b, c); }
// Flip sign bit of every lane (bit-exact including signed zero).
inline F32x4 FlipSign4(F32x4 v) { return _mm_xor_ps(v, _mm_set1_ps(-0.0f)); }
// Round to integer in the current rounding mode without raising FE_INEXACT (matches std::nearbyint).
inline F32x4 NearbyInt4(F32x4 v) { return _mm_round_ps(v, _MM_FROUND_CUR_DIRECTION | _MM_FROUND_NO_EXC); }
// Ordered compare (a >= b): returns trueVal where a >= b, else falseVal (NaN selects falseVal).
inline F32x4 SelectGe4(F32x4 a, F32x4 b, F32x4 trueVal, F32x4 falseVal) {
    return _mm_blendv_ps(falseVal, trueVal, _mm_cmpge_ps(a, b));
}
// Flush denormals (exponent == 0) to zero of the same sign (PowerPC VMX non-Java mode).
inline F32x4 Ftz4(F32x4 x) {
    const __m128i bits = _mm_castps_si128(x);
    const __m128i tiny = _mm_cmpeq_epi32(_mm_and_si128(bits, _mm_set1_epi32(0x7f800000)), _mm_setzero_si128());
    return _mm_castsi128_ps(_mm_andnot_si128(_mm_and_si128(tiny, _mm_set1_epi32(0x7fffffff)), bits));
}

inline Mask4 ZeroMask4() { return _mm_setzero_ps(); }
inline Mask4 NanMask4(F32x4 v) { return _mm_cmpunord_ps(v, v); }
inline Mask4 OrMask4(Mask4 a, Mask4 b) { return _mm_or_ps(a, b); }
inline bool AnyMask4(Mask4 m) { return _mm_movemask_ps(m) != 0; }

inline void Transpose4x4(F32x4& r0, F32x4& r1, F32x4& r2, F32x4& r3) { _MM_TRANSPOSE4_PS(r0, r1, r2, r3); }

// Load 4 interleaved (even, odd) pairs from p[0..7] into even=[p0,p2,p4,p6], odd=[p1,p3,p5,p7].
inline void LoadDeinterleave2x4(const float* p, F32x4& even, F32x4& odd) {
    const __m128 s01 = _mm_loadu_ps(p);
    const __m128 s23 = _mm_loadu_ps(p + 4);
    even = _mm_shuffle_ps(s01, s23, _MM_SHUFFLE(2, 0, 2, 0));
    odd = _mm_shuffle_ps(s01, s23, _MM_SHUFFLE(3, 1, 3, 1));
}

// =================================================================================================
// Wide float vector for horizontal batching (8 lanes AVX2 on x86)
// =================================================================================================
constexpr int32_t kWideLanes = 8;
using F32xW = __m256;

inline F32xW LoadW(const float* p) { return _mm256_loadu_ps(p); }
inline void StoreW(float* p, F32xW v) { _mm256_storeu_ps(p, v); }
inline F32xW SplatW(float x) { return _mm256_set1_ps(x); }
inline F32xW SubW(F32xW a, F32xW b) { return _mm256_sub_ps(a, b); }
inline F32xW FmaddW(F32xW a, F32xW b, F32xW c) { return _mm256_fmadd_ps(a, b, c); }
inline void EndWide() { _mm256_zeroupper(); }

#elif DOTD_SIMD_NEON

using F32x4 = float32x4_t;
using Mask4 = uint32x4_t;

inline F32x4 Load4(const float* p) { return vld1q_f32(p); }
inline void Store4(float* p, F32x4 v) { vst1q_f32(p, v); }
inline F32x4 Splat4(float x) { return vdupq_n_f32(x); }
inline F32x4 Zero4() { return vdupq_n_f32(0.0f); }
template <int Lane>
inline F32x4 SplatLane4(F32x4 v) {
    return vdupq_laneq_f32(v, Lane);
}

inline F32x4 Add4(F32x4 a, F32x4 b) { return vaddq_f32(a, b); }
inline F32x4 Sub4(F32x4 a, F32x4 b) { return vsubq_f32(a, b); }
// Note: vfmaq_f32(c, a, b) computes c + a * b with single IEEE-754 rounding.
inline F32x4 Fmadd4(F32x4 a, F32x4 b, F32x4 c) { return vfmaq_f32(c, a, b); }
inline F32x4 FlipSign4(F32x4 v) {
    return vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(v), vdupq_n_u32(0x80000000u)));
}
inline F32x4 NearbyInt4(F32x4 v) { return vrndiq_f32(v); }
inline F32x4 SelectGe4(F32x4 a, F32x4 b, F32x4 trueVal, F32x4 falseVal) {
    return vbslq_f32(vcgeq_f32(a, b), trueVal, falseVal);
}
inline F32x4 Ftz4(F32x4 x) {
    const uint32x4_t bits = vreinterpretq_u32_f32(x);
    const uint32x4_t tiny = vceqq_u32(vandq_u32(bits, vdupq_n_u32(0x7f800000u)), vdupq_n_u32(0));
    const uint32x4_t sign = vandq_u32(bits, vdupq_n_u32(0x80000000u));
    return vreinterpretq_f32_u32(vbslq_u32(tiny, sign, bits));
}

inline Mask4 ZeroMask4() { return vdupq_n_u32(0); }
inline Mask4 NanMask4(F32x4 v) { return vmvnq_u32(vceqq_f32(v, v)); }
inline Mask4 OrMask4(Mask4 a, Mask4 b) { return vorrq_u32(a, b); }
inline bool AnyMask4(Mask4 m) { return vmaxvq_u32(m) != 0; }

inline void Transpose4x4(F32x4& r0, F32x4& r1, F32x4& r2, F32x4& r3) {
    const float32x4_t t0 = vtrn1q_f32(r0, r1);
    const float32x4_t t1 = vtrn2q_f32(r0, r1);
    const float32x4_t t2 = vtrn1q_f32(r2, r3);
    const float32x4_t t3 = vtrn2q_f32(r2, r3);
    r0 = vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(t0), vreinterpretq_f64_f32(t2)));
    r1 = vreinterpretq_f32_f64(vzip1q_f64(vreinterpretq_f64_f32(t1), vreinterpretq_f64_f32(t3)));
    r2 = vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(t0), vreinterpretq_f64_f32(t2)));
    r3 = vreinterpretq_f32_f64(vzip2q_f64(vreinterpretq_f64_f32(t1), vreinterpretq_f64_f32(t3)));
}

inline void LoadDeinterleave2x4(const float* p, F32x4& even, F32x4& odd) {
    const float32x4x2_t pairs = vld2q_f32(p);
    even = pairs.val[0];
    odd = pairs.val[1];
}

// =================================================================================================
// Wide float vector for horizontal batching (4 lanes NEON on ARM64)
// =================================================================================================
constexpr int32_t kWideLanes = 4;
using F32xW = float32x4_t;

inline F32xW LoadW(const float* p) { return vld1q_f32(p); }
inline void StoreW(float* p, F32xW v) { vst1q_f32(p, v); }
inline F32xW SplatW(float x) { return vdupq_n_f32(x); }
inline F32xW SubW(F32xW a, F32xW b) { return vsubq_f32(a, b); }
inline F32xW FmaddW(F32xW a, F32xW b, F32xW c) { return vfmaq_f32(c, a, b); }
inline void EndWide() {}

#endif

}  // namespace dotd::simd

#endif  // DOTD_SIMD_F32
