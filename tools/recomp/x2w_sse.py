"""SSE1/SSE2 for the direct emitter (x86_to_wasm.py): XMM registers as v128 locals, packed ops as native SIMD128.

State: xmm0..7 live in guest-visible memory at the address held by the module global XB (standalone modules: a fixed
host address below G; linked objects: &Ctx.xmm). A function that touches XMM keeps them in v128 locals X0..X7: it loads
the ones it uses at entry, stores the ones it writes before every call, tail call and return, and reloads after a call.
Functions without SSE never see XMM (SSE-transparent), as with x87.

NaN results follow Unicorn (QEMU softfloat, x87 propagation rules: SNaN + QNaN gives the QNaN, otherwise the larger
significand wins, a tie takes the positive one; an invalid operation gives the default NaN 0xffc00000). wasm arithmetic
may produce another NaN, so every float op checks its result once (f32x4.ne r r + any_true, or f32.ne r r) and only a
NaN result takes the slow path through the module helpers nan32/nan64/fixps/fixpd. min/max are pmin/pmax (pure selects,
bit exact). cvt*2si round by MXCSR.RC (global MX, nearest-even by default) and give 0x80000000 for NaN or out of range.
rcp/rsqrt are the exact 1/x, 1/sqrt(x) in float, as Unicorn computes them.
"""
import struct

from capstone import x86

from lift import Unsupported

V128, F32 = 0x7b, 0x7d
L_X = 44                    # v128 X0..X7, then temps VA, VB, VR; f32 SA, SB, SR; f64 DR (after x86_to_wasm's 44)
L_VA, L_VB, L_VR = 52, 53, 54
L_SA, L_SB, L_SR = 55, 56, 57
L_DR = 58
N_V, N_F32, N_F64X = 11, 3, 1

# SIMD opcodes (0xfd prefix)
S = dict(load=0x00, store=0x0b, const=0x0c, shuffle=0x0d, i32splat=0x11, i64splat=0x12, f32splat=0x13,
         i16x8_extract_u=0x19, i16x8_replace=0x1a, i32x4_extract=0x1b, i32x4_replace=0x1c, i64x2_extract=0x1d,
         i64x2_replace=0x1e, f32x4_extract=0x1f, f32x4_replace=0x20, f64x2_extract=0x21, f64x2_replace=0x22,
         not_=0x4d, and_=0x4e, andnot=0x4f, or_=0x50, xor=0x51, bitselect=0x52, any_true=0x53,
         load32_zero=0x5c, load64_zero=0x5d, load64_lane=0x57, demote=0x5e, promote=0x5f,
         i8x16_bitmask=0x64, i32x4_bitmask=0xa4, i64x2_bitmask=0xc4, f32x4_nearest=0x6a,
         i32x4_trunc_sat_f32x4_s=0xf8, f32x4_convert_i32x4_s=0xfa, i32x4_trunc_sat_f64x2_s_zero=0xfc,
         f64x2_convert_low_i32x4_s=0xfe, f64x2_nearest=0x94, i64x2_extmul_low_i32x4_u=0xde, i32x4_dot_i16x8_s=0xba,
         i32x4_extmul_low_i16x8_s=0xbc, i32x4_extmul_high_i16x8_s=0xbd)
FOPS = {"add": (0xe4, 0xf0), "sub": (0xe5, 0xf1), "mul": (0xe6, 0xf2), "div": (0xe7, 0xf3)}     # (f32x4, f64x2)
FCMP = {"eq": (0x41, 0x47), "neq": (0x42, 0x48), "lt": (0x43, 0x49), "le": (0x45, 0x4b)}
# scalar f32/f64 ops: add sub mul div, sqrt, eq ne lt gt le ge
SC = {"add": (0x92, 0xa0), "sub": (0x93, 0xa1), "mul": (0x94, 0xa2), "div": (0x95, 0xa3), "sqrt": (0x91, 0x9f)}
F32_EQ, F32_NE, F32_LT, F32_GT, F32_LE = 0x5b, 0x5c, 0x5d, 0x5e, 0x5f
F64_EQ, F64_NE, F64_LT, F64_GT, F64_LE = 0x61, 0x62, 0x63, 0x64, 0x65
# integer packed: name -> opcode
IOPS = {"paddb": 0x6e, "paddw": 0x8e, "paddd": 0xae, "paddq": 0xce, "psubb": 0x71, "psubw": 0x91, "psubd": 0xb1,
        "psubq": 0xd1, "paddsb": 0x6f, "paddusb": 0x70, "psubsb": 0x72, "psubusb": 0x73, "paddsw": 0x8f,
        "paddusw": 0x90, "psubsw": 0x92, "psubusw": 0x93, "pcmpeqb": 0x23, "pcmpgtb": 0x27, "pcmpeqw": 0x2d,
        "pcmpgtw": 0x31, "pcmpeqd": 0x37, "pcmpgtd": 0x3b, "pmullw": 0x95, "pminsw": 0x96, "pmaxsw": 0x98,
        "pminub": 0x77, "pmaxub": 0x79, "pavgb": 0x7b, "pavgw": 0x9b, "packsswb": 0x65, "packuswb": 0x66,
        "packssdw": 0x85, "pmaddwd": 0xba,
        "andps": 0x4e, "andpd": 0x4e, "pand": 0x4e, "orps": 0x50, "orpd": 0x50, "por": 0x50,
        "xorps": 0x51, "xorpd": 0x51, "pxor": 0x51}
