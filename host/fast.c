// Native host fast-paths for verified statically linked MSVC CRT memory/string and math functions
// in GOG mafia2.exe and PhysXCore.dll (tools/recomp/target.py HOST_FUNCS).
//
// Each hook returns 1 when it completes the full guest function (return value, return address, stack,
// callee-saved registers and x87 stack matching the original binary), or 0 to fall back to the lifted
// x86 body (e.g. RN_NO_FAST=1, out-of-bounds/null pointer faults, Unicorn difftest unmapped pages,
// DF=1, NaN/Inf/domain errors, or non-default MXCSR/FCW modes).
//
// Under emcc (-pthread / +bulk-memory), __builtin_memmove / __builtin_memcpy / __builtin_memset lower
// directly to WASM memory.copy and memory.fill; sqrt/floor/ceil lower to WASM f64.sqrt/f64.floor/f64.ceil.
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif
#include "rt.h"
#include "host.h"

// Opt-out gate: enabled by default; set RN_NO_FAST=1 to bypass all fast-paths and run lifted x86 bodies.
static _Atomic int fast_enabled_state = -1;
static __attribute__((cold, noinline)) int rn_fast_init(void) {
    const char *e = getenv("RN_NO_FAST");
    int s = !(e && *e && strcmp(e, "0") != 0);
    atomic_store_explicit(&fast_enabled_state, s, memory_order_relaxed);
    return s;
}
static inline int rn_fast_on(void) {
    int s = atomic_load_explicit(&fast_enabled_state, memory_order_relaxed);
    return __builtin_expect(s >= 0, 1) ? s : rn_fast_init();
}

static inline void fast_ret(Ctx *c, uint32_t sp) {
    c->ret = pl_ld(c->mem + sp, 4);
    c->r[ESP] = sp + 4;
}

static inline int fast_ok(const Ctx *c, uint64_t p, uint64_t n) {
    return p >= LOW && p + n <= c->memsz;
}

static inline int fast_overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn) {
    return a < b + bn && b < a + an;
}

static inline int fast_ref_gap(uint32_t p, uint32_t n) {
#ifdef RN_REF_MAP
    if (!n) return 0;
    for (uint32_t k = p >> 12, end = (p + n - 1) >> 12; k <= end; k++)
        if (rn_ref_unmapped[k]) return 1;
#endif
    (void)p; (void)n;
    return 0;
}

#ifdef __wasm_simd128__
// Fast SIMD128 NUL finder: wasm_i8x16_all_true lowers to a single uminv on ARM64 (no bitmask per chunk).
static inline const uint8_t *fast_memchr0_buf(const uint8_t *p, uint32_t lim) {
    uint32_t i = 0;
    for (; i + 16 <= lim; i += 16) {
        v128_t v = wasm_v128_load(p + i);
        if (__builtin_expect(!wasm_i8x16_all_true(v), 0)) {
            int32_t m = wasm_i8x16_bitmask(wasm_i8x16_eq(v, wasm_i8x16_splat(0)));
            return p + i + (uint32_t)__builtin_ctz((uint32_t)m);
        }
    }
    for (; i < lim; i++) if (!p[i]) return p + i;
    return NULL;
}
static inline const uint8_t *fast_memchr_buf(const uint8_t *p, uint8_t needle, uint32_t lim) {
    if (!needle) return fast_memchr0_buf(p, lim);
    v128_t vn = wasm_i8x16_splat((int8_t)needle);
    uint32_t i = 0;
    for (; i + 16 <= lim; i += 16) {
        v128_t eq = wasm_i8x16_eq(wasm_v128_load(p + i), vn);
        if (__builtin_expect(wasm_v128_any_true(eq), 0))
            return p + i + (uint32_t)__builtin_ctz((uint32_t)wasm_i8x16_bitmask(eq));
    }
    for (; i < lim; i++) if (p[i] == needle) return p + i;
    return NULL;
}
#else
static inline const uint8_t *fast_memchr0_buf(const uint8_t *p, uint32_t lim) {
    return (const uint8_t *)memchr(p, 0, lim);
}
static inline const uint8_t *fast_memchr_buf(const uint8_t *p, uint8_t needle, uint32_t lim) {
    return (const uint8_t *)memchr(p, needle, lim);
}
#endif

// ---- CRT memory functions (cdecl: ret 0, returns dst in EAX) ----------------------------------------

// MSVC memcpy & memmove: mafia2.exe 0x00e73200 (memcpy), 0x00e75b50 (memmove);
// PhysXCore.dll 0x101e19c0 (memcpy), 0x101e1ea0 (memmove).
// Verified (Capstone + objdump): all four share the identical MSVC body that checks dst > src && dst < src+n
// and copies backward on overlap. WASM memory.copy (via __builtin_memmove) is overlap-safe by spec.
int rn_fast_memcpy(Ctx *c) {
    if (__builtin_expect(!rn_fast_on() || c->df, 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 16) || fast_ref_gap(sp, 16), 0)) return 0;
    uint32_t dst = pl_ld(c->mem + sp + 4, 4);
    uint32_t src = pl_ld(c->mem + sp + 8, 4);
    uint32_t n   = pl_ld(c->mem + sp + 12, 4);
    if (n) {
        if (__builtin_expect(!fast_ok(c, dst, n) || !fast_ok(c, src, n) ||
                             fast_ref_gap(dst, n) || fast_ref_gap(src, n), 0)) return 0;
        __builtin_memmove(c->mem + dst, c->mem + src, n);
    }
    c->r[EAX] = dst;
    fast_ret(c, sp);
    return 1;
}

// MSVC memset: mafia2.exe 0x00e72ba0, PhysXCore.dll 0x101e1e20.
// Verified (Capstone + objdump): cdecl(dst, val, n); n==0 returns dst without touching dst.
int rn_fast_memset(Ctx *c) {
    if (__builtin_expect(!rn_fast_on() || c->df, 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 16) || fast_ref_gap(sp, 16), 0)) return 0;
    uint32_t dst = pl_ld(c->mem + sp + 4, 4);
    uint32_t val = pl_ld(c->mem + sp + 8, 4);
    uint32_t n   = pl_ld(c->mem + sp + 12, 4);
    if (n) {
        if (__builtin_expect(!fast_ok(c, dst, n) || fast_ref_gap(dst, n), 0)) return 0;
        __builtin_memset(c->mem + dst, (uint8_t)val, n);
    }
    c->r[EAX] = dst;
    fast_ret(c, sp);
    return 1;
}

