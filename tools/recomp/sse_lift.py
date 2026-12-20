"""Emission hooks for the x86-32 SSE/SSE2 and CMOV instruction families.

The embedding Lifter supplies `out`, `i`, `ea`, and its ordinary integer read/write helpers.
Generated functions need `#include "sse_rt.h"` and `Xmm128 xmm[8]` locals; persistent XMM
state is intentionally owned by the eventual Ctx integration, not hidden in this module.

Packed SSE/SSE2 is written as Clang vector expressions on Xmm128's vector views (host/rt.h): one WebAssembly SIMD128
instruction per x86 instruction under -msimd128, the same C natively for the Unicorn tests. Lane moves (movss, movlps,
movhps, ...) stay scalar: XMM lives in Ctx memory, where a 64-bit store is cheaper than load + shuffle + store.
"""
from capstone import x86
import os

# lift.py NAN_TRACE twin: arithmetic SSE results with a NaN lane born from non-NaN lanes are recorded (host/main.c).
NAN_TRACE = os.environ.get('X2W_NAN_TRACE') == '1'
ARITH = ('add', 'sub', 'mul', 'div', 'min', 'max', 'sqrt', 'rcp', 'rsqrt')

def _birth(m, a, b):
    if not NAN_TRACE or not m.startswith(ARITH) or m[-2:] not in ('ps', 'pd', 'ss', 'sd'):
        return ''
    return f" rn_sse_birth(c,&{a},&{b},&r,{1 if m[-1] == 'd' else 0});"

CONDS = {"o":"of", "no":"!of", "b":"cf", "ae":"!cf", "e":"zf", "z":"zf", "ne":"!zf", "nz":"!zf", "be":"(cf||zf)", "a":"(!cf&&!zf)", "s":"sf", "ns":"!sf", "p":"pf", "np":"!pf", "l":"(sf!=of)", "ge":"(sf==of)", "le":"(zf||sf!=of)", "g":"(!zf&&sf==of)"}

def _x(l, op):
    if op.type == x86.X86_OP_REG:
        n=l.i.reg_name(op.reg)
        if n.startswith('xmm'): return f"xmm[{int(n[3:])}]"
        raise ValueError(n)
    if op.type == x86.X86_OP_MEM:
        l.out.append(f"ea={l.ea(op.mem)}; CHK(ea,{op.size},{l.at()});")
        return "ld128(c,ea)" if op.size == 16 else ("sse_ld64(c,ea)" if op.size == 8 else "sse_ld32(c,ea)")
    raise ValueError("SSE operand")
def _put(l,op,v):
    if op.type == x86.X86_OP_REG: return f"xmm[{int(l.i.reg_name(op.reg)[3:])}]={v};"
    elif op.type == x86.X86_OP_MEM:
        return f"ea={l.ea(op.mem)}; CHK(ea,{op.size},{l.at()}); " + (f"st128(c,ea,{v});" if op.size==16 else f"st64(c,ea,{v}.u64[0]);" if op.size==8 else f"st(c,ea,{v}.u32[0],4);")
    else: raise ValueError("SSE destination")

# Two-operand packed ops: r = f(a = destination, b = source), one vector expression each.
# Views: vf/vd float, vb/vw/vu/vq unsigned (wrapping) and vc/vs/vi/vl signed 8/16/32/64-bit lanes.
VEC = {}
for _r, _op in (('add','+'), ('sub','-'), ('mul','*'), ('div','/')):
    VEC[_r+'ps'], VEC[_r+'pd'] = f'r.vf=a.vf{_op}b.vf', f'r.vd=a.vd{_op}b.vd'
for _r in ('min', 'max'):
    VEC[_r+'ps'], VEC[_r+'pd'] = f'r.vf=sse_{_r}ps(a.vf,b.vf)', f'r.vd=sse_{_r}pd(a.vd,b.vd)'
for _r, _e in (('and','a.vq&b.vq'), ('andn','~a.vq&b.vq'), ('or','a.vq|b.vq'), ('xor','a.vq^b.vq')):
    VEC[_r+'ps'] = VEC[_r+'pd'] = VEC['p'+_r] = f'r.vq={_e}'
# cmpXXps/pd predicate on the lanes x, y; true lanes are all ones. neq and the nXX forms are true for NaN, as on x86.
CMP = {'eq':'x==y', 'lt':'x<y', 'le':'x<=y', 'neq':'x!=y', 'nlt':'~(x<y)', 'nle':'~(x<=y)', 'unord':'(x!=x)|(y!=y)',
       'ord':'(x==x)&(y==y)'}
