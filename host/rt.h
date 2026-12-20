// Guest CPU state and helpers shared by the lifted code (build/gen) and the host layer.
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>

#ifndef XMM128_DEFINED
#define XMM128_DEFINED
// The v* members view the register as Clang/GCC vectors: sse_lift.py writes packed SSE as one vector expression on them,
// one SIMD128 instruction under -msimd128 (V8: NEON on ARM64, SSE on x86). aligned(8) keeps the union's alignment and
// so Ctx's layout.
typedef float rn_v4f __attribute__((vector_size(16), aligned(8)));
typedef double rn_v2d __attribute__((vector_size(16), aligned(8)));
typedef int32_t rn_v4i __attribute__((vector_size(16), aligned(8)));
typedef uint32_t rn_v4u __attribute__((vector_size(16), aligned(8)));
typedef int64_t rn_v2l __attribute__((vector_size(16), aligned(8)));
typedef uint64_t rn_v2q __attribute__((vector_size(16), aligned(8)));
typedef int16_t rn_v8s __attribute__((vector_size(16), aligned(8)));
typedef uint16_t rn_v8w __attribute__((vector_size(16), aligned(8)));
typedef int8_t rn_v16c __attribute__((vector_size(16), aligned(8)));
typedef uint8_t rn_v16b __attribute__((vector_size(16), aligned(8)));
typedef union Xmm128 {
    float f32[4]; double f64[2]; uint32_t u32[4]; uint64_t u64[2]; int32_t i32[4]; uint8_t u8[16];
    rn_v4f vf; rn_v2d vd; rn_v4i vi; rn_v4u vu; rn_v2l vl; rn_v2q vq; rn_v8s vs; rn_v8w vw; rn_v16c vc; rn_v16b vb;
} Xmm128;
_Static_assert(sizeof(Xmm128) == 16 && _Alignof(Xmm128) == _Alignof(double), "Xmm128 layout");
#endif

enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };

typedef struct Ctx {
    uint32_t r[8];
    uint8_t *mem;               // guest address 0 = mem[0]; flat 32-bit space
    uint32_t memsz;
    uint32_t ret;               // return address popped by the last `ret`
    uint32_t halt, halt_at;     // halt != 0: stop everything, halt_at = guest address
    const char *why;
    uint32_t fs;                // TEB guest address
    int32_t cf, zf, sf, of, pf, df, af;
    uint32_t eflx;              // eflags bits we only store (AC, ID)
    uint32_t fcw, fsw, ftop, ftag;  // fsw keeps C0..C3 only; ftag bit i = physical st i in use
    double st[8];
    uint32_t mb;                // base of the live ABK code module the called lifted function belongs to
    uint64_t mm[8];             // MMX registers. Kept apart from st: the game's MMX code ends with emms before any x87
    _Alignas(16) Xmm128 xmm[8]; // SSE1/SSE2 128-bit registers (Mafia II uses 117k+ SSE1/SSE2 insns). 16-aligned: no
                                // v128 spill/reload of xmm[k] straddles a 64 B line (xmm[0] and xmm[4] did at offset 248)
    uint32_t uw;                // this thread has raised an exception: a call site may see a foreign return address
    uint32_t skipped;           // 1: the last guest call did not return to its host frame (see guest_call)
} Ctx;

// Guest pages below 64 KB are never mapped: a null pointer read is a loud fault.
#define LOW 0x10000u
#ifdef RN_REF_MAP   // difftest: the pages Unicorn has no mapping for, so both CPUs stop at the same access
extern unsigned char rn_ref_unmapped[];
#define REF_GAP(a, n) (rn_ref_unmapped[(uint32_t)(a) >> 12] || rn_ref_unmapped[(uint32_t)((a) + (n) - 1) >> 12])
#define RN_BULK 0   // a bulk copy would run past a gap the reference stops at
#else
#define REF_GAP(a, n) 0
#define RN_BULK 1
#endif
#define CHK(a, n, at) do { if ((uint32_t)((a) - LOW) > c->memsz - LOW - (n) || REF_GAP(a, n)) { c->halt_at = (at); c->why = "memory fault"; goto trap; } } while (0)
#define TRAP(at, msg) do { c->halt_at = (at); c->why = (msg); goto trap; } while (0)

