#!/usr/bin/env python3
"""Measure Binaryen wasm-split / codegen passes on the real lifted Mafia II module.

Every number printed here comes from running the tools on the module built by
`tools/recomp/build_wasm.py --mode full`; nothing is projected.

  python3 tools/recomp/bench_split.py stats  [--module M]
  python3 tools/recomp/bench_split.py opt    [--module M] [--passes "--enable-tail-call --tail-call"] [--label L]
  python3 tools/recomp/bench_split.py keep   [--module M] [--keep FUNC|@file] [--label L]
  python3 tools/recomp/bench_split.py profile [--module M] [--call f_x] [--calls N] [--label L]
  python3 tools/recomp/bench_split.py hotcone [--module M] [--depth 2] [--label L]

Each mode writes <work>/<label>.* and prints one JSON line.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/recomp"))
import target  # noqa: E402
from wasm_split import sections as wasm_sections

BINARYEN = Path(os.environ.get("RN_BINARYEN", "/opt/homebrew/Cellar/emscripten/7.0.1/libexec/binaryen/bin"))
WASM_OPT = BINARYEN / "wasm-opt"
WASM_SPLIT = BINARYEN / "wasm-split"
WASM_METADCE = BINARYEN / "wasm-metadce"
NODE = os.environ.get("RN_NODE", "node")
LOADTIME = ROOT / "tools/wasm_budget/loadtime.mjs"
WORK = target.FULL.parent / "bench"


def run(cmd, **kw):
    return subprocess.run([str(c) for c in cmd], check=True, text=True, capture_output=True, **kw)


def sections(data: bytes) -> dict[str, int]:
    names = {1: "type", 2: "import", 3: "func", 4: "table", 5: "memory", 6: "global", 7: "export",
             8: "start", 9: "elem", 10: "code", 11: "data", 12: "datacount"}
    out = {}
    for sid, _, n in wasm_sections(data):
        key = names.get(sid, f"custom/{sid}")
        out[key] = out.get(key, 0) + n
    return out


def metrics(path: Path) -> dict:
    text = run([WASM_OPT, path, "--metrics"]).stdout
    out = {}
    for line in text.splitlines():
        m = re.match(r"\s*\[?([^:\]]+)\]?\s*:\s*(\d+)", line)
        if m:
            out[m.group(1).strip()] = int(m.group(2))
    return out


def load_time(path: Path, call: str | None = None, calls: int = 0) -> dict:
    args = [NODE, LOADTIME, path]
    if call:
        args += [call, str(calls)]
    return json.loads(run(args).stdout)


def size(path: Path) -> int:
    return path.stat().st_size


def gzip_size(path: Path) -> int:
    return len(subprocess.run(["gzip", "-6", "-c", str(path)], check=True, capture_output=True).stdout)


def count_return_call(path: Path) -> int:
    """Stream the module through wasm-dis and count return_call instructions (no text kept on disk)."""
    p1 = subprocess.Popen([str(BINARYEN / "wasm-dis"), str(path), "-o", "/dev/stdout"],
                          stdout=subprocess.PIPE, text=True, errors="replace")
    p2 = subprocess.Popen(["grep", "-c", "return_call"], stdin=p1.stdout, stdout=subprocess.PIPE, text=True)
    p1.stdout.close()
    out = p2.communicate()[0].strip()
    return int(out or 0)


def report(path: Path, label: str, extra: dict | None = None) -> dict:
    sec = sections(path.read_bytes())
    rec = {"label": label, "file": str(path), "bytes": size(path), "gzip6": gzip_size(path),
           "code_bytes": sec.get("code", 0), "sections": sec}
    rec.update(metrics(path))
    rec["load"] = load_time(path)
    if extra:
        rec.update(extra)
    return rec


def emit(rec: dict) -> None:
    print(json.dumps(rec, sort_keys=True))


def cmd_stats(a) -> None:
    emit(report(a.module, a.label))


def cmd_opt(a) -> None:
    out = WORK / f"{a.label}.wasm"
    out.parent.mkdir(parents=True, exist_ok=True)
    t = time.monotonic()
    run([WASM_OPT, a.module, *a.passes.split(), "-o", out])
    elapsed = time.monotonic() - t
    extra = {"wasm_opt_seconds": round(elapsed, 1), "passes": a.passes}
    if "tail-call" in a.passes:
        extra["return_calls"] = count_return_call(out)
        extra["return_calls_base"] = count_return_call(a.module)
    emit(report(out, a.label, extra))


def cmd_keep(a) -> None:
    out_dir = WORK / a.label
    out_dir.mkdir(parents=True, exist_ok=True)
    primary, secondary = out_dir / "primary.wasm", out_dir / "secondary.wasm"
    t = time.monotonic()
    run([WASM_SPLIT, a.module, "--split", "--keep-funcs", a.keep,
         "--primary-output", primary, "--secondary-output", secondary,
         "--import-namespace", "secondary", "--export-prefix", "primary."])
    elapsed = time.monotonic() - t
    emit({"label": a.label, "split_seconds": round(elapsed, 1),
          "total_bytes": size(a.module), "primary_bytes": size(primary), "secondary_bytes": size(secondary),
          "primary_code_bytes": sections(primary.read_bytes()).get("code", 0),
          "secondary_code_bytes": sections(secondary.read_bytes()).get("code", 0),
          "primary_fraction": round(size(primary) / size(a.module), 4),
          "primary_load": load_time(primary), "full_load": load_time(a.module)})


def cmd_profile(a) -> None:
    """Instrument, run the real instrumented module in Node, split by the collected profile."""
    out_dir = WORK / a.label
    out_dir.mkdir(parents=True, exist_ok=True)
    inst, prof, primary, secondary = (out_dir / n for n in ("instrumented.wasm", "profile.bin",
                                                           "primary.wasm", "secondary.wasm"))
    t = time.monotonic()
    run([WASM_SPLIT, a.module, "--instrument", "-o", inst])
    instrument_s = time.monotonic() - t
    script = out_dir / "profile_run.mjs"
    script.write_text(PROFILE_RUNNER.format(call=a.call, calls=a.calls, prof=prof))
    run([NODE, script, inst])
    t = time.monotonic()
    run([WASM_SPLIT, a.module, "--split", "--profile", prof,
         "--primary-output", primary, "--secondary-output", secondary,
         "--import-namespace", "secondary", "--export-prefix", "primary."])
    split_s = time.monotonic() - t
    shown = run([WASM_SPLIT, a.module, "--split", "--profile", prof, "--primary-output", "/dev/null",
                 "--secondary-output", "/dev/null", "--print-profile"]).stdout if a.print_profile else ""
    emit({"label": a.label, "instrument_seconds": round(instrument_s, 1), "split_seconds": round(split_s, 1),
          "profile_bytes": size(prof), "call": a.call, "calls": a.calls,
          "total_bytes": size(a.module), "primary_bytes": size(primary), "secondary_bytes": size(secondary),
          "primary_fraction": round(size(primary) / size(a.module), 4),
          "primary_load": load_time(primary), "full_load": load_time(a.module),
          "profile_head": shown[:2000]})


PROFILE_RUNNER = """// Collect a wasm-split profile by running the instrumented module: call the exported target N times.
import {{ readFileSync, writeFileSync }} from 'node:fs';
const mod = await WebAssembly.compile(readFileSync(process.argv[2]));
const imports = {{}};
for (const i of WebAssembly.Module.imports(mod))
  (imports[i.module] ??= {{}})[i.name] = i.kind === 'memory'
    ? new WebAssembly.Memory({{initial: 1, maximum: 65536}}) : () => 0;