// MSVC memchr: mafia2.exe 0x00e788f0.
// Verified (Capstone + objdump): cdecl(buf, ch, n); n==0 returns 0 without reading buf.
int rn_fast_memchr(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 16) || fast_ref_gap(sp, 16), 0)) return 0;
    uint32_t buf = pl_ld(c->mem + sp + 4, 4);
    uint32_t ch  = pl_ld(c->mem + sp + 8, 4);
    uint32_t n   = pl_ld(c->mem + sp + 12, 4);
    if (!n) {
        c->r[EAX] = 0;
        fast_ret(c, sp);
        return 1;
    }
    if (__builtin_expect(buf < LOW || buf >= c->memsz, 0)) return 0;
    uint32_t avail = c->memsz - buf;
    uint32_t lim = n < avail ? n : avail;
    const uint8_t *p = c->mem + buf;
    const uint8_t *hit = fast_memchr_buf(p, (uint8_t)ch, lim);
    if (hit) {
        uint32_t off = (uint32_t)(hit - p);
        if (__builtin_expect(fast_ref_gap(buf, off + 1), 0)) return 0;
        c->r[EAX] = buf + off;
    } else {
        if (__builtin_expect(n > avail || fast_ref_gap(buf, n), 0)) return 0;
        c->r[EAX] = 0;
    }
    fast_ret(c, sp);
    return 1;
}

// ---- CRT string functions (cdecl: ret 0) ------------------------------------------------------------

// MSVC strlen: mafia2.exe 0x00e7e9c0, PhysXCore.dll 0x101ef8e0.
// Verified (Capstone + objdump): cdecl(s); returns byte length in EAX.
int rn_fast_strlen(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 8) || fast_ref_gap(sp, 8), 0)) return 0;
    uint32_t s = pl_ld(c->mem + sp + 4, 4);
    if (__builtin_expect(s < LOW || s >= c->memsz, 0)) return 0;
    const uint8_t *p = c->mem + s;
    const uint8_t *z = fast_memchr0_buf(p, c->memsz - s);
    if (__builtin_expect(!z, 0)) return 0;
    uint32_t len = (uint32_t)(z - p);
    if (__builtin_expect(fast_ref_gap(s, len + 1), 0)) return 0;
    c->r[EAX] = len;
    fast_ret(c, sp);
    return 1;
}

// MSVC strcmp: mafia2.exe 0x00e7ebf0, PhysXCore.dll 0x101e5d50.
// Verified (Capstone + objdump): cdecl(s1, s2); unsigned byte compare, returns strictly -1, 0, or +1
// (sbb eax,eax; shl eax,1; add eax,1).
int rn_fast_strcmp(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 12) || fast_ref_gap(sp, 12), 0)) return 0;
    uint32_t s1 = pl_ld(c->mem + sp + 4, 4);
    uint32_t s2 = pl_ld(c->mem + sp + 8, 4);
    if (__builtin_expect(s1 < LOW || s2 < LOW || s1 >= c->memsz || s2 >= c->memsz, 0)) return 0;
    uint32_t lim1 = c->memsz - s1, lim2 = c->memsz - s2;
    uint32_t lim = lim1 < lim2 ? lim1 : lim2;
    const uint8_t *a = c->mem + s1, *b = c->mem + s2;
    uint32_t i = 0;
#ifdef __wasm_simd128__
    for (; i + 16 <= lim; i += 16) {
        v128_t va = wasm_v128_load(a + i), vb = wasm_v128_load(b + i);
        v128_t ok = wasm_v128_and(va, wasm_i8x16_eq(va, vb));
        if (__builtin_expect(!wasm_i8x16_all_true(ok), 0)) {
            int32_t m = wasm_i8x16_bitmask(wasm_i8x16_eq(ok, wasm_i8x16_splat(0)));
            i += (uint32_t)__builtin_ctz((uint32_t)m);
            uint8_t ca = a[i], cb = b[i];
            if (__builtin_expect(fast_ref_gap(s1, i + 1) || fast_ref_gap(s2, i + 1), 0)) return 0;
            c->r[EAX] = ca < cb ? 0xffffffffu : (ca > cb ? 1u : 0u);
            fast_ret(c, sp);
            return 1;
        }
    }
#endif
    for (; i < lim; i++) {
        uint8_t ca = a[i], cb = b[i];
        if (ca != cb || !ca) {
            if (__builtin_expect(fast_ref_gap(s1, i + 1) || fast_ref_gap(s2, i + 1), 0)) return 0;
            c->r[EAX] = ca < cb ? 0xffffffffu : (ca > cb ? 1u : 0u);
            fast_ret(c, sp);
            return 1;
        }
    }
    return 0;
}

// MSVC strncmp: mafia2.exe 0x00e7577c, PhysXCore.dll 0x101f8366.
// Verified (Capstone + objdump): cdecl(s1, s2, n); n==0 -> 0; mismatch returns (uint8_t)s1[i] - (uint8_t)s2[i].
int rn_fast_strncmp(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 16) || fast_ref_gap(sp, 16), 0)) return 0;
    uint32_t s1 = pl_ld(c->mem + sp + 4, 4);
    uint32_t s2 = pl_ld(c->mem + sp + 8, 4);
    uint32_t n  = pl_ld(c->mem + sp + 12, 4);
    if (!n) {
        c->r[EAX] = 0;
        fast_ret(c, sp);
        return 1;
    }
    if (__builtin_expect(s1 < LOW || s2 < LOW || s1 >= c->memsz || s2 >= c->memsz, 0)) return 0;
    uint32_t lim1 = c->memsz - s1, lim2 = c->memsz - s2;
    uint32_t avail = lim1 < lim2 ? lim1 : lim2;
    uint32_t lim = n < avail ? n : avail;
    const uint8_t *a = c->mem + s1, *b = c->mem + s2;
    uint32_t i = 0;
#ifdef __wasm_simd128__
    for (; i + 16 <= lim; i += 16) {
        v128_t va = wasm_v128_load(a + i), vb = wasm_v128_load(b + i);
        v128_t ok = wasm_v128_and(va, wasm_i8x16_eq(va, vb));
        if (__builtin_expect(!wasm_i8x16_all_true(ok), 0)) {
            int32_t m = wasm_i8x16_bitmask(wasm_i8x16_eq(ok, wasm_i8x16_splat(0)));
            i += (uint32_t)__builtin_ctz((uint32_t)m);
            uint8_t ca = a[i], cb = b[i];
            if (__builtin_expect(fast_ref_gap(s1, i + 1) || fast_ref_gap(s2, i + 1), 0)) return 0;
            c->r[EAX] = (uint32_t)((int32_t)ca - (int32_t)cb);
            fast_ret(c, sp);
            return 1;
        }
    }
#endif
    for (; i < lim; i++) {
        uint8_t ca = a[i], cb = b[i];
        if (ca != cb || !ca) {
            if (__builtin_expect(fast_ref_gap(s1, i + 1) || fast_ref_gap(s2, i + 1), 0)) return 0;
            c->r[EAX] = (uint32_t)((int32_t)ca - (int32_t)cb);
            fast_ret(c, sp);
            return 1;
        }
    }
    if (__builtin_expect(n > avail || fast_ref_gap(s1, n) || fast_ref_gap(s2, n), 0)) return 0;
    c->r[EAX] = 0;
    fast_ret(c, sp);
    return 1;
}