#ifdef RN_PAR
// RN_PAR build: guest threads run in parallel (host/threads.c, rn_par). x86 code assumes TSO; arm64 and wasm threads are
// weaker. The mapping is FEX-Emu's default (FEXCore/docs/MemoryModelEmulation.md, JIT/MemoryOps.cpp): an aligned scalar
// guest load is an acquire load, an aligned store a release store (natively LDAPR/STLR; wasm has only seq_cst atomics,
// which V8 lowers to LDAR/STLR). An unaligned one stays plain behind a fence (acquire fence after a load, release fence
// before a store). As in FEX, accesses through esp (ldk/stk: the thread's own stack), SSE vectors and rep movs stay plain,
// and lock-prefixed read-modify-writes are seq_cst atomics (lk_* below). See census/parallel-threads.md.
#define RN_AA __attribute__((always_inline))
static inline RN_AA uint32_t tso_ld(const uint8_t *p, int n) {
    if (n == 4) {
        if (__builtin_expect(!((uintptr_t)p & 3), 1)) return __atomic_load_n((const uint32_t *)p, __ATOMIC_ACQUIRE);
        uint32_t v; memcpy(&v, p, 4); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v;
    }
    if (n == 2) {
        if (__builtin_expect(!((uintptr_t)p & 1), 1)) return __atomic_load_n((const uint16_t *)p, __ATOMIC_ACQUIRE);
        uint16_t v; memcpy(&v, p, 2); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v;
    }
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
static inline RN_AA void tso_st(uint8_t *p, uint32_t v, int n) {
    if (n == 4) {
        if (__builtin_expect(!((uintptr_t)p & 3), 1)) { __atomic_store_n((uint32_t *)p, v, __ATOMIC_RELEASE); return; }
        __atomic_thread_fence(__ATOMIC_RELEASE); memcpy(p, &v, 4); return;
    }
    if (n == 2) {
        if (__builtin_expect(!((uintptr_t)p & 1), 1)) { __atomic_store_n((uint16_t *)p, (uint16_t)v, __ATOMIC_RELEASE); return; }
        uint16_t h = (uint16_t)v; __atomic_thread_fence(__ATOMIC_RELEASE); memcpy(p, &h, 2); return;
    }
    __atomic_store_n(p, (uint8_t)v, __ATOMIC_RELEASE);
}
static inline RN_AA uint64_t tso_ld64(const uint8_t *p) {
    if (__builtin_expect(!((uintptr_t)p & 7), 1)) return __atomic_load_n((const uint64_t *)p, __ATOMIC_ACQUIRE);
    uint64_t v; memcpy(&v, p, 8); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v;
}
static inline RN_AA void tso_st64(uint8_t *p, uint64_t v) {
    if (__builtin_expect(!((uintptr_t)p & 7), 1)) { __atomic_store_n((uint64_t *)p, v, __ATOMIC_RELEASE); return; }
    __atomic_thread_fence(__ATOMIC_RELEASE); memcpy(p, &v, 8);
}
static inline RN_AA float tso_ldf(const uint8_t *p) { uint32_t b = tso_ld(p, 4); float f; memcpy(&f, &b, 4); return f; }
static inline RN_AA double tso_ldd(const uint8_t *p) { uint64_t b = tso_ld64(p); double d; memcpy(&d, &b, 8); return d; }
static inline RN_AA void tso_stf(uint8_t *p, float f) { uint32_t b; memcpy(&b, &f, 4); tso_st(p, b, 4); }
static inline RN_AA void tso_std(uint8_t *p, double d) { uint64_t b; memcpy(&b, &d, 8); tso_st64(p, b); }
static inline uint32_t ld(Ctx *c, uint32_t a, int n) { return tso_ld(c->mem + a, n); }
static inline void st(Ctx *c, uint32_t a, uint32_t v, int n) { tso_st(c->mem + a, v, n); }
static inline float ldf(Ctx *c, uint32_t a) { return tso_ldf(c->mem + a); }
static inline double ldd(Ctx *c, uint32_t a) { return tso_ldd(c->mem + a); }
static inline void stf(Ctx *c, uint32_t a, float v) { tso_stf(c->mem + a, v); }
static inline void std_(Ctx *c, uint32_t a, double v) { tso_std(c->mem + a, v); }
static inline uint64_t ld64(Ctx *c, uint32_t a) { return tso_ld64(c->mem + a); }
static inline void st64(Ctx *c, uint32_t a, uint64_t v) { tso_st64(c->mem + a, v); }
#define RN_MFENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#else
static inline uint32_t ld(Ctx *c, uint32_t a, int n) { uint32_t v = 0; memcpy(&v, c->mem + a, n); return v; }
static inline void st(Ctx *c, uint32_t a, uint32_t v, int n) { memcpy(c->mem + a, &v, n); }
static inline float ldf(Ctx *c, uint32_t a) { float v; memcpy(&v, c->mem + a, 4); return v; }
static inline double ldd(Ctx *c, uint32_t a) { double v; memcpy(&v, c->mem + a, 8); return v; }
static inline void stf(Ctx *c, uint32_t a, float v) { memcpy(c->mem + a, &v, 4); }
static inline void std_(Ctx *c, uint32_t a, double v) { memcpy(c->mem + a, &v, 8); }
static inline uint64_t ld64(Ctx *c, uint32_t a) { uint64_t v; memcpy(&v, c->mem + a, 8); return v; }
static inline void st64(Ctx *c, uint32_t a, uint64_t v) { memcpy(c->mem + a, &v, 8); }
#define RN_MFENCE() ((void)0)
#endif
#ifndef RN_AA
#define RN_AA __attribute__((always_inline))
#endif
// Plain guest accesses: the esp-based ones (ldk/stk, tools/recomp/lift.py emit) and the misaligned locked fallback.
static inline RN_AA uint32_t pl_ld(const uint8_t *p, int n) { uint32_t v = 0; memcpy(&v, p, n); return v; }
static inline RN_AA void pl_st(uint8_t *p, uint32_t v, int n) { memcpy(p, &v, n); }
static inline uint32_t ldk(Ctx *c, uint32_t a, int n) { return pl_ld(c->mem + a, n); }
static inline void stk(Ctx *c, uint32_t a, uint32_t v, int n) { pl_st(c->mem + a, v, n); }
#ifdef RN_PAR
// lock-prefixed read-modify-write and xchg with memory (tools/recomp/lift.py locked()): seq_cst atomics. A misaligned
// one (x86 split lock; wasm atomics trap there) runs under one host spinlock.
extern int rn_lk_mis;
static inline void lk_mis_lock(void) { while (__atomic_exchange_n(&rn_lk_mis, 1, __ATOMIC_SEQ_CST)) {} }
static inline void lk_mis_unlock(void) { __atomic_store_n(&rn_lk_mis, 0, __ATOMIC_SEQ_CST); }
static inline RN_AA int lk_aligned(const uint8_t *p, int n) { return !((uintptr_t)p & (uintptr_t)(n - 1)); }
static inline RN_AA uint32_t lk_cmpxchg_m(uint8_t *m, uint32_t a, uint32_t exp, uint32_t nw, int n) {
    uint8_t *p = m + a;
    int ok;
    if (n == 4 && lk_aligned(p, 4)) {
        uint32_t e = exp;
        ok = __atomic_compare_exchange_n((uint32_t *)p, &e, nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        if (!ok) __atomic_thread_fence(__ATOMIC_SEQ_CST);     // a failed lock cmpxchg still fences on x86
        return e;
    }
    if (n == 2 && lk_aligned(p, 2)) {
        uint16_t e = (uint16_t)exp;
        ok = __atomic_compare_exchange_n((uint16_t *)p, &e, (uint16_t)nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        if (!ok) __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return e;
    }
    if (n == 1) {
        uint8_t e = (uint8_t)exp;
        ok = __atomic_compare_exchange_n(p, &e, (uint8_t)nw, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        if (!ok) __atomic_thread_fence(__ATOMIC_SEQ_CST);
        return e;
    }
    lk_mis_lock();
    uint32_t old = pl_ld(m + a, n);
    if (old == exp) pl_st(m + a, nw, n);
    lk_mis_unlock();
    return old;
}
static inline RN_AA int lk_cas_m(uint8_t *m, uint32_t a, uint32_t old, uint32_t nw, int n) { return lk_cmpxchg_m(m, a, old, nw, n) == old; }
static inline RN_AA uint32_t lk_xchg_m(uint8_t *m, uint32_t a, uint32_t v, int n) {
    uint8_t *p = m + a;
    if (n == 4 && lk_aligned(p, 4)) return __atomic_exchange_n((uint32_t *)p, v, __ATOMIC_SEQ_CST);
    if (n == 2 && lk_aligned(p, 2)) return __atomic_exchange_n((uint16_t *)p, (uint16_t)v, __ATOMIC_SEQ_CST);
    if (n == 1) return __atomic_exchange_n(p, (uint8_t)v, __ATOMIC_SEQ_CST);
    lk_mis_lock();
    uint32_t old = pl_ld(m + a, n);
    pl_st(m + a, v, n);
    lk_mis_unlock();
    return old;
}
#else
// One thread at a time (the GIL): a locked operation is the plain one.
static inline RN_AA uint32_t lk_cmpxchg_m(uint8_t *m, uint32_t a, uint32_t exp, uint32_t nw, int n) {
    uint32_t old = pl_ld(m + a, n);
    if (old == exp) pl_st(m + a, nw, n);
    return old;
}
#define lk_cas_m(m, a, old, nw, n) (pl_st((m) + (a), (nw), (n)), 1)
static inline RN_AA uint32_t lk_xchg_m(uint8_t *m, uint32_t a, uint32_t v, int n) { uint32_t old = pl_ld(m + a, n); pl_st(m + a, v, n); return old; }
#endif
#define lk_cmpxchg(ctx, a, exp, nw, n) lk_cmpxchg_m((ctx)->mem, (a), (exp), (nw), (n))
#define lk_cas(ctx, a, old, nw, n) lk_cas_m((ctx)->mem, (a), (old), (nw), (n))
#define lk_xchg(ctx, a, v, n) lk_xchg_m((ctx)->mem, (a), (v), (n))
#include "sse_rt.h"
static inline int par(uint32_t v) { return !__builtin_parity(v & 0xffu); }

// Calls any guest or host address. Defined in host/dispatch.c.
// arg == 0: fn is the C function of addr. arg != 0 (x2w builds): addr is the direct wasm function at table index arg,
// entered through fn = x2w_enter(Ctx *, uint32_t) of its image and x87 signature (tools/recomp/x2w_rs/src/obj.rs).
typedef struct { uint32_t addr, arg; void (*fn)(Ctx *); } RnCallSlot;
extern volatile uint32_t rn_cold_calls;   // indirect calls that reached a function with no table slot (x2w_rs --hot-tab)
static inline __attribute__((always_inline)) void rn_enter(Ctx *c, const RnCallSlot *s) {
    if (__builtin_expect(s->arg >= 0x80000000u, 0)) rn_cold_calls++;   // racy on purpose: a statistic
    if (s->arg) ((void (*)(Ctx *, uint32_t))s->fn)(c, s->arg);
    else s->fn(c);
}
#ifdef RN_PAR
// Threads fill the cache concurrently: a slot is one pointer into the immutable table of lifted entries (host/dispatch.c),
// so a reader never pairs one target's address with another's function.
extern const RnCallSlot *rn_call_pcache[1 << 16];
#else
extern RnCallSlot rn_call_cache[1 << 16];
#endif
extern int rn_call_dbg;         // 1 before init or while RN_WATCH/RN_DUMPCALL is active; 0 in normal runs
void rn_call_slow(Ctx *c, uint32_t target);
void rn_call(Ctx *c, uint32_t target);
#ifdef RN_LIFTED
static inline __attribute__((always_inline)) void rn_call_fast(Ctx *c, uint32_t target) {
    if (__builtin_expect(!rn_call_dbg, 1)) {
#ifdef RN_PAR
        const RnCallSlot *s = __atomic_load_n(&rn_call_pcache[(target * 2654435761u) >> 16], __ATOMIC_RELAXED);
#else
        RnCallSlot *s = &rn_call_cache[(target * 2654435761u) >> 16];
#endif
        if (__builtin_expect(s->addr == target && target, 1)) { rn_enter(c, s); return; }
    }
    rn_call_slow(c, target);
}
#define rn_call(c, target) rn_call_fast((c), (target))
#endif
void rn_probe(Ctx *c, uint32_t entry);        // entry probe of lifted functions listed in RN_LIFT_PROBES (debug)
void rn_trace_step(Ctx *c, uint32_t addr);    // before every instruction of images lifted with RN_LIFT_TRACE (debug)
// ABK code modules lifted ahead of time (tools/recomp/abk.py -> build/gen/abk.c). Defined in host/abk.c.
typedef struct { uint32_t id, size, nfn; const uint32_t *off; void (*const *fn)(Ctx *); } RnMod;
void (*rn_mod_find(Ctx *c, uint32_t target, uint32_t *mb))(Ctx *);
void rn_spin(void);            // a lifted `while (flag);` gives the other threads their turn (host/threads.c)
uint64_t rn_rdtsc(Ctx *c);
void rn_cpuid(Ctx *c, uint32_t *a, uint32_t *b, uint32_t *cc, uint32_t *d);

// ---- x87 ----------------------------------------------------------------
// Registers are doubles: precision control 24 bits rounds to float, 53 and 64 bits keep double.
#define FC0 0x100u
#define FC2 0x400u
#define FC3 0x4000u
#define RN_AI __attribute__((always_inline))
static inline RN_AI double *fr(Ctx *c, int i) { return &c->st[(c->ftop + i) & 7]; }
static inline RN_AI double fround(Ctx *c, double v) { return __builtin_expect(((c->fcw >> 8) & 3) != 0, 1) ? v : (double)(float)v; }
// NaN results follow the x87 rules (Intel SDM table 4-7), not the host's: an invalid operation on
// non-NaN operands gives the "real indefinite" (-NaN); NaN operands propagate quieted, the larger
// significand wins and a tie takes the positive one.
static inline uint64_t dbits(double v) { uint64_t b; memcpy(&b, &v, 8); return b; }
static inline double bitsd(uint64_t b) { double v; memcpy(&v, &b, 8); return v; }
static inline double fnan2(double a, double b) {
    if (a == a) return bitsd(dbits(b) | 0x8000000000000ull);
    if (b == b) return bitsd(dbits(a) | 0x8000000000000ull);
    uint64_t x = dbits(a) | 0x8000000000000ull, y = dbits(b) | 0x8000000000000ull;
    uint64_t mx = x & 0xfffffffffffffull, my = y & 0xfffffffffffffull;
    if (mx != my) return bitsd(mx > my ? x : y);
    return bitsd(x < y ? x : y);     // same significand: the one without the sign bit
}
#ifdef RN_REF_QEMU5
#define FIE 0x00u     // difftest only: QEMU 5 (Unicorn) never raises IE; the SDM does
#else
#define FIE 0x01u     // invalid operation
#endif
#define FZE 0x04u     // zero divide
#define FSF 0x40u     // stack fault
// Results of x87 arithmetic: NaN rules above; an invalid operation on non-NaN operands also sets IE.
// The x87 helpers run once per guest FPU op: clang -O1 kept them out of line (RN_PROF: fx2 + fist ~14% of a level load).
// x2w_rs --nan-trace / lift.py X2W_NAN_TRACE: lifted C records the VA of each x87 NaN birth (host/main.c).
extern int rn_nantrace;
void rn_nan_birth(Ctx *c); void rn_x87chk(Ctx *c, uint32_t va);
#define rn_nanva(c, a) st((c), 0x1000u, (a), 4)
void rn_sse_birth(Ctx *c, const void *a, const void *b, const void *r, int dbl);
static inline RN_AI double fx2(Ctx *c, double a, double b, double r) {
    if (__builtin_expect(r == r, 1)) return r;
    if (a != a || b != b) return fnan2(a, b);
    if (rn_nantrace) rn_nan_birth(c);
    c->fsw |= FIE;
    return bitsd(0xfff8000000000000ull);
}
static inline RN_AI double fx1(Ctx *c, double a, double r) {
    if (__builtin_expect(r == r, 1)) return r;
    if (a != a) return bitsd(dbits(a) | 0x8000000000000ull);
    if (rn_nantrace) rn_nan_birth(c);
    c->fsw |= FIE;
    return bitsd(0xfff8000000000000ull);
}
// x87 rounding control other than nearest. D3DX runs its pixel loops in chop mode (FUN_1043ecc6: fcw |= 0xc00 at 0x1043ecd0).
// WebAssembly has no rounding mode, so the nearest result moves by one ulp when its exact error says so.
#define RC_ON __builtin_expect((c->fcw & 0xc00u) != 0, 0)
static double frc_move(Ctx *c, double r, double err) {
    switch ((c->fcw >> 10) & 3) {
    case 1: return err < 0 ? nextafter(r, -INFINITY) : r;
    case 2: return err > 0 ? nextafter(r, INFINITY) : r;
    default: return (r > 0 && err < 0) || (r < 0 && err > 0) ? nextafter(r, 0.0) : r;
    }
}
// Exact a*b - p for p = fl(a*b), and the sign-exact residual a - r*b, without fma: WebAssembly has none, and musl's software
// fma (fma + normalize + get in tools/boot_prof.mjs) was ~13% of the main thread's boot (build/perf/boot_tol1.txt).
// Dekker/Veltkamp TwoProduct is exact while no split or partial product overflows or underflows (biased exponents below 2000
// and summing above 1100); outside that, and natively, fma. frc_move only reads the residual's sign.
static inline RN_AI int tp_ok(double a, double b) {
    uint32_t ea = (uint32_t)(dbits(a) >> 52) & 0x7ff, eb = (uint32_t)(dbits(b) >> 52) & 0x7ff;
    return ea < 2000 && eb < 2000 && ea + eb > 1100;
}
static inline RN_AI double tp_err(double a, double b, double p) {   // a*b - p, exact when tp_ok(a, b) and p = fl(a*b)
    const double C = 134217729.0;   // 2^27 + 1
    double ta = C * a, ah = ta - (ta - a), al = a - ah, tb = C * b, bh = tb - (tb - b), bl = b - bh;
    return ((ah * bh - p) + ah * bl + al * bh) + al * bl;
}
static inline RN_AI double mul_err(double a, double b, double p) {    // fma(a, b, -p)
#ifdef __EMSCRIPTEN__
    if (__builtin_expect(tp_ok(a, b), 1)) return tp_err(a, b, p);
#endif
    return fma(a, b, -p);
}
static inline RN_AI double resid(double a, double r, double b) {      // sign-exact fma(-r, b, a) for r ~ a/b or b = r ~ sqrt(a)
#ifdef __EMSCRIPTEN__
    if (__builtin_expect(tp_ok(r, b), 1)) { double p = r * b; return (a - p) - tp_err(r, b, p); }
#endif
    return fma(-r, b, a);
}
static __attribute__((noinline)) double frc_add(Ctx *c, double a, double b) {
    double s = a + b, bb = s - a;
    if (!isfinite(s)) return s;
    if (s == 0 && ((c->fcw >> 10) & 3) == 1 && signbit(a) != signbit(b)) return -0.0;   // x + (-x) rounding down
    return frc_move(c, s, (a - (s - bb)) + (b - bb));                                   // TwoSum: the exact error
}
static __attribute__((noinline)) double frc_mul(Ctx *c, double a, double b) {
    double r = a * b;
    return isfinite(r) ? frc_move(c, r, mul_err(a, b, r)) : r;
}
static __attribute__((noinline)) double frc_div(Ctx *c, double a, double b) {
    double r = a / b;
    if (!isfinite(r) || b == 0) return r;
    double e = resid(a, r, b);
    return frc_move(c, r, signbit(b) ? -e : e);
}
static __attribute__((noinline)) double frc_sqrt(Ctx *c, double a) {
    double r = sqrt(a);
    return isfinite(r) ? frc_move(c, r, resid(a, r, r)) : r;
}
static __attribute__((noinline)) float frc_float(unsigned mode, double v) {
    float f = (float)v;
    if (!isfinite(v)) return f;
    double err = v - (double)f;
    switch (mode) {
    case 1: return err < 0 ? nextafterf(f, -INFINITY) : f;
    case 2: return err > 0 ? nextafterf(f, INFINITY) : f;
    default: return (f > 0 && err < 0) || (f < 0 && err > 0) ? nextafterf(f, 0.0f) : f;
    }
}
// WASM demote/promote can canonicalize NaNs. Preserve the x86 sign and
// payload explicitly, quiet signaling NaNs and honor MXCSR DAZ/FTZ.
static inline uint32_t sse_narrow(uint64_t bits) {
    uint64_t mag = bits & 0x7fffffffffffffffull;
    uint32_t sign = (uint32_t)(bits >> 63) << 31;
    if (mag > 0x7ff0000000000000ull)
        return sign | 0x7fc00000u | ((mag >> 29) & 0x7fffffu);
    if ((rn_mxcsr & 0x40) && mag < (1ull << 52)) return sign;
    unsigned mode = (rn_mxcsr >> 13) & 3;
    double d = bitsd(bits);
    float f = mode ? frc_float(mode, d) : (float)d;
    uint32_t r;
    memcpy(&r, &f, 4);
    return (rn_mxcsr & 0x8000) && !(r & 0x7f800000u) ? sign : r;
}
static inline uint64_t sse_widen(uint32_t bits) {
    uint32_t mag = bits & 0x7fffffffu;
    uint64_t sign = (uint64_t)(bits >> 31) << 63;
    if (mag > 0x7f800000u)
        return sign | 0x7ff8000000000000ull | ((uint64_t)(mag & 0x7fffffu) << 29);
    if ((rn_mxcsr & 0x40) && mag < (1u << 23)) return sign;
    float f;
    memcpy(&f, &bits, 4);
    double d = f;
    uint64_t r;
    memcpy(&r, &d, 8);
    return r;
}
static inline RN_AI float fst32(Ctx *c, double v) { return RC_ON ? frc_float((c->fcw >> 10) & 3, v) : (float)v; }
static inline RN_AI double fdiv_(Ctx *c, double a, double b) {
#ifdef RN_REF_QEMU5
    if (b == 0) c->fsw |= FZE;      // difftest only: the reference CPU flags every x/0, and never IE
#else
    if (b == 0 && a == a && a != 0 && !isinf(a)) c->fsw |= FZE;     // finite non-zero / 0
#endif
    return fx2(c, a, b, RC_ON ? frc_div(c, a, b) : a / b);
}
#define FADD(a, b) fx2(c, (a), (b), RC_ON ? frc_add(c, (a), (b)) : (a) + (b))
#define FSUB(a, b) fx2(c, (a), (b), RC_ON ? frc_add(c, (a), -(b)) : (a) - (b))
#define FMUL(a, b) fx2(c, (a), (b), RC_ON ? frc_mul(c, (a), (b)) : (a) * (b))
#define FDIV(a, b) fdiv_(c, (a), (b))
#define FSQRT(a) (RC_ON ? frc_sqrt(c, (a)) : sqrt(a))

// Stack faults are masked on Windows: an empty register reads as the "real indefinite" (-NaN), and a push
// onto a full register loads it too. Keeping every empty slot at that value gives both for free.
static inline RN_AI double findef(void) { uint64_t b = 0xfff8000000000000ull; double v; memcpy(&v, &b, 8); return v; }
void rn_x87ovf(Ctx *c);
static inline RN_AI void fpush(Ctx *c, double v) {
    uint32_t top = (c->ftop - 1u) & 7u;
    c->ftop = top;
    uint32_t bit = 1u << top;
    if (__builtin_expect((c->ftag & bit) != 0, 0)) { v = findef(); c->fsw |= FIE | FSF | 0x200u; if (rn_nantrace) rn_x87ovf(c); }
    c->st[top] = v;
    c->ftag |= bit;
}
static inline RN_AI void fpop(Ctx *c) {
    uint32_t top = c->ftop;
    c->st[top] = findef();
    c->ftag &= ~(1u << top);
    c->ftop = (top + 1u) & 7u;
}
static inline RN_AI void ffree(Ctx *c, int i) { uint32_t idx = (c->ftop + i) & 7u; c->st[idx] = findef(); c->ftag &= ~(1u << idx); }
static inline void finit(Ctx *c) {
    c->fcw = 0x37f; c->fsw = 0; c->ftop = 0; c->ftag = 0;
    for (int k = 0; k < 8; k++) c->st[k] = findef();
}
// x87 loads of float/double memory turn a signaling NaN into a quiet one (Intel SDM, FLD).
static inline RN_AI double fx_f32(Ctx *c, uint32_t b);
static inline RN_AI double fx_f64(Ctx *c, uint64_t b);
static inline RN_AI double ldfx_m(Ctx *c, const uint8_t *m, uint32_t a) {
    uint32_t b;
#ifdef RN_PAR
    b = tso_ld(m + a, 4);
#else
    memcpy(&b, m + a, 4);
#endif
    return fx_f32(c, b);
}
static inline RN_AI double fx_f32(Ctx *c, uint32_t b) {
    if (__builtin_expect((b & 0x7f800000u) == 0x7f800000u, 0)) {
        if ((b & 0x7fffffu) && !(b & 0x400000u)) { b |= 0x400000u; c->fsw |= FIE; }
    }
    float f;
    memcpy(&f, &b, 4);
    return f;
}
static inline RN_AI double lddx_m(Ctx *c, const uint8_t *m, uint32_t a) {
    uint64_t b;
#ifdef RN_PAR
    b = tso_ld64(m + a);
#else
    memcpy(&b, m + a, 8);
#endif
    return fx_f64(c, b);
}
static inline RN_AI double fx_f64(Ctx *c, uint64_t b) {
    if (__builtin_expect((b & 0x7ff0000000000000ull) == 0x7ff0000000000000ull, 0)) {
        if ((b & 0xfffffffffffffull) && !(b & 0x8000000000000ull)) { b |= 0x8000000000000ull; c->fsw |= FIE; }
    }
    return bitsd(b);
}
static inline RN_AI double ldfx(Ctx *c, uint32_t a) { return ldfx_m(c, c->mem, a); }
static inline RN_AI double lddx(Ctx *c, uint32_t a) { return lddx_m(c, c->mem, a); }
static inline RN_AI void fset(Ctx *c, int i, double v) { *fr(c, i) = fround(c, v); }
static inline RN_AI void fucom(Ctx *c, double a, double b) {
    c->fsw &= ~(FC0 | FC2 | FC3);
    if (__builtin_expect(a != a || b != b, 0)) c->fsw |= FC0 | FC2 | FC3;
    else if (a < b) c->fsw |= FC0;
    else if (a == b) c->fsw |= FC3;
}
static inline RN_AI void fcom(Ctx *c, double a, double b) {
    c->fsw &= ~(FC0 | FC2 | FC3);
    if (__builtin_expect(a != a || b != b, 0)) c->fsw |= FC0 | FC2 | FC3 | FIE;
    else if (a < b) c->fsw |= FC0;
    else if (a == b) c->fsw |= FC3;
}
static inline RN_AI uint16_t fstsw(Ctx *c) { return (uint16_t)((c->fsw & ~0x3800u) | (c->ftop << 11)); }
static inline RN_AI double frnd(Ctx *c, double v) {
    uint32_t rc = c->fcw & 0xc00u;
    return __builtin_expect(!rc, 1) ? __builtin_nearbyint(v) : sse_round_f64_rc(v, rc >> 10);
}
// Integer store: out of range gives the "integer indefinite" value, like the FPU with IM masked.
static inline RN_AI int64_t fist(Ctx *c, double v, int bits, int truncate) {
    double r = truncate ? trunc(v) : frnd(c, v);
    double lim = (double)((uint64_t)1 << (bits - 1));     // 2^(bits-1), exact
    if (!(r >= -lim && r < lim)) { c->fsw |= FIE; return (int64_t)((uint64_t)1 << (bits - 1)); }
    return (int64_t)r;
}
// FPREM/FPREM1 (Intel SDM): remainder of st0/st1 with the quotient truncated (FPREM) or rounded to
// nearest (FPREM1); C0, C3, C1 get quotient bits 2, 0, 1; C2 = 0 (the reduction is complete in one step:
// doubles never have the 64-bit exponent difference that makes the x87 stop early).
static inline void fprem(Ctx *c, int nearest) {
    double a = *fr(c, 0), b = *fr(c, 1), r;
    c->fsw &= ~(FC0 | 0x200u | FC2 | FC3);
    if (a != a || b != b || isinf(a) || b == 0) { *fr(c, 0) = fx2(c, a, b, NAN); return; }
    unsigned q;
    if (nearest) { int qi; r = remquo(a, b, &qi); q = (unsigned)(qi < 0 ? -qi : qi); }
    else {
        r = fmod(a, b);
        double r8 = fmod(a, 8 * fabs(b));
        q = (unsigned)nearbyint(fabs((r8 - r) / b));   // quotient mod 8
    }
    *fr(c, 0) = r;
    if (q & 4) c->fsw |= FC0;
    if (q & 1) c->fsw |= FC3;
    if (q & 2) c->fsw |= 0x200u;
}
static inline double ld80(Ctx *c, uint32_t a) {
    uint64_t m; uint16_t se;
    memcpy(&m, c->mem + a, 8); memcpy(&se, c->mem + a + 8, 2);
    int e = se & 0x7fff; double s = (se & 0x8000) ? -1.0 : 1.0;
    // Unsupported encodings (integer bit clear with a non-zero exponent: unnormal, pseudo-NaN/infinity)
    // make any x87 operation invalid (SDM 8.2.2): hold them as the real indefinite.
    if (e != 0 && !(m >> 63)) return findef();
    if (e == 0 && m == 0) return s * 0.0;
    if (e == 0x7fff) {
        if (!(m << 1)) return s * INFINITY;
        return bitsd((uint64_t)(se >> 15) << 63 | 0x7ff0000000000000ull | ((m >> 11) & 0xfffffffffffffull) | 0x8000000000000ull);
    }
    return s * ldexp((double)m, e - 16383 - 63);
}
static inline void st80(Ctx *c, uint32_t a, double v) {
    uint64_t m = 0; uint16_t se = signbit(v) ? 0x8000 : 0;
    if (isnan(v)) { se |= 0x7fff; m = 0xc000000000000000ull; }
    else if (isinf(v)) { se |= 0x7fff; m = 0x8000000000000000ull; }
    else if (v != 0) {
        int e; double f = frexp(fabs(v), &e);           // f in [0.5,1)
        m = (uint64_t)ldexp(f, 64); se |= (uint16_t)(e - 1 + 16383);
    }
    memcpy(c->mem + a, &m, 8); memcpy(c->mem + a + 8, &se, 2);
}
// 32-bit protected-mode save image. Tags index physical registers, the
// 80-bit values are in stack order. Ctx does not track FIP/FOP/FDP.
static inline void fnsave32(Ctx *c, uint32_t a) {
    uint32_t tags = 0;
    for (int k = 0; k < 8; k++) {
        double v = c->st[k];
        unsigned tag = !(c->ftag & (1u << k)) ? 3 : !isfinite(v) ? 2 : v == 0 ? 1 : 0;
        tags |= tag << (2*k);
        st80(c, a + 28 + 10*k, *fr(c, k));
    }
    st(c, a, c->fcw, 4);
    st(c, a+4, fstsw(c), 4);
    st(c, a+8, tags, 4);
    memset(c->mem + a + 12, 0, 16);
    finit(c);
}
static inline void frstor32(Ctx *c, uint32_t a) {
    c->fcw = ld(c, a, 2);
    uint32_t sw = ld(c, a+4, 2), tags = ld(c, a+8, 2);
    c->ftop = (sw >> 11) & 7;
    c->fsw = sw & ~0x3800u;
    c->ftag = 0;
    for (int k = 0; k < 8; k++) {
        if (((tags >> (2*k)) & 3) != 3) c->ftag |= 1u << k;
        *fr(c, k) = ld80(c, a + 28 + 10*k);
    }
}
static inline void fxam(Ctx *c) {
    double v = *fr(c, 0);
    uint32_t s = signbit(v) ? 0x200u : 0;      // C1 = sign
    c->fsw &= ~(FC0 | 0x200u | FC2 | FC3);
    if (!(c->ftag & (1u << c->ftop))) c->fsw |= FC3 | FC0 | s;
    else if (isnan(v)) c->fsw |= FC0 | s;
    else if (isinf(v)) c->fsw |= FC2 | FC0 | s;
    else if (v == 0) c->fsw |= FC3 | s;
    else c->fsw |= FC2 | s;
}

// MMX (Intel SDM vol. 2): packed lanes of 8, 16 or 32 bits in a uint64_t. No flags. Every MMX instruction but emms
// sets TOP = 0 and marks all x87 registers in use; emms marks them empty.
static inline void mmx_enter(Ctx *c) { c->ftop = 0; c->ftag = 0xff; }
static inline int64_t sat(int64_t v, int64_t lo, int64_t hi) { return v < lo ? lo : v > hi ? hi : v; }
#define MMX_LANES(name, n, expr) static inline uint64_t name(uint64_t A, uint64_t B) { \
    uint64_t r = 0; \
    for (int k = 0; k < 64 / n; k++) { \
        int64_t a = (int##n##_t)(A >> (k * n)), b = (int##n##_t)(B >> (k * n)); \
        uint64_t ua = (uint##n##_t)(A >> (k * n)), ub = (uint##n##_t)(B >> (k * n)); \
        (void)a; (void)b; (void)ua; (void)ub; \
        r |= (uint64_t)(uint##n##_t)(expr) << (k * n); \
    } \
    return r; }
MMX_LANES(paddb, 8, ua + ub) MMX_LANES(paddw, 16, ua + ub) MMX_LANES(paddd, 32, ua + ub)
MMX_LANES(psubb, 8, ua - ub) MMX_LANES(psubw, 16, ua - ub) MMX_LANES(psubd, 32, ua - ub)
MMX_LANES(paddsb, 8, sat(a + b, -128, 127)) MMX_LANES(paddsw, 16, sat(a + b, -32768, 32767))
MMX_LANES(psubsb, 8, sat(a - b, -128, 127)) MMX_LANES(psubsw, 16, sat(a - b, -32768, 32767))
MMX_LANES(paddusb, 8, sat((int64_t)(ua + ub), 0, 255)) MMX_LANES(paddusw, 16, sat((int64_t)(ua + ub), 0, 65535))
MMX_LANES(psubusb, 8, sat((int64_t)ua - (int64_t)ub, 0, 255)) MMX_LANES(psubusw, 16, sat((int64_t)ua - (int64_t)ub, 0, 65535))
MMX_LANES(pmaxsw, 16, a > b ? a : b)
MMX_LANES(pmullw, 16, a * b) MMX_LANES(pmulhw, 16, (a * b) >> 16)
MMX_LANES(pcmpeqb, 8, a == b ? -1 : 0) MMX_LANES(pcmpeqw, 16, a == b ? -1 : 0) MMX_LANES(pcmpeqd, 32, a == b ? -1 : 0)
MMX_LANES(pcmpgtb, 8, a > b ? -1 : 0) MMX_LANES(pcmpgtw, 16, a > b ? -1 : 0) MMX_LANES(pcmpgtd, 32, a > b ? -1 : 0)
static inline uint64_t pand(uint64_t a, uint64_t b) { return a & b; }
static inline uint64_t pandn(uint64_t a, uint64_t b) { return ~a & b; }
static inline uint64_t por(uint64_t a, uint64_t b) { return a | b; }
static inline uint64_t pxor(uint64_t a, uint64_t b) { return a ^ b; }
static inline uint64_t pmaddwd(uint64_t A, uint64_t B) {
    uint64_t r = 0;
    for (int k = 0; k < 2; k++) {
        int32_t p = (int32_t)(int16_t)(A >> 32 * k) * (int16_t)(B >> 32 * k);
        int32_t q = (int32_t)(int16_t)(A >> (32 * k + 16)) * (int16_t)(B >> (32 * k + 16));
        r |= (uint64_t)((uint32_t)p + (uint32_t)q) << 32 * k;
    }
    return r;
}
// Shifts: a count above the lane width gives 0 (logical) or the sign in every bit (arithmetic).
#define MMX_SHIFT(name, n, expr) static inline uint64_t name(uint64_t A, uint64_t cnt) { \
    uint64_t r = 0; \
    for (int k = 0; k < 64 / n; k++) { \
        uint64_t ua = (uint##n##_t)(A >> (k * n)); int64_t a = (int##n##_t)ua; (void)a; (void)ua; \
        r |= (uint64_t)(uint##n##_t)(expr) << (k * n); \
    } \
    return r; }
MMX_SHIFT(psllw, 16, cnt > 15 ? 0 : ua << cnt) MMX_SHIFT(pslld, 32, cnt > 31 ? 0 : ua << cnt)
MMX_SHIFT(psrlw, 16, cnt > 15 ? 0 : ua >> cnt) MMX_SHIFT(psrld, 32, cnt > 31 ? 0 : ua >> cnt)
MMX_SHIFT(psraw, 16, a >> (cnt > 15 ? 15 : cnt)) MMX_SHIFT(psrad, 32, a >> (cnt > 31 ? 31 : cnt))
static inline uint64_t psllq(uint64_t a, uint64_t cnt) { return cnt > 63 ? 0 : a << cnt; }
static inline uint64_t psrlq(uint64_t a, uint64_t cnt) { return cnt > 63 ? 0 : a >> cnt; }
// Unpack: interleave the low (or high) halves of A and B, lanes of n bits, A first.
static inline uint64_t unpack(uint64_t A, uint64_t B, int n, int high) {
    uint64_t r = 0, m = (n == 32 ? 0xffffffffull : (1ull << n) - 1);
    for (int k = 0; k < 32 / n; k++) {
        int s = (high ? 32 : 0) + k * n;
        r |= ((A >> s) & m) << (2 * k * n) | ((B >> s) & m) << ((2 * k + 1) * n);
    }
    return r;
}
static inline uint64_t punpcklbw(uint64_t a, uint64_t b) { return unpack(a, b, 8, 0); }
static inline uint64_t punpckhbw(uint64_t a, uint64_t b) { return unpack(a, b, 8, 1); }
static inline uint64_t punpcklwd(uint64_t a, uint64_t b) { return unpack(a, b, 16, 0); }
static inline uint64_t punpckhwd(uint64_t a, uint64_t b) { return unpack(a, b, 16, 1); }
static inline uint64_t punpckldq(uint64_t a, uint64_t b) { return unpack(a, b, 32, 0); }
static inline uint64_t punpckhdq(uint64_t a, uint64_t b) { return unpack(a, b, 32, 1); }
// Pack with saturation: the lanes of A, then the lanes of B, each narrowed to half width.
static inline uint64_t pack(uint64_t A, uint64_t B, int n, int64_t lo, int64_t hi) {
    uint64_t r = 0, m = (1ull << (n / 2)) - 1;
    int lanes = 64 / n;
    for (int k = 0; k < 2 * lanes; k++) {
        uint64_t src = k < lanes ? A : B;
        int j = k % lanes;
        int64_t v = n == 16 ? (int64_t)(int16_t)(src >> (j * 16)) : (int64_t)(int32_t)(src >> (j * 32));
        r |= ((uint64_t)sat(v, lo, hi) & m) << (k * n / 2);
    }
    return r;
}
static inline uint64_t packsswb(uint64_t a, uint64_t b) { return pack(a, b, 16, -128, 127); }
static inline uint64_t packuswb(uint64_t a, uint64_t b) { return pack(a, b, 16, 0, 255); }
static inline uint64_t packssdw(uint64_t a, uint64_t b) { return pack(a, b, 32, -32768, 32767); }

// Lifted code (build/gen, RN_LIFTED) reads the memory base and size from locals of each function: a store through a
// pointer may alias the Ctx for the compiler, so c->mem and c->memsz were reloaded at every guest access (including float/double).
#ifdef RN_LIFTED
#undef CHK
#define CHK(a, n, at) do { if (__builtin_expect((uint32_t)((a) - LOW) > rn_sz - (n) || REF_GAP(a, n), 0)) { c->halt_at = (at); c->why = "memory fault"; goto trap; } } while (0)
#ifdef RN_FAULT_TRAP
// Web release option: a guest memory fault is a wasm trap (RuntimeError; the JS stack names the lifted function) instead of a
// halt that records the faulting address and registers. A fault stops the program either way (nothing resumes after a halt).
// The halt path keeps every register live at every access: on a real 866 KB slice of shard_000 this option cut wasm code
// 32% and emcc time 57% (census/wasm-budget.md). Debug and difftest builds keep the precise halt.
#undef CHK
#define CHK(a, n, at) do { if (__builtin_expect((uint32_t)((a) - LOW) > rn_sz - (n) || REF_GAP(a, n), 0)) __builtin_trap(); } while (0)
#endif
static inline RN_AI uint32_t ld_m(const uint8_t *m, uint32_t a, int n) {
    if (n == 4) { uint32_t v; memcpy(&v, m + a, 4); return v; }
    if (n == 2) { uint16_t v; memcpy(&v, m + a, 2); return v; }
    return m[a];
}
static inline RN_AI void st_m(uint8_t *m, uint32_t a, uint32_t v, int n) {
    if (n == 4) { memcpy(m + a, &v, 4); return; }
    if (n == 2) { uint16_t h = (uint16_t)v; memcpy(m + a, &h, 2); return; }
    m[a] = (uint8_t)v;
}
static inline RN_AI float ldf_m(const uint8_t *m, uint32_t a) { float v; memcpy(&v, m + a, 4); return v; }
static inline RN_AI double ldd_m(const uint8_t *m, uint32_t a) { double v; memcpy(&v, m + a, 8); return v; }
static inline RN_AI void stf_m(uint8_t *m, uint32_t a, float v) { memcpy(m + a, &v, 4); }
static inline RN_AI void std_m(uint8_t *m, uint32_t a, double v) { memcpy(m + a, &v, 8); }
static inline RN_AI uint64_t ld64_m(const uint8_t *m, uint32_t a) { uint64_t v; memcpy(&v, m + a, 8); return v; }
static inline RN_AI void st64_m(uint8_t *m, uint32_t a, uint64_t v) { memcpy(m + a, &v, 8); }
#define ld(ctx, a, n) ld_m(rn_m, (a), (n))
#define st(ctx, a, v, n) st_m(rn_m, (a), (v), (n))
#define ldf(ctx, a) ldf_m(rn_m, (a))
#define ldd(ctx, a) ldd_m(rn_m, (a))
#define stf(ctx, a, v) stf_m(rn_m, (a), (v))
#define std_(ctx, a, v) std_m(rn_m, (a), (v))
#define ld64(ctx, a) ld64_m(rn_m, (a))
#define st64(ctx, a, v) st64_m(rn_m, (a), (v))
#define ldfx(ctx, a) ldfx_m((ctx), rn_m, (a))
#define lddx(ctx, a) lddx_m((ctx), rn_m, (a))
#undef ldk
#undef stk
#define ldk(ctx, a, n) ld_m(rn_m, (a), (n))
#define stk(ctx, a, v, n) st_m(rn_m, (a), (v), (n))
#undef lk_cmpxchg
#undef lk_cas
#undef lk_xchg
#define lk_cmpxchg(ctx, a, exp, nw, n) lk_cmpxchg_m(rn_m, (a), (exp), (nw), (n))
#define lk_cas(ctx, a, old, nw, n) lk_cas_m(rn_m, (a), (old), (nw), (n))
#define lk_xchg(ctx, a, v, n) lk_xchg_m(rn_m, (a), (v), (n))
#ifdef RN_PAR
// TSO accessors (see tso_ld); ldk/stk (esp-based) keep the plain ones above.
#undef ld
#undef st
#undef ldf
#undef ldd
#undef stf
#undef std_
#undef ld64
#undef st64
#define ld(ctx, a, n) tso_ld(rn_m + (a), (n))
#define st(ctx, a, v, n) tso_st(rn_m + (a), (v), (n))
#define ldf(ctx, a) tso_ldf(rn_m + (a))
#define ldd(ctx, a) tso_ldd(rn_m + (a))
#define stf(ctx, a, v) tso_stf(rn_m + (a), (v))
#define std_(ctx, a, v) tso_std(rn_m + (a), (v))
#define ld64(ctx, a) tso_ld64(rn_m + (a))
#define st64(ctx, a, v) tso_st64(rn_m + (a), (v))
#endif
#endif

// ---- Return check after a guest call (tools/recomp/lift.py call_to) --------------------------------------------------
// One compare on the fast path. Every halt leaves c->ret = 0 (no guest return address is below LOW: rn_halt, the lifted
// trap exits, lift failure stubs), so a halt also fails this compare; rn_ret_slow (host/dispatch.c) then tells a halt, an
// unwind (c->uw) and a real return-address mismatch apart. Measured (census/wasm-budget.md section 7): -2% wasm code.
void rn_ret_slow(Ctx *c, uint32_t at);
#define RC(nxt, at) do { if (__builtin_expect(c->ret != (nxt), 0)) { rn_ret_slow(c, (at)); return; } } while (0)

// ---- RN_GUARD: guest memory at wasm address 0 (web release) ---------------------------------------------------------
// Guest address a is wasm address a: every lifted load/store has memarg offset 0 (or a folded displacement <= 64 KiB),
// a 1-byte ULEB that stays inside Safari's 8 MiB fast-memory redzone and needs no offset add on V8 arm64. The guest
// window is [0, RN_GUEST_END); host static data, stack and heap live above it (linked with -sGLOBAL_BASE=RN_GUEST_END,
// tools/recomp/x2w_rs_build.py) up to the end of a 65,535-page memory (at exactly 4 GiB emscripten's sbrk breaks).
// The lifted code's bounds checks (CHK, CKL) go away. Lost: a guest address in [RN_GUEST_END, RN_MEM_END) reaches host
// memory instead of trapping (x2w_rs bulk ops and intrinsics still trap on it, --guest-end), and the null page [0, LOW)
// reads as memory, as before. Difftest builds (RN_REF_MAP) keep the checks.
#if defined(RN_GUARD) && defined(__EMSCRIPTEN__) && !defined(RN_REF_MAP)
#ifndef RN_GUEST_BASE
#define RN_GUEST_BASE 0x00000000u
#endif
#ifndef RN_GUEST_END
#define RN_GUEST_END 0x80000000u       // 2 GiB guest = web/boot.js RN_GUEST_MB=2048
#endif
#ifndef RN_MEM_END
#define RN_MEM_END 0xffff0000u
#endif
#ifdef RN_LIFTED
#undef CHK
#define CHK(a, n, at) ((void)0)
#undef CKL
#define CKL(a, n, at, L) ((void)0)
// The empty asm keeps the 32-bit guest address opaque, so clang cannot fold reg + disp into a 33-bit memarg offset (x86
// addresses wrap at 32 bits). V8 drops the extra local.set/get. The pointer is an integer cast: arithmetic on a null
// base pointer would be UB clang may delete.
static inline RN_AI uint32_t rn_ea(uint32_t a) { __asm__("" : "+r"(a)); return a; }
#define RN_GA(a) ((uint8_t *)(uintptr_t)rn_ea(a))
static inline RN_AI Xmm128 ld128_m(const uint8_t *m, uint32_t a) { Xmm128 v; memcpy(&v, m + a, 16); return v; }
static inline RN_AI void st128_m(uint8_t *m, uint32_t a, Xmm128 v) { memcpy(m + a, &v, 16); }
#undef ld
#undef st
#undef ldf
#undef ldd
#undef stf
#undef std_
#undef ld64
#undef st64
#undef ldfx
#undef lddx
#undef ldk
#undef stk
#undef lk_cmpxchg
#undef lk_cas
#undef lk_xchg
#define ldk(ctx, a, n) ld_m(RN_GA(a), 0, (n))
#define stk(ctx, a, v, n) st_m(RN_GA(a), 0, (v), (n))
#define ldfx(ctx, a) ldfx_m((ctx), RN_GA(a), 0)
#define lddx(ctx, a) lddx_m((ctx), RN_GA(a), 0)
#define ld128(ctx, a) ld128_m(RN_GA(a), 0)
#define st128(ctx, a, v) st128_m(RN_GA(a), 0, (v))
#define lk_cmpxchg(ctx, a, exp, nw, n) lk_cmpxchg_m(RN_GA(a), 0, (exp), (nw), (n))
#define lk_cas(ctx, a, old, nw, n) lk_cas_m(RN_GA(a), 0, (old), (nw), (n))
#define lk_xchg(ctx, a, v, n) lk_xchg_m(RN_GA(a), 0, (v), (n))
#ifndef RN_PAR
#define ld(ctx, a, n) ld_m(RN_GA(a), 0, (n))
#define st(ctx, a, v, n) st_m(RN_GA(a), 0, (v), (n))
#define ldf(ctx, a) ldf_m(RN_GA(a), 0)
#define ldd(ctx, a) ldd_m(RN_GA(a), 0)
#define stf(ctx, a, v) stf_m(RN_GA(a), 0, (v))
#define std_(ctx, a, v) std_m(RN_GA(a), 0, (v))
#define ld64(ctx, a) ld64_m(RN_GA(a), 0)
#define st64(ctx, a, v) st64_m(RN_GA(a), 0, (v))
#else
// TSO accessors with the alignment test on the guest address (= the wasm address) and the misaligned fallback out of
// line.
__attribute__((cold, noinline)) static uint32_t tg_ld_mis(uint32_t a, int n) {
    uint32_t v = 0; memcpy(&v, RN_GA(a), n); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v;
}
__attribute__((cold, noinline)) static void tg_st_mis(uint32_t a, uint32_t v, int n) {
    __atomic_thread_fence(__ATOMIC_RELEASE); memcpy(RN_GA(a), &v, n);
}
__attribute__((cold, noinline)) static uint64_t tg_ld64_mis(uint32_t a) {
    uint64_t v; memcpy(&v, RN_GA(a), 8); __atomic_thread_fence(__ATOMIC_ACQUIRE); return v;
}
__attribute__((cold, noinline)) static void tg_st64_mis(uint32_t a, uint64_t v) {
    __atomic_thread_fence(__ATOMIC_RELEASE); memcpy(RN_GA(a), &v, 8);
}
static inline RN_AA uint32_t tg_ld(uint32_t a, int n) {
    a = rn_ea(a);
    if (n == 4) return __builtin_expect(!(a & 3), 1) ? __atomic_load_n((const uint32_t *)(uintptr_t)a, __ATOMIC_ACQUIRE) : tg_ld_mis(a, 4);
    if (n == 2) return __builtin_expect(!(a & 1), 1) ? __atomic_load_n((const uint16_t *)(uintptr_t)a, __ATOMIC_ACQUIRE) : tg_ld_mis(a, 2);
    return __atomic_load_n((uint8_t *)(uintptr_t)a, __ATOMIC_ACQUIRE);
}
static inline RN_AA void tg_st(uint32_t a, uint32_t v, int n) {
    a = rn_ea(a);
    if (n == 4) { if (__builtin_expect(!(a & 3), 1)) __atomic_store_n((uint32_t *)(uintptr_t)a, v, __ATOMIC_RELEASE); else tg_st_mis(a, v, 4); return; }
    if (n == 2) { if (__builtin_expect(!(a & 1), 1)) __atomic_store_n((uint16_t *)(uintptr_t)a, (uint16_t)v, __ATOMIC_RELEASE); else tg_st_mis(a, v, 2); return; }
    __atomic_store_n((uint8_t *)(uintptr_t)a, (uint8_t)v, __ATOMIC_RELEASE);
}
static inline RN_AA uint64_t tg_ld64(uint32_t a) {
    a = rn_ea(a);
    return __builtin_expect(!(a & 7), 1) ? __atomic_load_n((const uint64_t *)(uintptr_t)a, __ATOMIC_ACQUIRE) : tg_ld64_mis(a);
}
static inline RN_AA void tg_st64(uint32_t a, uint64_t v) {
    a = rn_ea(a);
    if (__builtin_expect(!(a & 7), 1)) __atomic_store_n((uint64_t *)(uintptr_t)a, v, __ATOMIC_RELEASE); else tg_st64_mis(a, v);
}
static inline RN_AA float tg_ldf(uint32_t a) { uint32_t b = tg_ld(a, 4); float f; memcpy(&f, &b, 4); return f; }
static inline RN_AA double tg_ldd(uint32_t a) { uint64_t b = tg_ld64(a); double d; memcpy(&d, &b, 8); return d; }
static inline RN_AA void tg_stf(uint32_t a, float f) { uint32_t b; memcpy(&b, &f, 4); tg_st(a, b, 4); }
static inline RN_AA void tg_std(uint32_t a, double d) { uint64_t b; memcpy(&b, &d, 8); tg_st64(a, b); }
#undef ldfx
#undef lddx
#define ldfx(ctx, a) fx_f32((ctx), tg_ld((a), 4))
#define lddx(ctx, a) fx_f64((ctx), tg_ld64(a))
#define ld(ctx, a, n) tg_ld((a), (n))
#define st(ctx, a, v, n) tg_st((a), (v), (n))
#define ldf(ctx, a) tg_ldf(a)
#define ldd(ctx, a) tg_ldd(a)
#define stf(ctx, a, v) tg_stf((a), (v))
#define std_(ctx, a, v) tg_std((a), (v))
#define ld64(ctx, a) tg_ld64(a)
#define st64(ctx, a, v) tg_st64((a), (v))
#endif
#endif
#endif
