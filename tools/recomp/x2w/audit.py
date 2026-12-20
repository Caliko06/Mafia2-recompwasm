#!/usr/bin/env python3
"""Re-decode the first VA of every emitted form against the exact PE in a replay."""
import argparse
import collections
import csv
import json
from pathlib import Path

import iced_x86 as ix


def read(path):
    return json.loads(path.read_text())


def check_form(image, start, row):
    mnemonic, code, memory, lock, repeat, _, va = row
    address = int(va, 16)
    off = address - start
    if not 0 <= off < len(image):
        return False
    i = ix.Decoder(32, image[off:off+15], ip=address).decode()
    mem = any(i.op_kind(j) >= ix.OpKind.MEMORY_SEG_SI for j in range(i.op_count))
    rep = (2 if i.has_repne_prefix else int(i.has_rep_prefix)) if i.is_string_instruction else 0
    return (not i.is_invalid and i.mnemonic == getattr(ix.Mnemonic, mnemonic.upper()) and
            i.code == getattr(ix.Code, code.upper()) and mem == (memory == 'true') and
            i.has_lock_prefix == (lock == 'true') and rep == int(repeat))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('batch', type=Path, help='x2w_rs batch --report JSON')
    parser.add_argument('objects', type=Path, help='batch --forms output directory')
    parser.add_argument('replay', type=Path, help='x2w_diff_oracle.py --images ... --micro output')
    parser.add_argument('--before', type=Path, help='baseline --fallbacks JSON')
    parser.add_argument('--after', type=Path, help='current --fallbacks JSON')
    args = parser.parse_args()
    report = read(args.batch)
    forms = collections.Counter()
    samples = collections.Counter()
    covered = set()
    failures = []
    totals = collections.Counter()
    images = {}
    for pe in report['images']:
        stem = Path(pe['image']).stem
        d = args.replay/stem
        image = (d/'img').read_bytes()
        start = read(d/'config.json')['start']
        with (args.objects/(stem+'.forms.tsv')).open() as f:
            rows = list(csv.reader(f, delimiter='\t'))[1:]
        for row in rows:
            if not check_form(image, start, row):
                failures.append([stem, 'decode', row])
            forms[tuple(row[:5])] += int(row[5])
            samples[row[0]] += int(row[5])
        count = sum(int(r[5]) for r in rows)
        if count != pe['x86_insns_ok'] or pe['functions'] != len(read(d/'order.json')):
            failures.append([stem, 'census count'])
        result = read(d/'results.json')
        if result['passed'] + result['failed'] + result['gaps'] != result['cases']:
            failures.append([stem, 'case accounting'])
        covered.update(read(d/'coverage.json'))
        totals.update({k: result[k] for k in ['cases', 'functions', 'functionsWithPass', 'passed', 'failed', 'gaps']})
        totals.update(result['classes'])
        images[stem] = dict(instructions=count, samples=len(rows), mnemonics=len({r[0] for r in rows}), **result)
    if sum(forms.values()) != report['total_insns_ok']:
        failures.append('instruction total')
    if args.before or args.after:
        if not (args.before and args.after):
            parser.error('supply --before and --after together')
        def emitted(path):
            return {(pe['image'], va) for pe in read(path)['images']
                    for va in set(pe['all']) - set(pe['fallbacks'])}
        before, after = emitted(args.before), emitted(args.after)
        failures.extend(['lost function', pe, va] for pe, va in sorted(before - after))
        totals['newly_emitted'] = len(after - before)
    micro = set(read(args.replay/'micro/coverage.json'))
    static = {m.upper() for m in samples}
    if static - micro:
        failures.append(['unprobed mnemonic', sorted(static - micro)])
    totals.update(instructions=sum(forms.values()), mnemonics=len(static), forms=len(forms),
                  samples=sum(i['samples'] for i in images.values()), micro_mnemonics=len(micro),
                  real_mnemonics=len(covered), lock=sum(n for f, n in forms.items() if f[3]=='true'),
                  rep=sum(n for f, n in forms.items() if f[4]!='0'))
    print(json.dumps(dict(totals=totals, failures=failures, images=images,
                          absent_from_real_traces=sorted(static - covered), occurrences=samples), indent=2))
    if failures:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
