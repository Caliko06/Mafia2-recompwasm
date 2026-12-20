#!/usr/bin/env python3
"""Differential tests for the DLL lifter. Run with Python + capstone, pefile and unicorn."""
import ctypes
from pathlib import Path
import random
import struct
import sys
import subprocess
import tempfile

from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32
from unicorn.x86_const import *

from lift import Lifter

CODE, DATA, STACK = 0x10000, 0x12000, 0x17000
SIMD_CODE = 0x100000
SAVE, RESTORE = 'dd7108', 'dd6108'


def cpu():
    u = Uc(UC_ARCH_X86, UC_MODE_32)
    u.mem_map(CODE, 0x10000)
    # Enter ring 3 via IRET so SS and CS have the Windows user selectors.
    u.mem_write(0x18000, struct.pack('<8Q', 0, 0xcf9b000000ffff, 0xcf93000000ffff,
                                    0xcffb000000ffff, 0xcff3000000ffff, 0, 0, 0xcff3000000ffff))
    u.reg_write(UC_X86_REG_GDTR, (0, 0x18000, 0x3f, 0))
    u.reg_write(UC_X86_REG_CS, 8)
    u.reg_write(UC_X86_REG_SS, 16)
    u.reg_write(UC_X86_REG_ESP, STACK-20)
    u.mem_write(STACK-20, struct.pack('<5I', CODE+1, 0x1b, 2, STACK, 0x23))
    u.mem_write(CODE, b'\xcf')
    u.emu_start(CODE, CODE+1)
    u.reg_write(UC_X86_REG_DS, 0x23)
    u.reg_write(UC_X86_REG_ES, 0x23)
    u.reg_write(UC_X86_REG_FS, 0x3b)
    return u


def forms():
    # Register, aliased register and memory sources. ECX always points to DATA.
    for op in ('660f5a', '0f5a', 'f20f5a', 'f30f5a', '660ff3', '660fd3',
               '660fef', '660f76', '660ffa', '660ffb', '660fee', '660ffd', '660ffe'):
        for modrm in ('c1', 'c0', '01'):
            yield op + modrm
    for op in ('660f73f0', '660f73d0'):
        for count in (0, 1, 63, 64, 255):
            yield op + f'{count:02x}'
    for imm in ('00', '03', '1b', 'ff'):
        for op in ('660fc5c1', '660f3a1509', '660fc4c0', '660fc401', '660f70c0', '660f70c1', '660f7001'):
            yield op + imm
    yield from ('660fd7c1', '660f50c1', '0e', '16', '6616', '8cd8', '668cd8')
    for k in range(6):
        yield f'8c{1+8*k:02x}'
    yield from (RESTORE, SAVE)
    # SSE2 integer forms on XMM (Galaxy.dll is /arch:SSE2).
    for op in ('660fd4', '660fdb', '660fdf', '660feb', '660fd1', '660fd2', '660fe1', '660fe2', '660ff1', '660ff2',
               '660f6c', '660f6d', '660f60', '660f61', '660f62', '660f68', '660f69', '660f6a', '660f63', '660f67',
               '660f6b', '660f64', '660f65', '660f66', '660f74', '660f75', '660ff4', '660ff5', '660fe5', '660fd5',
               '660ff8', '660ff9', '660ffc', '660fe8', '660fe9', '660fec', '660fed', '660fd8', '660fd9', '660fdc',
               '660fdd', 'f30f6f', 'f30f5b'):
        for modrm in ('c1', 'c0', '01'):
            yield op + modrm
    yield from ('f30f7f01', '660f1601', '660f1701', '0f16c1', '660fc2c105', '660fc20105')
    for op in ('660f73d9', '660f73f9', '660f72d1', '660f72f1', '660f72e1', '660f71d1', '660f71f1', '660f71e1'):
        for count in (0, 1, 4, 15, 16, 31, 33, 255):
            yield op + f'{count:02x}'
    for imm in ('00', '1b', 'e4', 'ff'):
        for op in ('f20f70c1', 'f30f70c1', 'f20f7001'):
            yield op + imm
    # cmpxchg: 32/16/8-bit memory (ECX -> DATA, unequal to EAX) and register forms, the equal one included (eax, eax).
    yield from ('f00fb111', '66f00fb111', 'f00fb011', '0fb1c8', '0fb1c0', '0fb0e1')


