// 0x10005230 in dependency order, two constraints at a time (included by physx_cloth_solve.c).
//
// The original walks the constraints in array order and each one moves two to four particles. In the game's cloths 84 % of the
// neighbours in that order share a particle, so the CPU waits for one long chain of f64 divisions. A constraint only depends on
// earlier ones that touch its particles: put in levels (level = 1 + the highest level among its particles so far), 1,446 constraints
// are 79 levels, no two of a level share a particle, and running level by level gives every constraint the inputs it had before.
// Same operations on the same values: the same bits, now in f64x2 pairs that do not wait for each other.
//
// The order depends on the constraint array alone, so it is kept per cloth and used again while that array is byte for byte the same.
// Anything unusual (a tearable or 0x200 particle, 4-point constraints, bend mode 0, repeated or odd indices) returns 0 before any
// write and the serial kernel runs.
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
typedef v128_t D;                                        // two f64, one per constraint
#define dadd wasm_f64x2_add
#define dsub wasm_f64x2_sub
#define dmul wasm_f64x2_mul
#define ddiv wasm_f64x2_div
#define dk wasm_f64x2_const_splat
#define dsel(m, a, b) wasm_v128_bitselect((a), (b), (m))
#define LV static inline __attribute__((always_inline))
// An f32 store and load. The empty asm keeps the two vector conversions: clang turns the bare pair into scalar conversions lane by
// lane, 8 instructions and two lane crossings instead of 2.
LV D narrow(D a) { a = wasm_f32x4_demote_f64x2_zero(a); __asm__("" : "+r"(a)); return a; }
LV D rf(D a) { return wasm_f64x2_promote_low_f32x4(narrow(a)); }
LV D fl2(const float *p) { return wasm_f64x2_promote_low_f32x4(wasm_v128_load64_zero(p)); }
LV D gt(D a, D b) { return wasm_f64x2_gt(a, b); }
typedef struct { D x, y, z; } D3;
LV D3 d3sub(D3 a, D3 b) { return (D3){rf(dsub(a.x, b.x)), rf(dsub(a.y, b.y)), rf(dsub(a.z, b.z))}; }
LV D3 d3sel(D m, D3 a, D3 b) { return (D3){dsel(m, a.x, b.x), dsel(m, a.y, b.y), dsel(m, a.z, b.z)}; }
LV D3 d3cross(D3 a, D3 b) {
    return (D3){rf(dsub(dmul(a.y, b.z), dmul(a.z, b.y))), rf(dsub(dmul(a.z, b.x), dmul(a.x, b.z))), rf(dsub(dmul(a.x, b.y), dmul(a.y, b.x)))};
}
LV D d3norm(D3 *v) {                                     // norm()
    D l = wasm_f64x2_sqrt(dadd(dadd(dmul(v->y, v->y), dmul(v->x, v->x)), dmul(v->z, v->z))), i = ddiv(dk(1.0), l);
    *v = d3sel(wasm_f64x2_ne(l, dk(0.0)), (D3){rf(dmul(v->x, i)), rf(dmul(i, v->y)), rf(dmul(v->z, i))}, *v);
    return l;
}
LV D stiff(D l, D rest, D k) {                           // (l - rest) * k, 0 inside the original's tolerance
    D d = dsub(l, rest);
    return dmul(wasm_v128_andnot(d, wasm_f64x2_lt(wasm_f64x2_abs(d), dk(EPS))), k);
}

typedef struct { float x, y, z, w; } Q;                  // position and working weight (0 when pinned)
typedef struct { D3 p; D w; v128_t zw; } P2;
LV P2 get2(const Q *q, const uint16_t *i) {
    v128_t a = wasm_v128_load(q + i[0]), b = wasm_v128_load(q + i[1]), xy = wasm_i32x4_shuffle(a, b, 0, 4, 1, 5), zw = wasm_i32x4_shuffle(a, b, 2, 6, 3, 7);
#define HI(v) wasm_f64x2_promote_low_f32x4(wasm_i32x4_shuffle(v, v, 2, 3, 2, 3))
    return (P2){{wasm_f64x2_promote_low_f32x4(xy), HI(xy), wasm_f64x2_promote_low_f32x4(zw)}, HI(zw), zw};
#undef HI
}
LV void put2(Q *q, const uint16_t *i, D3 p, v128_t zw) {
#define F2(v) narrow(v)
    v128_t xy = wasm_i32x4_shuffle(F2(p.x), F2(p.y), 0, 1, 4, 5), z = wasm_i32x4_shuffle(F2(p.z), zw, 0, 1, 6, 7);
#undef F2
    wasm_v128_store(q + i[0], wasm_i32x4_shuffle(xy, z, 0, 2, 4, 6));
    wasm_v128_store(q + i[1], wasm_i32x4_shuffle(xy, z, 1, 3, 5, 7));
}

