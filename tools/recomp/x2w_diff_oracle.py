#!/usr/bin/env python3
"""Differential test for x2w_rs. See census/ASTRA_X2W_ORACLE_REPORT.md for commands."""
import argparse
import collections
import hashlib
import json
import math
import random
import struct
import subprocess
import sys
from pathlib import Path

import pefile
import iced_x86 as ix
import unicorn as uc
from unicorn import x86_const as x

HERE = Path(__file__).resolve().parent
TSV = HERE.parents[1] / 'census/fn/gog'
GPRS = [getattr(x, 'UC_X86_REG_E' + r) for r in 'AX CX DX BX SP BP SI DI'.split()]
XMMS = [x.UC_X86_REG_XMM0 + i for i in range(8)]
BASE, SIZE, RET = 0x5000000, 0x10000, 0xdead0000
ESP, SRC, DST = BASE + 0xe000, BASE + 0x2000, BASE + 0x6000
EDGE = [0, 0x80000000, 0x7fc01234, 0x7f800000, 1, 0x7fffffff, 0xffffffff,
        0xff800000, 0x3fc00000, 0xbfc00000, 0x00800000, 0x3f800000]
# iced RflagsBits -> EFLAGS bit positions. Keep C0/C2/C3 separate.
FLAGS = [0x800, 128, 64, 16, 1, 4]
RF = ix.RflagsBits
STATUS = RF.C0 | RF.C2 | RF.C3
MNEMONIC = {v: k for k, v in vars(ix.Mnemonic).items() if not k.startswith('_')}
FCOMI = {ix.Mnemonic.FCOMI, ix.Mnemonic.FCOMIP, ix.Mnemonic.FUCOMI, ix.Mnemonic.FUCOMIP}


