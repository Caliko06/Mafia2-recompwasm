#!/usr/bin/env python3
"""repe/repne cmps/scas (lift.py Lifter.string) against Unicorn with every flag dead after the instruction, the case CFG
dead-flag elimination produces: the loop's stop test still needs zf (37fbc5b; CRT strrchr 0xe73a00 is repne scasb, std).
Compares ecx, esi, edi, zf and cf-free state on random buffers, both directions. Run from the repo root:
  python3 tools/recomp/test_rep_unicorn.py"""
import ctypes, os, random, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, HERE)
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32
from unicorn.x86_const import *
import lift

CASES = [('f2ae', 'repne scasb'), ('f3ae', 'repe scasb'), ('f2a6', 'repne cmpsb'), ('f3a6', 'repe cmpsb'),
         ('f2af', 'repne scasd'), ('f366a7', 'repe cmpsw')]
md = Cs(CS_ARCH_X86, CS_MODE_32); md.detail = True
BUF = 0x10000
fail = total = 0
for hexb, name in CASES:
    blob = bytes.fromhex(hexb); i = next(md.disasm(blob, 0x1000))
    l = lift.Lifter.__new__(lift.Lifter); l.i = i; l.out = []; l._live_flags = frozenset()
    op0 = i.opcode[0]; pre = 'repne' if i.prefix[0] == 0xf2 else 'repe'
    kind = lift.STRING_OPS[op0]; n = 1 if op0 & 1 == 0 else (2 if i.prefix[2] == 0x66 else 4)
    l.string(i, pre, kind, n); body = ' '.join(l.out)
    src = f'''#include <stdint.h>
#include <string.h>
typedef struct Ctx {{ uint8_t *mem; }} Ctx;
#define CHK(a,n,at) ((void)0)
static uint32_t ld(Ctx *c, uint32_t a, int n) {{ uint32_t v = 0; memcpy(&v, c->mem + a, n); return v; }}
static void st(Ctx *c, uint32_t a, uint32_t v, int n) {{ memcpy(c->mem + a, &v, n); }}
void run(uint8_t *m, uint32_t *r) {{ Ctx c0, *c = &c0; c->mem = m; uint32_t eax = r[0], ecx = r[1], esi = r[6], edi = r[7], t1 = 0, t2 = 0, res = 0;
  int zf = 0, cf = 0, sf = 0, of = 0, pf = 0, af = 0, df = (int)r[8]; (void)t1; (void)t2; (void)res; (void)cf; (void)sf; (void)of; (void)pf; (void)af;
  {body}
  r[1] = ecx; r[6] = esi; r[7] = edi; r[9] = (uint32_t)zf; }}'''
    d = tempfile.mkdtemp(); open(d + '/t.c', 'w').write(src)
    subprocess.run(['clang', '-O1', '-shared', '-fPIC', '-w', d + '/t.c', '-o', d + '/t.so'], check=True)
    lib = ctypes.CDLL(d + '/t.so')
    rnd = random.Random(hexb)
    for case in range(300):
        mem = bytearray(rnd.choice([b'\0', b'a', b'ab']) * 0) + bytearray(rnd.randrange(3) for _ in range(0x2000))
        df = case & 1; cnt = rnd.choice([0, 1, 2, 5, 17, 64, 300])
        eax = rnd.randrange(3) * 0x01010101 if rnd.random() < .5 else rnd.getrandbits(32)
        esi, edi = BUF + 0x800 + rnd.randrange(0x400), BUF + 0x800 + rnd.randrange(0x400)
        u = Uc(UC_ARCH_X86, UC_MODE_32); u.mem_map(0x1000, 0x1000); u.mem_write(0x1000, blob)
        u.mem_map(BUF, 0x2000); u.mem_write(BUF, bytes(mem))
        for reg, v in ((UC_X86_REG_EAX, eax), (UC_X86_REG_ECX, cnt), (UC_X86_REG_ESI, esi), (UC_X86_REG_EDI, edi)): u.reg_write(reg, v)
        u.reg_write(UC_X86_REG_EFLAGS, 0x2 | (df << 10) | 0x40 * rnd.randrange(2))
        u.emu_start(0x1000, 0x1000 + len(blob))
        exp = (u.reg_read(UC_X86_REG_ECX), u.reg_read(UC_X86_REG_ESI), u.reg_read(UC_X86_REG_EDI))
        ezf = (u.reg_read(UC_X86_REG_EFLAGS) >> 6) & 1
        hm = (ctypes.c_uint8 * (BUF + 0x2000))(); ctypes.memmove(ctypes.addressof(hm) + BUF, bytes(mem), 0x2000)
        r = (ctypes.c_uint32 * 10)(eax, cnt, 0, 0, 0, 0, esi, edi, df, 0); lib.run(hm, r)
        got = (r[1], r[6], r[7]); total += 1
        if got != exp or (cnt and r[9] != ezf):
            fail += 1
            if fail < 6: print(f'  MISMATCH {name} df={df} ecx={cnt}: lifted ecx/esi/edi/zf {[hex(x) for x in got]}/{r[9]} unicorn {[hex(x) for x in exp]}/{ezf}')
    print(f'{name}: body {len(body)} chars, zf computed: {"zf=" in body}')
print(f'{fail} FAIL of {total}'); sys.exit(1 if fail else 0)
