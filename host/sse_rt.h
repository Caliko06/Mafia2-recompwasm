#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

// One MXCSR per guest thread, shared by every translation unit; defined once in host/cpu.c.
extern _Thread_local uint32_t rn_mxcsr;

// Xmm128 and its vector views (vf vd vi vu vl vq vs vw vc vb) are defined in rt.h. sse_lift.py writes packed SSE as
// Clang vector expressions on them: one SIMD128 instruction each under -msimd128, and the same C natively, where the
// Unicorn tests (tools/recomp/test_sse_unicorn.py, test_dll_unicorn.py) check it. The helpers below are the ops whose x86
// result generic vector C cannot say in one instruction: on wasm they use the matching intrinsic, natively a lane-exact
// body. test_*_unicorn.py --wasm runs the same cases compiled with emcc under Node.
#define RN_SSE static inline __attribute__((always_inline))

static inline Xmm128 ld128(Ctx *c, uint32_t a) { Xmm128 v; memcpy(&v, c->mem + a, 16); return v; }
static inline void st128(Ctx *c, uint32_t a, Xmm128 v) { memcpy(c->mem + a, &v, 16); }
static inline Xmm128 sse_ld32(Ctx *c,uint32_t a) { Xmm128 v={{0}}; memcpy(&v.u32[0],c->mem+a,4); return v; }
static inline Xmm128 sse_ld64(Ctx *c,uint32_t a) { Xmm128 v={{0}}; memcpy(&v.u64[0],c->mem+a,8); return v; }
static inline Xmm128 sse_zero(void) { Xmm128 v = {{0}}; return v; }

// minps/maxps/minpd/maxpd: a<b ? a : b (a>b ? a : b). A NaN in either operand, or equal values (+0 and -0), give the
// second (source) operand. wasm pmin(x,y) = y<x ? y : x and pmax(x,y) = x<y ? y : x, so the operands swap.
RN_SSE rn_v4f sse_minps(rn_v4f a, rn_v4f b) {
#ifdef __wasm_simd128__
    return (rn_v4f)wasm_f32x4_pmin((v128_t)b, (v128_t)a);
#else
    rn_v4i m = (rn_v4i)(a < b); return (rn_v4f)(((rn_v4i)a & m) | ((rn_v4i)b & ~m));
#endif
}
RN_SSE rn_v4f sse_maxps(rn_v4f a, rn_v4f b) {
#ifdef __wasm_simd128__
    return (rn_v4f)wasm_f32x4_pmax((v128_t)b, (v128_t)a);
#else
    rn_v4i m = (rn_v4i)(a > b); return (rn_v4f)(((rn_v4i)a & m) | ((rn_v4i)b & ~m));
#endif
}
RN_SSE rn_v2d sse_minpd(rn_v2d a, rn_v2d b) {
#ifdef __wasm_simd128__
    return (rn_v2d)wasm_f64x2_pmin((v128_t)b, (v128_t)a);
#else
    rn_v2l m = (rn_v2l)(a < b); return (rn_v2d)(((rn_v2l)a & m) | ((rn_v2l)b & ~m));
#endif
}
RN_SSE rn_v2d sse_maxpd(rn_v2d a, rn_v2d b) {
#ifdef __wasm_simd128__
    return (rn_v2d)wasm_f64x2_pmax((v128_t)b, (v128_t)a);
#else
    rn_v2l m = (rn_v2l)(a > b); return (rn_v2d)(((rn_v2l)a & m) | ((rn_v2l)b & ~m));
#endif
}

// cvttps2dq: truncate; NaN or outside int32 gives the integer indefinite 0x80000000.
RN_SSE rn_v4i sse_cvttps2dq(rn_v4f f) {
    rn_v4i ok = (rn_v4i)((f >= -2147483648.0f) & (f < 2147483648.0f)), ind = {INT32_MIN, INT32_MIN, INT32_MIN, INT32_MIN};
#ifdef __wasm_simd128__
    rn_v4i t = (rn_v4i)wasm_i32x4_trunc_sat_f32x4((v128_t)f);
#else
    rn_v4i t = __builtin_convertvector((rn_v4f)((rn_v4i)f & ok), rn_v4i);  // out-of-range lanes convert 0.0 (no UB)
#endif
    return (t & ok) | (ind & ~ok);
}

// Sign masks: movmskps, movmskpd, pmovmskb.
RN_SSE uint32_t sse_movmskps(Xmm128 s) {
#ifdef __wasm_simd128__
    return wasm_i32x4_bitmask((v128_t)s.vi);
#else
    return (s.u32[0] >> 31) | ((s.u32[1] >> 30) & 2) | ((s.u32[2] >> 29) & 4) | ((s.u32[3] >> 28) & 8);
#endif
}
RN_SSE uint32_t sse_movmskpd(Xmm128 s) {
#ifdef __wasm_simd128__
    return wasm_i64x2_bitmask((v128_t)s.vi);
#else
    return (uint32_t)(s.u64[0] >> 63) | (uint32_t)(s.u64[1] >> 63) << 1;
#endif
}
RN_SSE uint32_t sse_pmovmskb(Xmm128 s) {
#ifdef __wasm_simd128__
    return wasm_i8x16_bitmask((v128_t)s.vi);
#else
    uint32_t m = 0; for (int k = 0; k < 16; k++) m |= (uint32_t)(s.u8[k] >> 7) << k; return m;
#endif
}

