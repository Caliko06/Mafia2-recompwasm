#!/usr/bin/env python3
"""Per-instruction differential check of the lifter against Unicorn (reference x86 CPU, test oracle only).

Lifts the named functions with lift.py, cuts the C the lifter emits for each instruction (the text between its
`L<addr>:;` label and the next), and runs that C and the same x86 bytes in Unicorn from identical random states:
GPRs (base registers point into a scratch page, index registers hold 0..7), xmm0..7 (normal floats plus 0, -0,
inf, NaN, denormals), flags, scratch memory and the patched image. GPRs, xmm, memory and cf/zf/sf/of/pf are compared
after the instruction. Control flow, calls, x87/MMX and string instructions are skipped (whole-function difftest.py
covers them). Needs unicorn, capstone, pefile:
  RN_TARGET=gog python tools/recomp/insn_diff.py [--image build/gog/img/mafia2.exe] [--cases 64] [--match xmm] 0x1463ae0 [0x...]
Prints one line per mismatching instruction, then the totals; exit 1 on any mismatch.
"""
import argparse, ctypes, os, random, re, struct, subprocess, sys, tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import target, lift
from lift_all import read_census
import capstone
from capstone import x86_const as X
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_PROT_ALL
from unicorn import x86_const as U

ROOT = target.ROOT
SCRATCH, SCRATCH_SZ = 0x20000000, 0x10000
ZERO = bytes(SCRATCH_SZ)
MEMSZ = SCRATCH + SCRATCH_SZ
GPR = [U.UC_X86_REG_EAX, U.UC_X86_REG_ECX, U.UC_X86_REG_EDX, U.UC_X86_REG_EBX,
       U.UC_X86_REG_ESP, U.UC_X86_REG_EBP, U.UC_X86_REG_ESI, U.UC_X86_REG_EDI]
CS_GPR = {X.X86_REG_EAX: 0, X.X86_REG_ECX: 1, X.X86_REG_EDX: 2, X.X86_REG_EBX: 3,
          X.X86_REG_ESP: 4, X.X86_REG_EBP: 5, X.X86_REG_ESI: 6, X.X86_REG_EDI: 7}
XMM = [getattr(U, f"UC_X86_REG_XMM{i}") for i in range(8)]
FLAGS = (("cf", 0), ("pf", 2), ("zf", 6), ("sf", 7), ("of", 11))
SKIP_GROUPS = {capstone.CS_GRP_JUMP, capstone.CS_GRP_CALL, capstone.CS_GRP_RET, capstone.CS_GRP_INT, capstone.CS_GRP_IRET}

DRIVER = r"""
#include <stdint.h>
#include <string.h>
#include <math.h>
#include "rt.h"
#include "sse_rt.h"
_Thread_local uint32_t rn_mxcsr = 0x1f80;
unsigned char rn_ref_unmapped[1 << 20];
%(bodies)s
typedef int (*T)(Ctx *);
static T tab[] = { %(tab)s };
int run(int i, uint32_t *r, int32_t *fl, uint8_t *x, uint8_t *mem, uint32_t memsz) {
    Ctx C; memset(&C, 0, sizeof C); Ctx *c = &C;
    memcpy(c->r, r, 32); c->mem = mem; c->memsz = memsz;
    c->cf = fl[0]; c->pf = fl[1]; c->zf = fl[2]; c->sf = fl[3]; c->of = fl[4]; c->df = 0; c->af = 0;
    memcpy(c->xmm, x, 128);
    int t = tab[i](c);
    memcpy(r, c->r, 32); memcpy(x, c->xmm, 128);
    fl[0] = c->cf; fl[1] = c->pf; fl[2] = c->zf; fl[3] = c->sf; fl[4] = c->of;
    return t;
}
"""
BODY = r"""
static int t_%(i)d(Ctx *c) {
uint32_t eax=c->r[0], ecx=c->r[1], edx=c->r[2], ebx=c->r[3], esp=c->r[4], ebp=c->r[5], esi=c->r[6], edi=c->r[7];
int cf=c->cf, zf=c->zf, sf=c->sf, of=c->of, pf=c->pf, df=c->df, af=c->af;
Xmm128 *xmm = c->xmm; (void)xmm;
uint8_t *const rn_m=c->mem; const uint32_t rn_sz=c->memsz-LOW; (void)rn_m; (void)rn_sz;
uint32_t ea=0,t1=0,t2=0,res=0,n=0,k=0; uint64_t u=0; int64_t w=0;
(void)ea;(void)t1;(void)t2;(void)res;(void)n;(void)k;(void)u;(void)w;(void)df;(void)af;
%(snippet)s
c->r[0]=eax; c->r[1]=ecx; c->r[2]=edx; c->r[3]=ebx; c->r[4]=esp; c->r[5]=ebp; c->r[6]=esi; c->r[7]=edi;
c->cf=cf; c->zf=zf; c->sf=sf; c->of=of; c->pf=pf;
return 0;
trap: return 1;
}
"""