// MSVC strchr: mafia2.exe 0x00e72ae0.
// Verified (Capstone + objdump): cdecl(s, ch); matches (uint8_t)ch including terminating NUL.
int rn_fast_strchr(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 12) || fast_ref_gap(sp, 12), 0)) return 0;
    uint32_t s = pl_ld(c->mem + sp + 4, 4);
    uint8_t ch = (uint8_t)pl_ld(c->mem + sp + 8, 4);
    if (__builtin_expect(s < LOW || s >= c->memsz, 0)) return 0;
    const uint8_t *p = c->mem + s;
    uint32_t avail = c->memsz - s;
    if (!ch) {
        const uint8_t *z = fast_memchr0_buf(p, avail);
        if (__builtin_expect(!z, 0)) return 0;
        uint32_t off = (uint32_t)(z - p);
        if (__builtin_expect(fast_ref_gap(s, off + 1), 0)) return 0;
        c->r[EAX] = s + off;
        fast_ret(c, sp);
        return 1;
    }
    uint32_t i = 0;
#ifdef __wasm_simd128__
    v128_t vn = wasm_i8x16_splat((int8_t)ch);
    for (; i + 16 <= avail; i += 16) {
        v128_t va = wasm_v128_load(p + i);
        v128_t ok = wasm_v128_andnot(va, wasm_i8x16_eq(va, vn));
        if (__builtin_expect(!wasm_i8x16_all_true(ok), 0)) {
            int32_t m = wasm_i8x16_bitmask(wasm_i8x16_eq(ok, wasm_i8x16_splat(0)));
            i += (uint32_t)__builtin_ctz((uint32_t)m);
            if (__builtin_expect(fast_ref_gap(s, i + 1), 0)) return 0;
            c->r[EAX] = p[i] == ch ? s + i : 0;
            fast_ret(c, sp);
            return 1;
        }
    }
#endif
    for (; i < avail; i++) {
        uint8_t b = p[i];
        if (b == ch) {
            if (__builtin_expect(fast_ref_gap(s, i + 1), 0)) return 0;
            c->r[EAX] = s + i;
            fast_ret(c, sp);
            return 1;
        }
        if (!b) {
            if (__builtin_expect(fast_ref_gap(s, i + 1), 0)) return 0;
            c->r[EAX] = 0;
            fast_ret(c, sp);
            return 1;
        }
    }
    return 0;
}

// MSVC strcpy: mafia2.exe 0x00e7eaf0.
// Verified (Capstone + objdump): cdecl(dst, src); returns dst in EAX. Overlapping buffers fall back to lifted.
int rn_fast_strcpy(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 12) || fast_ref_gap(sp, 12), 0)) return 0;
    uint32_t dst = pl_ld(c->mem + sp + 4, 4);
    uint32_t src = pl_ld(c->mem + sp + 8, 4);
    if (__builtin_expect(src < LOW || src >= c->memsz, 0)) return 0;
    const uint8_t *p = c->mem + src;
    const uint8_t *z = fast_memchr_buf(p, 0, c->memsz - src);
    if (__builtin_expect(!z, 0)) return 0;
    uint32_t len = (uint32_t)(z - p) + 1;
    if (__builtin_expect(!fast_ok(c, dst, len) || fast_overlap(dst, len, src, len) ||
                         fast_ref_gap(src, len) || fast_ref_gap(dst, len), 0)) return 0;
    __builtin_memcpy(c->mem + dst, p, len);
    c->r[EAX] = dst;
    fast_ret(c, sp);
    return 1;
}

// MSVC strncpy: mafia2.exe 0x00e729a0.
// Verified (Capstone + objdump): cdecl(dst, src, n); copies up to n bytes, zero-pads remainder, returns dst.
int rn_fast_strncpy(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 16) || fast_ref_gap(sp, 16), 0)) return 0;
    uint32_t dst = pl_ld(c->mem + sp + 4, 4);
    uint32_t src = pl_ld(c->mem + sp + 8, 4);
    uint32_t n   = pl_ld(c->mem + sp + 12, 4);
    if (!n) {
        c->r[EAX] = dst;
        fast_ret(c, sp);
        return 1;
    }
    if (__builtin_expect(!fast_ok(c, dst, n) || src < LOW || src >= c->memsz || fast_ref_gap(dst, n), 0)) return 0;
    uint32_t avail = c->memsz - src;
    uint32_t lim = n < avail ? n : avail;
    const uint8_t *p = c->mem + src;
    const uint8_t *z = fast_memchr_buf(p, 0, lim);
    if (z) {
        uint32_t k = (uint32_t)(z - p);
        if (__builtin_expect(fast_overlap(dst, n, src, k + 1) || fast_ref_gap(src, k + 1), 0)) return 0;
        if (k) __builtin_memcpy(c->mem + dst, p, k);
        __builtin_memset(c->mem + dst + k, 0, n - k);
    } else {
        if (__builtin_expect(n > avail || fast_overlap(dst, n, src, n) || fast_ref_gap(src, n), 0)) return 0;
        __builtin_memcpy(c->mem + dst, p, n);
    }
    c->r[EAX] = dst;
    fast_ret(c, sp);
    return 1;
}

// ---- CRT math & conversion intrinsics ---------------------------------------------------------------

// MSVC _ftol2_sse: mafia2.exe 0x00e74a00 (__sse2_available at 0x1cd14e8),
// PhysXCore.dll 0x101e1d30 (__sse2_available at 0x102db500).
// Verified (Capstone + objdump): when __sse2_available != 0, pops ST(0) and runs cvttsd2si eax, ST(0),
// preserving EBX/ECX/EDX/ESI/EDI/EBP. Falls back to lifted x87 body when __sse2_available == 0.
static inline int fast_ftol2_sse_common(Ctx *c, uint32_t sse2_flag_va) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 4) || !fast_ok(c, sse2_flag_va, 4) ||
                         fast_ref_gap(sp, 4) || fast_ref_gap(sse2_flag_va, 4), 0)) return 0;
    if (__builtin_expect(!pl_ld(c->mem + sse2_flag_va, 4), 0)) return 0;
    if (__builtin_expect(!(c->ftag & (1u << c->ftop)), 0)) return 0;
    double v = *fr(c, 0);
    fpop(c);
    c->r[EAX] = (uint32_t)sse_cvttsd2si(v);
    fast_ret(c, sp);
    return 1;
}
int rn_fast_ftol2_sse_exe(Ctx *c) { return fast_ftol2_sse_common(c, 0x01cd14e8u); }
int rn_fast_ftol2_sse_px(Ctx *c)  { return fast_ftol2_sse_common(c, 0x102db500u); }

// MSVC _CIsqrt: mafia2.exe 0x00e72c20.
// Verified (Capstone + objdump): compiler intrinsic taking ST(0) in-place, returning sqrt(ST(0)) in ST(0).
// Bit-exact (IEEE-754 0.5 ULP -> WASM f64.sqrt) for finite v >= 0 (incl. -0.0) under default 53-bit FCW (0x27f).
int rn_fast_cisqrt(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(c->fcw != 0x27fu || !(c->ftag & (1u << c->ftop)) ||
                         !fast_ok(c, sp, 4) || fast_ref_gap(sp, 4), 0)) return 0;
    double v = *fr(c, 0);
    if (__builtin_expect(!isfinite(v) || v < 0.0, 0)) return 0;
    *fr(c, 0) = sqrt(v);
    fast_ret(c, sp);
    return 1;
}