enum { STRETCH = 1, BEND = 2 };
typedef struct { uint16_t a[2], b[2], q[2], r[2]; float rest[2], rest2[2], rest3[2]; uint32_t type; double inv[2], inv2[2]; } Pair;
typedef struct { uint16_t a[4], b[4], q[4], r[4]; float rest[4], rest2[4]; double inv[4]; float inv2[4]; uint32_t type; } Quad;
typedef struct {
    _Atomic int busy;
    uint32_t at, n, np, kind, npair, cap, capp;          // kind: 0 no bending, 1 spring, 2 dihedral
    int ok;
    v128_t *copy; Pair *pair; Quad *quad; Q *q;            // pair: dihedral; quad: the other kinds
    uint32_t kin[3]; float ks, kb;                       // the two pow() of the last call and their inputs
} Levels;
static Levels levels[64];
static _Atomic uint64_t lv_run, lv_build, lv_serial;

LV int con_same(const v128_t *k, const uint8_t *c) {     // indices, flags and rest lengths; never the unused words
    v128_t d = wasm_v128_xor(k[0], wasm_v128_load(c));
    d = wasm_v128_or(d, wasm_v128_and(wasm_v128_xor(k[1], wasm_v128_load(c + 16)), wasm_i32x4_const(-1, -1, -1, 0)));
    d = wasm_v128_or(d, wasm_v128_and(wasm_v128_xor(k[2], wasm_v128_load(c + 32)), wasm_i32x4_const(-1, -1, -1, 0)));
    return !wasm_v128_any_true(d);
}