SHIFT = {"psllw": (0x8b, 16), "pslld": (0xab, 32), "psllq": (0xcb, 64), "psrlw": (0x8d, 16), "psrld": (0xad, 32),
         "psrlq": (0xcd, 64), "psraw": (0x8c, 16), "psrad": (0xac, 32)}
MOV128 = {"movaps", "movups", "movapd", "movupd", "movdqa", "movdqu", "movntps", "movntpd", "movntdq", "lddqu"}
UNPCK = {"unpcklps": (4, 0), "unpckhps": (4, 1), "unpcklpd": (8, 0), "unpckhpd": (8, 1),
         "punpcklbw": (1, 0), "punpckhbw": (1, 1), "punpcklwd": (2, 0), "punpckhwd": (2, 1),
         "punpckldq": (4, 0), "punpckhdq": (4, 1), "punpcklqdq": (8, 0), "punpckhqdq": (8, 1)}
CMPP = ("eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord")


def _ops():
    s = set(MOV128) | set(IOPS) | set(SHIFT) | set(UNPCK)
    s |= {"movss", "movsd", "movlps", "movlpd", "movhps", "movhpd", "movhlps", "movlhps", "movd", "movq",
          "movmskps", "movmskpd", "pmovmskb", "andnps", "andnpd", "pandn", "shufps", "shufpd", "pshufd", "pshuflw",
          "pshufhw", "pslldq", "psrldq", "pextrw", "pinsrw", "pmulhw", "pmuludq",
          "comiss", "ucomiss", "comisd", "ucomisd", "stmxcsr", "ldmxcsr",
          "cvtsi2ss", "cvtsi2sd", "cvttss2si", "cvttsd2si", "cvtss2si", "cvtsd2si", "cvtss2sd", "cvtsd2ss",
          "cvtps2pd", "cvtpd2ps", "cvtdq2ps", "cvtdq2pd", "cvttps2dq", "cvtps2dq", "cvttpd2dq", "cvtpd2dq"}
    for r in ("add", "sub", "mul", "div", "min", "max", "sqrt"):
        s |= {r + "ps", r + "pd", r + "ss", r + "sd"}
    s |= {"rcpps", "rcpss", "rsqrtps", "rsqrtss"}
    for p in CMPP:
        s |= {"cmp" + p + x for x in ("ps", "pd", "ss", "sd")}
    return s


OPS = _ops()
FLAGS = {"comiss", "ucomiss", "comisd", "ucomisd"}


def xreg(i, o):
    """xmm register number of operand o, or None."""
    if o.type != x86.X86_OP_REG:
        return None
    n = i.reg_name(o.reg)
    return int(n[3:]) if n.startswith("xmm") else None


def check(i):
    """raise Unsupported unless every operand is an xmm, a general register or memory (no MMX)."""
    for o in i.operands:
        if o.type == x86.X86_OP_REG:
            n = i.reg_name(o.reg)
            if n.startswith("mm") or n.startswith("st"):
                raise Unsupported([i.mnemonic + ":mmx"])


def regs_of(i, m):
    """(xmm read, xmm written) register numbers of one SSE instruction (conservative: dst counts as read)."""
    rs = [xreg(i, o) for o in i.operands]
    rd = {r for r in rs if r is not None}
    wr = {rs[0]} if rs and rs[0] is not None and m not in FLAGS else set()
    return rd, wr


