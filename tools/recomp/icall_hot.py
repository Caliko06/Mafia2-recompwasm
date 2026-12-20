#!/usr/bin/env python3
"""Pick the lifted functions that keep a function-table slot (x2w_rs --hot-tab) from RN_ICALL_PROFILE runs.

  RN_ICALL_PROFILE=1 (?env=RN_ICALL_PROFILE=1) makes every indirect call take the slow path and count its target;
  rnModule._rn_icall_profile() returns "VA count" lines. Save one file per run, then:
    python3 tools/recomp/icall_hot.py RUN1.txt RUN2.txt ... [--min-count N] [--out census/fn/gog/hot_tab.txt]
  Without --min-count it prints the size/cold-call trade-off. Every function outside the set still runs (x2w_cold);
  a cold target costs about 100 ns per indirect call instead of ~5 ns, so the residual is what to look at.
"""
import argparse, collections, sys

ap = argparse.ArgumentParser()
ap.add_argument("runs", nargs="+")
ap.add_argument("--min-count", type=int)
ap.add_argument("--out")
a = ap.parse_args()
tot = collections.Counter()
for f in a.runs:
    for l in open(f):
        p = l.split()
        if len(p) == 2 and p[1].isdigit():
            tot[int(p[0], 16)] += int(p[1])
calls = sum(tot.values())
print(f"{len(a.runs)} runs, {len(tot)} distinct targets, {calls} indirect calls", file=sys.stderr)
if a.min_count is None:
    for t in (1, 2, 5, 20, 100, 500, 2000, 10000, 50000, 200000):
        hot = [v for v in tot.values() if v >= t]
        cold = calls - sum(hot)
        print(f"min-count {t:>7}: hot {len(hot):>6}  cold calls {cold:>10} ({100 * cold / calls:.4f}% of all)", file=sys.stderr)
    sys.exit(0)
hot = sorted(v for v, c in tot.items() if c >= a.min_count)
out = open(a.out, "w") if a.out else sys.stdout
out.write(f"# hot function-table set: {len(hot)} of {len(tot)} profiled targets, min-count {a.min_count}, runs {' '.join(a.runs)}\n")
for v in hot:
    out.write(f"{v:x}\n")
