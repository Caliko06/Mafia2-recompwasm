#!/usr/bin/env python3
"""Lift x86-32 functions of one guest image (build/img, tools/recomp/images2.py) to C.

Each guest function becomes `void f_<addr>(Ctx *c)` (host/rt.h). Registers and flags are C locals,
written back to the Ctx at calls and exits. Direct calls are C calls; indirect calls and jumps go
through rn_call (address -> function). An instruction the lifter does not know becomes a TRAP that
stops the game with its address and name when it runs. Nothing is guessed.
"""
import array
import bisect
import os
import re
import struct
import sys
import pefile
import patches
import sse_lift

# Diagnostic twin of x2w_rs --nan-trace: each lifted instruction stores its VA for host/rt.h fx1/fx2 NaN births.
NAN_TRACE = os.environ.get("X2W_NAN_TRACE") == "1"
from capstone import Cs, CS_ARCH_X86, CS_MODE_32, CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET
from capstone import x86

REG32 = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
LO8 = {"al": "eax", "cl": "ecx", "dl": "edx", "bl": "ebx"}
HI8 = {"ah": "eax", "ch": "ecx", "dh": "edx", "bh": "ebx"}
R16 = {"ax": "eax", "cx": "ecx", "dx": "edx", "bx": "ebx", "sp": "esp", "bp": "ebp", "si": "esi", "di": "edi"}
SEGMENTS = {"cs": 0x1b, "ss": 0x23, "ds": 0x23, "es": 0x23, "fs": 0x3b, "gs": 0}
FLAGS = ["cf", "zf", "sf", "of", "pf", "df", "af"]

COND = {"o": "of", "no": "!of", "b": "cf", "ae": "!cf", "e": "zf", "ne": "!zf", "be": "(cf||zf)",
        "a": "(!cf&&!zf)", "s": "sf", "ns": "!sf", "l": "(sf!=of)", "ge": "(sf==of)",
        "le": "(zf||sf!=of)", "g": "(!zf&&sf==of)", "p": "pf", "np": "!pf"}
PREFIXES = ("lock ", "rep ", "repe ", "repne ", "repz ", "repnz ", "bnd ", "notrack ")
STRING_OPS = {0xa4: "movs", 0xa5: "movs", 0xa6: "cmps", 0xa7: "cmps", 0xaa: "stos", 0xab: "stos",
              0xac: "lods", 0xad: "lods", 0xae: "scas", 0xaf: "scas"}
FPU_CONST = {0xe8: "1.0", 0xe9: "3.321928094887362347870319429489390175864831393",
             0xea: "1.442695040888963407359924681001892137426645954", 0xeb: "3.141592653589793238462643383279502884197",
             0xec: "0.301029995663981195213738894724493026768189881", 0xed: "0.693147180559945309417232121458176568075500134",
             0xee: "0.0"}

PROLOGUE = '#include "rt.h"\n'
# RN_TAILCALL=1: a guest `call f` whose next instruction is a plain `ret` becomes a wasm tail call
# (__attribute__((musttail)) return f(c);, compiled to return_call under emcc -mtail-call). The frame of the
# caller disappears: no return-address push, no register reload, no caller epilogue. Valid because the callee's
# `ret` then pops the caller's own return address, exactly as the two x86 frames did, and nothing between the
# call and the ret can observe the frame. Tail jumps (`jmp` to a lifted function) already end in tail position.
TAILCALL = os.environ.get("RN_TAILCALL") == "1"
TAIL_ATTR = "__attribute__((musttail)) "
ALL6 = frozenset({"cf", "zf", "sf", "of", "pf", "af"})
COND_FLAGS = {
    "o": {"of"}, "no": {"of"},
    "b": {"cf"}, "c": {"cf"}, "nae": {"cf"}, "ae": {"cf"}, "nc": {"cf"}, "nb": {"cf"},
    "e": {"zf"}, "z": {"zf"}, "ne": {"zf"}, "nz": {"zf"},
    "be": {"cf", "zf"}, "na": {"cf", "zf"}, "a": {"cf", "zf"}, "nbe": {"cf", "zf"},
    "s": {"sf"}, "ns": {"sf"},
    "p": {"pf"}, "pe": {"pf"}, "np": {"pf"}, "po": {"pf"},
    "l": {"sf", "of"}, "nge": {"sf", "of"}, "ge": {"sf", "of"}, "nl": {"sf", "of"},
    "le": {"zf", "sf", "of"}, "ng": {"zf", "sf", "of"}, "g": {"zf", "sf", "of"}, "nle": {"zf", "sf", "of"},
}
MMX_BIN = {"paddb", "paddw", "paddd", "psubb", "psubw", "psubd", "paddsb", "paddsw", "psubsb", "psubsw", "paddusb",
           "paddusw", "psubusb", "psubusw", "pmullw", "pmulhw", "pmaddwd", "pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpgtb",
           "pcmpgtw", "pcmpgtd", "pand", "pandn", "por", "pxor", "psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq",
           "psraw", "psrad", "punpcklbw", "punpckhbw", "punpcklwd", "punpckhwd", "punpckldq", "punpckhdq",
           "packsswb", "packuswb", "packssdw"}


class Unsupported(Exception):
    pass


PROBES = {int(x, 16) for x in os.environ.get("RN_LIFT_PROBES", "").split(",") if x}


