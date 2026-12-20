#!/usr/bin/env python3
"""Direct x86-32 -> binary wasm AOT emitter: no C, no clang, no LLVM (experiment P1).

Front end: lift.py Lifter.body() (recursive descent, jump tables, tail calls; the same discovery the C lifter uses).
Back end, written here, straight to wasm bytecode:
  - every guest function is a wasm function (eax..edi, ST0, ST1) -> (ret, eax..edi, ST0): registers are wasm locals,
    never memory.
    A call pushes the return address in guest memory, calls, and compares the popped return address with one i32.ne.
  - guest memory at a constant wasm base G (RN_GUARD): every access is `load/store offset=G` on the 32-bit guest
    address, so the effective address is 33-bit and anything past the guest size traps in V8. No software checks.
  - flags are lazy: a flag producer keeps its operands (fa, fb, fr); a consumer in the same block with no producer in
    between lowers to one native compare (cmp+jl -> i32.lt_s). Only flags read by another block, or by a consumer that
    cannot fuse, are materialized, and only the ones that are live.
  - structured control flow from the dominator tree (Ramsey, "Beyond Relooper", ICFP 2022): block/loop/if/br_table,
    no dispatcher. Irreducible functions fall back to a loop + br_table dispatcher.
  - direct calls are `call`, jmp-to-function is `return_call`, indirect calls/jumps go through one hash lookup and
    `return_call_indirect`; switch tables are `br_table` on the index register.
  - x87 is a static register stack: the depth at every instruction is known (dataflow; merges must agree), ST(k) is
    the f64 local S[depth-1-k], so fld/fstp/fxch are local moves. A function's signature (ST args it reads, ST0 it
    returns) comes from the same dataflow over its callees (Module.x87sig); f64 arithmetic is exact for the game's
    FCW 0x27f (53-bit precision). fist/frndint round by the FCW RC; fsin/fcos/fptan/fpatan/fyl2x/f2xm1 call Math
    imports (not bit-exact: such functions report "ok-approx"). Functions without x87 code are x87-transparent.

Usage:
  x86_to_wasm.py census [--jobs N] [--out census.json]           coverage over every function in the GOG tsv
  x86_to_wasm.py emit --funcs a,b,... --out m.wasm [--bench]     one module; --bench adds the CRT bench drivers
"""
import argparse
import json
import math
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from capstone import x86  # noqa: E402
import lift  # noqa: E402
from lift import Unsupported  # noqa: E402
import x2w_sse  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def _main_checkout(root):
    """the main checkout of a git worktree (game files live only there), else root."""
    g = os.path.join(root, ".git")
    if os.path.isfile(g):       # worktree: "gitdir: <main>/.git/worktrees/<name>"
        return os.path.dirname(os.path.dirname(os.path.dirname(open(g).read().split(":", 1)[1].strip())))
    return root


EXE = os.environ.get("RN_EXE", os.path.join(_main_checkout(ROOT), ".downloads/gog/game/pc/mafia2.exe"))
TSV = os.environ.get("RN_TSV", os.path.join(ROOT, "census/fn/gog/mafia2_functions.tsv"))
G = 0xF9FF0000            # guest base: guest memory [G, 0xffff0000) of a 65,535-page memory (same as the C bench)
GSIZE = 0xFFFF0000 - G    # 96 MiB
HT = 0x10000              # host-side hash table address -> table index (below G)
XB = 0xF000               # standalone modules: xmm0..7 home (16 bytes each, below G); linked objects use &Ctx.xmm

REGS = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
RI = {r: k for k, r in enumerate(REGS)}
SUB8 = {"al": (0, 0), "cl": (1, 0), "dl": (2, 0), "bl": (3, 0), "ah": (0, 8), "ch": (1, 8), "dh": (2, 8), "bh": (3, 8)}
SUB16 = {"ax": 0, "cx": 1, "dx": 2, "bx": 3, "sp": 4, "bp": 5, "si": 6, "di": 7}
# local indices after the 8 register params
# params: eax..edi (0..7), x87 ST0/ST1 in (8, 9: CRT helpers like _ftol2/_CIpow take them). Results: ret, eax..edi, ST0.
P_ST0, P_ST1 = 8, 9
L_FA, L_FB, L_FR, L_FC, L_CF, L_ZF, L_SF, L_OF, L_PF, L_AF, L_DF, L_EA, L_RT, L_TV, L_T0, L_T1, L_T2, L_PC, L_SW = \
    range(10, 29)
N_I32 = 29 - 10
L_Q0, L_Q1, L_Q2 = 29, 30, 31       # i64
L_S = 32                            # f64: x87 slots S0..S7 (ST(k) = S[depth-1-k]), then FT0, FT1, FZ (always 0.0)
L_FT0, L_FT1, L_FZ, L_FN = 40, 41, 42, 43     # FN: x87 NaN fixup scratch
N_F64 = 12
CF, ZF, SF, OF, PF, AF = 1, 2, 4, 8, 16, 32
ALLF = 63
FLAG_LOCAL = {CF: L_CF, ZF: L_ZF, SF: L_SF, OF: L_OF, PF: L_PF, AF: L_AF}
CC = {"o": OF, "no": OF, "b": CF, "ae": CF, "e": ZF, "ne": ZF, "be": CF | ZF, "a": CF | ZF, "s": SF, "ns": SF,
      "p": PF, "np": PF, "l": SF | OF, "ge": SF | OF, "le": ZF | SF | OF, "g": ZF | SF | OF}
STRING = {0xa4: "movs", 0xa5: "movs", 0xa6: "cmps", 0xa7: "cmps", 0xaa: "stos", 0xab: "stos",
          0xac: "lods", 0xad: "lods", 0xae: "scas", 0xaf: "scas"}

# ---- wasm encoding --------------------------------------------------------------------------------------------------


def uleb(n):
    out = bytearray()
    while True:
        b = n & 0x7f
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def sleb(n):
    out = bytearray()
    while True:
        b = n & 0x7f
        n >>= 7
        if (n == 0 and not b & 0x40) or (n == -1 and b & 0x40):
            out.append(b)
            return bytes(out)
        out.append(b | 0x80)


def s32(v):
    v &= 0xffffffff
    return v - (1 << 32) if v & 0x80000000 else v


def vec(items):
    return uleb(len(items)) + b"".join(items)


def name(s):
    s = s.encode()
    return uleb(len(s)) + s


I32, I64, F32, F64 = 0x7f, 0x7e, 0x7d, 0x7c
F64_LOAD, F32_LOAD, I64_LOAD, F64_STORE, F32_STORE, I64_STORE = 0x2b, 0x2a, 0x29, 0x39, 0x38, 0x37
F64_EQ, F64_NE, F64_LT, F64_GT, F64_LE, F64_GE = 0x61, 0x62, 0x63, 0x64, 0x65, 0x66
F64_ABS, F64_NEG, F64_CEIL, F64_FLOOR, F64_TRUNC, F64_NEAREST, F64_SQRT, F64_ADD, F64_SUB, F64_MUL, F64_DIV = \
    0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f, 0xa0, 0xa1, 0xa2, 0xa3
F64_CVT_I32S, F64_CVT_I64S, F64_PROMOTE, F32_DEMOTE = 0xb7, 0xb9, 0xbb, 0xb6
MATH = ["sin", "cos", "tan", "atan2", "log2", "exp2m1", "fmod"]      # x87 transcendentals, imported (not bit-exact)
MATH_ARITY = {"atan2": 2, "fmod": 2}
BLOCK, LOOP, IF, ELSE, END, BR, BR_IF, BR_TABLE, RETURN, CALL, CALL_IND, RET_CALL, RET_CALL_IND = \
    0x02, 0x03, 0x04, 0x05, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13
UNREACHABLE, DROP, SELECT = 0x00, 0x1a, 0x1b
LGET, LSET, LTEE, GGET, GSET = 0x20, 0x21, 0x22, 0x23, 0x24
EQZ, EQ, NE, LT_S, LT_U, GT_S, GT_U, LE_S, LE_U, GE_S, GE_U = 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f
CLZ, CTZ, POPCNT, ADD, SUB, MUL, DIV_S, DIV_U, REM_S, REM_U, AND, OR, XOR, SHL, SHR_S, SHR_U, ROTL, ROTR = range(0x67, 0x79)
I64_ADD, I64_MUL, I64_DIV_S, I64_DIV_U, I64_REM_S, I64_REM_U, I64_OR, I64_SHL, I64_SHR_S, I64_SHR_U = \
    0x7c, 0x7e, 0x7f, 0x80, 0x81, 0x82, 0x84, 0x86, 0x87, 0x88
I64_NE = 0x52
WRAP, X64S, X64U, EXT8S, EXT16S = 0xa7, 0xac, 0xad, 0xc0, 0xc1
LD = {32: 0x28, 8: 0x2d, 16: 0x2f}
LDS = {8: 0x2c, 16: 0x2e}
ST = {32: 0x36, 8: 0x3a, 16: 0x3b}
MASK = {8: 0xff, 16: 0xffff, 32: 0xffffffff}


def pad5(n):
    """uleb padded to 5 bytes: a relocatable index or offset (wasm object files)."""
    return bytes([(n >> (7 * k)) & 0x7f | (0x80 if k < 4 else 0) for k in range(5)])


class Code:
    def __init__(self):
        self.b = bytearray()
        self.rel = None         # object mode: [(offset, reloc type, ("f"|"g", index))]

    def op(self, *xs):
        self.b.extend(xs)

    def i32(self, v):
        self.b.append(0x41)
        self.b += sleb(s32(v))

    def i64(self, v):
        self.b.append(0x42)
        self.b += sleb(v)

    def get(self, k):
        self.b.append(LGET)
        self.b += uleb(k)

    def set(self, k):
        self.b.append(LSET)
        self.b += uleb(k)

    def tee(self, k):
        self.b.append(LTEE)
        self.b += uleb(k)

    def gget(self, k):
        self.b.append(GGET)
        self.idx(7, "g", k)

    def gset(self, k):
        self.b.append(GSET)
        self.idx(7, "g", k)

    def idx(self, rtype, space, k):
        if self.rel is None:
            self.b += uleb(k)
        else:
            self.rel.append((len(self.b), rtype, (space, k)))
            self.b += pad5(k)

    def load(self, w, off=None, signed=False):
        self.b.append(LDS[w] if signed else LD[w])
        self.b += b"\x00" + uleb(G if off is None else off)

    def store(self, w, off=None):
        self.b.append(ST[w])
        self.b += b"\x00" + uleb(G if off is None else off)

    def br(self, d, cond=False):
        self.b.append(BR_IF if cond else BR)
        self.b += uleb(d)

    def call(self, f, tail=False):
        self.b.append(RET_CALL if tail else CALL)
        self.idx(0, "f", f)

    def f64(self, v):
        self.b.append(0x44)
        self.b += struct.pack("<d", v)

    def mask(self, w):
        if w != 32:
            self.i32(MASK[w])
            self.op(AND)

    def sx(self, w):
        if w == 8:
            self.op(EXT8S)
        elif w == 16:
            self.op(EXT16S)



# ---- x87: decoded from the opcode bytes (capstone's operand order for D8-DF register forms is ambiguous) -------------
ARITH = {0: "add", 1: "mul", 4: "sub", 5: "subr", 6: "div", 7: "divr"}
MEMK = {0xd8: "f32", 0xdc: "f64", 0xda: "i32", 0xde: "i16"}
X87_CONST = {0: 1.0, 1: math.log2(10), 2: math.log2(math.e), 3: math.pi, 4: math.log10(2), 5: math.log(2), 6: 0.0}
FCMOV = {(0xda, 0): "b", (0xda, 1): "e", (0xda, 2): "be", (0xda, 3): "p",
         (0xdb, 0): "ae", (0xdb, 1): "ne", (0xdb, 2): "a", (0xdb, 3): "np"}