def simd_forms():
    """Packed SSE that sse_lift.py lowers to SIMD128 vector ops, exact on every host: logic, min/max (a NaN or +-0
    gives the source), interleaves, int<->float conversion, all eight compare predicates, shuffles, sign masks."""
    for op in ('0f54', '0f55', '0f56', '0f57', '660f54', '660f55', '660f56', '660f57',
               '0f5d', '0f5f', '660f5d', '660f5f', 'f30f5d', 'f30f5f', 'f20f5d', 'f20f5f',
               '0f14', '0f15', '660f14', '660f15', '0f5b', 'f30fe6'):
        for modrm in ('c1', 'c0', '01'):
            yield op + modrm
    for op in ('0fc2', '660fc2', 'f30fc2', 'f20fc2'):
        for modrm in ('c1', '01'):
            for imm in range(8):
                yield f'{op}{modrm}{imm:02x}'
    for modrm in ('c1', 'c0', '01'):
        for imm in ('00', '1b', '4e', 'b1', 'e4', 'ff'):
            yield '0fc6' + modrm + imm
        for imm in ('00', '01', '02', '03'):
            yield '660fc6' + modrm + imm
    yield '0f50c1'


# IEEE arithmetic: add/sub/mul/div/sqrt/rcp/rsqrt, packed and scalar (the scalar ones keep the upper lanes).
IEEE = ('0f58', '0f5c', '0f59', '0f5e', '660f58', '660f5c', '660f59', '660f5e', '0f51', '660f51', '0f52', '0f53',
        'f30f51', 'f20f51', 'f30f52', 'f30f53', 'f30f58', 'f20f5e')


def ieee_forms():
    for op in IEEE:
        for modrm in ('c1', 'c0', '01'):
            yield op + modrm


def fuzz():
    """Finite, zero, subnormal and huge lanes, fixed seed."""
    r = random.Random(0x5e5)
    for _ in range(24):
        yield struct.pack('<4f', *(r.choice((r.uniform(-4, 4), r.uniform(-1e30, 1e30), r.uniform(0, 1e-38), 0.0, -0.0,
                                             r.uniform(1e-3, 1e3))) for _ in range(4)))
    for _ in range(8):
        yield struct.pack('<2d', r.uniform(-1e300, 1e300), r.uniform(-1, 1))


def is_nan(lane):
    if len(lane) == 4:
        v = int.from_bytes(lane, 'little')
        return (v >> 23) & 0xff == 0xff and v & 0x7fffff
    v = int.from_bytes(lane, 'little')
    return (v >> 52) & 0x7ff == 0x7ff and v & ((1 << 52) - 1)


def compile_cases(directory, cases, wasm=False):
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    lifter = Lifter.__new__(Lifter)  # emit one instruction without decoding a PE
    source = ['''#include "rt.h"
_Thread_local uint32_t rn_mxcsr = 0x1f80u;
static uint8_t memory[0x20000];
static Ctx ctx = {.mem=memory,.memsz=sizeof(memory)};
uint8_t *run(int id, unsigned mxcsr, const void *a, const void *b, const void *data) {
    Ctx *c=&ctx;
    Xmm128 *xmm=c->xmm;
    uint32_t eax=0xaabb8001u, ecx=0x12000, edx=0x5a5a5a5au, esp=0x17000, t1, t2=0, res=0, ea;
    int cf=0, zf=0, sf=0, of=0, pf=0, af=0; (void)t2; (void)res; (void)cf; (void)zf; (void)sf; (void)of; (void)pf; (void)af; (void)edx;
    rn_mxcsr=mxcsr;
    memcpy(xmm,a,16); memcpy(xmm+1,b,16);
    memcpy(memory+ecx,data,128);
    memset(memory+esp-8,0xa5,8);
    switch(id) {''']
    for k, hx in enumerate(cases):
        insn, = md.disasm(bytes.fromhex(hx), CODE)
        lifter.out = []
        lifter.emit(insn)
        source.append(f"case {k}: {{ {' '.join(lifter.out)} }} break;")
    source.append('''}
    memcpy(memory,xmm,32);
    uint32_t regs[]={eax,esp,c->fcw,fstsw(c),c->ftag};
    memcpy(memory+32,regs,sizeof(regs));
    for(int k=0;k<8;k++) st80(c,64+10*k,*fr(c,k));
    return memory;
trap: return NULL;
}''')
    source.append(WASM_MAIN)
    path = Path(directory) / 'dll.c'
    path.write_text('\n'.join(source))
    if wasm:
        js = path.with_suffix('.js')
        subprocess.run(['emcc', '-Ihost', '-O2', '-msimd128', '-Werror', '-sNODERAWFS=1', '-sEXIT_RUNTIME=1', path,
                        '-o', js], check=True)
        return wasm_backend(js)
    so = path.with_suffix('.so')
    subprocess.run(['clang', '-Ihost', '-O2', '-shared', '-fPIC', '-Werror', path, '-o', so], check=True)
    run = ctypes.CDLL(str(so)).run
    run.argtypes = [ctypes.c_int, ctypes.c_uint32] + [ctypes.c_void_p]*3
    run.restype = ctypes.c_void_p

    def native(calls):
        snaps = []
        for k, csr, a, b, data in calls:
            ptr = run(k, csr, a, b, data)
            snaps.append(ptr and b''.join(ctypes.string_at(ptr+o, n) for o, n in REGIONS))
        return snaps
    return native