for _p, _e in CMP.items():
    VEC['cmp'+_p+'ps'] = 'r.vi=(rn_v4i)(' + _e.replace('x', 'a.vf').replace('y', 'b.vf') + ')'
    VEC['cmp'+_p+'pd'] = 'r.vl=(rn_v2l)(' + _e.replace('x', 'a.vd').replace('y', 'b.vd') + ')'
for _w, (_u, _s, _t) in {'b':('vb','vc','rn_v16c'), 'w':('vw','vs','rn_v8s'), 'd':('vu','vi','rn_v4i'), 'q':('vq','vl','')}.items():
    VEC['padd'+_w], VEC['psub'+_w] = f'r.{_u}=a.{_u}+b.{_u}', f'r.{_u}=a.{_u}-b.{_u}'
    if _t:
        VEC['pcmpeq'+_w], VEC['pcmpgt'+_w] = f'r.{_s}=({_t})(a.{_s}==b.{_s})', f'r.{_s}=({_t})(a.{_s}>b.{_s})'
for _w, _v in (('sb','vc'), ('sw','vs'), ('usb','vb'), ('usw','vw')):
    VEC['padd'+_w] = f'r.{_v}=__builtin_elementwise_add_sat(a.{_v},b.{_v})'
    VEC['psub'+_w] = f'r.{_v}=__builtin_elementwise_sub_sat(a.{_v},b.{_v})'
VEC.update(pmullw='r.vw=a.vw*b.vw', pmulhw='r.vs=sse_pmulhw(a.vs,b.vs)', pmaddwd='r.vi=sse_pmaddwd(a.vs,b.vs)',
           pmuludq='r.vq=(a.vq&0xffffffffull)*(b.vq&0xffffffffull)', pmaxsw='r.vs=__builtin_elementwise_max(a.vs,b.vs)',
           packsswb='r.vc=sse_packsswb(a.vs,b.vs)', packuswb='r.vb=sse_packuswb(a.vs,b.vs)',
           packssdw='r.vs=sse_packssdw(a.vi,b.vi)')
