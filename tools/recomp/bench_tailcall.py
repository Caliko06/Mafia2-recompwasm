#!/usr/bin/env python3
"""A/B the lifter's RN_TAILCALL codegen on the real Mafia II shards.

    RN_TAILCALL=1 python3 tools/recomp/lift_all.py --out build/bench/gen_tc   # relift only (about 2 min, 10 jobs)
    python3 tools/recomp/bench_tailcall.py            # compile both, link both, measure size and run the bench

Both modules hold the same guest code with the same host objects; only the tail-call transform differs, so every
byte and every nanosecond in the report is attributable to it.
"""
from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/recomp"))
import target  # noqa: E402
import wasm_chunks  # noqa: E402
from bench_split import gzip_size, load_time, metrics, sections  # noqa: E402

GEN_TC = ROOT / "build/bench/gen_tc"
OBJ_TC = ROOT / "build/bench/obj_tc"
WORK = ROOT / "build/bench/tailcall"
EXPORTS = ["_f_408e00", "_icf_408e00"]


def link(objects: list[Path], out: Path) -> tuple[float, int]:
    t = time.monotonic()
    subprocess.run(["emcc", "-O1", "-pthread", *map(str, objects), "-o", str(out),
                    "-sINITIAL_MEMORY=2048MB", "-sALLOW_MEMORY_GROWTH=1", "-sMAXIMUM_MEMORY=4GB",
                    "-sSTACK_SIZE=4MB", "-sDEFAULT_PTHREAD_STACK_SIZE=4MB", "-sPROXY_TO_PTHREAD=1",
                    "-sPTHREAD_POOL_SIZE=10", "-sEXIT_RUNTIME=1", "-sERROR_ON_UNDEFINED_SYMBOLS=1",
                    "-sMODULARIZE=1", "-sEXPORT_NAME=Mafia2",
                    "-sEXPORTED_FUNCTIONS=" + ",".join(["_main", "_free", *EXPORTS]),
                    "-sFORCE_FILESYSTEM=1", "-sENVIRONMENT=web,worker,node"],
                   check=True)
    return time.monotonic() - t, out.with_suffix(".wasm").stat().st_size


def counts(path: Path) -> dict:
    """Instruction counts from wasm-opt --metrics: Call/Return are enough to read the tail-call conversions
    (a converted tail call keeps Call and drops its Return), and this does not stream 660 MiB of text."""
    m = metrics(path)
    return {"call": m.get("Call", 0), "return": m.get("Return", 0), "funcs": m.get("funcs")}


def main() -> None:
    WORK.mkdir(parents=True, exist_ok=True)
    if not GEN_TC.is_dir():
        raise SystemExit(f"no {GEN_TC}; run: RN_TAILCALL=1 python3 tools/recomp/lift_all.py --out {GEN_TC}")
    base_objs = sorted((target.FULL.parent / "wasm/obj").glob("*.o"))
    keep = [o for o in base_objs if not o.stem.startswith("shard_")]
    tc_sources = sorted(GEN_TC.glob("shard_*.c"))
    os.environ["RN_TAILCALL"] = "1"
    t = time.monotonic()
    tc_objs = wasm_chunks.compile_shards(tc_sources, OBJ_TC, 9, "emcc", "-O1")
    tc_compile = time.monotonic() - t
    os.environ.pop("RN_TAILCALL")
    out = {}
    for label, objs in (("baseline", keep + [o for o in base_objs if o not in keep]), ("tailcall", keep + tc_objs)):
        js = WORK / f"{label}.js"
        link_s, _ = link(objs, js)
        wasm = js.with_suffix(".wasm")
        sec = sections(wasm.read_bytes())
        out[label] = {"wasm": str(wasm), "bytes": wasm.stat().st_size, "gzip6": gzip_size(wasm),
                      "code_bytes": sec["code"], "link_seconds": round(link_s, 1),
                      **counts(wasm), "load": load_time(wasm)}
        print(json.dumps({label: out[label]}, sort_keys=True), flush=True)
    out["tailcall"]["compile_seconds"] = round(tc_compile, 1)
    b, t_ = out["baseline"], out["tailcall"]
    out["delta"] = {
        "bytes": t_["bytes"] - b["bytes"], "bytes_pct": round(100 * (t_["bytes"] - b["bytes"]) / b["bytes"], 2),
        "code_bytes": t_["code_bytes"] - b["code_bytes"],
        "code_pct": round(100 * (t_["code_bytes"] - b["code_bytes"]) / b["code_bytes"], 2),
        "compile_ms": round(t_["load"]["compile_ms"] - b["load"]["compile_ms"], 1),
    }
    (WORK / "tailcall.json").write_text(json.dumps(out, indent=2) + "\n")
    print(json.dumps({"delta": out["delta"]}, sort_keys=True))


if __name__ == "__main__":
    main()
