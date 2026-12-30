#!/usr/bin/env python3
"""Compile lifted Mafia II C shards to WebAssembly with content-addressed caching and optional 2-Mac distribution.

Examples:
  python3 tools/recomp/build_wasm.py --mode full
  python3 tools/recomp/build_wasm.py --mode full --dist-hosts local,air --workers 8
  python3 tools/recomp/build_wasm.py --mode full --dist-hosts local:8,air:8 --guard --opt -O2
  python3 tools/recomp/build_wasm.py --mode full --air 8
  RN_OBJ_CACHE=~/.cache/mafia2-wasm-obj python3 tools/recomp/build_wasm.py --mode full

Diagnostic spike only (never served by tools/serve_demo.py):
  python3 tools/recomp/build_wasm.py --mode active --subgraph 0xe98aad
  python3 tools/recomp/build_wasm.py --mode active --trace trace.txt
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
import target                                   # RN_TARGET=gog|demo (tools/recomp/target.py)

ROOT = target.ROOT
GEN = target.GEN
OUT = target.FULL.parent / "wasm"
FUNC = re.compile(r"(?m)^void\s+((f|icf)_([0-9a-fA-F]+))\s*\(Ctx\s*\*c")
CALL = re.compile(r"\b(f|icf)_([0-9a-fA-F]+)\s*\(c")


def run(cmd: list[str], *, capture: bool = False, input_bytes: bytes | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, check=True, text=(input_bytes is None), input=input_bytes, capture_output=capture)


def wasm_flags(opt: str, lifted: bool = True) -> list[str]:
    flags = [opt, "-msimd128", "-Wno-everything", "-I" + str(ROOT / "host")]
    if lifted:
        flags.append("-DRN_LIFTED")
    return flags


def compile_one(cc: str, src: Path, obj: Path, opt: str, lifted: bool = True) -> tuple[str, float, int]:
    obj.parent.mkdir(parents=True, exist_ok=True)
    start = time.perf_counter()
    run([cc, *wasm_flags(opt, lifted), "-c", str(src), "-o", str(obj)])
    return src.name, time.perf_counter() - start, obj.stat().st_size


def link(cc: str, objects: list[Path], output: Path, opt: str) -> tuple[float, int]:
    start = time.perf_counter()
    run([cc, *wasm_flags(opt), *map(str, objects), "-lm", "-sWASM=1", "-sALLOW_MEMORY_GROWTH=1",
         "-sENVIRONMENT=web,worker,node", "-sEXIT_RUNTIME=0", "-o", str(output)])
    return time.perf_counter() - start, output.with_suffix(".wasm").stat().st_size


def instantiate(js: Path) -> tuple[float, float] | None:
    node = shutil.which("node")
    if not node:
        return None
    script = ("const fs=require('fs'); const b=fs.readFileSync(process.argv[1]); "
              "const t0=performance.now(); const m=new WebAssembly.Module(b); "
              "const t1=performance.now(); const i={}; "
              "for(const x of WebAssembly.Module.imports(m)) (i[x.module]??={})[x.name]=()=>0; "
              "new WebAssembly.Instance(m,i); "
              "console.log(((t1-t0)/1000).toFixed(6)+' '+((performance.now()-t1)/1000).toFixed(6));")
    result = subprocess.run([node, "-e", script, str(js.with_suffix(".wasm"))],
                            check=True, text=True, capture_output=True)
    compile_s, instance_s = map(float, result.stdout.strip().split())
    return compile_s, instance_s


def find_wasm_opt(cc: str) -> Path | None:
    """Locate binaryen's wasm-opt across RN_WASM_OPT, PATH, Homebrew Emscripten, and emsdk layouts."""
    candidates: list[Path] = []
    if os.environ.get("RN_WASM_OPT"):
        candidates.append(Path(os.environ["RN_WASM_OPT"]))
    if which := shutil.which("wasm-opt"):
        candidates.append(Path(which))
    if cc_path := shutil.which(cc):
        prefix = Path(cc_path).resolve().parent.parent
        candidates.extend([
            prefix / "libexec/binaryen/bin/wasm-opt",   # Homebrew macOS
            prefix / "bin/wasm-opt",                    # emsdk sibling
            prefix.parent / "bin/wasm-opt",             # emsdk upstream/emscripten -> upstream/bin
        ])
    for cand in candidates:
        if cand.is_file():
            return cand
    return None


def parse_dist_hosts(spec: str | None, default_jobs: int, air_jobs: int | None) -> list[tuple[str, int]]:
    """Parse --dist-hosts (e.g. 'local,air' or 'local:8,air:8') and legacy --air JOBS into [(host, workers)]."""
    hosts: list[tuple[str, int]] = []
    if spec:
        for tok in spec.split(","):
            tok = tok.strip()
            if not tok:
                continue
            if ":" in tok:
                h, n_s = tok.rsplit(":", 1)
                n = int(n_s)
            else:
                h, n = tok, default_jobs
            if n < 1:
                raise ValueError(f"worker count for host {h!r} must be positive")
            hosts.append((h, n))
    else:
        hosts.append(("local", default_jobs))
    if air_jobs is not None:
        if not any(h == "air" for h, _ in hosts):
            hosts.append(("air", air_jobs))
    return hosts


