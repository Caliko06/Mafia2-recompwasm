// The CPU we present: a Pentium 4 (Northwood, 3.2 GHz, 2003) with an FPU, a TSC and MMX, no SSE/3DNow, so the
// game's CPU checks take its x87 and MMX code paths. The addresses below are Max Payne 2's (payne2-RE, where this came
// from), not Mafia II's. MMX is needed: without it rlmfc R_Memory::copy (0x10016730) moves
// 32-byte blocks with fld/fstp qword, and the x87 quiets every signaling-NaN bit pattern it carries (corrupt JPEGs). Its graphics preset reads the brand index: 0x41eff0 scores the
// machine as 0.8 min(cpu, gpu) + 0.2 max; 0x41e9b0 maps EBX & 0xf (table 0x41ea50) to a class, brand 0 = score 0
// and the lowest preset; brand 9 (Pentium 4) scores (MHz - 800) / 2400 with the MHz it times from rdtsc against
// QueryPerformanceCounter (0x41eae0), so rn_rdtsc runs at 3.2 GHz. difftest gives Unicorn the same answers.
#include <stdlib.h>
#include <string.h>
#include "rt.h"

uint32_t rn_cpu_count(void);    // host/host.h
uint32_t rn_cpu_mask(void);

_Thread_local uint32_t rn_mxcsr = 0x1f80u;   // host/sse_rt.h: the guest thread's MXCSR (power-on default)

// Direct x86 -> wasm objects (tools/recomp/x2w_rs, build_wasm.py --direct-wasm) import these: one MXCSR for lifted
// C and direct code, and the x87 f2xm1 core. The objects address Ctx fields by these wasm32 offsets (obj.rs OFF_*).
uint32_t x2w_mxcsr_get(void) { return rn_mxcsr; }
void x2w_mxcsr_set(uint32_t v) { rn_mxcsr = v; }
double x2w_exp2m1(double v) { return exp2(v) - 1.0; }
#if defined(__wasm32__)
#include <stddef.h>
_Static_assert(offsetof(Ctx, r) == 0 && offsetof(Ctx, ret) == 40 && offsetof(Ctx, fs) == 56 &&
               offsetof(Ctx, cf) == 60 && offsetof(Ctx, zf) == 64 && offsetof(Ctx, sf) == 68 &&
               offsetof(Ctx, of) == 72 && offsetof(Ctx, pf) == 76 && offsetof(Ctx, af) == 84 &&
               offsetof(Ctx, fcw) == 92 && offsetof(Ctx, fsw) == 96 && offsetof(Ctx, ftop) == 100 && offsetof(Ctx, ftag) == 104 &&
               offsetof(Ctx, st) == 112 && offsetof(Ctx, xmm) == 256 && _Alignof(Ctx) == 16,
               "Ctx layout differs from tools/recomp/x2w_rs/src/obj.rs");
#endif

// rn_sse2 (image_tables.c, tools/recomp/target.py SSE2): the target's CPU also has CMOV, FXSR, SSE and SSE2, as every
// Pentium 4 does. GOG: Galaxy.dll runs SSE2 unconditionally. Difftests link no image table: the weak 0 stands.
__attribute__((weak)) extern const int rn_sse2;
__attribute__((weak)) const int rn_sse2 = 0;

// Logical CPUs: GOG presents 4 logical CPUs (mask 0xf; RN_CPUS=n overrides for experiments); the demo keeps the single
// CPU its boot was proven on. What the count flips: mafia2 0x44fdaf sets PhysX SDK desc flag 0x10 for >1 CPU, and
// 0x180f3d4 -> 0x181c11e sizes the job system from the affinity mask (2 CPUs -> Worker#1 + TMWorker 1/1; 4 CPUs ->
// Worker#1/#2 + TMWorker x2, improving Chapter 2 p95/p99 frame pacing and streaming throughput; census/wine-vs-windows.md row 8).
uint32_t rn_cpu_count(void) {
    static uint32_t n;
    if (!n) {
        const char *e = getenv("RN_CPUS");
        n = !rn_sse2 ? 1 : e && atoi(e) > 0 && atoi(e) <= 32 ? (uint32_t)atoi(e) : 4;
    }
    return n;
}
uint32_t rn_cpu_mask(void) { return rn_cpu_count() >= 32 ? 0xffffffffu : (1u << rn_cpu_count()) - 1; }

void rn_cpu_ident(uint32_t leaf, uint32_t out[4]) {   // eax, ebx, ecx, edx
    // GOG's brand string, right-justified in 48 bytes as Intel writes it: mafia2 0x183bca0 reads leaves 0x80000002..4 when
    // 0x80000000 says so (0x183bcf7) and prints it in the benchmark line "%s [%.2f GHz]" (0x8dccc7; row 10).
    static const char brand[48] = "              Intel(R) Pentium(R) 4 CPU 3.20GHz";
    out[0] = out[1] = out[2] = out[3] = 0;
    if (leaf == 0) { out[0] = 1; out[1] = 0x756e6547; out[3] = 0x49656e69; out[2] = 0x6c65746e; }   // "GenuineIntel"
    if (leaf == 1) {
        out[0] = 0x0f29; out[1] = 0x09; out[3] = 0x00800111;    // family 15 model 2; brand 9; FPU, TSC, CX8, MMX
        if (rn_sse2) {
            out[3] |= 1u << 6 | 1u << 15 | 1u << 24 | 1u << 25 | 1u << 26 | 1u << 28;   // PAE, CMOV, FXSR, SSE, SSE2, HTT
            out[1] |= rn_cpu_count() << 16;                     // logical processors per package
        }
    }
    if (!rn_sse2) return;
    if (leaf == 0x80000000u) out[0] = 0x80000004u;
    if (leaf >= 0x80000002u && leaf <= 0x80000004u) memcpy(out, brand + 16 * (leaf - 0x80000002u), 16);
}

void rn_cpuid(Ctx *c, uint32_t *a, uint32_t *b, uint32_t *cc, uint32_t *d) {
    uint32_t r[4];
    (void)c;
    rn_cpu_ident(*a, r);
    *a = r[0]; *b = r[1]; *cc = r[2]; *d = r[3];
}