class SSE:
    """Mixin of FnCompiler: self.c (Code), self.addr, self.rd, self.wr, self.mod."""

    # -- encoding ----------------------------------------------------------------------------------------------------
    def v(self, op, *imm):
        c = self.c
        c.b.append(0xfd)
        c.b += _uleb(op)
        c.b.extend(imm)

    def vmem(self, op, off=None, lane=None):
        G = _G()
        c = self.c
        c.b.append(0xfd)
        c.b += _uleb(op) + b"\x00" + _uleb(G if off is None else off)
        if lane is not None:
            c.b.append(lane)

    def vconst(self, bs):
        self.v(S["const"])
        self.c.b += bytes(bs)

    def shuf(self, lanes):
        self.v(S["shuffle"])
        self.c.b += bytes(lanes)

    # -- XMM home <-> locals -----------------------------------------------------------------------------------------
    def xmm_sets(self):
        rd, wr = set(), set()
        for n in self.rpo_list:
            for i in self.nodes[n]["insns"]:
                m = self.L.mnem(i)[1]
                if m in OPS:
                    a, b = regs_of(i, m)
                    rd |= a | b
                    wr |= b
        self.xu, self.xw = sorted(rd), sorted(wr)
        self.has_sse = any(self.L.mnem(i)[1] in OPS for n in self.rpo_list for i in self.nodes[n]["insns"])

    def xmm_load(self):
        c = self.c
        for r in self.xu:
            c.gget(self.mod.G_XB)
            self.vmem(S["load"], 16 * r)
            c.set(L_X + r)

    def xmm_flush(self):
        c = self.c
        for r in self.xw:
            c.gget(self.mod.G_XB)
            c.get(L_X + r)
            self.vmem(S["store"], 16 * r)

    # -- operands ----------------------------------------------------------------------------------------------------
    def vsrc(self, i, o):
        """push the 128-bit operand o."""
        r = xreg(i, o)
        if r is not None:
            self.c.get(L_X + r)
        else:
            self.addr(i, o.mem)
            self.vmem(S["load"])

    def fsrc(self, i, o, dbl):
        """push scalar lane 0 of operand o as f32/f64 (memory: a 4/8-byte load)."""
        r = xreg(i, o)
        if r is not None:
            self.c.get(L_X + r)
            self.v(S["f64x2_extract"] if dbl else S["f32x4_extract"], 0)
        else:
            self.addr(i, o.mem)
            self.c.b.append(0x2b if dbl else 0x2a)
            self.c.b += b"\x00" + _uleb(_G())

    def vdst(self, i, o, value):
        """value() pushes a v128 -> operand o (register or 16-byte store)."""
        r = xreg(i, o)
        if r is not None:
            value()
            self.c.set(L_X + r)
        else:
            self.addr(i, o.mem)
            value()
            self.vmem(S["store"])

    # -- NaN fixups --------------------------------------------------------------------------------------------------
    def fix_scalar(self, dbl):
        """f32/f64 result on the stack, operands in SA/SB (DA/DB = FT0/FT1 for f64): NaN -> Unicorn's NaN."""
        from x86_to_wasm import L_FT0, L_FT1
        c = self.c
        a, b, r = (L_FT0, L_FT1, L_DR) if dbl else (L_SA, L_SB, L_SR)
        c.tee(r)
        c.get(r)
        c.op(F64_NE if dbl else F32_NE, 0x04, 0x40)
        for x in (a, b):
            c.get(x)
            c.op(0xbd if dbl else 0xbc)          # i64.reinterpret_f64 / i32.reinterpret_f32
        c.call(self.mod.F_NAN64 if dbl else self.mod.F_NAN32)
        c.op(0xbf if dbl else 0xbe)              # f64/f32.reinterpret
        c.set(r)
        c.op(0x0b)
        c.get(r)

    def fix_packed(self, dbl):
        """v128 result on the stack, operands in VA/VB: lanes that are NaN -> Unicorn's NaN."""
        c = self.c
        c.tee(L_VR)
        c.get(L_VR)
        self.v(FCMP["neq"][1 if dbl else 0])
        self.v(S["any_true"])
        c.op(0x04, 0x40)
        c.get(L_VA)
        c.get(L_VB)
        c.get(L_VR)
        c.call(self.mod.F_FIXPD if dbl else self.mod.F_FIXPS)
        c.set(L_VR)
        c.op(0x0b)
        c.get(L_VR)

    # -- main --------------------------------------------------------------------------------------------------------
    def sse_emit(self, i, m):
        c, o = self.c, i.operands
        d = o[0] if o else None
        dr = xreg(i, d) if d is not None else None
        if m in MOV128:
            if dr is not None:
                self.vsrc(i, o[1])
                c.set(L_X + dr)
            else:
                self.addr(i, d.mem)
                c.get(L_X + xreg(i, o[1]))
                self.vmem(S["store"])
            return
        if m in ("movss", "movsd"):
            w = 4 if m == "movss" else 8
            sr = xreg(i, o[1])
            if dr is not None and sr is not None:
                c.get(L_X + dr)
                c.get(L_X + sr)
                self.shuf(list(range(16, 16 + w)) + list(range(w, 16)))
                c.set(L_X + dr)
            elif dr is not None:
                self.addr(i, o[1].mem)
                self.vmem(S["load32_zero"] if w == 4 else S["load64_zero"])
                c.set(L_X + dr)
            else:
                self.addr(i, d.mem)
                c.get(L_X + sr)
                if w == 4:
                    self.v(S["i32x4_extract"], 0)
                    c.store(32)
                else:
                    self.v(S["i64x2_extract"], 0)
                    c.b += b"\x37\x00" + _uleb(_G())
            return
        if m in ("movlps", "movlpd", "movhps", "movhpd"):
            lane = 1 if m[3] == "h" else 0
            if dr is not None:
                self.addr(i, o[1].mem)
                c.get(L_X + dr)
                self.vmem(S["load64_lane"], lane=lane)
                c.set(L_X + dr)
            else:
                self.addr(i, d.mem)
                c.get(L_X + xreg(i, o[1]))
                self.v(S["i64x2_extract"], lane)
                c.b += b"\x37\x00" + _uleb(_G())
            return
        if m in ("movhlps", "movlhps"):
            c.get(L_X + dr)
            c.get(L_X + xreg(i, o[1]))
            self.shuf(list(range(24, 32)) + list(range(8, 16)) if m == "movhlps" else list(range(0, 8)) + list(range(16, 24)))
            c.set(L_X + dr)
            return
        if m in ("movd", "movq"):
            sr = xreg(i, o[1])
            if dr is not None:
                if sr is not None:                  # movq xmm, xmm
                    self.vconst([0] * 16)
                    c.get(L_X + sr)
                    self.v(S["i64x2_extract"], 0)
                    self.v(S["i64x2_replace"], 0)
                elif o[1].type == x86.X86_OP_MEM:
                    self.addr(i, o[1].mem)
                    self.vmem(S["load32_zero"] if m == "movd" else S["load64_zero"])
                else:
                    self.vconst([0] * 16)
                    self.rd(i, o[1], 32)
                    self.v(S["i32x4_replace"], 0)
                c.set(L_X + dr)
                return
            if m == "movq":
                self.addr(i, d.mem)
                c.get(L_X + sr)
                self.v(S["i64x2_extract"], 0)
                c.b += b"\x37\x00" + _uleb(_G())
                return

            def val():
                c.get(L_X + sr)
                self.v(S["i32x4_extract"], 0)
            self.wr(i, d, val, 32)
            return
        if m in ("movmskps", "movmskpd", "pmovmskb"):
            def val():
                c.get(L_X + xreg(i, o[1]))
                self.v({"movmskps": S["i32x4_bitmask"], "movmskpd": S["i64x2_bitmask"],
                        "pmovmskb": S["i8x16_bitmask"]}[m])
            self.wr(i, d, val, 32)
            return
        if m in IOPS:
            if m in ("xorps", "xorpd", "pxor") and xreg(i, o[1]) == dr:
                self.vconst([0] * 16)
                c.set(L_X + dr)
                return
            c.get(L_X + dr)
            self.vsrc(i, o[1])
            self.v(IOPS[m])
            c.set(L_X + dr)
            return
        if m in ("andnps", "andnpd", "pandn"):           # ~dst & src = andnot(src, dst)
            self.vsrc(i, o[1])
            c.get(L_X + dr)
            self.v(S["andnot"])
            c.set(L_X + dr)
            return
        if m == "pmulhw":
            c.get(L_X + dr)
            self.vsrc(i, o[1])
            c.set(L_VB)
            c.tee(L_VA)
            c.get(L_VB)
            self.v(S["i32x4_extmul_low_i16x8_s"])
            c.get(L_VA)
            c.get(L_VB)
            self.v(S["i32x4_extmul_high_i16x8_s"])
            self.shuf([2, 3, 6, 7, 10, 11, 14, 15, 18, 19, 22, 23, 26, 27, 30, 31])
            c.set(L_X + dr)
            return
        if m == "pmuludq":                               # lanes 0 and 2, unsigned 32x32 -> 64
            c.get(L_X + dr)
            c.get(L_X + dr)
            self.shuf([0, 1, 2, 3, 8, 9, 10, 11] + [0] * 8)
            self.vsrc(i, o[1])
            c.tee(L_VB)
            c.get(L_VB)
            self.shuf([0, 1, 2, 3, 8, 9, 10, 11] + [0] * 8)
            self.v(S["i64x2_extmul_low_i32x4_u"])
            c.set(L_X + dr)
            return
        if m in SHIFT:
            return self.pshift(i, m, dr)
        if m in ("pslldq", "psrldq"):
            n = o[1].imm & 255
            idx = [(k - n if k >= n else 16) if m == "pslldq" else (k + n if k + n < 16 else 16) for k in range(16)]
            c.get(L_X + dr)
            self.vconst([0] * 16)
            self.shuf(idx)
            c.set(L_X + dr)
            return
        if m in UNPCK:
            w, hi = UNPCK[m]
            idx = []
            n = 16 // w
            for k in range(n):
                lane = (k // 2) + (n // 2 if hi else 0)
                base = lane * w + (16 if k % 2 else 0)
                idx += list(range(base, base + w))
            c.get(L_X + dr)
            self.vsrc(i, o[1])
            self.shuf(idx)
            c.set(L_X + dr)
            return
        if m == "shufps" or m == "shufpd":
            imm = o[2].imm & 255
            if m == "shufps":
                lanes = [imm & 3, (imm >> 2) & 3, 4 + ((imm >> 4) & 3), 4 + ((imm >> 6) & 3)]
                idx = [4 * l + b for l in lanes for b in range(4)]
            else:
                lanes = [imm & 1, 2 + ((imm >> 1) & 1)]
                idx = [8 * l + b for l in lanes for b in range(8)]
            c.get(L_X + dr)
            self.vsrc(i, o[1])
            self.shuf(idx)
            c.set(L_X + dr)
            return
        if m in ("pshufd", "pshuflw", "pshufhw"):
            imm = o[2].imm & 255
            sel = [(imm >> (2 * k)) & 3 for k in range(4)]
            if m == "pshufd":
                idx = [4 * s + b for s in sel for b in range(4)]
            elif m == "pshuflw":
                idx = [2 * s + b for s in sel for b in range(2)] + list(range(8, 16))
            else:
                idx = list(range(0, 8)) + [8 + 2 * s + b for s in sel for b in range(2)]
            self.vsrc(i, o[1])
            c.set(L_VA)
            c.get(L_VA)
            c.get(L_VA)
            self.shuf(idx)
            c.set(L_X + dr)
            return
        if m == "pextrw":
            def val():
                c.get(L_X + xreg(i, o[1]))
                self.v(S["i16x8_extract_u"], o[2].imm & 7)
            self.wr(i, d, val, 32)
            return
        if m == "pinsrw":
            c.get(L_X + dr)
            self.rd(i, o[1], 16 if o[1].type == x86.X86_OP_MEM else 32)
            self.v(S["i16x8_replace"], o[2].imm & 7)
            c.set(L_X + dr)
            return
        if m in FLAGS:
            return self.comis(i, m)
        if m in ("stmxcsr", "ldmxcsr"):
            self.addr(i, d.mem)
            if m == "stmxcsr":
                c.gget(self.mod.G_MX)
                c.store(32)
            else:
                c.load(32)
                c.gset(self.mod.G_MX)
            return
        if m.startswith("cvt"):
            return self.cvt(i, m, dr)
        if m.startswith("cmp"):
            return self.cmpp(i, m, dr)
        root, suf = m[:-2], m[-2:]
        if suf in ("ps", "pd"):
            dbl = suf == "pd"
            if root in ("min", "max"):                  # a<b ? a : b == pmin(b, a); a>b ? a : b == pmax(b, a)
                self.vsrc(i, o[1])
                c.get(L_X + dr)
                self.v((0xf6 if root == "min" else 0xf7) if dbl else (0xea if root == "min" else 0xeb))
                c.set(L_X + dr)
                return
            if root in FOPS:
                c.get(L_X + dr)
                c.tee(L_VA)
                self.vsrc(i, o[1])
                c.tee(L_VB)
                self.v(FOPS[root][1 if dbl else 0])
            elif root in ("sqrt", "rcp", "rsqrt"):
                self.vsrc(i, o[1])
                c.tee(L_VA)
                c.set(L_VB)
                if root != "sqrt":
                    self.vconst(struct.pack("<f", 1.0) * 4)
                c.get(L_VA)
                if root != "rcp":
                    self.v(0xef if dbl else 0xe3)
                if root != "sqrt":
                    self.v(FOPS["div"][0])
            else:
                raise Unsupported([m])
            self.fix_packed(dbl)
            c.set(L_X + dr)
            return
        if suf in ("ss", "sd"):
            dbl = suf == "sd"
            from x86_to_wasm import L_FT0, L_FT1
            a, b = (L_FT0, L_FT1) if dbl else (L_SA, L_SB)
            c.get(L_X + dr)
            if root in ("min", "max"):
                c.get(L_X + dr)
                self.v(S["f64x2_extract"] if dbl else S["f32x4_extract"], 0)
                c.set(a)
                self.fsrc(i, o[1], dbl)
                c.set(b)
                c.get(a)
                c.get(b)
                c.get(a)
                c.get(b)
                c.op((F64_LT if root == "min" else F64_GT) if dbl else (F32_LT if root == "min" else F32_GT))
                c.op(0x1b)                               # select: a if a<b (a>b) else b
            elif root in SC and root != "sqrt":
                c.get(L_X + dr)
                self.v(S["f64x2_extract"] if dbl else S["f32x4_extract"], 0)
                c.tee(a)
                self.fsrc(i, o[1], dbl)
                c.tee(b)
                c.op(SC[root][1 if dbl else 0])
                self.fix_scalar(dbl)
            elif root in ("sqrt", "rcp", "rsqrt"):
                self.fsrc(i, o[1], dbl)
                c.tee(a)
                c.set(b)
                if root != "sqrt":
                    c.b.append(0x43)
                    c.b += struct.pack("<f", 1.0)
                c.get(a)
                if root != "rcp":
                    c.op(SC["sqrt"][1 if dbl else 0])
                if root != "sqrt":
                    c.op(SC["div"][0])
                self.fix_scalar(dbl)
            else:
                raise Unsupported([m])
            self.v(S["f64x2_replace"] if dbl else S["f32x4_replace"], 0)
            c.set(L_X + dr)
            return
        raise Unsupported([m])

    def pshift(self, i, m, dr):
        c, o = self.c, i.operands
        op, w = SHIFT[m]
        arith = m.startswith("psra")
        if o[1].type == x86.X86_OP_IMM:
            n = o[1].imm & 255
            if n >= w and not arith:
                self.vconst([0] * 16)
            else:
                c.get(L_X + dr)
                c.i32(min(n, w - 1))
                self.v(op)
            c.set(L_X + dr)
            return
        # count = the source's low quadword; past the lane width: zeros (psra: sign copies)
        self.vsrc(i, o[1])
        self.v(S["i64x2_extract"], 0)
        c.set(29)                                            # L_Q0
        c.get(L_X + dr)
        if arith:
            c.i64(w - 1)
            c.get(29)
            c.get(29)
            c.i64(w - 1)
            c.op(0x56)                                       # i64.gt_u
            c.op(0x1b)
            c.op(0xa7)                                       # i32.wrap
            self.v(op)
        else:
            c.get(29)
            c.op(0xa7)
            self.v(op)
            self.vconst([0] * 16)
            c.get(29)
            c.i64(w)
            c.op(0x54)                                       # i64.lt_u
            c.op(0x1c, 0x01, V128)                           # select v128
        c.set(L_X + dr)

    def comis(self, i, m):
        from x86_to_wasm import L_FT0, L_FT1, L_FA, L_FB, L_FR, L_T2, F64_PROMOTE
        c, o = self.c, i.operands
        dbl = m.endswith("sd")
        p = self.prod.get(i.address)
        if not self.used(p):
            return
        self.fsrc(i, o[0], dbl)
        if not dbl:
            c.op(F64_PROMOTE)
        c.set(L_FT0)
        self.fsrc(i, o[1], dbl)
        if not dbl:
            c.op(F64_PROMOTE)
        c.set(L_FT1)
        c.get(L_FT0)
        c.get(L_FT0)
        c.op(F64_NE)
        c.get(L_FT1)
        c.get(L_FT1)
        c.op(F64_NE, 0x72)                                   # or
        c.set(L_T2)
        c.get(L_FT0)
        c.get(L_FT1)
        c.op(F64_LT)
        c.get(L_T2)
        c.op(0x72)
        c.set(L_FA)
        c.get(L_FT0)
        c.get(L_FT1)
        c.op(F64_EQ)
        c.get(L_T2)
        c.op(0x72)
        c.set(L_FB)
        c.get(L_T2)
        c.set(L_FR)
        self.spill(p)

    def cmpp(self, i, m, dr):
        c, o = self.c, i.operands
        pred, suf = m[3:-2], m[-2:]
        dbl = suf in ("pd", "sd")
        if pred not in CMPP:
            raise Unsupported([m])
        if suf in ("ps", "pd"):
            c.get(L_X + dr)
            c.set(L_VA)
            self.vsrc(i, o[1])
            c.set(L_VB)
            k = 1 if dbl else 0
            if pred in ("unord", "ord"):
                q = FCMP["neq" if pred == "unord" else "eq"][k]
                c.get(L_VA)
                c.get(L_VA)
                self.v(q)
                c.get(L_VB)
                c.get(L_VB)
                self.v(q)
                self.v(S["or_"] if pred == "unord" else S["and_"])
            else:
                base = pred[1:] if pred in ("nlt", "nle") else pred
                c.get(L_VA)
                c.get(L_VB)
                self.v(FCMP[base][k])
                if pred in ("nlt", "nle"):
                    self.v(S["not_"])
            c.set(L_X + dr)
            return
        from x86_to_wasm import L_FT0, L_FT1
        a, b = (L_FT0, L_FT1) if dbl else (L_SA, L_SB)
        c.get(L_X + dr)
        self.v(S["f64x2_extract"] if dbl else S["f32x4_extract"], 0)
        c.set(a)
        self.fsrc(i, o[1], dbl)
        c.set(b)
        c.get(L_X + dr)
        if dbl:
            c.i64(0)
        else:
            c.i32(0)
        EQ_, NE_, LT_, LE_ = (F64_EQ, F64_NE, F64_LT, F64_LE) if dbl else (F32_EQ, F32_NE, F32_LT, F32_LE)
        if pred in ("unord", "ord"):
            c.get(a)
            c.get(a)
            c.op(NE_ if pred == "unord" else EQ_)
            c.get(b)
            c.get(b)
            c.op(NE_ if pred == "unord" else EQ_)
            c.op(0x72 if pred == "unord" else 0x71)
        else:
            base = pred[1:] if pred in ("nlt", "nle") else pred
            c.get(a)
            c.get(b)
            c.op({"eq": EQ_, "neq": NE_, "lt": LT_, "le": LE_}[base])
            if pred in ("nlt", "nle"):
                c.op(0x45)                                   # i32.eqz
        if dbl:
            c.op(0xad, 0x7d)                                 # i64.extend_i32_u; 0 - x: all ones when true
            self.v(S["i64x2_replace"], 0)
        else:
            c.op(0x6b)
            self.v(S["i32x4_replace"], 0)
        c.set(L_X + dr)

    # -- conversions -------------------------------------------------------------------------------------------------
    def f2i(self, mode):
        """f64 on the stack -> i32: round (trunc, or MXCSR.RC), 0x80000000 for NaN or out of int32 range."""
        from x86_to_wasm import L_FT1, F64_TRUNC, F64_NEAREST, F64_FLOOR, F64_CEIL
        c = self.c
        if mode == "trunc":
            c.op(F64_TRUNC)
        else:
            c.set(L_DR)
            c.get(L_DR)
            c.op(F64_NEAREST)
            c.set(L_FT1)
            for rc, op in ((1, F64_FLOOR), (2, F64_CEIL), (3, F64_TRUNC)):
                c.get(L_DR)
                c.op(op)
                c.get(L_FT1)
                c.gget(self.mod.G_MX)
                c.i32(13)
                c.op(0x76)                                   # shr_u
                c.i32(3)
                c.op(0x71)
                c.i32(rc)
                c.op(0x46, 0x1b)                             # eq, select
                c.set(L_FT1)
            c.get(L_FT1)
        c.set(L_DR)
        c.get(L_DR)
        c.f64(0.0)
        c.get(L_DR)
        c.f64(-2147483648.0)
        c.op(0x66)                                           # f64.ge
        c.get(L_DR)
        c.f64(2147483648.0)
        c.op(0x63, 0x71)                                     # f64.lt, and
        c.set(self._ok())
        c.get(self._ok())
        c.op(0x1b, 0xaa)                                     # select, i32.trunc_f64_s (in range: cannot trap)
        c.i32(0x80000000)
        c.get(self._ok())
        c.op(0x1b)

    def _ok(self):
        from x86_to_wasm import L_T2
        return L_T2

    def promote_fix(self):
        """f32 on the stack -> f64, NaN quieted with its payload (QEMU float32_to_float64)."""
        c = self.c
        c.tee(L_SA)
        c.op(0xbb)                                           # f64.promote_f32
        c.tee(L_DR)
        c.get(L_DR)
        c.op(F64_NE, 0x04, 0x40)
        c.get(L_SA)
        c.op(0xbc)                                           # i32.reinterpret_f32
        c.set(self._ok())
        c.get(self._ok())
        c.i32(31)
        c.op(0x76, 0xad)                                     # shr_u, i64.extend_i32_u
        c.i64(63)
        c.op(0x86)                                           # i64.shl
        c.i64(0x7ff8000000000000)
        c.op(0x84)                                           # i64.or
        c.get(self._ok())
        c.i32(0x7fffff)
        c.op(0x71, 0xad)
        c.i64(29)
        c.op(0x86, 0x84, 0xbf)                               # shl, or, f64.reinterpret_i64
        c.set(L_DR)
        c.op(0x0b)
        c.get(L_DR)

    def demote_fix(self):
        """f64 on the stack -> f32, NaN quieted with the top of its payload (QEMU float64_to_float32)."""
        from x86_to_wasm import L_FT0
        c = self.c
        c.tee(L_FT0)
        c.op(0xb6)                                           # f32.demote_f64
        c.tee(L_SR)
        c.get(L_SR)
        c.op(F32_NE, 0x04, 0x40)
        c.get(L_FT0)
        c.op(0xbd)                                           # i64.reinterpret_f64
        c.set(29)
        c.get(29)
        c.i64(63)
        c.op(0x88, 0xa7)                                     # i64.shr_u, wrap
        c.i32(31)
        c.op(0x74)                                           # shl
        c.i32(0x7fc00000)
        c.op(0x72)
        c.get(29)
        c.i64(29)
        c.op(0x88, 0xa7)
        c.i32(0x7fffff)
        c.op(0x71, 0x72, 0xbe)                               # and, or, f32.reinterpret_i32
        c.set(L_SR)
        c.op(0x0b)
        c.get(L_SR)

    def cvt(self, i, m, dr):
        c, o = self.c, i.operands
        if m in ("cvtsi2ss", "cvtsi2sd"):
            c.get(L_X + dr)
            self.rd(i, o[1], 32)
            c.op(0xb7 if m.endswith("sd") else 0xb2)         # f64/f32.convert_i32_s
            self.v(S["f64x2_replace"] if m.endswith("sd") else S["f32x4_replace"], 0)
            c.set(L_X + dr)
            return
        if m in ("cvttss2si", "cvttsd2si", "cvtss2si", "cvtsd2si"):
            dbl = "sd" in m

            def val():
                self.fsrc(i, o[1], dbl)
                if not dbl:
                    c.op(0xbb)
                self.f2i("trunc" if m.startswith("cvtt") else "rc")
            self.wr(i, o[0], val, 32)
            return
        if m == "cvtss2sd":
            c.get(L_X + dr)
            self.fsrc(i, o[1], False)
            self.promote_fix()
            self.v(S["f64x2_replace"], 0)
            c.set(L_X + dr)
            return
        if m == "cvtsd2ss":
            c.get(L_X + dr)
            self.fsrc(i, o[1], True)
            self.demote_fix()
            self.v(S["f32x4_replace"], 0)
            c.set(L_X + dr)
            return
        if m == "cvtdq2ps" or m == "cvtdq2pd":
            self.vsrc(i, o[1])
            self.v(S["f32x4_convert_i32x4_s"] if m == "cvtdq2ps" else S["f64x2_convert_low_i32x4_s"])
            c.set(L_X + dr)
            return
        if m == "cvttps2dq":
            self.vsrc(i, o[1])
            c.tee(L_VA)
            self.v(S["i32x4_trunc_sat_f32x4_s"])
            c.i32(0x80000000)
            self.v(S["i32splat"])
            c.get(L_VA)
            self.vconst(struct.pack("<f", -2147483648.0) * 4)
            self.v(0x46)                                     # f32x4.ge
            c.get(L_VA)
            self.vconst(struct.pack("<f", 2147483648.0) * 4)
            self.v(0x43)                                     # f32x4.lt
            self.v(S["and_"])
            self.v(S["bitselect"])
            c.set(L_X + dr)
            return
        # per-lane scalar forms: cvtps2pd, cvtpd2ps, cvtps2dq, cvtpd2dq, cvttpd2dq
        self.vsrc(i, o[1])
        c.set(L_VA)
        if m == "cvtps2pd":
            c.get(L_VA)          # placeholder vector, both lanes replaced
            for k in range(2):
                c.get(L_VA)
                self.v(S["f32x4_extract"], k)
                self.promote_fix()
                self.v(S["f64x2_replace"], k)
        elif m == "cvtpd2ps":
            self.vconst([0] * 16)
            for k in range(2):
                c.get(L_VA)
                self.v(S["f64x2_extract"], k)
                self.demote_fix()
                self.v(S["f32x4_replace"], k)
        elif m == "cvtps2dq":
            c.get(L_VA)
            for k in range(4):
                c.get(L_VA)
                self.v(S["f32x4_extract"], k)
                c.op(0xbb)
                self.f2i("rc")
                self.v(S["i32x4_replace"], k)
        elif m in ("cvtpd2dq", "cvttpd2dq"):
            self.vconst([0] * 16)
            for k in range(2):
                c.get(L_VA)
                self.v(S["f64x2_extract"], k)
                self.f2i("trunc" if m == "cvttpd2dq" else "rc")
                self.v(S["i32x4_replace"], k)
        else:
            raise Unsupported([m])
        c.set(L_X + dr)


def helpers(F_NAN32, obj=False):
    """bodies of nan32, nan64, fixps, fixpd (function F_NAN32 .. F_NAN32 + 3); obj: [(body, relocs, base)]."""
    from x86_to_wasm import Code, uleb
    out = []
    for w in (32, 64):
        c = Code()
        if w == 32:
            ABS, INF, Q, FR, DEF = 0x7fffffff, 0x7f800000, 0x400000, 0x7fffff, 0xffc00000
            AND, OR, GTU, NE_, GES, EQZ = 0x71, 0x72, 0x4b, 0x47, 0x4e, 0x45
            K = c.i32
        else:
            ABS, INF, Q, FR, DEF = (1 << 63) - 1, 0x7ff0000000000000, 1 << 51, (1 << 52) - 1, 0xfff8000000000000
            AND, OR, GTU, NE_, GES, EQZ = 0x83, 0x84, 0x56, 0x52, 0x59, 0x50

            def K(v):
                c.i64(v - (1 << 64) if v >= 1 << 63 else v)
        for x, loc in ((0, 2), (1, 3)):
            c.get(x)
            K(ABS)
            c.op(AND)
            K(INF)
            c.op(GTU)
            c.set(loc)
        c.get(2)
        c.get(3)
        c.op(0x72, 0x45, 0x04, 0x40)          # !(na|nb): default NaN
        K(DEF)
        c.op(0x0f, 0x0b)
        for keep, other in ((0, 3), (1, 2)):  # only one NaN: it, quieted
            c.get(other)
            c.op(0x45, 0x04, 0x40)
            c.get(keep)
            K(Q)
            c.op(OR, 0x0f, 0x0b)
        c.get(0)                              # QNaN beats SNaN
        K(Q)
        c.op(AND)
        c.get(1)
        K(Q)
        c.op(AND, NE_, 0x04, 0x40)
        c.get(0)
        c.get(1)
        c.get(0)
        K(Q)
        c.op(AND)
        if w == 64:
            c.op(EQZ, 0x45)
        c.op(0x1b)
        K(Q)
        c.op(OR, 0x0f, 0x0b)
        for x, y in ((0, 1), (1, 0)):         # larger significand
            c.get(x)
            K(FR)
            c.op(AND)
            c.get(y)
            K(FR)
            c.op(AND, GTU, 0x04, 0x40)
            c.get(x)
            K(Q)
            c.op(OR, 0x0f, 0x0b)
        c.get(0)                              # tie: the positive one
        c.get(1)
        c.get(0)
        K(0)
        c.op(GES, 0x1b)
        K(Q)
        c.op(OR, 0x0b)
        body = uleb(1) + uleb(2) + bytes([0x7f]) + bytes(c.b)
        out.append((uleb(len(body)) + body, [], 0))
    for w, f in ((32, F_NAN32), (64, F_NAN32 + 1)):
        c = Code()
        if obj:
            c.rel = []
        n, ex, rp = (4, 0x1b, 0x1c) if w == 32 else (2, 0x1d, 0x1e)
        for k in range(n):
            c.get(2)
            for x in (0, 1):
                c.get(x)
                c.b += bytes([0xfd]) + uleb(ex) + bytes([k])
            c.call(f)
            c.get(2)
            c.b += bytes([0xfd]) + uleb(ex) + bytes([k])
            c.get(2)
            c.b += bytes([0xfd]) + uleb(ex) + bytes([k])
            if w == 32:
                c.i32(0x7fffffff)
                c.op(0x71)
                c.i32(0x7f800000)
                c.op(0x4b)
            else:
                c.i64((1 << 63) - 1)
                c.op(0x83)
                c.i64(0x7ff0000000000000)
                c.op(0x56)
            c.op(0x1b)
            c.b += bytes([0xfd]) + uleb(rp) + bytes([k])
            c.set(2)
        c.get(2)
        c.op(0x0b)
        body = uleb(0) + bytes(c.b)
        out.append((uleb(len(body)) + body, c.rel or [], len(uleb(len(body))) + 1))
    return out if obj else [x[0] for x in out]


def _uleb(n):
    from x86_to_wasm import uleb
    return uleb(n)


def _G():
    """the guest base of the emitter module actually running (x86_to_wasm as a script is __main__)."""
    import sys
    m = sys.modules.get("x86_to_wasm")
    main = sys.modules.get("__main__")
    return (main if hasattr(main, "FnCompiler") else m).G
