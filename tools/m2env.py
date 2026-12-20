#!/usr/bin/env python3
"""Where this machine keeps the game, the builds and the scratch: one answer for every tool.

Each M2_* variable comes from the process environment, else from tools/local.env (KEY=VALUE lines, never in git),
else from the default below. Every default is inside the repository; tools/local.env is where a machine says otherwise.

  python3 tools/m2env.py            shell assignments (tools/m2env.sh evals them)
  python3 tools/m2env.py --json     the same as JSON (tools/m2env.mjs)
  python3 tools/m2env.py --table    each variable, its value here and what it is
In Python: `import m2env` then m2env.GAME, m2env.PE_DIR, ... (Path, or None when an optional one is unset).
"""
import json
import os
from pathlib import Path
import shlex
import shutil
import sys

ROOT = Path(__file__).resolve().parent.parent

# name, default ({ROOT} and earlier names expand; "" = unset), what it is
VARS = [
    ("M2_GAME", "{ROOT}/.downloads/gog/game", "your GOG Mafia II install: the folder holding pc/, edit/ and 3rd/"),
    ("M2_WORK", "{ROOT}/build/work", "object cache, lifter binaries, cargo target and other scratch"),
    ("M2_BUILDS", "{ROOT}/build/builds", "finished builds: <name>_split/"),
    ("M2_RUNS", "{ROOT}/build/runs", "logs and screenshots of browser runs"),
    ("M2_SAVES", "{ROOT}/build/saves", "save files of the play server"),
    ("M2_PE_DIR", "{M2_WORK}/img", "the 10 program images as the build maps them (tools/setup.sh writes them)"),
    ("M2_PHYSX", "{M2_WORK}/physx", "PhysX 2.8.3 runtime: Engine/v2.8.3/PhysXCore.dll, PhysXCooking.dll (tools/setup.sh)"),
    ("M2_MOVIES", "{M2_WORK}/movies", "optional: converted .bkm movies (tools/setup.sh --movies)"),
    ("M2_PACK", "{M2_WORK}/boot.pack", "optional: boot pack, rebuilt from tools/boot.req when missing or stale"),
    ("M2_LIFTERS", "{M2_WORK}/x2w_bins", "lifter binaries, one per version of tools/recomp/x2w_rs"),
    ("M2_CARGO_TARGET", "{M2_WORK}/cargo-target", "cargo target folder of the lifter"),
    ("M2_PORT", "5180", "port of the play server (browser saves belong to the origin: keep it stable)"),
    ("M2_SEED_REF", "", "optional: folder with pipe_seed*.json to copy into each build"),
    ("M2_CHROME", "", "optional: browser binary for the tests (default: chrome-bot on PATH, else Playwright's own)"),
    ("M2_TMP", "", "optional: TMPDIR for builds and tests"),
    ("M2_SPARSEIMAGE", "", "optional: disk image to attach when M2_WORK is not there"),
    ("M2_PRUNE", "", "optional: glob under M2_BUILDS; `ship.sh deploy` keeps its newest three"),
]


def _local():
    out, f = {}, ROOT / "tools/local.env"
    if f.is_file():
        for line in f.read_text().splitlines():
            line = line.strip()
            if line and not line.startswith("#") and "=" in line:
                k, v = line.split("=", 1)
                v = v.strip()
                if len(v) > 1 and v[0] == v[-1] and v[0] in "'\"":
                    v = v[1:-1]
                out[k.strip().removeprefix("export ").strip()] = v
    return out


def resolve():
    local, out = _local(), {"ROOT": str(ROOT)}
    for name, default, _ in VARS:
        v = os.environ.get(name) or local.get(name) or default.format(**out)
        out[name] = os.path.expanduser(os.path.expandvars(v)) if v else ""
    if not out["M2_CHROME"]:
        out["M2_CHROME"] = shutil.which("chrome-bot") or ""
    del out["ROOT"]
    return out


ENV = resolve()
for _k, _v in ENV.items():
    globals()[_k[3:]] = _v if _k == "M2_PORT" else (Path(_v) if _v else None)
PORT = int(PORT)  # noqa: F821


def existing(path):
    """`path` when it is a folder (or file) that is there, else None: optional inputs are passed only when present."""
    return path if path is not None and Path(path).exists() else None


if __name__ == "__main__":
    if "--json" in sys.argv:
        print(json.dumps({"ROOT": str(ROOT), **ENV}))
    elif "--table" in sys.argv:
        for name, _, doc in VARS:
            print(f"{name:16} {ENV[name] or '(unset)':60} {doc}")
    else:
        print("\n".join(f"{k}={shlex.quote(v)}" for k, v in ENV.items()))
