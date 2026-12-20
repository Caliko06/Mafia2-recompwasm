#!/usr/bin/env python3
"""x87 contract gate for the shipped lifter: `re-rsi x87sig` with the build's own seeds, ratcheted against a baseline.

Why: on 2026-12-14 NPCs animated at 10 Hz for 2+ hours of runtime hypotheses (sync, TSO, locks). The cause was one
x87 signature miscompile in x2w_rs (GetDistSq returned NaN). This audit derives every function's x87 contract from
the bytes and finds that class in ~25 s. It must run with the same --x87-sigs the build passes (patches.X87_SIGS);
without them it reports 11 false MISCOMPILE_WRONG_OUT rows in mafia2.exe.

  python3 tools/recomp/x87gate.py                 # exit 0 = no miscompile class and no mismatch outside the baseline
  python3 tools/recomp/x87gate.py --update        # accept the current mismatches as the new baseline (review first)
Exit 1: a MISCOMPILE_* row, or any mismatch missing from census/x87sig_baseline.tsv. tools/ship.sh build runs it.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.append(str(ROOT / "tools"))
import m2env  # noqa: E402  where this machine keeps its inputs (tools/m2env.py)
BASE = ROOT / "census" / "x87sig_baseline.tsv"

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--x2w-rs", default=os.environ.get("X2W", str(m2env.CARGO_TARGET / "release/x2w_rs")))
ap.add_argument("--pe-dir", default=str(m2env.PE_DIR))
ap.add_argument("--no-pins", action="store_true", help="audit without the build's seeds (what NOT to quote)")
ap.add_argument("--update", action="store_true")
args = ap.parse_args()

os.environ.setdefault("RN_TARGET", "gog")
sys.path.insert(0, str(ROOT / "tools" / "recomp"))
import patches  # noqa: E402  the same table x2w_rs_build.py turns into --x87-sigs

with tempfile.TemporaryDirectory() as tmp:
    pins = Path(tmp) / "pins.tsv"
    pins.write_text("".join(f"{img}\t0x{va:x}\t{i}\t{o}\n" for img, d in patches.X87_SIGS_BY_IMAGE.items()
                            for va, (i, o) in sorted(d.items())))
    out = Path(tmp) / "x87sig.tsv"
    cmd = ["re-rsi", "x87sig", "--x2w-rs", args.x2w_rs, "--pe-dir", args.pe_dir,
           "--tsv-dir", str(ROOT / "census/fn/gog"), "--out", str(out)] + ([] if args.no_pins else ["--pins", str(pins)])
    try:
        run = subprocess.run(cmd, capture_output=True, text=True)
    except FileNotFoundError:
        sys.exit("x87gate: the re-rsi tool is not installed here: audit not run")
    summary = [line for line in run.stdout.splitlines() + run.stderr.splitlines() if line.startswith("SUMMARY")]
    if not out.exists() or not summary:
        sys.exit("x87gate: audit did not run\n" + run.stderr[-2000:])
    rows = [line.split("\t") for line in out.read_text().splitlines()[1:] if line]

key = {f"{r[0]}\t{r[1]}\t{r[5]}" for r in rows}  # image, va, class
print("x87gate:", summary[0][:220])
if args.update:
    BASE.write_text("# image\tva\tclass  (accepted x87sig mismatches; regenerate with x87gate.py --update)\n"
                    + "".join(k + "\n" for k in sorted(key)))
    print(f"x87gate: baseline {BASE.relative_to(ROOT)} <- {len(key)} rows")
    sys.exit(0)
known = {line for line in BASE.read_text().splitlines() if line and not line.startswith("#")} if BASE.exists() else set()
bad = sorted(k for k in key if "MISCOMPILE" in k or k not in known)
for k in bad[:20]:
    print("x87gate: NEW", k.replace("\t", " "))
if bad:
    sys.exit(f"x87gate: FAIL {len(bad)} new or miscompile rows (see re-rsi x87sig --help for the classes)")
print(f"x87gate: ok, {len(key)} known mismatches, 0 miscompile")
