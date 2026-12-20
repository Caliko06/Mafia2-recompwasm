// Host side of the hybrid link test (x2w/hybrid.py): the pieces of host/dispatch.c and host/cpu.c that C-lifted
// fallback functions and the direct object (x2w_obj.py) reach, plus a dispatcher over the functions of the test set.
// A call to any other address leaves the run as an exit (thrown to JS), where Unicorn stops too.
#include <emscripten.h>
#include <stddef.h>
#include "rt.h"

// x2w_obj.py's Ctx offsets (OFF) must be these.
_Static_assert(offsetof(Ctx, r) == 0 && offsetof(Ctx, ret) == 40 && offsetof(Ctx, fs) == 56 && offsetof(Ctx, fcw) == 92 &&
               offsetof(Ctx, ftop) == 100 && offsetof(Ctx, ftag) == 104 && offsetof(Ctx, st) == 112 &&
               offsetof(Ctx, xmm) == 256, "Ctx layout differs from x2w_obj.OFF");

EM_JS(void, x2w_exit, (uint32_t t), { throw { x2wExit: t >>> 0 }; });

extern const uint32_t x2w_n;
extern const RnCallSlot x2w_tab[];       // sorted by address: every function of the set, direct wrappers and C fallbacks

_Thread_local uint32_t rn_mxcsr = 0x1f80u;
RnCallSlot rn_call_cache[1 << 16];
int rn_call_dbg = 1;                     // every lifted indirect call takes rn_call_slow
uint64_t x2w_calls_c2d, x2w_calls_dyn;

void rn_call(Ctx *c, uint32_t t) {
    uint32_t lo = 0, hi = x2w_n;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (x2w_tab[mid].addr < t) lo = mid + 1; else hi = mid;
    }
    if (lo < x2w_n && x2w_tab[lo].addr == t) { x2w_calls_dyn++; x2w_tab[lo].fn(c); return; }
    x2w_exit(t);
}
void rn_call_slow(Ctx *c, uint32_t t) { rn_call(c, t); }
void rn_ret_slow(Ctx *c, uint32_t at) { (void)at; x2w_exit(c->ret); }   // a callee returned elsewhere: x86 jumps there
uint64_t rn_rdtsc(Ctx *c) { (void)c; return 0x123456789abcull; }
void rn_spin(void) {}
void rn_cpuid(Ctx *c, uint32_t *a, uint32_t *b, uint32_t *cc, uint32_t *d) { (void)c; *a = *b = *cc = *d = 0; }
void rn_probe(Ctx *c, uint32_t e) { (void)c; (void)e; }
double x2w_exp2m1(double v) { return exp2(v) - 1.0; }
uint32_t x2w_mxcsr_get(void) { return rn_mxcsr; }
void x2w_mxcsr_set(uint32_t v) { rn_mxcsr = v; }

static Ctx ctx;
EMSCRIPTEN_KEEPALIVE Ctx *harness_ctx(void) { rn_mxcsr = 0x1f80u; return &ctx; }