def partition_misses_weighted(misses: list[dict], hosts: list[tuple[str, int]]) -> dict[str, list[dict]]:
    """Weighted LPT bin-packing: distribute hardest chunks first proportional to each host's worker count."""
    buckets: dict[str, list[dict]] = {h: [] for h, _ in hosts}
    loads: dict[str, float] = {h: 0.0 for h, _ in hosts}
    workers = dict(hosts)
    ordered = sorted(misses, key=lambda c: (c["max_fn"], c["weight"], c["bytes"]), reverse=True)
    for ch in ordered:
        best = min(workers, key=lambda h: loads[h] / workers[h])
        buckets[best].append(ch)
        loads[best] += float(ch["weight"])
    return buckets


def remote_compile_batch(
    host: str,
    chunks: list[dict],
    jobs: int,
    opt: str,
    cache,
    out_obj: Path,
    host_headers: list[Path],
    *,
    materialize_to_out: bool = True,
) -> dict[str, Path]:
    """Send ONLY cache-missing chunks to a remote SSH host, compile in parallel, and populate local ObjCache."""
    if not chunks:
        return {}
    t0 = time.monotonic()
    remote_root = os.environ.get("M2_DIST_ROOT", "m2-build/wasm_dist")
    run_id = f"{os.getpid()}-{uuid.uuid4().hex[:8]}"
    remote_run = f"{remote_root}/runs/{run_id}"
    dest = f"{host}:{remote_root}/"

    # Sync chunk compiler and exact transitive host headers (fast idempotent rsync).
    run(["ssh", host, f"mkdir -p {remote_root}/host {remote_root}/obj_cache {remote_run}/headers {remote_run}/chunks {remote_run}/out"])
    run(["rsync", "-a", str(ROOT / "tools/recomp/wasm_chunks.py"), dest])
    if host_headers:
        run(["rsync", "-a", *map(str, host_headers), dest + "host/"])

    # Pack deduplicated headers + missing chunk bodies into one gzipped tar stream and extract on remote.
    with tempfile.TemporaryDirectory(prefix=f"dist-{host}-") as td_s:
        td = Path(td_s)
        tar_path = td / "batch.tar.gz"
        seen_headers: set[str] = set()
        manifest_lines: list[str] = []
        with tarfile.open(tar_path, "w:gz", compresslevel=1) as tf:
            for ch in chunks:
                hh = ch["header_hash"]
                if hh not in seen_headers:
                    seen_headers.add(hh)
                    h_tmp = td / f"{hh}.h"
                    h_tmp.write_bytes(ch["header"])
                    tf.add(h_tmp, arcname=f"headers/{hh}.h")
                b_tmp = td / f"{ch['key']}.body"
                b_tmp.write_bytes(ch["body"])
                tf.add(b_tmp, arcname=f"chunks/{ch['key']}.body")
                manifest_lines.append(f"{ch['key']}\t{hh}\t{ch['max_fn']}\t{ch['bytes']}\t{ch['name']}")
            m_tmp = td / "manifest.tsv"
            m_tmp.write_text("\n".join(manifest_lines) + "\n")
            tf.add(m_tmp, arcname="manifest.tsv")

        t_send = time.monotonic()
        with tar_path.open("rb") as f_in:
            subprocess.run(["ssh", host, f"tar -xzf - -C {shlex.quote(remote_run)}"], stdin=f_in, check=True)
        send_s = time.monotonic() - t_send

        env_prefix = (
            f"RN_PAR={int(os.environ.get('RN_PAR', '1') != '0')} "
            f"RN_FAULT_TRAP={int(os.environ.get('RN_FAULT_TRAP') == '1')} "
            f"RN_GUARD={int(os.environ.get('RN_GUARD') == '1')} "
            f"RN_TAILCALL={int(os.environ.get('RN_TAILCALL') == '1')}"
        )
        remote_cmd = (
            f"if ! command -v emcc >/dev/null 2>&1; then source ~/emsdk/emsdk_env.sh >/dev/null 2>&1; fi && "
            f"cd {shlex.quote(remote_root)} && {env_prefix} "
            f"python3 wasm_chunks.py --compile-batch {shlex.quote('runs/' + run_id)} "
            f"--out {shlex.quote('runs/' + run_id + '/out')} --cache obj_cache "
            f"{jobs} {shlex.quote(opt[1:] if opt.startswith('-') else opt)}"
        )
        t_comp = time.monotonic()
        run(["ssh", host, remote_cmd])
        comp_s = time.monotonic() - t_comp

        # Pull compiled .o files back in one compressed stream and atomically populate local ObjCache.
        t_fetch = time.monotonic()
        fetch_dir = td / "fetched"
        fetch_dir.mkdir()
        p_ssh = subprocess.Popen(
            ["ssh", host, f"tar -czf - -C {shlex.quote(remote_run + '/out')} ."],
            stdout=subprocess.PIPE,
        )
        try:
            with tarfile.open(fileobj=p_ssh.stdout, mode="r|gz") as tf:
                tf.extractall(fetch_dir)
            if p_ssh.wait() != 0:
                raise RuntimeError(f"remote tar fetch from {host} failed with exit {p_ssh.returncode}")
        finally:
            if p_ssh.stdout:
                p_ssh.stdout.close()
        fetch_s = time.monotonic() - t_fetch

        # Clean up ephemeral remote run dir (remote obj_cache stays warm for future builds).
        subprocess.run(["ssh", host, f"rm -rf {shlex.quote(remote_run)}"], check=False)

        resolved: dict[str, Path] = {}
        for ch in chunks:
            fetched_o = fetch_dir / f"{ch['key']}.o"
            if not fetched_o.is_file():
                raise RuntimeError(f"remote host {host} did not return {ch['key']}.o for {ch['name']}")
            cached = cache.put_file(ch["key"], fetched_o)
            resolved[ch["name"]] = cache.materialize(cached, out_obj / (ch["name"] + ".o")) if materialize_to_out else cached

    print(
        f"[dist:{host}] {len(chunks)} chunks in {time.monotonic()-t0:.2f}s "
        f"(send {send_s:.2f}s, compile {comp_s:.2f}s, fetch {fetch_s:.2f}s)",
        flush=True,
    )
    return resolved


