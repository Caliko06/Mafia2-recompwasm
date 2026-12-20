#!/usr/bin/env python3
"""Unicorn oracle for the direct emitter: run each function from a seeded state and record how it leaves.

Same layout as the wasm side (difftest.mjs): guest memory [0, 96 MiB), mapped mafia2.exe at 0x400000, a 1 MiB
pointer-rich heap at 0x5000000, stack at 0x5f00000 with return address 0xdead0000 and 64 seeded argument dwords,
fs base 0. A run ends on: return to 0xdead0000 (ret), entering code outside the module's functions (exit, with
target), a CPU fault (fault) or 5M instructions (timeout, skipped). Recorded: exit kind/target, eax..edi and md5 of
the regions a function can write (low 4 MiB, the image's writable sections, heap, stack).
Usage: difftest.py <module json from x86_to_wasm.py emit> <function list> <mapped.img> <out dir> [cases per fn]
"""
import hashlib
import math
import json
import os
import random
import struct
import sys

from unicorn import Uc, UcError, UC_ARCH_X86, UC_MODE_32, UC_HOOK_BLOCK, UC_PROT_ALL
from unicorn.x86_const import (UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX, UC_X86_REG_ESP,
                               UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI, UC_X86_REG_EIP,
                               UC_X86_REG_FPCW, UC_X86_REG_FPSW, UC_X86_REG_FPTAG, UC_X86_REG_FP7,
                               UC_X86_REG_XMM0, UC_X86_REG_MXCSR, UC_X86_REG_EFLAGS)

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import lift  # noqa: E402
import x86_to_wasm as X  # noqa: E402

REGS = [UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX, UC_X86_REG_ESP, UC_X86_REG_EBP,
        UC_X86_REG_ESI, UC_X86_REG_EDI]
MEM, HEAP, HSZ, ESP0, RET = 96 << 20, 0x5000000, 1 << 20, 0x5f00000, 0xdead0000
REGIONS = [(0, 0x400000), (0x1a8d000, 0x1cd7000), (HEAP, HEAP + HSZ), (0x5e00000, 0x6000000)]


X0 = []


def val(r):
    x = r.random()
    if x < 0.5:
        return HEAP + (r.getrandbits(20) & 0xffffc)
    if x < 0.75:
        return r.getrandbits(8)
    return r.getrandbits(32)


def xmm_seed(r):
    """one 128-bit value: each 64-bit half is two floats, one double or two raw dwords (pointers, bytes, bits)."""
    v = 0
    for h in range(2):
        k = r.random()
        if k < 0.35:
            q = int.from_bytes(struct.pack("<ff", r.uniform(-300, 300), r.choice([0.0, 1.0, -0.5, r.uniform(-4, 4)])), "little")
        elif k < 0.7:
            q = int.from_bytes(struct.pack("<d", r.choice([r.uniform(-1e4, 1e4), r.uniform(-7, 7), 0.5])), "little")
        else:
            q = val(r) | val(r) << 32
        v |= q << (64 * h)
    return v


def x80(mant, exp):
    """80-bit extended (explicit-integer-bit mantissa, sign|exponent) -> hex bits of the double (exact at PC=53)."""
    e, sign = exp & 0x7fff, -1.0 if exp & 0x8000 else 1.0
    if e == 0x7fff:
        return "nan" if mant & ((1 << 63) - 1) else struct.pack("<d", sign * float("inf")).hex()
    return struct.pack("<d", sign * math.ldexp(mant, e - 16383 - 63)).hex()


