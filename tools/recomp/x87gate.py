#!/usr/bin/env python3
"""x87 contract gate for the shipped lifter: `re-rsi x87sig` with the build's own seeds, ratcheted against a baseline.

Why: on 2026-12-14 NPCs animated at 10 Hz for 2+ hours of runtime hypotheses (sync, TSO, locks). The cause was one
x87 signature miscompile in x2w_rs (GetDistSq returned NaN). This audit derives every function's x87 contract from
the bytes and finds that class in ~25 s. It must run with the same --x87-sigs the build passes (patches.X87_SIGS);
without them it reports 11 false MISCOMPILE_WRONG_OUT rows in mafia2.exe.

  python3 tools/recomp/x87gate.py                 # exit 0 = no miscompile class and no mismatch outside the baseline
  python3 tools/recomp/x87gate.py --update        # accept the current mismatches as the new baseline (review first)
  --cache DIR                                     # reuse work whose inputs did not change (tools/ship.sh does)
The audit (~90 CPU s) reads the PE, its .tsv, the image's pins and what the lifter claims per function (`x2w_rs sig`,
~9 CPU s), never the lifter itself. So --cache keeps the claims per lifter binary and the raw rows per image and claims:
a lifter change that moves no x87 contract costs only the claims. The baseline comparison always runs.
Exit 1: a MISCOMPILE_* row, or any mismatch missing from census/x87sig_baseline.tsv. tools/ship.sh build runs it.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
from importlib import metadata
import os
from pathlib import Path
import shutil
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
ap.add_argument("--cache", type=Path, help="folder that keeps claims and audit rows between runs")
ap.add_argument("--update", action="store_true")
args = ap.parse_args()

os.environ.setdefault("RN_TARGET", "gog")
sys.path.insert(0, str(ROOT / "tools" / "recomp"))
import patches  # noqa: E402  the same table x2w_rs_build.py turns into --x87-sigs

PE_DIR, TSV_DIR = Path(args.pe_dir), ROOT / "census/fn/gog"
PINS = {} if args.no_pins else patches.X87_SIGS_BY_IMAGE
FLAT = ",".join(f"0x{va:x}:{i}:{o}" for va, (i, o) in sorted({va: s for d in PINS.values() for va, s in d.items()}.items()))
AUDITOR = Path(os.path.realpath(shutil.which("re-rsi") or sys.exit("x87gate: the re-rsi tool is not installed here: audit not run"))).with_name("x87sig.py")


def digest(*parts):
    h = hashlib.sha256()
    for p in parts:
        b = p.read_bytes() if isinstance(p, Path) else str(p).encode()
        h.update(b"%d\0" % len(b) + b)
    return h.hexdigest()


def put(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    t = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    t.write_bytes(data)
    os.replace(t, path)


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    cache = args.cache if args.cache and AUDITOR.is_file() else tmp / "cache"   # an auditor we cannot hash is never cached
    images = [p for p in sorted(PE_DIR.iterdir()) if p.suffix.lower() in (".exe", ".dll") and not p.name.startswith("._")
              and (TSV_DIR / f"{p.stem}_functions.tsv").is_file()]
    if not images:
        sys.exit(f"x87gate: audit did not run: no images in {PE_DIR}")
    lifter = digest(Path(args.x2w_rs))
    (tmp / "claims").mkdir()

    def claims(pe):
        tsv = TSV_DIR / f"{pe.stem}_functions.tsv"
        inputs = digest(pe, tsv)
        f = cache / "claims" / digest("v1", lifter, inputs, FLAT)
        fresh = not f.is_file()
        if fresh:
            r = subprocess.run([args.x2w_rs, "sig", "--exe", str(pe), "--tsv", str(tsv), "--x87-sigs", FLAT, "--funcs", "all"],
                               capture_output=True)
            if r.returncode:
                sys.exit(f"x87gate: audit did not run: x2w_rs sig failed on {pe.name}\n" + r.stderr.decode()[-2000:])
            put(f, r.stdout)
            for old in sorted(f.parent.iterdir(), key=lambda q: q.stat().st_mtime)[:-100]:   # 7 MB per lifter, ten lifters
                old.unlink(missing_ok=True)
        shutil.copyfile(f, tmp / "claims" / f"{pe.stem}.sig")
        rows_key = digest("v1", inputs, sorted(PINS.get(pe.name, {}).items()), f, pe.name,
                          AUDITOR if AUDITOR.is_file() else "", metadata.version("capstone"), metadata.version("pefile"))
        return pe.name, cache / "rows" / rows_key, fresh

    with ThreadPoolExecutor(4) as ex:
        todo = list(ex.map(claims, images))
    missing = [name for name, f, _ in todo if not f.is_file()]
    if missing:
        pins, out = tmp / "pins.tsv", tmp / "x87sig.tsv"
        pins.write_text("".join(f"{img}\t0x{va:x}\t{i}\t{o}\n" for img, d in PINS.items() for va, (i, o) in sorted(d.items())))
        cmd = ["re-rsi", "x87sig", "--x2w-rs", str(tmp / "claims"), "--pe-dir", args.pe_dir, "--tsv-dir", str(TSV_DIR),
               "--images", ",".join(missing), "--out", str(out)] + ([] if args.no_pins else ["--pins", str(pins)])
        run = subprocess.run(cmd, capture_output=True, text=True)
        summary = [line for line in run.stdout.splitlines() + run.stderr.splitlines() if line.startswith("SUMMARY")]
        if not out.exists() or not summary or f"images={len(missing)} " not in summary[0]:
            sys.exit("x87gate: audit did not run\n" + run.stderr[-2000:])
        print("x87gate:", summary[0][:220])
        lines = [line for line in out.read_text().splitlines()[1:] if line]
        for name, f, _ in todo:
            if name in missing:
                put(f, "".join(line + "\n" for line in lines if line.split("\t")[0] == name).encode())
    rows = [line.split("\t") for _, f, _ in todo for line in f.read_text().splitlines()]
    print(f"x87gate: {len(images)} images, claims read again for {sum(x[2] for x in todo)}, audited again {len(missing)}")

key = {f"{r[0]}\t{r[1]}\t{r[5]}" for r in rows}  # image, va, class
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