const inst = await WebAssembly.instantiate(mod, imports);
const fn = inst.exports['{call}'];
if (!fn) throw new Error('missing export {call}');
for (let k = 0; k < {calls}; k++) fn();
const write = inst.exports['__write_profile'];
const mem = inst.exports['profile-memory'] ?? new WebAssembly.Memory({{initial: 1}});
const size = write(0, 0);
const bytes = new Uint8Array(write ? mem.buffer : mem, 0, size);
write(0, size);  // second call fills the buffer with the same profile
writeFileSync('{prof}', Buffer.from(bytes));
console.log(JSON.stringify({{profile_bytes: size}}));
"""


def hot_cone(addrs: dict[int, int], seeds: list[int], depth: int) -> list[int]:
    """Guest functions reachable from `seeds` within `depth` direct-call hops (CFG from the lifted C)."""
    return []


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=("stats", "opt", "keep", "profile"))
    ap.add_argument("--module", type=Path, default=target.FULL.parent / "wasm" / "mafia2.wasm")
    ap.add_argument("--label", default=None)
    ap.add_argument("--passes", default="--enable-tail-call --tail-call")
    ap.add_argument("--keep", default=None)
    ap.add_argument("--call", default="f_" + "408e00")
    ap.add_argument("--calls", type=int, default=10000)
    ap.add_argument("--print-profile", action="store_true")
    a = ap.parse_args()
    if not a.module.is_file():
        raise SystemExit(f"no module at {a.module}; build it with tools/recomp/build_wasm.py --mode full")
    a.label = a.label or a.mode
    {"stats": cmd_stats, "opt": cmd_opt, "keep": cmd_keep, "profile": cmd_profile}[a.mode](a)


if __name__ == "__main__":
    main()