def compile_lifted_distributed(
    sources: list[Path],
    out_obj: Path,
    cc: str,
    opt: str,
    hosts: list[tuple[str, int]],
    cache,
    *,
    host_dir: Path = Path("host"),
    cc_sig: bytes | None = None,
    materialize_to_out: bool = True,
) -> tuple[list[int], list[Path], list[str], dict[str, float | int]]:
    """Split/hash shards, satisfy cache hits in <1ms, and compile misses across local + remote hosts simultaneously."""
    import wasm_chunks

    t_scan = time.monotonic()
    scan_jobs = max(w for _, w in hosts)
    defs, chunks, flags_no_cc, _ = wasm_chunks.prepare_lifted_chunks(
        sources, cc, opt, host_dir=host_dir, jobs=scan_jobs, cc_sig=cc_sig
    )
    scan_s = time.monotonic() - t_scan

    t_lookup = time.monotonic()
    resolved: dict[str, Path] = {}
    misses: list[dict] = []
    for ch in chunks:
        cached = cache.get(ch["key"])
        if cached is not None:
            resolved[ch["name"]] = cache.materialize(cached, out_obj / (ch["name"] + ".o")) if materialize_to_out else cached
        else:
            misses.append(ch)
    lookup_s = time.monotonic() - t_lookup

    t_comp = time.monotonic()
    local_misses = 0
    remote_misses = 0
    if misses:
        has_local = any(h == "local" for h, _ in hosts)
        remote_hosts = [(h, w) for h, w in hosts if h != "local"]
        # Avoid SSH roundtrip overhead when only 1-2 chunks missed and local is available.
        if not remote_hosts or (has_local and len(misses) <= 2):
            local_jobs = dict(hosts).get("local", scan_jobs)
            res_local, _ = wasm_chunks.compile_chunk_list(
                misses, out_obj, local_jobs, cc, flags_no_cc, cache, materialize_to_out=materialize_to_out
            )
            resolved.update(res_local)
            local_misses = len(misses)
        else:
            buckets = partition_misses_weighted(misses, hosts)
            rt_headers = wasm_chunks.collect_host_headers(host_dir, b'#include "rt.h"\n')
            with concurrent.futures.ThreadPoolExecutor(max_workers=len(hosts)) as pool:
                futs = []
                for h, w in hosts:
                    part = buckets.get(h, [])
                    if not part:
                        continue
                    if h == "local":
                        local_misses += len(part)
                        futs.append(
                            pool.submit(
                                lambda p=part, j=w: wasm_chunks.compile_chunk_list(
                                    p, out_obj, j, cc, flags_no_cc, cache, materialize_to_out=materialize_to_out
                                )[0]
                            )
                        )
                    else:
                        remote_misses += len(part)
                        futs.append(
                            pool.submit(
                                remote_compile_batch,
                                h, part, w, opt, cache, out_obj, rt_headers,
                                materialize_to_out=materialize_to_out,
                            )
                        )
                for fut in futs:
                    resolved.update(fut.result())
    comp_s = time.monotonic() - t_comp

    objects = [resolved[ch["name"]] for ch in chunks]
    keys = [ch["key"] for ch in chunks]
    stats = {
        "total": len(chunks),
        "hits": len(chunks) - len(misses),
        "misses": len(misses),
        "local_misses": local_misses,
        "remote_misses": remote_misses,
        "scan_s": scan_s,
        "lookup_s": lookup_s,
        "compile_s": comp_s,
    }
    return defs, objects, keys, stats