def x87_sem(i):
    """(op, need, delta, arg) of an x87 instruction, None if i is not one. need: ST depth it reads; delta: push/pop."""
    b = bytes(i.bytes)
    k = 0
    while k < len(b) and b[k] in (0x66, 0x67, 0x2e, 0x36, 0x3e, 0x26, 0x64, 0x65, 0xf0, 0xf2, 0xf3):
        k += 1
    if b[k:k + 1] == b"\x9b":
        return ("nop", 0, 0, None)
    if k + 1 >= len(b) or not 0xd8 <= b[k] <= 0xdf:
        return None
    op, modrm = b[k], b[k + 1]
    mod, reg, rm = modrm >> 6, (modrm >> 3) & 7, modrm & 7
    bad = lambda: Unsupported(["x87:" + i.mnemonic])  # noqa: E731
    if mod != 3:
        if op in MEMK:
            kind = MEMK[op]
            if reg in ARITH:
                if reg in (5, 7):       # fsubr/fdivr m: ST0 = m op ST0
                    return ("arith", 1, 0, (0, ("m", kind), ("st", 0), "sub" if reg == 5 else "div"))
                return ("arith", 1, 0, (0, ("st", 0), ("m", kind), ARITH[reg]))
            return ("cmp", 1, -1 if reg == 3 else 0, (("m", kind), "sw"))
        if op == 0xd9:
            return {0: ("ld_m", 0, 1, "f32"), 2: ("st_m", 1, 0, "f32"), 3: ("st_m", 1, -1, "f32"),
                    5: ("fldcw", 0, 0, None), 7: ("fnstcw", 0, 0, None)}.get(reg) or (_ for _ in ()).throw(bad())
        if op == 0xdd:
            return {0: ("ld_m", 0, 1, "f64"), 1: ("st_m", 1, -1, "i64t"), 2: ("st_m", 1, 0, "f64"),
                    3: ("st_m", 1, -1, "f64"), 7: ("fnstsw_m", 0, 0, None)}.get(reg) or (_ for _ in ()).throw(bad())
        if op == 0xdb:
            return {0: ("ld_m", 0, 1, "i32"), 1: ("st_m", 1, -1, "i32t"), 2: ("st_m", 1, 0, "i32"),
                    3: ("st_m", 1, -1, "i32")}.get(reg) or (_ for _ in ()).throw(bad())
        if op == 0xdf:
            return {0: ("ld_m", 0, 1, "i16"), 1: ("st_m", 1, -1, "i16t"), 2: ("st_m", 1, 0, "i16"),
                    3: ("st_m", 1, -1, "i16"), 5: ("ld_m", 0, 1, "i64"),
                    7: ("st_m", 1, -1, "i64")}.get(reg) or (_ for _ in ()).throw(bad())
        raise bad()
    n = rm + 1
    if op == 0xd8:
        if reg in ARITH:
            a, bb = (("st", 0), ("st", rm)) if reg not in (5, 7) else (("st", rm), ("st", 0))
            return ("arith", n, 0, (0, a, bb, {5: "sub", 7: "div"}.get(reg, ARITH[reg])))
        return ("cmp", n, -1 if reg == 3 else 0, (("st", rm), "sw"))
    if op == 0xdc:
        if reg in (0, 1, 4, 5, 6, 7):
            # DC: ST(i) = ST(i) op ST(0) for add/mul/sub(5)/div(7); reversed for subr(4)/divr(6)
            o = {0: "add", 1: "mul", 4: "sub", 5: "sub", 6: "div", 7: "div"}[reg]
            a, bb = (("st", 0), ("st", rm)) if reg in (4, 6) else (("st", rm), ("st", 0))
            return ("arith", n, 0, (rm, a, bb, o))
        return ("cmp", n, -1 if reg == 3 else 0, (("st", rm), "sw"))
    if op == 0xde:
        if reg == 3 and rm == 1:
            return ("cmp", 2, -2, (("st", 1), "sw"))
        if reg in (0, 1, 4, 5, 6, 7):
            o = {0: "add", 1: "mul", 4: "sub", 5: "sub", 6: "div", 7: "div"}[reg]
            a, bb = (("st", 0), ("st", rm)) if reg in (4, 6) else (("st", rm), ("st", 0))
            return ("arith", max(2, n), -1, (rm, a, bb, o))
        raise bad()
    if op == 0xd9:
        if reg == 0:
            return ("ld_st", n, 1, rm)
        if reg == 1:
            return ("fxch", n, 0, rm)
        if reg == 2 and rm == 0:
            return ("nop", 0, 0, None)
        if reg == 4 and rm in (0, 1):
            return ("un", 1, 0, "neg" if rm == 0 else "abs")
        if reg == 4 and rm == 4:
            return ("cmp", 1, 0, (("zero",), "sw"))
        if reg == 4 and rm == 5:
            return ("fxam", 1, 0, None)
        if reg == 5 and rm in X87_CONST:
            return ("ld_c", 0, 1, X87_CONST[rm])
        if reg == 7 and rm == 2:
            return ("un", 1, 0, "sqrt")
        if reg == 7 and rm == 4:
            return ("un", 1, 0, "rnd")
        if reg == 7 and rm in (6, 7):
            return ("math1", 1, 0, "sin" if rm == 6 else "cos")
        if reg == 6 and rm == 0:
            return ("math1", 1, 0, "exp2m1")
        if reg == 6 and rm == 2:
            return ("fptan", 1, 1, None)
        if reg == 6 and rm == 3:
            return ("fpatan", 2, -1, None)
        if reg == 6 and rm == 1:
            return ("fyl2x", 2, -1, None)
        raise bad()
    if op in (0xda, 0xdb) and reg <= 3:
        return ("fcmov", n, 0, (rm, FCMOV[(op, reg)]))
    if op == 0xda and reg == 5 and rm == 1:
        return ("cmp", 2, -2, (("st", 1), "sw"))
    if op == 0xdb and reg == 4 and rm == 2:
        return ("nop", 0, 0, None)
    if op == 0xdb and reg in (5, 6):
        return ("cmp", n, 0, (("st", rm), "flags"))
    if op == 0xdd:
        if reg == 2:
            return ("st_st", max(1, n), 0, rm)
        if reg == 3:
            return ("st_st", max(1, n), -1, rm)
        if reg in (4, 5):
            return ("cmp", n, -1 if reg == 5 else 0, (("st", rm), "sw"))
        raise bad()
    if op == 0xdf:
        if reg == 4 and rm == 0:
            return ("fnstsw_ax", 0, 0, None)
        if reg in (5, 6):
            return ("cmp", n, -1, (("st", rm), "flags"))
    raise bad()


# ---- function compiler ----------------------------------------------------------------------------------------------

class P:
    """A flag producer: kind, width, static shift count; fused = conditions it feeds directly; mat = flags to spill."""
    __slots__ = ("kind", "w", "cnt", "fused", "mat", "addr")

    def __init__(self, kind, w, addr, cnt=0):
        self.kind, self.w, self.addr, self.cnt = kind, w, addr, cnt
        self.fused, self.mat = [], 0


def cc_of(m, prefix):
    s = m[len(prefix):]
    return {"z": "e", "nz": "ne", "c": "b", "nc": "ae", "nae": "b", "nb": "ae", "na": "be", "nbe": "a", "nge": "l",
            "nl": "ge", "ng": "le", "nle": "g", "pe": "p", "po": "np"}.get(s, s)


ALU = {"add": ("ADD", ADD), "sub": ("SUB", SUB), "and": ("LOGIC", AND), "or": ("LOGIC", OR), "xor": ("LOGIC", XOR),
       "adc": ("ADC", ADD), "sbb": ("SBB", SUB), "cmp": ("SUB", SUB), "test": ("LOGIC", AND)}
SHIFTS = {"shl": "SHL", "sal": "SHL", "shr": "SHR", "sar": "SAR", "rol": "ROL", "ror": "ROR"}
SETCC = {"set" + c for c in list(CC) + ["z", "nz", "c", "nc", "nae", "nb", "na", "nbe", "nge", "nl", "ng", "nle", "pe", "po"]}
CMOV = {"cmov" + c[3:] for c in SETCC}
JCC = {"j" + c[3:] for c in SETCC}
SIMPLE = {"mov", "movzx", "movsx", "lea", "push", "pop", "inc", "dec", "neg", "not", "imul", "mul", "div", "idiv",
          "cdq", "cwde", "cbw", "cwd", "xchg", "bt", "bts", "btr", "btc", "bsf", "bsr", "bswap", "shld", "shrd",
          "nop", "leave", "cld", "std", "sahf", "lahf", "xadd", "cmpxchg", "call", "ret", "jmp", "int3", "hlt", "ud2",
          "stc", "clc", "cmc", "loop", "jecxz", "pause", "lfence", "mfence", "sfence", "prefetchnta", "prefetcht0",
          "prefetcht1", "prefetcht2", "ret"} | set(ALU) | set(SHIFTS) | SETCC | CMOV | JCC


