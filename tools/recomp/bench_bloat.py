#!/usr/bin/env python3
"""Reproducible WASM bloat & ICF benchmark for the Mafia II static recompiler (tools/recomp/lift.py).

Measures x86 bytes, lifted C bytes, compiled WASM Code-section bytes, compile wall time, and ICF folding
on a stratified 2,000-function sample of mafia2.exe (and optional full-image Galaxy.dll / build/gog/gen check).

Usage:
  python3 tools/recomp/bench_bloat.py [--n 2000] [--jobs 8] [--compare-head] [--check-gen]
"""
from __future__ import annotations

import argparse
import collections
import concurrent.futures
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))
import lift
import lift_all
import target


def leb(b: bytes, i: int) -> tuple[int, int]:
    r = s = 0
    while True:
        x = b[i]
        i += 1
        r |= (x & 0x7f) << s
        s += 7
        if x < 0x80:
            return r, i


def wasm_code_bytes(data: bytes) -> int:
    i = 8
    while i < len(data):
        sid = data[i]
        i += 1
        n, i = leb(data, i)
        start = i
        if sid == 10:
            return n
        i = start + n
    return 0


def _lift_worker(args):
    py_dir, img_path, all_funcs, addrs, apply_icf = args
    if py_dir:
        sys.path.insert(0, py_dir)
        import lift_base as mod
        prologue = '#include "rt.h"\n'
    else:
        mod = lift
        prologue = lift.PROLOGUE
    lf = mod.Lifter(str(img_path), funcs=all_funcs)
    fset = set(all_funcs)
    out = []
    for a in addrs:
        body_insns, _, _ = lf.body(a)
        xb = sum(i.size for i in body_insns.values())
        c = lf.lift(a, lifted=fset)
        icf = lf.info.get("icf", ("unique", f"{a:x}")) if apply_icf else ("unique", f"{a:x}")
        out.append((a, xb, len(body_insns), c, icf))
    return prologue, out


def _compile_chunks(cc: str, bodies: list[str], prologue: str, flags: list[str], extra_hdr: str = "", jobs: int = 8):
    buckets = [[] for _ in range(jobs)]
    weights = [0] * jobs
    for code in sorted(bodies, key=len, reverse=True):
        idx = min(range(jobs), key=weights.__getitem__)
        buckets[idx].append(code)
        weights[idx] += len(code)

    chunks = []
    for b in buckets:
        if not b:
            continue
        body = "".join(b)
        f_refs = set(re.findall(r"\bf_([0-9a-f]+)\s*\(", body))
        icf_refs = set(re.findall(r"\bicf_([0-9a-f]+)\s*\(", body))
        hdr = (
            prologue + extra_hdr
            + "".join(f"void f_{t}(Ctx *c);\n" for t in sorted(f_refs))
            + "".join(f"void icf_{t}(Ctx *c, uint32_t _d);\n" for t in sorted(icf_refs))
        )
        chunks.append((hdr, body))

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)

        def one(item):
            i, hdr, body = item
            obj = td_path / f"c_{i}.o"
            subprocess.run(
                [cc, *flags, "-msimd128", "-Wno-everything", "-I" + str(ROOT / "host"),
                 "-DRN_LIFTED", "-fno-strict-aliasing", "-c", "-x", "c", "-", "-o", str(obj)],
                input=(hdr + body).encode("utf-8"),
                check=True,
            )
            return wasm_code_bytes(obj.read_bytes())

        t0 = time.perf_counter()
        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            code_sz = sum(pool.map(one, [(i, h, b) for i, (h, b) in enumerate(chunks)]))
        return time.perf_counter() - t0, code_sz