// MSVC floor / ceil: mafia2.exe 0x00e72870 (floor) / 0x00e72750 (ceil) (__use_sse2_mathfcns at 0x1cd14e4).
// PhysXCore floor/ceil (0x101e1600/0x101e23d0) stay direct-wasm (x2w_rs MathIntr::Floor/Ceil).
// Verified (Capstone + objdump): cdecl(double x), returns result pushed on ST(0).
// Bit-exact (WASM f64.floor / f64.ceil) for all finite doubles under default MXCSR/FCW.
static inline int fast_floor_ceil(Ctx *c, uint32_t sse2_math_va, int is_ceil) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect((rn_mxcsr & 0x1f80u) != 0x1f80u || (c->fcw & 0x7fu) != 0x7fu ||
                         (c->ftag & 0xffu) == 0xffu ||
                         !fast_ok(c, sp, 12) || !fast_ok(c, sse2_math_va, 4) ||
                         fast_ref_gap(sp, 12) || fast_ref_gap(sse2_math_va, 4), 0)) return 0;
    if (__builtin_expect(!pl_ld(c->mem + sse2_math_va, 4), 0)) return 0;
    double x;
    memcpy(&x, c->mem + sp + 4, 8);
    if (__builtin_expect(!isfinite(x), 0)) return 0;
    fpush(c, is_ceil ? ceil(x) : floor(x));
    fast_ret(c, sp);
    return 1;
}
int rn_fast_floor_exe(Ctx *c) { return fast_floor_ceil(c, 0x01cd14e4u, 0); }
int rn_fast_ceil_exe(Ctx *c)  { return fast_floor_ceil(c, 0x01cd14e4u, 1); }

// MSVC _CIcos / _CIsin: mafia2.exe 0x00e72d20 (_CIcos -> 0xe84fa0) and 0x00e730d0 (_CIsin -> 0xe87550).
// Verified (Capstone + objdump): compiler intrinsics taking ST(0) in-place, returning cos/sin(ST(0)) in ST(0).
// Measured vs lifted SSE2 0xe84fa0/0xe87550 across 10,001 angles: <= 1 ULP in f64, 0 diffs in f32, 4-8x faster.
static inline int fast_ci_trig(Ctx *c, int is_sin) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect((rn_mxcsr & 0x1f80u) != 0x1f80u || (c->fcw & 0x37fu) != 0x27fu ||
                         !(c->ftag & (1u << c->ftop)) ||
                         !fast_ok(c, sp, 4) || !fast_ok(c, 0x01cd14e4u, 4) ||
                         fast_ref_gap(sp, 4) || fast_ref_gap(0x01cd14e4u, 4), 0)) return 0;
    if (__builtin_expect(!pl_ld(c->mem + 0x01cd14e4u, 4), 0)) return 0;
    double v = *fr(c, 0);
    if (__builtin_expect(!isfinite(v) || fabs(v) >= 1e9, 0)) return 0;
    *fr(c, 0) = is_sin ? sin(v) : cos(v);
    fast_ret(c, sp);
    return 1;
}
int rn_fast_cicos(Ctx *c) { return fast_ci_trig(c, 0); }
int rn_fast_cisin(Ctx *c) { return fast_ci_trig(c, 1); }

// MSVC _CIacos: mafia2.exe 0x00e72f20 (-> 0xe85f30 SSE2 / 0xe72f78 x87).
// Verified (Capstone + Unicorn): ST(0) in [-1, 1] -> ST(0) = acos(ST(0)), <= 1 ULP in f64, 0 diffs in f32.
int rn_fast_ciacos(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect((rn_mxcsr & 0x1f80u) != 0x1f80u || (c->fcw & 0x37fu) != 0x27fu ||
                         !(c->ftag & (1u << c->ftop)) ||
                         !fast_ok(c, sp, 4) || !fast_ok(c, 0x01cd14e4u, 4) ||
                         fast_ref_gap(sp, 4) || fast_ref_gap(0x01cd14e4u, 4), 0)) return 0;
    if (__builtin_expect(!pl_ld(c->mem + 0x01cd14e4u, 4), 0)) return 0;
    double v = *fr(c, 0);
    if (__builtin_expect(!isfinite(v) || v < -1.0 || v > 1.0, 0)) return 0;
    *fr(c, 0) = acos(v);
    fast_ret(c, sp);
    return 1;
}

// MSVC _CIatan2: mafia2.exe 0x00e7303a (ST(1)=y, ST(0)=x -> pops to ST(0)=atan2(y, x)).
// Verified (Capstone + Unicorn): bit-exact for all finite nonzero (y, x); (0, 0) / NaN / Inf fall back.
int rn_fast_ciatan2(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect((c->fcw & 0x37fu) != 0x27fu ||
                         !(c->ftag & (1u << c->ftop)) || !(c->ftag & (1u << ((c->ftop + 1u) & 7u))) ||
                         !fast_ok(c, sp, 4) || fast_ref_gap(sp, 4), 0)) return 0;
    double y = *fr(c, 1), x = *fr(c, 0);
    if (__builtin_expect(!isfinite(y) || !isfinite(x) || (y == 0.0 && x == 0.0), 0)) return 0;
    *fr(c, 1) = atan2(y, x);
    fpop(c);
    fast_ret(c, sp);
    return 1;
}

// MSVC _CIfmod: mafia2.exe 0x00e7305a (ST(1)=x, ST(0)=y -> pops to ST(0)=fmod(x, y) + 0.0).
// Verified (Capstone + Unicorn): bit-exact for all finite x, nonzero finite y (MSVC normalizes -0.0 -> +0.0).
int rn_fast_cifmod(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect((c->fcw & 0x37fu) != 0x27fu ||
                         !(c->ftag & (1u << c->ftop)) || !(c->ftag & (1u << ((c->ftop + 1u) & 7u))) ||
                         !fast_ok(c, sp, 4) || fast_ref_gap(sp, 4), 0)) return 0;
    double x = *fr(c, 1), y = *fr(c, 0);
    if (__builtin_expect(!isfinite(x) || !isfinite(y) || y == 0.0, 0)) return 0;
    *fr(c, 1) = fmod(x, y) + 0.0;
    fpop(c);
    fast_ret(c, sp);
    return 1;
}

// MSVC _ftol2: mafia2.exe 0x00e74a36 (pops ST(0) -> EDX:EAX signed 64-bit truncation toward zero).
// Verified (Capstone + Unicorn): bit-exact for all finite ST(0) in [-2^63, 2^63) under round-to-nearest FCW.
int rn_fast_ftol2(Ctx *c) {
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect((c->fcw & 0x0c00u) != 0 || !(c->ftag & (1u << c->ftop)) ||
                         !fast_ok(c, sp, 4) || fast_ref_gap(sp, 4), 0)) return 0;
    double v = *fr(c, 0);
    if (__builtin_expect(!(v >= -9223372036854775808.0 && v < 9223372036854775808.0), 0)) return 0;
    uint64_t u = (uint64_t)(int64_t)v;
    fpop(c);
    c->r[EAX] = (uint32_t)u;
    c->r[EDX] = (uint32_t)(u >> 32);
    fast_ret(c, sp);
    return 1;
}