def rand_f32(rng):
    k = rng.random()
    if k < 0.75:
        return struct.pack("<f", rng.uniform(-4, 4) * (10 ** rng.randint(-3, 3)))
    return rng.choice([struct.pack("<f", v) for v in (0.0, -0.0, 1.0, -1.0, float("inf"), -float("inf"))]
                      + [struct.pack("<I", v) for v in (0x7fc00000, 0xffc00000, 0x00000001, 0x807fffff, 0x7f7fffff)])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("funcs", nargs="+")
    ap.add_argument("--image", default=str(target.EXE))
    ap.add_argument("--cases", type=int, default=64)
    ap.add_argument("--keep", help="write the generated C here")
    ap.add_argument("--match", help="regex on 'mnemonic op_str': check only those instructions (e.g. xmm)")
    a = ap.parse_args()
    funcs = {addr: k for addr, k in read_census()}
    L = lift.Lifter(a.image, funcs=funcs)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32); md.detail = True
    tests, skipped = [], 0
    for f in (int(x, 16) for x in a.funcs):
        code = L.lift(f, lifted=set(funcs))
        parts = re.split(r"(?m)^L([0-9a-f]+):;\n", code)
        for k in range(1, len(parts), 2):
            va, snip = int(parts[k], 16), parts[k + 1]
            off = va - L.base
            ins = next(md.disasm(bytes(L.img[off:off + 16]), va), None)
            if ins is None or snip.count("{") != snip.count("}") or "goto L" in snip or "return" in snip \
                    or any(g in SKIP_GROUPS for g in ins.groups) or ins.mnemonic.startswith(("f", "rep", "stos", "lods", "cmps", "scas")) \
                    or (ins.mnemonic in ("movsb", "movsw", "movsd") and "xmm" not in ins.op_str) \
                    or "mm" in ins.op_str.replace("xmm", "") or "c->st" in snip or "c->mm" in snip or "rn_mxcsr" in snip:
                skipped += 1
                continue
            if a.match and not re.search(a.match, f"{ins.mnemonic} {ins.op_str}"):
                continue
            tests.append((f, ins, snip))
    if not tests or a.cases < 1:
        ap.error("no cases selected")
    if a.keep:
        return compare(a, tests, skipped, L, Path(a.keep).resolve())
    with tempfile.TemporaryDirectory() as directory:
        return compare(a, tests, skipped, L, Path(directory))


