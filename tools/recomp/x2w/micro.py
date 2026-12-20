"""Assemble independent, fixed-slot x86-32 functions. No game files needed."""
import json
import struct
import subprocess

from elftools.elf.elffile import ELFFile


def probes():
    for a, b in [('al', 'bl'), ('ax', 'bx'), ('eax', 'ebx')]:
        for op in 'add adc sub sbb cmp xor and or test xadd xchg cmpxchg'.split():
            yield f'{op} {a},{b}'
        for op in 'neg not inc dec mul imul'.split():
            yield f'{op} {a}'
        for op in 'rol ror shl shr sar'.split():
            for count in ['0', '1', '7', 'cl']:
                yield f'{op} {a},{count}'
        for op in ['rcl', 'rcr']:
            yield f'{op} {a},1'
    for op in ['cvtss2si eax,xmm0', 'cvtsd2si eax,xmm0', 'cvtps2dq xmm0,xmm1',
               'fld dword ptr [esi]; fistp dword ptr [edi]']:
        for rc in range(4):
            yield f'mov dword ptr [edi+8],{0x1f80 | (rc<<13)}; ldmxcsr [edi+8]; mov word ptr [edi+12],{0x27f | (rc<<10)}; fldcw [edi+12]; {op}'
    for op in 'cbw cwde cwd cdq clc cmc stc sahf lahf nop pause mfence sfence lfence leave'.split():
        yield op if op != 'leave' else 'push ebp; mov ebp,esp; leave'
    for op in 'prefetchnta prefetcht0 prefetcht1 prefetcht2'.split():
        yield op + ' [esi]'
    for op in ['rcl', 'rcr']:
        yield f'{op} eax,0'
    for op in ['bt', 'btc', 'btr', 'bts']:
        yield op + ' eax,ebx'
        yield op + ' dword ptr [edi],ecx'
    for op in ['shld', 'shrd']:
        for n in ['0','1','13','cl']:
            yield f'{op} eax,ebx,{n}'
    for op in 'bsr bsf mov'.split():
        yield op + ' eax,ebx'
    yield from ['lea edx,[esi+eax*4+7]', 'movsx eax,bl', 'movzx eax,bl', 'bswap eax',
                'cdq; idiv ebx', 'xor edx,edx; div ebx', 'imul eax,ebx', 'imul eax,ebx,-33',
                'push eax; push ecx; pop ebx; pop eax', 'ret 12', 'cmpxchg eax,ebx',
                'cmpxchg al,bl', 'cmpxchg ax,bx', 'stc; inc eax; sbb edx,edx',
                'cmp eax,ebx; dec ecx; adc eax,0', 'sahf; lahf',
                'xor ecx,ecx; cmp eax,ebx; repe cmpsb; lahf',
                'xor ecx,ecx; cmp eax,ebx; repne scasb; setne al',
                'xor ecx,ecx; mov edi,-1; rep stosb',
                'xor ecx,ecx; mov esi,-1; rep movsd',
                'mov ecx,3; 1: inc eax; loop 1b', 'jecxz 1f; inc eax; 1: nop',
                'jmp 1f; inc eax; 1: nop', 'call 1f; ret; 1: add eax,1',
                'fld1; fldz; test eax,eax; jz 1f; fxch; 1: fsubp; fstp qword ptr [edi]',
                'mov ecx,3; fldz; 1: fld1; faddp; loop 1b; fstp qword ptr [edi]',
                'fld1; fldz; fucomip; fstp st(0); lahf',
                'fld1; fldz; fcomip; fstp st(0); lahf',
                'fld dword ptr [esi]; fsqrt; fstp dword ptr [edi]',
                'fld dword ptr [esi]; fsub dword ptr [edi]; fstp dword ptr [edi]',
                'fld1; fld1; fscale; fstp st(0)', 'fld1; fld1; fprem; fstp st(0)']
    for cc in 'o no b ae e ne be a s ns p np l ge le g'.split():
        yield f'cmp eax,ebx; set{cc} dl'
        yield f'cmp eax,ebx; cmov{cc} edx,ebx'
        for op in ['cmp eax,ebx','test eax,eax','comiss xmm0,xmm1','fldz; fld dword ptr [esi]; fucomip']:
            yield f'{op}; j{cc} 1f; mov edx,1; 1: nop'
    # MSVC's x87 compare idiom, fused by fsw_jcc_fusion (fc.rs): AX live into the ret, and AX dead (overwritten on
    # both paths) with a register move between fnstsw and test.
    for imm in [0x41, 0x05, 0x44, 0x01, 0x40, 0x45]:
        for cc in 'o no b ae e ne be a s ns p np l ge le g'.split():
            yield f'fld dword ptr [esi]; fcomp dword ptr [esi+4]; fnstsw ax; test ah,{imm}; j{cc} 1f; mov edx,1; 1: nop'
            yield (f'fld dword ptr [esi]; fld dword ptr [esi+4]; fucom st(1); fnstsw ax; fstp st(1); test ah,{imm}; '
                   f'j{cc} 1f; mov edx,1; 1: mov eax,7; fstp st(0)')
    for w, b in [('byte','bl'),('word','bx'),('dword','ebx')]:
        for op in 'add sub xor or and xadd cmpxchg xchg'.split():
            for addr in ['edi', 'edi+1']:
                yield f'lock {op} {w} ptr [{addr}],{b}'
        for op in 'inc dec'.split():
            yield f'lock {op} {w} ptr [edi]'
    for op in 'movs stos lods cmps scas'.split():
        for w in 'bwd':
            for prefix in ['repe','repne'] if op in ('cmps','scas') else ['rep']:
                for direction in ['std', 'cld']:
                    yield f'{direction}; {prefix} {op}{w}; cld'
    for op in ('movaps movups movapd movupd movdqa movdqu movss movsd movlhps movhlps movq '
               'paddb paddw paddd paddq psubb psubw psubd psubq paddsb paddusb psubsb psubusb '
               'paddsw paddusw psubsw psubusw pcmpeqb pcmpeqw pcmpeqd pcmpgtb pcmpgtw pcmpgtd '
               'pmullw pmulhw pmuludq pminsw pmaxsw pminub pmaxub pavgb pavgw packsswb packuswb '
               'packssdw pmaddwd andps andpd pand orps orpd por xorps xorpd pxor andnps andnpd pandn '
               'punpcklbw punpckhbw punpcklwd punpckhwd punpckldq punpckhdq punpcklqdq punpckhqdq '
               'unpcklps unpckhps unpcklpd unpckhpd cvtss2sd cvtsd2ss cvtps2pd cvtpd2ps cvtdq2ps '
               'cvtdq2pd cvttps2dq cvtps2dq cvttpd2dq cvtpd2dq rcpps rcpss rsqrtps rsqrtss '
               'comisd comiss ucomisd ucomiss').split():
        yield op + ' xmm0,xmm1'
    for op in 'add sub mul div min max sqrt'.split():
        for suf in ['ps','pd','ss','sd']:
            yield f'{op}{suf} xmm0,xmm1'
    for op in 'movlps movlpd movhps movhpd lddqu'.split():
        yield op + ' xmm0,[esi]'
    for op in 'movntps movntpd movntdq'.split():
        yield op + ' [edi],xmm0'
    for op in 'psllw pslld psllq psrlw psrld psrlq psraw psrad pslldq psrldq'.split():
        for v in ['0','1','15','64'] + ([] if op.endswith('dq') else ['xmm1']):
            yield f'{op} xmm0,{v}'
    for op in 'shufps shufpd pshufd pshuflw pshufhw'.split():
        yield op + ' xmm0,xmm1,27'
    for suf in ['ps','pd','ss','sd']:
        for pred in range(8):
            yield f'cmp{suf} xmm0,xmm1,{pred}'
    for op in 'movmskps movmskpd pmovmskb movd cvttss2si cvttsd2si cvtss2si cvtsd2si'.split():
        yield op + ' eax,xmm0'
    for op in 'cvtsi2ss cvtsi2sd movd'.split():
        yield op + ' xmm0,eax'
    yield from ['pextrw eax,xmm0,7', 'pinsrw xmm0,eax,4', 'stmxcsr [edi]', 'ldmxcsr [esi+4]',
                'fld1; fsincos; fstp qword ptr [edi]', 'fld1; fptan; fstp qword ptr [edi]',
                'fld1; fld1; fpatan', 'fld1; fld1; fyl2x', 'fld1; f2xm1',
                'fld1; fldz; fxch; fstp st(0)', 'fld1; fst dword ptr [edi]',
                'fld1; fld st(0); fstp st(0)', 'fld1; ftst; fnstsw ax', 'fld1; fxam; fnstsw [edi]',
                'fnstcw [edi]; fldcw [edi]', 'fnclex', 'wait', 'fnop',
                'fld1; fldz; fcompp', 'fld1; fldz; fucompp',
                'fld1; fldz; fcom st(1); fnstsw ax; fstp st(0)', 'fld1; fldz; fucom st(1); fstp st(0)',
                'fld1; fldz; fcomp st(1)', 'fld1; fldz; fucomp st(1)',
                'fld1; fldz; fcomi; fstp st(0)', 'fld1; fldz; fucomi; fstp st(0)']
    for op in 'fldz fld1 fldpi fldl2t fldl2e fldlg2 fldln2'.split():
        yield op
    for op in 'fsin fcos fabs fchs frndint fsqrt'.split():
        yield 'fld1; ' + op
    for op in 'add sub subr mul div divr'.split():
        yield f'fld1; f{op} dword ptr [esi]'
        yield f'fld1; fldz; f{op}p'
        yield f'fld1; fi{op} dword ptr [esi]'
    for op in 'ficom ficomp'.split():
        yield f'fld1; {op} dword ptr [esi]'
    for op in 'b e be u nb ne nbe nu'.split():
        yield f'fld1; fldz; fcmov{op} st,st(1); fstp qword ptr [edi]'
    for width in ['word','dword','qword']:
        yield f'fild {width} ptr [esi]'
        for op in ['fistp','fisttp'] + ([] if width == 'qword' else ['fist']):
            yield f'fld dword ptr [esi]; {op} {width} ptr [edi]'
    yield '; '.join([f'fld dword ptr [esi+{4*j}]' for j in range(8)] + ['fxch st(7)'] + [f'fstp qword ptr [edi+{j*8}]' for j in range(8)])


    # Packed runs share one NaN check (x2w_rs sse.rs packed_run). Cover a read
    # after an overlapping store through the same register, esi/edi windows that
    # are disjoint, equal or shifted, the FMOD mixer shape and invalid operations.
    mix = ('movss xmm3,[esi]; shufps xmm3,xmm3,0; movaps xmm4,xmm3; mulps xmm3,xmm0; mulps xmm4,xmm1; '
           'addps xmm3,[edi]; addps xmm4,[edi+16]; movups [edi],xmm3; movups [edi+16],xmm4; '
           'movss xmm3,[esi+4]; shufps xmm3,xmm3,0; mulps xmm3,xmm0; addps xmm3,[edi+32]')
    for prefix in ['', 'mov esi,edi; ', 'lea esi,[edi+16]; ', 'lea esi,[edi+28]; ', 'lea edi,[esi+4]; ']:
        yield prefix + mix
    for prefix in ['mov esi,edi; ', 'lea esi,[edi+64]; ']:
        yield prefix + ('subps xmm0,xmm0; divps xmm0,xmm0; movups [edi],xmm0; movss xmm1,[esi]; '
                        'addps xmm1,xmm2; movups [edi+16],xmm1')
    yield 'mulps xmm0,xmm1; addps xmm0,[esi]; movups [edi],xmm0; mulps xmm2,xmm1; addps xmm2,[edi]'
    yield 'divps xmm0,xmm1; subps xmm0,xmm2; movups [edi],xmm0; mulps xmm2,xmm2; addps xmm2,xmm0; movaps xmm0,xmm2'
    yield 'subps xmm0,xmm0; divps xmm0,xmm0; mulps xmm1,xmm0; movups [edi+16],xmm1; addps xmm1,[edi+16]'
    yield 'addps xmm1,xmm2; shufps xmm1,xmm1,27; mulps xmm1,xmm3; movaps xmm2,xmm1; divps xmm2,xmm4; addps xmm2,[esi+8]'
    yield from [
        '.byte 0xd1, 0xf0',  # alternate SAL /6 encoding
        'int3', 'hlt', 'mov eax,0x80000000; cdq; mov ebx,-1; idiv ebx',
        'cmp eax,ebx; shl ecx,cl; setz dl',
        'cmp eax,ebx; shld eax,ebx,cl; setc dl',
        'cmp eax,ebx; shrd eax,ebx,cl; setz dl',
        'cmp eax,ebx; rol al,cl; adc edx,0',
        'fld1; fldz; fdivp; fnstsw ax',
        'fld1; fldz; fdivp; ftst; fnstsw ax',
        'fld1; fldz; fdivp; fnclex; fnstsw ax',
        'fld1; fldz; fdivp; fnstsw [edi]',
        'fld1; fldz; fdivp; fstp st(0); call 1f; ret; 1: fnstsw ax',
    ]


