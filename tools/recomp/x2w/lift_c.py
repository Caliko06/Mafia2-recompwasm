#!/usr/bin/env python3
"""Baseline for the direct emitter A/B: the production C lifter (lift.py Lifter.lift) on the same function list.

Calls between listed functions are direct C calls; anything else goes through rn_call, as the direct emitter does.
Writes <out>/shard_NNN.c and <out>/dispatch_table.c (rn_fn_count/addr/ptr for tools/wasm_budget/codegen/bench.c),
and prints the x86 -> C wall time.
Usage: lift_c.py <function list file> <out dir> [shards]
"""
import os
import re
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import lift  # noqa: E402
import x86_to_wasm as X  # noqa: E402


def main():
    flist, out = sys.argv[1], sys.argv[2]
    nsh = int(sys.argv[3]) if len(sys.argv) > 3 else 4
    entries = [int(x, 16) for x in open(flist).read().split()]
    os.makedirs(out, exist_ok=True)
    t0 = time.perf_counter()
    L = lift.Lifter(X.EXE, funcs=X.load_funcs())
    t1 = time.perf_counter()
    have = set(entries)
    codes = {}
    for e in entries:
        try:
            codes[e] = L.lift(e, lifted=have)
        except Exception as ex:   # noqa: BLE001 - same stub as lift_all.py
            codes[e] = f'void f_{e:x}(Ctx *c) {{ c->halt=1; c->ret=0; c->halt_at=0x{e:x}u; c->why="lift failed {type(ex).__name__}"; return; }}\n'
    t2 = time.perf_counter()
    for k in range(nsh):
        part = entries[k::nsh]
        body = "".join(codes[e] for e in part)
        refs = sorted(set(re.findall(r"\bf_([0-9a-f]+)\(", body)))
        with open(os.path.join(out, f"shard_{k:03d}.c"), "w") as f:
            f.write('#include "rt.h"\n' + "".join(f"void f_{r}(Ctx *c);\n" for r in refs) + body)
    with open(os.path.join(out, "dispatch_table.c"), "w") as f:
        f.write('#include "rt.h"\n' + "".join(f"void f_{e:x}(Ctx *c);\n" for e in entries))
        f.write(f"const uint32_t rn_fn_count = {len(entries)};\nconst uint32_t rn_fn_addr[] = {{\n")
        f.write("".join(f"  0x{e:x}u,\n" for e in entries) + "};\nvoid (*const rn_fn_ptr[])(Ctx *) = {\n")
        f.write("".join(f"  f_{e:x},\n" for e in entries) + "};\n")
    csize = sum(len(c) for c in codes.values())
    print(f"lift.py: {len(entries)} functions, {csize:,} B of C, lifter init {t1 - t0:.2f}s, x86->C {t2 - t1:.2f}s")


if __name__ == "__main__":
    main()