// pmaddwd: signed 16x16 products, adjacent pairs summed with int32 wraparound (i32x4.dot_i16x8_s is exactly this).
RN_SSE rn_v4i sse_pmaddwd(rn_v8s a, rn_v8s b) {
#ifdef __wasm_simd128__
    return (rn_v4i)wasm_i32x4_dot_i16x8((v128_t)a, (v128_t)b);
#else
    Xmm128 r; for (int k = 0; k < 4; k++) r.u32[k] = (uint32_t)(a[2*k] * b[2*k]) + (uint32_t)(a[2*k+1] * b[2*k+1]); return r.vi;
#endif
}
// pmulhw: high 16 bits of the signed products.
RN_SSE rn_v8s sse_pmulhw(rn_v8s a, rn_v8s b) {
#ifdef __wasm_simd128__
    v128_t lo = wasm_i32x4_extmul_low_i16x8((v128_t)a, (v128_t)b), hi = wasm_i32x4_extmul_high_i16x8((v128_t)a, (v128_t)b);
    return (rn_v8s)wasm_i16x8_shuffle(lo, hi, 1, 3, 5, 7, 9, 11, 13, 15);
#else
    rn_v8s r; for (int k = 0; k < 8; k++) r[k] = (int16_t)((a[k] * b[k]) >> 16); return r;
#endif
}
// packsswb, packuswb, packssdw: saturating narrows of a (low half) and b (high half), signed sources.
RN_SSE rn_v16c sse_packsswb(rn_v8s a, rn_v8s b) {
#ifdef __wasm_simd128__
    return (rn_v16c)wasm_i8x16_narrow_i16x8((v128_t)a, (v128_t)b);
#else
    rn_v16c r; for (int k = 0; k < 16; k++) { int v = k < 8 ? a[k] : b[k-8]; r[k] = (int8_t)(v < -128 ? -128 : v > 127 ? 127 : v); } return r;
#endif
}
RN_SSE rn_v16b sse_packuswb(rn_v8s a, rn_v8s b) {
#ifdef __wasm_simd128__
    return (rn_v16b)wasm_u8x16_narrow_i16x8((v128_t)a, (v128_t)b);
#else
    rn_v16b r; for (int k = 0; k < 16; k++) { int v = k < 8 ? a[k] : b[k-8]; r[k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); } return r;
#endif
}
RN_SSE rn_v8s sse_packssdw(rn_v4i a, rn_v4i b) {
#ifdef __wasm_simd128__
    return (rn_v8s)wasm_i16x8_narrow_i32x4((v128_t)a, (v128_t)b);
#else
    rn_v8s r; for (int k = 0; k < 8; k++) { int32_t v = k < 4 ? a[k] : b[k-4]; r[k] = (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); } return r;
#endif
}
// CVTSD2SI / CVTSS2SI: round by MXCSR.RC (fast path: default round-to-nearest-even -> WASM f64/f32.nearest);
// NaN or outside int32 gives the integer indefinite 0x80000000 (Intel SDM).
// On WASM, i32.trunc_sat_f{64,32}_s already saturates r <= -2^31 (including -Inf) to INT32_MIN, so a single
// r < 2^31 check catches NaN and r >= 2^31 without UB.
static __attribute__((cold, noinline, const)) double sse_round_f64_rc(double v, uint32_t rc) {
  return rc == 1 ? floor(v) : rc == 2 ? ceil(v) : trunc(v);
}
static __attribute__((cold, noinline, const)) float sse_round_f32_rc(float v, uint32_t rc) {
  return rc == 1 ? floorf(v) : rc == 2 ? ceilf(v) : truncf(v);
}
static inline __attribute__((always_inline)) int32_t sse_cvtsd2si(double v) {
  uint32_t rc = rn_mxcsr & 0x6000u;
  double r = __builtin_expect(!rc, 1) ? __builtin_nearbyint(v) : sse_round_f64_rc(v, rc >> 13);
#ifdef __wasm__
  return r < 2147483648.0 ? __builtin_wasm_trunc_saturate_s_i32_f64(r) : INT32_MIN;
#else
  return r >= -2147483648.0 && r < 2147483648.0 ? (int32_t)r : INT32_MIN;
#endif
}
static inline __attribute__((always_inline)) int32_t sse_cvtss2si(float v) {
  uint32_t rc = rn_mxcsr & 0x6000u;
  float r = __builtin_expect(!rc, 1) ? __builtin_nearbyintf(v) : sse_round_f32_rc(v, rc >> 13);
#ifdef __wasm__
  return r < 2147483648.0f ? __builtin_wasm_trunc_saturate_s_i32_f32(r) : INT32_MIN;
#else
  return r >= -2147483648.0f && r < 2147483648.0f ? (int32_t)r : INT32_MIN;
#endif
}
static inline __attribute__((always_inline)) int32_t sse_cvttsd2si(double v) {
#ifdef __wasm__
  return v < 2147483648.0 ? __builtin_wasm_trunc_saturate_s_i32_f64(v) : INT32_MIN;
#else
  return v >= -2147483648.0 && v < 2147483648.0 ? (int32_t)v : INT32_MIN;
#endif
}
static inline __attribute__((always_inline)) int32_t sse_cvttss2si(float v) {
#ifdef __wasm__
  return v < 2147483648.0f ? __builtin_wasm_trunc_saturate_s_i32_f32(v) : INT32_MIN;
#else
  return v >= -2147483648.0f && v < 2147483648.0f ? (int32_t)v : INT32_MIN;
#endif
}