// ---- zlib 1.2.3 inflate (SDS UEzl blocks) -----------------------------------------------------------
//
// GOG mafia2.exe 0x006128a0, int inflate(z_streamp strm, int flush): cdecl (plain ret; the only caller, the SDS
// block reader at 0x60b7c8, pops 8). Offsets read from 0x6128a0 / 0x6126b0:
//   z_stream (0x38): next_in 0, avail_in 4, total_in 8, next_out 0xc, avail_out 0x10, total_out 0x14, msg 0x18,
//                    state 0x1c, zalloc 0x20, zfree 0x24, opaque 0x28, data_type 0x2c, adler 0x30, reserved 0x34
//   inflate_state (0x2530): mode 0, last 4, wrap 8, flags 0x10, dmax 0x14, check 0x18, total 0x1c, head 0x20,
//                    wbits 0x24, wsize 0x28, hold 0x38, bits 0x3c; mode HEAD=0, CHECK=0x18, DONE=0x1a
//
// Handled: one call that sees a whole zlib stream on a fresh state and ends in Z_STREAM_END. Everything else
// (partial input, raw/gzip/dictionary streams, a window in use, any invalid code, bad checksum, output over
// INF_CAP) returns 0 with guest memory untouched, and the lifted body runs as before.
// Output is decoded into a host buffer and copied out only after the Adler-32 matches.
// Verified against the original x86 in Unicorn (tools/recomp/test_fast_inflate.py). RN_NO_FAST_INFLATE=1 opts out.

#define INF_CAP 0x10000u          // every UEzl stream in the GOG .sds files declares 16 KiB blocks
#define INF_LIT_BITS 10
#define INF_DIST_BITS 8
#define INF_LIT_SIZE 2048         // root + subtables; inf_build refuses a code that would not fit
#define INF_DIST_SIZE 1024
// Table entry: bits 0..4 code bits to consume (0 = invalid code), 0x20 literal, 0x40 end of block, 0x80 subtable,
// bits 8..12 extra bits (subtable: its index width), bits 16..31 literal / base value / subtable offset.
#define INF_LIT 0x20u
#define INF_EOB 0x40u
#define INF_SUB 0x80u
enum { INF_CODELEN, INF_LITLEN, INF_DIST };

static const uint16_t inf_len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t inf_len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t inf_dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
    6145, 8193, 12289, 16385, 24577};
static const uint8_t inf_dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static inline uint32_t inf_entry(int kind, uint32_t sym, uint32_t n) {
    if (kind == INF_CODELEN) return (sym << 16) | n;
    if (kind == INF_DIST)
        return sym < 30 ? ((uint32_t)inf_dist_base[sym] << 16) | ((uint32_t)inf_dist_extra[sym] << 8) | n : 0;
    if (sym < 256) return (sym << 16) | INF_LIT | n;
    if (sym == 256) return INF_EOB | n;
    return sym < 286 ? ((uint32_t)inf_len_base[sym - 257] << 16) | ((uint32_t)inf_len_extra[sym - 257] << 8) | n : 0;
}

static inline uint32_t inf_reverse(uint32_t code, int len) {
    code = ((code & 0x5555u) << 1) | ((code >> 1) & 0x5555u);
    code = ((code & 0x3333u) << 2) | ((code >> 2) & 0x3333u);
    code = ((code & 0x0f0fu) << 4) | ((code >> 4) & 0x0f0fu);
    code = ((code & 0x00ffu) << 8) | (code >> 8);
    return code >> (16 - len);
}

// Canonical Huffman decode table. Accepts exactly what zlib 1.2.3 inflate_table accepts: no over-subscribed code,
// and an incomplete one only for a literal/length or distance set whose longest code is 1 bit.
static int inf_build(uint32_t *tab, uint32_t cap, int root, const uint8_t *lens, int n, int kind) {
    uint16_t count[16] = {0};
    for (int i = 0; i < n; i++) count[lens[i]]++;
    int max = 15;
    while (max && !count[max]) max--;
    uint32_t size = 1u << root;
    memset(tab, 0, size * sizeof *tab);
    if (!max) return 1;
    int left = 1;
    for (int l = 1; l <= 15; l++) {
        left = (left << 1) - count[l];
        if (left < 0) return 0;
    }
    if (left > 0 && (kind == INF_CODELEN || max != 1)) return 0;
    uint16_t first[16], next[16];
    uint32_t code = 0;
    count[0] = 0;
    for (int l = 1; l <= 15; l++) {
        code = (code + count[l - 1]) << 1;
        first[l] = (uint16_t)code;
    }
    if (max > root) {
        uint8_t deep[1u << INF_LIT_BITS];
        memset(deep, 0, size);
        memcpy(next, first, sizeof next);
        for (int s = 0; s < n; s++) {
            int l = lens[s];
            if (!l) continue;
            uint32_t r = inf_reverse(next[l]++, l);
            if (l > root && l - root > deep[r & (size - 1)]) deep[r & (size - 1)] = (uint8_t)(l - root);
        }
        uint32_t end = size;
        for (uint32_t p = 0; p < size; p++) {
            if (!deep[p]) continue;
            if (end + (1u << deep[p]) > cap) return 0;
            tab[p] = (end << 16) | ((uint32_t)deep[p] << 8) | INF_SUB | (uint32_t)root;
            memset(tab + end, 0, (1u << deep[p]) * sizeof *tab);
            end += 1u << deep[p];
        }
    }
    memcpy(next, first, sizeof next);
    for (int s = 0; s < n; s++) {
        int l = lens[s];
        if (!l) continue;
        uint32_t r = inf_reverse(next[l]++, l);
        if (l <= root) {
            uint32_t e = inf_entry(kind, (uint32_t)s, (uint32_t)l);
            for (uint32_t i = r; i < size; i += 1u << l) tab[i] = e;
        } else {
            uint32_t p = tab[r & (size - 1)], off = p >> 16, bits = (p >> 8) & 31u;
            uint32_t e = inf_entry(kind, (uint32_t)s, (uint32_t)(l - root));
            for (uint32_t i = r >> root; i < (1u << bits); i += 1u << (l - root)) tab[off + i] = e;
        }
    }
    return 1;
}