def compare(a, tests, skipped, L, tmp):
    tmp.mkdir(parents=True, exist_ok=True)
    src = DRIVER % {"bodies": "".join(BODY % {"i": i, "snippet": s} for i, (_, _, s) in enumerate(tests)),
                    "tab": ", ".join(f"t_{i}" for i in range(len(tests)))}
    (tmp / "insn_diff.c").write_text(src)
    so = tmp / "insn_diff.so"
    subprocess.run(["cc", "-O1", "-shared", "-fPIC", "-w", "-I", str(ROOT / "host"), str(tmp / "insn_diff.c"), "-o", str(so)], check=True)
    lib = ctypes.CDLL(str(so))
    mem = (ctypes.c_uint8 * MEMSZ)()
    ctypes.memmove(ctypes.addressof(mem) + L.base, bytes(L.img), len(L.img))
    uc = Uc(UC_ARCH_X86, UC_MODE_32)
    img_pages = -(-len(L.img) // 0x1000) * 0x1000
    uc.mem_map(L.base, img_pages, UC_PROT_ALL); uc.mem_write(L.base, bytes(L.img))
    uc.mem_map(SCRATCH, SCRATCH_SZ, UC_PROT_ALL)
    uc.reg_write(U.UC_X86_REG_CR0, (uc.reg_read(U.UC_X86_REG_CR0) & ~4) | 2)
    uc.reg_write(U.UC_X86_REG_CR4, uc.reg_read(U.UC_X86_REG_CR4) | 0x600)
    bad, ran, nan_only = {}, 0, {}
    for i, (f, ins, _) in enumerate(tests):
        rng = random.Random(ins.address)
        base_regs = {CS_GPR[r] for op in ins.operands if op.type == X.X86_OP_MEM for r in [op.mem.base] if r in CS_GPR}
        idx_regs = {CS_GPR[r] for op in ins.operands if op.type == X.X86_OP_MEM for r in [op.mem.index] if r in CS_GPR}
        if ins.mnemonic in ("push", "pop", "leave") or "esp" in ins.op_str:
            base_regs.add(4)
        if ins.mnemonic == "leave":
            base_regs.add(5)
        for case in range(a.cases):
            # Memory operands land in SCRATCH+0x4000..0x6000 (+disp): only that window is random per case.
            window = b"".join(rand_f32(rng) if rng.random() < 0.8 else struct.pack("<I", rng.getrandbits(32))
                              for _ in range(0x1000))
            scratch = ZERO[:0x3800] + window + ZERO[0x7800:]
            regs = [rng.getrandbits(32) for _ in range(8)]
            for r in idx_regs: regs[r] = rng.randrange(8)
            for r in base_regs: regs[r] = SCRATCH + 0x4000 + 16 * rng.randrange(0x200) + (0 if rng.random() < .5 else rng.randrange(16))
            xm = b"".join(rand_f32(rng) for _ in range(32))
            fl = [rng.getrandbits(1) for _ in range(5)]
            # Unicorn
            uc.mem_write(SCRATCH, scratch)
            for r, v in zip(GPR, regs): uc.reg_write(r, v)
            for k, r in enumerate(XMM): uc.reg_write(r, int.from_bytes(xm[16 * k:16 * k + 16], "little"))
            uc.reg_write(U.UC_X86_REG_EFLAGS, 2 | sum(b << bit for b, (_, bit) in zip(fl, FLAGS)))
            uc.reg_write(U.UC_X86_REG_MXCSR, 0x1f80)
            try:
                uc.emu_start(ins.address, ins.address + ins.size, count=1)
            except Exception as e:
                if "EXCEPTION" in str(e) and ins.mnemonic in ("div", "idiv"):
                    continue                            # #DE on a random divisor: not a lifter question
                bad.setdefault(i, f"unicorn {e}")
                break
            ur = [uc.reg_read(r) for r in GPR]
            ux = b"".join(uc.reg_read(r).to_bytes(16, "little") for r in XMM)
            ef = uc.reg_read(U.UC_X86_REG_EFLAGS)
            uf = [(ef >> bit) & 1 for _, bit in FLAGS]
            um = bytes(uc.mem_read(SCRATCH, SCRATCH_SZ))
            # lifted C
            ctypes.memmove(ctypes.addressof(mem) + SCRATCH, scratch, SCRATCH_SZ)
            cr = (ctypes.c_uint32 * 8)(*regs); cf = (ctypes.c_int32 * 5)(*fl); cx = (ctypes.c_uint8 * 128)(*xm)
            if lib.run(i, cr, cf, cx, mem, MEMSZ):
                bad.setdefault(i, "lifted C trapped"); break
            cm = bytes(mem[SCRATCH:SCRATCH + SCRATCH_SZ])
            ran += 1
            why = []
            if list(cr) != ur: why.append("gpr " + " ".join(f"r{k}:{list(cr)[k]:08x}!={ur[k]:08x}" for k in range(8) if cr[k] != ur[k]))
            bx = bytes(cx)
            if bx != ux:
                lanes = [(k, struct.unpack_from("<I", bx, 4 * k)[0], struct.unpack_from("<I", ux, 4 * k)[0]) for k in range(32)]
                lanes = [(k, p, q) for k, p, q in lanes if p != q]
                isnan = lambda v: (v & 0x7f800000) == 0x7f800000 and v & 0x7fffff
                if all(isnan(p) and isnan(q) for _, p, q in lanes):
                    nan_only[i] = nan_only.get(i, 0) + 1
                else:
                    why.append("xmm " + " ".join(f"xmm{k // 4}[{k % 4}] {p:08x}!={q:08x}" for k, p, q in lanes[:4]))
            if cm != um:
                o = next(o for o in range(SCRATCH_SZ) if cm[o] != um[o])
                why.append(f"mem {SCRATCH + o:08x}: {cm[o:o+16].hex()} != {um[o:o+16].hex()}")
            undef = set()
            if ins.mnemonic in ("shl", "shr", "sar", "sal", "rol", "ror", "rcl", "rcr", "shld", "shrd"): undef.add(4)
            if ins.mnemonic in ("mul", "imul"): undef |= {1, 2, 3}
            if ins.mnemonic in ("bsf", "bsr"): undef |= {0, 1, 3, 4}
            if [v for k, v in enumerate(cf) if k not in undef] != [v for k, v in enumerate(uf) if k not in undef]: why.append(f"flags {list(cf)} != {uf} (cf pf zf sf of)")
            if why:
                bad.setdefault(i, f"case {case}: " + "; ".join(why))
                break
    for i, why in sorted(bad.items()):
        f, ins, _ = tests[i]
        print(f"MISMATCH f_{f:x} {ins.address:08x} {ins.mnemonic} {ins.op_str}: {why}")
    for i, n in sorted(nan_only.items()):
        f, ins, _ = tests[i]
        print(f"nan-bits f_{f:x} {ins.address:08x} {ins.mnemonic} {ins.op_str}: {n} runs differ only in NaN sign/payload")
    print(f"{len(tests)} instructions checked ({ran} runs), {skipped} skipped (control flow/x87/MMX/string), {len(bad)} mismatching, {len(nan_only)} with NaN-bit-only differences")
    return 1 if bad or not ran else 0


if __name__ == "__main__":
    sys.exit(main())
