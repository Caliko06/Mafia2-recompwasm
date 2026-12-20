#!/usr/bin/env python3
"""Lift the target's DLLs (tools/recomp/target.py) after images.py, merging dispatch with the unchanged exe census.

Usage:
  python3 tools/recomp/lift_dlls.py [--jobs 6] [--reuse-census]
  python3 tools/recomp/lift_dlls.py --only-va 0x100e6210[,0x...] [--full-shard]
  python3 tools/recomp/lift_dlls.py --only-shards PhysXCore:0[,img_PhysXCore_000] [--jobs 6]
"""
from __future__ import annotations

import argparse
import collections
from concurrent.futures import ProcessPoolExecutor
import json
from pathlib import Path
import re
import subprocess
import sys
import time

import pefile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import lift_all
import target
from target import DLLS

CENSUS = target.CENSUS


def census(file):
    path = target.IMG / file
    out = CENSUS / (path.stem + ".json")
    subprocess.run([sys.executable, "tools/recomp/frontend.py", path, out],
                   check=True, stdout=subprocess.DEVNULL)


def read_entries(file):
    path = target.IMG / file
    rows = lift_all.read_census(CENSUS / (path.stem + "_functions.tsv"))
    pe = pefile.PE(str(path))
    base = pe.OPTIONAL_HEADER.ImageBase
    entries = {a for a, _ in rows}
    required = {base + pe.OPTIONAL_HEADER.AddressOfEntryPoint}
    required.update(base + s.address for s in pe.DIRECTORY_ENTRY_EXPORT.symbols)
    if required - entries or any(not base <= a < base + pe.OPTIONAL_HEADER.SizeOfImage for a in entries):
        raise ValueError(f"{file}: census must cover DllMain and every export within the mapped image")
    return rows


def part_count(rows) -> int:
    # Keep generated C small enough for parallel clang on a laptop.
    return (len(rows) + 1499) // 1500


def lift_part(task):
    """A full lift (raw_dir set) pickles items for cross-shard ICF; a surgical one (raw_dir None) writes the C file."""
    file, rows, part, count, raw_dir = task
    path = target.IMG / file
    lift_all.init_worker(rows, path)
    addrs = [a for a, _ in rows[part::count]]
    prefix = "img_" + path.stem
    if raw_dir is None:
        return file, lift_all.lift_shard((part, addrs), prefix=prefix)
    report, _ = lift_all.lift_shard_raw((part, addrs), prefix=prefix, raw_dir=raw_dir)
    return file, report


def _dll_ranges() -> list[tuple[str, int, int]]:
    bases, _ = target.bases()
    slot_sizes = dict(target.SLOTS)
    return [(dll, bases[dll], bases[dll] + slot_sizes[dll]) for dll in DLLS]


def prune_dropped_shards() -> list[str]:
    """Delete img_<stem>_NNN.c of images the target no longer lifts (GOG's common.dll and Galaxy.dll when the host
    answers their Steam exports). The lift owns build/<target>/gen/img_*.c, so a stale shard left behind would be
    compiled again by dist_build.py / build_wasm.py; target.dll_shard_ok filters those too."""
    keep = {Path(d).stem.lower() for d in DLLS}
    keep |= {"mafia2_late"} | {k + "_late" for k in keep}          # lift_late.py writes img_<stem>_late_000.c
    removed = []
    for path in sorted(lift_all.OUT.glob("img_*.c")):
        m = re.fullmatch(r"img_(.+)_\d{3}\.c", path.name)
        if m and m.group(1).lower() not in keep:
            path.unlink()
            removed.append(path.name)
    return removed


