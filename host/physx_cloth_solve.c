// PhysXCore.dll 2.8.3 software cloth kernels (APEX Clothing), bit for bit the lifted originals: f64 between the same f32 stores.
//   0x10005230  constraint solver, one Gauss-Seidel pass: stretch with tearing, bend spring, bend height, dihedral angle
//               (REA+Ghidra ev_1c04257b3dea, asm ev_b505d91d5b33; zword leaves it unresolved)
//   0x10011b50  self-collision: three shifted hash grids of 256 cells, every pair of a cell (ev_91a8ce9071c1, asm ev_7c7ce82d4a2b)
//   0x1000b8a0  friction of the particles that touch a body (asm read with tools/dis.py): the original asks 0x10008f50 for the body's
//               velocity at every particle, five virtual calls and three matrix products each time; here a body's pose is made once
// pow() 0x101e1770 and the vector resize 0x1000db90 stay the guest's own code. Proof on the linked wasm and on the original x86
// bytes: tools/recomp/shipped_kernel_test.mjs, tools/recomp/test_cloth_unicorn.py; on live play: RN_CLOTH_FAST=2 (end of this file).
#include <stdatomic.h>
#include <stdlib.h>
#include "rt.h"
#include "host.h"
#include "kernel_hook.h"
extern uint64_t rn_feel_now_ns(void);
static double cloth_pow_guest(Ctx *c, double base, double exp);
#define CLOTH_POW(ctx, base, exp) cloth_pow_guest((ctx), (base), (exp))

typedef struct { float x, y, z; } V;
typedef struct { uint8_t pad[0x20]; V p; float w; uint8_t pad2[0xc]; uint32_t fl; uint8_t pad3[0x18]; uint32_t u58; uint8_t pad4[0x24]; } Part;   // 128 bytes
typedef struct { int32_t i0, i1, i2, i3, i4, i5; uint32_t fl; uint32_t pad; float rest, rest2, rest3; uint32_t pad2[5]; } Con;  // 64 bytes
#define CL_G(T, a) (*(T *)(uintptr_t)((uintptr_t)(const uint8_t *)(m) + (uint32_t)(a)))
// Internal arrays/vectors live at guest addresses: add the memory base for native runs (0 under the wasm guard).
#define CL_PTR(T, a) ((T *)(uintptr_t)((uintptr_t)(m) + (uint32_t)CL_G(uint32_t, (a))))
_Static_assert(sizeof(Part) == 128 && sizeof(Con) == 64, "cloth layout");

static inline float wof(const Part *p) { return p->fl & 0x802u ? 0.0f : p->w; }
static inline V add(V a, V b) { return (V){(float)((double)a.x + b.x), (float)((double)a.y + b.y), (float)((double)a.z + b.z)}; }
static inline V sub(V a, V b) { return (V){(float)((double)a.x - b.x), (float)((double)a.y - b.y), (float)((double)a.z - b.z)}; }
static inline V cross(V a, V b) { return (V){(float)((double)a.y * b.z - (double)a.z * b.y), (float)((double)a.z * b.x - (double)a.x * b.z), (float)((double)a.x * b.y - (double)a.y * b.x)}; }
static inline double norm(V *v) {
    double l = __builtin_sqrt(((double)v->y * v->y + (double)v->x * v->x) + (double)v->z * v->z);
    if (l != 0) { double i = 1.0 / l; v->x = (float)(v->x * i); v->y = (float)(i * v->y); v->z = (float)(v->z * i); }
    return l;
}

// ---- 0x10005230 -------------------------------------------------------------------------------------------------
// Clean-source rewrite of the x87 constraint solver ("EXACT" double intermediates, f32 only at the stores).
#define R double
#define SQRT __builtin_sqrt
#define FROZEN 0x802u
#define EPS 1.1920928955078125e-07f
#define AX(v, s, w, i, k) ((((R)(v) * (w)) * (i)) * (k))

static void solve_stiffness(Ctx *ctx, uint8_t *m, uint32_t o, float *ks, float *kb) {
    uint32_t it = CL_G(uint32_t, o + 0x80);
    double e = it ? 1.0 / (double)it : 1.0;
    *ks = 1.0 - CLOTH_POW(ctx, 1.0 - (double)CL_G(float, o + 0x4c), e);
    *kb = 1.0 - CLOTH_POW(ctx, 1.0 - (double)CL_G(float, o + 0x50), (float)e);
}

#include "cloth_levels.inc"

