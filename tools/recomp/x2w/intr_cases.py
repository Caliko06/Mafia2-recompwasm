#!/usr/bin/env python3
"""Targeted Unicorn oracle for the --intrinsics bodies: memcpy/memmove/memset/strlen of GOG mafia2.exe run on
crafted arguments (every alignment, overlap both ways, block-size boundaries, bytes >= 0x80, strings ending at the
last byte of guest memory, n == 0 with wild pointers, out-of-range pointers).

Writes heap.bin + cases.json in difftest.py's format; compare with `DT_ABI=1 node difftest.mjs module.wasm img out
report.json`.
Usage: intr_cases.py <mapped.img> <out dir>
"""
import hashlib
import json
import os
import random
import struct
import sys

from unicorn import Uc, UcError, UC_ARCH_X86, UC_MODE_32, UC_PROT_ALL
from unicorn.x86_const import (UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX, UC_X86_REG_ESP,
                               UC_X86_REG_EBP, UC_X86_REG_ESI, UC_X86_REG_EDI, UC_X86_REG_EIP, UC_X86_REG_EFLAGS)

REGS = [UC_X86_REG_EAX, UC_X86_REG_ECX, UC_X86_REG_EDX, UC_X86_REG_EBX, UC_X86_REG_ESP, UC_X86_REG_EBP,
        UC_X86_REG_ESI, UC_X86_REG_EDI]
MEM, HEAP, HSZ, ESP0, RET = 96 << 20, 0x5000000, 1 << 20, 0x5f00000, 0xdead0000
# mafia2.exe: low memory, writable sections, heap, stack up to the top of guest memory
REGIONS = [(0, 0x400000), (0x1a8d000, 0x1cd7000), (HEAP, HEAP + HSZ), (0x5e00000, MEM)]
MEMCPY, MEMMOVE, MEMSET, STRLEN = 0xe73200, 0xe75b50, 0xe72ba0, 0xe7e9c0
SIZES = [0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 129, 255, 256, 257, 511, 512,
         1023, 1024, 4095, 4096, 4097, 9000]


def main():
    img = open(sys.argv[1], "rb").read()[:0x1d00000]
    out = sys.argv[2]
    os.makedirs(out, exist_ok=True)
    r = random.Random(11)
    # heap: printable and high bytes, a NUL about every 23rd byte
    heap = bytes(0 if r.random() < 0.043 else r.choice((r.randrange(97, 101), r.randrange(1, 256))) for _ in range(HSZ))
    open(os.path.join(out, "heap.bin"), "wb").write(heap)
    H = lambda: HEAP + r.randrange(0x1000, HSZ - 0x4000)
    cases = []          # (function, args, memory patches)
    for f in (MEMCPY, MEMMOVE):
        for n in SIZES:
            for k in range(6):
                src = H()
                dst = H() if k < 2 else src + r.choice((-1, 1)) * r.choice((0, 1, 2, 3, 4, 8, 15, 16, 31, max(n - 1, 1), n, n + 1))
                cases.append((f, [dst, src, n], []))
        cases += [(f, [0xffffffff, 0x80000000, 0], []), (f, [MEM - 64, H(), 64], []), (f, [H(), MEM - 64, 64], []),
                  (f, [MEM - 64, H(), 65], []), (f, [H(), MEM - 8, 16], []), (f, [0x90000000, H(), 4], []),
                  (f, [H(), 0xfffffff0, 32], []), (f, [H(), H(), 0x7fffffff], [])]
    for n in SIZES:
        for k in range(6):
            cases.append((MEMSET, [H(), r.choice((0, 0x41, 0xff, 0x1234ab00, r.getrandbits(32))), n], []))
    cases += [(MEMSET, [0xffffffff, 7, 0], []), (MEMSET, [MEM - 16, 7, 16], []), (MEMSET, [MEM - 16, 7, 17], []),
              (MEMSET, [0xc0000000, 0, 8], [])]
    text = lambda n: bytes(r.choice((r.randrange(1, 256), r.randrange(97, 101))) for _ in range(n))
    for n in list(range(0, 70)) + [127, 128, 129, 255, 256, 1000, 4095]:
        for a in (0, 1, 3, 7, 15, r.randrange(16)):
            p = H() & ~15 | a
            cases.append((STRLEN, [p], [(p - 16, b"\0" * 16 + text(n) + b"\0" + text(40))]))
    for n in (0, 1, 5, 15, 16, 17, 40):     # ends on the very last byte of guest memory
        cases.append((STRLEN, [MEM - n - 1], [(MEM - n - 1, text(n) + b"\0")]))
    cases.append((STRLEN, [MEM - 3], [(MEM - 3, b"abc")]))       # unterminated: runs off memory
    cases.append((STRLEN, [0x90000000], []))
    uc = Uc(UC_ARCH_X86, UC_MODE_32)
    uc.mem_map(0, MEM, UC_PROT_ALL)
    zero = bytes(MEM)
    out_cases, expect = [], []
    for f, args, patches in cases:
        regs = [r.getrandbits(32) for _ in range(8)]
        regs[4] = ESP0
        stack = [RET] + [v & 0xffffffff for v in args] + [0] * (64 - len(args))
        uc.mem_write(0, zero)
        uc.mem_write(0x400000, img)
        uc.mem_write(HEAP, heap)
        for a, b in patches:
            uc.mem_write(a, b[:MEM - a])
        uc.mem_write(ESP0, b"".join(struct.pack("<I", v) for v in stack))
        for k, v in enumerate(regs):
            uc.reg_write(REGS[k], v)
        uc.reg_write(UC_X86_REG_EFLAGS, 0x202)
        try:
            uc.emu_start(f, RET, count=5_000_000)
            kind = "ret" if uc.reg_read(UC_X86_REG_EIP) == RET else "timeout"
        except UcError:
            kind = "ret" if uc.reg_read(UC_X86_REG_EIP) == RET else "fault"
        rec = {"f": f, "kind": kind}
        if kind == "ret":
            rec["target"] = None
            rec["regs"] = [uc.reg_read(x) for x in REGS]
            h = hashlib.md5()
            for a, b in REGIONS:
                m = bytearray(uc.mem_read(a, b - a))
                if a <= rec["regs"][4] < b:      # dead stack below the final ESP
                    m[:rec["regs"][4] - a] = bytes(rec["regs"][4] - a)
                h.update(bytes(m))
            rec["md5"] = h.hexdigest()
        out_cases.append({"f": f, "regs": regs, "stack": stack, "fl": [0] * 6,
                          "patch": [[a, b[:MEM - a].hex()] for a, b in patches]})
        expect.append(rec)
    json.dump({"cases": out_cases, "expect": expect, "regions": REGIONS, "heap": HEAP, "esp0": ESP0},
              open(os.path.join(out, "cases.json"), "w"))
    from collections import Counter
    print(len(cases), "cases", Counter((hex(c["f"]), x["kind"]) for c, x in zip(out_cases, expect)))


if __name__ == "__main__":
    main()