class Lifter:
    def __init__(self, exe, funcs=None):
        self.pe = pefile.PE(exe)
        self.name = os.path.basename(exe)
        self.base = self.pe.OPTIONAL_HEADER.ImageBase
        self.img = bytearray(self.pe.get_memory_mapped_image())
        patches.apply(self.img, self.base, self.pe.OPTIONAL_HEADER.SizeOfImage)
        al = self.pe.OPTIONAL_HEADER.SectionAlignment      # mapped like the loader does (frontend.py mapped)
        exec_secs = [s for s in self.pe.sections if s.Characteristics & 0x20000000]
        self.exec_ranges = [
            (self.base + s.VirtualAddress,
             self.base + s.VirtualAddress + max(s.Misc_VirtualSize, min(s.SizeOfRawData, -(-s.Misc_VirtualSize // al) * al)))
            for s in exec_secs
        ]
        self.t0 = min(lo for lo, _ in self.exec_ranges)
        self.t1 = max(hi for _, hi in self.exec_ranges)
        self.md = Cs(CS_ARCH_X86, CS_MODE_32)
        self.md.detail = True
        self.funcs = funcs or {}          # entry -> "call" | "data" | "entry"
        self.iat = set()
        for e in self.pe.DIRECTORY_ENTRY_IMPORT:
            for i in e.imports:
                self.iat.add(i.address)
        self._cache = {}
        self.trace = False
        # Address-taken code: dwords in the data sections that point into .text (jump tables, vtables).
        self.addr_taken, self.addr_taken_aligned = set(), set()
        t0, t1 = self.t0, self.t1
        ranges = self.exec_ranges
        single = len(ranges) == 1
        for sec in self.pe.sections:
            if sec.Characteristics & 0x20000000:
                continue
            raw = sec.get_data()
            if len(raw) < 4:
                continue
            mv = memoryview(raw)
            for off in range(4):        # every offset: packed tables exist; labels filter the noise
                n = (len(raw) - off) // 4
                if n <= 0:
                    continue
                words = array.array("I")
                words.frombytes(mv[off : off + n * 4])
                if sys.byteorder != "little":
                    words.byteswap()
                if single:
                    hits = [v for v in words if t0 <= v < t1]
                else:
                    hits = [v for v in words if t0 <= v < t1 and any(lo <= v < hi for lo, hi in ranges)]
                self.addr_taken.update(hits)
                if off == 0:
                    self.addr_taken_aligned.update(hits)

    def in_text(self, a):
        return any(lo <= a < hi for lo, hi in self.exec_ranges)

    def u32(self, a):
        return struct.unpack_from("<I", self.img, a - self.base)[0]

    def u8(self, a):
        return self.img[a - self.base]

    def in_image(self, a):
        return self.base <= a < self.base + len(self.img)

    def insn(self, a):
        if a in self._cache:
            return self._cache[a]
        if not self.in_text(a):
            return None
        o = a - self.base
        i = next(self.md.disasm(bytes(self.img[o:o + 16]), a), None)
        if len(self._cache) > 400000:
            self._cache.clear()
        self._cache[a] = i
        return i

    def entries_after(self, a):
        """Real function entries above a, nearest first."""
        if not hasattr(self, "_real"):
            import bisect
            self._real = sorted(e for e, k in self.funcs.items() if k in ("call", "entry"))
            self._bisect = bisect.bisect_right
        k = self._bisect(self._real, a)
        return iter(self._real[k:k + 1])

    def is_func(self, a):
        """A real function entry: a jump there is a tail call, not a local branch."""
        return self.funcs.get(a) in ("call", "entry")

    # --- body discovery ---------------------------------------------------
    def body(self, entry, limit=60000):
        """Instructions of one function by local recursive descent. Returns (insns, switch_targets)."""
        seen, todo, switches, bad = {}, [entry], {}, set()
        labels_added = False
        while todo:
            a = todo.pop()
            last_cmp = {}
            while a not in seen and a not in bad:
                if len(seen) > limit:
                    raise Unsupported("function too big")
                i = self.insn(a)
                if i is None:
                    bad.add(a)
                    break
                seen[a] = i
                m = self.mnem(i)[1]
                op = i.operands[0] if i.operands else None
                # Jump table bounds: the largest index a register can hold when the jmp uses it.
                imm1 = len(i.operands) > 1 and i.operands[1].type == x86.X86_OP_IMM
                if m == "cmp" and op.type == x86.X86_OP_REG and imm1:
                    last_cmp[i.reg_name(op.reg)] = i.operands[1].imm
                elif m == "movzx" and op.type == x86.X86_OP_REG and i.operands[1].type == x86.X86_OP_MEM:
                    mm = i.operands[1].mem
                    src = i.reg_name(mm.base) if mm.base else None
                    last_cmp.pop(i.reg_name(op.reg), None)
                    if i.operands[1].size == 1 and src in last_cmp and not mm.index:
                        n = last_cmp[src] + 1
                        if self.in_image(mm.disp) and self.in_image(mm.disp + n):
                            last_cmp[i.reg_name(op.reg)] = max(self.u8(mm.disp + k) for k in range(n))
                elif m == "and" and op.type == x86.X86_OP_REG and imm1 and (i.operands[1].imm & (i.operands[1].imm + 1)) == 0:
                    last_cmp[i.reg_name(op.reg)] = i.operands[1].imm
                elif m == "neg" and op.type == x86.X86_OP_REG and i.reg_name(op.reg) in last_cmp:
                    r = i.reg_name(op.reg)       # msvcrt memcpy 0x10805849: neg ecx; jmp [ecx*4+end] reads the table backward
                    last_cmp["-" + r] = last_cmp.pop(r)
                elif m == "neg" and op.type == x86.X86_OP_REG:
                    # MP2 msvcr71 memcpy 0x12e02b4c: the bound (cmp ecx,8 at 0x12e02b3c) is on another path (jb), so it
                    # is unknown here; the table still ends at the disp (jmp [ecx*4+0x12e02c1c]) and is read backward.
                    last_cmp["-?" + i.reg_name(op.reg)] = None
                elif op is not None and op.type == x86.X86_OP_REG and m not in ("cmp", "test", "push") and not m.startswith("j"):
                    r = i.reg_name(op.reg)
                    r = {**LO8, **HI8, **R16}.get(r, r)
                    last_cmp.pop(r, None)
                    last_cmp.pop("-" + r, None)
                    last_cmp.pop("-?" + r, None)
                if m in ("call", "mul", "div", "imul", "idiv", "cdq", "lodsb", "lodsd"):
                    last_cmp.clear()
                if i.group(CS_GRP_RET) or m in ("hlt", "int3", "ud2", "iretd", "retf", "int", "int1", "into"):
                    break
                if i.group(CS_GRP_JUMP) or m in ("loop", "loope", "loopne", "jecxz"):
                    if op.type == x86.X86_OP_IMM:
                        t = op.imm
                        tail = t != entry and self.is_func(t)
                        if not tail:
                            todo.append(t)
                        if m == "jmp":
                            break
                    else:
                        mm = op.mem if op.type == x86.X86_OP_MEM else None
                        if mm and not mm.base and not mm.index and mm.disp in self.iat:
                            break           # jmp [IAT]: an import tail call (thunk), not a switch
                        # Code pointers in data between this entry and the next real function are its labels.
                        if not labels_added:        # the same range for every indirect jmp of this body
                            labels_added = True
                            nxt = next((f for f in self.entries_after(entry)), self.t1)
                            if not hasattr(self, "_ata"):
                                self._ata = sorted(self.addr_taken_aligned)
                            k0, k1 = bisect.bisect_right(self._ata, entry), bisect.bisect_left(self._ata, nxt)
                            todo.extend(t for t in self._ata[k0:k1] if not self.is_func(t))
                        if mm and not mm.base and mm.index and mm.scale == 4:
                            r = i.reg_name(mm.index)
                            n = last_cmp.get(r)
                            if n is None and "-" + r in last_cmp:      # index in [-bound, 0]
                                tg = self.table(mm.disp - 4 * last_cmp["-" + r], last_cmp["-" + r] + 1)
                            elif n is None and "-?" + r in last_cmp:   # index <= 0, bound unknown: code pointers near the jmp
                                k = 0
                                while k < 32 and self.in_image(mm.disp - 4 * (k + 1)) and \
                                        abs(self.u32(mm.disp - 4 * (k + 1)) - a) < 0x400 and self.t0 <= self.u32(mm.disp - 4 * (k + 1)) < self.t1:
                                    k += 1
                                tg = self.table(mm.disp - 4 * k, k + 1)
                            else:
                                tg = self.table(mm.disp, None if n is None else n + 1)
                            switches[a] = tg
                            todo.extend(t for t in tg if not (t != entry and self.is_func(t)))
                        break
                a = i.address + i.size
        return seen, switches, bad

    def table(self, at, n):
        """Targets of a jump table. With a known bound, entries that are not code are skipped (a table base
        may overlap code when index 0 is never used); without one, read until the first non-code dword."""
        out = []
        for k in range(n if n is not None else 1024):
            if not self.in_image(at + 4 * k + 3):
                break
            v = self.u32(at + 4 * k)
            if self.t0 <= v < self.t1:
                out.append(v)
            elif n is None:
                break
        return out

    # --- operand helpers --------------------------------------------------
    @staticmethod
    def mnem(i):
        m, pre = i.mnemonic, ""
        for p in PREFIXES:
            if m.startswith(p):
                pre, m = p.strip(), m[len(p):]
        return pre, m

    def ea(self, mem):
        parts = []
        if mem.segment == x86.X86_REG_FS:
            parts.append("c->fs")
        elif mem.segment not in (0, x86.X86_REG_DS, x86.X86_REG_SS, x86.X86_REG_ES, x86.X86_REG_CS):
            raise Unsupported(f"segment {self.i.reg_name(mem.segment)}")
        if mem.base:
            parts.append(self.r32(mem.base))
        if mem.index:
            parts.append(f"{self.r32(mem.index)}*{mem.scale}u")
        parts.append(f"0x{mem.disp & 0xffffffff:x}u")
        return "(uint32_t)(" + "+".join(parts) + ")"

    def r32(self, reg):
        n = self.i.reg_name(reg)
        if n not in REG32:
            raise Unsupported(f"reg {n}")
        return n

    def at(self):
        return f"0x{self.i.address:x}"

    def addr(self, op):
        if op.size not in (1, 2, 4):
            raise Unsupported(f"{op.size}-byte operand")     # far pointers (m16:32), m64...
        self.out.append(f"ea={self.ea(op.mem)}; CHK(ea,{op.size},{self.at()});")

    def read(self, op, size=None):
        if op.type == x86.X86_OP_IMM:
            s = size or op.size
            return f"0x{op.imm & ((1 << (8 * s)) - 1):x}u"
        if op.type == x86.X86_OP_REG:
            n = self.i.reg_name(op.reg)
            if n in REG32:
                return n
            if n in R16:
                return f"({R16[n]}&0xffffu)"
            if n in LO8:
                return f"({LO8[n]}&0xffu)"
            if n in HI8:
                return f"(({HI8[n]}>>8)&0xffu)"
            raise Unsupported(f"reg {n}")
        self.addr(op)
        return f"ld(c,ea,{op.size})"

    def write(self, op, v):
        if op.type == x86.X86_OP_REG:
            n = self.i.reg_name(op.reg)
            if n in REG32:
                return f"{n}=(uint32_t)({v});"
            if n in R16:
                r = R16[n]
                return f"{r}=({r}&0xffff0000u)|(({v})&0xffffu);"
            if n in LO8:
                r = LO8[n]
                return f"{r}=({r}&0xffffff00u)|(({v})&0xffu);"
            if n in HI8:
                r = HI8[n]
                return f"{r}=({r}&0xffff00ffu)|((({v})&0xffu)<<8);"
            raise Unsupported(f"reg {n}")
        return f"st(c,ea,(uint32_t)({v}),{op.size});"      # ea from the matching read() or addr()

    def mem_dst(self, op):
        if op.type == x86.X86_OP_MEM:
            self.addr(op)

    @staticmethod
    def zsp(M, S, live=ALL6):
        parts = []
        if "zf" in live:
            parts.append(f"zf=(res&0x{M:x}u)==0;")
        if "sf" in live:
            parts.append(f"sf=(res&0x{S:x}u)!=0;")
        if "pf" in live:
            parts.append("pf=par(res);")
        return " ".join(parts)

    def arith(self, m, M, S):
        lv = getattr(self, "_live_flags", ALL6)
        if not lv:
            if m in ("cmp", "test"):
                return ""
            if m in ("add", "xadd"):
                return f"res=(t1+t2)&0x{M:x}u;"
            if m == "adc":
                return f"res=(t1+t2+cf)&0x{M:x}u;"
            if m == "sub":
                return f"res=(t1-t2)&0x{M:x}u;"
            if m == "sbb":
                return f"res=(t1-t2-cf)&0x{M:x}u;"
            opc = {"and": "&", "or": "|", "xor": "^"}[m]
            return f"res=(t1{opc}t2)&0x{M:x}u;"
        parts = []
        if m in ("add", "xadd"):
            parts.append(f"res=(t1+t2)&0x{M:x}u;")
            if "af" in lv: parts.append("af=((t1^t2^res)>>4)&1;")
            if "cf" in lv: parts.append(f"cf=((uint64_t)t1+t2)>0x{M:x}u;")
            if "of" in lv: parts.append(f"of=((~(t1^t2))&(t1^res)&0x{S:x}u)!=0;")
        elif m == "adc":
            parts.append(f"res=(t1+t2+cf)&0x{M:x}u;")
            if "af" in lv: parts.append("af=((t1^t2^res)>>4)&1;")
            if "cf" in lv: parts.append(f"cf=((uint64_t)t1+t2+cf)>0x{M:x}u;")
            if "of" in lv: parts.append(f"of=((~(t1^t2))&(t1^res)&0x{S:x}u)!=0;")
        elif m in ("sub", "cmp"):
            parts.append(f"res=(t1-t2)&0x{M:x}u;")
            if "af" in lv: parts.append("af=((t1^t2^res)>>4)&1;")
            if "cf" in lv: parts.append("cf=t1<t2;")
            if "of" in lv: parts.append(f"of=((t1^t2)&(t1^res)&0x{S:x}u)!=0;")
        elif m == "sbb":
            parts.append(f"res=(t1-t2-cf)&0x{M:x}u;")
            if "af" in lv: parts.append("af=((t1^t2^res)>>4)&1;")
            if "cf" in lv: parts.append("cf=(uint64_t)t1<(uint64_t)t2+cf;")
            if "of" in lv: parts.append(f"of=((t1^t2)&(t1^res)&0x{S:x}u)!=0;")
        else:
            opc = {"and": "&", "test": "&", "or": "|", "xor": "^"}[m]
            parts.append(f"res=(t1{opc}t2)&0x{M:x}u;")
            if "cf" in lv: parts.append("cf=0;")
            if "of" in lv: parts.append("of=0;")
            if "af" in lv: parts.append("af=0;")
        z = self.zsp(M, S, lv)
        if z:
            parts.append(z)
        return " ".join(parts)

    # --- control transfer -------------------------------------------------
    def save(self):
        if getattr(self, "_sync_markers", False):
            return "__RN_SAVE__"
        return " ".join(f"c->r[{k}]={r};" for k, r in enumerate(REG32)) + " " + " ".join(f"c->{f}={f};" for f in FLAGS)

    def load(self):
        if getattr(self, "_sync_markers", False):
            return "__RN_LOAD__"
        return " ".join(f"{r}=c->r[{k}];" for k, r in enumerate(REG32)) + " " + " ".join(f"{f}=c->{f};" for f in FLAGS)

    def call_to(self, target_c, direct=None):
        """Call a guest/host address. target_c is a C expression already computed into t1 if indirect."""
        nxt = self.i.address + self.i.size
        ret_c = f"(0x{nxt:x}u+_d)" if getattr(self, "_icf_delta", False) else f"0x{nxt:x}u"
        o = self.out
        o.append(f"CHK(esp-4,4,{self.at()}); esp-=4; st(c,esp,{ret_c},4);")
        o.append(self.save())
        o.append(f"f_{direct:x}(c);" if direct is not None else f"(rn_call)(c,{target_c});")
        o.append(self.load())
        if self.trace:
            o.append(f"if (c->halt) return; if (c->ret!={ret_c}) {{ if (c->uw) return; TRAP({self.at()},\"return address changed\"); }}")
        else:
            # RC (host/rt.h): one compare; every halt leaves c->ret = 0, rn_ret_slow sorts out halt, unwind and mismatch.
            # The live registers were just reloaded from the Ctx, so returning without the trap's save loses nothing.
            o.append(f"RC({ret_c},{self.at()}u);")

    def tail(self, target_c, direct=None):
        call = f"f_{direct:x}(c);" if direct is not None else f"(rn_call)(c,{target_c});"
        if TAILCALL and direct is not None:
            return f"{{ {self.save()} {TAIL_ATTR}return f_{direct:x}(c); }}"
        return f"{{ {self.save()} {call} return; }}"

    def _returns_next(self, nxt):
        """True when the instruction at `nxt` is a plain `ret`: the call before it is a guest tail call."""
        body = getattr(self, "_body", None)
        insn = body.get(nxt) if body is not None else self.insn(nxt)
        return insn is not None and insn.mnemonic == "ret" and not insn.operands

    def jump(self, t, cond=None):
        if t in self.labels:
            s = f"goto L{t:x};"
        elif t in self.lifted:
            s = self.tail(None, t)
        else:
            s = self.tail(f"0x{t:x}u")
        return f"if ({cond}) {s}" if cond else s

    # --- one instruction --------------------------------------------------
    _ESP_ACC = re.compile(r"\b(ld|st)\(c,esp(?=[,+])")
    _LK_STORE = re.compile(r"st\(c,ea,(?:\(uint32_t\)\(res\)|res),(\d)\);")

    def emit(self, i):
        """One instruction. Accesses through esp (push/pop/call/ret and [esp+x]: the thread's own stack) use ldk/stk; lock-
        prefixed read-modify-writes and xchg with memory use lk_* (host/rt.h). Both are the plain accessors unless the
        build is RN_PAR (parallel guest threads), where ld/st keep x86-TSO and lk_* are atomic."""
        pre, m = self.mnem(i)
        if m in ("mfence", "lfence", "sfence"):
            self.prev, self.i = getattr(self, "i", None), i
            if m == "mfence":
                self.out.append("RN_MFENCE();")     # lfence/sfence order nothing that TSO loads and stores do not already
            return
        mem = [x for x in i.operands if x.type == x86.X86_OP_MEM]
        if mem and (pre == "lock" or m == "xchg"):
            return self.locked(i, m)
        mark = len(self.out)
        self._emit(i)
        stack = mem and mem[0].mem.base == x86.X86_REG_ESP and mem[0].mem.segment != x86.X86_REG_FS
        for k in range(mark, len(self.out)):
            t = self._ESP_ACC.sub(r"\1k(c,esp", self.out[k])
            if stack:
                t = t.replace("ld(c,ea,", "ldk(c,ea,").replace("st(c,ea,", "stk(c,ea,")
            self.out[k] = t

    def locked(self, i, m):
        """lock add/sub/adc/sbb/and/or/xor/inc/dec/neg/not/bts/btr/btc, lock xadd, lock cmpxchg, xchg with memory. The
        read-modify-write ones lift as usual and retry until lk_cas stores the result over the value they read."""
        o, ops = self.out, i.operands
        self.lkn = getattr(self, "lkn", 0) + 1
        lab = f"lk{self.lkn}"
        sz = ops[0].size
        M, S = (1 << (8 * sz)) - 1, 1 << (8 * sz - 1)
        if m == "xchg":
            self.prev, self.i = getattr(self, "i", None), i
            mo, ro = (ops[0], ops[1]) if ops[0].type == x86.X86_OP_MEM else (ops[1], ops[0])
            v = self.read(ro)
            self.addr(mo)
            o.append(f"t1=lk_xchg(c,ea,{v},{mo.size}); " + self.write(ro, "t1"))
            return
        if m == "cmpxchg":
            self.prev, self.i = getattr(self, "i", None), i
            acc = {4: "eax", 2: "(eax&0xffffu)", 1: "(eax&0xffu)"}[sz]
            set_acc = {4: "eax=t2;", 2: "eax=(eax&0xffff0000u)|(t2&0xffffu);", 1: "eax=(eax&0xffffff00u)|(t2&0xffu);"}[sz]
            src = self.read(ops[1])
            self.addr(ops[0])
            orig_lv = getattr(self, "_live_flags", ALL6)
            self._live_flags = orig_lv | {"zf"}
            o.append(f"t1={acc}; t2=lk_cmpxchg(c,ea,t1,{src},{sz}); " + self.arith("cmp", M, S) + f" if (!zf) {{ {set_acc} }}")
            self._live_flags = orig_lv
            return
        if m == "xadd":
            self.prev, self.i = getattr(self, "i", None), i
            o.append(f"t2={self.read(ops[1])};")
            self.addr(ops[0])
            o.append(f"{lab}: t1=ld(c,ea,{sz}); " + self.arith("add", M, S) + f" if (!lk_cas(c,ea,t1,res,{sz})) goto {lab};")
            o.append(self.write(ops[1], "t1"))
            return
        if m not in ("add", "sub", "adc", "sbb", "and", "or", "xor", "inc", "dec", "neg", "not", "bts", "btr", "btc"):
            raise Unsupported(f"lock {m}")
        mark = len(o)
        self._emit(i)
        text = "\n".join(o[mark:])
        if text.count("t1=ld(c,ea,") != 1 or len(self._LK_STORE.findall(text)) != 1:
            raise Unsupported(f"lock {m} form")
        text = text.replace("t1=ld(c,ea,", f"{lab}: " + ("cf=lkcf; " if m in ("adc", "sbb") else "") + "t1=ld(c,ea,")
        text = self._LK_STORE.sub(lambda g: f"if (!lk_cas(c,ea,t1,res,{g.group(1)})) goto {lab};", text)
        if m in ("adc", "sbb"):
            text = "{ int lkcf=cf; " + text + " }"
        o[mark:] = [text]

    def _emit(self, i):
        self.prev, self.i = getattr(self, "i", None), i
        pre, m = self.mnem(i)
        if m in ("mfence", "lfence", "sfence"):
            if m == "mfence":
                self.out.append("RN_MFENCE();")     # lfence/sfence order nothing that TSO loads and stores do not already
            return
        ops = i.operands
        o = self.out
        op0 = i.opcode[0]
        if 0xd8 <= op0 <= 0xdf:
            return self.x87(i)
        if m == "emms" or ((m in MMX_BIN or m in ("movd", "movq")) and
                           any(x.type == x86.X86_OP_REG and i.reg_name(x.reg).startswith("mm") for x in ops)):
            return self.mmx(i, m)
        if m in ("wait", "nop", "fwait") or (m == "pause"):
            return
        sz = ops[0].size if ops else 4
        M = (1 << (8 * sz)) - 1
        S = 1 << (8 * sz - 1)
        lv = getattr(self, "_live_flags", ALL6)
        ZSP = self.zsp(M, S, lv)

        if op0 in STRING_OPS and len(i.opcode) and i.opcode[1] == 0:
            return self.string(i, pre, STRING_OPS[op0], 1 if op0 & 1 == 0 else (2 if i.prefix[2] == 0x66 else 4))
        if m in ("mov", "movzx"):
            src = ops[1]
            name = i.reg_name(src.reg) if src.type == x86.X86_OP_REG else None
            v = f"0x{SEGMENTS[name]:x}u" if name in SEGMENTS else self.read(src, sz)
            self.mem_dst(ops[0])
            o.append(self.write(ops[0], v))
            return
        if m == "movsx":
            s2 = ops[1].size
            v = self.read(ops[1])
            o.append(self.write(ops[0], f"(uint32_t)(int32_t)(int{8*s2}_t)({v})"))
            return
        if m == "lea":
            o.append(self.write(ops[0], self.ea(ops[1].mem)))
            return
        if m in ("add", "sub", "adc", "sbb", "and", "or", "xor", "cmp", "test"):
            b = self.read(ops[1], sz)
            o.append(f"t2={b};")
            a = self.read(ops[0])
            o.append(f"t1={a}; " + self.arith(m, M, S))
            if m not in ("cmp", "test"):
                o.append(self.write(ops[0], "res"))
            return
        if m in ("inc", "dec", "neg", "not"):
            a = self.read(ops[0])
            o.append(f"t1={a};")
            if m == "inc":
                p = [f"res=(t1+1)&0x{M:x}u;"]
                if "of" in lv: p.append(f"of=res==0x{S:x}u;")
                if "af" in lv: p.append("af=((t1^res)>>4)&1;")
                if ZSP: p.append(ZSP)
                o.append(" ".join(p))
            elif m == "dec":
                p = [f"res=(t1-1)&0x{M:x}u;"]
                if "of" in lv: p.append(f"of=t1==0x{S:x}u;")
                if "af" in lv: p.append("af=((t1^res)>>4)&1;")
                if ZSP: p.append(ZSP)
                o.append(" ".join(p))
            elif m == "neg":
                p = [f"res=(0u-t1)&0x{M:x}u;"]
                if "cf" in lv: p.append("cf=t1!=0;")
                if "of" in lv: p.append(f"of=t1==0x{S:x}u;")
                if "af" in lv: p.append("af=((t1^res)>>4)&1;")
                if ZSP: p.append(ZSP)
                o.append(" ".join(p))
            else:
                o.append(f"res=(~t1)&0x{M:x}u;")
            o.append(self.write(ops[0], "res"))
            return
        if m in ("shl", "sal", "shr", "sar", "rol", "ror", "rcl", "rcr"):
            n = self.read(ops[1]) if len(ops) > 1 else "1u"
            o.append(f"n=({n})&31u;")
            a = self.read(ops[0])
            o.append(f"t1={a};")
            bits = 8 * sz
            o.append("if (n) {")
            if m in ("shl", "sal"):
                p = [f"res=(uint32_t)(((uint64_t)t1<<n)&0x{M:x}u);"]
                if "cf" in lv or "of" in lv: p.append(f"cf=n<={bits}?(int)((((uint64_t)t1)>>({bits}-n))&1):0;")
                if "of" in lv: p.append(f"of=((res&0x{S:x}u)!=0)^cf;")
                if "af" in lv: p.append("af=0;")
                if ZSP: p.append(ZSP)
                o.append(" ".join(p))
            elif m == "shr":
                p = ["res=(uint32_t)((uint64_t)t1>>n);"]
                if "cf" in lv: p.append("cf=(int)(((uint64_t)t1>>(n-1))&1);")
                if "of" in lv: p.append(f"of=(t1&0x{S:x}u)!=0;")
                if "af" in lv: p.append("af=0;")
                if ZSP: p.append(ZSP)
                o.append(" ".join(p))
            elif m == "sar":
                p = [f"res=(uint32_t)(((int64_t)(int{bits}_t)t1)>>n)&0x{M:x}u;"]
                if "cf" in lv: p.append(f"cf=(int)((((int64_t)(int{bits}_t)t1)>>(n-1))&1);")
                if "of" in lv: p.append("of=0;")
                if "af" in lv: p.append("af=0;")
                if ZSP: p.append(ZSP)
                o.append(" ".join(p))
            elif m == "rol":
                p = [f"k=n%{bits}; res=k?((t1<<k)|(t1>>({bits}-k)))&0x{M:x}u:t1;"]
                if "cf" in lv or "of" in lv: p.append("cf=res&1;")
                if "of" in lv: p.append(f"of=((res&0x{S:x}u)!=0)^cf;")
                o.append(" ".join(p))
            elif m == "ror":
                p = [f"k=n%{bits}; res=k?((t1>>k)|(t1<<({bits}-k)))&0x{M:x}u:t1;"]
                if "cf" in lv: p.append(f"cf=(res&0x{S:x}u)!=0;")
                if "of" in lv: p.append(f"of=((res^(res<<1))&0x{S:x}u)!=0;")
                o.append(" ".join(p))
            elif m == "rcl":
                o.append(f"res=t1; for (k=n%{bits + 1}; k; k--) {{ uint32_t hi=(res&0x{S:x}u)!=0; res=((res<<1)|cf)&0x{M:x}u; cf=hi; }} of=((res&0x{S:x}u)!=0)^cf;")
            else:
                o.append(f"of=((t1&0x{S:x}u)!=0)^cf; res=t1; for (k=n%{bits + 1}; k; k--) {{ uint32_t lo=res&1; res=(res>>1)|(cf?0x{S:x}u:0); cf=lo; }}")
            o.append(self.write(ops[0], "res"))
            o.append("}")
            return
        if m in ("shld", "shrd"):
            if sz != 4:
                raise Unsupported(f"{m}16")
            n = self.read(ops[2])
            o.append(f"n=({n})&31u; t2={self.read(ops[1])};")
            a = self.read(ops[0])
            o.append(f"t1={a}; if (n) {{")
            if m == "shld":
                o.append(f"res=(t1<<n)|(t2>>(32-n)); cf=(t1>>(32-n))&1; of=((res^t1)&0x80000000u)!=0; {ZSP}")
            else:
                o.append(f"res=(t1>>n)|(t2<<(32-n)); cf=(t1>>(n-1))&1; of=((res^t1)&0x80000000u)!=0; {ZSP}")
            o.append(self.write(ops[0], "res"))
            o.append("}")
            return
        if m in ("bt", "bts", "btr", "btc"):
            bits = 8 * sz
            if ops[0].type == x86.X86_OP_MEM and ops[1].type == x86.X86_OP_REG:
                sh = 5 if sz == 4 else 4
                o.append(f"t2={self.read(ops[1])}; ea={self.ea(ops[0].mem)}+(uint32_t)(((int{bits}_t)t2>>{sh})*{sz}); CHK(ea,{sz},{self.at()}); t1=ld(c,ea,{sz}); n=t2&{bits - 1}u;")
                dst = f"st(c,ea,res,{sz});"
            else:
                o.append(f"n=({self.read(ops[1])})&{bits - 1}u;")
                o.append(f"t1={self.read(ops[0])};")
                dst = self.write(ops[0], "res")
            if "cf" in lv:
                o.append("cf=(t1>>n)&1;")
            if m != "bt":
                expr = {"bts": "t1|(1u<<n)", "btr": "t1&~(1u<<n)", "btc": "t1^(1u<<n)"}[m]
                o.append(f"res={expr}; {dst}")
            return
        if m in ("bsf", "bsr"):
            mask = "0xffffu" if sz == 2 else "0xffffffffu"
            set_zf = "zf=1;" if "zf" in lv else ""
            clr_zf = "zf=0; " if "zf" in lv else ""
            o.append(f"t1=({self.read(ops[1])})&{mask}; if (!t1) {{ {set_zf} }} else {{ {clr_zf}res={'(uint32_t)__builtin_ctz(t1)' if m == 'bsf' else '(uint32_t)(31 - __builtin_clz(t1))'}; {self.write(ops[0], 'res')} }}")
            return
        if m == "imul" and len(ops) >= 2:
            b = self.read(ops[2], sz) if len(ops) == 3 else self.read(ops[1])
            o.append(f"t2={b};")
            a = self.read(ops[1]) if len(ops) == 3 else self.read(ops[0])
            bits = 8 * sz
            fl = []
            if "cf" in lv and "of" in lv: fl.append(f"cf=of=(w!=(int64_t)(int{bits}_t)w);")
            elif "cf" in lv: fl.append(f"cf=(w!=(int64_t)(int{bits}_t)w);")
            elif "of" in lv: fl.append(f"of=(w!=(int64_t)(int{bits}_t)w);")
            o.append(f"w=(int64_t)(int{bits}_t)({a})*(int64_t)(int{bits}_t)t2;" + (" " + " ".join(fl) if fl else ""))
            o.append(self.write(ops[0], "(uint32_t)w"))
            return
        if m in ("mul", "imul", "div", "idiv"):
            v = self.read(ops[0])
            o.append(f"t1={v};")
            at = self.at()
            if sz == 4:
                o.append({
                    "mul": "u=(uint64_t)eax*t1; eax=(uint32_t)u; edx=(uint32_t)(u>>32); cf=of=edx!=0;",
                    "imul": "w=(int64_t)(int32_t)eax*(int32_t)t1; eax=(uint32_t)w; edx=(uint32_t)((uint64_t)w>>32); cf=of=(w!=(int64_t)(int32_t)w);",
                    "div": f"u=((uint64_t)edx<<32)|eax; if (!t1 || u/t1>0xffffffffu) TRAP({at},\"divide error\"); eax=(uint32_t)(u/t1); edx=(uint32_t)(u%t1);",
                    "idiv": f"w=(int64_t)(((uint64_t)edx<<32)|eax); if (!t1 || (w==INT64_MIN && (int32_t)t1==-1)) TRAP({at},\"divide error\"); {{ int64_t q=w/(int32_t)t1; if (q!=(int32_t)q) TRAP({at},\"divide error\"); eax=(uint32_t)q; edx=(uint32_t)(w%(int32_t)t1); }}",
                }[m])
            elif sz == 2:
                o.append({
                    "mul": "u=(eax&0xffffu)*(uint64_t)t1; eax=(eax&0xffff0000u)|(uint32_t)(u&0xffff); edx=(edx&0xffff0000u)|(uint32_t)((u>>16)&0xffff); cf=of=(u>>16)!=0;",
                    "imul": "w=(int64_t)(int16_t)eax*(int16_t)t1; eax=(eax&0xffff0000u)|(uint32_t)(w&0xffff); edx=(edx&0xffff0000u)|(uint32_t)((w>>16)&0xffff); cf=of=(w!=(int16_t)w);",
                    "div": f"u=((edx&0xffffu)<<16)|(eax&0xffffu); if (!t1 || u/t1>0xffffu) TRAP({at},\"divide error\"); eax=(eax&0xffff0000u)|(uint32_t)(u/t1); edx=(edx&0xffff0000u)|(uint32_t)(u%t1);",
                    "idiv": f"w=(int32_t)(((edx&0xffffu)<<16)|(eax&0xffffu)); if (!t1) TRAP({at},\"divide error\"); {{ int64_t q=w/(int16_t)t1; if (q!=(int16_t)q) TRAP({at},\"divide error\"); eax=(eax&0xffff0000u)|(uint32_t)(q&0xffff); edx=(edx&0xffff0000u)|(uint32_t)((w%(int16_t)t1)&0xffff); }}",
                }[m])
            else:
                o.append({
                    "mul": "u=(eax&0xffu)*t1; eax=(eax&0xffff0000u)|(uint32_t)(u&0xffff); cf=of=(u>>8)!=0;",
                    "imul": "w=(int8_t)eax*(int8_t)t1; eax=(eax&0xffff0000u)|(uint32_t)(w&0xffff); cf=of=(w!=(int8_t)w);",
                    "div": f"u=eax&0xffffu; if (!t1 || u/t1>0xffu) TRAP({at},\"divide error\"); eax=(eax&0xffff0000u)|(uint32_t)((u%t1)<<8)|(uint32_t)(u/t1);",
                    "idiv": f"w=(int16_t)eax; if (!t1) TRAP({at},\"divide error\"); {{ int64_t q=w/(int8_t)t1; if (q!=(int8_t)q) TRAP({at},\"divide error\"); eax=(eax&0xffff0000u)|(uint32_t)(((w%(int8_t)t1)&0xff)<<8)|(uint32_t)(q&0xff); }}",
                }[m])
            return
        if m == "push":
            if ops[0].type == x86.X86_OP_REG and i.reg_name(ops[0].reg) in SEGMENTS:
                # Capstone reports selector width even for a 32-bit stack slot.
                n = 2 if i.prefix[2] == 0x66 else 4
                v = f"0x{SEGMENTS[i.reg_name(ops[0].reg)]:x}u"
            elif ops[0].type == x86.X86_OP_IMM:
                n = 2 if i.prefix[2] == 0x66 else 4
                v = f"0x{ops[0].imm & ((1 << (8 * n)) - 1):x}u"
            else:
                n = ops[0].size
                v = self.read(ops[0])
            o.append(f"t1={v}; CHK(esp-{n},{n},{self.at()}); esp-={n}; st(c,esp,t1,{n});")
            return
        if m == "pop":
            n = ops[0].size
            o.append(f"CHK(esp,{n},{self.at()}); t1=ld(c,esp,{n}); esp+={n};")
            self.mem_dst(ops[0])
            o.append(self.write(ops[0], "t1"))
            return
        if m == "pushal":
            o.append(f"t1=esp; esp-=32; CHK(esp,32,{self.at()}); " +
                     " ".join(f"st(c,esp+{28 - 4 * k},{r if r != 'esp' else 't1'},4);" for k, r in enumerate(REG32)))
            return
        if m == "popal":
            o.append(f"CHK(esp,32,{self.at()}); " +
                     " ".join(f"{r}=ld(c,esp+{28 - 4 * k},4);" for k, r in enumerate(REG32) if r != "esp") + " esp+=32;")
            return
        if m == "pushaw":       # 16-bit pusha: AX CX DX BX (SP before) BP SI DI, 2 bytes each
            o.append(f"t1=esp; esp-=16; CHK(esp,16,{self.at()}); " +
                     " ".join(f"st(c,esp+{14 - 2 * k},{r if r != 'esp' else 't1'}&0xffffu,2);" for k, r in enumerate(REG32)))
            return
        if m == "popaw":        # pops the low words back; the saved SP is skipped
            o.append(f"CHK(esp,16,{self.at()}); " +
                     " ".join(f"{r}=({r}&0xffff0000u)|ld(c,esp+{14 - 2 * k},2);" for k, r in enumerate(REG32) if r != "esp") + " esp+=16;")
            return
        if m == "pushfd":
            o.append(f"t1=(uint32_t)cf|2u|((uint32_t)pf<<2)|((uint32_t)af<<4)|((uint32_t)zf<<6)|((uint32_t)sf<<7)|0x200u|((uint32_t)df<<10)|((uint32_t)of<<11)|c->eflx; "
                     f"CHK(esp-4,4,{self.at()}); esp-=4; st(c,esp,t1,4);")
            return
        if m == "popfd":
            o.append(f"CHK(esp,4,{self.at()}); t1=ld(c,esp,4); esp+=4; cf=t1&1; pf=(t1>>2)&1; af=(t1>>4)&1; zf=(t1>>6)&1; sf=(t1>>7)&1; "
                     "df=(t1>>10)&1; of=(t1>>11)&1; c->eflx=t1&0x240000u;")
            return
        if m == "lahf":
            o.append("eax=(eax&0xffff00ffu)|(((uint32_t)sf<<7|(uint32_t)zf<<6|(uint32_t)af<<4|(uint32_t)pf<<2|2u|(uint32_t)cf)<<8);")
            return
        if m == "sahf":
            o.append("t1=(eax>>8)&0xffu; cf=t1&1; pf=(t1>>2)&1; af=(t1>>4)&1; zf=(t1>>6)&1; sf=(t1>>7)&1;")
            return
        if m in ("clc", "stc", "cmc", "cld", "std"):
            o.append({"clc": "cf=0;", "stc": "cf=1;", "cmc": "cf=!cf;", "cld": "df=0;", "std": "df=1;"}[m])
            return
        if m == "leave":
            o.append(f"CHK(ebp,4,{self.at()}); esp=ebp; ebp=ld(c,esp,4); esp+=4;")
            return
        if m == "enter":
            if ops[1].imm != 0:
                raise Unsupported("enter nested")
            o.append(f"esp-=4; CHK(esp,4,{self.at()}); st(c,esp,ebp,4); ebp=esp; esp-=0x{ops[0].imm & 0xffff:x}u;")
            return
        if m == "xchg":
            a = self.read(ops[0])
            o.append(f"t1={a};")
            b = self.read(ops[1])
            o.append(f"t2={b};")
            o.append(self.write(ops[1], "t1"))     # ea from the read: xchg [eax],al must not address through the new al
            o.append(self.write(ops[0], "t2"))
            return
        if m == "xadd":
            b = self.read(ops[1])
            o.append(f"t2={b};")
            a = self.read(ops[0])
            o.append(f"t1={a}; " + self.arith("add", M, S))
            o.append(self.write(ops[1], "t1"))
            o.append(self.write(ops[0], "res"))
            return
        if m == "cmpxchg":
            # cmp acc,dst sets the flags; equal: dst = src, else acc = dst. Without lock (else locked()) it is not atomic on x86 either.
            n = ops[0].size
            acc = {4: "eax", 2: "(eax&0xffffu)", 1: "(eax&0xffu)"}[n]
            set_acc = {4: "eax=t2;", 2: "eax=(eax&0xffff0000u)|(t2&0xffffu);", 1: "eax=(eax&0xffffff00u)|(t2&0xffu);"}[n]
            d = self.read(ops[0])
            # Force zf live for cmpxchg's own `if (zf)` test.
            orig_lv = getattr(self, "_live_flags", ALL6)
            self._live_flags = orig_lv | {"zf"}
            o.append(f"t2={d}; t1={acc}; " + self.arith("cmp", M, S))
            self._live_flags = orig_lv
            src = self.read(ops[1])
            o.append(f"if (zf) {{ {self.write(ops[0], src)} }} else {{ {set_acc} }}")
            return
        if m == "bswap":
            r = self.r32(ops[0].reg)
            o.append(f"{r}=__builtin_bswap32({r});")
            return
        if m in ("cdq", "cwde", "cbw", "cwd"):
            o.append({"cdq": "edx=(uint32_t)((int32_t)eax>>31);",
                      "cwde": "eax=(uint32_t)(int32_t)(int16_t)(eax&0xffffu);",
                      "cbw": "eax=(eax&0xffff0000u)|((uint32_t)(int16_t)(int8_t)(eax&0xffu)&0xffffu);",
                      "cwd": "edx=(edx&0xffff0000u)|(((int16_t)eax<0)?0xffffu:0u);"}[m])
            return
        if m == "xlatb":
            o.append(f"ea=ebx+(eax&0xffu); CHK(ea,1,{self.at()}); eax=(eax&0xffffff00u)|ld(c,ea,1);")
            return
        if m.startswith("set") and m[3:] in COND:
            self.mem_dst(ops[0])
            o.append(self.write(ops[0], f"({COND[m[3:]]})?1u:0u"))
            return
        if m == "rdtsc":
            o.append("u=rn_rdtsc(c); eax=(uint32_t)u; edx=(uint32_t)(u>>32);")
            return
        if m == "cpuid":
            o.append("rn_cpuid(c,&eax,&ebx,&ecx,&edx);")
            return
        if m == "ret":
            imm = ops[0].imm if ops else 0
            o.append(f"CHK(esp,4,{self.at()}); c->ret=ld(c,esp,4); esp+=4+{imm}; goto done;")
            return
        if m == "call":
            op = ops[0]
            nxt = i.address + i.size
            if TAILCALL and op.type == x86.X86_OP_IMM and op.imm in self.lifted and self._returns_next(nxt):
                # call f; ret  ->  return_call f: the callee's ret pops our caller's return address.
                o.append(self.save())
                o.append(f"{TAIL_ATTR}return f_{op.imm:x}(c);")
                return
            if op.type == x86.X86_OP_IMM:
                if op.imm == nxt:          # call $+5: pushes its own address
                    ret_c = f"(0x{nxt:x}u+_d)" if getattr(self, "_icf_delta", False) else f"0x{nxt:x}u"
                    o.append(f"CHK(esp-4,4,{self.at()}); esp-=4; st(c,esp,{ret_c},4);")
                elif op.imm in self.lifted:
                    self.call_to(None, op.imm)
                else:
                    self.call_to(f"0x{op.imm:x}u")
                return
            o.append(f"t1={self.read(op)};")
            self.call_to("t1")
            return
        if m == "jmp":
            op = ops[0]
            if op.type == x86.X86_OP_IMM:
                o.append(self.jump(op.imm))
                return
            o.append(f"t1={self.read(op)};")
            # Any address-taken label of this function can be the target, not only the table we bounded:
            # the targets of all its tables (they may sit in .text) and code pointers in data.
            cases = self.all_cases
            # One switch per function (dispatch:, emitted by lift), not one per indirect jmp.
            o.append("goto dispatch;" if cases else self.tail("t1"))
            return
        if m in ("loop", "loope", "loopne", "jecxz"):
            t = ops[0].imm
            cond = {"loop": "ecx", "loope": "ecx&&zf", "loopne": "ecx&&!zf", "jecxz": "!ecx"}[m]
            if m != "jecxz":
                o.append("ecx--;")
            o.append(self.jump(t, cond))
            return
        if m.startswith("j") and m[1:] in COND:
            t, p = ops[0].imm, self.prev
            # while (flag); the only thing that can end it is another thread, and that one needs the GIL (sndmfc 0x10303352).
            if p is not None and p.address == t and p.address + p.size == i.address and p.mnemonic in ("cmp", "test") \
                    and any(x.type == x86.X86_OP_MEM for x in p.operands):
                o.append(f"if ({COND[m[1:]]}) {{ rn_spin(); {self.jump(t)} }}")
                return
            o.append(self.jump(t, COND[m[1:]]))
            return
        try:
            if sse_lift.emit_sse(self, i):
                return
        except (ValueError, KeyError, IndexError):
            pass
        raise Unsupported(f"{m}")

    def mmx(self, i, m):
        """MMX on c->mm (host/rt.h). A memory operand is m64, or m32 for movd and the low-half unpacks."""
        o, ops = self.out, i.operands
        if m == "emms":
            o.append("c->ftag=0;")
            return

        def mm(x):
            return f"c->mm[{int(i.reg_name(x.reg)[2:])}]"

        def src(x):
            if x.type == x86.X86_OP_IMM:
                return f"0x{x.imm & 0xff:x}ull"
            if x.type == x86.X86_OP_REG:
                n = i.reg_name(x.reg)
                return mm(x) if n.startswith("mm") else f"(uint64_t){self.r32(x.reg)}"
            o.append(f"ea={self.ea(x.mem)}; CHK(ea,{x.size},{self.at()});")
            return "ld64(c,ea)" if x.size == 8 else f"(uint64_t)ld(c,ea,{x.size})"

        d, sv = ops[0], src(ops[1])
        o.append("mmx_enter(c);")
        if m in ("movd", "movq"):
            if d.type == x86.X86_OP_MEM:
                o.append(f"ea={self.ea(d.mem)}; CHK(ea,{d.size},{self.at()});")
                o.append(f"st64(c,ea,{sv});" if d.size == 8 else f"st(c,ea,(uint32_t)({sv}),4);")
            elif i.reg_name(d.reg).startswith("mm"):
                o.append(f"{mm(d)}={sv};" if m == "movq" else f"{mm(d)}=(uint32_t)({sv});")
            else:
                o.append(f"{self.r32(d.reg)}=(uint32_t)({sv});")
            return
        o.append(f"{mm(d)}={m}({mm(d)},{sv});")

    def string(self, i, pre, kind, n):
        o = self.out
        at = self.at()
        d = f"(df?-{n}:{n})"
        M = (1 << (8 * n)) - 1
        S = 1 << (8 * n - 1)
        acc = {1: "(eax&0xffu)", 2: "(eax&0xffffu)", 4: "eax"}[n]
        wacc = {1: "eax=(eax&0xffffff00u)|t1;", 2: "eax=(eax&0xffff0000u)|t1;", 4: "eax=t1;"}[n]
        # repe/repne cmps/scas: the loop's own stop test reads zf, so the compare must set it even when the flag
        # liveness (CFG dead-flag elimination) finds the flags dead after the instruction (strrchr 0xe73a00: repne scasb).
        orig_lv = getattr(self, "_live_flags", ALL6)
        if pre and kind in ("cmps", "scas"):
            self._live_flags = orig_lv | {"zf"}
        if kind == "movs":
            step = f"CHK(esi,{n},{at}); CHK(edi,{n},{at}); st(c,edi,ld(c,esi,{n}),{n}); esi+={d}; edi+={d};"
        elif kind == "stos":
            step = f"CHK(edi,{n},{at}); st(c,edi,eax,{n}); edi+={d};"
        elif kind == "lods":
            step = f"CHK(esi,{n},{at}); t1=ld(c,esi,{n}); {wacc} esi+={d};"
        elif kind == "cmps":
            step = f"CHK(esi,{n},{at}); CHK(edi,{n},{at}); t1=ld(c,esi,{n}); t2=ld(c,edi,{n}); esi+={d}; edi+={d}; " + self.arith("cmp", M, S)
        else:
            step = f"CHK(edi,{n},{at}); t1={acc}; t2=ld(c,edi,{n}); edi+={d}; " + self.arith("cmp", M, S)
        self._live_flags = orig_lv
        if not pre:
            o.append(step)
        elif kind in ("movs", "stos", "lods"):
            if kind == "movs" and n == 4:   # bulk path for the common forward copy that does not overlap
                o.append(f"if (RN_BULK && !df && ecx && ecx<=rn_sz/4 && (uint32_t)(esi-LOW)<=rn_sz-ecx*4 && (uint32_t)(edi-LOW)<=rn_sz-ecx*4 "
                         f"&& (edi+ecx*4<=esi || esi+ecx*4<=edi)) {{ memcpy(rn_m+edi,rn_m+esi,ecx*4); esi+=ecx*4; edi+=ecx*4; ecx=0; }}")
            o.append(f"while (ecx) {{ {step} ecx--; }}")
        else:
            stop = "if (!zf) break;" if pre == "repe" else "if (zf) break;"
            o.append(f"while (ecx) {{ {step} ecx--; {stop} }}")

    # --- x87, decoded from the opcode bytes (capstone's operand order is ambiguous) ---------------
    def x87(self, i):
        o = self.out
        at = self.at()
        b = list(i.opcode)
        op, modrm = b[0], i.modrm
        mod, reg, rm = modrm >> 6, (modrm >> 3) & 7, modrm & 7
        if op < 0xd8 or op > 0xdf:
            raise Unsupported(i.mnemonic)
        mem = next((x for x in i.operands if x.type == x86.X86_OP_MEM), None)
        ar = ["fset(c,0,FADD(*fr(c,0),v));", "fset(c,0,FMUL(*fr(c,0),v));", "fcom(c,*fr(c,0),v);", "fcom(c,*fr(c,0),v); fpop(c);",
              "fset(c,0,FSUB(*fr(c,0),v));", "fset(c,0,FSUB(v,*fr(c,0)));", "fset(c,0,FDIV(*fr(c,0),v));", "fset(c,0,FDIV(v,*fr(c,0)));"]
        if mod != 3:
            o.append(f"ea={self.ea(mem.mem)};")
            ck = lambda n: f"CHK(ea,{n},{at});"
            if op == 0xdd and reg in (4, 6) and i.prefix[2] != 0x66:
                helper = "frstor32" if reg == 4 else "fnsave32"
                o.append(f"{ck(108)} {helper}(c,ea);")
                return
            if op in (0xd8, 0xdc):
                n = 4 if op == 0xd8 else 8
                o.append(f"{ck(n)} {{ double v={'ldfx' if n == 4 else 'lddx'}(c,ea); {ar[reg]} }}")
                return
            if op in (0xda, 0xde):
                n = 4 if op == 0xda else 2
                o.append(f"{ck(n)} {{ double v=(int{8*n}_t)ld(c,ea,{n}); {ar[reg]} }}")
                return
            if op == 0xd9:
                s = {0: f"{ck(4)} fpush(c,ldfx(c,ea));", 2: f"{ck(4)} stf(c,ea,fst32(c,*fr(c,0)));",
                     3: f"{ck(4)} stf(c,ea,fst32(c,*fr(c,0))); fpop(c);", 5: f"{ck(2)} c->fcw=ld(c,ea,2);",
                     7: f"{ck(2)} st(c,ea,c->fcw,2);"}.get(reg)
            elif op == 0xdb:
                s = {0: f"{ck(4)} fpush(c,(int32_t)ld(c,ea,4));", 1: f"{ck(4)} st(c,ea,(uint32_t)fist(c,*fr(c,0),32,1),4); fpop(c);",
                     2: f"{ck(4)} st(c,ea,(uint32_t)fist(c,*fr(c,0),32,0),4);", 3: f"{ck(4)} st(c,ea,(uint32_t)fist(c,*fr(c,0),32,0),4); fpop(c);",
                     5: f"{ck(10)} fpush(c,ld80(c,ea));", 7: f"{ck(10)} st80(c,ea,*fr(c,0)); fpop(c);"}.get(reg)
            elif op == 0xdd:
                s = {0: f"{ck(8)} fpush(c,lddx(c,ea));", 1: f"{ck(8)} st64(c,ea,(uint64_t)fist(c,*fr(c,0),64,1)); fpop(c);",
                     2: f"{ck(8)} std_(c,ea,*fr(c,0));", 3: f"{ck(8)} std_(c,ea,*fr(c,0)); fpop(c);",
                     7: f"{ck(2)} st(c,ea,fstsw(c),2);"}.get(reg)
            else:  # 0xdf
                s = {0: f"{ck(2)} fpush(c,(int16_t)ld(c,ea,2));", 1: f"{ck(2)} st(c,ea,(uint32_t)fist(c,*fr(c,0),16,1),2); fpop(c);",
                     2: f"{ck(2)} st(c,ea,(uint32_t)fist(c,*fr(c,0),16,0),2);", 3: f"{ck(2)} st(c,ea,(uint32_t)fist(c,*fr(c,0),16,0),2); fpop(c);",
                     5: f"{ck(8)} fpush(c,(double)(int64_t)ld64(c,ea));", 7: f"{ck(8)} st64(c,ea,(uint64_t)fist(c,*fr(c,0),64,0)); fpop(c);"}.get(reg)
            if s is None:
                raise Unsupported(i.mnemonic)
            o.append(s)
            return
        k = rm
        if op == 0xd8:
            o.append(f"{{ double v=*fr(c,{k}); {ar[reg]} }}")
            return
        if op in (0xdc, 0xde):
            # dest st(i), src st(0); for 4..7 the direction is swapped relative to d8 (Intel SDM).
            if op == 0xde and reg == 3:
                if k != 1:
                    raise Unsupported(i.mnemonic)
                o.append("fcom(c,*fr(c,0),*fr(c,1)); fpop(c); fpop(c);")
                return
            ex = {0: f"FADD(*fr(c,{k}),*fr(c,0))", 1: f"FMUL(*fr(c,{k}),*fr(c,0))", 4: f"FSUB(*fr(c,0),*fr(c,{k}))",
                  5: f"FSUB(*fr(c,{k}),*fr(c,0))", 6: f"FDIV(*fr(c,0),*fr(c,{k}))", 7: f"FDIV(*fr(c,{k}),*fr(c,0))"}.get(reg)
            if ex is None:
                if reg in (2, 3) and op == 0xdc:
                    o.append(f"fcom(c,*fr(c,0),*fr(c,{k}));" + (" fpop(c);" if reg == 3 else ""))
                    return
                raise Unsupported(i.mnemonic)
            o.append(f"fset(c,{k},{ex});" + (" fpop(c);" if op == 0xde else ""))
            return
        if op == 0xd9:
            if reg == 0:
                o.append(f"{{ double v=*fr(c,{k}); fpush(c,v); }}")
                return
            if reg == 1:
                o.append(f"{{ double v=*fr(c,0); *fr(c,0)=*fr(c,{k}); *fr(c,{k})=v; }}")
                return
            x = modrm
            if x in FPU_CONST:
                o.append(f"fpush(c,{FPU_CONST[x]});")
                return
            s = {0xd0: "", 0xe0: "*fr(c,0)=-*fr(c,0);", 0xe1: "*fr(c,0)=fabs(*fr(c,0));", 0xe4: "fcom(c,*fr(c,0),0.0);",
                 0xe5: "fxam(c);", 0xf0: "fset(c,0,fx1(c,*fr(c,0),exp2(*fr(c,0))-1.0));", 0xf1: "if (*fr(c,0)==0 && *fr(c,1)==*fr(c,1) && *fr(c,1)!=0) c->fsw|=FZE; fset(c,1,fx2(c,*fr(c,0),*fr(c,1),*fr(c,1)*log2(*fr(c,0)))); fpop(c);",
                 0xf2: "if (fabs(*fr(c,0))>=9223372036854775808.0) c->fsw|=FC2; else { fset(c,0,fx1(c,*fr(c,0),tan(*fr(c,0)))); fpush(c,1.0); c->fsw&=~FC2; }",
                 0xf3: "fset(c,1,fx2(c,*fr(c,1),*fr(c,0),atan2(*fr(c,1),*fr(c,0)))); fpop(c);",
                 0xf8: "fprem(c,0);",
                 0xf5: "fprem(c,1);",
                 0xf7: "c->ftop=(c->ftop+1)&7;", 0xf6: "c->ftop=(c->ftop-1)&7;",
                 0xf9: "fset(c,1,fx2(c,*fr(c,0),*fr(c,1),*fr(c,1)*log2(*fr(c,0)+1.0))); fpop(c);",
                 0xfa: "fset(c,0,fx1(c,*fr(c,0),FSQRT(*fr(c,0))));",
                 0xfb: "if (fabs(*fr(c,0))>=9223372036854775808.0) c->fsw|=FC2; else { double v=*fr(c,0); fset(c,0,fx1(c,v,sin(v))); fpush(c,fx1(c,v,cos(v))); c->fsw&=~FC2; }",
                 0xfc: "fset(c,0,fx1(c,*fr(c,0),frnd(c,*fr(c,0))));", 0xfd: "{ double x=*fr(c,0), y=*fr(c,1); fset(c,0,fx2(c,x,y,isnan(y)||(isinf(y)&&(x==0||(isinf(x)&&y<0)))?NAN:ldexp(x,y>=2097152.0?2097152:y<=-2097152.0?-2097152:(int)trunc(y)))); }",
                 0xfe: "if (fabs(*fr(c,0))>=9223372036854775808.0) c->fsw|=FC2; else { fset(c,0,fx1(c,*fr(c,0),sin(*fr(c,0)))); c->fsw&=~FC2; }", 0xff: "if (fabs(*fr(c,0))>=9223372036854775808.0) c->fsw|=FC2; else { fset(c,0,fx1(c,*fr(c,0),cos(*fr(c,0)))); c->fsw&=~FC2; }"}.get(x)
            if s is None:
                raise Unsupported(i.mnemonic)
            o.append(s)
            return
        if op == 0xdd:
            s = {0: f"ffree(c,{k});", 2: f"*fr(c,{k})=*fr(c,0);", 3: f"*fr(c,{k})=*fr(c,0); fpop(c);",
                 4: f"fucom(c,*fr(c,0),*fr(c,{k}));", 5: f"fucom(c,*fr(c,0),*fr(c,{k})); fpop(c);"}.get(reg)
            if s is None:
                raise Unsupported(i.mnemonic)
            o.append(s)
            return
        if op == 0xda and modrm == 0xe9:
            o.append("fucom(c,*fr(c,0),*fr(c,1)); fpop(c); fpop(c);")
            return
        if op == 0xdb and modrm in (0xe2, 0xe3):
            o.append("c->fsw&=~0x80ffu;" if modrm == 0xe2 else "finit(c);")
            return
        if op == 0xdb and reg in (5, 6) or op == 0xdf and reg in (5, 6):    # fucomi/fcomi(p): ZF PF CF
            o.append(f"{{ double a=*fr(c,0), v=*fr(c,{k}); if (a!=a||v!=v) zf=pf=cf=1; else {{ zf=a==v; cf=a<v; pf=0; }} of=sf=0; }}" +
                     (" fpop(c);" if op == 0xdf else ""))
            return
        if op == 0xdf and modrm == 0xe0:
            o.append("eax=(eax&0xffff0000u)|fstsw(c);")
            return
        raise Unsupported(i.mnemonic)

    # --- whole function + lifter passes -----------------------------------
    _ALL_SLOTS = REG32 + FLAGS
    _SLOT_RE = {s: re.compile(rf"\b{s}\b") for s in _ALL_SLOTS}
    _WRITE_RE = {s: re.compile(rf"\b{s}\s*(?:[+\-&|^]?=(?!=)|\+\+|--)") for s in _ALL_SLOTS}
    _GOTO_RE = re.compile(r"\bgoto (L[0-9a-f]+|dispatch|done|trap);")
    _LAB_RE = re.compile(r"^(L[0-9a-f]+):;$")

    def _insn_flag_rw(self, i):
        """Conservative (reads, guaranteed_writes) sets of flags for instruction i."""
        pre, m = self.mnem(i)
        r, w = set(), set()
        ops = i.operands
        if m in ("add", "sub", "cmp", "xadd"):
            w |= ALL6
        elif m == "cmpxchg":
            r.add("zf"); w |= ALL6
        elif m in ("adc", "sbb"):
            r.add("cf"); w |= ALL6
        elif m in ("and", "or", "xor", "test"):
            w |= ALL6
        elif m in ("inc", "dec", "neg"):
            w |= {"zf", "sf", "of", "pf", "af"}
            if m == "neg":
                w.add("cf")
        elif m in ("shl", "sal", "shr", "sar"):
            imm_nz = (len(ops) == 1) or (len(ops) > 1 and ops[1].type == x86.X86_OP_IMM and (ops[1].imm & 31) != 0)
            if imm_nz:
                w |= ALL6
        elif m in ("rol", "ror"):
            imm_nz = (len(ops) == 1) or (len(ops) > 1 and ops[1].type == x86.X86_OP_IMM and (ops[1].imm & 31) != 0)
            if imm_nz:
                w |= {"cf", "of"}
        elif m in ("rcl", "rcr"):
            r.add("cf"); w |= {"cf", "of"}
        elif m in ("bt", "bts", "btr", "btc"):
            w.add("cf")
        elif m in ("bsf", "bsr"):
            w.add("zf")
        elif m in ("mul", "imul"):
            if len(ops) == 1 or m == "imul":
                w |= {"cf", "of"}
        elif m in ("clc", "stc"):
            w.add("cf")
        elif m == "cmc":
            r.add("cf"); w.add("cf")
        elif m in ("cld", "std"):
            w.add("df")
        elif m == "lahf":
            r |= {"cf", "zf", "sf", "pf", "af"}
        elif m == "sahf":
            w |= {"cf", "zf", "sf", "pf", "af"}
        elif m == "pushfd":
            r |= ALL6 | {"df"}
        elif m == "popfd":
            w |= ALL6 | {"df"}
        elif m in ("comiss", "ucomiss", "comisd", "ucomisd"):
            w |= ALL6
        elif 0xd8 <= i.opcode[0] <= 0xdf:
            if i.opcode[0] in (0xdb, 0xdf) and ((i.modrm >> 3) & 7) in (5, 6) and (i.modrm >> 6) == 3:
                w |= ALL6
        elif m.startswith("j") and m[1:] in COND_FLAGS:
            r |= COND_FLAGS[m[1:]]
        elif m.startswith("set") and m[3:] in COND_FLAGS:
            r |= COND_FLAGS[m[3:]]
        elif m.startswith("cmov") and m[4:] in COND_FLAGS:
            r |= COND_FLAGS[m[4:]]
        elif m in ("loope", "loopne"):
            r.add("zf")
        elif m in ("movs", "stos", "lods", "cmps", "scas") or (i.opcode[0] in STRING_OPS and len(i.opcode) and i.opcode[1] == 0):
            r.add("df")
            if (m.startswith(("cmps", "scas")) or i.opcode[0] in (0xa6, 0xa7, 0xae, 0xaf)) and not pre:
                w |= ALL6
        return r, w

    def _compute_flag_live_out(self, entry, body, switches, bad):
        """Exact intra-function backward flag liveness. Conservatively keeps ALL6 live at call/ret/exit/trap."""
        order = sorted(body)
        succs = {}
        for a in order:
            i = body[a]
            m = self.mnem(i)[1]
            s = []
            nxt = a + i.size
            ends = i.group(CS_GRP_RET) or m in ("jmp", "hlt", "int3", "ud2", "iretd", "retf", "int", "int1", "into")
            if not ends:
                if nxt in body:
                    s.append(nxt)
                elif nxt in bad:
                    s.append("TRAP")
            if (i.group(CS_GRP_JUMP) or m in ("loop", "loope", "loopne", "jecxz")) and i.operands:
                op = i.operands[0]
                if op.type == x86.X86_OP_IMM:
                    t = op.imm
                    if t in body and not (t != entry and self.is_func(t)):
                        s.append(t)
                    elif t in bad:
                        s.append("TRAP")
                    else:
                        s.append("EXIT")
                elif m == "jmp":
                    if self.all_cases:
                        for t in self.all_cases:
                            if t in body:
                                s.append(t)
                            elif t in bad:
                                s.append("TRAP")
                            else:
                                s.append("EXIT")
                    else:
                        s.append("EXIT")
            succs[a] = s

        rw = {a: self._insn_flag_rw(body[a]) for a in order}
        live_in = {a: set() for a in order}
        changed = True
        while changed:
            changed = False
            for a in reversed(order):
                i = body[a]
                m = self.mnem(i)[1]
                out = set()
                if m == "call" or i.group(CS_GRP_RET) or a in patches.MID_HOOKS or not succs[a]:
                    out |= ALL6
                else:
                    for s in succs[a]:
                        out |= ALL6 if s in ("EXIT", "TRAP") else live_in[s]
                r, w = rw[a]
                ni = r | (out - w)
                if ni != live_in[a]:
                    live_in[a] = ni
                    changed = True

        live_out = {}
        for a in order:
            i = body[a]
            m = self.mnem(i)[1]
            if m == "call" or i.group(CS_GRP_RET) or a in patches.MID_HOOKS or not succs[a]:
                live_out[a] = set(ALL6)
            else:
                out = set()
                for s in succs[a]:
                    out |= ALL6 if s in ("EXIT", "TRAP") else live_in[s]
                live_out[a] = out
        return live_out

    def _fmt_save(self, slots):
        parts = [f"c->r[{k}]={REG32[k]};" for k in range(8) if REG32[k] in slots]
        parts += [f"c->{f}={f};" for f in FLAGS if f in slots]
        return " ".join(parts)

    def _fmt_load(self, slots):
        parts = [f"{REG32[k]}=c->r[{k}];" for k in range(8) if REG32[k] in slots]
        parts += [f"{f}=c->{f};" for f in FLAGS if f in slots]
        return " ".join(parts)

    def _sync_ctx(self, entry, lines):
        """Eliminate redundant Ctx register/flag loads & stores across call intervals and exits."""
        body_text = "\n".join(lines)
        used_labs = set(re.findall(r"\bgoto L([0-9a-f]+);", body_text)) | {f"{entry:x}"}
        lines = [l for l in lines if not ((m := self._LAB_RE.match(l)) and m.group(1)[1:] not in used_labs)]
        n = len(lines)
        lab_idx = {}
        for idx, l in enumerate(lines):
            if (m := self._LAB_RE.match(l)):
                lab_idx[m.group(1)] = idx
            elif l.startswith("dispatch:"):
                lab_idx["dispatch"] = idx

        clean_all = "\n".join(lines).replace("__RN_SAVE__", "").replace("__RN_LOAD__", "")
        touched = {s for s in self._ALL_SLOTS if self._SLOT_RE[s].search(clean_all)}

        is_save = ["__RN_SAVE__" in l for l in lines]
        is_load = ["__RN_LOAD__" in l for l in lines]
        is_uncond_save = [False] * n
        succ = [[] for _ in range(n)]
        line_r = [set() for _ in range(n)]
        line_may_w = [set() for _ in range(n)]
        line_must_w = [set() for _ in range(n)]

        depth = 0
        for idx, l in enumerate(lines):
            lc = l.replace("__RN_SAVE__", "").replace("__RN_LOAD__", "")
            gotos = self._GOTO_RE.findall(lc)
            has_ret = "return;" in lc
            has_trap = "TRAP(" in lc or "CHK(" in lc
            is_cond = bool(re.match(r"^\s*(?:if|else|while|for)\b", lc))
            # Standalone __RN_SAVE__ / __RN_LOAD__ lines in call_to are unconditional
            if is_save[idx] and not has_ret and not is_cond and depth == 0:
                is_uncond_save[idx] = True

            # Control flow successors
            uncond_end = (
                bool(re.match(r"^\s*\{?\s*goto (?:L[0-9a-f]+|dispatch|done|trap);", lc))
                or (has_ret and not is_cond and not l.startswith("dispatch:"))
            )
            if not uncond_end and idx + 1 < n:
                succ[idx].append(idx + 1)
            for g in gotos:
                if g in lab_idx:
                    succ[idx].append(lab_idx[g])
                elif g == "done":
                    succ[idx].append("DONE")
                elif g == "trap":
                    succ[idx].append("TRAP")
            if has_trap:
                succ[idx].append("TRAP")
            if is_save[idx] and has_ret:
                succ[idx].append("TAIL")

            # Read / write sets on lc
            w_here = {s for s in touched if self._WRITE_RE[s].search(lc)}
            if "rn_cpuid(" in lc:
                w_here |= {"eax", "ebx", "ecx", "edx"}
            r_here = set()
            must_here = set()
            # Track brace depth across lines so blocks like `if (n) { ... }` never kill outer values
            straight = (depth == 0 and "{" not in lc and "}" not in lc and not is_cond)
            for s in touched:
                if s not in w_here:
                    if self._SLOT_RE[s].search(lc):
                        r_here.add(s)
                else:
                    # Split statements on `;` to check read-before-write & unconditional assignment
                    read_seen = False
                    written_uncond = False
                    for st in lc.split(";"):
                        if not self._SLOT_RE[s].search(st):
                            continue
                        m_asg = re.match(rf"^\s*{s}\s*=\s*(.+)$", st)
                        if m_asg:
                            if self._SLOT_RE[s].search(m_asg.group(1)):
                                if not written_uncond:
                                    read_seen = True
                            if straight:
                                written_uncond = True
                        else:
                            if not written_uncond:
                                read_seen = True
                            # e.g. `esp -= 4` reads and writes esp
                    if read_seen:
                        r_here.add(s)
                    if written_uncond:
                        must_here.add(s)
            line_r[idx] = r_here
            line_may_w[idx] = w_here
            line_must_w[idx] = must_here
            depth += lc.count("{") - lc.count("}")

        # Forward pass: slots that may have been modified since entry / last unconditional flush
        dirty_in = [set() for _ in range(n)]
        dirty_done = set()
        dirty_trap = set()
        changed = True
        while changed:
            changed = False
            for idx in range(n):
                di = dirty_in[idx]
                do = set() if is_uncond_save[idx] else (di | line_may_w[idx])
                for s in succ[idx]:
                    if s == "DONE":
                        if not (do <= dirty_done):
                            dirty_done |= do; changed = True
                    elif s == "TRAP":
                        dt = di | line_may_w[idx]
                        if not (dt <= dirty_trap):
                            dirty_trap |= dt; changed = True
                    elif isinstance(s, int):
                        if not (do <= dirty_in[s]):
                            dirty_in[s] |= do; changed = True

        # Backward pass: slots whose local variable must hold a valid architectural value
        need_in = [set() for _ in range(n)]
        changed = True
        while changed:
            changed = False
            for idx in reversed(range(n)):
                out = set()
                for s in succ[idx]:
                    if s == "DONE": out |= dirty_done
                    elif s == "TRAP": out |= dirty_trap
                    elif s == "TAIL": out |= dirty_in[idx]
                    elif isinstance(s, int): out |= need_in[s]
                if is_load[idx] and not is_save[idx] and not is_cond and line_r[idx] == set():
                    ni = set()
                elif is_save[idx]:
                    ni = line_r[idx] | dirty_in[idx] | (out - line_must_w[idx])
                else:
                    ni = line_r[idx] | (out - line_must_w[idx])
                if ni != need_in[idx]:
                    need_in[idx] = ni
                    changed = True

        entry_idx = lab_idx.get(f"L{entry:x}", 0)
        entry_need = (need_in[entry_idx] & touched) if n else set()
        init_parts = []
        for k, r in enumerate(REG32):
            if r in touched:
                init_parts.append(f"uint32_t {r}={'c->r[' + str(k) + ']' if r in entry_need else '0'};")
        for f in FLAGS:
            if f in touched:
                init_parts.append(f"int {f}={'c->' + f if f in entry_need else '0'};")
        init_s = " ".join(init_parts)

        new_lines = []
        for idx, l in enumerate(lines):
            if is_save[idx]:
                l = l.replace("__RN_SAVE__", self._fmt_save(dirty_in[idx]))
            if is_load[idx]:
                out = set()
                for s in succ[idx]:
                    if s == "DONE": out |= dirty_done
                    elif s == "TRAP": out |= dirty_trap
                    elif isinstance(s, int): out |= need_in[s]
                l = l.replace("__RN_LOAD__", self._fmt_load(out & touched))
            new_lines.append(l)

        body_out = "\n".join(new_lines)
        goto_entry = "" if body_out.startswith(f"L{entry:x}:;") else f"goto L{entry:x};\n"
        has_done = "goto done;" in body_out
        has_trap = "goto trap;" in body_out or "CHK(" in body_out or "TRAP(" in body_out
        done_line = f"\ndone: {self._fmt_save(dirty_done)} return;" if has_done else ""
        trap_line = f"\ntrap: c->halt=1; c->ret=0; {self._fmt_save(dirty_trap)} return;" if has_trap else ""
        xmm_line = "Xmm128 *xmm = c->xmm; (void)xmm;\n" if "xmm" in clean_all else ""
        mem_line = ("uint8_t *const rn_m=c->mem; const uint32_t rn_sz=c->memsz-LOW; (void)rn_m; (void)rn_sz;\n"
                    if ("CHK(" in body_out or "ld" in clean_all or "st" in clean_all or "rn_m" in clean_all) else "")
        tmp_decls = [f"{t}=0" for t in ("ea", "t1", "t2", "res", "n", "k") if re.search(rf"\b{t}\b", clean_all)]
        tmp_line = ("uint32_t " + ",".join(tmp_decls) + ";\n") if tmp_decls else ""
        if re.search(r"\bu\b", clean_all):
            tmp_line += "uint64_t u=0;\n"
        if re.search(r"\bw\b", clean_all):
            tmp_line += "int64_t w=0;\n"
        return init_s, xmm_line, mem_line, tmp_line, goto_entry, body_out, done_line, trap_line

    def icf_signature(self, entry, body, switches, bad, lifted, traps):
        """Canonical Identical Code Folding key: ('unique', va) | ('strict', hash) | ('delta', hash)."""
        import hashlib
        if bad or traps or patches.host_func(self.name, entry) or entry in PROBES or any(a in patches.MID_HOOKS for a in body):
            return ("unique", f"{entry:x}")
        order = sorted(body)
        idx_of = {a: idx for idx, a in enumerate(order)}
        toks = []
        n_calls = 0
        has_self_call = False
        labels = set(body)
        all_cases = {t for tg in switches.values() for t in tg if t in labels} | (self.addr_taken & labels)
        has_dispatch = False
        for k, a in enumerate(order):
            i = body[a]
            pre, m = self.mnem(i)
            ops = i.operands
            off = a - entry
            if i.group(CS_GRP_JUMP) and ops and ops[0].type == x86.X86_OP_IMM:
                t = ops[0].imm
                if t in idx_of:
                    tok = f"{pre} {m} @B{idx_of[t]}"
                elif t in lifted and t != entry:
                    tok = f"{pre} {m} @TAIL:{t:x}"
                else:
                    tok = f"{pre} {m} @EXT:{t:x}"
            elif m in ("loop", "loope", "loopne", "jecxz") and ops and ops[0].type == x86.X86_OP_IMM:
                t = ops[0].imm
                tok = f"{m} @B{idx_of[t]}" if t in idx_of else f"{m} @EXT:{t:x}"
            elif m == "call":
                n_calls += 1
                op = ops[0]
                nxt = a + i.size
                if op.type == x86.X86_OP_IMM:
                    if op.imm == nxt:
                        has_self_call = True
                        tok = f"call $+5@{off}"
                    else:
                        tgt = f"F:{op.imm:x}" if op.imm in lifted else f"E:{op.imm:x}"
                        tok = f"call {tgt} retoff={nxt - entry}"
                else:
                    tok = f"call {i.op_str} retoff={nxt - entry}"
            elif m == "jmp" and ops and ops[0].type != x86.X86_OP_IMM:
                mm = ops[0].mem if ops[0].type == x86.X86_OP_MEM else None
                if mm and not mm.base and not mm.index and mm.disp in self.iat:
                    tok = f"jmp_iat {i.bytes.hex()}"
                elif all_cases:
                    has_dispatch = True
                    tg = switches.get(a, [])
                    tg_tok = ",".join(f"B{idx_of[t]}" if t in idx_of else f"F{t:x}" for t in tg)
                    tok = f"jmp_sw {i.op_str} [{tg_tok}]"
                else:
                    return ("unique", f"{entry:x}")
            else:
                nxt = a + i.size
                ends = i.group(CS_GRP_RET) or m in ("jmp", "hlt", "int3", "ud2", "iretd", "retf", "int", "int1", "into")
                ft = "" if ends or (k + 1 < len(order) and order[k + 1] == nxt) else f"->{idx_of.get(nxt, -1)}"
                tok = i.bytes.hex() + ft
            toks.append(tok)
        if has_dispatch:
            case_tok = ",".join(str(idx_of[t]) for t in sorted(all_cases))
            toks.append(f"DISPATCH:[{case_tok}]")
        h = hashlib.blake2b("\n".join(toks).encode(), digest_size=16).hexdigest()
        return ("delta" if (n_calls or has_self_call) else "strict", h)

    def lift(self, entry, lifted=None, icf_delta=False):
        """C source for one function. `lifted` = set of entries that exist as C functions."""
        self.lifted = lifted if lifted is not None else {entry}
        body, self.switches, bad = self.body(entry)
        self._body = body                      # the call emitter peeks at the instruction after a call (RN_TAILCALL)
        self.labels = set(body) | bad
        self.all_cases = {t for tg in self.switches.values() for t in tg if t in self.labels} | (self.addr_taken & self.labels)
        self.info = {"calls": 0, "traps": [], "x87": 0}
        self.out = []
        order = sorted(self.labels)
        next_label = dict(zip(order, order[1:]))
        live_out = self._compute_flag_live_out(entry, body, self.switches, bad) if not self.trace else None
        self._sync_markers = not self.trace
        self._icf_delta = icf_delta
        try:
            for a in order:
                i = body.get(a)
                self.out.append(f"L{a:x}:;")
                if NAN_TRACE:       # x2w_rs --nan-trace twin: the VA host/rt.h fx1/fx2 record on a NaN birth
                    self.out.append(f"rn_nanva(c,0x{a:x}u);")
                if self.trace:      # difftest RN_ONLY: report the state before every instruction
                    self.out.append(f"{{ {self.save()} rn_trace_step(c,0x{a:x}u); }}")
                if i is None:
                    self.out.append(f"TRAP(0x{a:x},\"cannot decode\");")
                    self.info["traps"].append("decode")
                    continue
                if a in patches.MID_HOOKS:
                    self.out.append(f"void {patches.MID_HOOKS[a]}(Ctx *);")
                    self.out.append(self.save())
                    self.out.append(f"{patches.MID_HOOKS[a]}(c);")
                    self.out.append(self.load())
                self._live_flags = live_out[a] if live_out is not None else ALL6
                mark = len(self.out)
                try:
                    self.emit(i)
                except (Unsupported, KeyError, IndexError) as x:
                    del self.out[mark:]
                    name = (i.mnemonic + " " + i.op_str).strip().replace('"', "'")
                    self.out.append(f"TRAP(0x{a:x},\"not lifted: {name}\");")
                    self.info["traps"].append(str(x) if isinstance(x, Unsupported) else i.mnemonic)
                if i.group(CS_GRP_CALL):
                    self.info["calls"] += 1
                nxt = a + i.size
                pre, m = self.mnem(i)
                ends = i.group(CS_GRP_RET) or m in ("jmp", "hlt", "int3", "ud2", "iretd", "retf", "int", "int1", "into")
                if not ends and nxt not in self.labels:
                    self.out.append(f"TRAP(0x{nxt:x},\"ran off the decoded body\");")
                elif not ends and next_label.get(a) != nxt:
                    self.out.append(f"goto L{nxt:x};")     # an overlapping decode stream starts in between
            if "goto dispatch;" in self.out:
                self.out.append("dispatch: switch (t1) { " + " ".join(f"case 0x{t:x}u: {self.jump(t)}" for t in sorted(self.all_cases)) + " }")
                self.out.append(self.tail("t1"))
        finally:
            self._live_flags = ALL6
            self._sync_markers = False
            self._icf_delta = False

        self.info["icf"] = self.icf_signature(entry, body, self.switches, bad, self.lifted, self.info["traps"])
        probe = f"rn_probe(c,0x{entry:x}u);\n" if entry in PROBES else ""
        # patches.HOST_FUNCS: a host function answers this entry when it can (returns 1), else the lifted body runs.
        # Declared inside the function body so chunk splitters (wasm_chunks.py) never orphan the prototype.
        host = patches.host_func(self.name, entry)
        decl = ""
        hook = f"{{ extern int {host}(Ctx *c); if ({host}(c)) return; }}\n" if host else ""
        if NAN_TRACE:
            hook = f"rn_x87chk(c,0x{entry:x}u);\n" + hook
        sig = f"void icf_{entry:x}(Ctx *c, uint32_t _d)" if icf_delta else f"void f_{entry:x}(Ctx *c)"

        if self.trace:
            regs = " ".join(f"uint32_t {r}=c->r[{k}];" for k, r in enumerate(REG32))
            flags = " ".join(f"int {f}=c->{f};" for f in FLAGS)
            return (f"{decl}{sig} {{\n{probe}{hook}{regs} {flags}\n"
                    "Xmm128 *xmm = c->xmm; (void)xmm;\n"
                    "uint8_t *const rn_m=c->mem; const uint32_t rn_sz=c->memsz-LOW; (void)rn_m; (void)rn_sz;\n"
                    "uint32_t ea=0,t1=0,t2=0,res=0,n=0,k=0; uint64_t u=0; int64_t w=0;\n"
                    "(void)ea;(void)t1;(void)t2;(void)res;(void)n;(void)k;(void)u;(void)w;\n"
                    f"goto L{entry:x};\n" + "\n".join(self.out) +
                    f"\ndone: {self.save()} return;\ntrap: c->halt=1; c->ret=0; {self.save()} return;\n}}\n")

        init_s, xmm_line, mem_line, tmp_line, goto_entry, body_out, done_line, trap_line = self._sync_ctx(entry, self.out)
        return (f"{decl}{sig} {{\n{probe}{hook}{init_s}\n{xmm_line}{mem_line}{tmp_line}"
                f"{goto_entry}{body_out}{done_line}{trap_line}\n}}\n")