static void cloth_solve_core(Ctx *ctx, uint8_t *m, uint32_t o) {    // the original's order, one by one
#define OBJ_P(o) CL_PTR(Part, (o) + 0x21624)
    float ks, kb;
    solve_stiffness(ctx, m, o, &ks, &kb);
    Con *c = CL_PTR(Con, o + 0x21698), *ce = CL_PTR(Con, o + 0x2169c);
    Part *P = OBJ_P(o);
    const uint32_t b0 = CL_G(uint8_t, o + 0xb0), mode = CL_G(uint32_t, o + 0xd8);
    const float tear = CL_G(float, o + 0x7c);
    for (; c != ce; c++) {
        const uint32_t cf = c->fl;
        if ((cf & 7) == 7) continue;
        Part *a = P + c->i0, *b = P + c->i1;
        float wa = wof(a), wb = wof(b), wu = wb, wv = wa;
        if (!(cf & 1)) {
            R sum = (R)wb + wa;
            if (sum != 0) {
                R inv = 1 / sum;
                float dx = (R)b->p.x - a->p.x, dy = (R)b->p.y - a->p.y, dz = (R)b->p.z - a->p.z;
                // x and y enter the sum of squares before their store rounds them, z after
                R x = (R)b->p.x - a->p.x, y = (R)b->p.y - a->p.y;
                R l = SQRT((y * y + x * x) + (R)dz * dz), nx = 0, ny = 0, nz = 0;
                if (l != 0) { R il = 1 / l; nx = dx * il; ny = dy * il; nz = il * dz; }
                float l32 = l;
                R d = l - c->rest; if (__builtin_fabs(d) < EPS) d = 0;
                R s = d * ks;
                V t = {nx * wa, ny * wa, nz * wa};
                t = (V){t.x * inv, t.y * inv, t.z * inv};
                t = (V){t.x * s, t.y * s, t.z * s};
                a->p = add(a->p, t);
                b->p.x = b->p.x - AX(nx, , wb, inv, s); b->p.y = b->p.y - AX(ny, , wb, inv, s); b->p.z = b->p.z - AX(nz, , wb, inv, s);
                int ta = (a->fl & 1) && (a->fl & 0x100), tb = (b->fl & 1) && (b->fl & 0x100);
                if (__builtin_expect(ta || tb, 0) && (R)tear * c->rest < l32) {
                    if (ta) { a->fl &= 0xfffffefc; a->u58 = 0; }
                    if (tb) { b->fl &= 0xfffffefc; b->u58 = 0; }
                }
                wu = wa; wv = wb;
            }
        }
        if (c->i4 >= 0) {                      // bending as a spring between the two far vertices
            if (cf & 2) continue;
            a = P + c->i4; b = P + c->i5; wa = wof(a); wb = wof(b);
            R sum = (R)wa + wb; if (sum == 0) continue;
            float inv = 1 / sum;
            V n = sub(b->p, a->p); R l = norm(&n), d = l - c->rest;
            if (__builtin_fabs(d) < EPS) d = 0;
            R s = d * ks;
            a->p.x = AX(n.x, , wa, inv, s) + a->p.x; a->p.y = AX(n.y, , wa, inv, s) + a->p.y; a->p.z = AX(n.z, , wa, inv, s) + a->p.z;
            b->p.x = b->p.x - AX(n.x, , wb, inv, s); b->p.y = b->p.y - AX(n.y, , wb, inv, s); b->p.z = b->p.z - AX(n.z, , wb, inv, s);
            continue;
        }
        if (!(b0 & 0x40) || c->i3 < 0 || (cf & 4)) continue;
        Part *q = P + c->i2, *r = P + c->i3;
        if ((a->fl | b->fl | q->fl | r->fl) & 0x200) continue;
        float w2 = wof(q), w3 = wof(r);
        if (!(mode == 1 && (b0 & 0x80))) {
            R sum = (R)w3 + w2;
            if (sum != 0) {
                float inv = 1 / sum; V n = sub(r->p, q->p); R l = norm(&n), d = l - c->rest2;
                if (__builtin_fabs(d) < EPS) d = 0;
                R s = d * kb; float s32 = s;
                q->p = add((V){AX(n.x, , w2, inv, s), AX(n.y, , w2, inv, s), AX(n.z, , w2, inv, s)}, q->p);
                r->p = sub(r->p, (V){AX(n.x, , w3, inv, s32), AX(n.y, , w3, inv, s32), AX(n.z, , w3, inv, s32)});
                wu = wb; wv = wa;
            }
            if (!(b0 & 0x80)) continue;
        }
        R sum = (((R)w3 + w2) + wu) + wv;
        if (sum == 0) continue;
        float inv = 1 / sum;
        if (mode == 0) {                       // pull the two diagonals' midpoints together
            V m = sub(sub(add(b->p, a->p), q->p), r->p); R x = (R)m.x * 0.5f, y = (R)m.y * 0.5f, z = (R)m.z * 0.5f;
            R l = SQRT((x * x + z * z) + y * y); if (l == 0) continue;
            R k = ((l - c->rest3) / l) * kb; x *= k; y *= k; z *= k;
            V v = {x, y, z};
            a->p = sub(a->p, (V){(x * wa) * inv, (y * wa) * inv, (z * wa) * inv});
            b->p = sub(b->p, (V){((R)v.x * wb) * inv, ((R)v.y * wb) * inv, ((R)v.z * wb) * inv});
            q->p = add(q->p, (V){((R)v.x * w2) * inv, ((R)v.y * w2) * inv, ((R)v.z * w2) * inv});
            r->p = add(r->p, (V){((R)v.x * w3) * inv, ((R)v.y * w3) * inv, ((R)v.z * w3) * inv});
        } else if (mode == 1) {                // dihedral angle constraint (Mueller 2006, eq. 25-29)
            V A = sub(b->p, a->p), B = sub(q->p, a->p), C = sub(r->p, a->p), N1 = cross(A, B);
            R l1 = norm(&N1); if (9.999999974752427e-07f > l1) continue; float i1 = 1 / l1;
            V N2 = cross(A, C); R l2 = norm(&N2); if (9.999999974752427e-07f > l2) continue; float i2 = 1 / l2;
            float D = ((R)N2.x * N1.x + (R)N1.y * N2.y) + (R)N1.z * N2.z; D = D > 1 ? 1 : -1.f > D ? -1 : D;
            float d2 = (R)D * D;
#define MIX(T, U, il) ({ V t_ = (T), u_ = (U); u_ = (V){(R)u_.x * D, (R)u_.y * D, (R)u_.z * D}; (V){((R)t_.x + u_.x) * (il), ((R)t_.y + u_.y) * (il), ((R)t_.z + u_.z) * (il)}; })
            V Q = MIX(cross(A, N2), cross(N1, A), i1), S = MIX(cross(A, N1), cross(N2, A), i2), X = MIX(cross(C, N1), cross(N2, C), i2);
            V T8 = cross(B, N2), Y = cross(N1, B); Y = (V){(R)Y.x * D, (R)Y.y * D, (R)Y.z * D};
            R mi = -(R)i1, gx = ((R)T8.x + Y.x) * mi - X.x, gy = ((R)T8.y + Y.y) * mi - X.y, gz = ((R)T8.z + Y.z) * mi - X.z;
            V G1 = {gx, gy, gz}; float hy = -gy - Q.y, hz = -gz - Q.z;
            V G0 = {(-gx - Q.x) - S.x, (R)hy - S.y, (R)hz - S.z};
#define SQ(v) ((R)(v) * (v))
            R ss = SQ(Q.x) + SQ(S.x); ss += SQ(G0.z); ss += SQ(G0.y); ss += gz * gz; ss += gy * gy; ss += SQ(S.z); ss += SQ(S.y);
            ss += SQ(Q.z); ss += SQ(Q.y); ss += SQ(G0.x); ss += gx * gx;
            if (9.999999974752427e-07f > ss) continue;
            R si = SQRT(1 - (R)d2), po = ((((0.0303819440305233f * (R)d2) * d2 + 0.0446428582072258f) * d2 + 0.07500000298023224f) * d2 + 0.1666666716337204f) * d2;
            R ang = (1.5707963705062866f - (1 + po) * D) - c->rest3;
            R k = ((si * (ang / ss)) * inv) * kb; float k32 = k;
            a->p = sub(a->p, (V){(G0.x * k) * wa, (G0.y * k) * wa, (G0.z * k) * wa});
            b->p = sub(b->p, (V){((R)G1.x * k32) * wb, ((R)G1.y * k32) * wb, ((R)G1.z * k32) * wb});
            q->p = sub(q->p, (V){((R)Q.x * k32) * w2, ((R)Q.y * k32) * w2, ((R)Q.z * k32) * w2});
            r->p = sub(r->p, (V){((R)S.x * k32) * w3, ((R)S.y * k32) * w3, ((R)S.z * k32) * w3});
        }
    }
}
#undef OBJ_P