class FnCompiler(x2w_sse.SSE):
    def __init__(self, mod, entry, foreign=False):
        self.mod, self.L, self.entry = mod, mod.L, entry
        self.c = Code()
        if getattr(mod, "obj", False):
            self.c.rel = []
        # foreign: a jmp out of [entry, next function entry) is a tail exit, not inlined code. Used only when the
        # inlined foreign code is what blocks the function (Module.compile_one): it then runs from its own entry
        # (direct or C fallback), as the sin/cos SSE2 cores 0xe84fbe/0xe8756e jump into _CIsin's x87 path 0xe72d6f.
        self.foreign, self.foreign_targets = foreign, set()

    # -- analysis ----------------------------------------------------------------------------------------------------
    def build(self):
        L = self.L
        seen, switches, bad = L.body(self.entry)
        self.seen, self.switches = seen, switches
        leaders, term = {self.entry}, {}
        for a, i in seen.items():
            pre, m = L.mnem(i)
            nxt = a + i.size
            op = i.operands[0] if i.operands else None
            if m in JCC or m in ("loop", "jecxz"):
                t = op.imm if op.type == x86.X86_OP_IMM else None
                term[a] = ("cond", t, nxt)
                leaders.update((t, nxt))
            elif m == "jmp":
                if op.type == x86.X86_OP_IMM:
                    t = op.imm
                    term[a] = ("tail", t) if (t != self.entry and L.is_func(t)) else ("jmp", t)
                    if self.foreign and term[a][0] == "jmp" and not self.entry <= t < self.own_end():
                        term[a] = ("tail", t)
                        self.foreign_targets.add(t)
                    leaders.add(t)
                elif a in switches:
                    term[a] = ("switch",)
                    leaders.update(switches[a])
                else:
                    term[a] = ("ijmp",)
            elif m in ("ret", "retf"):
                term[a] = ("ret",)
            elif m in ("int3", "hlt", "ud2", "int", "into", "int1", "iretd"):
                term[a] = ("trap",)
        self.term = term
        # blocks: node ids; synthetic nodes for tail calls and traps
        self.nodes = {}        # id -> dict(kind, start, insns, succ)
        self.by_addr = {}

        def node_for(t):
            if t in self.by_addr:
                return self.by_addr[t]
            if t is None or t not in seen:
                kind = ("tail", t) if (t is not None and (L.is_func(t) or t in self.foreign_targets) and
                                       t != self.entry) else ("trap", t)
                key = ("syn",) + kind
                if key not in self.by_addr:
                    nid = len(self.nodes)
                    self.nodes[nid] = {"kind": kind, "insns": [], "succ": [], "start": t}
                    self.by_addr[key] = nid
                return self.by_addr[key]
            nid = len(self.nodes)
            self.by_addr[t] = nid
            self.nodes[nid] = {"kind": ("code",), "start": t, "insns": None, "succ": None}
            return nid

        work = [node_for(self.entry)]
        done = set()
        while work:
            nid = work.pop()
            if nid in done:
                continue
            done.add(nid)
            n = self.nodes[nid]
            if n["kind"][0] != "code":
                continue
            a = n["start"]
            insns = []
            while True:
                i = seen[a]
                insns.append(i)
                if a in term:
                    break
                a2 = a + i.size
                if a2 in leaders or a2 not in seen:
                    n["fall"] = a2
                    break
                a = a2
            n["insns"] = insns
            last = insns[-1]
            t = term.get(last.address)
            if t is None:
                n["term"] = ("goto",)
                succ = [node_for(n["fall"])]
            elif t[0] == "cond":
                tt, ff = node_for(t[1]), node_for(t[2])
                n["term"] = ("cond",)
                succ = [tt, ff] if tt != ff else [tt]
                if tt == ff:
                    n["term"] = ("goto_cond",)
            elif t[0] == "jmp":
                n["term"] = ("goto",)
                succ = [node_for(t[1])]
            elif t[0] == "tail":
                n["term"] = ("tail", t[1])
                succ = []
            elif t[0] == "switch":
                slots = self.table_slots(last, switches[last.address])
                if slots:
                    n["term"] = ("switch", slots)
                    succ = list(dict.fromkeys(node_for(slots[k]) for k in sorted(slots)))
                else:
                    # unbounded/odd table (msvcrt memcpy reads one backward with a negative index): dispatch on the
                    # loaded target over the known targets, or every code label of this function; others tail-call
                    cands = switches[last.address] or sorted(
                        {v for tg in switches.values() for v in tg if v in seen} | set(self.labels()))
                    n["term"] = ("dswitch", cands)
                    succ = list(dict.fromkeys(node_for(x) for x in cands))
            else:
                n["term"] = t
                succ = []
            n["succ"] = succ
            work.extend(succ)
        # reachable order, RPO, dominators
        order, visited, stack = [], set(), [(0, iter(self.nodes[0]["succ"]))]
        visited.add(0)
        while stack:
            nid, it = stack[-1]
            for s in it:
                if s not in visited:
                    visited.add(s)
                    stack.append((s, iter(self.nodes[s]["succ"])))
                    break
            else:
                stack.pop()
                order.append(nid)
        rpo = order[::-1]
        self.rpo_list = rpo
        if self.foreign:        # only exits the function really takes (jmps inside the skipped foreign code do not count)
            self.foreign_targets = {self.nodes[n]["term"][1] for n in rpo if self.nodes[n].get("term", ("",))[0] == "tail"
                                    and not L.is_func(self.nodes[n]["term"][1])}
        self.rpo = {n: k for k, n in enumerate(rpo)}
        preds = {n: [] for n in rpo}
        for n in rpo:
            for s in self.nodes[n]["succ"]:
                preds[s].append(n)
        self.preds = preds
        idom = {rpo[0]: rpo[0]}
        changed = True
        while changed:
            changed = False
            for n in rpo[1:]:
                ps = [p for p in preds[n] if p in idom]
                new = ps[0]
                for p in ps[1:]:
                    a, b = p, new
                    while a != b:
                        while self.rpo[a] > self.rpo[b]:
                            a = idom[a]
                        while self.rpo[b] > self.rpo[a]:
                            b = idom[b]
                    new = a
                if idom.get(n) != new:
                    idom[n] = new
                    changed = True
        self.idom = idom
        self.kids = {n: [] for n in rpo}
        for n in rpo[1:]:
            self.kids[idom[n]].append(n)

        def dominates(a, b):
            while True:
                if a == b:
                    return True
                if b == rpo[0]:
                    return False
                b = idom[b]
        self.loop_hdr, fwd_in, self.irreducible = set(), {n: 0 for n in rpo}, False
        for n in rpo:
            for s in self.nodes[n]["succ"]:
                if self.rpo[s] <= self.rpo[n]:
                    if dominates(s, n):
                        self.loop_hdr.add(s)
                    else:
                        self.irreducible = True
                else:
                    fwd_in[s] += 1
        self.merge = {n for n in rpo if fwd_in[n] >= 2}
        self.ninsn = sum(len(self.nodes[n]["insns"]) for n in rpo)

    def own_end(self):
        return next(iter(self.L.entries_after(self.entry)), self.L.t1)

    def table_slots(self, i, tg):
        """{index: target} of jmp [idx*4 + T], read the way the front end bounded it; None if it cannot be rebuilt."""
        L, T, tg = self.L, i.operands[0].mem.disp & 0xffffffff, set(tg)
        if not tg:
            return None
        # forward: entries that are not code are skipped (never-used index 0); stop at the first non-target once
        # every target is seen. Backward only when the targets are not all ahead (index <= 0 tables).
        slots, k = {}, 0
        while k < 4096 and L.in_image(T + 4 * k + 3):
            v = L.u32(T + 4 * k)
            if v in tg:
                slots[k] = v
            elif tg <= set(slots.values()) or L.t0 <= v < L.t1:
                break
            k += 1
        k = -1
        while not tg <= set(slots.values()) and k > -4096 and L.in_image(T + 4 * k):
            v = L.u32(T + 4 * k)
            if v not in tg:
                break
            slots[k] = v
            k -= 1
        return slots if slots and tg <= set(slots.values()) else None

    def labels(self):
        import bisect
        L = self.L
        ata = getattr(L, "_ata", None) or sorted(L.addr_taken_aligned)
        nxt = next(iter(L.entries_after(self.entry)), L.t1)
        k0, k1 = bisect.bisect_right(ata, self.entry), bisect.bisect_left(ata, nxt)
        return [t for t in ata[k0:k1] if t in self.seen]

    def check_supported(self):
        bad = set()
        for n in self.rpo_list:
            for i in self.nodes[n]["insns"]:
                pre, m = self.L.mnem(i)
                if i.opcode[0] in STRING and m[:4] in ("movs", "stos", "lods", "cmps", "scas") and len(m) == 5:
                    continue
                if m in x2w_sse.OPS:
                    try:
                        x2w_sse.check(i)
                    except Unsupported as ex:
                        bad.update(ex.args[0])
                    for o in i.operands:
                        if o.type == x86.X86_OP_MEM and o.mem.segment not in (0, x86.X86_REG_DS, x86.X86_REG_SS,
                                                                              x86.X86_REG_ES):
                            bad.add("seg:" + i.reg_name(o.mem.segment))
                    continue
                try:
                    if x87_sem(i) is not None:
                        continue
                except Unsupported as ex:
                    bad.update(ex.args[0])
                    continue
                if m not in SIMPLE:
                    bad.add(m)
                    continue
                for o in i.operands:
                    if o.type == x86.X86_OP_MEM and o.mem.segment not in (0, x86.X86_REG_FS, x86.X86_REG_DS,
                                                                          x86.X86_REG_SS, x86.X86_REG_ES):
                        bad.add("seg:" + i.reg_name(o.mem.segment))
                    if o.type == x86.X86_OP_REG and i.reg_name(o.reg) not in RI and i.reg_name(o.reg) not in SUB8 \
                            and i.reg_name(o.reg) not in SUB16:
                        bad.add(m + ":" + i.reg_name(o.reg))
                if m == "push" and i.operands[0].size != 4:
                    bad.add("push16")
                if m == "pop" and i.operands[0].size != 4:
                    bad.add("pop16")
        if bad:
            raise Unsupported(sorted(bad))

    def rw(self, i, m):
        """(flags read, flags written, kind) of one instruction."""
        xs = self.x87s.get(i.address)
        if xs is not None:
            if xs[0] == "cmp" and xs[3][1] == "flags":
                return 0, ALLF, "FCMP"
            if xs[0] == "fcmov":
                return CC[xs[3][1]], 0, None
            return 0, 0, None
        if m in x2w_sse.FLAGS:
            return 0, ALLF, "FCMP"
        if m in ALU:
            return (CF if m in ("adc", "sbb") else 0), ALLF, ALU[m][0]
        if m in ("inc", "dec"):
            return 0, ALLF & ~CF, ("ADD" if m == "inc" else "SUB")
        if m == "neg" or m == "cmpxchg":
            return 0, ALLF, "SUB"
        if m == "xadd":
            return 0, ALLF, "ADD"
        if m in SHIFTS:
            src = i.operands[1] if len(i.operands) > 1 else None
            if src is None or src.type == x86.X86_OP_IMM:
                c = (src.imm if src is not None else 1) & 31
                if c == 0:
                    return 0, 0, None
                return 0, (CF | OF if m in ("rol", "ror") else ALLF), SHIFTS[m]
            return 0, (CF | OF if m in ("rol", "ror") else ALLF), "NOFLAGS"
        if m in ("shld", "shrd"):
            return 0, ALLF, "NOFLAGS"
        if m in ("mul", "imul"):
            return 0, ALLF, "MUL"
        if m in ("div", "idiv"):
            return 0, ALLF, "UNDEF"
        if m in ("bt", "bts", "btr", "btc"):
            return 0, ALLF & ~ZF, "BT"
        if m in ("bsf", "bsr"):
            return 0, ALLF, "LOGIC"
        if m == "sahf":
            return 0, CF | PF | AF | ZF | SF, "SAHF"
        if m == "lahf":
            return CF | PF | AF | ZF | SF, 0, None
        if m in ("stc", "clc"):
            return 0, CF, "CFK"
        if m == "cmc":
            return CF, CF, "CFK"
        if m == "call":
            return 0, ALLF, "CALL"
        if i.opcode[0] in STRING and m[:4] in ("cmps", "scas"):
            return 0, ALLF, "SUB"
        if m in JCC:
            return CC[cc_of(m, "j")], 0, None
        if m in SETCC:
            return CC[cc_of(m, "set")], 0, None
        if m in CMOV:
            return CC[cc_of(m, "cmov")], 0, None
        return 0, 0, None

    def flags(self):
        """Per block: producer objects, fused consumers, spills; cross-block liveness."""
        self.prod = {}       # insn addr -> P
        self.cons = {}       # consumer insn addr -> P (fused) or None (read flag locals)
        use, defs, last_w = {}, {}, {}
        for n in self.rpo_list:
            cur, last, u, d = {}, None, 0, 0
            for i in self.nodes[n]["insns"]:
                m = self.L.mnem(i)[1]
                R, W, kind = self.rw(i, m)
                if R:
                    ps = {cur.get(f) for f in (CF, ZF, SF, OF, PF, AF) if R & f}
                    if len(ps) == 1 and last is not None and ps == {last}:
                        self.cons[i.address] = last
                        last.fused.append((m, R))
                    else:
                        self.cons[i.address] = None
                        for f in (CF, ZF, SF, OF, PF, AF):
                            if R & f:
                                p = cur.get(f)
                                if p is None:
                                    if not d & f:
                                        u |= f
                                else:
                                    p.mat |= f
                if W:
                    w = 32
                    if i.operands and kind not in ("CALL", "SAHF", "CFK"):
                        w = i.operands[0].size * 8
                    if self.STRING_W(i):
                        w = self.STRING_W(i)
                    p = P(kind, w, i.address)
                    self.prod[i.address] = p
                    for f in (CF, ZF, SF, OF, PF, AF):
                        if W & f:
                            cur[f] = p
                    last = p
                    d |= W
            use[n], defs[n], last_w[n] = u, d, cur
        live_in = {n: 0 for n in self.rpo_list}
        changed = True
        while changed:
            changed = False
            for n in reversed(self.rpo_list):
                out = 0
                for s in self.nodes[n]["succ"]:
                    out |= live_in.get(s, 0)
                v = use[n] | (out & ~defs[n])
                if v != live_in[n]:
                    live_in[n] = v
                    changed = True
        for n in self.rpo_list:
            out = 0
            for s in self.nodes[n]["succ"]:
                out |= live_in.get(s, 0)
            for f in (CF, ZF, SF, OF, PF, AF):
                if out & f and f in last_w[n]:
                    last_w[n][f].mat |= f
        if live_in[self.rpo_list[0]]:
            raise Unsupported(["flags-live-at-entry"])
        for p in self.prod.values():
            if (p.mat or p.fused) and p.kind in ("CALL", "NOFLAGS"):
                raise Unsupported(["flags-after-call" if p.kind == "CALL" else "flags-of-var-shift/shld"])
        self.has_std = any(self.L.mnem(i)[1] == "std" for n in self.rpo_list for i in self.nodes[n]["insns"])
        # DF per instruction: 0, 1 or None (unknown -> the df local). Entry and every call return have DF = 0 (ABI).
        self.df_at = {}
        if self.has_std:
            df_in = {self.rpo_list[0]: 0}
            changed = True
            while changed:
                changed = False
                for n in self.rpo_list:
                    if n not in df_in:
                        continue
                    v = df_in[n]
                    for i in self.nodes[n]["insns"]:
                        self.df_at[i.address] = v
                        m = self.L.mnem(i)[1]
                        v = 1 if m == "std" else 0 if m in ("cld", "call") else v
                    for sc in self.nodes[n]["succ"]:
                        old = df_in.get(sc, "unset")
                        new = v if old == "unset" else (old if old == v else None)
                        if new != old:
                            df_in[sc] = new
                            changed = True

    @staticmethod
    def STRING_W(i):
        if i.opcode[0] in STRING:
            m = i.mnemonic.split()[-1]
            return {"b": 8, "w": 16, "d": 32}.get(m[-1], 32)
        return 0

    # -- operand access ----------------------------------------------------------------------------------------------
    def rd_reg(self, r):
        c = self.c
        if r in RI:
            c.get(RI[r])
        elif r in SUB8:
            k, sh = SUB8[r]
            c.get(k)
            if sh:
                c.i32(sh)
                c.op(SHR_U)
            c.mask(8)
        elif r in SUB16:
            c.get(SUB16[r])
            c.mask(16)
        else:
            raise Unsupported([r])

    def wr_reg(self, r):
        """value (masked to the register width) on the stack -> register."""
        c = self.c
        if r in RI:
            c.set(RI[r])
            return
        if r in SUB8:
            k, sh = SUB8[r]
            keep = ~(0xff << sh) & 0xffffffff
        else:
            k, sh = SUB16[r], 0
            keep = 0xffff0000
        c.set(L_TV)
        c.get(k)
        c.i32(keep)
        c.op(AND)
        c.get(L_TV)
        if sh:
            c.i32(sh)
            c.op(SHL)
        c.op(OR)
        c.set(k)

    def addr(self, i, mem, seg=True):
        c, parts = self.c, 0
        if mem.base:
            self.rd_reg(i.reg_name(mem.base))
            parts += 1
        if mem.index:
            self.rd_reg(i.reg_name(mem.index))
            if mem.scale > 1:
                c.i32({2: 1, 4: 2, 8: 3}[mem.scale])
                c.op(SHL)
            if parts:
                c.op(ADD)
            parts += 1
        if mem.disp or not parts:
            c.i32(mem.disp)
            if parts:
                c.op(ADD)
            parts += 1
        if seg and mem.segment == x86.X86_REG_FS:
            c.gget(self.mod.G_FS)
            c.op(ADD)

    def rd(self, i, o, w=None):
        c = self.c
        w = w or o.size * 8
        if o.type == x86.X86_OP_REG:
            self.rd_reg(i.reg_name(o.reg))
        elif o.type == x86.X86_OP_IMM:
            c.i32(o.imm & MASK[w])
        else:
            self.addr(i, o.mem)
            c.load(w)

    def wr(self, i, o, value, w=None):
        """value(): pushes the (masked) value. Memory: address first."""
        c = self.c
        w = w or o.size * 8
        if o.type == x86.X86_OP_REG:
            value()
            self.wr_reg(i.reg_name(o.reg))
        else:
            self.addr(i, o.mem)
            value()
            c.store(w)

    # -- flags -------------------------------------------------------------------------------------------------------
    def fexpr(self, p, f):
        """Flag f (0/1) from producer p's saved operands."""
        c, k, w = self.c, p.kind, p.w
        g = c.get
        if k == "FCMP":
            if f in (CF, ZF, PF):
                g({CF: L_FA, ZF: L_FB, PF: L_FR}[f])
            else:
                c.i32(0)
            return
        if k == "SAHF":
            g(L_FA)
            c.i32({CF: 0, PF: 2, AF: 4, ZF: 6, SF: 7}[f])
            c.op(SHR_U)
            c.i32(1)
            c.op(AND)
            return
        if k in ("CFK", "MUL"):
            if f in (CF, OF) or k == "CFK":
                g(L_FA)
                return
        if k == "UNDEF":
            c.i32(0)
            return
        if f == ZF:
            g(L_FR)
            c.op(EQZ)
        elif f == SF:
            g(L_FR)
            c.i32(w - 1)
            c.op(SHR_U)
            if k in ("ROL", "ROR"):
                c.i32(1)
                c.op(AND)
        elif f == PF:
            g(L_FR)
            c.i32(0xff)
            c.op(AND, POPCNT)
            c.i32(1)
            c.op(AND)
            c.i32(1)
            c.op(XOR)
        elif f == CF:
            if k == "ADD":
                g(L_FR)
                g(L_FA)
                c.op(LT_U)
            elif k == "ADC":
                g(L_FR)
                g(L_FA)
                c.op(LT_U)
                g(L_FC)
                g(L_FR)
                g(L_FA)
                c.op(EQ, AND, OR)
            elif k == "SUB":
                g(L_FA)
                g(L_FB)
                c.op(LT_U)
            elif k == "SBB":
                g(L_FA)
                g(L_FB)
                c.op(LT_U)
                g(L_FC)
                g(L_FA)
                g(L_FB)
                c.op(EQ, AND, OR)
            elif k in ("LOGIC",):
                c.i32(0)
            elif k == "SHL":
                g(L_FA)
                c.i32(w - p.cnt if p.cnt <= w else 0)
                c.op(SHR_U)
                c.i32(1 if p.cnt <= w else 0)
                c.op(AND)
            elif k == "SHR":
                g(L_FA)
                c.i32(p.cnt - 1)
                c.op(SHR_U)
                c.i32(1)
                c.op(AND)
            elif k == "SAR":
                g(L_FA)
                c.sx(w)
                c.i32(min(p.cnt - 1, 31))
                c.op(SHR_S)
                c.i32(1)
                c.op(AND)
            elif k == "ROL":
                g(L_FR)
                c.i32(1)
                c.op(AND)
            elif k == "ROR":
                g(L_FR)
                c.i32(w - 1)
                c.op(SHR_U)
                c.i32(1)
                c.op(AND)
            elif k == "BT":
                g(L_FR)
            else:
                raise Unsupported([f"cf-of-{k}"])
        elif f == OF:
            if k in ("ADD", "ADC"):
                g(L_FA)
                g(L_FR)
                c.op(XOR)
                g(L_FB)
                g(L_FR)
                c.op(XOR, AND)
                c.i32(w - 1)
                c.op(SHR_U)
                c.i32(1)
                c.op(AND)
            elif k in ("SUB", "SBB"):
                g(L_FA)
                g(L_FB)
                c.op(XOR)
                g(L_FA)
                g(L_FR)
                c.op(XOR, AND)
                c.i32(w - 1)
                c.op(SHR_U)
                c.i32(1)
                c.op(AND)
            elif k in ("LOGIC", "SAR", "BT"):
                c.i32(0)
            elif k == "SHL":
                g(L_FR)
                c.i32(w - 1)
                c.op(SHR_U)
                self.fexpr(p, CF)
                c.op(XOR)
            elif k == "SHR":
                g(L_FA)
                c.i32(w - 1)
                c.op(SHR_U)
            elif k == "ROL":
                g(L_FR)
                c.i32(w - 1)
                c.op(SHR_U)
                g(L_FR)
                c.op(XOR)
                c.i32(1)
                c.op(AND)
            elif k == "ROR":
                g(L_FR)
                c.i32(w - 1)
                c.op(SHR_U)
                g(L_FR)
                c.i32(w - 2)
                c.op(SHR_U, XOR)
                c.i32(1)
                c.op(AND)
            else:
                raise Unsupported([f"of-of-{k}"])
        elif f == AF:
            if k in ("ADD", "ADC", "SUB", "SBB"):
                g(L_FA)
                g(L_FB)
                c.op(XOR)
                g(L_FR)
                c.op(XOR)
                c.i32(4)
                c.op(SHR_U)
                c.i32(1)
                c.op(AND)
            else:
                c.i32(0)

    def flag(self, p, f):
        if p is None:
            self.c.get(FLAG_LOCAL[f])
        else:
            self.fexpr(p, f)

    def cond(self, cc, p):
        """Push condition cc (0/1). p: the fused producer or None (flag locals)."""
        c = self.c
        if p is not None and p.kind == "SUB" and cc in ("e", "ne", "b", "ae", "be", "a", "l", "ge", "le", "g"):
            sg = cc in ("l", "ge", "le", "g")
            c.get(L_FA)
            if sg:
                c.sx(p.w)
            c.get(L_FB)
            if sg:
                c.sx(p.w)
            c.op({"e": EQ, "ne": NE, "b": LT_U, "ae": GE_U, "be": LE_U, "a": GT_U,
                  "l": LT_S, "ge": GE_S, "le": LE_S, "g": GT_S}[cc])
            return
        if p is not None and p.kind == "LOGIC" and cc in ("e", "ne", "s", "ns", "l", "ge", "le", "g", "be", "a"):
            c.get(L_FR)
            c.sx(p.w)
            if cc in ("e", "be"):
                c.op(EQZ)
            elif cc in ("ne", "a"):
                c.i32(0)
                c.op(NE)
            else:
                c.i32(0)
                c.op({"s": LT_S, "l": LT_S, "ns": GE_S, "ge": GE_S, "le": LE_S, "g": GT_S}[cc])
            return
        if p is not None and p.kind == "ADD" and cc in ("e", "ne"):
            c.get(L_FR)
            if cc == "e":
                c.op(EQZ)
            else:
                c.i32(0)
                c.op(NE)
            return
        neg = cc in ("no", "ae", "ne", "a", "ns", "np", "ge", "g")
        base = {"no": "o", "ae": "b", "ne": "e", "a": "be", "ns": "s", "np": "p", "ge": "l", "g": "le"}.get(cc, cc)
        if base in ("o", "b", "e", "s", "p"):
            self.flag(p, {"o": OF, "b": CF, "e": ZF, "s": SF, "p": PF}[base])
        elif base == "be":
            self.flag(p, CF)
            self.flag(p, ZF)
            c.op(OR)
        elif base == "l":
            self.flag(p, SF)
            self.flag(p, OF)
            c.op(XOR)
        elif base == "le":
            self.flag(p, ZF)
            self.flag(p, SF)
            self.flag(p, OF)
            c.op(XOR, OR)
        if neg:
            c.op(EQZ)

    def cond_of(self, i, m):
        if m == "loop":
            return None
        cc = cc_of(m, "j") if m in JCC else cc_of(m, "set") if m in SETCC else cc_of(m, "cmov")
        self.cond(cc, self.cons.get(i.address))

    def spill(self, p):
        for f in (CF, ZF, SF, OF, PF, AF):
            if p.mat & f:
                self.fexpr(p, f)
                self.c.set(FLAG_LOCAL[f])

    NATIVE_SUB = {"e", "ne", "b", "ae", "be", "a", "l", "ge", "le", "g"}

    def needs_fr(self, p):
        if p.kind != "SUB" or p.mat & ~CF:
            return True
        for m, R in p.fused:
            if m in JCC or m in SETCC or m in CMOV:
                pre = "j" if m in JCC else "set" if m in SETCC else "cmov"
                if cc_of(m, pre) not in self.NATIVE_SUB:
                    return True
            elif R != CF:
                return True
        return False

    def used(self, p):
        return p is not None and (p.mat or p.fused)

    # -- instructions ------------------------------------------------------------------------------------------------
    def push_val(self, value):
        c = self.c
        value()
        c.set(L_T0)
        c.get(4)
        c.i32(4)
        c.op(SUB)
        c.tee(4)
        c.get(L_T0)
        c.store(32)

    def st(self, k, d=None):
        """local index of ST(k) at depth d (default: the current instruction's)."""
        d = self.depth if d is None else d
        j = d - 1 - k
        if not 0 <= j < 8:
            raise Unsupported(["x87-stack-range"])
        return L_S + j

    def args(self, nin=2):
        """eax..edi, then ST0/ST1 (the callee takes nin of them; the rest are 0.0)."""
        c = self.c
        for r in range(8):
            c.get(r)
        d = self.depth
        if self.transparent:
            c.get(P_ST0)
            c.get(P_ST1)
            return
        c.get(self.st(0) if nin >= 1 and d >= 1 else L_FZ)
        c.get(self.st(1) if nin >= 2 and d >= 2 else L_FZ)

    def call_to(self, target, tail=False):
        """target guest address (int, a direct call/jump) or None (address in L_T1)."""
        c = self.c
        if self.has_sse:
            self.xmm_flush()
        if target is not None and target in self.mod.index:
            self.args(0 if self.transparent else self.callsig(target)[0])
            c.call(self.mod.index[target], tail)
        elif target is not None and target in getattr(self.mod, "thunk", {}):     # object mode: a C function
            self.args(0 if self.transparent else self.callsig(target)[0])
            c.call(self.mod.thunk[target], tail)
        else:
            if target is not None:
                c.i32(target)
            else:
                c.get(L_T1)
            self.args(0 if self.depth == 0 else 2)
            c.call(self.mod.F_ICALL, tail)

    def emit_call(self, target_known, nxt, target_code=None):
        """push nxt; call; check the popped return address; ST0 result into its slot."""
        c = self.c
        c.get(4)
        c.i32(4)
        c.op(SUB)
        c.tee(4)
        c.i32(nxt)
        c.store(32)
        self.call_to(target_known)
        nin, nout = self.call_x87.get(self.cur, (0, 0))
        if nout:
            c.set(self.st(0, self.depth - nin + nout))
        else:
            c.op(DROP)
        for r in range(7, -1, -1):
            c.set(r)
        c.tee(L_RT)
        c.i32(nxt)
        c.op(NE, IF, 0x40, UNREACHABLE, END)
        if self.has_sse:
            self.xmm_load()

    def ret_seq(self):
        c = self.c
        if self.has_sse:
            self.xmm_flush()
        c.get(L_RT)
        for r in range(8):
            c.get(r)
        c.get(self.st(0) if self.depth >= 1 else L_FZ)
        c.op(RETURN)

    def emit_insn(self, i):
        c = self.c
        xs = self.x87s.get(i.address)
        if xs is not None:
            return self.x87_emit(i, xs)
        pre, m = self.L.mnem(i)
        if m in x2w_sse.OPS and i.opcode[0] not in STRING:
            return self.sse_emit(i, m)
        ops = i.operands
        p = self.prod.get(i.address)
        up = self.used(p)
        if p is not None and not up and p.kind == "SUB" and m == "cmp":
            return
        if p is not None and not up and m == "test":
            return
        a = i.address
        if i.opcode[0] in STRING and m[:4] in ("movs", "stos", "lods", "cmps", "scas") and len(m) == 5:
            return self.string(i, pre, m[:4], self.STRING_W(i), p)
        if m in ALU:
            kind, opc = ALU[m]
            d, s = ops
            w = d.size * 8
            if p is not None and m in ("cmp", "test"):
                if m == "test" and s.type == x86.X86_OP_REG and d.type == x86.X86_OP_REG and s.reg == d.reg:
                    self.rd(i, d)
                    c.set(L_FR)
                else:
                    self.rd(i, d)
                    c.set(L_FA)
                    self.rd(i, s, w)
                    c.set(L_FB)
                    if kind == "LOGIC" or self.needs_fr(p):
                        c.get(L_FA)
                        c.get(L_FB)
                        c.op(opc)
                        c.mask(w)
                        c.set(L_FR)
                self.spill(p)
                return
            if m == "xor" and s.type == x86.X86_OP_REG and d.type == x86.X86_OP_REG and s.reg == d.reg:
                c.i32(0)
                if up:
                    c.tee(L_FR)
                self.wr_reg(i.reg_name(d.reg))
                if up:
                    self.spill(p)
                return
            if kind in ("ADC", "SBB"):
                self.flag(self.cons.get(a), CF)
                c.set(L_FC)
            mem = d.type == x86.X86_OP_MEM
            if mem:
                self.addr(i, d.mem)
                c.tee(L_EA)
                c.get(L_EA)
                c.load(w)
            else:
                self.rd(i, d)
            if up:
                c.tee(L_FA)
            self.rd(i, s, w)
            if up:
                c.tee(L_FB)
            c.op(opc)
            if kind in ("ADC", "SBB"):
                c.get(L_FC)
                c.op(opc)
            c.mask(w)
            if up:
                c.tee(L_FR)
            if mem:
                c.store(w)
            else:
                self.wr_reg(i.reg_name(d.reg))
            if up:
                self.spill(p)
            return
        if m in ("inc", "dec", "neg", "not"):
            d = ops[0]
            w = d.size * 8
            mem = d.type == x86.X86_OP_MEM
            if mem:
                self.addr(i, d.mem)
                c.tee(L_EA)
                c.get(L_EA)
                c.load(w)
            else:
                self.rd(i, d)
            if m == "neg":
                c.set(L_FB)
                c.i32(0)
                c.tee(L_FA)
                c.get(L_FB)
                c.op(SUB)
            elif m == "not":
                c.i32(MASK[w])
                c.op(XOR)
            else:
                if up:
                    c.tee(L_FA)
                c.i32(1)
                if up:
                    c.tee(L_FB)
                c.op(ADD if m == "inc" else SUB)
            c.mask(w)
            if up:
                c.tee(L_FR)
            if mem:
                c.store(w)
            else:
                self.wr_reg(i.reg_name(d.reg))
            if up:
                self.spill(p)
            return
        if m == "mov":
            d, s = ops
            w = d.size * 8
            self.wr(i, d, lambda: self.rd(i, s, w))
            return
        if m in ("movzx", "movsx"):
            d, s = ops
            sw, dw = s.size * 8, d.size * 8

            def v():
                self.rd(i, s, sw)
                if m == "movsx":
                    c.sx(sw)
                    c.mask(dw)
            self.wr(i, d, v)
            return
        if m == "lea":
            d, s = ops
            self.wr(i, d, lambda: (self.addr(i, s.mem, seg=False), c.mask(d.size * 8)))
            return
        if m == "push":
            self.push_val(lambda: self.rd(i, ops[0], 32))
            return
        if m == "pop":
            c.get(4)
            c.load(32)
            c.set(L_T0)
            c.get(4)
            c.i32(4)
            c.op(ADD)
            c.set(4)
            self.wr(i, ops[0], lambda: c.get(L_T0))
            return
        if m == "leave":
            c.get(5)
            c.tee(4)
            c.load(32)
            c.set(5)
            c.get(4)
            c.i32(4)
            c.op(ADD)
            c.set(4)
            return
        if m in ("nop", "pause", "lfence", "mfence", "sfence") or m.startswith("prefetch"):
            return
        if m in ("cld", "std"):
            if self.has_std and None in self.df_at.values():
                c.i32(1 if m == "std" else 0)
                c.set(L_DF)
            return
        if m in SETCC:
            self.wr(i, ops[0], lambda: self.cond_of(i, m), 8)
            return
        if m in CMOV:
            d, s = ops
            w = d.size * 8

            def v():
                self.rd(i, s, w)
                self.rd(i, d, w)
                self.cond_of(i, m)
                c.op(SELECT)
            self.wr(i, d, v)
            return
        if m in SHIFTS:
            return self.shift(i, m, ops, p, up)
        if m in ("shld", "shrd"):
            d, s, n = ops
            if d.size != 4:
                raise Unsupported([m + "16"])
            mem = d.type == x86.X86_OP_MEM
            # count & 31; count 0 leaves dst unchanged (the formula below gives dst for 0 since shifts by 32 wrap)
            if n.type == x86.X86_OP_IMM:
                c.i32(n.imm & 31)
            else:
                self.rd_reg("cl")
                c.i32(31)
                c.op(AND)
            c.set(L_T2)
            if mem:
                self.addr(i, d.mem)
                c.tee(L_EA)
                c.get(L_EA)
                c.load(32)
            else:
                self.rd(i, d)
            c.set(L_FA)
            c.get(L_FA)
            c.get(L_T2)
            c.op(SHL if m == "shld" else SHR_U)
            self.rd(i, s)
            c.i32(32)
            c.get(L_T2)
            c.op(SUB)
            c.op(SHR_U if m == "shld" else SHL)
            c.op(OR)
            # wasm shifts are mod 32: n = 0 would give dst | src; x86 leaves dst unchanged
            c.get(L_FA)
            c.get(L_T2)
            c.op(SELECT)
            if mem:
                c.store(32)
            else:
                self.wr_reg(i.reg_name(d.reg))
            return
        if m in ("mul", "imul"):
            return self.mul(i, m, ops, p, up)
        if m in ("div", "idiv"):
            return self.div(i, m, ops)
        if m == "cdq":
            c.get(0)
            c.i32(31)
            c.op(SHR_S)
            c.set(2)
            return
        if m == "cwde":
            c.get(0)
            c.op(EXT16S)
            c.set(0)
            return
        if m == "cbw":
            c.get(0)
            c.op(EXT8S)
            c.mask(16)
            self.wr_reg("ax")
            return
        if m == "cwd":
            c.get(0)
            c.op(EXT16S)
            c.i32(31)
            c.op(SHR_S)
            c.mask(16)
            self.wr_reg("dx")
            return
        if m == "xchg":
            d, s = ops
            w = d.size * 8
            if d.type == x86.X86_OP_REG and s.type == x86.X86_OP_REG and d.reg == s.reg:
                return
            if d.type == x86.X86_OP_MEM:
                d, s = s, d
            self.rd(i, d, w)
            c.set(L_T2)
            if s.type == x86.X86_OP_MEM:
                self.addr(i, s.mem)
                c.tee(L_EA)
                c.load(w)
                self.wr_reg(i.reg_name(d.reg))
                c.get(L_EA)
                c.get(L_T2)
                c.store(w)
            else:
                self.rd(i, s, w)
                self.wr_reg(i.reg_name(d.reg))
                c.get(L_T2)
                self.wr_reg(i.reg_name(s.reg))
            return
        if m in ("bt", "bts", "btr", "btc"):
            return self.bt(i, m, ops, p, up)
        if m in ("bsf", "bsr"):
            d, s = ops
            if d.size != 4:
                raise Unsupported([m + "16"])
            self.rd(i, s)
            c.tee(L_FR)
            c.op(CTZ if m == "bsf" else CLZ)
            if m == "bsr":
                c.set(L_T2)
                c.i32(31)
                c.get(L_T2)
                c.op(SUB)
            self.rd(i, d)
            c.get(L_FR)
            c.op(SELECT)
            self.wr_reg(i.reg_name(d.reg))
            if up:
                self.spill(p)
            return
        if m == "bswap":
            r = RI[i.reg_name(ops[0].reg)]
            c.get(r)                     # [b3 b2 b1 b0] -> rotr 8 & ff00ff00 = [b0 . b2 .], rotl 8 & 00ff00ff = [. b1 . b3]
            c.i32(8)
            c.op(ROTR)
            c.i32(0xff00ff00)
            c.op(AND)
            c.get(r)
            c.i32(8)
            c.op(ROTL)
            c.i32(0x00ff00ff)
            c.op(AND, OR)
            c.set(r)
            return
        if m == "sahf":
            self.rd_reg("ah")
            c.set(L_FA)
            if up:
                self.spill(p)
            return
        if m == "lahf":
            pc = self.cons.get(a)
            self.flag(pc, SF)
            c.i32(7)
            c.op(SHL)
            self.flag(pc, ZF)
            c.i32(6)
            c.op(SHL, OR)
            self.flag(pc, AF)
            c.i32(4)
            c.op(SHL, OR)
            self.flag(pc, PF)
            c.i32(2)
            c.op(SHL, OR)
            self.flag(pc, CF)
            c.op(OR)
            c.i32(2)
            c.op(OR)
            self.wr_reg("ah")
            return
        if m in ("stc", "clc", "cmc"):
            if m == "cmc":
                self.flag(self.cons.get(a), CF)
                c.op(EQZ)
            else:
                c.i32(1 if m == "stc" else 0)
            c.set(L_FA)
            if up:
                self.spill(p)
            return
        if m == "xadd":
            d, s = ops
            w = d.size * 8
            mem = d.type == x86.X86_OP_MEM
            if mem:
                self.addr(i, d.mem)
                c.tee(L_EA)
                c.load(w)
            else:
                self.rd(i, d)
            c.set(L_FA)
            self.rd(i, s, w)
            c.set(L_FB)
            c.get(L_FA)
            self.wr_reg(i.reg_name(s.reg))
            c.get(L_FA)
            c.get(L_FB)
            c.op(ADD)
            c.mask(w)
            c.set(L_FR)
            if mem:
                c.get(L_EA)
                c.get(L_FR)
                c.store(w)
            else:
                c.get(L_FR)
                self.wr_reg(i.reg_name(d.reg))
            if up:
                self.spill(p)
            return
        if m == "cmpxchg":
            d, s = ops
            w = d.size * 8
            acc = {8: "al", 16: "ax", 32: "eax"}[w]
            mem = d.type == x86.X86_OP_MEM
            if mem:
                self.addr(i, d.mem)
                c.tee(L_EA)
                c.load(w)
            else:
                self.rd(i, d)
            c.set(L_FB)
            self.rd_reg(acc)
            c.set(L_FA)
            c.get(L_FA)
            c.get(L_FB)
            c.op(SUB)
            c.mask(w)
            c.set(L_FR)
            # equal: dst = src; else acc = dst (dst written back unchanged)
            if mem:
                c.get(L_EA)
                self.rd(i, s, w)
                c.get(L_FB)
                c.get(L_FR)
                c.op(EQZ, SELECT)
                c.store(w)
            else:
                self.rd(i, s, w)
                c.get(L_FB)
                c.get(L_FR)
                c.op(EQZ, SELECT)
                self.wr_reg(i.reg_name(d.reg))
            c.get(L_FA)
            c.get(L_FB)
            c.get(L_FR)
            c.op(EQZ, SELECT)
            self.wr_reg(acc)
            if up:
                self.spill(p)
            return
        if m == "call":
            o = ops[0]
            nxt = a + i.size
            if o.type == x86.X86_OP_IMM:
                self.emit_call(o.imm, nxt)
            else:
                self.rd(i, o, 32)
                c.set(L_T1)
                self.emit_call(None, nxt)
            return
        if m in JCC or m in ("jmp", "ret", "loop", "jecxz", "int3", "hlt", "ud2", "retf", "int", "into"):
            return      # terminators
        raise Unsupported([m])

    def shift(self, i, m, ops, p, up):
        c = self.c
        d = ops[0]
        w = d.size * 8
        s = ops[1] if len(ops) > 1 else None
        imm = s is None or s.type == x86.X86_OP_IMM
        cnt = ((s.imm if s is not None else 1) & 31) if imm else None
        if imm and cnt == 0:
            return
        if p is not None:
            p.cnt = cnt or 0
        mem = d.type == x86.X86_OP_MEM
        if mem:
            self.addr(i, d.mem)
            c.tee(L_EA)
            c.get(L_EA)
            c.load(w)
        else:
            self.rd(i, d)
        if up:
            c.tee(L_FA)
        k = SHIFTS[m]
        if k in ("ROL", "ROR") and w < 32:
            # rotate within w bits: count mod w
            c.set(L_T2)
            if imm:
                c.i32(cnt % w)
            else:
                self.rd_reg("cl")
                c.i32(31)
                c.op(AND)
                c.i32(w)
                c.op(REM_U)
            c.set(L_T0)
            if k == "ROR":   # ror n == rol (w - n) mod w
                c.i32(w)
                c.get(L_T0)
                c.op(SUB)
                c.i32(w)
                c.op(REM_U)
                c.set(L_T0)
            c.get(L_T2)
            c.get(L_T0)
            c.op(SHL)
            c.get(L_T2)
            c.i32(w)
            c.get(L_T0)
            c.op(SUB)
            c.op(SHR_U, OR)
            c.mask(w)
        else:
            if k == "SAR":
                c.sx(w)
            if imm:
                c.i32(cnt)
            else:
                self.rd_reg("cl")
                c.i32(31)
                c.op(AND)
            c.op({"SHL": SHL, "SHR": SHR_U, "SAR": SHR_S, "ROL": ROTL, "ROR": ROTR}[k])
            c.mask(w)
        if up:
            c.tee(L_FR)
        if mem:
            c.store(w)
        else:
            self.wr_reg(i.reg_name(d.reg))
        if up:
            self.spill(p)

    def mul(self, i, m, ops, p, up):
        c = self.c
        if len(ops) == 1:
            s = ops[0]
            w = s.size * 8
            sg = m == "imul"
            if w == 32:
                c.get(0)
                c.op(X64S if sg else X64U)
                self.rd(i, s)
                c.op(X64S if sg else X64U)
                c.op(I64_MUL)
                c.set(L_Q0)
                c.get(L_Q0)
                c.op(WRAP)
                c.set(0)
                c.get(L_Q0)
                c.i64(32)
                c.op(I64_SHR_U, WRAP)
                c.set(2)
                if up:
                    # CF=OF: upper half is not the extension of the lower
                    c.get(2)
                    if sg:
                        c.get(0)
                        c.i32(31)
                        c.op(SHR_S)
                        c.op(NE)
                    else:
                        c.i32(0)
                        c.op(NE)
                    c.set(L_FA)
                    c.get(0)
                    c.set(L_FR)
            else:
                acc = "al" if w == 8 else "ax"
                self.rd_reg(acc)
                if sg:
                    c.sx(w)
                self.rd(i, s)
                if sg:
                    c.sx(w)
                c.op(MUL)
                c.set(L_T2)
                if w == 8:
                    c.get(L_T2)
                    c.mask(16)
                    self.wr_reg("ax")
                else:
                    c.get(L_T2)
                    c.mask(16)
                    self.wr_reg("ax")
                    c.get(L_T2)
                    c.i32(16)
                    c.op(SHR_U)
                    c.mask(16)
                    self.wr_reg("dx")
                if up:
                    c.get(L_T2)
                    if sg:
                        c.get(L_T2)
                        c.sx(w)
                        c.op(NE)
                    else:
                        c.i32(w)
                        c.op(SHR_U)
                        c.i32(0)
                        c.op(NE)
                    c.set(L_FA)
                    c.get(L_T2)
                    c.mask(w)
                    c.set(L_FR)
            if up:
                self.spill(p)
            return
        d = ops[0]
        s1, s2 = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
        w = d.size * 8
        if w != 32:
            raise Unsupported(["imul16"])
        if not up:
            self.rd(i, s1)
            self.rd(i, s2, 32)
            c.op(MUL)
            self.wr_reg(i.reg_name(d.reg))
            return
        self.rd(i, s1)
        c.op(X64S)
        self.rd(i, s2, 32)
        c.op(X64S)
        c.op(I64_MUL)
        c.set(L_Q0)
        c.get(L_Q0)
        c.op(WRAP)
        c.tee(L_FR)
        self.wr_reg(i.reg_name(d.reg))
        c.get(L_Q0)
        c.get(L_FR)
        c.op(X64S, I64_NE)
        c.set(L_FA)
        self.spill(p)

    def div(self, i, m, ops):
        c = self.c
        s = ops[0]
        w = s.size * 8
        sg = m == "idiv"
        if w == 32:
            # edx:eax / src -> eax, edx. Divide by zero traps in wasm; a quotient that does not fit is #DE: trap.
            c.get(2)
            c.op(X64U)
            c.i64(32)
            c.op(I64_SHL)
            c.get(0)
            c.op(X64U, I64_OR)
            c.set(L_Q0)
            self.rd(i, s)
            c.op(X64S if sg else X64U)
            c.set(L_Q1)
            c.get(L_Q0)
            c.get(L_Q1)
            c.op(I64_DIV_S if sg else I64_DIV_U)
            c.tee(L_Q2)
            c.get(L_Q2)
            c.op(WRAP)
            c.op(X64S if sg else X64U)
            c.op(I64_NE, IF, 0x40, UNREACHABLE, END)
            c.get(L_Q0)
            c.get(L_Q1)
            c.op(I64_REM_S if sg else I64_REM_U, WRAP)
            c.set(2)
            c.get(L_Q2)
            c.op(WRAP)
            c.set(0)
            return
        # 8: ax / r8 -> al, ah ; 16: dx:ax / r16 -> ax, dx
        if w == 8:
            self.rd_reg("ax")
            if sg:
                c.sx(16)
        else:
            self.rd_reg("dx")
            c.i32(16)
            c.op(SHL)
            self.rd_reg("ax")
            c.op(OR)
        c.set(L_T0)
        self.rd(i, s)
        if sg:
            c.sx(w)
        c.set(L_T1)
        c.get(L_T0)
        c.get(L_T1)
        c.op(DIV_S if sg else DIV_U)
        c.tee(L_T2)
        if sg:
            c.get(L_T2)
            c.sx(w)
            c.op(NE)
        else:
            c.i32(MASK[w])
            c.op(GT_U)
        c.op(IF, 0x40, UNREACHABLE, END)
        c.get(L_T0)
        c.get(L_T1)
        c.op(REM_S if sg else REM_U)
        c.mask(w)
        c.set(L_T0)
        if w == 8:
            c.get(L_T2)
            c.mask(8)
            c.get(L_T0)
            c.i32(8)
            c.op(SHL, OR)
            self.wr_reg("ax")
        else:
            c.get(L_T2)
            c.mask(16)
            self.wr_reg("ax")
            c.get(L_T0)
            self.wr_reg("dx")

    def bt(self, i, m, ops, p, up):
        c = self.c
        d, s = ops
        w = d.size * 8
        if d.type == x86.X86_OP_MEM and s.type == x86.X86_OP_REG:
            # bit string: address + (signed bit offset >> 3), aligned to the operand
            self.addr(i, d.mem)
            self.rd(i, s, 32)
            c.i32(5 if w == 32 else 4)
            c.op(SHR_S)
            c.i32(w // 8)
            c.op(MUL, ADD)
            c.set(L_EA)
            self.rd(i, s, 32)
            c.i32(w - 1)
            c.op(AND)
            c.set(L_T2)
            c.get(L_EA)
            c.load(w)
        else:
            if d.type == x86.X86_OP_MEM:
                self.addr(i, d.mem)
                c.set(L_EA)
                c.get(L_EA)
                c.load(w)
            else:
                self.rd(i, d)
            self.rd(i, s, w)
            c.i32(w - 1)
            c.op(AND)
            c.set(L_T2)
        c.set(L_T0)
        c.get(L_T0)
        c.get(L_T2)
        c.op(SHR_U)
        c.i32(1)
        c.op(AND)
        c.set(L_FR)
        if m != "bt":
            c.get(L_T0)
            c.i32(1)
            c.get(L_T2)
            c.op(SHL)
            if m == "bts":
                c.op(OR)
            elif m == "btr":
                c.i32(-1)
                c.op(XOR, AND)
            else:
                c.op(XOR)
            c.set(L_T0)
            if d.type == x86.X86_OP_MEM:
                c.get(L_EA)
                c.get(L_T0)
                c.store(w)
            else:
                c.get(L_T0)
                self.wr_reg(i.reg_name(d.reg))
        if up:
            self.spill(p)

    def delta(self, n):
        """push +n, or -n under DF."""
        c = self.c
        df = self.df_at.get(self.cur, 0)
        if df is not None:
            c.i32(-n if df else n)
        else:
            c.i32(-n)
            c.i32(n)
            c.get(L_DF)
            c.op(SELECT)

    def adv(self, r, n):
        c = self.c
        c.get(r)
        self.delta(n)
        c.op(ADD)
        c.set(r)

    def string_once(self, kind, w, p):
        c = self.c
        n = w // 8
        acc = {8: "al", 16: "ax", 32: "eax"}[w]
        if kind == "movs":
            c.get(7)
            c.get(6)
            c.load(w)
            c.store(w)
            self.adv(6, n)
            self.adv(7, n)
        elif kind == "stos":
            c.get(7)
            self.rd_reg(acc)
            c.store(w)
            self.adv(7, n)
        elif kind == "lods":
            c.get(6)
            c.load(w)
            self.wr_reg(acc)
            self.adv(6, n)
        elif kind == "cmps":
            c.get(6)
            c.load(w)
            c.set(L_FA)
            c.get(7)
            c.load(w)
            c.set(L_FB)
            c.get(L_FA)
            c.get(L_FB)
            c.op(SUB)
            c.mask(w)
            c.set(L_FR)
            self.adv(6, n)
            self.adv(7, n)
        elif kind == "scas":
            self.rd_reg(acc)
            c.set(L_FA)
            c.get(7)
            c.load(w)
            c.set(L_FB)
            c.get(L_FA)
            c.get(L_FB)
            c.op(SUB)
            c.mask(w)
            c.set(L_FR)
            self.adv(7, n)

    def string(self, i, pre, kind, w, p):
        c = self.c
        if not pre:
            self.string_once(kind, w, p)
            if p is not None and self.used(p):
                self.spill(p)
            return
        n = w // 8
        df = self.df_at.get(i.address, 0)
        if kind == "movs" and df == 1:
            # backward: elements from the top down; memmove unless the source starts inside the destination
            c.get(1)
            c.i32(0x40000000 // n)
            c.op(GE_U, IF, 0x40, UNREACHABLE, END)
            c.get(1)
            c.i32(n.bit_length() - 1)
            c.op(SHL)
            c.tee(L_T0)
            c.i32(n)
            c.op(SUB)
            c.set(L_T2)                         # bytes - n: lowest element offset below esi/edi
            c.get(6)
            c.get(L_T2)
            c.op(SUB)
            c.i32(GSIZE)
            c.op(GE_U)
            c.get(7)
            c.get(L_T2)
            c.op(SUB)
            c.i32(GSIZE)
            c.op(GE_U, OR)
            c.op(IF, 0x40, UNREACHABLE, END)
            c.get(6)
            c.get(7)
            c.op(SUB)
            c.get(L_T0)
            c.op(LT_U)
            c.get(6)
            c.get(7)
            c.op(NE, AND)
            c.op(IF, 0x40)
            self.rep_loop(kind, w, p, pre)
            c.op(ELSE)
            c.get(7)
            c.get(L_T2)
            c.op(SUB)
            c.i32(G)
            c.op(ADD)
            c.get(6)
            c.get(L_T2)
            c.op(SUB)
            c.i32(G)
            c.op(ADD)
            c.get(L_T0)
            c.op(0xfc, 0x0a, 0x00, 0x00)
            c.get(6)
            c.get(L_T0)
            c.op(SUB)
            c.set(6)
            c.get(7)
            c.get(L_T0)
            c.op(SUB)
            c.set(7)
            c.i32(0)
            c.set(1)
            c.op(END)
            return
        if kind == "movs" and df == 0:
            # forward copy == memmove unless the destination starts inside the source; keep G + a from wrapping
            c.get(1)
            c.i32(0x40000000 // n)
            c.op(GE_U)
            c.get(6)
            c.i32(GSIZE)
            c.op(GE_U, OR)
            c.get(7)
            c.i32(GSIZE)
            c.op(GE_U, OR)
            c.op(IF, 0x40, UNREACHABLE, END)
            c.get(1)
            c.i32(n.bit_length() - 1)
            c.op(SHL)
            c.set(L_T0)
            c.get(7)
            c.get(6)
            c.op(SUB)
            c.get(L_T0)
            c.op(LT_U)
            c.get(7)
            c.get(6)
            c.op(NE, AND)
            c.op(IF, 0x40)
            self.rep_loop(kind, w, p, pre)
            c.op(ELSE)
            c.get(7)
            c.i32(G)
            c.op(ADD)
            c.get(6)
            c.i32(G)
            c.op(ADD)
            c.get(L_T0)
            c.op(0xfc, 0x0a, 0x00, 0x00)
            c.get(6)
            c.get(L_T0)
            c.op(ADD)
            c.set(6)
            c.get(7)
            c.get(L_T0)
            c.op(ADD)
            c.set(7)
            c.i32(0)
            c.set(1)
            c.op(END)
            return
        if kind == "stos" and df == 0:
            c.get(1)
            c.i32(0x40000000 // n)
            c.op(GE_U)
            c.get(7)
            c.i32(GSIZE)
            c.op(GE_U, OR)
            c.op(IF, 0x40, UNREACHABLE, END)
            c.get(1)
            c.i32(n.bit_length() - 1)
            c.op(SHL)
            c.set(L_T0)
            if w == 8:
                c.i32(1)
            else:
                self.rd_reg({16: "ax", 32: "eax"}[w])
                c.get(0)
                c.i32(0xff)
                c.op(AND)
                c.i32(0x01010101 & MASK[w])
                c.op(MUL, EQ)
            c.op(IF, 0x40)
            c.get(7)
            c.i32(G)
            c.op(ADD)
            c.get(0)
            c.get(L_T0)
            c.op(0xfc, 0x0b, 0x00)
            c.get(7)
            c.get(L_T0)
            c.op(ADD)
            c.set(7)
            c.i32(0)
            c.set(1)
            c.op(ELSE)
            self.rep_loop(kind, w, p, pre)
            c.op(END)
            return
        self.rep_loop(kind, w, p, pre)
        if p is not None and self.used(p):
            self.spill(p)

    def rep_loop(self, kind, w, p, pre):
        c = self.c
        c.op(BLOCK, 0x40, LOOP, 0x40)
        c.get(1)
        c.op(EQZ)
        c.br(1, True)
        self.string_once(kind, w, p)
        c.get(1)
        c.i32(1)
        c.op(SUB)
        c.set(1)
        if kind in ("cmps", "scas"):
            c.get(L_FR)
            if pre in ("repne", "repnz"):
                c.op(EQZ)
            else:
                c.i32(0)
                c.op(NE)
            c.br(1, True)
        c.br(0)
        c.op(END, END)


    # -- x87 ---------------------------------------------------------------------------------------------------------
    def x87_decode(self):
        self.x87s = {}
        for n in self.rpo_list:
            for i in self.nodes[n]["insns"]:
                xs = x87_sem(i)
                if xs is not None:
                    self.x87s[i.address] = xs

    def opaque(self, t):
        return t in self.foreign_targets and self.mod.x87sig(t) is None

    def callsig(self, t):
        return self.mod.x87sig(t) or (0, 0)

    def x87_flow(self, full=False):
        """Static x87 depth per instruction. sig = (ST args read at entry, ST results at return).
        Without x87 code (and not full) the function is x87-transparent: depth 0, tail calls forward ST0/ST1 and
        return_call hands back the callee's ST0, so no callee signature is needed (callers that need this function's
        signature ask Module.x87sig, which runs the full analysis)."""
        has = bool(self.x87s)
        self.call_x87, self.depth_at, self.depth_after, self.node_depth = {}, {}, {}, {}
        self.approx = any(x[0] in ("math1", "fptan", "fpatan", "fyl2x") or
                          (x[0] == "ld_c" and x[3] not in (0.0, 1.0)) for x in self.x87s.values())
        self.transparent = not has and not full
        if self.transparent:
            self.sig = (0, 0)
            return

        def run(E, strict):
            din, deficit, outs = {self.rpo_list[0]: E}, 0, []
            for n in self.rpo_list:
                if n not in din:
                    continue
                d = din[n]
                node = self.nodes[n]
                self.node_depth[n] = d
                if node["kind"][0] == "tail":
                    if self.opaque(node["kind"][1]):
                        continue
                    cn, co = self.callsig(node["kind"][1])
                    if strict and d != cn:
                        if has:
                            raise Unsupported(["x87-tail-depth"])
                    deficit = max(deficit, cn - d)
                    outs.append(d - cn + co)
                    continue
                insns = node["insns"]
                for j, i in enumerate(insns):
                    a = i.address
                    xs = self.x87s.get(a)
                    if xs is not None:
                        need, delta = xs[1], xs[2]
                    elif has and self.L.mnem(i)[1] == "call":
                        o = i.operands[0]
                        sig = self.mod.x87sig(o.imm) if o.type == x86.X86_OP_IMM else None
                        if sig is None:     # unknown callee: it returns ST0 iff the next x87 use needs one more
                            nxt = next((self.x87s[k.address] for k in insns[j + 1:] if k.address in self.x87s), None)
                            sig = (0, 1 if nxt is not None and nxt[1] > d else 0)
                        self.call_x87[a] = sig
                        need, delta = sig[0], sig[1] - sig[0]
                    else:
                        need, delta = 0, 0
                    deficit = max(deficit, need - d)
                    if strict and (need > d or d + delta > 8):
                        raise Unsupported(["x87-stack-range"])
                    self.depth_at[a] = d
                    d += delta
                    self.depth_after[a] = d
                term = node.get("term", ("trap",))
                if term[0] == "ret":
                    outs.append(d)
                elif term[0] == "tail" and self.opaque(term[1]):
                    pass                # a foreign exit of unknown signature takes the live ST0/ST1, returns its ST0
                elif term[0] == "tail":
                    cn, co = self.callsig(term[1])
                    if strict and has and d != cn:
                        raise Unsupported(["x87-tail-depth"])
                    deficit = max(deficit, cn - d)
                    outs.append(d - cn + co)
                for sc in node["succ"]:
                    if sc in din and din[sc] != d:
                        if strict:
                            raise Unsupported(["x87-depth-merge"])
                    else:
                        din[sc] = d
            return deficit, outs

        deficit, _ = run(0, False)
        nin = max(0, deficit)
        if nin > 2:
            raise Unsupported(["x87-args>2"])
        _, outs = run(nin, True)
        outs = set(outs)
        if len(outs) > 1 or (outs and max(outs) > 1) or (outs and min(outs) < 0):
            raise Unsupported(["x87-return-depth"])
        self.sig = (nin, outs.pop() if outs else 0)

    def mem_load(self, i, kind):
        c = self.c
        mo = next(o for o in i.operands if o.type == x86.X86_OP_MEM)
        self.addr(i, mo.mem)
        if kind == "f32":
            c.op(F32_LOAD)
            c.b += b"\x00" + uleb(G)
            c.op(F64_PROMOTE)
        elif kind == "f64":
            c.op(F64_LOAD)
            c.b += b"\x00" + uleb(G)
        elif kind == "i64":
            c.op(I64_LOAD)
            c.b += b"\x00" + uleb(G)
            c.op(F64_CVT_I64S)
        else:
            c.load(32 if kind == "i32" else 16, signed=(kind == "i16"))
            c.op(F64_CVT_I32S)

    def x87_nan(self):
        """f64 result on the stack, operands in FT0/FT1: a NaN result becomes Unicorn's (QEMU x87 rules, default NaN
        0xfff8000000000000 = the real indefinite); wasm would give the host's (+NaN on ARM)."""
        c = self.c
        c.tee(L_FN)
        c.get(L_FN)
        c.op(F64_NE, IF, 0x40)
        c.get(L_FT0)
        c.op(0xbd)
        c.get(L_FT1)
        c.op(0xbd)
        c.call(self.mod.F_NAN64)
        c.op(0xbf)
        c.set(L_FN)
        c.op(END)
        c.get(L_FN)

    def round_fcw(self):
        """f64 on the stack -> rounded to an integer by the x87 control word RC."""
        c = self.c
        c.set(L_FT1)
        c.get(L_FT1)
        c.op(F64_CEIL)
        c.get(L_FT1)
        c.op(F64_TRUNC)
        c.gget(self.mod.G_FCW)
        c.i32(10)
        c.op(SHR_U)
        c.i32(3)
        c.op(AND)
        c.tee(L_T2)
        c.i32(2)
        c.op(EQ, SELECT)
        c.get(L_FT1)
        c.op(F64_NEAREST)
        c.get(L_FT1)
        c.op(F64_FLOOR)
        c.get(L_T2)
        c.i32(0)
        c.op(EQ, SELECT)
        c.get(L_T2)
        c.i32(2)
        c.op(GE_U, SELECT)

    def src(self, i, spec):
        c = self.c
        if spec[0] == "st":
            c.get(self.st(spec[1]))
        elif spec[0] == "m":
            self.mem_load(i, spec[1])
        else:
            c.f64(0.0)

    def x87_emit(self, i, xs):
        c = self.c
        op, need, delta, a = xs
        d = self.depth
        if op == "nop":
            return
        if op == "ld_m":
            self.mem_load(i, a)
            c.set(self.st(0, d + 1))
        elif op == "ld_st":
            c.get(self.st(a))
            c.set(self.st(0, d + 1))
        elif op == "ld_c":
            c.f64(a)
            c.set(self.st(0, d + 1))
        elif op == "st_m":
            mo = next(o for o in i.operands if o.type == x86.X86_OP_MEM)
            self.addr(i, mo.mem)
            c.get(self.st(0))
            if a == "f32":
                c.op(F32_DEMOTE, F32_STORE)
                c.b += b"\x00" + uleb(G)
            elif a == "f64":
                c.op(F64_STORE)
                c.b += b"\x00" + uleb(G)
            else:
                w = {"i16": 16, "i32": 32, "i64": 64}[a.rstrip("t")]
                if a.endswith("t"):
                    c.op(F64_TRUNC)
                else:
                    self.round_fcw()
                c.set(L_FT1)
                lim = float(1 << (w - 1))
                if w == 64:
                    c.get(L_FT1)
                    c.op(0xfc, 0x06)
                    c.i64(-(1 << 63))
                else:
                    c.get(L_FT1)
                    c.op(0xfc, 0x02)
                    if w == 16:
                        c.mask(16)
                    c.i32(1 << (w - 1))
                c.get(L_FT1)
                c.f64(-lim)
                c.op(F64_GE)
                c.get(L_FT1)
                c.f64(lim)
                c.op(F64_LT, AND, SELECT)
                if w == 64:
                    c.op(I64_STORE)
                    c.b += b"\x00" + uleb(G)
                else:
                    c.store(w)
        elif op == "st_st":
            c.get(self.st(0))
            c.set(self.st(a))
        elif op == "fxch":
            c.get(self.st(0))
            c.set(L_FT0)
            c.get(self.st(a))
            c.set(self.st(0))
            c.get(L_FT0)
            c.set(self.st(a))
        elif op == "arith":
            dst, sa, sb, o = a
            self.src(i, sa)
            c.tee(L_FT0)
            self.src(i, sb)
            c.tee(L_FT1)
            c.op({"add": F64_ADD, "mul": F64_MUL, "sub": F64_SUB, "div": F64_DIV}[o])
            self.x87_nan()
            c.set(self.st(dst))
        elif op == "un":
            c.get(self.st(0))
            if a == "rnd":
                self.round_fcw()
            elif a == "sqrt":
                c.tee(L_FT0)
                c.tee(L_FT1)
                c.op(F64_SQRT)
                self.x87_nan()
            else:
                c.op({"neg": F64_NEG, "abs": F64_ABS, "sqrt": F64_SQRT}[a])
            c.set(self.st(0))
        elif op == "math1":
            c.get(self.st(0))
            c.call(self.mod.F_MATH[a])
            c.set(self.st(0))
        elif op == "fptan":
            c.get(self.st(0))
            c.call(self.mod.F_MATH["tan"])
            c.set(self.st(0))
            c.f64(1.0)
            c.set(self.st(0, d + 1))
        elif op == "fpatan":
            c.get(self.st(1))
            c.get(self.st(0))
            c.call(self.mod.F_MATH["atan2"])
            c.set(self.st(1))
        elif op == "fyl2x":
            c.get(self.st(1))
            c.get(self.st(0))
            c.call(self.mod.F_MATH["log2"])
            c.op(F64_MUL)
            c.set(self.st(1))
        elif op == "cmp":
            spec, how = a
            c.get(self.st(0))
            c.set(L_FT0)
            self.src(i, spec)
            c.set(L_FT1)
            c.get(L_FT0)
            c.get(L_FT0)
            c.op(F64_NE)
            c.get(L_FT1)
            c.get(L_FT1)
            c.op(F64_NE, OR)
            c.set(L_T2)                      # unordered
            if how == "sw":
                c.i32(0x4500)
                c.i32(0x100)
                c.i32(0x4000)
                c.i32(0)
                c.get(L_FT0)
                c.get(L_FT1)
                c.op(F64_EQ, SELECT)
                c.get(L_FT0)
                c.get(L_FT1)
                c.op(F64_LT, SELECT)
                c.get(L_T2)
                c.op(SELECT)
                c.set(L_SW)
            else:
                p = self.prod.get(i.address)
                if self.used(p):
                    c.get(L_FT0)
                    c.get(L_FT1)
                    c.op(F64_LT)
                    c.get(L_T2)
                    c.op(OR)
                    c.set(L_FA)
                    c.get(L_FT0)
                    c.get(L_FT1)
                    c.op(F64_EQ)
                    c.get(L_T2)
                    c.op(OR)
                    c.set(L_FB)
                    c.get(L_T2)
                    c.set(L_FR)
                    self.spill(p)
        elif op == "fxam":
            c.get(self.st(0))
            c.set(L_FT0)
            c.i32(0x100)                     # NaN
            c.i32(0x500)                     # infinity
            c.i32(0x4000)                    # zero
            c.i32(0x400)                     # normal (no 80-bit denormal comes from a load)
            c.get(L_FT0)
            c.f64(0.0)
            c.op(F64_EQ, SELECT)
            c.get(L_FT0)
            c.op(F64_ABS)
            c.f64(math.inf)
            c.op(F64_EQ, SELECT)
            c.get(L_FT0)
            c.get(L_FT0)
            c.op(F64_NE, SELECT)
            c.get(L_FT0)
            c.op(0xbd)                       # i64.reinterpret_f64: sign -> C1
            c.i64(63)
            c.op(I64_SHR_U, WRAP)
            c.i32(9)
            c.op(SHL, OR)
            c.set(L_SW)
        elif op in ("fnstsw_ax", "fnstsw_m"):
            if op == "fnstsw_m":
                mo = next(o for o in i.operands if o.type == x86.X86_OP_MEM)
                self.addr(i, mo.mem)
            c.get(L_SW)
            c.i32(((8 - d) & 7) << 11)
            c.op(OR)
            if op == "fnstsw_m":
                c.store(16)
            else:
                self.wr_reg("ax")
        elif op == "fldcw":
            mo = next(o for o in i.operands if o.type == x86.X86_OP_MEM)
            self.addr(i, mo.mem)
            c.load(16)
            c.gset(self.mod.G_FCW)
        elif op == "fnstcw":
            mo = next(o for o in i.operands if o.type == x86.X86_OP_MEM)
            self.addr(i, mo.mem)
            c.gget(self.mod.G_FCW)
            c.store(16)
        elif op == "fcmov":
            k, cc = a
            c.get(self.st(k))
            c.get(self.st(0))
            self.cond(cc, self.cons.get(i.address))
            c.op(SELECT)
            c.set(self.st(0))
        else:
            raise Unsupported(["x87-op-" + op])

    # -- control flow ------------------------------------------------------------------------------------------------
    def emit_tree(self, x, ctx):
        ys = sorted((y for y in self.kids[x] if y in self.merge), key=lambda y: -self.rpo[y])
        if x in self.loop_hdr:
            self.c.op(LOOP, 0x40)
            self.node_within(x, ys, [("loop", x)] + ctx)
            self.c.op(END)
        else:
            self.node_within(x, ys, ctx)

    def node_within(self, x, ys, ctx):
        if ys:
            self.c.op(BLOCK, 0x40)
            self.node_within(x, ys[1:], [("block", ys[0])] + ctx)
            self.c.op(END)
            self.emit_tree(ys[0], ctx)
        else:
            self.emit_node(x, ctx)

    def is_br(self, x, t):
        return self.dispatch or self.rpo[t] <= self.rpo[x] or t in self.merge

    def branch(self, x, t, ctx):
        c = self.c
        if self.dispatch:
            c.i32(self.rpo[t])
            c.set(L_PC)
            c.br(ctx.index(("dloop", None)))
        elif self.rpo[t] <= self.rpo[x]:
            c.br(ctx.index(("loop", t)))
        elif t in self.merge:
            c.br(ctx.index(("block", t)))
        else:
            self.emit_tree(t, ctx)

    def br_depth(self, x, t, ctx):
        if self.dispatch:
            return None
        if self.rpo[t] <= self.rpo[x]:
            return ctx.index(("loop", t))
        if t in self.merge:
            return ctx.index(("block", t))
        return None

    def emit_node(self, x, ctx):
        c = self.c
        n = self.nodes[x]
        k = n["kind"]
        if k[0] == "tail":
            self.depth = self.node_depth.get(x, 0)
            self.call_to(k[1], tail=True)
            return
        if k[0] == "trap":
            c.op(UNREACHABLE)
            return
        insns = n["insns"]
        for i in insns:
            self.cur = i.address
            self.depth = self.depth_at.get(i.address, 0)
            self.emit_insn(i)
        self.cur = insns[-1].address
        self.depth = self.depth_end = self.depth_after.get(insns[-1].address, self.depth)
        last = insns[-1]
        term = n["term"]
        m = self.L.mnem(last)[1]
        if term[0] == "goto" or term[0] == "goto_cond":
            if term[0] == "goto_cond" and m == "loop":
                self.adv_loop()
            self.branch(x, n["succ"][0], ctx)
        elif term[0] == "cond":
            t, f = n["succ"]
            if m == "loop":
                self.adv_loop()
                c.get(1)
            elif m == "jecxz":
                c.get(1)
                c.op(EQZ)
            else:
                self.cond_of(last, m)
            dt, df = self.br_depth(x, t, ctx), self.br_depth(x, f, ctx)
            if dt is not None:
                c.br(dt, True)
                self.branch(x, f, ctx)
            elif df is not None:
                c.op(EQZ)
                c.br(df, True)
                self.branch(x, t, ctx)
            else:
                c.op(IF, 0x40)
                ctx2 = [("if", None)] + ctx
                self.branch(x, t, ctx2)
                c.op(ELSE)
                self.branch(x, f, ctx2)
                c.op(END)
        elif term[0] == "tail":
            self.call_to(term[1], tail=True)
        elif term[0] == "ret":
            c.get(4)
            c.load(32)
            c.set(L_RT)
            imm = last.operands[0].imm if last.operands else 0
            c.get(4)
            c.i32(4 + imm)
            c.op(ADD)
            c.set(4)
            self.ret_seq()
        elif term[0] == "ijmp":
            self.rd(last, last.operands[0], 32)
            c.set(L_T1)
            self.call_to(None, tail=True)
        elif term[0] == "switch":
            self.switch(x, last, ctx, term[1])
        elif term[0] == "dswitch":
            self.dswitch(x, last, ctx, term[1])
        elif term[0] == "trap":
            c.op(UNREACHABLE)
        else:
            raise Unsupported(["term-" + term[0]])

    def adv_loop(self):
        c = self.c
        c.get(1)
        c.i32(1)
        c.op(SUB)
        c.set(1)

    def switch(self, x, i, ctx, slots):
        """jmp [idx*4 + T]: br_table on idx over the table slots; other slots trap."""
        c = self.c
        mem = i.operands[0].mem
        nid_of = lambda t: self.by_addr.get(t, self.by_addr.get(("syn", "tail", t), self.by_addr.get(("syn", "trap", t))))  # noqa
        kmin, kmax = min(slots), max(slots)
        targets = list(dict.fromkeys(nid_of(slots[k]) for k in sorted(slots)))
        pos = {t: j for j, t in enumerate(targets)}
        nt = len(targets)
        c.op(*([BLOCK, 0x40] * (nt + 1)))
        self.rd_reg(i.reg_name(mem.index))
        if kmin:
            c.i32(kmin)
            c.op(SUB)
        tbl = [pos[nid_of(slots[k])] if k in slots else nt for k in range(kmin, kmax + 1)]
        c.op(BR_TABLE)
        c.b += uleb(len(tbl))
        for d in tbl:
            c.b += uleb(d)
        c.b += uleb(nt)
        self.cases(x, targets, ctx)
        c.op(UNREACHABLE)

    def cases(self, x, targets, ctx):
        nt = len(targets)
        for j, t in enumerate(targets):
            self.c.op(END)
            self.branch(x, t, [("sw", None)] * (nt - j) + ctx)
        self.c.op(END)

    def dswitch(self, x, i, ctx, cands):
        """Indirect jmp with no rebuildable table: compare the loaded target with the candidates; else tail-call it."""
        c = self.c
        nid_of = lambda t: self.by_addr.get(t, self.by_addr.get(("syn", "tail", t), self.by_addr.get(("syn", "trap", t))))  # noqa
        targets = list(dict.fromkeys(nid_of(t) for t in cands))
        pos = {t: j for j, t in enumerate(targets)}
        nt = len(targets)
        self.rd(i, i.operands[0], 32)
        c.set(L_T1)
        c.op(*([BLOCK, 0x40] * (nt + 1)))
        c.i32(nt)
        c.set(L_T2)
        for t in cands:
            c.i32(pos[nid_of(t)])
            c.get(L_T2)
            c.get(L_T1)
            c.i32(t)
            c.op(EQ, SELECT)
            c.set(L_T2)
        c.get(L_T2)
        c.op(BR_TABLE)
        c.b += uleb(nt)
        for d in range(nt):
            c.b += uleb(d)
        c.b += uleb(nt)
        self.cases(x, targets, ctx)
        self.depth = self.depth_end
        self.call_to(None, tail=True)

    def compile(self):
        self.build()
        self.check_supported()
        self.x87_decode()
        self.flags()
        self.x87_flow()
        if not self.transparent and (self.mod.x87sig(self.entry) or (0, 0)) != self.sig:     # recursion cycles: callers saw another signature
            raise Unsupported(["x87-sig-cycle"])
        self.dispatch = self.irreducible
        c = self.c
        self.cur = self.entry
        nin = self.sig[0]
        if nin:
            c.get(P_ST0)
            c.set(L_S + nin - 1)
            if nin == 2:
                c.get(P_ST1)
                c.set(L_S)
        self.xmm_sets()
        if self.has_sse:
            self.xmm_load()
        if self.has_std and None in self.df_at.values():
            c.i32(0)
            c.set(L_DF)
        sys.setrecursionlimit(max(sys.getrecursionlimit(), 20000))
        if not self.dispatch:
            self.emit_tree(self.rpo_list[0], [])
        else:
            order = self.rpo_list
            nb = len(order)
            c.i32(0)
            c.set(L_PC)
            c.op(LOOP, 0x40)
            c.op(*([BLOCK, 0x40] * nb))
            c.get(L_PC)
            c.op(BR_TABLE)
            c.b += uleb(nb - 1)
            for k in range(nb - 1):
                c.b += uleb(k)
            c.b += uleb(nb - 1)
            for j, x in enumerate(order):
                c.op(END)
                ctx = [("dblk", None)] * (nb - 1 - j) + [("dloop", None)]
                self.emit_node(x, ctx)
            c.op(END)
        c.op(UNREACHABLE, END)
        locs = uleb(3) + uleb(N_I32) + bytes([I32]) + uleb(3) + bytes([I64]) + uleb(N_F64) + bytes([F64])
        if self.has_sse:
            locs = uleb(6) + locs[1:] + uleb(x2w_sse.N_V) + bytes([x2w_sse.V128]) + uleb(x2w_sse.N_F32) + \
                bytes([F32]) + uleb(x2w_sse.N_F64X) + bytes([F64])
        body = locs + bytes(c.b)
        self.rel_base = len(uleb(len(body))) + len(locs)       # object mode: c.rel offsets are relative to this
        return uleb(len(body)) + body


# ---- module ---------------------------------------------------------------------------------------------------------

def compile_fn(mod, e):
    """(FnCompiler, body). Retries with foreign jumps as tail exits when the inlined body is unsupported."""
    fc = FnCompiler(mod, e)
    try:
        return fc, fc.compile()
    except Unsupported as ex:
        ex.ninsn = getattr(fc, "ninsn", 0)          # census: the instructions of the function that did not compile
        fc2 = FnCompiler(mod, e, foreign=True)
        try:
            fc2.build()
        except Unsupported:
            raise ex
        if not fc2.foreign_targets:
            raise ex
        fc2 = FnCompiler(mod, e, foreign=True)
        try:
            return fc2, fc2.compile()
        except Unsupported:
            raise ex


class Module:
    def __init__(self, L):
        self.L = L
        self.index = {}
        self.sigs, self.busy = {}, set()
        self.F_MATH, self.G_FCW = {m: 1 + k for k, m in enumerate(MATH)}, 2
        self.G_MX, self.G_XB = 3, 4
        self.F_NAN32 = self.F_NAN64 = self.F_FIXPS = self.F_FIXPD = 0

    def x87sig(self, e):
        """(ST args, ST results) of guest function e, None if it cannot be analyzed (memoized, cycles -> None)."""
        if e in self.sigs:
            return self.sigs[e]
        if e in self.busy:
            return None
        self.busy.add(e)
        r = None
        try:
            for foreign in (False, True):       # as compile_fn: the inlined body first, then foreign jumps as exits
                try:
                    fc = FnCompiler(self, e, foreign)
                    fc.build()
                    fc.x87_decode()
                    fc.x87_flow(full=True)
                    r = fc.sig
                    break
                except (Unsupported, KeyError, IndexError, RecursionError):
                    r = None
        finally:
            self.busy.discard(e)
        self.sigs[e] = r
        return r

    def build(self, entries, drivers=None, stubs_ok=True):
        """entries: guest function addresses. Unsupported ones become trap stubs (still callable, counted)."""
        self.F_MISS = 0
        self.F_MATH = {m: 1 + k for k, m in enumerate(MATH)}
        NI = 1 + len(MATH)
        for k, e in enumerate(entries):
            self.index[e] = NI + k
        self.F_ICALL = NI + len(entries)
        self.F_NAN32, self.F_NAN64, self.F_FIXPS, self.F_FIXPD = range(self.F_ICALL + 1, self.F_ICALL + 5)
        self.G_FS, self.G_H, self.G_FCW, self.G_MX, self.G_XB = 0, 1, 2, 3, 4
        bodies, self.status, self.ninsn, self.x87info = [], {}, {}, {}
        stub = uleb(0) + bytes([UNREACHABLE, END])
        stub = uleb(len(stub)) + stub
        self.foreign = {}
        for e in entries:
            fc = FnCompiler(self, e)
            try:
                fc, body = compile_fn(self, e)
                bodies.append(body)
                if fc.foreign_targets:
                    self.foreign[e] = sorted(fc.foreign_targets)
                self.status[e] = "ok"
                self.ninsn[e] = fc.ninsn
                if fc.sig != (0, 0) or fc.approx:
                    self.x87info[e] = [fc.sig[0], fc.sig[1], fc.approx]
            except Unsupported as ex:
                bodies.append(stub)
                self.status[e] = ex.args[0]
                self.ninsn[e] = getattr(ex, "ninsn", 0)
        # icall: hash lookup guest address -> table slot, then return_call_indirect
        bits = max(4, (2 * len(entries)).bit_length())
        size = 1 << bits
        table = bytearray(8 * size)
        for k, e in enumerate(entries):
            h = ((e * 2654435761) & 0xffffffff) >> (32 - bits)
            while struct.unpack_from("<I", table, 8 * h)[0]:
                h = (h + 1) & (size - 1)
            struct.pack_into("<II", table, 8 * h, e, k)
        # icall params: target 0, eax..edi 1..8, ST0/ST1 9..10; locals 11 (slot), 12 (offset), 13 (key)
        ic = Code()
        ic.get(0)
        ic.i32(2654435761)
        ic.op(MUL)
        ic.i32(32 - bits)
        ic.op(SHR_U)
        ic.set(11)
        ic.op(LOOP, 0x40)
        ic.get(11)
        ic.i32(3)
        ic.op(SHL)
        ic.tee(12)
        ic.load(32, HT)
        ic.tee(13)
        ic.op(EQZ, IF, 0x40)                 # empty slot first: guest address 0 must miss, not match it
        for r in range(9):
            ic.get(r)
        ic.call(self.F_MISS)
        ic.op(UNREACHABLE, END)
        ic.get(13)
        ic.get(0)
        ic.op(EQ, IF, 0x40)
        for r in range(1, 11):
            ic.get(r)
        ic.get(12)
        ic.load(32, HT + 4)
        ic.op(RET_CALL_IND)
        ic.b += uleb(0) + uleb(0)
        ic.op(END)
        ic.get(11)
        ic.i32(1)
        ic.op(ADD)
        ic.i32(size - 1)
        ic.op(AND)
        ic.set(11)
        ic.br(0)
        ic.op(END, UNREACHABLE, END)
        icb = uleb(1) + uleb(3) + bytes([I32]) + bytes(ic.b)
        bodies.append(uleb(len(icb)) + icb)
        bodies += x2w_sse.helpers(self.F_NAN32)
        R = vec([bytes([I32])] * 9 + [bytes([F64])])
        types = [
            b"\x60" + vec([bytes([I32])] * 8 + [bytes([F64])] * 2) + R,
            b"\x60" + vec([bytes([I32])] * 9 + [bytes([F64])] * 2) + R,
            b"\x60" + vec([bytes([I32])] * 9) + b"\x00",  # miss(target, eax..edi)
            b"\x60" + vec([bytes([I32])]) + b"\x00",     # driver (it) -> ()
            b"\x60" + vec([bytes([F64])]) + vec([bytes([F64])]),
            b"\x60" + vec([bytes([F64])] * 2) + vec([bytes([F64])]),
            b"\x60" + vec([bytes([I32])] * 2) + vec([bytes([I32])]),          # 6 nan32
            b"\x60" + vec([bytes([I64])] * 2) + vec([bytes([I64])]),          # 7 nan64
            b"\x60" + vec([bytes([0x7b])] * 3) + vec([bytes([0x7b])]),        # 8 fixps/fixpd
        ]
        fsig = [0] * len(entries) + [1, 6, 7, 8, 8]
        exports = [name("f_%x" % e) + b"\x00" + uleb(self.index[e]) for e in entries]
        if drivers:
            for nm, code in drivers(self):
                bodies.append(code)
                fsig.append(3)
                exports.append(name(nm) + b"\x00" + uleb(NI - 1 + len(fsig)))
        exports.append(name("h") + b"\x03" + uleb(self.G_H))
        exports.append(name("mx") + b"\x03" + uleb(self.G_MX))
        imports = [
            name("env") + name("miss") + b"\x00" + uleb(2)] + [
            name("env") + name(m) + b"\x00" + uleb(5 if MATH_ARITY.get(m) == 2 else 4) for m in MATH] + [
            name("env") + name("mem") + b"\x02\x01" + uleb(65535) + uleb(65535),
            name("env") + name("fs") + b"\x03" + bytes([I32, 0]),
        ]
        sec = lambda sid, payload: bytes([sid]) + uleb(len(payload)) + payload  # noqa: E731
        out = b"\x00asm\x01\x00\x00\x00"
        out += sec(1, vec(types))
        out += sec(2, vec(imports))
        out += sec(3, vec([uleb(t) for t in fsig]))
        n = len(entries)
        out += sec(4, vec([b"\x70\x00" + uleb(n)]))
        out += sec(6, vec([bytes([I32, 1]) + b"\x41" + sleb(int(0x811c9dc5 - (1 << 32))) + b"\x0b",
                           bytes([I32, 1]) + b"\x41" + sleb(0x27f) + b"\x0b",        # h, x87 control word
                           bytes([I32, 1]) + b"\x41" + sleb(0x1f80) + b"\x0b",       # MXCSR
                           bytes([I32, 1]) + b"\x41" + sleb(XB) + b"\x0b"]))         # xmm home
        out += sec(7, vec(exports))
        out += sec(9, vec([b"\x00\x41\x00\x0b" + vec([uleb(self.index[e]) for e in entries])]))
        self.code_section = vec(bodies)
        out += sec(10, self.code_section)
        out += sec(11, vec([b"\x00\x41" + sleb(HT) + b"\x0b" + uleb(len(table)) + bytes(table)]))
        return out


# ---- CRT bench drivers (same workloads and FNV checksum as tools/wasm_budget/codegen/bench.c) -----------------------

def bench_drivers(mod):
    MEM = 96 << 20
    STK = MEM - 0x1000
    s, d, q, qt, N = 0x3000000, 0x3800000, 0x4000000, 0x4100000, 256
    K = 8           # driver locals: 0 it, 1 k, then 8 regs at 2..9, rt 10, t 11
    R0, RT, T = 2, 10, 11

    def mix(c, push):
        for b in range(4):
            c.gget(mod.G_H)
            push()
            if b:
                c.i32(8 * b)
                c.op(SHR_U)
            c.i32(0xff)
            c.op(AND, XOR)
            c.i32(16777619)
            c.op(MUL)
            c.gset(mod.G_H)

    def call(c, fn, args):
        sp = STK - 4 * (len(args) + 1)
        c.i32(sp)
        c.i32(0xdead0000)
        c.store(32)
        for j, a in enumerate(args):
            c.i32(sp + 4 + 4 * j)
            a()
            c.store(32)
        c.i32(sp)
        c.set(R0 + 4)
        for r in range(8):
            c.get(R0 + r)
        c.f64(0.0)
        c.f64(0.0)
        c.call(mod.index[fn])
        c.op(DROP)
        for r in range(7, -1, -1):
            c.set(R0 + r)
        c.i32(0xdead0000)
        c.op(NE, IF, 0x40, UNREACHABLE, END)

    def loop(c, n_expr, body):
        c.i32(0)
        c.set(1)
        c.op(BLOCK, 0x40, LOOP, 0x40)
        c.get(1)
        n_expr()
        c.op(GE_S)
        c.br(1, True)
        body()
        c.get(1)
        c.i32(1)
        c.op(ADD)
        c.set(1)
        c.br(0)
        c.op(END, END)

    def k_and(m, base):
        def f(c):
            c.i32(base)
            c.get(1)
            c.i32(m)
            c.op(AND, ADD)
        return f

    def fn(build):
        c = Code()
        build(c)
        c.op(END)
        body = uleb(1) + uleb(K + 3) + bytes([I32]) + bytes(c.b)
        return uleb(len(body)) + body

    def it_div(c, n):
        c.get(0)
        if n != 1:
            c.i32(n)
            c.op(DIV_S)

    def strlen(c):
        loop(c, lambda: it_div(c, 1), lambda: (call(c, 0xe7e9c0, [lambda: k_and(3, s)(c)]), mix(c, lambda: c.get(R0))))

    def memcpy_small(c):
        def body():
            call(c, 0xe73200, [lambda: k_and(7, d)(c), lambda: k_and(15, s)(c),
                               lambda: (c.get(1), c.i32(63), c.op(REM_S), c.i32(1), c.op(ADD))])
            mix(c, lambda: c.get(R0))
        loop(c, lambda: (c.get(0), c.i32(20), c.op(MUL)), body)

    def memcpy_4k(c):
        def body():
            call(c, 0xe73200, [lambda: k_and(3, d)(c), lambda: k_and(1, s)(c), lambda: k_and(31, 4096)(c)])
            mix(c, lambda: (c.get(1), c.i32(4000), c.op(REM_S), c.i32(d + 100), c.op(ADD), c.load(8)))
        loop(c, lambda: it_div(c, 4), body)

    def memset_4k(c):
        def body():
            call(c, 0xe72ba0, [lambda: k_and(3, d)(c), lambda: (c.get(1), c.i32(26), c.op(REM_S), c.i32(65), c.op(ADD)),
                               lambda: k_and(31, 4096)(c)])
            mix(c, lambda: (c.get(1), c.i32(4000), c.op(REM_S), c.i32(d + 1), c.op(ADD), c.load(8)))
        loop(c, lambda: it_div(c, 4), body)

    def qsort(c):
        def body():
            c.i32(G + q)
            c.i32(G + qt)
            c.i32(16 * N)
            c.op(0xfc, 0x0a, 0x00, 0x00)
            call(c, 0xe77a90, [lambda: c.i32(q), lambda: c.i32(N), lambda: c.i32(16), lambda: c.i32(0xe7ebf0)])
            c.i32(0)
            c.set(T)
            c.op(BLOCK, 0x40, LOOP, 0x40)
            mix(c, lambda: (c.get(T), c.i32(q), c.op(ADD), c.load(32)))
            c.get(T)
            c.i32(4)
            c.op(ADD)
            c.tee(T)
            c.i32(16 * N)
            c.op(LT_U)
            c.br(0, True)
            c.op(END, END)
        loop(c, lambda: (c.get(0), c.i32(200), c.op(DIV_S), c.i32(1), c.op(ADD)), body)

    return [(nm, fn(b)) for nm, b in (("strlen", strlen), ("memcpy_small", memcpy_small), ("memcpy_4k", memcpy_4k),
                                     ("memset_4k", memset_4k), ("qsort", qsort))]


# ---- CLI ------------------------------------------------------------------------------------------------------------

def load_funcs():
    funcs = {}
    for line in open(TSV):
        a, k = line.split()
        funcs[int(a, 16)] = k
    return funcs


_L = None


def closure(L, roots, cap):
    """roots + direct call / tail-jump targets, breadth first, at most cap functions."""
    out, todo = list(dict.fromkeys(roots)), list(roots)
    have = set(out)
    while todo and len(out) < cap:
        e = todo.pop(0)
        try:
            seen = L.body(e)[0]
        except Unsupported:
            continue
        for i in seen.values():
            m = L.mnem(i)[1]
            if m in ("call", "jmp") and i.operands and i.operands[0].type == x86.X86_OP_IMM:
                t = i.operands[0].imm
                if L.is_func(t) and t not in have and len(out) < cap:
                    have.add(t)
                    out.append(t)
                    todo.append(t)
    return out


def _census_chunk(chunk):
    out = []
    mod = Module(_L)
    mod.F_ICALL, mod.G_FS = 0, 0
    for e in chunk:
        mod.index = {}
        fc = FnCompiler(mod, e)
        try:
            t = time.perf_counter()
            fc, body = compile_fn(mod, e)
            out.append((e, "ok-approx" if fc.approx else "ok", fc.ninsn, len(body), time.perf_counter() - t, fc.irreducible))
        except Unsupported as ex:
            out.append((e, ex.args[0], getattr(ex, "ninsn", 0), 0, 0, False))
        except Exception as ex:   # an emitter bug is a finding, not a crash
            out.append((e, ["emitter-error:" + type(ex).__name__ + ":" + str(ex)[:60]], getattr(fc, "ninsn", 0), 0, 0, False))
    return out


def main():
    global _L
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["census", "emit"])
    ap.add_argument("--funcs")
    ap.add_argument("--out")
    ap.add_argument("--bench", action="store_true")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--closure", type=int, default=0, help="add direct callees transitively, up to N functions")
    a = ap.parse_args()
    t0 = time.perf_counter()
    funcs = load_funcs()
    _L = lift.Lifter(EXE, funcs=funcs)
    t_init = time.perf_counter() - t0
    if a.cmd == "emit":
        entries = [int(x, 16) for x in open(a.funcs).read().split()] if os.path.exists(a.funcs) else \
            [int(x, 16) for x in a.funcs.split(",")]
        if a.closure:
            entries = closure(_L, entries, a.closure)
        t1 = time.perf_counter()
        mod = Module(_L)
        wasm = mod.build(entries, bench_drivers if a.bench else None)
        t2 = time.perf_counter()
        open(a.out, "wb").write(wasm)
        ok = [e for e in entries if mod.status[e] == "ok"]
        ni = sum(mod.ninsn[e] for e in ok)
        print(json.dumps({"functions": len(entries), "ok": len(ok), "x86_insns_ok": ni, "wasm_bytes": len(wasm),
                          "code_section": len(mod.code_section), "emit_s": round(t2 - t1, 3),
                          "lifter_init_s": round(t_init, 3),
                          "x87": {"%x" % e: v for e, v in mod.x87info.items()},
                          "foreign": {"%x" % e: ["%x" % t for t in v] for e, v in mod.foreign.items()},
                          "unsupported": {"%x" % e: s for e, s in mod.status.items() if s != "ok"}}))
        return
    entries = sorted(e for e, k in funcs.items())
    if a.limit:
        entries = entries[:a.limit]
    import multiprocessing as mp
    chunks = [entries[k::a.jobs * 8] for k in range(a.jobs * 8)]
    t1 = time.perf_counter()
    with mp.get_context("fork").Pool(a.jobs) as pool:
        res = [r for part in pool.map(_census_chunk, chunks) for r in part]
    t2 = time.perf_counter()
    json.dump({"init_s": t_init, "wall_s": t2 - t1, "results": res}, open(a.out, "w"))
    ok = sum(1 for r in res if isinstance(r[1], str) and r[1].startswith("ok"))
    approx = sum(1 for r in res if r[1] == "ok-approx")
    print(f"{ok}/{len(res)} functions emitted ({100 * ok / len(res):.2f}%; {approx} use x87 transcendental/constant "
          f"imports, not bit-exact), wall {t2 - t1:.1f}s with {a.jobs} jobs")


if __name__ == "__main__":
    main()
