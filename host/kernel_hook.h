// A native kernel in place of a lifted PhysXCore function: the guard, and the live check of host/physx_cloth_solve.c.
#pragma once
int rn_fast_enabled(void);
int rn_kernel_mode(int *stat);                           // host/physx_cloth.c: RN_CLOTH_FAST, rn_cloth_mode()
int rn_kernel_live(Ctx *c, int k, int mode, int stat, int (*fast)(Ctx *));

// Round to nearest with 53 or 64 bits: the lifted x87 computes both in f64. Exception masks and the reserved bit 6 (always 1 on a
// real FPU, 0 here after the game's `fldcw 0x33f`) change no result, so they are not looked at. 24 bits and other roundings: no.
static inline int rn_fcw_f64(const Ctx *c) { return (c->fcw & 0xe3fu) == 0x23fu; }   // PC 10 or 11, RC 00, exceptions masked

static inline int rn_kernel_hook(Ctx *c, int k, int (*fast)(Ctx *)) {
    int stat, mode = rn_kernel_mode(&stat);
    if (__builtin_expect(mode == 1 && !stat, 1)) return fast(c);
    return rn_kernel_live(c, k, mode, stat, fast);
}