static __attribute__((noinline)) void levels_build(Levels *L, const Con *c, uint32_t n, uint32_t np, uint32_t kind) {
    atomic_fetch_add_explicit(&lv_build, 1, memory_order_relaxed);
    if (n > L->cap) { free(L->copy); free(L->pair); L->cap = n; L->copy = malloc(48 * (size_t)n); L->pair = malloc(n * sizeof(Quad)); }
    if (np > L->capp) { free(L->q); L->capp = np; L->q = malloc(np * sizeof(Q)); }
    _Static_assert(sizeof(Quad) >= sizeof(Pair), "one buffer holds either");
    L->quad = (Quad *)L->pair;
    L->at = (uint32_t)(uintptr_t)c; L->n = n; L->np = np; L->kind = kind; L->npair = 0; L->ok = 0;
    uint32_t *lv = calloc(np + n + (n + 1) * 4 + 1, 4), *key = lv + np, *start = key + n;
    if (!L->copy || !L->pair || !L->q || !lv) { L->n = 0; L->cap = L->capp = 0; free(L->copy); free(L->pair); free(L->q); L->copy = 0; L->pair = 0; L->q = 0; free(lv); return; }
    for (uint32_t i = 0; i < n; i++) __builtin_memcpy(L->copy + 3 * i, c + i, 48);
    for (uint32_t i = 0; i < n; i++) {
        const Con *k = c + i;
        key[i] = ~0u;
        if ((k->fl & 7) == 7) continue;
        if (k->i4 >= 0) goto out;
        uint32_t type = (k->fl & 1 ? 0 : STRETCH) | (kind && k->i3 >= 0 && !(k->fl & 4) ? BEND : 0), l = 0;
        uint32_t p[4] = {(uint32_t)k->i0, (uint32_t)k->i1, (uint32_t)k->i2, (uint32_t)k->i3}, m = type & BEND ? 4 : 2;
        if (!type) continue;
        for (uint32_t j = 0; j < m; j++) {
            if (p[j] >= np || p[j] > 0xffff) goto out;
            for (uint32_t h = 0; h < j; h++) if (p[h] == p[j]) goto out;
            if (lv[p[j]] > l) l = lv[p[j]];
        }
        for (uint32_t j = 0; j < m; j++) lv[p[j]] = l + 1;
        key[i] = 4 * l + type;
    }
    // counting sort by level and type; an odd one out runs beside itself, both lanes store the same values
    for (uint32_t i = 0; i < n; i++) if (key[i] != ~0u) start[key[i] + 1]++;
    for (uint32_t k = 0; k < 4 * n; k++) start[k + 1] += start[k];
    {
        uint32_t *order = malloc(4 * (size_t)n + 4), total = start[4 * n];
        if (!order) goto out;
        for (uint32_t i = 0; i < n; i++) if (key[i] != ~0u) order[start[key[i]]++] = i;
        for (uint32_t i = 0; i < total;) {               // up to 2 or 4 of one level and type; the lanes left over repeat the first
            uint32_t x[4], w = kind == 2 ? 2 : 4, got = 1;
            while (got < w && i + got < total && key[order[i + got]] == key[order[i]]) got++;
            for (uint32_t k = 0; k < w; k++) x[k] = order[i + (k < got ? k : 0)];
            i += got;
#define FILL(o) for (uint32_t s = 0; s < w; s++) { const Con *k = c + x[s]; (o)->a[s] = k->i0; (o)->b[s] = k->i1; (o)->q[s] = k->i2; (o)->r[s] = k->i3; (o)->rest[s] = k->rest; (o)->rest2[s] = k->rest2; } (o)->type = key[x[0]] & 3
            if (w == 4) { Quad *o = &L->quad[L->npair++]; FILL(o); }
            else { Pair *o = &L->pair[L->npair++]; FILL(o); o->rest3[0] = c[x[0]].rest3; o->rest3[1] = c[x[1]].rest3; }
#undef FILL
        }
        free(order);
        L->ok = 1;
    }
out:
    free(lv);
}