static uint32_t inf_adler32(const uint8_t *p, uint32_t n) {
    uint32_t s1 = 1, s2 = 0;
    while (n) {
        uint32_t k = n < 5552 ? n : 5552;    // zlib NMAX: the u32 sums cannot overflow within k bytes
        n -= k;
#ifdef __wasm_simd128__
        if (k >= 16) {
            const v128_t one = wasm_i16x8_splat(1);
            const v128_t wlo = wasm_i16x8_const(16, 15, 14, 13, 12, 11, 10, 9);
            const v128_t whi = wasm_i16x8_const(8, 7, 6, 5, 4, 3, 2, 1);
            v128_t v1 = wasm_i32x4_splat(0), v2 = v1, before = v1;
            s2 += s1 * (k & ~15u);
            for (; k >= 16; k -= 16, p += 16) {
                v128_t v = wasm_v128_load(p);
                v128_t lo = wasm_u16x8_extend_low_u8x16(v), hi = wasm_u16x8_extend_high_u8x16(v);
                before = wasm_i32x4_add(before, v1);
                v1 = wasm_i32x4_add(v1, wasm_i32x4_add(wasm_i32x4_dot_i16x8(lo, one), wasm_i32x4_dot_i16x8(hi, one)));
                v2 = wasm_i32x4_add(v2, wasm_i32x4_add(wasm_i32x4_dot_i16x8(lo, wlo), wasm_i32x4_dot_i16x8(hi, whi)));
            }
            v2 = wasm_i32x4_add(v2, wasm_i32x4_shl(before, 4));
            s1 += (uint32_t)wasm_i32x4_extract_lane(v1, 0) + (uint32_t)wasm_i32x4_extract_lane(v1, 1) +
                  (uint32_t)wasm_i32x4_extract_lane(v1, 2) + (uint32_t)wasm_i32x4_extract_lane(v1, 3);
            s2 += (uint32_t)wasm_i32x4_extract_lane(v2, 0) + (uint32_t)wasm_i32x4_extract_lane(v2, 1) +
                  (uint32_t)wasm_i32x4_extract_lane(v2, 2) + (uint32_t)wasm_i32x4_extract_lane(v2, 3);
        }
#endif
        while (k--) { s1 += *p++; s2 += s1; }
        s1 %= 65521u;
        s2 %= 65521u;
    }
    return (s2 << 16) | s1;
}

typedef struct {
    const uint8_t *in, *end;
    uint64_t bb;
    int bits;        // negative once a code used bits past the end of the input
} InfBits;

// At least 56 valid bits, or all that is left. Bits above `bits` already hold the following input (Giesen's
// branchless refill), so OR-ing them in again is harmless.
static inline void inf_refill(InfBits *b) {
    if (__builtin_expect(b->end - b->in >= 8, 1)) {
        uint64_t v;
        memcpy(&v, b->in, 8);
        b->bb |= v << b->bits;
        b->in += (63 - b->bits) >> 3;
        b->bits |= 56;
    } else {
        while (b->bits <= 56 && b->in < b->end) {
            b->bb |= (uint64_t)*b->in++ << b->bits;
            b->bits += 8;
        }
    }
}
static inline void inf_drop(InfBits *b, uint32_t n) { b->bb >>= n; b->bits -= (int)n; }
static inline uint32_t inf_take(InfBits *b, uint32_t n) {
    uint32_t v = (uint32_t)b->bb & ((1u << n) - 1u);
    inf_drop(b, n);
    return v;
}
// Move `in` back to the first unconsumed byte boundary.
static inline int inf_align(InfBits *b) {
    if (b->bits < 0) return 0;
    b->in -= b->bits >> 3;
    b->bb = 0;
    b->bits = 0;
    return 1;
}

// One Huffman block's symbols into out[*at..cap). `out` has 8 bytes of slack past cap for the wide copy.
static int inf_symbols(InfBits *io, const uint32_t *lit, const uint32_t *dist, uint8_t *out, uint32_t *at,
                       uint32_t cap) {
    InfBits b = *io;
    uint32_t o = *at;
    for (;;) {
        if (__builtin_expect(b.bits < 0, 0)) return 0;
        inf_refill(&b);      // >= 56 bits: covers 15 + 5 + 15 + 13, the longest length/distance pair
        uint32_t e = lit[b.bb & ((1u << INF_LIT_BITS) - 1u)];
        if (__builtin_expect(e & INF_SUB, 0)) {
            inf_drop(&b, INF_LIT_BITS);
            e = lit[(e >> 16) + ((uint32_t)b.bb & ((1u << ((e >> 8) & 31u)) - 1u))];
        }
        inf_drop(&b, e & 31u);
        if (e & INF_LIT) {
            if (__builtin_expect(o >= cap, 0)) return 0;
            out[o++] = (uint8_t)(e >> 16);
            e = lit[b.bb & ((1u << INF_LIT_BITS) - 1u)];
            if (e & INF_LIT) {
                inf_drop(&b, e & 31u);
                if (__builtin_expect(o >= cap, 0)) return 0;
                out[o++] = (uint8_t)(e >> 16);
            }
            continue;
        }
        if (__builtin_expect(!(e & 31u), 0)) return 0;
        if (e & INF_EOB) break;
        uint32_t len = (e >> 16) + inf_take(&b, (e >> 8) & 31u);
        uint32_t d = dist[b.bb & ((1u << INF_DIST_BITS) - 1u)];
        if (__builtin_expect(d & INF_SUB, 0)) {
            inf_drop(&b, INF_DIST_BITS);
            d = dist[(d >> 16) + ((uint32_t)b.bb & ((1u << ((d >> 8) & 31u)) - 1u))];
        }
        if (__builtin_expect(!(d & 31u), 0)) return 0;
        inf_drop(&b, d & 31u);
        uint32_t back = (d >> 16) + inf_take(&b, (d >> 8) & 31u);
        if (__builtin_expect(back > o || len > cap - o, 0)) return 0;
        uint8_t *to = out + o, *stop = to + len;
        const uint8_t *from = to - back;
        if (back >= 8) {
            do {
                memcpy(to, from, 8);
                to += 8;
                from += 8;
            } while (to < stop);
        } else if (back == 1) {
            memset(to, *from, len);
        } else {
            while (to < stop) *to++ = *from++;
        }
        o += len;
    }
    if (b.bits < 0) return 0;
    *io = b;
    *at = o;
    return 1;
}

// The code lengths of a dynamic block (RFC 1951 3.2.7).
static int inf_dynamic(InfBits *b, uint8_t *lens, int *nlit, int *ndist) {
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    inf_refill(b);
    int hl = (int)inf_take(b, 5) + 257, hd = (int)inf_take(b, 5) + 1, hc = (int)inf_take(b, 4) + 4;
    if (hl > 286 || hd > 30) return 0;
    uint8_t cl[19] = {0};
    for (int i = 0; i < hc; i++) {
        inf_refill(b);
        cl[order[i]] = (uint8_t)inf_take(b, 3);
        if (b->bits < 0) return 0;
    }
    uint32_t tab[128];
    if (!inf_build(tab, 128, 7, cl, 19, INF_CODELEN)) return 0;
    for (int i = 0, total = hl + hd; i < total;) {
        inf_refill(b);
        uint32_t e = tab[b->bb & 127u];
        if (!(e & 31u)) return 0;
        inf_drop(b, e & 31u);
        uint32_t s = e >> 16;
        if (s < 16) {
            lens[i++] = (uint8_t)s;
        } else {
            if (s == 16 && !i) return 0;
            uint8_t v = s == 16 ? lens[i - 1] : 0;
            int rep = s == 16 ? 3 + (int)inf_take(b, 2) : s == 17 ? 3 + (int)inf_take(b, 3) : 11 + (int)inf_take(b, 7);
            if (rep > total - i) return 0;
            while (rep--) lens[i++] = v;
        }
        if (b->bits < 0) return 0;
    }
    *nlit = hl;
    *ndist = hd;
    return 1;
}