def main():
    status_json, flist, img_path, out = sys.argv[1:5]
    per = int(sys.argv[5]) if len(sys.argv) > 5 else 2
    global X0
    X0 = [int(x, 16) for x in os.environ.get("DT_X0", "").split(",") if x]
    if X0:
        per = len(X0)
    os.makedirs(out, exist_ok=True)
    mod_ok = [int(x, 16) for x in open(flist).read().split()]
    L = lift.Lifter(X.EXE, funcs=X.load_funcs())
    if L.base != 0x400000:
        raise SystemExit(f"{X.EXE}: image at {L.base:#x}; rebase it to 0x400000 (x2w/pe_rebase.py)")
    global REGIONS      # the image's writable sections (RN_EXE: any PE rebased to 0x400000, e.g. a GOG DLL)
    REGIONS = [REGIONS[0]] + [(L.base + sc.VirtualAddress, L.base + sc.VirtualAddress + sc.Misc_VirtualSize)
                              for sc in L.pe.sections if sc.Characteristics & 0x80000000] + REGIONS[2:]
    inside, called, own = set(), set(), {}
    foreign = json.load(open(status_json)).get("foreign", {})
    flags_in = json.load(open(status_json)).get("flags_in", {})
    cbody = {int(x, 16) for x in json.load(open(status_json)).get("cfuncs", [])}
    xm = X.Module(L)
    for e in mod_ok:
        seen = L.body(e)[0]
        called.update(i.operands[0].imm for i in seen.values()
                      if i.mnemonic == "call" and i.operands and i.operands[0].type == 2)   # X86_OP_IMM
        if e in cbody:      # a C-lifted function (hybrid test): its body is L.body, jumps into called code included
            own[e] = set(seen.keys())
        else:               # the blocks the emitter compiled, nothing inlined past a foreign exit
            fc = X.FnCompiler(xm, e, foreign="%x" % e in foreign)
            fc.build()
            own[e] = {i.address for n in fc.rpo_list for i in fc.nodes[n]["insns"]}
        inside |= own[e]
    # a call target that is not a module function is outside even when another body overruns into it (jump-table
    # sweeps decode the next function, ICF tails): the wasm side calls it through miss(). The tested function's own
    # blocks stay inside (it may reach such a tail by a jump and compile it inline), see the hook.
    inside -= called - set(mod_ok)
    img = open(img_path, "rb").read()[:0x1d00000]
    hr = random.Random(1)
    heap = b"".join(struct.pack("<I", val(hr)) for _ in range(HSZ // 4))
    open(os.path.join(out, "heap.bin"), "wb").write(heap)
    uc = Uc(UC_ARCH_X86, UC_MODE_32)
    uc.mem_map(0, MEM, UC_PROT_ALL)
    zero = bytes(MEM)
    state = {}

    snips = {int(x, 16) for x in json.load(open(status_json)).get("snippets", [])}
    hit = set()

    def hook(uc, addr, size, _):
        if addr in snips and addr != state["f"]:
            hit.add(addr)
        if addr not in inside and addr not in state["own"]:      # wasm reaches miss(target): out of the module
            state["exit"] = addr
            uc.emu_stop()

    uc.hook_add(UC_HOOK_BLOCK, hook)
    cases, expect = [], []
    only = os.environ.get("DT_CASES")       # seed cases only for these (the list above still defines "inside")
    for e in ([int(x, 16) for x in open(only).read().split()] if only else mod_ok):
        for s in range(per):
            r = random.Random(e * 131 + s)
            regs = [val(r) for _ in range(8)]
            regs[4] = ESP0
            xmm = [xmm_seed(r) for _ in range(8)]
            if X0:      # DT_X0: case s gets xmm0's low double = X0[s] (edge inputs of SSE2 CRT cores)
                xmm[0] = (xmm[0] & ~((1 << 64) - 1)) | X0[s % len(X0)]
            stack = [RET] + [val(r) for _ in range(64)]
            # a function reading flags at entry gets random CF/PF/AF/ZF/SF/OF, in EFLAGS and in the flags home
            fl = [r.getrandbits(1) for _ in range(6)] if "%x" % e in flags_in else [0] * 6     # cf zf sf of pf af
            efl = 0x202 | fl[0] | fl[4] << 2 | fl[5] << 4 | fl[1] << 6 | fl[2] << 7 | fl[3] << 11
            uc.mem_write(0, zero)
            uc.mem_write(0x400000, img)
            uc.mem_write(HEAP, heap)
            uc.mem_write(ESP0, b"".join(struct.pack("<I", v) for v in stack))
            for k, v in enumerate(regs):
                uc.reg_write(REGS[k], v)
            uc.reg_write(UC_X86_REG_FPCW, 0x27f)    # the game's FCW: 53-bit precision, round to nearest
            uc.reg_write(UC_X86_REG_FPSW, 0)
            uc.reg_write(UC_X86_REG_FPTAG, 0xffff)
            uc.reg_write(UC_X86_REG_MXCSR, 0x1f80)
            uc.reg_write(UC_X86_REG_EFLAGS, efl)    # QEMU's fcomi keeps AF/SF/OF: no leak from the last case
            for k, v in enumerate(xmm):
                uc.reg_write(UC_X86_REG_XMM0 + k, v)
            state.update(exit=None, own=own[e], f=e)
            hit.clear()
            kind, target = None, None
            try:
                uc.emu_start(e, RET, count=5_000_000)
                pc = uc.reg_read(UC_X86_REG_EIP)
                if state["exit"] is not None:
                    kind, target = "exit", state["exit"]
                elif pc == RET:
                    kind = "ret"
                else:
                    kind = "timeout"
            except UcError as ex:
                pc = uc.reg_read(UC_X86_REG_EIP)
                kind, target = ("ret", None) if pc == RET else ("fault", str(ex))
            rec = {"f": e, "kind": kind}
            if kind in ("ret", "exit"):
                rec["target"] = target
                rec["regs"] = [uc.reg_read(x) for x in REGS]
                rec["xmm"] = [uc.reg_read(UC_X86_REG_XMM0 + k).to_bytes(16, "little").hex() for k in range(8)]
                h = hashlib.md5()
                for a, b in REGIONS:
                    r_ = bytearray(uc.mem_read(a, b - a))
                    if os.environ.get("DT_ABI") and a <= rec["regs"][4] < b:     # dead stack below the final ESP
                        r_[:rec["regs"][4] - a] = bytes(rec["regs"][4] - a)
                    h.update(bytes(r_))
                rec["md5"] = h.hexdigest()
                if str(len(expect)) in os.environ.get("DT_DUMP", "").split(","):     # debugging: the regions' bytes
                    open(os.path.join(out, "uc_%d.bin" % len(expect)), "wb").write(
                        b"".join(bytes(uc.mem_read(a, b - a)) for a, b in REGIONS))
                if kind == "ret" and (uc.reg_read(UC_X86_REG_FPSW) >> 11) & 7 == 7:   # one value left: ST0 result
                    rec["st0"] = x80(*uc.reg_read(UC_X86_REG_FP7))   # TOP=7: ST0 is physical FP7
            rec["hit"] = sorted("%x" % a for a in hit)
            cases.append({"f": e, "regs": regs, "stack": stack, "fl": fl,
                          "xmm": [v.to_bytes(16, "little").hex() for v in xmm]})
            expect.append(rec)
    json.dump({"cases": cases, "expect": expect, "regions": REGIONS, "heap": HEAP, "esp0": ESP0},
              open(os.path.join(out, "cases.json"), "w"))
    from collections import Counter
    print(Counter(x["kind"] for x in expect))


if __name__ == "__main__":
    main()