LV void solve_pair(Q *q, const Pair *o, D ks, D kb) {
    P2 a = get2(q, o->a), b = get2(q, o->b);
    D wa = a.w, wb = b.w, wu = wb, wv = wa, inv = wasm_v128_load(o->inv), inv2 = wasm_v128_load(o->inv2);
    if (o->type & STRETCH) {
        D on = wasm_f64x2_ne(inv, dk(0.0));
        D x = dsub(b.p.x, a.p.x), y = dsub(b.p.y, a.p.y), dx = rf(x), dy = rf(y), dz = rf(dsub(b.p.z, a.p.z));
        D l = wasm_f64x2_sqrt(dadd(dadd(dmul(y, y), dmul(x, x)), dmul(dz, dz))), il = ddiv(dk(1.0), l), some = wasm_f64x2_ne(l, dk(0.0));
        D nx = wasm_v128_and(dmul(dx, il), some), ny = wasm_v128_and(dmul(dy, il), some), nz = wasm_v128_and(dmul(il, dz), some);   // f64, never stored
        D s = stiff(l, fl2(o->rest), ks);
#define TA(n) rf(dmul(rf(dmul(rf(dmul(n, wa)), inv)), s))
#define TB(n) dmul(dmul(dmul(n, wb), inv), s)
        a.p = d3sel(on, (D3){rf(dadd(a.p.x, TA(nx))), rf(dadd(a.p.y, TA(ny))), rf(dadd(a.p.z, TA(nz)))}, a.p);
        b.p = d3sel(on, (D3){rf(dsub(b.p.x, TB(nx))), rf(dsub(b.p.y, TB(ny))), rf(dsub(b.p.z, TB(nz)))}, b.p);
#undef TA
#undef TB
        put2(q, o->a, a.p, a.zw); put2(q, o->b, b.p, b.zw);
        wu = dsel(on, wa, wb); wv = dsel(on, wb, wa);
    }
    if (!(o->type & BEND)) return;
    P2 Qp = get2(q, o->q), Rp = get2(q, o->r);
    D w2 = Qp.w, w3 = Rp.w;
    // the dihedral angle, cloth_solve_core's mode 1 line by line; every `continue` there is a lane that keeps its old positions
    const D tiny = dk(9.999999974752427e-07f), one = dk(1.0);
    D off = wasm_f64x2_eq(inv2, dk(0.0));
    D3 A = d3sub(b.p, a.p), B = d3sub(Qp.p, a.p), C = d3sub(Rp.p, a.p), N1 = d3cross(A, B);
    D l1 = d3norm(&N1), i1 = rf(ddiv(one, l1));
    D3 N2 = d3cross(A, C); D l2 = d3norm(&N2), i2 = rf(ddiv(one, l2));
    off = wasm_v128_or(off, wasm_v128_or(gt(tiny, l1), gt(tiny, l2)));
    D dd = rf(dadd(dadd(dmul(N2.x, N1.x), dmul(N1.y, N2.y)), dmul(N1.z, N2.z)));
    dd = dsel(gt(dd, one), one, dsel(gt(dk(-1.0), dd), dk(-1.0), dd));
    D d2 = rf(dmul(dd, dd));
#define SC(u) ((D3){rf(dmul((u).x, dd)), rf(dmul((u).y, dd)), rf(dmul((u).z, dd))})
#define MIX2(T, U, il) ({ D3 t_ = (T), u_ = (U); u_ = SC(u_); (D3){rf(dmul(dadd(t_.x, u_.x), il)), rf(dmul(dadd(t_.y, u_.y), il)), rf(dmul(dadd(t_.z, u_.z), il))}; })
    D3 G2 = MIX2(d3cross(A, N2), d3cross(N1, A), i1), S = MIX2(d3cross(A, N1), d3cross(N2, A), i2), X = MIX2(d3cross(C, N1), d3cross(N2, C), i2);
    D3 T8 = d3cross(B, N2), Y = d3cross(N1, B); Y = SC(Y);
    D mi = wasm_f64x2_neg(i1), gx = dsub(dmul(dadd(T8.x, Y.x), mi), X.x), gy = dsub(dmul(dadd(T8.y, Y.y), mi), X.y), gz = dsub(dmul(dadd(T8.z, Y.z), mi), X.z);
    D3 G1 = {rf(gx), rf(gy), rf(gz)};
    D hy = rf(dsub(wasm_f64x2_neg(gy), G2.y)), hz = rf(dsub(wasm_f64x2_neg(gz), G2.z));
    D3 G0 = {rf(dsub(dsub(wasm_f64x2_neg(gx), G2.x), S.x)), rf(dsub(hy, S.y)), rf(dsub(hz, S.z))};
#define SQ2(v) dmul(v, v)
    D ss = dadd(SQ2(G2.x), SQ2(S.x)); ss = dadd(ss, SQ2(G0.z)); ss = dadd(ss, SQ2(G0.y)); ss = dadd(ss, SQ2(gz)); ss = dadd(ss, SQ2(gy));
    ss = dadd(ss, SQ2(S.z)); ss = dadd(ss, SQ2(S.y)); ss = dadd(ss, SQ2(G2.z)); ss = dadd(ss, SQ2(G2.y)); ss = dadd(ss, SQ2(G0.x)); ss = dadd(ss, SQ2(gx));
    off = wasm_v128_or(off, gt(tiny, ss));
    D si = wasm_f64x2_sqrt(dsub(one, d2));
    D po = dmul(dadd(dmul(dadd(dmul(dadd(dmul(dmul(dk(0.0303819440305233f), d2), d2), dk(0.0446428582072258f)), d2), dk(0.07500000298023224f)), d2), dk(0.1666666716337204f)), d2);
    D ang = dsub(dsub(dk(1.5707963705062866f), dmul(dadd(one, po), dd)), fl2(o->rest3));
    D k = dmul(dmul(dmul(si, ddiv(ang, ss)), inv2), kb), k32 = rf(k);
#define MV(p, g, kk, w) d3sel(off, (p), (D3){rf(dsub((p).x, rf(dmul(dmul((g).x, kk), w)))), rf(dsub((p).y, rf(dmul(dmul((g).y, kk), w)))), rf(dsub((p).z, rf(dmul(dmul((g).z, kk), w))))})
    put2(q, o->a, MV(a.p, G0, k, wa), a.zw); put2(q, o->b, MV(b.p, G1, k32, wb), b.zw);
    put2(q, o->q, MV(Qp.p, G2, k32, w2), Qp.zw); put2(q, o->r, MV(Rp.p, S, k32, w3), Rp.zw);
#undef MV
#undef SQ2
#undef MIX2
#undef SC
}