// A whole zlib stream at src into out (cap bytes, plus 8 of slack). Returns the bytes produced, -1 to decline.
static int inf_zlib(const uint8_t *src, uint32_t slen, uint32_t wbits, uint8_t *out, uint32_t cap,
                    uint32_t *used, uint32_t *adler, uint32_t *dmax) {
    uint32_t cmf = src[0], flg = src[1], w = (cmf >> 4) + 8;
    if ((cmf & 15u) != 8 || ((cmf << 8) | flg) % 31u || (flg & 0x20u) || w > wbits) return -1;
    InfBits b = {src + 2, src + slen, 0, 0};
    uint32_t lit[INF_LIT_SIZE], dist[INF_DIST_SIZE];
    uint8_t lens[288 + 32];
    uint32_t o = 0, last;
    do {
        inf_refill(&b);
        last = inf_take(&b, 1);
        uint32_t type = inf_take(&b, 2);
        if (b.bits < 0 || type == 3) return -1;
        if (type == 0) {
            if (!inf_align(&b) || b.end - b.in < 4) return -1;
            uint32_t len = b.in[0] | ((uint32_t)b.in[1] << 8), inv = b.in[2] | ((uint32_t)b.in[3] << 8);
            b.in += 4;
            if ((len ^ inv) != 0xffffu || (uint32_t)(b.end - b.in) < len || len > cap - o) return -1;
            memcpy(out + o, b.in, len);
            b.in += len;
            o += len;
            continue;
        }
        int nlit = 288, ndist = 32;
        if (type == 1) {
            memset(lens, 8, 144);
            memset(lens + 144, 9, 112);
            memset(lens + 256, 7, 24);
            memset(lens + 280, 8, 8);
            memset(lens + 288, 5, 32);
        } else if (!inf_dynamic(&b, lens, &nlit, &ndist)) {
            return -1;
        }
        if (!inf_build(lit, INF_LIT_SIZE, INF_LIT_BITS, lens, nlit, INF_LITLEN) ||
            !inf_build(dist, INF_DIST_SIZE, INF_DIST_BITS, lens + nlit, ndist, INF_DIST) ||
            !inf_symbols(&b, lit, dist, out, &o, cap))
            return -1;
    } while (!last);
    if (!inf_align(&b) || b.end - b.in < 4) return -1;
    uint32_t want = ((uint32_t)b.in[0] << 24) | ((uint32_t)b.in[1] << 16) | ((uint32_t)b.in[2] << 8) | b.in[3];
    if (want != inf_adler32(out, o)) return -1;
    *used = (uint32_t)(b.in + 4 - src);
    *adler = want;
    *dmax = 1u << w;
    return (int)o;
}

static _Atomic int inf_enabled_state = -1;
static inline int inf_on(void) {
    int s = atomic_load_explicit(&inf_enabled_state, memory_order_relaxed);
    if (__builtin_expect(s < 0, 0)) {
        const char *e = getenv("RN_NO_FAST_INFLATE");
        s = !(e && *e && strcmp(e, "0") != 0);
        atomic_store_explicit(&inf_enabled_state, s, memory_order_relaxed);
    }
    return s;
}

int rn_fast_inflate(Ctx *c) {
    if (__builtin_expect(!rn_fast_on() || !inf_on() || c->df, 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 12) || fast_ref_gap(sp, 12), 0)) return 0;
    uint32_t strm = pl_ld(c->mem + sp + 4, 4);
    uint32_t flush = pl_ld(c->mem + sp + 8, 4);
    // Z_NO_FLUSH..Z_FINISH all end a complete stream the same way; Z_BLOCK (5) stops early.
    if (flush > 4 || !fast_ok(c, strm, 0x38) || fast_ref_gap(strm, 0x38)) return 0;
    uint8_t *z = c->mem + strm;
    uint32_t next_in = pl_ld(z, 4), avail_in = pl_ld(z + 4, 4);
    uint32_t next_out = pl_ld(z + 0xc, 4), avail_out = pl_ld(z + 0x10, 4), state = pl_ld(z + 0x1c, 4);
    if (avail_in < 8 || !avail_out || !fast_ok(c, state, 0x2530) || fast_ref_gap(state, 0x2530) ||
        !fast_ok(c, next_in, avail_in) || fast_ref_gap(next_in, avail_in)) return 0;
    uint8_t *s = c->mem + state;
    // A fresh zlib stream: HEAD, wrap 1, no gzip header object, no window, no buffered bits.
    if (pl_ld(s, 4) != 0 || pl_ld(s + 8, 4) != 1 || pl_ld(s + 0x20, 4) || pl_ld(s + 0x28, 4) || pl_ld(s + 0x3c, 4))
        return 0;
    static _Thread_local uint8_t out[INF_CAP + 8];
    uint32_t used, adler, dmax;
    int n = inf_zlib(c->mem + next_in, avail_in, pl_ld(s + 0x24, 4), out, avail_out < INF_CAP ? avail_out : INF_CAP,
                     &used, &adler, &dmax);
    if (n < 0) return 0;
    uint32_t len = (uint32_t)n;
    if (len && (!fast_ok(c, next_out, len) || fast_ref_gap(next_out, len) || fast_overlap(next_out, len, next_in, used) ||
                fast_overlap(next_out, len, strm, 0x38) || fast_overlap(next_out, len, state, 0x2530) ||
                fast_overlap(next_out, len, sp, 12))) return 0;
    if (len) __builtin_memcpy(c->mem + next_out, out, len);

    pl_st(s, 0x1a, 4);                  // mode = DONE
    pl_st(s + 4, 1, 4);                 // last
    pl_st(s + 0x10, 0, 4);              // flags: zlib header
    pl_st(s + 0x14, dmax, 4);
    pl_st(s + 0x18, adler, 4);          // check
    pl_st(s + 0x1c, pl_ld(s + 0x1c, 4) + len, 4);
    pl_st(s + 0x38, 0, 4);              // hold (bits is already 0)
    pl_st(z, next_in + used, 4);
    pl_st(z + 4, avail_in - used, 4);
    pl_st(z + 8, pl_ld(z + 8, 4) + used, 4);
    pl_st(z + 0xc, next_out + len, 4);
    pl_st(z + 0x10, avail_out - len, 4);
    pl_st(z + 0x14, pl_ld(z + 0x14, 4) + len, 4);
    pl_st(z + 0x2c, 64, 4);             // data_type: last block, no bits left, not at a block header
    pl_st(z + 0x30, adler, 4);
    c->r[EAX] = 1;                      // Z_STREAM_END
    fast_ret(c, sp);
    return 1;
}

// ---- MP3 polyphase synthesis windowing filter (mafia2.exe 0x00790817, __stdcall ret 0x10) -----------
// Verified against GOG mafia2.exe 0x00790817..0x00790b3c (tools/dis.py):
//   int __stdcall synth_window(const float *win, int bo1, int step, int16_t *out)
// Reads base ptr from [0x01c25e98] and scale 32767.0 from [0x018ff330]; computes 32 PCM int16 samples
// (16 alternating-sign 16-tap dots, 1 even-tap 8-tap middle dot, 15 reversed-negated 16-tap dots).
// Replaces 16-per-sample x87 stack spills with WASM SIMD128 f32x4 vector dot products (~15-20x faster).
static inline int16_t mp3_clamp_i16(float sum) {
    float scaled = (float)((double)sum * 32767.0);
    if (__builtin_expect(!(scaled >= -2147483648.0f && scaled < 2147483648.0f), 0))
        return scaled > 0.0f ? 32767 : -32768;
    int32_t v = (int32_t)nearbyintf(scaled);
    if (v > 32767) v = 32767;
    else if (v < -32768) v = -32768;
    return (int16_t)v;
}