def _parse_dll_shard_specs(raw_values: list[str] | None) -> list[tuple[str, int | None]]:
    """Parse selectors like 'PhysXCore:0', 'img_PhysXCore_000', 'img_PhysXCore_000.c', or 'PhysXCore'."""
    if not raw_values:
        return []
    by_stem = {Path(d).stem.lower(): d for d in DLLS}
    by_name = {d.lower(): d for d in DLLS}
    out: list[tuple[str, int | None]] = []
    for item in raw_values:
        for tok in item.split(","):
            tok = tok.strip()
            if not tok:
                continue
            m = re.fullmatch(r"(?:img_)?(.+?)_(\d{3})(?:\.c)?", tok)
            if m and m.group(1).lower() in by_stem:
                out.append((by_stem[m.group(1).lower()], int(m.group(2))))
                continue
            if ":" in tok:
                name, part_s = tok.rsplit(":", 1)
                dll = by_stem.get(name.lower()) or by_name.get(name.lower())
                if not dll:
                    raise ValueError(f"unknown DLL in shard selector: {tok!r}")
                out.append((dll, int(part_s)))
                continue
            dll = by_stem.get(tok.lower()) or by_name.get(tok.lower())
            if not dll:
                raise ValueError(f"unknown DLL shard selector: {tok!r}")
            out.append((dll, None))
    return out


def relift_vas(vas: list[int], *, jobs: int = 6, full_shard: bool = False) -> list[dict]:
    """Surgically re-lift ONLY the DLL function(s)/part(s) containing the given guest VAs."""
    lift_all.OUT.mkdir(parents=True, exist_ok=True)
    ranges = _dll_ranges()
    by_dll: dict[str, list[int]] = collections.defaultdict(list)
    for va in vas:
        matched = None
        for dll, lo, hi in ranges:
            if lo <= va < hi:
                matched = dll
                break
        if matched is None:
            raise ValueError(f"VA 0x{va:x} does not fall inside any target DLL slot")
        by_dll[matched].append(va)

    reports: list[dict] = []
    for dll, dll_vas in by_dll.items():
        path = target.IMG / dll
        rows = read_entries(dll)
        count = part_count(rows)
        prefix = "img_" + path.stem
        lift_all.init_worker(rows, path)
        part_entries = lift_all.resolve_vas_in_rows(dll_vas, rows, count, lift_all._LIFTER, prefix)
        for part in sorted(part_entries):
            part_addrs = [a for a, _ in rows[part::count]]
            part_path = lift_all.OUT / f"{prefix}_{part:03d}.c"
            if not full_shard and part_path.is_file():
                rep = lift_all.splice_functions_in_shard(
                    part, part_addrs, part_entries[part], lift_all._LIFTER, lift_all._ALL_FUNC_SET, prefix
                )
            else:
                rep = lift_all.lift_shard_parallel(part, part_addrs, rows, path, jobs, prefix)
            rep["dll"] = dll
            reports.append(rep)
    return reports


def relift_shards(specs: list[tuple[str, int | None]], *, jobs: int = 6) -> list[dict]:
    """Relift only the specified DLL shard(s) in parallel, leaving all other DLLs and dispatch_table.c intact."""
    lift_all.OUT.mkdir(parents=True, exist_ok=True)
    tasks: list[tuple[str, list[tuple[int, str]], int, int, None]] = []
    seen: set[tuple[str, int]] = set()
    rows_cache: dict[str, list[tuple[int, str]]] = {}
    for dll, part in specs:
        if dll not in rows_cache:
            rows_cache[dll] = read_entries(dll)
        rows = rows_cache[dll]
        count = part_count(rows)
        parts = list(range(count)) if part is None else [part]
        for p in parts:
            if not (0 <= p < count):
                raise ValueError(f"{dll}: part {p} out of range 0..{count - 1}")
            if (dll, p) not in seen:
                seen.add((dll, p))
                tasks.append((dll, rows, p, count, None))

    reports: list[dict] = []
    if len(tasks) == 1 and jobs > 1:
        dll, rows, part, count, _ = tasks[0]
        path = target.IMG / dll
        addrs = [a for a, _ in rows[part::count]]
        rep = lift_all.lift_shard_parallel(part, addrs, rows, path, jobs, "img_" + path.stem)
        rep["dll"] = dll
        reports.append(rep)
    else:
        with ProcessPoolExecutor(min(jobs, max(1, len(tasks)))) as pool:
            for dll, rep in pool.map(lift_part, tasks):
                rep["dll"] = dll
                reports.append(rep)
    return reports