// The inverse weight sums change only with the weights: two of the six long divisions and roots of a constraint. 0 = nothing to move.
static __attribute__((noinline)) void levels_weights(Levels *L) {
#define W(i) ((double)L->q[i].w)
#define INV(sum) ({ double s_ = (sum); s_ != 0 ? 1.0 / s_ : 0; })
    for (uint32_t i = 0; i < L->npair; i++) {
        if (L->kind != 2) {
            Quad *o = &L->quad[i];
            for (int s = 0; s < 4; s++) { o->inv[s] = INV(W(o->b[s]) + W(o->a[s])); if (o->type & BEND) o->inv2[s] = (float)INV(W(o->r[s]) + W(o->q[s])); }
            continue;
        }
        Pair *o = &L->pair[i];
        for (int s = 0; s < 2; s++) {
            double wa = W(o->a[s]), wb = W(o->b[s]);
            o->inv[s] = INV(wb + wa);
            if (!(o->type & STRETCH) || wb + wa == 0) { double t = wa; wa = wb; wb = t; }
            if (o->type & BEND) o->inv2[s] = (float)INV(((W(o->r[s]) + W(o->q[s])) + wa) + wb);
        }
    }
#undef INV
#undef W
}

// Four constraints: f32x4 where the original does one operation between f32 values and stores it (f64 then f32 gives the same bits for
// one + - or *), two f64x2 halves for the rest.
typedef struct { D l, h; } D4;
typedef struct { v128_t x, y, z, w; } P4;
#define EACH(e) ({ D4 o_; { enum { H = 0 }; o_.l = (e); } { enum { H = 1 }; o_.h = (e); } o_; })
#define V(d) (H ? (d).h : (d).l)
LV D4 wide(v128_t v) { return (D4){wasm_f64x2_promote_low_f32x4(v), wasm_f64x2_promote_low_f32x4(wasm_i64x2_shuffle(v, v, 1, 1))}; }
LV v128_t slim(D4 d) { return wasm_i64x2_shuffle(narrow(d.l), narrow(d.h), 0, 2); }
LV v128_t slimmask(D4 m) { return wasm_i32x4_shuffle(m.l, m.h, 0, 2, 4, 6); }
LV P4 get4(const Q *q, const uint16_t *i) {
    v128_t a = wasm_v128_load(q + i[0]), b = wasm_v128_load(q + i[1]), c = wasm_v128_load(q + i[2]), d = wasm_v128_load(q + i[3]);
    v128_t e = wasm_i32x4_shuffle(a, b, 0, 4, 1, 5), f = wasm_i32x4_shuffle(c, d, 0, 4, 1, 5), g = wasm_i32x4_shuffle(a, b, 2, 6, 3, 7), h = wasm_i32x4_shuffle(c, d, 2, 6, 3, 7);
    return (P4){wasm_i64x2_shuffle(e, f, 0, 2), wasm_i64x2_shuffle(e, f, 1, 3), wasm_i64x2_shuffle(g, h, 0, 2), wasm_i64x2_shuffle(g, h, 1, 3)};
}
LV void put4(Q *q, const uint16_t *i, P4 p) {
    v128_t e = wasm_i32x4_shuffle(p.x, p.y, 0, 4, 1, 5), f = wasm_i32x4_shuffle(p.x, p.y, 2, 6, 3, 7), g = wasm_i32x4_shuffle(p.z, p.w, 0, 4, 1, 5), h = wasm_i32x4_shuffle(p.z, p.w, 2, 6, 3, 7);
    wasm_v128_store(q + i[0], wasm_i64x2_shuffle(e, g, 0, 2)); wasm_v128_store(q + i[1], wasm_i64x2_shuffle(e, g, 1, 3));
    wasm_v128_store(q + i[2], wasm_i64x2_shuffle(f, h, 0, 2)); wasm_v128_store(q + i[3], wasm_i64x2_shuffle(f, h, 1, 3));
}
LV void solve_quad(Q *q, const Quad *o, D ks, D kb) {
    if (o->type & STRETCH) {
        P4 a = get4(q, o->a), b = get4(q, o->b);
        const D4 wa = wide(a.w), wb = wide(b.w), inv = {wasm_v128_load(o->inv), wasm_v128_load(o->inv + 2)}, rest = wide(wasm_v128_load(o->rest));
        const v128_t on = slimmask(EACH(wasm_f64x2_ne(V(inv), dk(0.0))));
        const D4 ax = wide(a.x), ay = wide(a.y), bx = wide(b.x), by = wide(b.y), bz = wide(b.z);
        const D4 x = EACH(dsub(V(bx), V(ax))), y = EACH(dsub(V(by), V(ay)));
        const D4 dx = wide(wasm_f32x4_sub(b.x, a.x)), dy = wide(wasm_f32x4_sub(b.y, a.y)), dz = wide(wasm_f32x4_sub(b.z, a.z));
        const D4 l = EACH(wasm_f64x2_sqrt(dadd(dadd(dmul(V(y), V(y)), dmul(V(x), V(x))), dmul(V(dz), V(dz)))));
        const D4 il = EACH(ddiv(dk(1.0), V(l))), some = EACH(wasm_f64x2_ne(V(l), dk(0.0))), s = EACH(stiff(V(l), V(rest), ks));
#define AXIS(d, p, bp) { \
            const D4 n = EACH(wasm_v128_and(dmul(V(d), V(il)), V(some))), t = wide(slim(EACH(dmul(V(n), V(wa))))), u = wide(slim(EACH(dmul(V(t), V(inv))))); \
            a.p = wasm_v128_bitselect(wasm_f32x4_add(a.p, slim(EACH(dmul(V(u), V(s))))), a.p, on); \
            b.p = wasm_v128_bitselect(slim(EACH(dsub(V(bp), dmul(dmul(dmul(V(n), V(wb)), V(inv)), V(s))))), b.p, on); }
        AXIS(dx, x, bx) AXIS(dy, y, by) AXIS(dz, z, bz)
#undef AXIS
        put4(q, o->a, a); put4(q, o->b, b);
    }
    if (o->type & BEND) {                                // the spring between the two far vertices
        P4 a = get4(q, o->q), b = get4(q, o->r);
        const v128_t i32 = wasm_v128_load(o->inv2), on = wasm_f32x4_ne(i32, wasm_f32x4_const_splat(0));
        const D4 wa = wide(a.w), wb = wide(b.w), inv = wide(i32), rest = wide(wasm_v128_load(o->rest2));
        const v128_t fx = wasm_f32x4_sub(b.x, a.x), fy = wasm_f32x4_sub(b.y, a.y), fz = wasm_f32x4_sub(b.z, a.z);
        const D4 dx = wide(fx), dy = wide(fy), dz = wide(fz);
        const D4 l = EACH(wasm_f64x2_sqrt(dadd(dadd(dmul(V(dy), V(dy)), dmul(V(dx), V(dx))), dmul(V(dz), V(dz)))));
        const D4 il = EACH(ddiv(dk(1.0), V(l))), s = EACH(stiff(V(l), V(rest), kb)), s32 = wide(slim(s));
        const v128_t some = slimmask(EACH(wasm_f64x2_ne(V(l), dk(0.0))));
#define AXIS(d, f, p) { \
            const D4 n = wide(wasm_v128_bitselect(slim(EACH(dmul(V(d), V(il)))), f, some)); \
            a.p = wasm_v128_bitselect(wasm_f32x4_add(slim(EACH(dmul(dmul(dmul(V(n), V(wa)), V(inv)), V(s)))), a.p), a.p, on); \
            b.p = wasm_v128_bitselect(wasm_f32x4_sub(b.p, slim(EACH(dmul(dmul(dmul(V(n), V(wb)), V(inv)), V(s32))))), b.p, on); }
        AXIS(dx, fx, x) AXIS(dy, fy, y) AXIS(dz, fz, z)
