// PhysXCore.dll 2.8.3 software cloth (APEX Clothing on High): the contact pass 0x10006190 (this = cloth, arg = float3 origin,
// thiscall ret 4), every particle against every shape of [this+0x215d0] (count [this+0x215f8], entry+8 = shape).
//
// The original calls 0x1001bf20 for each pair. That fetches the type, two poses and the local bounds through the shape, moves the
// particle into the shape's space and only then compares boxes; a pair that fails returns 0 and writes nothing (0x1001c1f7 ->
// 0x1001c1fb). Measured in free.1 (2026-12-25): 560-765 thousand calls/s, ~95 % return 0, and the shapes are the body under the
// garment, so no shape can be dropped for the whole cloth (0-8 of ~8,000 per 5 s).
// Here the per-shape filters, poses and bounds are read once per pass and the same box test (f64, f32 at the original's stores)
// runs inline; only pairs that pass it enter the lifted 0x1001bf20.
//   RN_CLOTH_FAST=0 lifted pass, 1 this one (default), 2 run both on the same state and compare the particles, 3 alternate (paired
//   timing). RN_CLOTH_STAT=1 logs counters every 5 s.
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "rt.h"
#include "host.h"
extern uint64_t rn_feel_now_ns(void);

#define MAXS 128
#define F(a) (*(float *)(c->mem + (uint32_t)(a)))
#define U(a) (*(uint32_t *)(c->mem + (uint32_t)(a)))
#define NO_HIT 0xbf800000u                              // -1.0, [0x1020052c]: the query's hit time before any hit

static _Atomic int mode_state = -1;
static int stat_on;
static __attribute__((cold, noinline)) int mode_init(void) {
    const char *e = getenv("RN_CLOTH_FAST"), *s = getenv("RN_CLOTH_STAT");
    stat_on = s && atoi(s);
    int m = e && *e ? atoi(e) : 1;
    atomic_store(&mode_state, m);
    return m;
}

#ifdef __EMSCRIPTEN__
__attribute__((used, visibility("default"), export_name("rn_cloth_mode")))
#endif
void rn_cloth_mode(int mode, int stat) { mode_init(); stat_on = stat; atomic_store(&mode_state, mode); }   // switch a running game
int rn_kernel_mode(int *stat) {                          // the same switch for the kernels of physx_cloth_solve.c and fast.c
    int m = atomic_load_explicit(&mode_state, memory_order_relaxed);
    if (m < 0) m = mode_init();
    *stat = stat_on;
    return m;
}

static _Atomic uint64_t n_pass[2], n_ns[2], n_pair, n_box, n_hit, n_cmp, n_skip, n_bad, t_log;
static __thread int busy;

static void stat_log(void) {
    uint64_t t = rn_feel_now_ns(), l = atomic_load(&t_log);
    if (t - l < 5000000000ull || !atomic_compare_exchange_strong(&t_log, &l, t)) return;
#define X(v) (unsigned long long)atomic_exchange(&v, 0)
    rn_log("cloth: %.2fs lifted %llu passes %llu us, fast %llu passes %llu us | pairs %llu past-box %llu hits %llu | compared %llu "
           "not-compared %llu MISMATCH %llu", l ? (t - l) / 1e9 : 0.0, X(n_pass[0]), X(n_ns[0]) / 1000, X(n_pass[1]), X(n_ns[1]) / 1000,
           X(n_pair), X(n_box), X(n_hit), X(n_cmp), X(n_skip), X(n_bad));
}

// thiscall through call_guest, which restores the registers afterwards.
static uint32_t call_ecx(Ctx *c, uint32_t fn, uint32_t self, int n, const uint32_t *a) {
    uint32_t ecx = c->r[ECX];
    c->r[ECX] = self;
    uint32_t v = call_guest(c, fn, n, a);
    c->r[ECX] = ecx;
    return v;
}

typedef struct { uint32_t O, never; float A[12], B[12], lo[3], hi[3]; } Shape;

