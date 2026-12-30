// APEX_IOFX.dll 0x10a164b0 with 0x10a14fa0, 0x10a14a80, 0x10a14ed0, 0x10a14dc0, 0x10a14af0: the roll of every mesh particle (leaves,
// debris, shells) after a step. REA pseudocode ev_8e65d87d5ede1f94, assembly ev_c1df1ef5a05ce910; every sum keeps the assembly's order.
// thiscall(int mode, float (**dst)[16], float (**src)[16], const uint32_t range[2], const Data *) ret 0x14. mode 0 makes the newborn
// particles, with the guest's rand(): left to the lifted code.
#define R32(x) ((double)(float)(x))
static inline double gf(const uint8_t *m, uint32_t a) { float v; __builtin_memcpy(&v, m + a, 4); return v; }
static inline void sf(uint8_t *m, uint32_t a, double v) { float f = (float)v; __builtin_memcpy(m + a, &f, 4); }

static inline void spin_clamp(double *a, double lim, double lim2, double l) {   // |a|^2 = l over the limit: back to the limit
    if (!(lim2 < l)) return;
    double r = R32(R32(1.0 / R32(__builtin_sqrt(l))) * lim);
    a[0] = R32(a[0] * r); a[1] = R32(a[1] * r); a[2] = R32(a[2] * r);
}

static int iofx_spin(Ctx *c) {
    uint8_t *m = c->mem;
    uint32_t sp = c->r[ESP], self = c->r[ECX];
#define G(a) pl_ld(m + (uint32_t)(a), 4)
    if (__builtin_expect(!rn_fast_enabled() || !rn_fcw_f64(c) || G(sp + 4) == 0, 0)) return 0;
    uint32_t mode = G(sp + 4), rg = G(sp + 16), d = G(sp + 20), i = G(rg), end = G(rg + 4);
    uint32_t vel = G(d + 0xc), life = G(d + 0x10), nrm = G(d + 0x20), con = G(d + 0x24);
    if (vel && nrm && con && i < end) {
        uint32_t dst = G(G(sp + 8)), par = G(self + 4), hasax = G(self + 8);
        int32_t axis = (int32_t)G(self + 0xc);
        double s = gf(m, d + 0x48), gain = gf(m, self + 0x10), kc = gf(m, self + 0x18), kf = gf(m, self + 0x1c);
        double P = R32(gf(m, par + 0x20) * s), P2 = R32(P * P), Q = R32(s * gf(m, par + 0x1c)), Q2 = R32(Q * Q);
        for (; i < end; i++) {
            double f = gf(m, life + 4 * i);
            if (!(f > 0.0) || !(f == 1.0 || mode == 1)) continue;
            uint32_t va = vel + 12 * i, na = nrm + 12 * i, M = dst + 64 * i;
            double a = R32(gf(m, va) * s), b = R32(gf(m, va + 4) * s), e = R32(s * gf(m, va + 8));
            double n0 = gf(m, na), n1 = gf(m, na + 4), n2 = gf(m, na + 8), w[3], N[9], K[9];
            if (m[con + 4 * i] & 3) {                                      // rolls on what it touches
                w[0] = R32(R32(n1 * e - b * n2) * kc);
                w[1] = R32(R32(a * n2 - n0 * e) * kc);
                w[2] = R32(kc * R32(n0 * b - a * n1));
            } else { w[0] = R32(a * kf); w[1] = R32(b * kf); w[2] = R32(kf * e); }
            for (int k = 0; k < 9; k++) N[k] = gf(m, M + 4 * k);
            if (hasax) {                                                   // 0x10a14fa0: turn one axis of the mesh towards the normal
                uint32_t x = (uint32_t)axis;
                if (axis < 0) {                                            // the axis nearest to the normal
                    double o1 = __builtin_fabs(R32((N[1] * n0 + N[4] * n1) + N[7] * n2)), o2 = __builtin_fabs(R32((N[2] * n0 + N[5] * n1) + N[8] * n2)),
                           o0 = __builtin_fabs(R32((N[3] * n1 + n0 * N[0]) + N[6] * n2));
                    x = o0 < o1;
                    if ((x ? o1 : o0) < o2) x = 2;
                }
                double x0 = gf(m, M + 4 * x), x1 = gf(m, M + 4 * x + 12), x2 = gf(m, M + 4 * x + 24);
                double t = R32(R32((n0 * x0 + x1 * n1) + x2 * n2) * gain), t0 = R32(x0 * t), t1 = R32(x1 * t), t2 = R32(x2 * t);
                double u[3] = {R32(t1 * n2 - t2 * n1), R32(t2 * n0 - t0 * n2), R32(t0 * n1 - t1 * n0)};
                if (!(P == 0.0)) spin_clamp(u, P, P2, R32((u[1] * u[1] + u[0] * u[0]) + u[2] * u[2]));
                w[0] = R32(w[0] + u[0]); w[1] = R32(w[1] + u[1]); w[2] = R32(w[2] + u[2]);
            }
            if (!(Q == 0.0)) spin_clamp(w, Q, Q2, R32((w[0] * w[0] + w[1] * w[1]) + w[2] * w[2]));
            if (R32((w[1] * w[1] + w[0] * w[0]) + w[2] * w[2]) == 0.0) continue;
            // 0x10a14dc0: the rotation of a turn, without sines
            double x = R32(w[0] * 0.5), y = R32(w[1] * 0.5), z = R32(w[2] * 0.5), xx = R32(x * x), yy = R32(y * y), zz = R32(z * z);
            double xy = R32(y * x), yz = R32(z * y), zx = R32(z * x), k = R32(2.0 / (((xx + 1.0) + yy) + zz));
            K[0] = R32(1.0 - (yy + zz) * k); K[1] = R32((xy - z) * k); K[2] = R32((zx + y) * k);
            K[3] = R32((z + xy) * k); K[4] = R32(1.0 - (zz + xx) * k); K[5] = R32((yz - x) * k);
            K[6] = R32((zx - y) * k); K[7] = R32((x + yz) * k); K[8] = R32(1.0 - k * (xx + yy));
            for (int r = 0; r < 9; r += 3)                                 // 0x10a14af0: K * N
                for (int q = 0; q < 3; q++) sf(m, M + 4 * (r + q), (K[r] * N[q] + K[r + 1] * N[q + 3]) + K[r + 2] * N[q + 6]);
        }
    }
    sf(m, self + 0x14, gf(m, d + 0x44));
    c->ret = G(sp); c->r[ESP] = sp + 24;
#undef G
    return 1;
}