def main():
    import pickle
    import tempfile
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--jobs", type=int, default=6)
    parser.add_argument("--reuse-census", action="store_true")
    parser.add_argument("--only-va", action="append", help="Relift only the DLL function/shard containing these hex VA(s)")
    parser.add_argument("--only-shards", action="append", help="Relift only these DLL shard(s), e.g. PhysXCore:0 or img_PhysXCore_000")
    parser.add_argument("--full-shard", action="store_true", help="With --only-va, relift the entire containing DLL part instead of splicing")
    args = parser.parse_args()

    only_vas = lift_all.parse_va_list(args.only_va)
    only_shards = _parse_dll_shard_specs(args.only_shards)
    dropped = prune_dropped_shards()
    if dropped:
        print(f"dropped image shards removed ({len(dropped)}): {', '.join(dropped)}", flush=True)
    if only_vas or only_shards:
        started = time.perf_counter()
        reports: list[dict] = []
        if only_vas:
            reports.extend(relift_vas(only_vas, jobs=args.jobs, full_shard=args.full_shard))
        if only_shards:
            reports.extend(relift_shards(only_shards, jobs=args.jobs))
        elapsed = time.perf_counter() - started
        failed = sum(len(r["failures"]) for r in reports)
        print(json.dumps({
            "mode": "surgical",
            "elapsed_seconds": round(elapsed, 4),
            "reports": reports,
            "failed_functions": failed,
        }, indent=2))
        if failed:
            raise SystemExit("Surgical DLL lift failed")
        return

    addrs = {a for a, _ in lift_all.read_census()}
    reports = {file: [] for file in DLLS}
    rows_by_file = {}
    lift_all.OUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="icf-dll-", dir=lift_all.OUT) as raw_dir:
        raw_path = Path(raw_dir)
        with ProcessPoolExecutor(args.jobs) as pool:
            if not args.reuse_census:
                list(pool.map(census, DLLS))
            tasks = []
            for file in DLLS:
                rows = read_entries(file)
                if any(a in addrs for a, _ in rows):
                    raise ValueError(f"{file}: overlapping census")
                addrs.update(a for a, _ in rows)
                rows_by_file[file] = rows
                count = part_count(rows)
                tasks.extend((file, rows, part, count, str(raw_path)) for part in range(count))
            for file, report in pool.map(lift_part, tasks):
                reports[file].append(report)
                print(file, report["shard"], report["lifted"], flush=True)

        for file in DLLS:
            path = target.IMG / file
            prefix = "img_" + path.stem
            parts = sorted(reports[file], key=lambda r: r["shard"])
            shard_items = [(r["shard"], pickle.loads((raw_path / f"{prefix}_{r['shard']:03d}.pkl").read_bytes()))
                           for r in parts]
            icf_stats = lift_all.finalize_icf_shards(shard_items, path, rows_by_file[file], prefix=prefix, out_dir=lift_all.OUT)
            print(f"{file} ICF: {icf_stats}", flush=True)

    (lift_all.OUT / "lift_dlls_stats.json").write_text(json.dumps(reports, indent=2) + "\n")
    failed = False
    for file, parts in reports.items():
        fails = sum(len(r["failures"]) for r in parts)
        oversized = sum(len(r["oversized"]) for r in parts)
        traps = sum(sum(r["trap_histogram"].values()) for r in parts)
        print(file, "functions", sum(r["functions"] for r in parts),
              "failed", fails, "oversized", oversized, "trap events", traps)
        failed |= bool(fails or oversized)
    if failed:
        raise SystemExit("Inspect build/gen/lift_dlls_stats.json before merging dispatch")
    lift_all.write_dispatch(sorted(addrs))
    print("Merged functions:", len(addrs))


if __name__ == "__main__":
    main()
