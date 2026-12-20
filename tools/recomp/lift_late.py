#!/usr/bin/env python3
"""Lift entries the static censuses missed, for the exe and every DLL image, without re-sharding anything.

Each image has a late list: <census>/mafia2_late.tsv for the exe, <census>/<Stem>_late.tsv for a DLL (address, kind,
evidence), typically from a run that stopped on "no lifted function at X". `live` lines are not entries: they are return
sites a snapshot found on a stopped thread, and x2w_rs builds those functions' resumable variants (module.rs resume_roots).
Each non-empty list is lifted into <gen>/img_<stem>_late_000.c
(compiled and linked with the image parts: target.dll_shard_ok, dist_build.py, build_wasm.py), and dispatch is merged with
the exe census and the DLL censuses. A list is closed over direct calls: a constant rn_call target inside that image's code
that no census lists is appended with its caller as evidence, and the lift repeats until nothing new appears. Direct calls
to an ICF-folded census function are renamed to its canonical body (the folded name has no definition).

python3 tools/recomp/lift_late.py
"""
import argparse
from pathlib import Path
import re

import lift_all
import target
from target import DLLS
from lift_dlls import read_entries

HEADER = "# {name} entries the static census does not list, found at run time. tools/recomp/lift_late.py\n# address\tkind\tevidence\n"


def images():
    """[(file, stem, image path, late tsv, census rows, (lo, hi))] for the exe and each DLL, in dispatch order."""
    bases, _ = target.bases()
    import pefile
    out = []
    for file in ["mafia2.exe"] + DLLS:
        path = target.IMG / file
        pe = pefile.PE(str(path), fast_load=True)
        lo = bases[file]
        hi = lo + pe.OPTIONAL_HEADER.SizeOfImage
        stem = Path(file).stem
        late = target.LATE if file == "mafia2.exe" else target.CENSUS / f"{stem}_late.tsv"
        rows = lift_all.read_census() if file == "mafia2.exe" else read_entries(file)
        out.append((file, stem, path, late, rows, (lo, hi)))
    return out


def read_late(path):
    if not path.exists():
        return []
    rows = [(int(f[0], 16), f[1].strip(), (f[2] if len(f) > 2 else "").strip()) for f in
            (l.split("\t") for l in path.read_text().splitlines() if l.strip() and not l.startswith("#"))]
    return [r for r in rows if r[1] != "live"]


def lift_image(file, stem, path, late_path, rows, aliases):
    late = [(a, k) for a, k, _ in read_late(late_path)]
    known = {a for a, _ in rows}
    if any(a in known for a, _ in late) or len({a for a, _ in late}) != len(late):
        raise SystemExit(f"{late_path.name}: late entries must be new and unique")
    if not late:
        return []
    text = target.exec_ranges(path)
    prefix = f"img_{stem}_late"
    out = lift_all.OUT / f"{prefix}_000.c"
    while True:
        lift_all.init_worker(rows + late, path)
        report = lift_all.lift_shard((0, [a for a, _ in late]), prefix=prefix)
        print(f"{file}: late functions", report["functions"], "lifted", report["lifted"], "failed", report["failures"])
        if report["failures"]:
            raise SystemExit("late lift failed")
        have = known | {a for a, _ in late}
        new, caller = [], None
        for line in out.read_text().splitlines():
            m = re.match(r"void f_([0-9a-f]+)\(Ctx \*c\)\s*\{", line)
            if m:
                caller = m.group(1)
            for t in re.findall(r"(?:\(rn_call\)|rn_call)\(c,0x([0-9a-f]+)u\)", line):
                a = int(t, 16)
                if any(lo <= a < hi for lo, hi in text) and a not in have and a not in {x for x, _ in new}:
                    new.append((a, caller))
        if not new:
            break
        with late_path.open("a") as f:
            for a, by in new:
                f.write(f"{a:08x}\tcall\tdirect callee of late 0x{by} (lift_late.py closure)\n")
        late += [(a, "call") for a, _ in new]
        print("closure added", ", ".join(f"{a:08x}" for a, _ in new))
    src = out.read_text()
    fixed = re.sub(r"\bf_([0-9a-f]+)\b", lambda m: f"f_{aliases.get(int(m.group(1), 16), int(m.group(1), 16)):x}", src)
    if fixed != src:
        out.write_text(fixed)
    return [a for a, _ in late]


def main():
    argparse.ArgumentParser(description=__doc__).parse_args()
    imgs = images()
    aliases = lift_all.load_icf_aliases()
    addrs = set()
    for file, stem, path, late, rows, _ in imgs:
        entries = {a for a, _ in rows}
        if addrs & entries:
            raise SystemExit(f"{file}: overlapping census")
        addrs |= entries
        addrs.update(lift_image(file, stem, path, late, rows, aliases))
    lift_all.write_dispatch(sorted(addrs))
    print("Merged functions:", len(addrs))


if __name__ == "__main__":
    main()