#undef AXIS
        put4(q, o->q, a); put4(q, o->r, b);
    }
}
#undef EACH
#undef V

static __attribute__((noinline)) void run_spring(const Levels *L) {
    D ks = wasm_f64x2_splat(L->ks), kb = wasm_f64x2_splat(L->kb);
    for (const Quad *o = L->quad, *e = o + L->npair; o < e; o++) solve_quad(L->q, o, ks, kb);
}
static __attribute__((noinline)) void run_dihedral(const Levels *L) {
    D ks = wasm_f64x2_splat(L->ks), kb = wasm_f64x2_splat(L->kb);
    for (const Pair *o = L->pair, *e = o + L->npair; o < e; o++) solve_pair(L->q, o, ks, kb);
}

static int cloth_solve_levels(Ctx *ctx, uint8_t *m, uint32_t o) {
    const uint32_t ca = CL_G(uint32_t, o + 0x21698), n = (CL_G(uint32_t, o + 0x2169c) - ca) / 64, pa = CL_G(uint32_t, o + 0x21624);
    const uint32_t np = (CL_G(uint32_t, o + 0x21628) - pa) / 128, b0 = CL_G(uint8_t, o + 0xb0), mode = CL_G(uint32_t, o + 0xd8);
    const uint32_t kind = !(b0 & 0x40) ? 0 : !(b0 & 0x80) ? 1 : mode == 1 ? 2 : mode ? 1 : 3;
    if (!n || n > 0x10000 || !np || kind == 3) return 0;
    const Con *c = CL_PTR(Con, o + 0x21698);
    Part *P = CL_PTR(Part, o + 0x21624);
    Levels *L = 0;
    for (uint32_t h = (ca * 2654435761u) >> 26, i = 0; i < 4 && !L; i++) {               // its own entry, else an unused one
        Levels *e = &levels[(h + i) & 63]; int z = 0;
        if (!atomic_compare_exchange_strong(&e->busy, &z, 1)) continue;
        if (!e->n || e->at == ca || i == 3) L = e; else atomic_store_explicit(&e->busy, 0, memory_order_release);
    }
    if (!L) return 0;
    int same = L->at == ca && L->n == n && L->np == np && L->kind == kind, ran = 0;
    for (uint32_t i = 0; same && i < n; i++) same = con_same(L->copy + 3 * i, (const uint8_t *)(c + i));
    if (!same) levels_build(L, c, n, np, kind);
    if (!L->ok || !L->n) goto done;
    {
        uint32_t odd = 0; int heavy = !same;
        for (uint32_t i = 0; i < np; i++) {
            const Part *p = P + i;
            Q v = {p->p.x, p->p.y, p->p.z, wof(p)};
            odd |= (p->fl & 0x200) | ((p->fl & 0x101) == 0x101) | !(v.w < 1e30f);
            heavy |= __builtin_memcmp(&v.w, &L->q[i].w, 4) != 0;
            L->q[i] = v;
        }
        if (odd) goto done;
        const uint32_t kin[3] = {CL_G(uint32_t, o + 0x4c), CL_G(uint32_t, o + 0x50), CL_G(uint32_t, o + 0x80)};
        if (!same || __builtin_memcmp(kin, L->kin, 12)) { solve_stiffness(ctx, m, o, &L->ks, &L->kb); __builtin_memcpy(L->kin, kin, 12); }
        if (heavy) levels_weights(L);
        if (kind == 2) run_dihedral(L); else run_spring(L);
        for (uint32_t i = 0; i < np; i++) { P[i].p.x = L->q[i].x; P[i].p.y = L->q[i].y; P[i].p.z = L->q[i].z; }
        ran = 1;
    }
done:
    atomic_fetch_add_explicit(ran ? &lv_run : &lv_serial, 1, memory_order_relaxed);
    atomic_store_explicit(&L->busy, 0, memory_order_release);
    return ran;
}
#else
static int cloth_solve_levels(Ctx *ctx, uint8_t *m, uint32_t o) { return 0; }
#endif