int rn_fast_mp3_synth(Ctx *c) {
    if (__builtin_expect(!rn_fast_on() || (c->fcw & 0x0c00u) != 0, 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 20) || fast_ref_gap(sp, 20), 0)) return 0;
    uint32_t win_va = pl_ld(c->mem + sp + 4, 4);
    int32_t  bo1    = (int32_t)pl_ld(c->mem + sp + 8, 4);
    int32_t  step   = (int32_t)pl_ld(c->mem + sp + 12, 4);
    uint32_t out_va = pl_ld(c->mem + sp + 16, 4);
    if (__builtin_expect(bo1 < 0 || bo1 > 16 || step <= 0 || step > 16, 0)) return 0;
    if (__builtin_expect(!fast_ok(c, 0x01c25e98u, 4), 0)) return 0;
    uint32_t buf_base = pl_ld(c->mem + 0x01c25e98u, 4);
    // Validate exact read/write footprints:
    // win: 272 floats (1088 B); b0 = buf_base + (16 - bo1)*4 up to +16*32 + 16 floats (2176 B)
    // loop 3 starts at b_mid + bo1*2 - 34 floats, stepping -32*14 - 14 floats.
    uint32_t b0_va = buf_base + (uint32_t)(16 - bo1) * 4u;
    uint32_t b_mid_va = b0_va + 16u * 0x80u;
    uint32_t b3_start = b_mid_va + (uint32_t)(bo1 * 8) - 0x88u;
    uint32_t b3_lo = b3_start - 14u * 0x80u - 0x38u;
    uint32_t b_lo = b0_va < b3_lo ? b0_va : b3_lo;
    uint32_t b_hi = (b_mid_va + 0x40u) > (b3_start + 8u) ? (b_mid_va + 0x40u) : (b3_start + 8u);
    uint32_t out_span = (uint32_t)(31 * step * 2 + 2);
    if (__builtin_expect(!fast_ok(c, win_va, 272u * 4u) ||
                         !fast_ok(c, b_lo, b_hi - b_lo) ||
                         !fast_ok(c, out_va, out_span) ||
                         fast_ref_gap(win_va, 272u * 4u) ||
                         fast_ref_gap(b_lo, b_hi - b_lo) ||
                         fast_ref_gap(out_va, out_span), 0))
        return 0;

    const float *w = (const float *)(c->mem + win_va);
    const float *b = (const float *)(c->mem + b0_va);
    uint8_t *out = c->mem + out_va;
    const uint32_t stride = (uint32_t)(step * 2);

#ifdef __wasm_simd128__
    const v128_t alt = wasm_f32x4_make(1.0f, -1.0f, 1.0f, -1.0f);
    for (int j = 0; j < 16; j++) {
        v128_t acc = wasm_f32x4_mul(wasm_v128_load(b), wasm_v128_load(w));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(wasm_v128_load(b + 4), wasm_v128_load(w + 4)));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(wasm_v128_load(b + 8), wasm_v128_load(w + 8)));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(wasm_v128_load(b + 12), wasm_v128_load(w + 12)));
        acc = wasm_f32x4_mul(acc, alt);
        float sum = (wasm_f32x4_extract_lane(acc, 0) + wasm_f32x4_extract_lane(acc, 1))
                  + (wasm_f32x4_extract_lane(acc, 2) + wasm_f32x4_extract_lane(acc, 3));
        int16_t s = mp3_clamp_i16(sum);
        memcpy(out, &s, 2);
        out += stride;
        w += 16;
        b += 32;
    }
#else
    for (int j = 0; j < 16; j++) {
        float sum = 0.0f;
        for (int k = 0; k < 16; k += 2)
            sum = (sum + b[k] * w[k]) - b[k + 1] * w[k + 1];
        int16_t s = mp3_clamp_i16(sum);
        memcpy(out, &s, 2);
        out += stride;
        w += 16;
        b += 32;
    }
#endif

    // Middle sample (k = 16): 8 even taps, all positive
    {
        float sum = (b[0] * w[0] + b[2] * w[2]) + (b[4] * w[4] + b[6] * w[6])
                  + (b[8] * w[8] + b[10] * w[10]) + (b[12] * w[12] + b[14] * w[14]);
        int16_t s = mp3_clamp_i16(sum);
        memcpy(out, &s, 2);
        out += stride;
    }

    // Loop 3 (15 samples): w steps -16, b steps -32, 16 taps reversed & all negated
    w -= 16;
    b = (const float *)(c->mem + b3_start);
#ifdef __wasm_simd128__
    for (int j = 0; j < 15; j++) {
        // b[+1, 0, -1, -2] * w[0..3], b[-3..-6] * w[4..7], b[-7..-10] * w[8..11], b[-11..-14] * w[12..15]
        v128_t r0 = wasm_v128_load(b - 2), r1 = wasm_v128_load(b - 6);
        v128_t r2 = wasm_v128_load(b - 10), r3 = wasm_v128_load(b - 14);
        v128_t b0 = wasm_i32x4_shuffle(r0, r0, 3, 2, 1, 0);
        v128_t b1 = wasm_i32x4_shuffle(r1, r1, 3, 2, 1, 0);
        v128_t b2 = wasm_i32x4_shuffle(r2, r2, 3, 2, 1, 0);
        v128_t b3 = wasm_i32x4_shuffle(r3, r3, 3, 2, 1, 0);
        v128_t acc = wasm_f32x4_mul(b0, wasm_v128_load(w));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(b1, wasm_v128_load(w + 4)));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(b2, wasm_v128_load(w + 8)));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(b3, wasm_v128_load(w + 12)));
        float sum = -((wasm_f32x4_extract_lane(acc, 0) + wasm_f32x4_extract_lane(acc, 1))
                    + (wasm_f32x4_extract_lane(acc, 2) + wasm_f32x4_extract_lane(acc, 3)));
        int16_t s = mp3_clamp_i16(sum);
        memcpy(out, &s, 2);
        out += stride;
        w -= 16;
        b -= 32;
    }
#else
    for (int j = 0; j < 15; j++) {
        float sum = 0.0f;
        for (int k = 0; k < 16; k++)
            sum -= b[1 - k] * w[k];
        int16_t s = mp3_clamp_i16(sum);
        memcpy(out, &s, 2);
        out += stride;
        w -= 16;
        b -= 32;
    }
#endif

    c->r[EAX] = 0;
    c->ret = pl_ld(c->mem + sp, 4);
    c->r[ESP] = sp + 20;                // __stdcall ret 0x10
    return 1;
}

#include "alloc_mag.inc"
