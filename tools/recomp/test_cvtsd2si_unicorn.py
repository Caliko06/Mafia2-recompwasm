#!/usr/bin/env python3
"""cvtsd2si edx, xmm1 (f2 0f 2d d1): the lifted body (sse_lift.py + host/sse_rt.h) against Unicorn, under all four MXCSR
rounding modes, ties, int32 edges, NaN and inf. Run from the repo root (needs capstone, unicorn, clang):
  python3 tools/recomp/test_cvtsd2si_unicorn.py
The MSVC CRT SSE2 sin/cos (mafia2.exe 0xe84fe9, 0xe87599) index their k*pi/32 table with this rounding."""
import ctypes, os, subprocess, tempfile, sys, struct, math
HERE=os.path.dirname(os.path.abspath(__file__)); HOST=os.path.join(HERE,'..','..','host')
sys.path.insert(0, HERE)
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from sse_lift import emit_sse
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32
from unicorn.x86_const import *
class L:
    def __init__(s,i): s.i=i; s.out=[]
    def at(s): return '0x1000'
    def ea(s,m): return '0x2000'
    def read(s,o,size=None): return s.i.reg_name(o.reg)
    def write(s,o,v): return f'{s.i.reg_name(o.reg)}=(uint32_t)({v});'
blob=bytes.fromhex('f20f2dd1'); md=Cs(CS_ARCH_X86,CS_MODE_32); md.detail=True; i=next(md.disasm(blob,0x1000)); l=L(i)
assert emit_sse(l,i); body=' '.join(l.out); print('body:',body)
src=f'''#include <stdint.h>
#include <string.h>
#include <math.h>
#include "{os.path.abspath(HOST)}/rt.h"
_Thread_local uint32_t rn_mxcsr = 0x1f80u;
#include "{os.path.abspath(HOST)}/sse_rt.h"
uint32_t run(double v, uint32_t mx){{ Ctx c0,*c=&c0; (void)c; Xmm128 xmm[8]={{{{0}}}}; xmm[1].f64[0]=v; uint32_t edx=0; rn_mxcsr=mx; {body} return edx; }}'''
d=tempfile.mkdtemp(); open(d+'/t.c','w').write(src)
subprocess.run(['clang','-O2','-shared','-fPIC','-w',d+'/t.c','-o',d+'/t.so'],check=True)
lib=ctypes.CDLL(d+'/t.so'); lib.run.argtypes=[ctypes.c_double,ctypes.c_uint32]; lib.run.restype=ctypes.c_uint32
vals=[0.0,0.4,0.5,0.6,1.5,2.5,2.7,-0.5,-1.5,-2.7,10.185916357881302*0.15,10.185916357881302*-3.0,2147483647.4,2147483647.6,-2147483648.4,-2147483648.6,1e10,float('nan'),float('inf')]
fail=0
for mx in (0x1f80,0x3f80,0x5f80,0x7f80):
  for v in vals:
    u=Uc(UC_ARCH_X86,UC_MODE_32); u.mem_map(0x1000,0x1000); u.mem_write(0x1000,blob)
    u.reg_write(UC_X86_REG_XMM1,struct.unpack('<Q',struct.pack('<d',v))[0]); u.reg_write(UC_X86_REG_MXCSR,mx)
    u.emu_start(0x1000,0x1004,count=1); e=u.reg_read(UC_X86_REG_EDX); a=lib.run(v,mx)
    if a!=e: fail+=1; print(f'  MISMATCH mxcsr {mx:#x} v {v!r}: lifted {a:#010x} unicorn {e:#010x}')
print(f'{fail} FAIL of {4*len(vals)}'); sys.exit(1 if fail else 0)