// ---- 0x10011b50 -------------------------------------------------------------------------------------------------
typedef struct { uint32_t i; V v, p, r; float w; uint16_t fl, pad; } Cell;     // 48 bytes
typedef struct { V p; float p3; V v; float v3; uint8_t pad0[0xc]; float w; uint8_t pad[0xc]; uint32_t fl; uint8_t pad2[0x30]; V rest; float r3; } PP;   // 128 bytes
_Static_assert(sizeof(Cell) == 48 && sizeof(PP) == 128, "cloth cell layout");
static inline int32_t ifloor(double v) { v = __builtin_floor(v); return v >= -2147483648.0 && v < 2147483648.0 ? (int32_t)v : (int32_t)0x80000000; }

static inline int hash(int md, V p, float cs, float inv, float T) {
    double ox = md == 0 ? 0 : md == 1 ? (double)T : (double)T * -2.0f; float o = (float)ox;
    int32_t x = ifloor(((double)p.x - ox) * inv), y = ifloor(((double)p.y - o) * inv), z = ifloor(((double)p.z - o) * inv);
    if (md) {
        double rx = p.x - (double)x * cs, ry = p.y - (double)y * cs, rz = p.z - (double)z * cs;
        if (md == 1) { double l = cs - ((double)T + T); if (rx < l && ry < l && l > rz) return -1; }
        else { double l = (double)T * 4.0f; if (l < rx || ry > l || rz > l) return -1; }
    }
    return (((uint32_t)y * 75) ^ ((uint32_t)z * 25) ^ ((uint32_t)x * -9u)) & 0xff;
}