def full(args: argparse.Namespace) -> None:
    import wasm_chunks
    from dist_build import HOST_SRCS

    os.chdir(ROOT)
    cc = args.emcc or "emcc"
    if not shutil.which(cc):
        raise SystemExit("emcc not found (use --emcc)")
    start = time.monotonic()
    obj = OUT / "obj"
    obj.mkdir(parents=True, exist_ok=True)
    cache_dir = Path(args.obj_cache).expanduser() if args.obj_cache else wasm_chunks.default_cache_dir(obj)
    cache = wasm_chunks.ObjCache(cache_dir)

    exe = sorted(GEN.glob("shard_*.c"))
    dll_all = sorted(GEN.glob("img_*.c"))
    dll = [p for p in dll_all if target.dll_shard_ok(p)]
    if len(dll) != len(dll_all):
        # Shards of images this target no longer lifts (GOG common.dll/Galaxy.dll): never compiled, and the dispatch
        # check below fails loudly if dispatch_table.c still names them (tools/recomp/target.py dll_shard_ok).
        print(f"skipping {len(dll_all) - len(dll)} shard(s) of images the target does not lift", flush=True)
    table = GEN / "dispatch_table.c"
    image_table = GEN / "image_tables.c"
    if not exe or not dll or not table.is_file() or not image_table.is_file():
        raise SystemExit("missing generated shards or tables in " + str(GEN))

    default_jobs = args.workers or args.jobs or 6
    hosts = parse_dist_hosts(args.dist_hosts, default_jobs, args.air)
    cc_sig = wasm_chunks.compiler_signature(cc)

    # Single-pass parallel shard scan, chunking, cache lookup, and distributed compilation.
    definitions, objects, obj_keys, l_stats = compile_lifted_distributed(
        exe + dll, obj, cc, args.opt, hosts, cache, cc_sig=cc_sig
    )
    # ICF (lift_all.finalize_icf_shards): folded entries share a canonical f_, so slots may repeat a definition.
    table_bytes = table.read_bytes()
    addrs = [int(x, 16) for x in re.findall(rb"^\s*0x([0-9a-fA-F]+)u,", table_bytes, re.M)]
    entries = [int(x, 16) for x in re.findall(rb"^\s*f_([0-9a-fA-F]+),", table_bytes, re.M)]
    if (len(addrs) != len(entries) or addrs != sorted(addrs) or len(set(addrs)) != len(addrs)
            or len(set(definitions)) != len(definitions) or not set(entries) <= set(definitions)):
        raise SystemExit(f"full dispatch mismatch: {len(definitions)} definitions, {len(entries)} slots, {len(addrs)} addrs")
    print(
        f"{len(exe)} EXE + {len(dll)} DLL shards, {len(entries)} dispatch slots ({len(definitions)} unique f_ defs) | "
        f"cache: {l_stats['hits']}/{l_stats['total']} hits, {l_stats['misses']} misses "
        f"(local {l_stats['local_misses']}, remote {l_stats['remote_misses']}) | "
        f"scan {l_stats['scan_s']:.2f}s, lookup {l_stats['lookup_s']*1000:.1f}ms, compile {l_stats['compile_s']:.2f}s",
        flush=True,
    )
    print(
        f"lifted: {len(objects)} objects, {sum(o.stat().st_size for o in objects)} B, "
        f"{time.monotonic()-start:.2f}s (cache={cache.root})",
        flush=True,
    )

    guard = os.environ.get("RN_GUARD") == "1"
    par = (not getattr(args, "gil", False)) and os.environ.get("RN_PAR", "1") != "0"
    host_flags = [
        "-O3", "-pthread", "-msimd128", "-Ihost",
        *(["-DRN_PAR"] if par else []),
        "-fno-strict-aliasing", "-Wno-unused-function",
        *(["-DRN_GUARD"] if guard else []),
    ]
    host_sources = [Path("host") / Path(p).name for p in HOST_SRCS] + [table, image_table]
    local_jobs = dict(hosts).get("local", default_jobs)
    host_objs, h_stats = wasm_chunks.compile_cached_sources(
        host_sources, obj, local_jobs, cc, host_flags, cache, cc_sig=cc_sig
    )
    objects.extend(host_objs)
    print(
        f"host+tables: {h_stats['hits']}/{h_stats['total']} cache hits, {h_stats['misses']} compiled "
        f"({h_stats['lookup_s']*1000:.1f}ms lookup, {h_stats['compile_s']:.2f}s compile)",
        flush=True,
    )

    # Map the exact relocated PE images named by the native loader. Only these files are served.
    paths = re.findall(r'"(build/[^"]*img/[^"/]+)"', image_table.read_text())
    if not paths or not all((ROOT / p).is_file() for p in paths):
        raise SystemExit("missing guest images from image_tables.c")
    images = paths

    # --guard: a fixed 65,535-page memory, the guest at wasm 0 and host data linked above it (host/rt.h RN_GUARD).
    memory = (["-sINITIAL_MEMORY=4294901760", "-sALLOW_MEMORY_GROWTH=0", "-sGLOBAL_BASE=0x60000000"] if guard else
              ["-sINITIAL_MEMORY=2048MB", "-sALLOW_MEMORY_GROWTH=1", "-sMAXIMUM_MEMORY=4GB"])
    link_threads = args.link_threads or local_jobs
    link_flags = [
        "-O1", "-pthread", *(("--profiling-funcs",) if getattr(args, "names", False) else ()), f"-Wl,--threads={link_threads}", *memory,
        "-sSTACK_SIZE=4MB", "-sDEFAULT_PTHREAD_STACK_SIZE=4MB",
        "-sPROXY_TO_PTHREAD=1", "-sPTHREAD_POOL_SIZE=Module.rnPool||32", "-sEXIT_RUNTIME=1",
        "-sERROR_ON_UNDEFINED_SYMBOLS=1", "-sMODULARIZE=1", "-sEXPORT_NAME=Mafia2",
        "-sEXPORTED_RUNTIME_METHODS=FS,ENV,HEAPU8,HEAP32,HEAPU32,callMain,wasmMemory",
        "-sEXPORTED_FUNCTIONS=_main,_malloc,_free,_rn_gpu_mailbox,_rn_input_ring,_rn_audio_ring,_rn_io_layout,_rn_physx_gpu_ring",
        "-sFORCE_FILESYSTEM=1", "-sENVIRONMENT=web,worker",
    ]

    # Skip redundant relink + wasm-opt when every input object and link flag is identical to the last output.
    link_hash = hashlib.sha256()
    link_hash.update(b"link-v2\0")
    link_hash.update(cc_sig)
    link_hash.update(repr(link_flags).encode("utf-8"))
    link_hash.update(str(int(guard)).encode("ascii"))
    for k in obj_keys:
        link_hash.update(k.encode("ascii"))
    for ho in host_objs:
        st = ho.stat()
        link_hash.update(f"{ho.name}:{st.st_size}:{st.st_mtime_ns}:{st.st_ino}\0".encode("utf-8"))
    link_sig = link_hash.hexdigest()
    stamp_path = OUT / "mafia2.link.sha256"
    out_js = OUT / "mafia2.js"
    out_wasm = OUT / "mafia2.wasm"

    t = time.monotonic()
    if (
        not args.force_link
        and out_js.is_file()
        and out_wasm.is_file()
        and stamp_path.is_file()
        and stamp_path.read_text().strip() == link_sig
    ):
        (OUT / "images.json").write_text(json.dumps(images))
        print(
            f"link: up-to-date (cache hit, skipped), wasm {out_wasm.stat().st_size} B, "
            f"total {time.monotonic()-start:.2f}s",
            flush=True,
        )
        return

    # Use a response file for large object lists to keep argv bounded.
    if len(objects) > 64:
        rsp = OUT / "objects.rsp"
        rsp.write_text("\n".join(str(o) for o in objects) + "\n")
        obj_args = [f"@{rsp}"]
    else:
        obj_args = [str(o) for o in objects]

    run([cc, *obj_args, "-o", str(out_js), *link_flags])
    if guard:
        # Binaryen cleans up what LLVM's wasm backend leaves (locals, duplicate functions): -11% code on the sample, 75 s and
        # 8.3 GB for the locals passes on the full 582 MB module (census/wasm-budget.md section 7). Not emcc's own -O2 link:
        # its --low-memory-unused folds added constants into offsets, which changes 32-bit guest address wrap.
        wo = find_wasm_opt(cc)
        if wo is None:
            raise SystemExit("--guard needs binaryen wasm-opt (RN_WASM_OPT=<path>)")
        t_wo = time.monotonic()
        run([str(wo), "-O1", "--mvp-features", "--enable-threads", "--enable-bulk-memory", "--enable-bulk-memory-opt",
             "--enable-call-indirect-overlong", "--enable-multivalue", "--enable-mutable-globals",
             "--enable-nontrapping-float-to-int", "--enable-reference-types", "--enable-sign-ext", "--enable-simd",
             str(out_wasm), "-o", str(out_wasm)])
        print(f"wasm-opt {time.monotonic()-t_wo:.2f}s, wasm {out_wasm.stat().st_size} B", flush=True)
    stamp_path.write_text(link_sig + "\n")
    (OUT / "images.json").write_text(json.dumps(images))
    print(f"link {time.monotonic()-t:.2f}s, wasm {out_wasm.stat().st_size} B, "
          f"total {time.monotonic()-start:.2f}s", flush=True)


