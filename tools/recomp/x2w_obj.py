#!/usr/bin/env python3
"""Relocatable wasm object (.o) from the direct x86 -> wasm emitter, linkable by wasm-ld / emcc with host C and C-lifted
fallback functions (lift.py) under the host Ctx ABI (host/rt.h, RN_GUARD).

Inside the object, direct functions keep the register ABI of x86_to_wasm.py (x2w_<va>: eax..edi, ST0, ST1 ->
ret, eax..edi, ST0) and call each other with plain `call` / `return_call`. At the edges:
  - f_<va>(Ctx *c): exported wrapper with the C lifter's name and ABI, so C code (fallback shards, host dispatch) calls a
    direct function exactly as it calls a lifted one. It loads eax..edi and the ST args from the Ctx, points the
    object's globals at it (CTX, XB = &c->xmm, FS = c->fs, FCW = c->fcw), runs x2w_<va>, stores the registers,
    c->ret and the ST0 result back.
  - a direct call to a C function (--cfuncs) goes through a per-callee thunk: registers and ST args into the Ctx,
    f_<va>(ctx) (undefined symbol, resolved by wasm-ld), registers, c->ret and ST0 back.
  - an indirect call / jump looks the target up in the object's hash table (data segment, function table slots filled
    by R_WASM_TABLE_INDEX_I32) and return_call_indirects; a miss goes to rn_call(Ctx *, target) the same way.
XMM state is c->xmm itself (XB), so no copy at the edges. MXCSR stays in the object global MX (C keeps rn_mxcsr): not
synced at the edges (UNKNOWN for code that changes MXCSR and crosses the boundary).

Usage: x2w_obj.py --funcs a,b|file --cfuncs c,d|file --base 0xf9ff0000 --out x.o [--report r.json]
"""
import argparse
import json
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lift  # noqa: E402
import x86_to_wasm as X  # noqa: E402
import x2w_sse  # noqa: E402
from x86_to_wasm import uleb, sleb, vec, name, pad5, Code, I32, I64, F64, Unsupported  # noqa: E402

# Ctx field offsets on wasm32 (host/rt.h); the harness _Static_asserts the same numbers.
OFF = dict(r=0, ret=40, fs=56, fcw=92, ftop=100, ftag=104, st=112, xmm=256)
G_FS, G_H, G_FCW, G_MX, G_XB, G_CTX = range(6)
R_FUNC, R_TABLE_I32, R_MEM_LEB, R_TYPE, R_GLOBAL, R_TABLE_NUM = 0, 2, 3, 6, 7, 20
ADDEND = {3, 4, 5, 8, 9}
LOAD32, STORE32, F64LOAD, F64STORE = 0x28, 0x36, 0x2b, 0x39


def ld(c, off, op=LOAD32, align=2):
    c.b.append(op)
    c.b += bytes([align]) + uleb(off)