static void cloth_resize_guest(Ctx *c, uint32_t o, uint32_t n) {
    uint32_t r0[8], saved_ret = c->ret;
    __builtin_memcpy(r0, c->r, sizeof r0);
    uint32_t sp = c->r[ESP];
    uint32_t dflt = sp - 0x800u;                    // scratch 48-byte default Cell; all grown cells are overwritten
    __builtin_memset(c->mem + dflt, 0, 48);
    c->r[ECX] = o + 0x42cecu;
    uint32_t args[2] = {n, dflt};
    call_guest(c, 0x1000db90u, 2, args);
    __builtin_memcpy(c->r, r0, sizeof r0);
    c->ret = saved_ret;
}
#define CLOTH_RESIZE(ctx, m, o, n) cloth_resize_guest((ctx), (o), (n))

// Folded cloth spends its time on pairs of one bucket that are too far apart to touch. Four at a time in f32, with a limit widened by
// more than the rounding of the coordinates: a pair is skipped only when the exact test below would skip it, in the same order.
// NaN and infinity go to the exact test.
typedef struct { float *x, *y, *z; float cx, cy, cz, lim; } near_t;
#ifdef __wasm_simd128__
static void near_put(near_t *n, Cell *C, Cell *d, float dt) {
    uint32_t j = (uint32_t)(d - C); int off = d->fl & 0x400;
    n->x[j] = off ? __builtin_inff() : (float)((R)d->v.x * dt + d->p.x); n->y[j] = (R)d->v.y * dt + d->p.y; n->z[j] = (R)d->v.z * dt + d->p.z;
}
static void near_open(near_t *n, Cell *C, uint32_t cells, float dt) {
    static __thread float *buf; static __thread uint32_t cap;
    if (cells + 4 > cap) { free(buf); cap = cells + 256; buf = malloc(12 * (size_t)cap); }
    n->x = buf; n->y = buf + cap; n->z = buf + 2 * cap;
    for (uint32_t j = 0; j < cells; j++) near_put(n, C, C + j, dt);
    for (uint32_t j = cells; j < cells + 4; j++) n->x[j] = n->y[j] = n->z[j] = 0;
}
static inline void near_from(near_t *n, const Cell *c, float dt, float T) {
    n->cx = (R)c->v.x * dt + c->p.x; n->cy = (R)c->v.y * dt + c->p.y; n->cz = (R)c->v.z * dt + c->p.z;
    double m = __builtin_fabs(n->cx) + __builtin_fabs(n->cy) + __builtin_fabs(n->cz), l = __builtin_fabs(T) + m * 0x1p-22 + 1e-18;
    n->lim = (float)(l * l * 1.00001);
}
static inline Cell *near_next(const near_t *n, Cell *C, Cell *d, Cell *end) {
    const v128_t cx = wasm_f32x4_splat(n->cx), cy = wasm_f32x4_splat(n->cy), cz = wasm_f32x4_splat(n->cz), lim = wasm_f32x4_splat(n->lim);
    for (; d < end; d += 4) {
        uint32_t j = (uint32_t)(d - C);
        v128_t x = wasm_f32x4_sub(wasm_v128_load(n->x + j), cx), y = wasm_f32x4_sub(wasm_v128_load(n->y + j), cy), z = wasm_f32x4_sub(wasm_v128_load(n->z + j), cz);
        v128_t dd = wasm_f32x4_add(wasm_f32x4_add(wasm_f32x4_mul(x, x), wasm_f32x4_mul(y, y)), wasm_f32x4_mul(z, z));
        uint32_t near = ~wasm_i32x4_bitmask(wasm_f32x4_ge(dd, lim)) & 15u;
        if (near) { d += __builtin_ctz(near); return d < end ? d : end; }
    }
    return end;
}
#else
static void near_put(near_t *n, Cell *C, Cell *d, float dt) { }
static void near_open(near_t *n, Cell *C, uint32_t cells, float dt) { }
static inline void near_from(near_t *n, const Cell *c, float dt, float T) { }
static inline Cell *near_next(const near_t *n, Cell *C, Cell *d, Cell *end) { return d; }
#endif