def extract_functions(paths: list[Path]) -> tuple[dict[int, tuple[str, str]], dict[int, tuple[str, str]]]:
    """Index generated f_ and icf_ function slices; definitions are contiguous within each shard."""
    f_map: dict[int, tuple[str, str]] = {}
    icf_map: dict[int, tuple[str, str]] = {}
    for path in paths:
        text = path.read_text(errors="replace")
        matches = list(FUNC.finditer(text))
        for idx, match in enumerate(matches):
            end = matches[idx + 1].start() if idx + 1 < len(matches) else len(text)
            va = int(match.group(3), 16)
            target_map = icf_map if match.group(2) == "icf" else f_map
            target_map[va] = (match.group(1), text[match.start():end].rstrip())
    return f_map, icf_map


def parse_va(value: str) -> int:
    value = value.strip().lower()
    return int(value[2:] if value.startswith("0x") else value, 16)


def active(args: argparse.Namespace) -> None:
    active_t0 = time.perf_counter()
    cc = args.emcc or shutil.which("emcc")
    if not cc:
        raise SystemExit("emcc not found (use --emcc)")
    import lift
    all_funcs, all_icf = extract_functions(sorted(GEN.glob("shard_*.c")))
    if args.subgraph:
        seeds = [parse_va(args.subgraph)]
    else:
        lines = Path(args.trace).read_text().splitlines()
        seeds = [parse_va(x) for line in lines for x in re.findall(r"(?:0x)?[0-9a-fA-F]+", line)]
    if not seeds:
        raise SystemExit("no guest VAs found in the selected active input")
    missing = sorted(set(seeds) - all_funcs.keys())
    if missing:
        raise SystemExit("seed VA(s) not found in lifted shards: " + ", ".join(hex(x) for x in missing[:20]))
    selected: set[int] = set()
    selected_icf: set[int] = set()
    pending: list[tuple[str, int]] = [("f", s) for s in seeds]
    while pending:
        kind, va = pending.pop()
        if kind == "icf":
            if va in selected_icf: continue
            selected_icf.add(va)
            body = all_icf[va][1]
        else:
            if va in selected: continue
            selected.add(va)
            body = all_funcs[va][1]
        for ref_kind, ref in CALL.findall(body):
            target_va = int(ref, 16)
            if ref_kind == "icf" and target_va in all_icf and target_va not in selected_icf:
                pending.append(("icf", target_va))
            elif ref_kind == "f" and target_va in all_funcs and target_va not in selected:
                pending.append(("f", target_va))
    emitted = []
    for v in sorted(selected):
        name, body = all_funcs[v]
        # O0 keeps iteration fast but can exceed V8's per-function local limit
        # on very large lifts. At O1, leave small functions unoptimized and
        # optimize only bodies likely to generate excessive locals.
        if args.opt == "-O1" and len(body) < 32768:
            body = body.replace(f"void {name}(Ctx *c)", f"__attribute__((optnone)) void {name}(Ctx *c)", 1)
        emitted.append(body)
    for v in sorted(selected_icf):
        name, body = all_icf[v]
        if args.opt == "-O1" and len(body) < 32768:
            body = body.replace(f"void {name}(Ctx *c", f"__attribute__((optnone)) void {name}(Ctx *c", 1)
        emitted.append(body)
    OUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="active-", dir=OUT) as td:
        td = Path(td)
        # Host boot code can reference lifted entry points outside this closure.
        # Stub only those direct references; compiling traps for all 108k VAs
        # would erase the fast-iteration benefit.
        boot_text = (ROOT / "build/spike/host_boot.c").read_text(errors="replace")
        boot_refs = {int(x, 16) for kind, x in CALL.findall(boot_text) if kind == "f"}
        trap_vas = sorted((boot_refs & all_funcs.keys()) - selected)
        trap = "\n".join(f"void {all_funcs[v][0]}(Ctx *c) {{ (void)c; __builtin_trap(); }}" for v in trap_vas)
        dispatch_c = td / "active_dispatch.c"
        ordered_vas = sorted(all_funcs)
        active_decls = [f"void {all_funcs[v][0]}(Ctx *c);" for v in sorted(selected)] + [
            f"void {all_icf[v][0]}(Ctx *c, uint32_t _d);" for v in sorted(selected_icf)
        ]
        n_chunks = max(1, min(args.jobs or 10, len(emitted)))
        buckets: list[list[str]] = [[] for _ in range(n_chunks)]
        weights = [0] * n_chunks
        for body in sorted(emitted, key=len, reverse=True):
            index = min(range(n_chunks), key=weights.__getitem__)
            buckets[index].append(body)
            weights[index] += len(body)
        active_sources = []
        for index, bucket in enumerate(buckets):
            active_c = td / f"active_{index:02d}.c"
            active_c.write_text(lift.PROLOGUE + "\n".join(active_decls) +
                                "\n" + "\n".join(bucket) + ("\n" + trap if index == 0 else "") + "\n")
            active_sources.append(active_c)
        dispatch_lines = ['#include "rt.h"', "#include <stdint.h>",
                          "void rn_active_uncompiled(Ctx *c) { (void)c; __builtin_trap(); }"]
        dispatch_lines.extend(active_decls)
        dispatch_lines.append(f"const uint32_t rn_fn_count = {len(ordered_vas)};")
        dispatch_lines.append("const uint32_t rn_fn_addr[] = {" + ",".join(f"0x{v:x}u" for v in ordered_vas) + "};")
        dispatch_lines.append("void (*const rn_fn_ptr[])(Ctx *) = {" + ",".join(
            all_funcs[v][0] if v in selected else "rn_active_uncompiled" for v in ordered_vas) + "};")
        dispatch_lines.extend(["void (*rn_active_lookup(uint32_t va))(Ctx *) {", "  switch (va) {"])
        dispatch_lines.extend(f"    case 0x{v:x}u: return {all_funcs[v][0]};" for v in sorted(selected))
        dispatch_lines.extend(["    default: return rn_active_uncompiled;", "  }", "}"])
        dispatch_c.write_text("\n".join(dispatch_lines) + "\n")
        sources = active_sources + [dispatch_c, ROOT / "build/spike/host_boot.c", ROOT / "host/cpu.c"]
        missing_sources = [str(p) for p in sources[1:] if not p.exists()]
        if missing_sources: raise SystemExit("missing source(s): " + ", ".join(missing_sources))
        objs = []
        compile_start = time.perf_counter()
        compile_total = 0.0
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs or 10) as pool:
            futures = [pool.submit(compile_one, cc, src, td / (src.stem + ".o"), args.opt,
                                   lifted=(src in active_sources)) for src in sources]
            for future in concurrent.futures.as_completed(futures):
                name, elapsed, size = future.result()
                compile_total += elapsed
                objs.append(td / (Path(name).stem + ".o"))
                print(f"compiled {name}: {elapsed:.2f}s, {size} B ({size / 1048576:.2f} MiB)", flush=True)
        compile_wall = time.perf_counter() - compile_start
        output = OUT / "mafia2_active.js"
        ld, wasm_size = link(cc, objs, output, args.opt)
        inst = instantiate(output)
        print(f"active functions: {len(selected)}/{len(all_funcs)}; total wall: {time.perf_counter()-active_t0:.2f}s; "
              f"compile wall: {compile_wall:.2f}s "
              f"(process sum {compile_total:.2f}s); "
              f"link: {ld:.2f}s; wasm: {wasm_size} B ({wasm_size / 1048576:.2f} MiB); "
              f"V8 compile: {inst[0]:.6f}s, instantiate: {inst[1]:.6f}s" if inst is not None else
              f"active functions: {len(selected)}/{len(all_funcs)}; total wall: {time.perf_counter()-active_t0:.2f}s; "
              f"compile wall: {compile_wall:.2f}s "
              f"(process sum {compile_total:.2f}s); "
              f"link: {ld:.2f}s; wasm: {wasm_size} B ({wasm_size / 1048576:.2f} MiB); Node unavailable")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--mode", choices=("full", "active"), required=True)
    parser.add_argument("--trace", help="text file containing hexadecimal guest VAs")
    parser.add_argument("--subgraph", help="entry VA for direct-call closure")
    parser.add_argument("--opt", choices=("-O0", "-O1", "-O2", "-Oz"))   # --guard release: -O2 (census/wasm-budget.md section 7)
    parser.add_argument("--jobs", type=int, help="parallel emcc processes (full default 6; active default 10)")
    parser.add_argument("--workers", type=int, help="default worker count per host for distributed full builds")
    parser.add_argument("--dist-hosts", help="comma-separated compile hosts, e.g. 'local,air' or 'local:8,air:8'")
    parser.add_argument("--air", type=int, metavar="JOBS", help="distribute full build to ssh air (alias for --dist-hosts local,air:JOBS)")
    parser.add_argument("--obj-cache", nargs="?", const="", default=None, help="content-addressed .o cache dir (default: RN_OBJ_CACHE or <build>/obj_cache)")
    parser.add_argument("--link-cache", type=Path, help="--direct-wasm: keep the last linked modules here and reuse one when no link input changed")
    parser.add_argument("--link-threads", type=int, help="wasm-ld --threads count (default: local worker count)")
    parser.add_argument("--force-link", action="store_true", help="always relink even when all inputs match mafia2.link.sha256")
    parser.add_argument("--emcc", help="emcc executable")
    parser.add_argument("--fault-trap", action="store_true",
                        help="lifted memory faults trap instead of halting with their address: -34%% code (host/rt.h RN_FAULT_TRAP)")
    parser.add_argument("--guard", action="store_true",
                        help="web release: guest memory at a constant base, V8's guard region does the bounds checks "
                             "(host/rt.h RN_GUARD; census/wasm-budget.md section 7)")
    parser.add_argument("--direct-wasm", action="store_true", default=os.environ.get("RN_DIRECT_WASM") == "1",
                        help="compile all 10 GOG images directly via Rust x2w_rs -> .o + minimal C fallbacks (~855 fns); implies --guard")
    parser.add_argument("--out-dir", type=Path, help="output build directory for --direct-wasm (default: build/gog)")
    parser.add_argument("--pe-dir", type=Path, help="directory of rebased PEs for --direct-wasm (default: M2_PE_DIR, tools/m2env.py)")
    parser.add_argument("--x2w-bin", help="path to x2w_rs release binary for --direct-wasm")
    parser.add_argument("--wasm-opt", action="store_true", help="run binaryen wasm-opt -O1 after --direct-wasm link")
    parser.add_argument("--names", action="store_true",
                        help="keep the wasm name section (wasm-split --keep-funcs and profile maps need function names)")
    parser.add_argument("--split-loader", action="store_true",
                        help="--direct-wasm: link web/split_loader.js (--pre-js) so ?split= primaries boot")
    parser.add_argument("--superopt", action="store_true",
                        help="--direct-wasm: enable x2w_rs --superopt (DR1 passes)")
    parser.add_argument("--fast-nan", action="store_true",
                        help="--direct-wasm: enable x2w_rs --fast-nan")
    parser.add_argument("--gil", action="store_true",
                        help="disable -DRN_PAR parallel guest threads (build single-core GIL)")
    parser.add_argument("--branch-hints", action="store_true",
                        help="--fold: emit metadata.code.branch_hint from the compiler's hints (+1.17 MB zstd on mafia2)")
    parser.add_argument("--fold", action="store_true",
                        help="--direct-wasm: run x2w_rs fold (exact + parametric ICF, minimal LEB128) after link")
    parser.add_argument("--compact-mem", action="store_true",
                        help="--direct-wasm: 2.375 GiB compact zero-base SAB (2,048 MiB native guest + 384 MiB host, -40.6%% vs 4 GiB; low-RAM)")
    parser.add_argument("--mobile-mem", type=int, nargs="?", const=704, default=0, metavar="GUEST_MIB",
                        help="--compact-mem with a smaller guest window for phones (DS6: 704 MiB unless given) + 384 MiB host (= 1,088 MiB)")
    args = parser.parse_args()
    if args.mobile_mem and not 640 <= args.mobile_mem < 1536:
        parser.error("--mobile-mem takes 640 to 1535 MiB")
    args.compact_mem = args.compact_mem or bool(args.mobile_mem)
    if (args.air is not None and args.air < 1) or (args.jobs is not None and args.jobs < 1) or (args.workers is not None and args.workers < 1):
        parser.error("parallel worker counts must be positive")
    if args.link_threads is not None and args.link_threads < 1:
        parser.error("--link-threads must be positive")
    if args.opt is None:
        args.opt = "-O2" if args.direct_wasm else "-O1"
    if args.mode == "active" and bool(args.trace) == bool(args.subgraph):
        parser.error("--mode active requires exactly one of --trace or --subgraph")
    if args.mode == "full" and (args.trace or args.subgraph):
        parser.error("a full build does not accept trace or subgraph filters")
    if args.fault_trap:
        os.environ["RN_FAULT_TRAP"] = "1"
    if args.direct_wasm:
        if args.mode != "full":
            parser.error("--direct-wasm is a full-build option")
        args.guard = True
    if args.guard:
        os.environ["RN_GUARD"] = "1"
    if args.gil:
        os.environ["RN_PAR"] = "0"
    elif "RN_PAR" not in os.environ:
        os.environ["RN_PAR"] = "1"
    if args.direct_wasm:
        import x2w_rs_build
        cc = args.emcc or shutil.which("emcc")
        if not cc:
            raise SystemExit("emcc not found (use --emcc)")
        x2w_rs_build.build_rust_10img(
            out_dir=args.out_dir or target.FULL.parent,
            pe_dir=args.pe_dir or x2w_rs_build.m2env.PE_DIR,
            tsv_dir=target.CENSUS,
            x2w_bin=x2w_rs_build.find_x2w_bin(args.x2w_bin),
            cc=cc,
            jobs=args.workers or args.jobs or (os.cpu_count() or 10),
            opt=args.opt,
            run_wasm_opt=args.wasm_opt,
            names=args.names,
            split_loader=args.split_loader,
            cache_dir=Path(args.obj_cache).expanduser() if args.obj_cache else None,
            force_link=args.force_link,
            link_cache=args.link_cache.expanduser() if args.link_cache else None,
            superopt=args.superopt,
            fast_nan=args.fast_nan,
            gil=args.gil,
            fold=getattr(args, "fold", False),
            compact_mem=getattr(args, "compact_mem", False),
            mobile_mem=args.mobile_mem,
            branch_hints=getattr(args, "branch_hints", False),
        )
        return
    if args.mode == "full": full(args)
    else: active(args)


if __name__ == "__main__":
    main()