def seeded(k):
    rng = random.Random(0x41535452 + k)
    words = [rng.choice([SRC, DST, SRC + rng.randrange(256) * 16, rng.getrandbits(32),
                         rng.choice(EDGE), rng.randrange(8)]) for _ in range(SIZE // 4)]
    words[(ESP - BASE) // 4] = RET
    for j in range(1, 33):
        words[(ESP - BASE) // 4 + j] = (DST + j * 128 if (k + j) % 3 else rng.choice(EDGE))
    words[(SRC - BASE) // 4] = EDGE[k % len(EDGE)]
    words[(DST - BASE) // 4] = EDGE[k % len(EDGE)]
    words[(SRC - BASE) // 4 + 1] = 0x1f80
    return struct.pack('<%dI' % len(words), *words)


def fp64(m, e):
    if e & 32767 == 32767:
        return 'nan' if m & ((1 << 63) - 1) else ('000000000000f0ff' if e >> 15 else '000000000000f07f')
    v = math.ldexp(m, (e & 32767) - 16383 - 63)
    return struct.pack('<d', -v if e >> 15 else v).hex()


class Oracle:
    def __init__(self, image, start, iat=range(0)):
        u = self.u = uc.Uc(uc.UC_ARCH_X86, uc.UC_MODE_32)
        self.start, self.image = start, image
        self.iat = iat
        self.crosscheck = False
        self.coverage = set()
        u.mem_map(start, (len(image) + 4095) & ~4095, uc.UC_PROT_READ | uc.UC_PROT_EXEC)
        u.mem_write(start, image)
        u.mem_map(BASE, SIZE, uc.UC_PROT_READ | uc.UC_PROT_WRITE)
        u.mem_map(RET, 4096)
        u.reg_write(x.UC_X86_REG_CR4, u.reg_read(x.UC_X86_REG_CR4) | 0x600)
        u.reg_write(x.UC_X86_REG_FPTAG, 0xffff)
        self.initial = u.context_save()
        self.decoded = {}
        u.hook_add(uc.UC_HOOK_CODE, self.step)
        u.hook_add(uc.UC_HOOK_MEM_WRITE, self.write)

    def write(self, u, access, a, n, value, data):
        self.writes.update(range(a >> 5, ((a + n - 1) >> 5) + 1))

    def step(self, u, a, size, data):
        i = self.decoded.get(a)
        if i is None:
            off = a - self.start
            i = self.decoded[a] = ix.Decoder(32, self.image[off:off+15], ip=a).decode()
        if self.crosscheck and self.trace and self.decoded[self.trace[-1]].mnemonic in FCOMI:
            # Separate diagnostic replay only. Unicorn 2.1.4 leaves OF/SF/AF stale.
            u.reg_write(x.UC_X86_REG_EFLAGS, u.reg_read(x.UC_X86_REG_EFLAGS) & ~0x890)
        if self.crosscheck and i.code == ix.Code.RETND_IMM16:
            self.before_ret = u.reg_read(x.UC_X86_REG_ESP)
        self.trace.append(a)
        mod, undef = i.rflags_modified, i.rflags_undefined
        if i.is_string_instruction and (i.has_rep_prefix or i.has_repne_prefix):
            if not u.reg_read(x.UC_X86_REG_ECX):
                return
        if i.mnemonic in SHIFTS and i.op_register(i.op_count - 1) == ix.Register.CL:
            count = u.reg_read(x.UC_X86_REG_ECX) & 31
            if not count:
                return
            if count == 1:
                undef &= ~RF.OF
            width = (ix.RegisterExt.size(i.op0_register) if i.op0_kind == ix.OpKind.REGISTER
                     else ix.MemorySizeExt.size(i.memory_size)) * 8
            if i.mnemonic in (ix.Mnemonic.SAL, ix.Mnemonic.SHL, ix.Mnemonic.SHR) and count >= width:
                undef |= RF.CF
        self.defined = (self.defined | mod) & ~undef

    def run(self, va, k, seed, micro):
        u = self.u
        self.trace, self.writes, self.defined = [], set(), 63 | STATUS
        rng = random.Random(va * 1000 + k)
        regs = [rng.choice([SRC, DST, rng.getrandbits(32), rng.choice(EDGE)]) for _ in GPRS]
        regs[1], regs[4], regs[5], regs[6], regs[7] = SRC, ESP, ESP + 256, SRC, DST
        if micro:
            regs[0], regs[1], regs[2], regs[3] = EDGE[k % len(EDGE)], [0, 1, 2, 7, 8, 16, 31, 32][k % 8], 0, EDGE[(k+4) % len(EDGE)]
        bits = [EDGE[(k + j) % len(EDGE)] if j % 4 == 0 or k & 1 else rng.getrandbits(32) for j in range(32)]
        xmm = struct.pack('<32I', *bits)
        fl = rng.getrandbits(12) & 0x8d5 | 2
        cw = 0x27f
        mx = 0x1f80
        u.context_restore(self.initial)
        u.mem_write(BASE, seed)
        u.reg_write_batch(list(zip(GPRS, regs)) + [(x.UC_X86_REG_EFLAGS, fl),
                          (x.UC_X86_REG_FPCW, cw), (x.UC_X86_REG_MXCSR, mx)] +
                          [(r, int.from_bytes(xmm[j*16:j*16+16], 'little')) for j, r in enumerate(XMMS)])
        fault = None
        try:
            u.emu_start(va, RET, count=2048)
        except uc.UcError as err:
            fault = err
        last = self.decoded[self.trace[-1]] if self.trace else None
        if micro and last and (
            (fault and fault.errno == uc.UC_ERR_EXCEPTION and last.mnemonic in
                (ix.Mnemonic.INT3, ix.Mnemonic.IDIV, ix.Mnemonic.DIV))
            or (last.mnemonic == ix.Mnemonic.HLT and not fault)
        ):
            self.coverage.update(self.decoded[a].mnemonic for a in self.trace)
            return dict(f=f'{va:x}', k=k, micro=micro, regs=regs, fl=fl, cw=cw, mx=mx,
                        xmm=xmm.hex(), trap=MNEMONIC[last.mnemonic], delta=[], classes=['trap'],
                        trace=' '.join(f'{a:x}' for a in self.trace))
        if fault:
            return str(fault)
        if u.reg_read(x.UC_X86_REG_EIP) != RET:
            return 'did not return'
        if not last or last.flow_control != ix.FlowControl.RETURN:
            return 'sentinel reached without RET'
        sw = u.reg_read(x.UC_X86_REG_FPSW)
        top = (sw >> 11) & 7
        tag = u.reg_read(x.UC_X86_REG_FPTAG)
        st = []
        for j in range(8):
            slot = (j + top) & 7
            if (tag >> (slot * 2)) & 3 != 3:
                st.append([j, fp64(*u.reg_read(x.UC_X86_REG_FP0 + slot))])
        mask = sum(bit for j, bit in enumerate(FLAGS) if self.defined & (1 << j))
        smask = sum(bit for flag, bit in [(RF.C0, 256), (RF.C2, 1024), (RF.C3, 16384)] if self.defined & flag)
        trace = [self.decoded[a] for a in self.trace]
        if any(i.is_call_near_indirect and i.op0_kind == ix.OpKind.MEMORY and
               i.memory_base == i.memory_index == ix.Register.NONE and
               i.memory_displacement in self.iat for i in trace):
            return 'unbound import'
        self.coverage.update(i.mnemonic for i in trace)
        g = list(u.reg_read_batch(GPRS))
        if self.crosscheck and last.code == ix.Code.RETND_IMM16 and last.immediate16 >= 0x8000:
            # Reconstruct the architectural adjustment from the pre-RET ESP.
            g[4] = (self.before_ret + 4 + last.immediate16) & 0xffffffff
        classes = set()
        if any(i.is_call_near or i.is_call_near_indirect for i in trace):
            classes.add('call')
        if any(i.fpu_stack_increment_info().writes_top for i in trace):
            classes.add('x87')
        if any(ix.RegisterExt.is_xmm(i.op0_register) or ix.RegisterExt.is_xmm(i.op1_register) for i in trace):
            classes.add('xmm')
        if any(i.flow_control == ix.FlowControl.CONDITIONAL_BRANCH for i in trace):
            classes.add('branch')
        # Compare the entire two regions, including bytes below ESP and unexpected stores.
        delta = [[32*b - BASE, u.mem_read(32*b, 32).hex()] for b in sorted(self.writes)]
        return dict(f=f'{va:x}', k=k, micro=micro, regs=regs, fl=fl, cw=cw, mx=mx, xmm=xmm.hex(),
                    g=g, x=b''.join(v.to_bytes(16, 'little') for v in u.reg_read_batch(XMMS)).hex(),
                    flags=u.reg_read(x.UC_X86_REG_EFLAGS) & mask, mask=mask, sw=sw & smask, smask=smask,
                    top=top, st=st, delta=delta, classes=sorted(classes), trace=' '.join(f'{a:x}' for a in self.trace[-24:]))


SHIFTS = {getattr(ix.Mnemonic, n) for n in 'SHL SAL SHR SAR ROL ROR SHLD SHRD'.split()}


def test(args, pe, directory, micro=None):
    directory.mkdir(parents=True, exist_ok=True)
    names = micro or {}
    iat = range(0)
    if micro is None:
        files = [TSV / (pe.stem + suffix + '.tsv') for suffix in ['_functions', '_late']]
        (directory/'entries.tsv').write_text(''.join(p.read_text() + '\n' for p in files if p.exists()))
        obj = pefile.PE(str(pe), fast_load=True)
        image = obj.get_memory_mapped_image()
        image = image.ljust(obj.OPTIONAL_HEADER.SizeOfImage, b'\0')
        start = obj.OPTIONAL_HEADER.ImageBase
        desc = obj.OPTIONAL_HEADER.DATA_DIRECTORY[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_IAT']]
        iat = range(start + desc.VirtualAddress, start + desc.VirtualAddress + desc.Size)
    else:
        image = pe.read_bytes()
        start = 0x400000
    (directory/'img').write_bytes(image)
    (directory/'config.json').write_text(json.dumps(dict(start=start, base=BASE, ret=RET, size=SIZE,
                                                        sha256=hashlib.sha256(pe.read_bytes()).hexdigest())))
    emit = [args.compiler, 'emit', '--exe', pe, '--tsv', directory/'entries.tsv',
            '--base', '0', '--guest-end', '60000000', '--jobs', '5']
    if not args.strict:
        emit += ['--superopt', '--fast-nan']
    reports = {}
    for mode in ['normal', 'observe']:
        cmd = emit + ['--funcs', 'all', '--out', directory/(mode+'.wasm'), '--report', directory/(mode+'.json')]
        if mode == 'observe':
            cmd += ['--observe']
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
        reports[mode] = json.loads((directory/(mode+'.json')).read_text())
    entries = sorted({int(s.split()[0], 16) for s in (directory/'entries.tsv').read_text().splitlines()
                      if s.strip() and not s.startswith('#')})
    (directory/'order.json').write_text(json.dumps([f'{v:x}' for v in entries]))
    if args.limit and not micro:
        random.Random(42).shuffle(entries)
        entries = entries[:args.limit]
    if args.regressions and micro:
        entries = [a for a in entries if names[a].startswith((
            'cmpxchg ', 'xor ecx,ecx;', 'cmp eax,ebx; sh', 'cmp eax,ebx; rol', 'mov dword ptr [edi],',
            'rcl ', 'rcr ', 'fld1; fldz; fdivp', 'shl ', 'shr ', 'sar ', 'shrd ', 'shld ',
            'sqrt', 'rsqrt', 'addps ', 'divps ', 'fld dword ptr [esi]; fsqrt',
            'fld dword ptr [esi]; fsub', 'lock cmpxchg ', 'movss xmm3,[esi]; shufps', 'mov esi,edi; ',
            'lea esi,[edi+', 'lea edi,[esi+', 'mulps xmm0,xmm1; addps', 'divps xmm0,xmm1; subps',
            'subps xmm0,xmm0; divps', 'addps xmm1,xmm2; shufps')) or names[a].endswith('call eax')]
    seeds = [seeded(k) for k in range(len(EDGE) if micro else args.seeds)]
    (directory/'seeds').write_bytes(b''.join(seeds))
    oracle = Oracle(image, start, iat)
    stats = collections.Counter()
    with (directory/'cases.jsonl').open('w') as out:
        for va in entries:
            key = f'{va:x}'
            if key in reports['normal']['unsupported']:
                stats['unsupported'] += 1
                continue
            if reports['normal']['x87'].get(key, [0])[0]:
                stats['needs ST arguments'] += 1
                continue
            for k, seed in enumerate(seeds):
                try:
                    case = oracle.run(va, k, seed, names.get(va))
                except OverflowError:
                    stats['outside f64'] += 1
                    continue
                if isinstance(case, str):
                    stats[case] += 1
                else:
                    out.write(json.dumps(case, separators=(',', ':')) + '\n')
                    stats['traps' if 'trap' in case else 'returned'] += 1
    print(pe.name, dict(stats), flush=True)
    (directory/'status.json').write_text(json.dumps(stats))
    (directory/'coverage.json').write_text(json.dumps(sorted(MNEMONIC[m] for m in oracle.coverage)))
    replay = ['node', HERE/'x2w/oracle.mjs', directory]
    rc = subprocess.run(replay, check=False).returncode
    if rc == 1 and args.crosscheck:
        # Never overwrite the raw cases, failure list or exit status.
        oracle.crosscheck = True
        missing = set()
        with (directory/'check-cases.jsonl').open('w') as out:
            for fail in json.loads((directory/'bad.json').read_text()):
                k = fail['k']
                case = oracle.run(int(fail['f'], 16), k, seeds[k], fail['micro'])
                if isinstance(case, str):
                    raise RuntimeError(f'crosscheck did not return: {fail} {case}')
                trap = fail.get('normal', {}).get('trap', '')
                if trap.startswith('miss '):
                    target = int(trap[5:], 16)
                    if target in oracle.trace:
                        missing.add(f'{target:x}')
                out.write(json.dumps(case, separators=(',', ':')) + '\n')
        if missing:
            # A failed dispatch alone cannot distinguish an omitted entry from
            # an unsupported body. Probe actual targets outside the original set.
            subprocess.run(emit + ['--funcs', ','.join(sorted(missing)), '--out', directory/'targets.wasm',
                                   '--report', directory/'targets.json'], check=True, stdout=subprocess.DEVNULL)
        subprocess.run(replay + ['check-'], check=False)
    if args.regressions and micro:
        result = json.loads((directory/'results.json').read_text())
        if result['passed'] != len(entries)*len(seeds):
            return 1
    return rc


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--compiler', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--images', type=Path)
    p.add_argument('--limit', type=int, default=0)
    p.add_argument('--seeds', type=int, default=2)
    p.add_argument('--strict', action='store_true', help='omit --superopt and --fast-nan')
    group = p.add_mutually_exclusive_group()
    group.add_argument('--micro', action='store_true')
    group.add_argument('--regressions', action='store_true', help='run only the compiler fix probes')
    p.add_argument('--crosscheck', action='store_true', help='replay raw failures with FCOMI/RET errata separately')
    p.add_argument('pe', nargs='*')
    args = p.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    rc = 0
    if args.micro or args.regressions:
        from x2w.micro import assemble
        directory = args.out/('regressions' if args.regressions else 'micro')
        pe, names = assemble(directory)
        rc |= test(args, pe, directory, names)
    if args.images:
        inventory = {p.name for p in args.images.iterdir() if not p.name.startswith('._')}
        expected = ['mafia2.exe', 'PhysXCore.dll', 'PhysXLoader.dll', 'NxCooking.dll',
                    'APEX_release.dll', 'APEX_Clothing.dll', 'APEX_Destructible.dll',
                    'APEX_Emitter.dll', 'APEX_IOFX.dll', 'APEX_Particles.dll']
        for name in args.pe or expected:
            if name not in inventory:
                p.error('missing image: ' + name)
            pe = args.images/name
            rc |= test(args, pe, args.out/pe.stem)
    if not (args.images or args.micro or args.regressions):
        p.error('supply --images or --micro')
    sys.exit(rc)


if __name__ == '__main__':
    main()