static void cloth_selfc_core(Ctx *ctx, uint8_t *m, uint32_t o, float dt) {
#define OBJ_P(o) CL_PTR(PP, (o) + 0x21624)
#define OBJ_PE(o) CL_PTR(PP, (o) + 0x21628)
    const float T = CL_G(float, o + 0x2152c); if (T == 0 || dt == 0) return;
    const float T2 = (R)T * T, invdt = 1 / (R)dt, cs = (R)T * 10.0f, inv = 1 / ((R)T * 10.0f), damp = CL_G(float, o + 0x64);
    struct { uint32_t n, s; } h[256];
    PP *P = (PP *)OBJ_P(o); const uint32_t np = (PP *)OBJ_PE(o) - P;
    CLOTH_RESIZE(ctx, m, o, np);
    for (int md = 0; md < 3; md++) {
        for (int i = 0; i < 256; i++) h[i].n = 0;
#define PRED(q) ((V){(R)(q)->v.x * dt + (q)->p.x, (R)(q)->v.y * dt + (q)->p.y, (R)(q)->v.z * dt + (q)->p.z})
        for (uint32_t i = 0; i < np; i++) { int k = hash(md, PRED(P + i), cs, inv, T); if (k >= 0) h[k].n++; }
        uint32_t sum = 0;
        for (int i = 0; i < 256; i++) { h[i].s = sum; sum += h[i].n; h[i].n = 0; }
        CLOTH_RESIZE(ctx, m, o, sum);
        Cell *C = CL_PTR(Cell, o + 0x42cec);
        for (uint32_t i = 0; i < np; i++) {
            PP *q = P + i; int k = hash(md, PRED(q), cs, inv, T); if (k < 0) continue;
            Cell *c = C + h[k].s + h[k].n++;
            c->i = i; c->v = q->v; c->p = q->p; c->r = q->rest; c->w = q->fl & 2 ? 0 : q->w; c->fl = q->fl;
        }
        near_t nr; near_open(&nr, C, sum, dt);
        for (int k = 0; k < 256; k++) {
            Cell *c = C + h[k].s, *end = c + h[k].n;
            for (; c < end; c++) {
                if (c->fl & 0x400) continue;
                near_from(&nr, c, dt, T);
                for (Cell *d = c + 1; (d = near_next(&nr, C, d, end)) < end; d++) {
                    if (d->fl & 0x400) continue;
                    R ax = (R)c->r.x - d->r.x, ay = (R)c->r.y - d->r.y, az = (R)c->r.z - d->r.z;
                    if ((ax * ax + az * az) + ay * ay <= T2) continue;
                    V pj = PRED(d);
                    R x = pj.x - ((R)c->v.x * dt + c->p.x), y = pj.y - ((R)c->v.y * dt + c->p.y), z = pj.z - ((R)c->v.z * dt + c->p.z);
                    R dd = (x * x + z * z) + y * y;
                    if (dd >= T2) continue;
                    R sw = (R)d->w + c->w; if (sw == 0) continue;
                    float iw = 1 / sw, z32 = z; R l = SQRT(dd); if (l == 0) continue;
                    R s = (((l - T) / l) * iw) * invdt, wi = c->w, wj = d->w; x *= s; y *= s; z = s * z32;
                    float ty = y * wi, tz = z * wi;
                    c->v.x = x * wi + c->v.x; c->v.y = (R)c->v.y + ty; c->v.z = (R)tz + c->v.z;
                    d->v.x = d->v.x - x * wj; d->v.y = d->v.y - y * wj; d->v.z = d->v.z - z * wj;
                    R kx = (R)d->v.x - c->v.x, ky = (R)d->v.y - c->v.y, kz = (R)d->v.z - c->v.z, kk = ((R)damp * iw) * 0.5f;
                    kx *= kk; ky *= kk; kz *= kk; ty = ky * wi;
                    c->v.x = kx * wi + c->v.x; c->v.y = (R)c->v.y + ty; c->v.z = kz * wi + c->v.z;
                    d->v.x = d->v.x - kx * wj; d->v.y = d->v.y - ky * wj; d->v.z = d->v.z - wj * kz;
                    near_put(&nr, C, d, dt); near_from(&nr, c, dt, T);
                }
            }
        }
        Cell *ce = CL_PTR(Cell, o + 0x42cf0);
        for (; C != ce; C++) P[C->i].v = C->v;
    }
}
#undef OBJ_P
#undef OBJ_PE

static double cloth_pow_guest(Ctx *c, double base, double exp) {
    uint32_t r0[8], ret0 = c->ret, ftop0 = c->ftop, ftag0 = c->ftag, fsw0 = c->fsw;
    __builtin_memcpy(r0, c->r, sizeof r0);
    fpush(c, base); fpush(c, exp);    // 0x10005230 passes ST0=exp, ST1=base to 0x101e1770
    call_guest(c, 0x101e1770u, 0, 0);
    double res = *fr(c, 0);
    fpop(c);
    __builtin_memcpy(c->r, r0, sizeof r0);
    c->ret = ret0; c->ftop = ftop0; c->ftag = ftag0; c->fsw = fsw0;
    return res;
}

