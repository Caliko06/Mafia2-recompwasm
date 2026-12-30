#!/usr/bin/env python3
"""Compile and link the target's native binary (tools/recomp/target.py, RN_TARGET): <full>/mafia2_full.

Incremental and local: every generated C file in <gen> (exe shards, DLL and late image parts, dispatch_table.c,
image_tables.c) and every host source is compiled only when its object is missing or older than the source or a
host header it includes (followed through #include "..."). Then everything links into one binary.

  python3 tools/recomp/dist_build.py [--host-only]
  --host-only     compile only host sources and image_tables.c (generated shards must already have objects)
  RN_JOBS=N       parallel clang processes (default 8; a 25 MB shard at -O0 takes about 1-2 GB of RAM)
  RN_HOST_KEEP=d3d9,gpu   reuse those host objects as they are (another lane is mid-edit on their sources)
  RN_PAR=1        parallel guest threads (census/parallel-threads.md): <full>/obj_par, <full>/mafia2_full_par
Run from anywhere; native runs start from the repository root: ./build/gog/full/mafia2_full
"""
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import target

REPO = str(target.ROOT)
GEN_DIR = str(target.GEN)
# RN_PAR=1: the parallel-threads build (host/rt.h tso_*, host/threads.c rn_par) in its own objects and binary.
PAR = os.environ.get("RN_PAR") == "1"
OBJ_DIR = str(target.FULL / ("obj_par" if PAR else "obj"))
OUT_BIN = str(target.BIN) + ("_par" if PAR else "")
HOST = os.path.join(REPO, "host")
GEN_FLAGS = ("-O0", "-Wno-everything") + (("-DRN_PAR",) if PAR else ())
# The host runtime (ported from payne2-RE host/). build/spike/host_boot.c stays on disk, unlinked.
HOST_SRCS = [os.path.join(HOST, f + ".c") for f in (
    "main", "dispatch", "cpu", "fast", "prof_va", "win32", "threads", "files", "user32", "gdi32", "dinput8", "input", "images", "dsound", "mafia", "net", "nt6",
    "galaxy", "bink", "d3d9", "gpu", "sm3", "parbench", "snap", "physx_cloth", "physx_cloth_solve", "mp3_fast")]
HOST_FLAGS = ("-O1", "-g", "-std=gnu11", "-Wall", "-Wno-unused-function", "-Wno-unknown-pragmas") + (("-DRN_PAR",) if PAR else ())


def obj_of(src, host=False):
    return os.path.join(OBJ_DIR, ("host_" if host else "") + os.path.basename(src) + ".o")


INCLUDE = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.M)
_deps = {}


def host_headers(path, head=None):
    """The host/*.h files `path` includes, directly or through other host headers. Generated shards include their
    headers in the first lines, so only `head` bytes of them are read."""
    with open(path, "rb") as f:
        text = f.read(head) if head else f.read()
    out = set()
    for name in INCLUDE.findall(text):
        h = os.path.join(HOST, name.decode())
        if os.path.exists(h) and h not in out:
            out.add(h)
            if h not in _deps:
                _deps[h] = set()            # cycle guard
                _deps[h] = host_headers(h)
            out |= _deps[h]
    return out


def stale(src, obj):
    if not os.path.exists(obj):
        return True
    t = os.path.getmtime(obj)
    if os.path.getmtime(src) > t:
        return True
    return any(os.path.getmtime(h) > t for h in host_headers(src, None if src.startswith(HOST) else 4096))


def compile_one(src, obj, flags):
    t0 = time.time()
    r = subprocess.run(["clang", *flags, "-fno-asynchronous-unwind-tables", "-c", f"-I{HOST}", src, "-o", obj + ".tmp"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"clang failed on {src}:\n{r.stderr[:3000]}")
    os.replace(obj + ".tmp", obj)
    if r.stderr.strip():
        print(r.stderr.strip()[:3000], flush=True)
    return os.path.basename(src), time.time() - t0


def main():
    t0 = time.time()
    host_only = "--host-only" in sys.argv
    os.makedirs(OBJ_DIR, exist_ok=True)
    shards = sorted(glob.glob(os.path.join(GEN_DIR, "shard_*.c")))
    images_all = sorted(glob.glob(os.path.join(GEN_DIR, "img_*.c")))
    images = [p for p in images_all if target.dll_shard_ok(p)]
    if len(images) != len(images_all):
        # Shards of images this target no longer lifts (GOG common.dll/Galaxy.dll): lifting them again would link
        # 64,304 functions the dispatch table does not name (tools/recomp/target.py dll_shard_ok).
        print(f"[build] skipping {len(images_all) - len(images)} shard(s) of images the target does not lift", flush=True)
    table = os.path.join(GEN_DIR, "image_tables.c")
    gen = shards + images + [os.path.join(GEN_DIR, "dispatch_table.c")]
    host = [(s, obj_of(s, True), HOST_FLAGS) for s in HOST_SRCS + [table]]
    keep = {k + ".c" for k in os.environ.get("RN_HOST_KEEP", "").split(",") if k}
    todo = [(s, o, f) for s, o, f in host if not (os.path.basename(s) in keep and os.path.exists(o)) and stale(s, o)]
    if not host_only:
        # Biggest first, so the long shards do not start last.
        todo = sorted(((s, obj_of(s), GEN_FLAGS) for s in gen if stale(s, obj_of(s))),
                      key=lambda t: -os.path.getsize(t[0])) + todo
    jobs = int(os.environ.get("RN_JOBS", "8"))
    print(f"[build] target {target.NAME}: {len(todo)} of {len(gen) + len(host)} objects stale, {jobs} jobs", flush=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        for f in concurrent.futures.as_completed([ex.submit(compile_one, *t) for t in todo]):
            nm, dt = f.result()
            print(f"[build] {nm} {dt:.1f}s", flush=True)

    objs = [obj_of(s) for s in gen] + [o for _, o, _ in host]
    missing = [o for o in objs if not os.path.exists(o)]
    if missing:
        sys.exit(f"[build] missing objects: {missing[:8]}")
    t_ld = time.time()
    if os.path.exists(OUT_BIN):
        os.remove(OUT_BIN)
    r = subprocess.run(["clang", "-Wl,-no_compact_unwind", *objs, "-lm", "-lpthread", "-o", OUT_BIN], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("[build] LINK FAILED:\n" + r.stderr[:6000])
    print(f"[build] linked {OUT_BIN} ({os.path.getsize(OUT_BIN) / 2**20:.1f} MB) in {time.time() - t_ld:.1f}s, "
          f"total {time.time() - t0:.1f}s", flush=True)


if __name__ == "__main__":
    main()