# Interleaves: __builtin_shufflevector(a, b, ...) with b's lanes numbered after a's.
def _lo_hi(n):
    return [k//2 + (n if k % 2 else 0) for k in range(n)], [n//2 + k//2 + (n if k % 2 else 0) for k in range(n)]
for _m, _v, _n in (('punpck%sbw','vb',16), ('punpck%swd','vw',8), ('punpck%sdq','vu',4), ('punpck%sqdq','vq',2),
                   ('unpck%sps','vf',4), ('unpck%spd','vd',2)):
    for _h, _idx in zip('lh', _lo_hi(_n)):
        VEC[_m % _h] = f"r.{_v}=__builtin_shufflevector(a.{_v},b.{_v},{','.join(map(str, _idx))})"
# Packed shifts: lane view, signed view (arithmetic), lane width.
SHIFTS = {'w':('vw','vs','rn_v8w',16), 'd':('vu','vi','rn_v4u',32), 'q':('vq','vl','rn_v2q',64)}

def emit_cmov(lifter, insn):
    m=insn.mnemonic
    if not m.startswith('cmov') or m[4:] not in CONDS: return False
    ops=insn.operands; v=lifter.read(ops[1],ops[0].size)
    lifter.out.append(f"if ({CONDS[m[4:]]}) {lifter.write(ops[0],v)}")
    return True

def _vec(l, o, expr):
    a,b=_x(l,o[0]),_x(l,o[1])
    l.out.append(f"{{ Xmm128 a={a},b={b},r; {expr};{_birth(l.i.mnemonic, 'a', 'b')} {_put(l,o[0],'r')} }}")
    return True

def _unary(l, o, expr):
    s=_x(l,o[1] if len(o)>1 else o[0])
    l.out.append(f"{{ Xmm128 s={s},r; {expr};{_birth(l.i.mnemonic, 's', 's')} {_put(l,o[0],'r')} }}")
    return True

def emit_sse(l, insn):
    m=insn.mnemonic; o=insn.operands; out=l.out
    if m.startswith('cmov'): return emit_cmov(l,insn)
    if m in VEC: return _vec(l, o, VEC[m])
    if m in ('ldmxcsr','stmxcsr'):

        if m=='ldmxcsr': out.append(f"ea={l.ea(o[0].mem)}; CHK(ea,4,{l.at()}); rn_mxcsr=ld(c,ea,4);")
        else: out.append(f"ea={l.ea(o[0].mem)}; CHK(ea,4,{l.at()}); st(c,ea,rn_mxcsr,4);")
        return True
    if m in ('comiss','ucomiss','comisd','ucomisd'):
        a,b=_x(l,o[0]),_x(l,o[1]); lane='f64' if m.endswith('sd') else 'f32'
        out.append(f"{{ double av={a}.{lane}[0],bv={b}.{lane}[0]; zf=(av==bv)||(av!=av)||(bv!=bv); cf=(av<bv)||(av!=av)||(bv!=bv); pf=(av!=av)||(bv!=bv); of=sf=af=0; }}")
        return True
    if m in ('movhpd','movhps'):
        a,b=o[0],o[1]
        if a.type==x86.X86_OP_MEM: out.append(f"{{ Xmm128 s={_x(l,b)}; ea={l.ea(a.mem)}; CHK(ea,8,{l.at()}); st64(c,ea,s.u64[1]); }}")
        else: out.append(f"{{ Xmm128 t={_x(l,a)},s={_x(l,b)}; t.u64[1]=s.u64[0]; {_put(l,a,'t')} }}")
        return True
    if m=='movlhps':
        out.append(f"{{ Xmm128 t={_x(l,o[0])},s={_x(l,o[1])}; t.u64[1]=s.u64[0]; {_put(l,o[0],'t')} }}")
        return True
    if m in ('movss','movsd','movaps','movups','movapd','movdqa','movdqu','movlps','movlpd','movhlps','movq','movd'):
        a,b=o[0],o[1]
        if m=='movd' and a.type==x86.X86_OP_REG and l.i.reg_name(a.reg).startswith('xmm'):
            out.append(f"{{ Xmm128 t={{0}}; t.u32[0]={l.read(b)}; {_put(l,a,'t')} }}"); return True
        if m=='movd':
            out.append(l.write(a,f"{_x(l,b)}.u32[0]")); return True
        src=_x(l,b)
        if m=='movss' and a.type==x86.X86_OP_REG and b.type==x86.X86_OP_REG: out.append(f"{{ Xmm128 t={_x(l,a)}; t.f32[0]={src}.f32[0]; {_put(l,a,'t')} }}")
        elif m=='movsd' and a.type==x86.X86_OP_REG and b.type==x86.X86_OP_REG: out.append(f"{{ Xmm128 t={_x(l,a)}; t.u64[0]={src}.u64[0]; {_put(l,a,'t')} }}")
        elif m in ('movlps','movlpd') and a.type==x86.X86_OP_REG and b.type==x86.X86_OP_MEM: out.append(f"{{ Xmm128 t={_x(l,a)},s={src}; t.u64[0]=s.u64[0]; {_put(l,a,'t')} }}")
        elif m in ('movlps','movlpd') and a.type==x86.X86_OP_REG: out.append(f"{{ Xmm128 t={_x(l,a)}; t.u64[0]={src}.u64[0]; {_put(l,a,'t')} }}")
        elif m=='movhlps': out.append(f"{{ Xmm128 t={_x(l,a)},s={src}; t.u64[0]=s.u64[1]; {_put(l,a,'t')} }}")
        elif m=='movq' and a.type==x86.X86_OP_REG and l.i.reg_name(a.reg).startswith('xmm'): out.append(f"{{ Xmm128 t={src}; t.u64[1]=0; {_put(l,a,'t')} }}")
        elif m=='movq':
            out.append(f"ea={l.ea(a.mem)}; CHK(ea,8,{l.at()}); st64(c,ea,{src}.u64[0]);")
        else: out.append(_put(l,a,src))
        return True
    if m in ('cvtpd2ps', 'cvtps2pd', 'cvtsd2ss', 'cvtss2sd'):
        dst, src = _x(l,o[0]), _x(l,o[1])
        packed = m.endswith(('ps', 'pd'))
        init = '{0}' if packed else dst
        to, fn, fr = ('u32','sse_narrow','u64') if m.endswith(('ps','ss')) else ('u64','sse_widen','u32')
        out.append(f"{{ Xmm128 s={src},r={init}; for(int k=0;k<{2 if packed else 1};k++) "
                   f"r.{to}[k]={fn}(s.{fr}[k]); {dst}=r; }}")
        return True
    if m[:-1] in ('psll','psrl','psra') and m[-1] in SHIFTS:
        u, s, t, w = SHIFTS[m[-1]]
        v = s if m.startswith('psra') else u
        op = '<<' if m.startswith('psll') else '>>'
        dst = _x(l,o[0])
        if o[1].type == x86.X86_OP_IMM:
            n = o[1].imm & 255
            if m.startswith('psra'): expr = f'a.{v}=a.{v}>>{min(n, w-1)}'
            else: expr = f'a.{v}=a.{v}{op}{n}' if n < w else f'a.{v}=({t}){{0}}'
            out.append(f"{{ Xmm128 a={dst}; {expr}; {dst}=a; }}")
        else:
            # The count is the source's whole low quadword: past the lane width, zeros (psra: copies of the sign).
            cnt = _x(l,o[1])+'.u64[0]'
            if m.startswith('psra'): expr = f'a.{v}=a.{v}>>(int)(n>{w-1}?{w-1}:n)'
            else: expr = f'a.{v}=n>{w-1}?({t}){{0}}:a.{v}{op}(int)n'
            out.append(f"{{ Xmm128 a={dst}; uint64_t n={cnt}; {expr}; {dst}=a; }}")
        return True
    if m in ('pslldq','psrldq'):
        n = o[1].imm & 255
        idx = [(k-n if k >= n else 16) if m=='pslldq' else (k+n if k+n < 16 else 16) for k in range(16)]
        _unary(l, [o[0], o[0]], f"r.vb=__builtin_shufflevector(s.vb,(rn_v16b){{0}},{','.join(map(str, idx))})")
        return True
    if m in ('pshufd','pshuflw','pshufhw'):
        imm = o[2].imm & 255
        sel = [(imm >> (2*k)) & 3 for k in range(4)]
        v, idx = ('vu', sel) if m=='pshufd' else ('vw', sel + [4,5,6,7]) if m=='pshuflw' else ('vw', [0,1,2,3] + [4+k for k in sel])
        return _unary(l, o, f"r.{v}=__builtin_shufflevector(s.{v},s.{v},{','.join(map(str, idx))})")
    if m=='shufps':
        imm = o[2].imm & 255
        return _vec(l, o, f"r.vf=__builtin_shufflevector(a.vf,b.vf,{imm&3},{(imm>>2)&3},{4+((imm>>4)&3)},{4+((imm>>6)&3)})")
    if m=='shufpd':
        imm = o[2].imm & 3
        return _vec(l, o, f"r.vd=__builtin_shufflevector(a.vd,b.vd,{imm&1},{2+(imm>>1)})")
    if m=='cvttps2dq': return _unary(l, o, "r.vi=sse_cvttps2dq(s.vf)")
    if m in ('pextrw','pinsrw'):
        k = o[2].imm & 7
        if m == 'pextrw':
            src = _x(l,o[1])
            l.mem_dst(o[0])
            out.append(l.write(o[0], f"({src}.u32[{k//2}]>>{16*(k%2)})&0xffffu"))
        else:
            dst = _x(l,o[0])
            out.append(f"{{ uint16_t w=(uint16_t)({l.read(o[1])}); memcpy({dst}.u8+{2*k},&w,2); }}")
        return True
    if m in ('pmovmskb','movmskpd','movmskps'):
        out.append(l.write(o[0], f"sse_{m}({_x(l,o[1])})"))
        return True
    binary={"add":"0","sub":"1","mul":"2","div":"3","min":"4","max":"5"}
    for root,op in binary.items():
        for suffix in ('ss','sd'):
            if m==root+suffix:
                a,b=_x(l,o[0]),_x(l,o[1]); lane='f64' if suffix=='sd' else 'f32'
                out.append(f"{{ Xmm128 a={a},b={b}; Xmm128 r=a;")
                expr={"0":"a.f32[0]+b.f32[0]","1":"a.f32[0]-b.f32[0]","2":"a.f32[0]*b.f32[0]","3":"a.f32[0]/b.f32[0]","4":"(a.f32[0]<b.f32[0]?a.f32[0]:b.f32[0])","5":"(a.f32[0]>b.f32[0]?a.f32[0]:b.f32[0])"}[op] if lane=='f32' else {"0":"a.f64[0]+b.f64[0]","1":"a.f64[0]-b.f64[0]","2":"a.f64[0]*b.f64[0]","3":"a.f64[0]/b.f64[0]","4":"(a.f64[0]<b.f64[0]?a.f64[0]:b.f64[0])","5":"(a.f64[0]>b.f64[0]?a.f64[0]:b.f64[0])"}[op]
                out.append(f"r.{lane}[0]={expr};{_birth(m, 'a', 'b')}")
                out.append(f"{_put(l,o[0],'r')} }}"); return True
    # sqrt/rcp/rsqrt. rcp and rsqrt are the exact 1/x and 1/sqrt(x) in float, as Unicorn (QEMU) computes them; the
    # 12-bit hardware approximations differ by CPU vendor. The scalar forms keep the destination's upper lanes.
    if m in ('sqrtps','rcpps','rsqrtps','sqrtpd'):
        v = 'vd' if m.endswith('pd') else 'vf'
        e = {'sqrt':f'__builtin_elementwise_sqrt(s.{v})', 'rcp':'1.0f/s.vf', 'rsqrt':'1.0f/__builtin_elementwise_sqrt(s.vf)'}[m[:-2]]
        return _unary(l, o, f"r.{v}={e}")
    if m in ('sqrtss','rcpss','rsqrtss','sqrtsd'):
        lane = 'f64' if m.endswith('sd') else 'f32'
        e = {'sqrtss':'sqrtf(s.f32[0])', 'sqrtsd':'sqrt(s.f64[0])', 'rcpss':'1.0f/s.f32[0]', 'rsqrtss':'1.0f/sqrtf(s.f32[0])'}[m]
        s=_x(l,o[1]); d=_x(l,o[0])
        out.append(f"{{ Xmm128 s={s},r={d}; r.{lane}[0]={e};{_birth(m, 's', 's')} {_put(l,o[0],'r')} }}")
        return True
    # cmpXXss/sd: lane 0 only, the upper lanes stay.
    if m.startswith('cmp') and m[-2:] in ('ss','sd') and m[3:-2] in CMP:
        lane, u, ones = ('f64','u64','~0ull') if m.endswith('sd') else ('f32','u32','~0u')
        q = CMP[m[3:-2]].replace('~','!').replace('x', f'a.{lane}[0]').replace('y', f'b.{lane}[0]').replace('|','||').replace('&','&&')
        out.append(f"{{ Xmm128 a={_x(l,o[0])},b={_x(l,o[1])}; int q={q}; a.{u}[0]=q?{ones}:0; {_put(l,o[0],'a')} }}")
        return True
    if m in ('cvtsi2ss','cvtsi2sd','cvttss2si','cvttsd2si','cvtsd2si','cvtss2si','cvtdq2ps','cvtdq2pd','cvtpi2ps','cvttps2pi'):
        a,b=o[0],o[1]
        if m.startswith('cvtsi2'):
            lane='f32' if m.endswith('ss') else 'f64'; out.append(f"{{ Xmm128 t={_x(l,a)}; t.{lane}[0]=({lane=='f32' and 'float' or 'double'})(int32_t)({l.read(b)}); {_put(l,a,'t')} }}")
        elif m in ('cvtsd2si','cvtss2si','cvttsd2si','cvttss2si') and a.type==x86.X86_OP_REG and not l.i.reg_name(a.reg).startswith('xmm'):
            # Rounds by MXCSR.RC (cvts{d,s}2si) or truncates (cvtts{d,s}2si); NaN/OOR -> 0x80000000 (host/sse_rt.h).
            lane='f64' if 'sd' in m else 'f32'
            out.append(l.write(a,f'(uint32_t)sse_{m}('+_x(l,b)+f'.{lane}[0])'))
        elif m=='cvtpi2ps':
            if b.type==x86.X86_OP_REG:
                mm=int(l.i.reg_name(b.reg)[2:]); src64=f"c->mm[{mm}]"
            else:
                src64=f"ld64(c,{l.ea(b.mem)})"
            out.append(f"{{ Xmm128 t={_x(l,a)}; uint64_t _m={src64}; t.f32[0]=(float)(int32_t)(uint32_t)_m; t.f32[1]=(float)(int32_t)(uint32_t)(_m>>32); {_put(l,a,'t')} }}")
        elif m=='cvttps2pi':
            # Two truncated int32 in an MMX register (an x87->MMX transition); out of range or NaN gives the integer
            # indefinite 0x80000000, as on x86. FMOD's mixer (mafia2.exe 0x007aef67) converts its float samples this way.
            mm=int(l.i.reg_name(a.reg)[2:]); src=_x(l,b)
            t=lambda k: f"({{ float _f={src}.f32[{k}]; (_f>=-2147483648.0f&&_f<2147483648.0f)?(uint32_t)(int32_t)_f:0x80000000u; }})"
            out.append(f"mmx_enter(c); c->mm[{mm}]=(uint64_t){t(0)}|((uint64_t){t(1)}<<32);")
        elif m=='cvtdq2ps': _unary(l, o, "r.vf=__builtin_convertvector(s.vi,rn_v4f)")
        elif m=='cvtdq2pd': _unary(l, o, "r.vd=__builtin_convertvector(__builtin_shufflevector(s.vi,s.vi,0,1),rn_v2d)")
        return True
    return False