// ---- 0x1000b8a0 -------------------------------------------------------------------------------------------------
typedef struct { uint32_t actor; float v[3], w[3], com[3]; } Mover;    // 0x10008f50 without the point: velocity, spin, centre of mass

static uint32_t thiscall(Ctx *c, uint32_t fn, uint32_t self, int n, const uint32_t *a) { c->r[ECX] = self; return call_guest(c, fn, n, a); }

static void mover_read(Ctx *c, uint8_t *m, uint32_t actor, Mover *b) {
    static const float id[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    uint32_t sp = c->r[ESP], ecx = c->r[ECX], S = (sp - 0x400u) & ~15u, tmp = S + 0x10, M1 = S + 0x40, M2 = S + 0x80, M3 = S + 0xc0, vt = CL_G(uint32_t, actor), q;
    c->r[ESP] = S;                                       // scratch above the callees' stack, below the caller's
    __builtin_memcpy(m + M1, id, 48); __builtin_memcpy(m + M2, id, 48);
    q = thiscall(c, CL_G(uint32_t, vt + 8), actor, 1, &tmp); thiscall(c, 0x10001de0u, M1, 1, &q);        // rotation from a quaternion
    q = thiscall(c, CL_G(uint32_t, vt + 4), actor, 1, &tmp); __builtin_memmove(m + M1 + 0x24, m + q, 12);
    q = thiscall(c, CL_G(uint32_t, vt + 0x4c), actor, 1, &tmp); __builtin_memmove(m + M2 + 0x24, m + q, 12);
    q = thiscall(c, CL_G(uint32_t, vt + 0x50), actor, 1, &tmp); thiscall(c, 0x10001de0u, M2, 1, &q);
    thiscall(c, 0x100024e0u, M3, 2, (uint32_t[]){M1, M2});
    c->r[ESP] = sp; c->r[ECX] = ecx;
    b->actor = actor;
    __builtin_memcpy(b->v, m + actor + 0x104, 24);
    __builtin_memcpy(b->com, m + M3 + 0x24, 12);
}

static void cloth_friction_core(Ctx *c, uint8_t *m, uint32_t o) {
    typedef struct { V p; float p0; float v[3]; uint8_t p1[0x10]; float w; uint8_t p2[0xc]; uint32_t fl; float imp[3], n[3]; uint32_t shape; uint8_t p3[0x24]; } FP;
    _Static_assert(sizeof(FP) == 128 && __builtin_offsetof(FP, w) == 0x2c && __builtin_offsetof(FP, imp) == 0x40 && __builtin_offsetof(FP, shape) == 0x58, "friction layout");
    const float mu = CL_G(float, o + 0x64);
    if (mu == 0) return;
    static const Mover still = {0};
    Mover seen[8]; uint32_t have = 0, turn = 0;
    FP *P = CL_PTR(FP, o + 0x21624), *e = P + ((CL_G(uint32_t, o + 0x21628) - CL_G(uint32_t, o + 0x21624)) >> 7);
    for (; P < e; P++) {
        if ((P->fl & 0x405) != 4 || !P->shape) continue;
        const uint32_t actor = CL_G(uint32_t, P->shape + 0x138);
        const Mover *b = actor ? 0 : &still;
        float V0 = 0, V1 = 0, V2 = 0;
        for (uint32_t k = 0; k < have && !b; k++) if (seen[k].actor == actor) b = seen + k;
        if (!b) {
            uint32_t k = have < 8 ? have++ : turn++ & 7;
            mover_read(c, m, actor, seen + k);
            if (c->halt) return;
            b = seen + k;
        }
        if (actor) {
            double d0 = (double)P->p.x - b->com[0], d1 = (double)P->p.y - b->com[1], d2 = (double)P->p.z - b->com[2];
            double w0 = b->w[0], w1 = b->w[1], w2 = b->w[2];
            V0 = (d2 * w1 - d1 * w2) + b->v[0]; V1 = (d0 * w2 - d2 * w0) + b->v[1]; V2 = (d1 * w0 - d0 * w1) + b->v[2];
        }
        // slip = velocity against the body without its normal part; it shrinks by mu, and a normal part pointing inwards is dropped
        double r0 = (double)P->v[0] - V0, r1 = (double)P->v[1] - V1, r2 = (double)P->v[2] - V2, n0 = P->n[0], n1 = P->n[1], n2 = P->n[2];
        double vn = (n2 * r2 + n1 * r1) + r0 * n0;
        float t1 = n1 * vn;
        double T0 = r0 - n0 * vn, T1 = r1 - t1, T2 = r2 - n2 * vn, F2 = T2 * mu;
        float F0 = T0 * mu, F1 = T1 * mu, U2 = T2 - F2;
        double U0 = T0 - F0, U1 = T1 - F1;
        if (0 > vn) vn = 0;
        float a0 = n0 * vn, a1 = n1 * vn;
        P->v[0] = (U0 + a0) + V0; P->v[1] = (U1 + a1) + V1; P->v[2] = (n2 * vn + U2) + V2;
        if (P->w == 0) continue;
        double iw = 1.0 / P->w;
        P->imp[0] = F0 * iw + P->imp[0]; P->imp[1] = F1 * iw + P->imp[1]; P->imp[2] = F2 * iw + P->imp[2];
    }
}

static int friction_fast(Ctx *c) {
    if (__builtin_expect(!rn_fast_enabled() || !rn_fcw_f64(c), 0)) return 0;
    cloth_friction_core(c, c->mem, c->r[ECX]);
    c->ret = pl_ld(c->mem + c->r[ESP], 4);
    c->r[ESP] += 4;
    return 1;
}

// The kernels against the lifted bodies in a running game, same switch as the contact pass (host/physx_cloth.c):
//   RN_CLOTH_FAST=0 lifted, 1 kernel (default), 2 both on the same state, memory and eax compared, 3 alternate (paired timing).
//   RN_CLOTH_STAT=1 logs every 5 s. "declined" is a kernel that answered 0: a guard that never matches shows here at once.
static const struct { const char *name; uint32_t va; int n; } KERNELS[] = {
    {"solve", 0x10005230u, 0}, {"selfc", 0x10011b50u, 1}, {"ff_inside", 0x100cb060u, 2}, {"ff_cylinder", 0x100cb4f0u, 6},
    {"friction", 0x1000b8a0u, 0}, {"iofx_spin", 0x10a164b0u, 5}};
#define NK 6
static _Atomic uint64_t k_n[NK][2], k_ns[NK][2], k_cmp[NK], k_bad[NK], k_no[NK], k_log;
static __thread int k_busy;

static void kernel_log(void) {
    uint64_t t = rn_feel_now_ns(), l = atomic_load(&k_log);
    if (t - l < 5000000000ull || !atomic_compare_exchange_strong(&k_log, &l, t)) return;
#define X(v) (unsigned long long)atomic_exchange(&v, 0)
    for (int k = 0; k < NK; k++)
        rn_log("kernel %s: %.2fs lifted %llu calls %llu us, fast %llu calls %llu us | compared %llu MISMATCH %llu declined %llu", KERNELS[k].name,
               l ? (t - l) / 1e9 : 0.0, X(k_n[k][0]), X(k_ns[k][0]) / 1000, X(k_n[k][1]), X(k_ns[k][1]) / 1000, X(k_cmp[k]), X(k_bad[k]), X(k_no[k]));
#ifdef __wasm_simd128__
    rn_log("kernel solve: %llu by levels, %llu serial, %llu orders built", X(lv_run), X(lv_serial), X(lv_build));
#endif
#undef X
}

static void kernel_lifted(Ctx *c, int k) {               // the hook answers 0 while k_busy, so the lifted body runs
    uint32_t sp = c->r[ESP], a[6];
    __builtin_memcpy(a, c->mem + sp + 4, 4u * (uint32_t)KERNELS[k].n);
    k_busy = 1;
    uint32_t v = call_guest(c, KERNELS[k].va, KERNELS[k].n, a);
    k_busy = 0;
    c->r[EAX] = v;
    c->ret = pl_ld(c->mem + sp, 4);
    c->r[ESP] = sp + 4 + 4u * (uint32_t)KERNELS[k].n;
}

static int kernel_writes(Ctx *c, int k, uint32_t *at, uint32_t *len) {
    uint32_t sp = c->r[ESP], o = c->r[ECX];
#define GL(a) pl_ld(c->mem + (uint32_t)(a), 4)
    if (k < 2 || k == 4) { at[0] = GL(o + 0x21624); len[0] = GL(o + 0x21628) - at[0]; return 1; }   // the particles
    if (k == 2) return 0;
    if (k == 5) {                                                                         // the poses of its range, and one word of the object
        uint32_t i = GL(GL(sp + 16)), e = GL(GL(sp + 16) + 4);
        at[0] = GL(GL(sp + 8)) + 64 * i; len[0] = i < e ? 64 * (e - i) : 0; at[1] = o + 0x14; len[1] = 4;
        return 2;
    }
    at[0] = GL(sp + 4); at[1] = GL(sp + 8); len[0] = len[1] = 12;                         // force, torque, the noise seed of this thread
    uint32_t slot = GL(GL(0x102cb404u) + 0xc4);
    at[2] = slot < 64 ? GL(c->fs + 0xe10 + 4 * slot) : 0; len[2] = 4;
    return at[2] ? 3 : 2;
#undef GL
}

// Returns what a hook returns. Never reached in a normal run (mode 1, no statistics).
int rn_kernel_live(Ctx *c, int k, int mode, int stat, int (*fast)(Ctx *)) {
    static __thread uint32_t turn[NK];
    if (k_busy || (!mode && !stat)) return 0;
    if (mode == 2) {
        uint32_t at[3], len[3], sum = 0, r0[8], ret0 = c->ret; int n = kernel_writes(c, k, at, len);
        for (int i = 0; i < n; i++) sum += len[i];
        uint8_t *b = malloc(2 * (size_t)sum + 1), *p = b;
        __builtin_memcpy(r0, c->r, sizeof r0);
        for (int i = 0; i < n; p += len[i++]) __builtin_memcpy(p, c->mem + at[i], len[i]);
        kernel_lifted(c, k);
        uint32_t eax = c->r[EAX], esp = c->r[ESP];
        for (int i = 0; i < n; p += len[i++]) __builtin_memcpy(p, c->mem + at[i], len[i]);
        p = b;
        for (int i = 0; i < n; p += len[i++]) __builtin_memcpy(c->mem + at[i], p, len[i]);
        __builtin_memcpy(c->r, r0, sizeof r0); c->ret = ret0;
        if (!fast(c)) { atomic_fetch_add(&k_no[k], 1); free(b); kernel_log(); return 0; }
        atomic_fetch_add(&k_cmp[k], 1);
        // 0x100cb060 answers in al, callers read no more. 0x100cb4f0 leaves a stack address in eax (0x100cb66e pushes it, no caller reads
        // it), and call_guest ran the original 4n+4 bytes further down.
        int bad = c->r[ESP] != esp || (k == 3 && c->r[EAX] != eax + 4u * (uint32_t)KERNELS[k].n + 4u);
        static _Atomic int told;
        if (bad && atomic_fetch_add(&told, 1) < 4)
            rn_log("kernel %s mismatch: eax lifted %08x kernel %08x esp %08x %08x", KERNELS[k].name, eax, c->r[EAX], esp, c->r[ESP]);
        for (int i = 0; i < n; p += len[i++]) {
            if (!__builtin_memcmp(p, c->mem + at[i], len[i])) continue;
            bad = 1;
            static _Atomic int said;
            for (uint32_t w = 0; w < len[i] && atomic_load(&said) < 12; w += 4) {
                uint32_t x, y; __builtin_memcpy(&x, p + w, 4); __builtin_memcpy(&y, c->mem + at[i] + w, 4);
                if (x != y) { atomic_fetch_add(&said, 1); rn_log("kernel %s mismatch: region %d +%x lifted %08x kernel %08x", KERNELS[k].name, i, w, x, y); }
            }
        }
        if (bad) atomic_fetch_add(&k_bad[k], 1);
        free(b); kernel_log();
        return 1;
    }
    int f = mode == 3 ? turn[k]++ & 1 : mode != 0;
    uint64_t t0 = rn_feel_now_ns();
    if (!f || !fast(c)) { if (f) atomic_fetch_add(&k_no[k], 1); f = 0; kernel_lifted(c, k); }
    atomic_fetch_add(&k_ns[k][f], rn_feel_now_ns() - t0); atomic_fetch_add(&k_n[k][f], 1);
    kernel_log();
    return 1;
}

static int solve_fast(Ctx *c) {
    if (__builtin_expect(!rn_fast_enabled() || !rn_fcw_f64(c), 0)) return 0;
    uint32_t sp = c->r[ESP], o = c->r[ECX];
    if (!cloth_solve_levels(c, c->mem, o)) cloth_solve_core(c, c->mem, o);
    c->ret = pl_ld(c->mem + sp, 4);
    c->r[ESP] = sp + 4;
    return 1;
}

static int selfc_fast(Ctx *c) {
    if (__builtin_expect(!rn_fast_enabled() || !rn_fcw_f64(c), 0)) return 0;
    uint32_t sp = c->r[ESP], o = c->r[ECX];
    uint32_t dtb = pl_ld(c->mem + sp + 4, 4);
    float dt; __builtin_memcpy(&dt, &dtb, 4);
    cloth_selfc_core(c, c->mem, o, dt);
    c->ret = pl_ld(c->mem + sp, 4);
    c->r[ESP] = sp + 8;
    return 1;
}

#include "iofx_spin.inc"
int rn_iofx_spin(Ctx *c) { return rn_kernel_hook(c, 5, iofx_spin); }
int rn_cloth_solve(Ctx *c) { return rn_kernel_hook(c, 0, solve_fast); }
int rn_cloth_friction(Ctx *c) { return rn_kernel_hook(c, 4, friction_fast); }
int rn_cloth_selfc(Ctx *c) { return rn_kernel_hook(c, 1, selfc_fast); }