# What a run leaves for comparison: XMM0-1, registers and the x87 image; DATA; the stack below ESP.
REGIONS = ((0, 144), (DATA, 128), (STACK-8, 8))
# --wasm: the same cases built with emcc -msimd128 and run under Node, records in and out through files.
WASM_MAIN = """#ifdef __EMSCRIPTEN__
#include <stdio.h>
int main(int argc, char **argv) {
    FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[2], "wb");
    struct { int32_t id; uint32_t csr; uint8_t a[16], b[16], data[128]; } q;
    while (fread(&q, sizeof q, 1, in) == 1) {
        uint8_t *m = run(q.id, q.csr, q.a, q.b, q.data), ok = m != NULL;
        fwrite(&ok, 1, 1, out);
        if (ok) { fwrite(m, 1, 144, out); fwrite(m + 0x12000, 1, 128, out); fwrite(m + 0x17000 - 8, 1, 8, out); }
        else { static uint8_t z[280]; fwrite(z, 1, 280, out); }
    }
    fclose(out);
    return 0;
}
#endif"""


def wasm_backend(js):
    def go(calls):
        d = js.parent
        with open(d / 'in.bin', 'wb') as f:
            for k, csr, a, b, data in calls:
                f.write(struct.pack('<iI', k, csr) + a + b + data)
        subprocess.run(['node', js, d / 'in.bin', d / 'out.bin'], check=True)
        raw = (d / 'out.bin').read_bytes()
        assert len(raw) == 281 * len(calls)
        return [raw[281*i+1:281*(i+1)] if raw[281*i] else None for i in range(len(calls))]
    return go


def region(snap, offset, n):
    at = 0
    for o, size in REGIONS:
        if o <= offset and offset + n <= o + size:
            return snap[at + offset - o:at + offset - o + n]
        at += size
    raise KeyError(offset)


def vectors():
    for count in (0, 1, 63, 64, 255, 1 << 32, (1 << 64)-1):
        yield struct.pack('<QQ', count, 0xffff800000017fff)
    yield struct.pack('<4I', 0x7fc01234, 0xff800001, 0x80000000, 1)
    yield struct.pack('<4I', 0x7f800000, 0xff800000, 0, 0)
    yield struct.pack('<4I', 1, 0x807fffff, 0x7fffffff, 0xffffffff)
    yield struct.pack('<QQ', 0xfff8123456789abc, 0x7ff0000000000001)
    for v in (0., float('inf'), 1+2**-24, 2**-149, 2**-150, 2**128, 2**-1074):
        yield struct.pack('<dd', v, -v)


def x87_image():
    # TOP=5. Physical tags include empty, zero, special and valid.
    regs = [(1 << 63, 0x3fff), (0, 0x8000), (1 << 63, 0x7fff),
            (3 << 62, 0xc001), (3 << 62, 0x7fff)] + [(0, 0)] * 3
    tags = sum(t << (2*k) for k, t in enumerate((0, 2, 3, 3, 3, 0, 1, 2)))
    return (b'\xa5'*8 + struct.pack('<7I', 0xb7f, 0x6d00, tags, 0, 0, 0, 0)
            + b''.join(struct.pack('<QH', *pair) for pair in regs) + b'\xa5'*12)