class Obj:
    def __init__(self, L, entries, cfuncs, base):
        X.G = base
        self.L, self.entries, self.cfuncs = L, list(entries), [t for t in cfuncs if t not in set(entries)]
        mod = self.mod = X.Module(L)
        mod.obj = True
        self.imports = [("rn_call", 2)] + [(m if m != "exp2m1" else "x2w_exp2m1", 5 if X.MATH_ARITY.get(m) == 2 else 4)
                                           for m in X.MATH] + [("f_%x" % t, 3) for t in self.cfuncs]
        NI = len(self.imports)
        mod.F_MISS = 0
        mod.F_MATH = {m: 1 + k for k, m in enumerate(X.MATH)}
        self.cimp = {t: 1 + len(X.MATH) + k for k, t in enumerate(self.cfuncs)}
        n = len(self.entries)
        mod.index = {e: NI + k for k, e in enumerate(self.entries)}
        mod.F_ICALL = NI + n
        mod.F_NAN32, mod.F_NAN64, mod.F_FIXPS, mod.F_FIXPD = range(NI + n + 1, NI + n + 5)
        self.F_DYN = NI + n + 5
        mod.thunk = {t: self.F_DYN + 1 + k for k, t in enumerate(self.cfuncs)}
        self.F_WRAP0 = self.F_DYN + 1 + len(self.cfuncs)
        mod.G_FS, mod.G_H, mod.G_FCW, mod.G_MX, mod.G_XB = G_FS, G_H, G_FCW, G_MX, G_XB

    # -- function bodies ---------------------------------------------------------------------------------------------
    def compile(self):
        self.funcs = []          # (type index, entry bytes, [(offset in entry, rtype, (space, k), addend)], symbol name, flags)
        self.status, self.ninsn, self.sig = {}, {}, {}
        stub = uleb(0) + bytes([X.UNREACHABLE, X.END])
        for e in self.entries:
            try:
                fc, body = X.compile_fn(self.mod, e)
                rel = [(fc.rel_base + o, t, s, 0) for o, t, s in fc.c.rel]
                self.status[e] = "ok-approx" if fc.approx else "ok"
                self.ninsn[e] = fc.ninsn
            except Unsupported as ex:
                body, rel = uleb(len(stub)) + stub, []
                self.status[e] = ex.args[0]
                self.ninsn[e] = 0
            self.sig[e] = self.mod.x87sig(e) or (0, 0)
            self.funcs.append((0, body, rel, "x2w_%x" % e, 2))
        self.funcs.append((1,) + self.icall() + ("x2w_icall", 2))
        for k, (b, rel, base) in enumerate(x2w_sse.helpers(self.mod.F_NAN32, obj=True)):
            self.funcs.append(((6, 7, 8, 8)[k], b, [(base + o, t, s, 0) for o, t, s in rel],
                               ("x2w_nan32", "x2w_nan64", "x2w_fixps", "x2w_fixpd")[k], 2))
        self.funcs.append((1,) + self.thunk(None) + ("x2w_dyn", 2))
        for t in self.cfuncs:
            self.funcs.append((0,) + self.thunk(t) + ("x2w_to_%x" % t, 2))
        for e in self.entries:
            self.funcs.append((3,) + self.wrapper(e) + ("f_%x" % e, 0))

    def finish(self, c, locs):
        body = locs + bytes(c.b)
        pre = uleb(len(body))
        base = len(pre) + len(locs)
        return pre + body, [(base + r[0], r[1], r[2], r[3] if len(r) > 3 else 0) for r in c.rel]

    def icall(self):
        """(target, eax..edi, ST0, ST1): hash lookup -> return_call_indirect; miss -> x2w_dyn (rn_call)."""
        n = len(self.entries)
        bits = max(4, (2 * n).bit_length())
        size = 1 << bits
        self.ht_size = size
        slots = {}
        for k, e in enumerate(self.entries):
            h = ((e * 2654435761) & 0xffffffff) >> (32 - bits)
            while h in slots:
                h = (h + 1) & (size - 1)
            slots[h] = e
        self.ht = slots
        ic = Code()
        ic.rel = []
        ic.get(0)
        ic.i32(2654435761)
        ic.op(X.MUL)
        ic.i32(32 - bits)
        ic.op(X.SHR_U)
        ic.set(11)
        ic.op(X.LOOP, 0x40)
        ic.get(11)
        ic.i32(3)
        ic.op(X.SHL)
        ic.tee(12)
        ic.b += bytes([LOAD32, 2])
        ic.rel.append((len(ic.b), R_MEM_LEB, ("d", 0), 0))
        ic.b += pad5(0)
        ic.tee(13)
        ic.op(X.EQZ, X.IF, 0x40)
        for r in range(11):
            ic.get(r)
        ic.call(self.F_DYN, True)
        ic.op(X.END)
        ic.get(13)
        ic.get(0)
        ic.op(X.EQ, X.IF, 0x40)
        for r in range(1, 11):
            ic.get(r)
        ic.get(12)
        ic.b += bytes([LOAD32, 2])
        ic.rel.append((len(ic.b), R_MEM_LEB, ("d", 0), 4))
        ic.b += pad5(0)
        ic.op(X.RET_CALL_IND)
        ic.rel.append((len(ic.b), R_TYPE, ("t", 0), 0))
        ic.b += pad5(0)
        ic.rel.append((len(ic.b), R_TABLE_NUM, ("T", 0), 0))
        ic.b += pad5(0)
        ic.op(X.END)
        ic.get(11)
        ic.i32(1)
        ic.op(X.ADD)
        ic.i32(size - 1)
        ic.op(X.AND)
        ic.set(11)
        ic.br(0)
        ic.op(X.END, X.UNREACHABLE, X.END)
        return self.finish(ic, uleb(1) + uleb(3) + bytes([I32]))

    def thunk(self, t):
        """direct -> C. t None: dynamic (param 0 = target, through rn_call); else the C function f_<t>."""
        c = Code()
        c.rel = []
        p = 1 if t is None else 0                  # first register param
        CTX, TOP = p + 10, p + 11                  # locals
        sig = None if t is None else self.mod.x87sig(t)
        c.gget(G_CTX)
        c.set(CTX)
        for r in range(8):
            c.get(CTX)
            c.get(p + r)
            ld(c, OFF["r"] + 4 * r, STORE32)
        c.get(CTX)
        c.gget(G_FCW)
        ld(c, OFF["fcw"], STORE32)
        nin = sig[0] if sig else 0
        for k in reversed(range(nin)):             # ST1 first, then ST0 on top
            self.fpush(c, CTX, lambda k=k: c.get(p + 8 + k))
        c.get(CTX)
        ld(c, OFF["ftop"])
        c.set(TOP)
        if t is None:
            c.get(CTX)
            c.get(0)
            c.call(0)                              # rn_call(ctx, target)
        else:
            c.get(CTX)
            c.call(self.cimp[t])
        c.get(CTX)
        ld(c, OFF["ret"])
        for r in range(8):
            c.get(CTX)
            ld(c, OFF["r"] + 4 * r)
        # ST0 result: the callee pushed one (known signature, or the dynamic stack grew)
        if sig is not None and sig[1] == 0:
            c.f64(0.0)
        else:
            if sig is None:
                c.get(CTX)
                ld(c, OFF["ftop"])
                c.get(TOP)
                c.i32(nin)
                c.op(X.ADD)
                c.i32(7)
                c.op(X.AND)
                c.op(X.NE, X.IF, F64)
            self.fpop(c, CTX)
            if sig is None:
                c.op(X.ELSE)
                c.f64(0.0)
                c.op(X.END)
        c.get(CTX)
        ld(c, OFF["fcw"])
        c.gset(G_FCW)
        c.op(X.END)
        return self.finish(c, uleb(1) + uleb(2) + bytes([I32]))

    def fpush(self, c, CTX, value):
        """Ctx x87 push (host/rt.h fpush without the overflow check)."""
        c.get(CTX)
        c.get(CTX)
        ld(c, OFF["ftop"])
        c.i32(1)
        c.op(X.SUB)
        c.i32(7)
        c.op(X.AND)
        ld(c, OFF["ftop"], STORE32)
        c.get(CTX)                                  # st[ftop] = v
        c.get(CTX)
        ld(c, OFF["ftop"])
        c.i32(3)
        c.op(X.SHL)
        c.op(X.ADD)
        value()
        ld(c, OFF["st"], F64STORE, 3)
        c.get(CTX)                                  # ftag |= 1 << ftop
        c.get(CTX)
        ld(c, OFF["ftag"])
        c.i32(1)
        c.get(CTX)
        ld(c, OFF["ftop"])
        c.op(X.SHL, X.OR)
        ld(c, OFF["ftag"], STORE32)

    def fpop(self, c, CTX):
        """push st[ftop] and pop it from the Ctx stack."""
        c.get(CTX)
        c.get(CTX)
        ld(c, OFF["ftop"])
        c.i32(3)
        c.op(X.SHL)
        c.op(X.ADD)
        ld(c, OFF["st"], F64LOAD, 3)
        c.get(CTX)                                  # ftag &= ~(1 << ftop)
        c.get(CTX)
        ld(c, OFF["ftag"])
        c.i32(1)
        c.get(CTX)
        ld(c, OFF["ftop"])
        c.op(X.SHL)
        c.i32(-1)
        c.op(X.XOR, X.AND)
        ld(c, OFF["ftag"], STORE32)
        c.get(CTX)
        c.get(CTX)
        ld(c, OFF["ftop"])
        c.i32(1)
        c.op(X.ADD)
        c.i32(7)
        c.op(X.AND)
        ld(c, OFF["ftop"], STORE32)

    def wrapper(self, e):
        """f_<e>(Ctx *c): C ABI entry of the direct function e."""
        c = Code()
        c.rel = []
        CTX, RES, ST0 = 0, 1, 10                   # locals: 9 i32 results (ret, eax..edi), f64 ST0 result
        nin, nout = self.sig[e]
        c.get(CTX)
        c.gset(G_CTX)
        c.get(CTX)
        c.i32(OFF["xmm"])
        c.op(X.ADD)
        c.gset(G_XB)
        c.get(CTX)
        ld(c, OFF["fs"])
        c.gset(G_FS)
        c.get(CTX)
        ld(c, OFF["fcw"])
        c.gset(G_FCW)
        for r in range(8):
            c.get(CTX)
            ld(c, OFF["r"] + 4 * r)
        for k in range(2):                          # ST0, ST1 = st[ftop], st[ftop + 1]
            c.get(CTX)
            c.get(CTX)
            ld(c, OFF["ftop"])
            if k:
                c.i32(1)
                c.op(X.ADD)
                c.i32(7)
                c.op(X.AND)
            c.i32(3)
            c.op(X.SHL)
            c.op(X.ADD)
            ld(c, OFF["st"], F64LOAD, 3)
        for _ in range(nin):
            self.fpop(c, CTX)
            c.op(X.DROP)
        c.call(self.mod.index[e])
        c.set(ST0)
        for r in range(8, -1, -1):
            c.set(RES + r)
        for r in range(8):
            c.get(CTX)
            c.get(RES + 1 + r)
            ld(c, OFF["r"] + 4 * r, STORE32)
        c.get(CTX)
        c.get(RES)
        ld(c, OFF["ret"], STORE32)
        if nout:
            self.fpush(c, CTX, lambda: c.get(ST0))
        c.get(CTX)
        c.gget(G_FCW)
        ld(c, OFF["fcw"], STORE32)
        c.op(X.END)
        return self.finish(c, uleb(2) + uleb(9) + bytes([I32]) + uleb(1) + bytes([F64]))

    # -- object file -------------------------------------------------------------------------------------------------
    def emit(self):
        R = vec([bytes([I32])] * 9 + [bytes([F64])])
        types = [
            b"\x60" + vec([bytes([I32])] * 8 + [bytes([F64])] * 2) + R,        # 0 direct
            b"\x60" + vec([bytes([I32])] * 9 + [bytes([F64])] * 2) + R,        # 1 icall / dyn thunk
            b"\x60" + vec([bytes([I32])] * 2) + b"\x00",                        # 2 rn_call(ctx, target)
            b"\x60" + vec([bytes([I32])]) + b"\x00",                            # 3 f_<va>(ctx)
            b"\x60" + vec([bytes([F64])]) + vec([bytes([F64])]),                # 4
            b"\x60" + vec([bytes([F64])] * 2) + vec([bytes([F64])]),            # 5
            b"\x60" + vec([bytes([I32])] * 2) + vec([bytes([I32])]),            # 6 nan32
            b"\x60" + vec([bytes([I64])] * 2) + vec([bytes([I64])]),            # 7 nan64
            b"\x60" + vec([bytes([0x7b])] * 3) + vec([bytes([0x7b])]),          # 8 fixps/fixpd
        ]
        imports = [name("env") + name(nm) + b"\x00" + uleb(t) for nm, t in self.imports]
        imports.append(name("env") + name("__linear_memory") + b"\x02\x00" + uleb(0))
        imports.append(name("env") + name("__indirect_function_table") + b"\x01\x70\x00" + uleb(0))
        NI = len(self.imports)
        sections, secid = [], []

        def sec(sid, payload, nm=None):
            if nm is not None:
                payload = name(nm) + payload
            secid.append(nm or sid)
            sections.append(bytes([sid]) + uleb(len(payload)) + payload)

        sec(1, vec(types))
        sec(2, vec(imports))
        sec(3, vec([uleb(f[0]) for f in self.funcs]))
        gl = [(I32, X.s32(v)) for v in (0, 0x811c9dc5, 0x27f, 0x1f80, X.XB, 0)]   # fs, h, fcw, mxcsr, xb, ctx
        sec(6, vec([bytes([t, 1]) + b"\x41" + sleb(v) + b"\x0b" for t, v in gl]))
        # code
        code_rel, payload, off = [], bytearray(uleb(len(self.funcs))), None
        for f in self.funcs:
            off = len(payload)
            for o, t, s, a in f[2]:
                code_rel.append((t, off + o, s, a))
            payload += f[1]
        sec(10, bytes(payload))
        code_idx = len(sections) - 1
        # data: the icall hash table (guest address, function table slot)
        ht = bytearray(8 * self.ht_size)
        data_rel = []
        hdr = b"\x00\x41\x00\x0b" + uleb(len(ht))
        dbase = len(uleb(1)) + len(hdr)
        for h, e in self.ht.items():
            struct.pack_into("<I", ht, 8 * h, e)
            data_rel.append((R_TABLE_I32, dbase + 8 * h + 4, ("f", self.mod.index[e]), 0))
        sec(11, vec([hdr + bytes(ht)]))
        data_idx = len(sections) - 1
        # symbols: functions in index order, then globals, the table, the data segment
        syms, fsym = [], {}
        for k, (nm, _) in enumerate(self.imports):
            fsym[k] = len(syms)
            syms.append(b"\x00" + uleb(0x10) + uleb(k))
        for k, f in enumerate(self.funcs):
            fsym[NI + k] = len(syms)
            syms.append(b"\x00" + uleb(f[4]) + uleb(NI + k) + name(f[3]))
        gsym = {}
        for k, nm in enumerate(("x2w_fs", "x2w_h", "x2w_fcw", "x2w_mxcsr", "x2w_xb", "x2w_ctx")):
            gsym[k] = len(syms)
            syms.append(b"\x02" + uleb(2) + uleb(k) + name(nm))
        tsym = len(syms)
        syms.append(b"\x05" + uleb(0x10) + uleb(0))
        dsym = len(syms)
        syms.append(b"\x01" + uleb(2) + name("x2w_ht") + uleb(0) + uleb(0) + uleb(len(ht)))

        def sub(k, payload):
            return bytes([k]) + uleb(len(payload)) + payload
        linking = uleb(2) + sub(5, vec([name(".rodata.x2w_ht") + uleb(3) + uleb(0)])) + sub(8, vec(syms))
        sec(0, linking, "linking")

        def relsec(target, rels):
            out = []
            for t, o, s, a in sorted(rels, key=lambda r: r[1]):
                sp, k = s
                idx = {"f": lambda: fsym[k], "g": lambda: gsym[k], "d": lambda: dsym, "T": lambda: tsym,
                       "t": lambda: k}[sp]()
                out.append(bytes([t]) + uleb(o) + uleb(idx) + (sleb(a) if t in ADDEND else b""))
            return uleb(target) + vec(out)
        sec(0, relsec(code_idx, code_rel), "reloc.CODE")
        sec(0, relsec(data_idx, data_rel), "reloc.DATA")
        feats = ["simd128", "tail-call", "multivalue", "mutable-globals", "sign-ext", "nontrapping-fptoint",
                 "bulk-memory"]
        sec(0, vec([b"+" + name(f) for f in feats]), "target_features")
        return b"\x00asm\x01\x00\x00\x00" + b"".join(sections)