def run_sample_bench(cc: str, n_sample: int, jobs: int, compare_head: bool):
    rows = lift_all.read_census(target.EXE_CENSUS)
    all_funcs = {a: k for a, k in rows}
    addrs = [a for a, _ in rows]
    sample = addrs[::max(1, len(addrs) // n_sample)][:n_sample]

    def lift_all_items(py_dir, apply_icf):
        t0 = time.perf_counter()
        with concurrent.futures.ProcessPoolExecutor(jobs) as pool:
            res = list(pool.map(_lift_worker, [(py_dir, target.EXE, all_funcs, sample[i::jobs], apply_icf) for i in range(jobs)]))
        prologue = res[0][0]
        items = [x for _, sub in res for x in sub]
        return time.perf_counter() - t0, prologue, items

    variants = []
    if compare_head:
        with tempfile.TemporaryDirectory() as td_base:
            base_py = subprocess.check_output(["git", "-C", str(ROOT), "show", "HEAD:tools/recomp/lift.py"], text=True)
            (Path(td_base) / "lift_base.py").write_text(base_py)
            dt_l, prol, items = lift_all_items(td_base, False)
            variants.append(("HEAD_baseline", dt_l, prol, [x[3] for x in items], items))

    dt_l, prol, items = lift_all_items(None, True)
    variants.append(("current_opt", dt_l, prol, [x[3] for x in items], items))

    tot_x86 = sum(x[1] for x in items)
    tot_insns = sum(x[2] for x in items)
    print(f"Sample: {len(items)} mafia2.exe functions | x86={tot_x86:,d} B ({tot_insns:,d} insns)")

    nochk_hdr = "#undef CHK\n#define CHK(a,n,at) ((void)0)\n"
    configs = [
        ("O1+CHK", ["-O1"], ""),
        ("O1+TRAP", ["-O1", "-DRN_FAULT_TRAP"], ""),
        ("Oz+TRAP", ["-Oz", "-DRN_FAULT_TRAP"], ""),
        ("O1+NOCHK", ["-O1"], nochk_hdr),
        ("Oz+NOCHK", ["-Oz"], nochk_hdr),
    ]
    for vname, dt_lift, prologue, bodies, _ in variants:
        c_bytes = sum(len(b) for b in bodies)
        print(f"\n[{vname}] lift={dt_lift:.2f}s | C={c_bytes:,d} B ({c_bytes / tot_x86:.2f}x x86)")
        for cname, flags, hdr_x in configs:
            wall, code_sz = _compile_chunks(cc, bodies, prologue, flags, hdr_x, jobs=jobs)
            print(f"  {cname:10s}: wall={wall:5.2f}s  wasm_CODE={code_sz:9,d} B  bloat={code_sz / tot_x86:5.2f}x  B/insn={code_sz / tot_insns:5.1f}")


def check_gen_stats(cc: str, jobs: int):
    gen = target.GEN
    exe_shards = sorted(gen.glob("shard_*.c"))
    dll_shards = sorted(gen.glob("img_*.c"))
    if not exe_shards:
        raise SystemExit(f"No shards in {gen}; run lift_all.py first")
    c_exe = sum(p.stat().st_size for p in exe_shards)
    c_dll = sum(p.stat().st_size for p in dll_shards)
    icf_files = sorted(gen.glob("*_icf.json"))
    strict_cnt = sum(len(re.findall(r'"[0-9a-f]+"', p.read_text())) // 2 for p in icf_files)
    icf_defs = sum(len(re.findall(rb"\nvoid icf_[0-9a-fA-F]+\(Ctx \*c, uint32_t _d\) \{", p.read_bytes())) for p in exe_shards + dll_shards)
    f_defs = sum(len(re.findall(rb"\nvoid f_[0-9a-fA-F]+\(Ctx \*c\) \{", p.read_bytes())) for p in exe_shards + dll_shards)
    print(f"\n[gen_summary] {len(exe_shards)} exe shards ({c_exe:,d} B C) + {len(dll_shards)} dll shards ({c_dll:,d} B C)")
    print(f"  total C={c_exe + c_dll:,d} B | unique f_ defs={f_defs:,d}, icf_ delta bodies={icf_defs:,d}, strict 0-byte aliases={strict_cnt:,d}")

    # Compile shard_000 + img_Galaxy_000 (if present) across O1+TRAP and Oz+NOCHK
    sample_shards = [exe_shards[0]] + ([gen / "img_Galaxy_042.c"] if (gen / "img_Galaxy_042.c").exists() else [])
    for p in sample_shards:
        data = p.read_bytes()
        for cname, flags, hdr_x in [("O1+CHK", ["-O1"], b""), ("O1+TRAP", ["-O1", "-DRN_FAULT_TRAP"], b""), ("O1+NOCHK", ["-O1"], b"#undef CHK\n#define CHK(a,n,at) ((void)0)\n"), ("Oz+NOCHK", ["-Oz"], b"#undef CHK\n#define CHK(a,n,at) ((void)0)\n")]:
            src_bytes = data.replace(b'#include "rt.h"\n', b'#include "rt.h"\n' + hdr_x, 1) if hdr_x else data
            with tempfile.NamedTemporaryFile(suffix=".o") as o:
                t0 = time.perf_counter()
                subprocess.run(
                    [cc, *flags, "-msimd128", "-Wno-everything", "-I" + str(ROOT / "host"),
                     "-DRN_LIFTED", "-fno-strict-aliasing", "-c", "-x", "c", "-", "-o", o.name],
                    input=src_bytes, check=True,
                )
                sz = wasm_code_bytes(Path(o.name).read_bytes())
                print(f"  {p.name:18s} {cname:9s}: {time.perf_counter()-t0:5.2f}s  wasm_CODE={sz:9,d} B")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--n", type=int, default=2000)
    ap.add_argument("--jobs", type=int, default=8)
    ap.add_argument("--emcc", default=shutil.which("emcc") or "/opt/homebrew/bin/emcc")
    ap.add_argument("--compare-head", action="store_true")
    ap.add_argument("--check-gen", action="store_true")
    args = ap.parse_args()
    if not Path(args.emcc).exists():
        raise SystemExit(f"emcc not found: {args.emcc}")
    run_sample_bench(args.emcc, args.n, args.jobs, args.compare_head)
    if args.check_gen:
        check_gen_stats(args.emcc, args.jobs)


if __name__ == "__main__":
    main()