def check(backend, cases, n_base, ieee_from):
    """Unicorn runs every case first; the lifted build (native .so or wasm) then runs them all in one batch.
    cases[:n_base] are the original forms() (the 6,205-comparison baseline); from ieee_from on, IEEE arithmetic."""
    u = cpu()
    u.mem_map(SIMD_CODE, 0x10000)
    jobs = []
    for k, hx in enumerate(cases):
        pc = CODE + 16*(k+1) if k < n_base else SIMD_CODE + 16*k   # the baseline's code ends below DATA
        blob = bytes.fromhex('0fae1500300100' + hx)  # load MXCSR via LDMXCSR
        u.mem_write(pc, blob)
        modes = [0x1f80]
        if '0f5a' in hx:
            modes += [0x3f80, 0x5f80, 0x7f80, 0x1fc0]
        sources = list(vectors()) if hx.startswith(('66','0f','f2','f3')) else [bytes(16)]
        if k >= n_base:
            sources += list(fuzz())
        for csr in modes:
            for b in sources:
                a = bytes.fromhex('ffffffff0080ff7f01000200ff00ff80')
                data = x87_image() if hx == RESTORE else b + b'\xa5'*112
                u.mem_write(DATA, data)
                u.mem_write(0x13000, struct.pack('<I', csr))
                u.mem_write(STACK-8, b'\xa5'*8)
                for reg, val in ((UC_X86_REG_EAX, 0xaabb8001), (UC_X86_REG_ECX, DATA), (UC_X86_REG_EDX, 0x5a5a5a5a),
                                 (UC_X86_REG_ESP, STACK),
                                 (UC_X86_REG_XMM0, int.from_bytes(a, 'little')),
                                 (UC_X86_REG_XMM1, int.from_bytes(b, 'little'))):
                    u.reg_write(reg, val)
                u.emu_start(pc, pc+len(blob), count=2)
                expect = [(0, b''.join(u.reg_read(r).to_bytes(16, 'little') for r in (UC_X86_REG_XMM0, UC_X86_REG_XMM1))),
                          (32, struct.pack('<II', u.reg_read(UC_X86_REG_EAX), u.reg_read(UC_X86_REG_ESP))),
                          (DATA, bytes(u.mem_read(DATA, 128))),
                          (STACK-8, bytes(u.mem_read(STACK-8, 8)))]
                if hx in (RESTORE, SAVE):
                    tags = u.reg_read(UC_X86_REG_FPTAG)
                    used = sum(1 << j for j in range(8) if (tags >> (2*j)) & 3 != 3)
                    expect.append((40, struct.pack('<III', u.reg_read(UC_X86_REG_FPCW), u.reg_read(UC_X86_REG_FPSW), used)))
                    if hx == RESTORE:
                        expect.append((64, data[36:116]))
                jobs.append((k, hx, csr, a, b, data, expect))
    # Unicorn 2.1.4 keeps the exact subnormal here even with FTZ enabled.
    # Cross-checked separately with x86-64 CVTPD2PS under Rosetta.
    ftz = (cases.index('660f5ac1'), 0x9f80, bytes(16), struct.pack('<dd', 2**-149, -2**-149), bytes(128))
    snaps = backend([(k, csr, a, b, data) for k, hx, csr, a, b, data, _ in jobs] + [ftz])
    assert snaps[-1] and region(snaps[-1], 0, 16) == struct.pack('<4I', 0, 0x80000000, 0, 0), 'FTZ regression'
    total = [0, 0, 0]
    nan_lanes = 0
    for (k, hx, csr, a, b, data, expect), snap in zip(jobs, snaps):
        assert snap, hx
        for offset, expected in expect:
            actual = region(snap, offset, len(expected))
            if actual != expected and k >= ieee_from and offset == 0:
                # IEEE arithmetic producing a NaN: ARM hosts (V8 on Apple silicon, and this native test) return the
                # default NaN 0x7fc00000 where x86 returns 0xffc00000, and prefer a signalling NaN source over a quiet
                # first operand. Same for the old scalar lowering; only NaN-vs-NaN lanes are let through, counted.
                w = 8 if ('660f' in hx or hx.startswith('f20f')) else 4
                bad = [i for i in range(0, 16, w) if actual[i:i+w] != expected[i:i+w]]
                if all(is_nan(actual[i:i+w]) and is_nan(expected[i:i+w]) for i in bad) and actual[16:] == expected[16:]:
                    nan_lanes += len(bad)
                    continue
            if actual != expected:
                raise AssertionError(f'{hx} csr={csr:x} src={b.hex()} offset={offset:x}: '
                                     f'{actual.hex()} != Unicorn {expected.hex()}')
        total[0 if k < n_base else 1 if k < ieee_from else 2] += 1
    print(f'{n_base} encodings, {total[0]} Unicorn comparisons + FTZ regression, 0 failures')
    print(f'SIMD128 lowering: {ieee_from - n_base} exact encodings, {total[1]} comparisons, 0 failures; '
          f'{len(cases) - ieee_from} IEEE arithmetic encodings, {total[2]} comparisons, 0 failures '
          f'({nan_lanes} lanes NaN on both sides with a different NaN)')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        base, simd = list(forms()), list(simd_forms())
        cases = base + simd + list(ieee_forms())
        check(compile_cases(directory, cases, wasm='--wasm' in sys.argv), cases, len(base), len(base) + len(simd))