#define INL static inline __attribute__((always_inline))
// 0x10002470: M^T * (x - t), pose = 3x3 at +0 and t at +0x24, f32 at the stores.
INL void to_local(const float *M, const float *x, float *o) {
    double a = (double)x[0] - M[9], b = (double)x[1] - M[10], d = (double)x[2] - M[11];
    o[0] = (float)((M[3] * b + M[6] * d) + M[0] * a);
    o[1] = (float)((M[1] * a + M[7] * d) + M[4] * b);
    o[2] = (float)((M[2] * a + M[8] * d) + M[5] * b);
}

// The caller's filters, 0x100062b0-0x10006351: they read the cloth and the shape, never the particle.
static int wanted(Ctx *c, uint32_t self, uint32_t groups, uint32_t O) {
    uint32_t mode = U(self + 0x48), fl = U(O + 0x160);
    if (mode == 2 && (call_ecx(c, 0x1002c370u, self + 0x42c84, 1, &O) & 0xff)) return 0;
    if (call_ecx(c, 0x10020bc0u, self + 0x42d00, 1, &O) & 0xff) return 0;
    uint32_t g = U(self + 0xc6) & 0xffff, h = U(O + 0x158) & 0xffff;
    if (g != 0xffff && h != 0xffff && !(U(groups + 4 * g + 0x25c) & (1u << (h & 31)))) return 0;
    if ((fl & 0x17) || (U(U(O + 0x38) + 0x78) & 1)) return 0;
    if ((mode == 1 && (fl & 0x10000)) || (mode == 2 && (fl & 0x80000))) return 0;
    return 1;
}