def read_list(s):
    if not s:
        return []
    return [int(x, 16) for x in (open(s).read().split() if os.path.exists(s) else s.split(","))]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--funcs", required=True)
    ap.add_argument("--cfuncs", default="")
    ap.add_argument("--base", default="0xf9ff0000")
    ap.add_argument("--out", required=True)
    ap.add_argument("--report")
    a = ap.parse_args()
    t0 = time.perf_counter()
    L = lift.Lifter(X.EXE, funcs=X.load_funcs())
    t1 = time.perf_counter()
    o = Obj(L, read_list(a.funcs), read_list(a.cfuncs), int(a.base, 16))
    o.compile()
    data = o.emit()
    t2 = time.perf_counter()
    open(a.out, "wb").write(data)
    ok = [e for e in o.entries if str(o.status[e]).startswith("ok")]
    rep = {"functions": len(o.entries), "ok": len(ok), "x86_insns_ok": sum(o.ninsn[e] for e in ok),
           "object_bytes": len(data), "emit_s": round(t2 - t1, 3), "lifter_init_s": round(t1 - t0, 3),
           "cfuncs": ["%x" % t for t in o.cfuncs],
           "x87sig": {"%x" % e: list(v) for e, v in o.sig.items() if v != (0, 0)},
           "unsupported": {"%x" % e: s for e, s in o.status.items() if not str(s).startswith("ok")}}
    if a.report:
        json.dump(rep, open(a.report, "w"))
    print(json.dumps({k: v for k, v in rep.items() if k != "x87sig"})[:2000])


if __name__ == "__main__":
    main()