def assemble(directory):
    directory.mkdir(parents=True, exist_ok=True)
    names = {0x401000 + j*64: s for j, s in enumerate(dict.fromkeys(probes()))}
    callback = 0x401000 + len(names)*64
    names[callback] = 'mov eax,ecx'
    names[callback + 64] = f'mov eax,{callback}; call eax'
    # Freestanding products spanning the f64 exponent limits. A non-popping
    # FST may narrow a copy but cannot narrow the value still on the x87 stack.
    for high, low in [(0x10100000, 0), (0x7fd00000, 0), (0, 1), (0x80000000, 1), (0, 0)]:
        value = (f'mov dword ptr [edi],{low}; mov dword ptr [edi+4],{high}; '
                 'fld qword ptr [edi]; fld st(0); fmulp; ')
        for use in ['fst qword ptr [edi+8]; fdivr st(0),st',
                    'fld st(0); fdivp',
                    'fld qword ptr [edi]; fld st(0); fmulp; fxch; fdivp',
                    'fld qword ptr [edi]; fdivp']:
            names[max(names)+64] = value + use
    src = '.intel_syntax noprefix\n.text\n' + ''.join(
        '.balign 64, 0xcc\n' + s + '; ret\n' for s in names.values())
    subprocess.run(['clang', '-target', 'i386-linux-gnu', '-x', 'assembler', '-c', '-',
                    '-o', directory/'micro.o'], input=src.encode(), check=True)
    with (directory/'micro.o').open('rb') as f:
        elf = ELFFile(f)
        assert not elf.get_section_by_name('.rel.text')
        body = elf.get_section_by_name('.text').data()
    assert (len(body) + 63)//64 == len(names)
    # Record the inner function as an entry too, so the direct call is linkable.
    for va, source in list(names.items()):
        if 'call 1f' in source:
            offset = va - 0x401000
            sub = body.index(b'\xe8\1\0\0\0\xc3', offset, offset + 64) + 6
            names[0x401000 + sub] = source.split('1: ')[1]
    # Minimal PE-shaped input for Image::load, identity RVA mapping.
    img = bytearray(4096) + body
    struct.pack_into('<I', img, 60, 128)
    struct.pack_into('<4sHH12xH', img, 128, b'PE\0\0', 332, 1, 224)
    struct.pack_into('<II', img, 152 + 28, 0x400000, 4096)
    struct.pack_into('<I', img, 152 + 60, 4096)
    struct.pack_into('<IIII12xI', img, 152 + 224 + 8, len(body), 4096, len(body), 4096, 0x60000020)
    path = directory/'micro.bin'
    path.write_bytes(img)
    (directory/'entries.tsv').write_text(''.join(f'{a:x}\tcall\n' for a in names))
    (directory/'names.json').write_text(json.dumps({f'{a:x}':s for a,s in names.items()}, indent=2))
    return path, names