static void read_shape(Ctx *c, Shape *s, uint32_t O, int flag, uint32_t out) {
    static const float id[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    s->O = O;
    uint32_t type = call_ecx(c, U(U(O) + 4), O, 0, 0);
    s->never = type > 7;                                // 0x1001c208
    if (type == 0) { memcpy(s->A, id, 48); memcpy(s->B, id, 48); }
    else {
        uint32_t A = call_ecx(c, 0x10003ae0u, O, 0, 0);
        memcpy(s->A, c->mem + A, 48);
        uint32_t B = !flag && U(O + 0x138) ? call_ecx(c, 0x10003b60u, O, 0, 0) : A;
        memcpy(s->B, c->mem + B, 48);
    }
    for (int k = 0; k < 3; k++) { U(out + 4 * k) = 0x7f7fffffu; U(out + 12 + 4 * k) = 0xff7fffffu; }
    uint32_t sp = c->r[ESP];
    c->r[ESP] = out;
    call_ecx(c, U(U(O) + 0x214), O, 1, &out);
    c->r[ESP] = sp;
    memcpy(s->lo, c->mem + out, 12); memcpy(s->hi, c->mem + out + 12, 12);
}

// 0x1001c0b9-0x1001c1f7: the swept box, grown by both radii, against the local bounds. A NaN never rejects, as fcom + parity.
INL int box_miss(const Shape *s, const float *S) {
    float a[3], b[3];
    double r = S[7], q = S[6];
    to_local(s->B, S, a);
    to_local(s->A, S + 3, b);
    int miss = 0;
    for (int k = 0; k < 3; k++) {
        double l = a[k] < b[k] ? a[k] : b[k], h = b[k] > a[k] ? b[k] : a[k];
        miss |= (s->hi[k] < (float)((l - r) - q)) | ((float)((h + r) + q) < s->lo[k]);
    }
    int num = (a[0] - a[0]) + (a[1] - a[1]) + (a[2] - a[2]) + (b[0] - b[0]) + (b[1] - b[1]) + (b[2] - b[2]) == 0.0f;
    return miss & num;
}

#define QUERY 0x84
static void cloth_pass(Ctx *c, uint32_t self, uint32_t org) {
    uint32_t p = U(self + 0x21624), np = (U(self + 0x21628) - p) >> 7, sp = c->r[ESP];
    // q: the 0x48-byte query of 0x1001bf20, where the original's frame has it. It never writes the byte at +0x20 nor, before the
    // first hit, the normal at +0x30: 0x1001bf20 reads whatever the stack held, so the same address gives the same answer.
    uint32_t q = sp - QUERY, tmp = sp - 0x200;
    float *S = &F(q);
    Shape sh[MAXS];
    int ns = -1, flag = (U(self + 0x2161c) & 0xff) || (U(self + 0xb0) & 0x20000u);
    const uint32_t mode = U(self + 0x48), f1 = flag;
    uint64_t pairs = 0, box = 0, hits = 0;
    c->r[ESP] = sp - 0xa4;
    for (uint32_t i = 0; i < np; i++, p += 0x80) {
        if (U(p + 0x3c) & 0x403u) continue;
        if (ns < 0) {
            uint32_t arr = U(self + 0x215d0), n = U(self + 0x215f8), groups = U(U(self + 0x21620) + 4);
            ns = 0;
            for (uint32_t k = 0; k < n; k++) {
                uint32_t O = U(U(arr + 4 * k) + 8);
                if (wanted(c, self, groups, O)) read_shape(c, &sh[ns++], O, flag, tmp);
            }
        }
        const float ox = F(org), oy = F(org + 4), oz = F(org + 8), r = F(self + 0x21528);
        S[0] = F(p) - ox; S[1] = F(p + 4) - oy; S[2] = F(p + 8) - oz;
        S[3] = F(p + 0x20) - ox; S[4] = F(p + 0x24) - oy; S[5] = F(p + 0x28) - oz;
        S[6] = S[7] = r;
        S[9] = S[10] = S[11] = 0;                       // S[12..14], the normal, carries over as in the original
        U(q + 0x3c) = NO_HIT; U(q + 0x40) = 0; U(q + 0x44) = 0;
        for (int k = 0; k < ns; k++) {
            if (sh[k].never || box_miss(&sh[k], S)) continue;
            uint32_t a[3] = {sh[k].O, q, f1};
            hits += call_guest_cdecl(c, 0x1001bf20u, 3, a) & 0xff;
            box++;
        }
        pairs += ns;
        float t = S[15];
        uint32_t fl = U(p + 0x3c);
        if (t == -1.0f) {                               // nothing touched it
            if (fl & 4) { U(p + 0x3c) = fl & ~5u; U(p + 0x58) = 0; }
            continue;
        }
        uint32_t sf = U(q + 0x44);
        if ((mode == 1 && (sf & 0x8000)) || (mode == 2 && (sf & 0x40000))) {
            if (!(fl & 0x400)) {
                call_ecx(c, 0x1001e140u, self + 0x42ee4, 1, &i);
                call_ecx(c, 0x10016cd0u, self + 0x42ddc, 1, &i);
            }
            U(p + 0x3c) |= 0x400;
            continue;
        }
        U(p + 0x3c) = fl |= 4;
        if (t <= 1.0f) {
            U(p + 0x58) = U(q + 0x40);
            F(p + 0x4c) = S[12]; F(p + 0x50) = S[13]; F(p + 0x54) = S[14];
            F(p + 0x1c) = (float)((((double)oz + S[11]) * S[14] + ((double)oy + S[10]) * S[13]) + ((double)ox + S[9]) * S[12]);
            F(p + 0x30) = 0;
            F(p + 0x34) = t == 1.0f ? 1.0f : 0.0f;
            F(p + 0x38) = t == 1.0f ? 0.0f : 1.0f;
        } else if (mode != 2) {
            U(p + 0x3c) = fl | 1;
            U(p + 0x58) = U(q + 0x40);
            uint32_t A = call_ecx(c, 0x10003ae0u, U(q + 0x40), 0, 0);
            float M[12], x[3] = {ox + S[9], oy + S[10], oz + S[11]};
            memcpy(M, c->mem + A, 48);
            to_local(M, x, &F(p + 0x30));
        }
    }
    c->r[ESP] = sp;
    c->mem[self + 0x2161c] = 0;
    if (stat_on) { atomic_fetch_add(&n_pair, pairs); atomic_fetch_add(&n_box, box); atomic_fetch_add(&n_hit, hits); }
}

static void lifted(Ctx *c, uint32_t self, uint32_t org) {
    busy = 1;
    call_ecx(c, 0x10006190u, self, 1, &org);
    busy = 0;
}

#define STACK 0x1000
// Two runs on the same particles, compared; the last one stays. order 2 lifted then fast, 4 lifted twice (the control), 5 fast then
// lifted. The original's first run on a state is not its second: with nothing but lifted code, ~0.03 % of the particles touch a
// capsule only the second time (2026-12-25; the cloth, the shapes and the stack were ruled out as the cause). So one lifted run
// goes first and both compared runs start after it.
static void both(Ctx *c, uint32_t self, uint32_t org, int order) {
    uint32_t p = U(self + 0x21624), len = U(self + 0x21628) - p, arr = U(self + 0x215d0), n = U(self + 0x215f8);
    for (uint32_t k = 0; k < n; k++)
        if (U(U(U(arr + 4 * k) + 8) + 0x160) & 0x48000u) { atomic_fetch_add(&n_skip, 1); cloth_pass(c, self, org); return; }  // may grow lists
    static __thread uint8_t stale[STACK];               // the runs find the same leftovers below their frame (a lifted call's
    uint8_t f0 = c->mem[self + 0x2161c], *b = malloc(2 * (size_t)len);                       // starts 8 bytes lower: argument, return)
    memcpy(b, c->mem + p, len);
    memcpy(stale, c->mem + c->r[ESP] - 8 - STACK, STACK);
    for (int run = 0; run < 3; run++) {
        int fast = run && (order == 2 ? run == 2 : order == 5 ? run == 1 : 0);
        memcpy(c->mem + p, b, len);
        c->mem[self + 0x2161c] = f0;
        memcpy(c->mem + c->r[ESP] - (fast ? 0 : 8) - STACK, stale, STACK);
        if (fast) cloth_pass(c, self, org); else lifted(c, self, org);
        if (run == 1) memcpy(b + len, c->mem + p, len);
    }
    atomic_fetch_add(&n_cmp, len >> 7);
    for (uint32_t k = 0; k < len; k += 0x80) {
        if (!memcmp(b + len + k, c->mem + p + k, 0x80)) continue;
        static _Atomic int said;
        atomic_fetch_add(&n_bad, 1);
        if (said++ < 6)
            for (int w = 0; w < 32; w++) {
                uint32_t x, y; memcpy(&x, b + len + k + 4 * w, 4); y = U(p + k + 4 * w);
                if (x != y) rn_log("cloth mismatch: order %d particle %u +%02x %08x then %08x", order, k >> 7, 4 * w, x, y);
            }
    }
    free(b);
}

int rn_cloth_pass(Ctx *c) {
    int mode = atomic_load_explicit(&mode_state, memory_order_relaxed);
    if (mode < 0) mode = mode_init();
    if (busy || (!mode && !stat_on)) return 0;
    uint32_t sp = c->r[ESP], self = c->r[ECX], org = U(sp + 4);
    if ((c->fcw & 0xc00u) || !(c->fcw & 0x300u) || U(self + 0x215f8) > MAXS) return 0;   // f64 arithmetic only (live: fcw 033f)
    static __thread uint32_t turn;
    int fast = mode == 3 ? turn++ & 1 : mode;
    uint64_t t0 = stat_on ? rn_feel_now_ns() : 0;
    if (fast == 2 || fast == 4 || fast == 5) both(c, self, org, fast); else if (fast) cloth_pass(c, self, org); else lifted(c, self, org);
    if (stat_on) {
        atomic_fetch_add(&n_ns[!!fast], rn_feel_now_ns() - t0); atomic_fetch_add(&n_pass[!!fast], 1);
        stat_log();
    }
    c->ret = U(sp);
    c->r[ESP] = sp + 8;
    return 1;
}
