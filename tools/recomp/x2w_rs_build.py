#!/usr/bin/env python3
"""10-image Rust direct-to-WASM (.o) + minimal C-fallback build driver for Mafia II GOG.

Pipeline (all artifacts written under --out-dir, default M2_WORK/x2w-rs, tools/m2env.py):
  0. Stage PEs & generate 10-image image_tables.c (read-only from --pe-dir, content-cached).
  1. Run native Rust `x2w_rs batch --mode obj` on all 10 GOG images (~1.4-2.9 s cold, <5 ms cached):
     emits 10 relocatable .o files (~99.34% of functions) + exact ~855-fn fallbacks.json.
  2. Lift ONLY those ~855 fallback functions via tools/recomp/lift.py in parallel + emit dispatch_table.c
     (skipped completely when fallback manifest + lift.py + host/*.h match the content cache).
  3. Compile ONLY cache-missing fallback C shards / host/*.c / tables in parallel with emcc
     (keyed by source + transitive host/*.h/*.inc + normalized flags + compiler signature).
  4. Link all 10 x2w_rs .o + fallback .o + host .o into <out-dir>/wasm/mafia2.{js,wasm} (skipped on
     no-op rebuild when mafia2.link.sha256 matches, and symlink <out-dir>/mafia2.wasm -> wasm/mafia2.wasm).
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import multiprocessing as mp
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.append(str(Path(__file__).resolve().parents[1]))
import m2env                                    # where this machine keeps its inputs (tools/m2env.py)
import lift
import patches
import target
from dist_build import HOST_SRCS

ROOT = target.ROOT
CALL_REF_RE = re.compile(r"\bf_([0-9a-f]+)\s*\(")
INCLUDE_RE = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.M)
GOG_10_ORDER = [
    "mafia2.exe",
    "PhysXCore.dll",
    "PhysXLoader.dll",
    "NxCooking.dll",
    "APEX_release.dll",
    "APEX_Clothing.dll",
    "APEX_Destructible.dll",
    "APEX_Emitter.dll",
    "APEX_IOFX.dll",
    "APEX_Particles.dll",
]
LIFTER_SCRIPT_NAMES = (
    "lift.py",
    "sse_lift.py",
    "patches.py",
    "target.py",
    "eh2.py",
    "rtti.py",
    "x2w_rs_build.py",
)
EXE_FALLBACK_SHARDS = 20


class StatHashCache:
    """Fast stat-backed SHA-256 cache for large immutable inputs (PEs, x2w_rs, TSVs)."""

    def __init__(self, path: Path) -> None:
        self.path = path
        self._dirty = False
        self._map: dict[str, list[object]] = {}
        if path.is_file():
            try:
                raw = json.loads(path.read_text())
                if isinstance(raw, dict):
                    self._map = raw
            except Exception:
                self._map = {}

    def sha256(self, p: Path) -> tuple[str, int, int]:
        rp = str(p.resolve())
        st = p.stat()
        size, mtime_ns = st.st_size, st.st_mtime_ns
        ent = self._map.get(rp)
        if ent and len(ent) == 3 and ent[0] == size and ent[1] == mtime_ns:
            return str(ent[2]), size, mtime_ns
        h = hashlib.sha256()
        with open(p, "rb") as fp:
            while chunk := fp.read(4 << 20):
                h.update(chunk)
        digest = h.hexdigest()
        self._map[rp] = [size, mtime_ns, digest]
        self._dirty = True
        return digest, size, mtime_ns

    def save(self) -> None:
        if not self._dirty:
            return
        self.path.parent.mkdir(parents=True, exist_ok=True)
        tmp = self.path.with_name(f"{self.path.name}.{os.getpid()}.tmp")
        tmp.write_text(json.dumps(self._map))
        os.replace(tmp, self.path)
        self._dirty = False


def cached_compiler_info(cc: str, cache_dir: Path) -> tuple[bytes, list[str]]:
    """Return (compiler_sig, compile_prefix) cached by resolved emcc path + size + mtime_ns.

    compile_prefix uses Emscripten's underlying clang + `emcc --cflags` + `-D__EMSCRIPTEN_SHARED_MEMORY__=1`
    when available (bit-identical .o to `emcc -c`, skipping Python wrapper startup per TU), falling back to [cc].
    """
    cc_path = Path(shutil.which(cc) or cc).resolve()
    st = cc_path.stat()
    sig_path = cache_dir / "tool_sig.json"
    key = f"v2:{cc_path}:{st.st_size}:{st.st_mtime_ns}"
    if sig_path.is_file():
        try:
            data = json.loads(sig_path.read_text())
            ent = data.get(key) if isinstance(data, dict) else None
            if isinstance(ent, dict) and isinstance(ent.get("sig"), str) and isinstance(ent.get("prefix"), list):
                prefix = [str(x) for x in ent["prefix"]]
                if prefix and Path(prefix[0]).is_file():
                    return ent["sig"].encode("utf-8"), prefix
        except Exception:
            pass
    out = subprocess.check_output([cc, "--version"]).decode("utf-8", errors="replace")
    prefix = [str(cc_path)]
    try:
        cflags = shlex.split(subprocess.check_output([cc, "--cflags"], text=True))
        probe = subprocess.run([cc, "-###", "-pthread", "-c", "/dev/null", "-o", "/dev/null"], capture_output=True, text=True)
        clang_bin = None
        for line in probe.stderr.splitlines():
            try:
                toks = shlex.split(line)
            except ValueError:
                continue
            if toks and "clang" in Path(toks[0]).name and Path(toks[0]).is_file():
                clang_bin = toks[0]
                break
        if clang_bin and cflags:
            prefix = [clang_bin, *cflags, "-D__EMSCRIPTEN_SHARED_MEMORY__=1"]
    except Exception:
        prefix = [str(cc_path)]
    try:
        data = json.loads(sig_path.read_text()) if sig_path.is_file() else {}
        if not isinstance(data, dict):
            data = {}
    except Exception:
        data = {}
    data[key] = {"sig": out, "prefix": prefix}
    sig_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = sig_path.with_name(f"{sig_path.name}.{os.getpid()}.tmp")
    tmp.write_text(json.dumps(data))
    os.replace(tmp, sig_path)
    return out.encode("utf-8"), prefix


def normalize_flags(flags: list[str], host_dir: Path) -> list[str]:
    host_s = str(host_dir)
    host_r = str(host_dir.resolve())
    out: list[str] = []
    for f in flags:
        if f in (f"-I{host_s}", f"-I{host_r}"):
            out.append("-Ihost")
        else:
            out.append(f)
    return out


def collect_transitive_includes(
    source_bytes: bytes,
    base_dir: Path,
    host_dir: Path,
    bytes_cache: dict[Path, bytes],
) -> list[tuple[str, bytes]]:
    """Return sorted transitive #include "..." files (headers and .inc files) with their contents."""
    host_resolved = host_dir.resolve()
    found: dict[Path, tuple[str, bytes]] = {}
    stack: list[tuple[bytes, Path]] = [(source_bytes, base_dir.resolve())]
    while stack:
        text, cur_dir = stack.pop()
        for raw_name in INCLUDE_RE.findall(text):
            name = raw_name.decode("utf-8", errors="replace")
            cand = (cur_dir / name).resolve()
            if not cand.is_file():
                cand = (host_resolved / name).resolve()
            if cand.is_file() and cand not in found:
                data = bytes_cache.get(cand)
                if data is None:
                    data = cand.read_bytes()
                    bytes_cache[cand] = data
                try:
                    rel = cand.relative_to(host_resolved).as_posix()
                except ValueError:
                    rel = cand.name
                found[cand] = (rel, data)
                stack.append((data, cand.parent))
    return sorted(found.values(), key=lambda x: x[0])


def atomic_write_text(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    tmp.write_text(text)
    os.replace(tmp, path)


def sync_file_if_changed(src: Path, dst: Path) -> None:
    if dst.is_file() and dst.stat().st_size == src.stat().st_size:
        if dst.read_bytes() == src.read_bytes():
            return
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_name(f"{dst.name}.{os.getpid()}.tmp")
    shutil.copyfile(src, tmp)
    os.replace(tmp, dst)


def guest_window() -> tuple[int, int]:
    """host/rt.h RN_GUARD: guest memory is wasm [RN_GUEST_BASE, RN_GUEST_END); host data is linked at RN_GUEST_END."""
    rt = (ROOT / "host/rt.h").read_text()
    base, end = (int(re.search(rf"#define {k} (0x[0-9a-fA-F]+)u", rt).group(1), 16) for k in ("RN_GUEST_BASE", "RN_GUEST_END"))
    return base, end


def main_checkout() -> Path:
    g = ROOT / ".git"
    if g.is_file():
        line = g.read_text().strip()
        if ":" in line:
            gitdir = Path(line.split(":", 1)[1].strip())
            # <repo>/.git/worktrees/<name> -> <repo>
            return gitdir.parents[2]
    return ROOT


def find_x2w_bin(explicit: str | None) -> Path:
    cands = []
    if explicit:
        cands.append(Path(explicit))
    if env := os.environ.get("RN_X2W_RS"):
        cands.append(Path(env))
    if ctd := os.environ.get("CARGO_TARGET_DIR"):
        cands.append(Path(ctd) / "release/x2w_rs")
    cands.extend([
        m2env.CARGO_TARGET / "release/x2w_rs",
        ROOT / "tools/recomp/x2w_rs/target/release/x2w_rs",
    ])
    for c in cands:
        if c.is_file():
            return c
    raise SystemExit(f"x2w_rs binary not found; tools/ship.sh build makes it, or: CARGO_TARGET_DIR={m2env.CARGO_TARGET} "
                     "cargo build --release --manifest-path tools/recomp/x2w_rs/Cargo.toml")


def generate_image_tables(pe_dir: Path, img_out: Path, out_c: Path) -> list[str]:
    """Read the 10 already-rebased GOG PEs from pe_dir, stage copies in img_out, and emit 10-image image_tables.c."""
    import pefile

    bases, heap_lo = target.bases()
    img_out.mkdir(parents=True, exist_ok=True)
    out_c.parent.mkdir(parents=True, exist_ok=True)
    images, exports, addresses = {}, [], {}
    names = [f.lower() for f in bases]
    for idx, (fname, expected_base) in enumerate(bases.items()):
        src = pe_dir / fname
        if not src.is_file():
            raise SystemExit(f"missing rebased PE {src}")
        dst = img_out / fname
        if not dst.is_file() or dst.stat().st_size != src.stat().st_size:
            shutil.copy2(src, dst)
        raw = src.read_bytes()
        pe = pefile.PE(data=raw, fast_load=True)
        pe.parse_data_directories(directories=[
            pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXPORT"],
            pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"],
        ])
        if pe.OPTIONAL_HEADER.ImageBase != expected_base:
            raise ValueError(f"{src}: ImageBase {pe.OPTIONAL_HEADER.ImageBase:#x} != expected {expected_base:#x}")
        rel_path = f"build/{target.NAME}/img/{fname}" if target.NAME == "gog" else f"build/img/{fname}"
        images[names[idx]] = (pe, rel_path, fname)
        for s in pe.DIRECTORY_ENTRY_EXPORT.symbols:
            if s.forwarder:
                raise ValueError(f"{fname}: unexpected forwarded export {s.forwarder}")
            va = expected_base + s.address
            addresses[names[idx], s.ordinal] = va
            nm = s.name.decode() if s.name else None
            if nm:
                addresses[names[idx], nm] = va
            exports.append(f'  {{{idx}, {s.ordinal}, 0x{va:x}u, {json.dumps(nm) if nm else "0"}}},')

    slots, deps, man = [], {}, {}
    for n, (pe, rel_path, fname) in images.items():
        base = pe.OPTIONAL_HEADER.ImageBase
        deps[n] = []
        host_n = guest_n = 0
        for e in pe.DIRECTORY_ENTRY_IMPORT:
            dll = e.dll.decode().lower()
            for i in e.imports:
                key = i.name.decode() if i.name else i.ordinal
                nm = key if i.name else f"#{key}"
                if dll in images:
                    va = addresses[dll, key]
                    if dll not in deps[n]:
                        deps[n].append(dll)
                    guest_n += 1
                else:
                    va = 0
                    host_n += 1
                slots.append(f'  {{0x{i.address:x}u, 0x{va:x}u, "{dll}", {json.dumps(nm)}}},')
        man[n] = {
            "file": fname,
            "image": rel_path,
            "base": hex(base),
            "size": hex(pe.OPTIONAL_HEADER.SizeOfImage),
            "entry": hex(base + pe.OPTIONAL_HEADER.AddressOfEntryPoint),
            "dll": bool(pe.FILE_HEADER.Characteristics & 0x2000),
            "imports_guest": guest_n,
            "imports_host": host_n,
        }

    order = []

    def visit(n):
        for d in deps[n]:
            if d not in order:
                visit(d)
        order.append(n)

    visit("mafia2.exe")
    plugins = sorted(set(names) - set(order))
    c = ['#include "images.h"', "const RnImage rn_images[] = {"]
    for n, m in man.items():
        c.append(f'  {{"{n}", "{m["image"]}", {m["base"]}u, {m["size"]}u, {m["entry"]}u, {int(m["dll"])}, {int(n in plugins)}}},')
    c += [
        "};",
        f"const uint32_t rn_image_count = {len(names)};",
        "const uint32_t rn_init_order[] = {" + ",".join(str(names.index(n)) for n in order) + "};",
        f"const uint32_t rn_init_count = {len(order)};",
        "const RnSlot rn_slots[] = {",
        *slots,
        "};",
        f"const uint32_t rn_slot_count = {len(slots)};",
        "const RnExport rn_exports[] = {",
        *exports,
        "};",
        f"const uint32_t rn_export_count = {len(exports)};",
        f"const uint32_t rn_heap_lo = 0x{heap_lo:x}u;",
        f"const char rn_default_root[] = {json.dumps(target.INSTALL)};",
        f"const int rn_sse2 = {int(target.SSE2)};",
        f"const char rn_physx_path[] = {json.dumps(target.PHYSX_PATH)};",
        f"const uint32_t rn_winver = 0x{target.WINVER:04x}u;",
    ]
    atomic_write_text(out_c, "\n".join(c) + "\n")
    return [m["image"] for m in man.values()]


def read_tsv_map(path: Path) -> dict[int, str]:
    out: dict[int, str] = {}
    for line in path.read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        f = line.split("\t")
        if len(f) >= 2:
            out[int(f[0], 16)] = f[1].strip()
    return out


_FORK_LIFTER = None
_FORK_ALL_SET = None


def _lift_chunk_fork(args: tuple[list[int], str]) -> tuple[list[tuple[int, str]], int]:
    vas, _tag = args
    bodies: list[tuple[int, str]] = []
    failed = 0
    for va in vas:
        try:
            code = _FORK_LIFTER.lift(va, lifted=_FORK_ALL_SET)
            if len(code.encode("utf-8")) > 2 * 1024 * 1024:
                code = (f'void f_{va:x}(Ctx *c) {{\n'
                        f'  c->halt=1; c->ret=0; c->halt_at=0x{va:x}u; c->why="lift body exceeds 2048 KiB guard"; return;\n'
                        f'}}\n')
        except Exception:
            failed += 1
            code = f'void f_{va:x}(Ctx *c) {{ c->halt=1; c->ret=0; c->halt_at=0x{va:x}u; c->why="lift failed"; return; }}\n'
        bodies.append((va, code))
    return bodies, failed


def _write_fb_shard(path: Path, items: list[tuple[int, str]]) -> Path:
    joined = "\n".join(code for _, code in items)
    refs = sorted({int(m, 16) for m in CALL_REF_RE.findall(joined)})
    decls = "\n".join(f"void f_{r:x}(Ctx *c);" for r in refs)
    path.write_text(lift.PROLOGUE + decls + "\n" + joined + "\n")
    return path


def _lift_dll_worker(args: tuple[str, str, str, list[int], str]) -> tuple[str, int, int]:
    pe_path_s, tsv_path_s, extra_tsv_s, vas, out_path_s = args
    funcs = read_tsv_map(Path(tsv_path_s))
    if extra_tsv_s and Path(extra_tsv_s).is_file():
        funcs.update(read_tsv_map(Path(extra_tsv_s)))
    all_set = set(funcs)
    lf = lift.Lifter(pe_path_s, funcs=funcs)
    bodies: list[str] = []
    defined: set[int] = set()
    failed = 0
    for va in vas:
        defined.add(va)
        try:
            code = lf.lift(va, lifted=all_set)
            if len(code.encode("utf-8")) > 2 * 1024 * 1024:
                code = (f'void f_{va:x}(Ctx *c) {{\n'
                        f'  c->halt=1; c->ret=0; c->halt_at=0x{va:x}u; c->why="lift body exceeds 2048 KiB guard"; return;\n'
                        f'}}\n')
        except Exception:
            failed += 1
            code = f'void f_{va:x}(Ctx *c) {{ c->halt=1; c->ret=0; c->halt_at=0x{va:x}u; c->why="lift failed"; return; }}\n'
        bodies.append(code)
    joined = "\n".join(bodies)
    refs = sorted({int(m, 16) for m in CALL_REF_RE.findall(joined)})
    decls = "\n".join(f"void f_{r:x}(Ctx *c);" for r in refs)
    Path(out_path_s).write_text(lift.PROLOGUE + decls + "\n" + joined + "\n")
    return out_path_s, len(vas), failed


def lift_fallbacks_parallel(fb_json: dict, pe_dir: Path, tsv_dir: Path, gen_dir: Path, jobs: int) -> tuple[list[Path], int]:
    """Lift ONLY the ~855 fallback functions across all 10 images in parallel."""
    global _FORK_LIFTER, _FORK_ALL_SET
    gen_dir.mkdir(parents=True, exist_ok=True)
    fb_files: list[Path] = []
    total_failed = 0

    exe_entry = next(r for r in fb_json["images"] if r["image"] == "mafia2.exe")
    dll_entries = [r for r in fb_json["images"] if r["image"] != "mafia2.exe" and r["fallbacks"]]

    # Start DLL fallback workers concurrently while parent initializes mafia2.exe Lifter once, then fork for exe chunks.
    ctx = mp.get_context("fork")
    dll_tasks = []
    for r in dll_entries:
        stem = r["image"].rsplit(".", 1)[0]
        vas = [int(x, 16) for x in r["fallbacks"]]
        out_c = str(gen_dir / f"fb_{stem}.c")
        dll_tasks.append((str(pe_dir / r["image"]), str(tsv_dir / r["tsv"]), r.get("extra_tsv") or "", vas, out_c))

    exe_vas = [int(x, 16) for x in exe_entry["fallbacks"]]
    # Init mafia2.exe Lifter once in parent so forked children share it via COW (~0.6s total instead of 8x0.6s).
    exe_funcs = read_tsv_map(tsv_dir / exe_entry["tsv"])
    if exe_entry.get("extra_tsv"):
        exe_funcs.update(read_tsv_map(Path(exe_entry["extra_tsv"])))
    _FORK_ALL_SET = set(exe_funcs)
    _FORK_LIFTER = lift.Lifter(str(pe_dir / "mafia2.exe"), funcs=exe_funcs)

    n_exe_workers = max(1, min(jobs, 10, len(exe_vas)))
    exe_chunks = [exe_vas[k::n_exe_workers] for k in range(n_exe_workers)]
    exe_tasks = [(ch, f"exe-{k}") for k, ch in enumerate(exe_chunks) if ch]

    all_exe_items: list[tuple[int, str]] = []
    with ctx.Pool(processes=jobs) as pool:
        f_exe = [pool.apply_async(_lift_chunk_fork, (t,)) for t in exe_tasks]
        f_dll = [pool.apply_async(_lift_dll_worker, (t,)) for t in dll_tasks]
        for fut in f_exe:
            items, fail = fut.get()
            all_exe_items.extend(items)
            total_failed += fail
        for fut in f_dll:
            out_s, _n, fail = fut.get()
            fb_files.append(Path(out_s))
            total_failed += fail

    # LPT bin-pack exe fallback functions into deterministic shard count (independent of -j) for stable caching.
    n_shards = max(1, min(EXE_FALLBACK_SHARDS, len(all_exe_items)))
    buckets: list[list[tuple[int, str]]] = [[] for _ in range(n_shards)]
    weights = [0] * n_shards
    for item in sorted(all_exe_items, key=lambda x: (-len(x[1]), x[0])):
        idx = min(range(n_shards), key=weights.__getitem__)
        buckets[idx].append(item)
        weights[idx] += len(item[1])
    for k, b in enumerate(buckets):
        if b:
            fb_files.append(_write_fb_shard(gen_dir / f"fb_mafia2_{k:02d}.c", b))

    _FORK_LIFTER = None
    _FORK_ALL_SET = None
    return sorted(fb_files), total_failed


def write_dispatch_table(all_addrs: list[int], c_addrs: list[int], out_c: Path) -> None:
    """rn_fn_addr: every lifted entry. rn_fn_ptr: only the C fallbacks, set at startup so the zeros of the x2w entries
    are not stored (host/dispatch.c takes those from the x2w objects' x2w_tabs, so no f_<e> is referenced here)."""
    addrs = sorted(set(all_addrs))
    in_c = set(c_addrs)
    lines = ['#include "rt.h"', ""]
    lines.extend(f"void f_{a:x}(Ctx *c);" for a in addrs if a in in_c)
    lines.append(f"const uint32_t rn_fn_count = {len(addrs)}u;")
    lines.append("const uint32_t rn_fn_addr[] = {")
    lines.extend(f"  0x{a:x}u," for a in addrs)
    lines.append("};")
    lines.append(f"void (*rn_fn_ptr[{len(addrs)}])(Ctx *);")
    lines.append("__attribute__((constructor(101))) static void rn_fn_ptr_init(void) {")
    lines.extend(f"  rn_fn_ptr[{k}] = f_{a:x};" for k, a in enumerate(addrs) if a in in_c)
    lines.append("}")
    atomic_write_text(out_c, "\n".join(lines) + "\n")


LINK_CACHE_KEEP = 4                              # ~130 MB each
IR_FLAGS = ("-S", "-emit-llvm", "-Xclang", "-disable-llvm-passes", "-Xclang", "-emit-llvm-uselists", "-o", "-")
IR_NAME_RE = re.compile(rb"^(?:; ModuleID|source_filename) = .*\n", re.M)
IR_SRCLOC_RE = re.compile(rb"!srcloc !(\d+)")


def strip_ir(text: bytes) -> bytes:
    """The module without what only names or locates its source: the file name, and the source offset clang attaches to
    each inline asm for error messages (it moves with every edit above it). Offsets keep their node numbers, so two asm
    statements still differ exactly when they did."""
    text = IR_NAME_RE.sub(b"", text, count=2)
    nodes = set(IR_SRCLOC_RE.findall(text))
    if not nodes:
        return text
    rest = IR_SRCLOC_RE.sub(b"", text)
    for n in nodes:
        if len(re.findall(rb"!" + n + rb"\b", rest)) == 1:     # its own definition: nothing but !srcloc uses it
            text = re.sub(rb"(?m)^!" + n + rb" = !\{i64 \d+(?:, i64 \d+)*\}$", b"!" + n + b" = srcloc", text)
    return text


def ir_key(cc_prefix: list[str], src_s: str, flags: list[str], sig: bytes) -> str | None:
    """Key of the module clang hands to the optimizer: the front end (~0.2 CPU s) has already dropped comments and every
    declaration, macro and inline this file does not use, and all the rest of the compile (up to 60 s) reads only this.
    None when the front end fails: the real compile then reports the error."""
    r = subprocess.run([*cc_prefix, *flags, *IR_FLAGS, src_s], capture_output=True)
    if r.returncode != 0:
        return None
    h = hashlib.sha256(b"ir_v1\0" + sig + b"\0")
    h.update("\0".join([*cc_prefix, *(f for f in flags if not f.startswith("-I"))]).encode("utf-8") + b"\0")
    h.update(strip_ir(r.stdout))
    return h.hexdigest()


def link_or_copy(src: Path, dst: Path) -> None:
    dst.unlink(missing_ok=True)
    try:
        os.link(src, dst)
    except OSError:                              # exFAT has no hard links
        shutil.copyfile(src, dst)


def clone_file(src: Path, dst: Path) -> None:
    """Copy; on APFS a clone, which writes no data."""
    dst.unlink(missing_ok=True)
    if sys.platform != "darwin" or subprocess.run(["cp", "-c", str(src), str(dst)], capture_output=True).returncode != 0:
        shutil.copyfile(src, dst)


def compile_c_one(args: tuple[list[str], str, str, list[str], Path, bytes]) -> tuple[str, float, int, bool]:
    """Compile src into obj, or reuse the object of an earlier source that gave the same IR. True = really compiled."""
    cc_prefix, src_s, obj_s, flags, ir_dir, sig = args
    t0 = time.monotonic()
    obj_p = Path(obj_s)
    obj_p.parent.mkdir(parents=True, exist_ok=True)
    tmp_p = obj_p.with_name(f"{obj_p.name}.{os.getpid()}.{threading.get_ident()}.tmp.o")
    try:
        key = ir_key(cc_prefix, src_s, flags, sig)
        ir_obj = ir_dir / key[:2] / f"{key}.o" if key else None
        built = not (ir_obj and ir_obj.is_file() and ir_obj.stat().st_size > 0)
        if built:
            r = subprocess.run([*cc_prefix, *flags, "-c", src_s, "-o", str(tmp_p)], capture_output=True, text=True)
            if r.returncode != 0:
                raise RuntimeError(f"compile failed on {src_s}:\n{r.stderr[:4000]}")
            if ir_obj:
                ir_obj.parent.mkdir(parents=True, exist_ok=True)
                ir_tmp = ir_obj.with_name(tmp_p.name)
                link_or_copy(tmp_p, ir_tmp)
                os.replace(ir_tmp, ir_obj)
        else:
            link_or_copy(ir_obj, tmp_p)
        os.replace(tmp_p, obj_p)
    except Exception:
        try:
            tmp_p.unlink()
        except FileNotFoundError:
            pass
        raise
    return Path(src_s).name, time.monotonic() - t0, obj_p.stat().st_size, built


def _finalize_cached_dir(staging: Path, final_dir: Path) -> Path:
    """Atomically publish a staged cache directory with a _complete sentinel."""
    (staging / "_complete").write_text("ok\n")
    try:
        os.replace(staging, final_dir)
    except OSError:
        if (final_dir / "_complete").is_file():
            shutil.rmtree(staging, ignore_errors=True)
        else:
            shutil.rmtree(final_dir, ignore_errors=True)
            os.replace(staging, final_dir)
    return final_dir


def _hash_lifter_scripts() -> bytes:
    recomp_dir = Path(__file__).resolve().parent
    h = hashlib.sha256()
    for name in LIFTER_SCRIPT_NAMES:
        p = recomp_dir / name
        if p.is_file():
            h.update(name.encode("utf-8") + b"\0" + p.read_bytes() + b"\0")
    return h.digest()


def build_rust_10img(
    *,
    out_dir: Path,
    pe_dir: Path,
    tsv_dir: Path,
    x2w_bin: Path,
    cc: str,
    jobs: int,
    opt: str = "-O2",
    run_wasm_opt: bool = False,
    names: bool = False,
    split_loader: bool = False,
    fold: bool = False,
    branch_hints: bool = False,
    extra_c_only: list[int] | None = None,
    cache_dir: Path | None = None,
    force_link: bool = False,
    link_cache: Path | None = None,
    superopt: bool = False,
    fast_nan: bool = False,
    gil: bool = False,
    compact_mem: bool = False,
    mobile_mem: int = 0,
) -> dict:
    t_total = time.monotonic()
    out_dir = out_dir.resolve()
    pe_dir = pe_dir.resolve()
    tsv_dir = tsv_dir.resolve()
    cache_root = (cache_dir.resolve() if cache_dir is not None else (out_dir / "obj_cache"))
    host_dir = ROOT / "host"
    gen_dir = out_dir / "gen"
    wasm_dir = out_dir / "wasm"
    img_dir = out_dir / "img"
    tmp_dir = out_dir / "tmp"
    obj_cache_dir = cache_root / "obj"
    x2w_cache_root = cache_root / "x2w"
    fb_c_cache_root = cache_root / "fb_c"
    fb_obj_cache_root = cache_root / "fb"
    for d in (gen_dir, wasm_dir, img_dir, tmp_dir, obj_cache_dir, x2w_cache_root, fb_c_cache_root, fb_obj_cache_root):
        d.mkdir(parents=True, exist_ok=True)
    os.environ["TMPDIR"] = str(tmp_dir)

    stat_cache = StatHashCache(cache_root / "stat_hashes.json")
    bytes_cache: dict[Path, bytes] = {}
    comp_sig, compile_prefix = cached_compiler_info(cc, cache_root)
    base, guest_end = guest_window()
    mem_end = 0xffff0000
    if compact_mem:
        # Low-RAM zero-base profile: 1,280 MiB guest + 512 MiB host = 1,792 MiB, all of it commit charge on
        # Windows. Guest: images end at 0x11000000 (272 MiB), and VirtualAlloc fills the 226 MiB hole below PhysXCore first
        # (host/win32.c image_hole), which leaves 1,234 MiB for heap + VirtualAlloc. Highest use measured: 945 MiB (heap 400 +
        # VirtualAlloc 545, quality preset), 248 of them TinyAlloc reserve that rn_tiny_pool gives back below 1,536 MiB. The 1,152 MiB window of 2026-12-14 had 880 MiB and no hole, and ran out at
        # 549 s. Host: 340 MiB measured after a Quick Save, and with 384
        # players hit Aborted(OOM) from 20 min on, the second cause of stops in play (field, 2026-12-23): 512. tools/mem/image_hole_test.sh replays these sizes.
        guest_end = 0x50000000
        mem_end = 0x70000000
        if mobile_mem:
            # Phones: mobile_mem MiB of guest + 384 MiB host (DS6: 704 + 384 = 1,088 MiB, under ~1,200 MB iOS Jetsam;
            # legacy small build was 960 + 384 = 1,344 MiB). rn_tiny_pool gives back 248 MiB the game reserves and never
            # commits. Loads, margins and what is not proven: census/AXIOM_LAB_2026-12-27.md, census/MOBILE_SURVIVAL_BREAKTHROUGH.md.
            guest_end = mobile_mem << 20
            mem_end = guest_end + (384 << 20)
    mem_defines = [f"-DRN_GUEST_END={hex(guest_end)}u", f"-DRN_MEM_END={hex(mem_end)}u"] if compact_mem else []
    bases, heap_lo = target.bases()

    # Precompute PE hashes once (stat-backed, <1 ms on warm cache).
    pe_hashes: dict[str, tuple[str, int]] = {}
    for fname in bases:
        src = pe_dir / fname
        if not src.is_file():
            raise SystemExit(f"missing rebased PE {src}")
        digest, sz, _ = stat_cache.sha256(src)
        pe_hashes[fname] = (digest, sz)

    # Stage 0: Stage 10 rebased PEs & generate 10-image image_tables.c (cached).
    t0 = time.monotonic()
    image_table_c = gen_dir / "image_tables.c"
    stage0_meta = gen_dir / "image_tables.meta.json"
    s0h = hashlib.sha256(b"stage0_v1\0")
    s0h.update(json.dumps({
        "name": target.NAME,
        "install": target.INSTALL,
        "sse2": int(target.SSE2),
        "physx": target.PHYSX_PATH,
        "winver": target.WINVER,
        "heap_lo": heap_lo,
        "bases": list(bases.items()),
        "pe_hashes": {k: v[0] for k, v in pe_hashes.items()},
    }, sort_keys=True).encode("utf-8"))
    stage0_key = s0h.hexdigest()

    stage0_hit = False
    images: list[str] = []
    if stage0_meta.is_file() and image_table_c.is_file():
        try:
            meta = json.loads(stage0_meta.read_text())
            if (
                meta.get("key") == stage0_key
                and isinstance(meta.get("images"), list)
                and all((img_dir / fn).is_file() and (img_dir / fn).stat().st_size == sz for fn, (_, sz) in pe_hashes.items())
            ):
                images = meta["images"]
                stage0_hit = True
        except Exception:
            stage0_hit = False
    if not stage0_hit:
        images = generate_image_tables(pe_dir, img_dir, image_table_c)
        atomic_write_text(stage0_meta, json.dumps({"key": stage0_key, "images": images}))
    t_img = time.monotonic() - t0
    print(f"[stage 0] image_tables.c + 10 PEs ({'CACHE HIT' if stage0_hit else 'built'}): {t_img:.3f}s", flush=True)

    # Stage 1: Native Rust x2w_rs batch (10 images -> 10 .o files), content-cached.
    t1 = time.monotonic()
    c_only_set: set[int] = set(lift.PROBES)
    for mp_map in target.HOST_FUNCS.values():
        c_only_set.update(mp_map.keys())
    if extra_c_only:
        c_only_set.update(extra_c_only)
    mid_hooks_set = set(patches.MID_HOOKS.keys())

    x2w_sha = stat_cache.sha256(x2w_bin)[0]
    tsv_paths = sorted(tsv_dir.glob("*.tsv"))
    tsv_hashes = [(p.name, stat_cache.sha256(p)[0]) for p in tsv_paths]

    s1h = hashlib.sha256(b"x2w_rs_stage1_v2\0--inline\0--intrinsics\0")
    s1h.update(f"x2w:{x2w_sha}\0base:{hex(base)}:{hex(guest_end)}\0".encode("utf-8"))
    for fname in GOG_10_ORDER:
        s1h.update(f"pe:{fname}:{pe_hashes[fname][0]}\0".encode("utf-8"))
    for nm, dig in tsv_hashes:
        s1h.update(f"tsv:{nm}:{dig}\0".encode("utf-8"))
    s1h.update(("c_only:" + ",".join(f"0x{a:x}" for a in sorted(c_only_set)) + "\0").encode("utf-8"))
    s1h.update(("mid:" + ",".join(f"0x{a:x}" for a in sorted(mid_hooks_set)) + "\0").encode("utf-8"))
    x87_sigs = ",".join(f"0x{a:x}:{i}:{o}" for a, (i, o) in sorted(patches.X87_SIGS.items()))
    s1h.update(("x87sigs:" + x87_sigs + "\0").encode("utf-8"))
    x2w_extra = [f for f, on in (("--superopt", superopt), ("--fast-nan", fast_nan)) if on]
    if os.environ.get("X2W_NAN_TRACE") == "1":  # diagnostic: x2w_rs --nan-trace (host/main.c rn_nan_ring_dump)
        x2w_extra.append("--nan-trace")
    # x2w_rs --hot-tab: only the VAs an indirect call reaches in practice keep a function-table slot (V8 charges ~28 bytes
    # per table entry per worker instance); the rest run through x2w_cold. Regenerate with RN_ICALL_PROFILE=1 + tools/recomp/icall_hot.py.
    hot_tab = tsv_dir / "hot_tab.txt"
    if hot_tab.is_file():
        x2w_extra += ["--hot-tab", str(hot_tab)]
        s1h.update(("hot_tab:" + hashlib.sha256(hot_tab.read_bytes()).hexdigest() + "\0").encode("utf-8"))
    # No absolute path in a key: it made every worktree run the whole batch again for the same inputs.
    s1h.update(("extra:" + ",".join(x for x in x2w_extra if x != str(hot_tab)) + "\0").encode("utf-8"))
    stage1_key = s1h.hexdigest()

    stage1_dir = x2w_cache_root / stage1_key
    stage1_objs = [stage1_dir / f"{pe.rsplit('.', 1)[0]}.o" for pe in GOG_10_ORDER]
    stage1_fb_path = stage1_dir / "fallbacks.json"
    stage1_rep_path = stage1_dir / "x2w_report.json"

    stage1_hit = (
        (stage1_dir / "_complete").is_file()
        and stage1_fb_path.is_file()
        and stage1_rep_path.is_file()
        and all(o.is_file() and o.stat().st_size > 0 for o in stage1_objs)
    )
    if not stage1_hit:
        staging = x2w_cache_root / f"{stage1_key}.tmp.{os.getpid()}"
        if staging.exists():
            shutil.rmtree(staging, ignore_errors=True)
        staging.mkdir(parents=True, exist_ok=True)
        x2w_cmd = [
            str(x2w_bin), "batch",
            "--pe-dir", str(img_dir),
            "--tsv-dir", str(tsv_dir),
            "--out-dir", str(staging),
            "--mode", "obj",
            "--base", hex(base),
            "--guest-end", hex(guest_end),
            "--jobs", str(jobs),
            "--inline",
            "--intrinsics",
            *x2w_extra,
            "--c-only", ",".join(f"0x{a:x}" for a in sorted(c_only_set)),
            "--mid-hooks", ",".join(f"0x{a:x}" for a in sorted(mid_hooks_set)),
            "--x87-sigs", x87_sigs,
            "--fallbacks", str(staging / "fallbacks.json"),
            "--report", str(staging / "x2w_report.json"),
        ]
        subprocess.run(x2w_cmd, check=True)
        _finalize_cached_dir(staging, stage1_dir)

    fb_json_bytes = stage1_fb_path.read_bytes()
    fb_json = json.loads(fb_json_bytes)
    # The stage-1 cache is keyed by content, but x2w_rs writes absolute extra_tsv paths (<tsv_dir>/<stem>_late.tsv,
    # x2w_rs main.rs) of the checkout that first filled the entry; removing that worktree broke every later build
    # (FileNotFoundError .../t3-97da1efb.../mafia2_late.tsv, 2026-12-14). Point them at this checkout's tsv_dir.
    for r in fb_json["images"]:
        if r.get("extra_tsv"):
            r["extra_tsv"] = str(tsv_dir / Path(r["extra_tsv"]).name)
    x2w_rep = json.loads(stage1_rep_path.read_text())

    # Keep out_dir/{fallbacks.json,x2w_report.json} current without rewriting on every hit.
    out_stage1_stamp = out_dir / ".stage1.key"
    if not (out_stage1_stamp.is_file() and out_stage1_stamp.read_text().strip() == stage1_key and (out_dir / "fallbacks.json").is_file()):
        sync_file_if_changed(stage1_fb_path, out_dir / "fallbacks.json")
        sync_file_if_changed(stage1_rep_path, out_dir / "x2w_report.json")
        atomic_write_text(out_stage1_stamp, stage1_key + "\n")

    x2w_objs = stage1_objs
    t_x2w = time.monotonic() - t1
    total_fb = sum(len(r["fallbacks"]) for r in fb_json["images"])
    all_addrs = [int(a, 16) for r in fb_json["images"] for a in r["all"]]
    print(
        f"[stage 1] x2w_rs batch ({'CACHE HIT ' + stage1_key[:10] if stage1_hit else '10 images -> .o'}): "
        f"{t_x2w:.3f}s | {x2w_rep['total_ok']}/{x2w_rep['total_functions']} direct, {total_fb} C fallbacks",
        flush=True,
    )

    # Compile flag sets (shared across Stage 2/3 cache keys).
    # Parallel guest threads (-DRN_PAR) are default; pass --gil or RN_PAR=0 to opt out.
    par = (not gil) and os.environ.get("RN_PAR", "1") != "0"
    lifted_flags = [
        opt, "-pthread", "-msimd128", "-DRN_LIFTED", "-DRN_GUARD", *mem_defines,
        *(["-DRN_PAR"] if par else []),
        f"-I{host_dir}", "-fno-strict-aliasing", "-Wno-everything",
    ]
    host_flags = [
        "-O3", "-pthread", "-msimd128", "-DRN_GUARD", *mem_defines,
        *(["-DRN_PAR"] if par else []),
        f"-I{host_dir}", "-fno-strict-aliasing", "-Wno-unused-function",
    ]
    table_flags = [
        "-O0", "-pthread", "-msimd128", "-DRN_GUARD", *mem_defines,
        *(["-DRN_PAR"] if par else []),
        f"-I{host_dir}", "-Wno-everything",
    ]
    norm_lifted_flags = normalize_flags(lifted_flags, host_dir)
    norm_host_flags = normalize_flags(host_flags, host_dir)
    norm_table_flags = normalize_flags(table_flags, host_dir)

    # Transitive headers for lifted fallbacks and dispatch_table.c (rt.h + sse_rt.h + ...).
    rt_includes = collect_transitive_includes(lift.PROLOGUE.encode("utf-8"), host_dir, host_dir, bytes_cache)
    rt_inc_h = hashlib.sha256()
    for rel, data in rt_includes:
        rt_inc_h.update(rel.encode("utf-8") + b"\0" + data + b"\0")
    rt_inc_digest = rt_inc_h.digest()

    # Stage 2: Check content-addressed cache for fallback .o bundle first (skips BOTH lift AND emcc).
    t2 = time.monotonic()
    fblh = hashlib.sha256(b"fb_lift_v1\0")
    fblh.update(json.dumps([{**r, "extra_tsv": Path(r.get("extra_tsv") or "").name} for r in fb_json["images"]], sort_keys=True).encode("utf-8"))
    fblh.update(_hash_lifter_scripts())
    fblh.update(f"shards:{EXE_FALLBACK_SHARDS}\0".encode("utf-8"))
    fblh.update(f"nantrace:{os.environ.get('X2W_NAN_TRACE', '')}\0".encode("utf-8"))  # lift.py NAN_TRACE
    for fname in GOG_10_ORDER:
        fblh.update(f"pe:{fname}:{pe_hashes[fname][0]}\0".encode("utf-8"))
    for nm, dig in tsv_hashes:
        fblh.update(f"tsv:{nm}:{dig}\0".encode("utf-8"))
    for r in fb_json["images"]:
        if r.get("extra_tsv") and Path(r["extra_tsv"]).is_file():
            fblh.update(f"extra:{r['image']}:{stat_cache.sha256(Path(r['extra_tsv']))[0]}\0".encode("utf-8"))
    fb_lift_key = fblh.hexdigest()

    fboh = hashlib.sha256(b"fb_obj_v1\0")
    fboh.update(fb_lift_key.encode("ascii") + b"\0")
    fboh.update(comp_sig + b"\0")
    fboh.update("\0".join(norm_lifted_flags).encode("utf-8") + b"\0")
    fboh.update(rt_inc_digest)
    fb_obj_key = fboh.hexdigest()

    fb_obj_dir = fb_obj_cache_root / fb_obj_key
    fb_obj_manifest = fb_obj_dir / "manifest.json"
    fb_obj_hit = False
    fb_objs: list[Path] = []
    fb_c_files: list[Path] = []
    lift_failed = 0
    fb_c_hit = False

    if (fb_obj_dir / "_complete").is_file() and fb_obj_manifest.is_file():
        try:
            man = json.loads(fb_obj_manifest.read_text())
            cand_objs = [fb_obj_dir / nm for nm in man["objs"]]
            if cand_objs and all(o.is_file() and o.stat().st_size > 0 for o in cand_objs):
                fb_objs = cand_objs
                lift_failed = int(man.get("lift_failed", 0))
                fb_obj_hit = True
        except Exception:
            fb_obj_hit = False

    if not fb_obj_hit:
        fb_c_dir = fb_c_cache_root / fb_lift_key
        fb_c_manifest = fb_c_dir / "manifest.json"
        if (fb_c_dir / "_complete").is_file() and fb_c_manifest.is_file():
            try:
                cman = json.loads(fb_c_manifest.read_text())
                cand_c = [fb_c_dir / nm for nm in cman["files"]]
                if cand_c and all(c.is_file() and c.stat().st_size > 0 for c in cand_c):
                    fb_c_files = cand_c
                    lift_failed = int(cman.get("lift_failed", 0))
                    fb_c_hit = True
            except Exception:
                fb_c_hit = False
        if not fb_c_hit:
            staging_c = fb_c_cache_root / f"{fb_lift_key}.tmp.{os.getpid()}"
            if staging_c.exists():
                shutil.rmtree(staging_c, ignore_errors=True)
            staging_c.mkdir(parents=True, exist_ok=True)
            lifted_paths, lift_failed = lift_fallbacks_parallel(fb_json, img_dir, tsv_dir, staging_c, jobs)
            atomic_write_text(
                staging_c / "manifest.json",
                json.dumps({"files": [p.name for p in lifted_paths], "lift_failed": lift_failed}),
            )
            _finalize_cached_dir(staging_c, fb_c_dir)
            fb_c_files = [fb_c_dir / p.name for p in lifted_paths]

    # Dispatch table .o cache key (skip writing & compiling dispatch_table.c on hit).
    sorted_addrs = sorted(set(all_addrs))
    c_addrs = sorted({int(a, 16) for r in fb_json["images"] for a in r["fallbacks"]})
    dh = hashlib.sha256(b"disp_v2\0")
    dh.update(struct.pack(f"<{len(c_addrs)}I", *c_addrs))
    dh.update(comp_sig + b"\0")
    dh.update("\0".join(norm_table_flags).encode("utf-8") + b"\0")
    dh.update(rt_inc_digest)
    dh.update(struct.pack(f"<{len(sorted_addrs)}I", *sorted_addrs))
    disp_key = dh.hexdigest()
    disp_o = obj_cache_dir / disp_key[:2] / f"{disp_key}.o"
    disp_hit = disp_o.is_file() and disp_o.stat().st_size > 0
    dispatch_c = gen_dir / "dispatch_table.c"
    if not disp_hit:
        write_dispatch_table(sorted_addrs, c_addrs, dispatch_c)

    t_lift = time.monotonic() - t2
    if fb_obj_hit and disp_hit:
        print(
            f"[stage 2] fallbacks ({total_fb} fns) + dispatch_table ({len(sorted_addrs)} fns) "
            f"CACHE HIT ({fb_obj_key[:10]}): {t_lift:.3f}s",
            flush=True,
        )
    else:
        fb_tag = "fb-obj HIT" if fb_obj_hit else ("fb-c HIT" if fb_c_hit else f"lifted {total_fb} fns ({len(fb_c_files)} files, {lift_failed} stubs)")
        disp_tag = "disp HIT" if disp_hit else f"disp {len(sorted_addrs)} fns"
        print(f"[stage 2] {fb_tag} + {disp_tag}: {t_lift:.3f}s", flush=True)

    # Stage 3: Compile ONLY cache-missing fallback C shards + host/*.c + tables in parallel with emcc/clang.
    t3 = time.monotonic()
    compile_tasks: list[tuple[list[str], str, str, list[str], Path, bytes]] = []
    ir_dir = cache_root / "ir"

    fb_staging_dir: Path | None = None
    fb_shard_objs: list[Path] = []
    if not fb_obj_hit:
        fb_staging_dir = fb_obj_cache_root / f"{fb_obj_key}.tmp.{os.getpid()}"
        if fb_staging_dir.exists():
            shutil.rmtree(fb_staging_dir, ignore_errors=True)
        fb_staging_dir.mkdir(parents=True, exist_ok=True)
        fb_objs = [fb_staging_dir / (src.stem + ".o") for src in fb_c_files]
        # The bundle key above changes with every lifter binary, .tsv or patches.py edit, while the C of most shards stays
        # the same: each shard is also cached by its own text, so only the ones that really changed compile.
        for src in fb_c_files:
            kh = hashlib.sha256(b"fb_shard_v1\0" + comp_sig + b"\0")
            kh.update("\0".join(norm_lifted_flags).encode("utf-8") + b"\0" + rt_inc_digest)
            kh.update(src.name.encode("utf-8") + b"\0" + src.read_bytes())
            key = kh.hexdigest()
            fb_shard_objs.append(obj_cache_dir / key[:2] / f"{key}.o")
            if not (fb_shard_objs[-1].is_file() and fb_shard_objs[-1].stat().st_size > 0):
                compile_tasks.append((compile_prefix, str(src), str(fb_shard_objs[-1]), lifted_flags, ir_dir, comp_sig))
    fb_compiled = len(compile_tasks)

    host_sources = [host_dir / Path(p).name for p in HOST_SRCS] + [image_table_c]
    host_objs: list[Path] = []
    host_keys: list[str] = []
    host_hits = 0
    host_misses = 0
    host_flags_bytes = "\0".join(norm_host_flags).encode("utf-8")

    for src in host_sources:
        src_bytes = bytes_cache.get(src)
        if src_bytes is None:
            src_bytes = src.read_bytes()
            bytes_cache[src] = src_bytes
        incs = collect_transitive_includes(src_bytes, src.parent, host_dir, bytes_cache)
        kh = hashlib.sha256(b"host_v1\0")
        kh.update(comp_sig + b"\0")
        kh.update(host_flags_bytes + b"\0")
        kh.update(src.name.encode("utf-8") + b"\0" + src_bytes + b"\0")
        for rel, data in incs:
            kh.update(rel.encode("utf-8") + b"\0" + data + b"\0")
        key = kh.hexdigest()
        host_keys.append(key)
        o = obj_cache_dir / key[:2] / f"{key}.o"
        host_objs.append(o)
        if o.is_file() and o.stat().st_size > 0:
            host_hits += 1
        else:
            host_misses += 1
            compile_tasks.append((compile_prefix, str(src), str(o), host_flags, ir_dir, comp_sig))

    host_objs.append(disp_o)
    host_keys.append(disp_key)
    if disp_hit:
        host_hits += 1
    else:
        host_misses += 1
        compile_tasks.append((compile_prefix, str(dispatch_c), str(disp_o), table_flags, ir_dir, comp_sig))

    slowest: list[tuple[float, str]] = []
    ir_hits = 0
    if len(compile_tasks) == 1:
        nm, dt, _sz, built = compile_c_one(compile_tasks[0])
        ir_hits += not built
        slowest.append((dt, nm))
    elif compile_tasks:
        compile_tasks.sort(key=lambda t: -Path(t[1]).stat().st_size)
        with concurrent.futures.ThreadPoolExecutor(max_workers=min(jobs, len(compile_tasks))) as ex:
            futs = [ex.submit(compile_c_one, t) for t in compile_tasks]
            for fut in concurrent.futures.as_completed(futs):
                nm, dt, _sz, built = fut.result()
                ir_hits += not built
                slowest.append((dt, nm))
    slowest.sort(reverse=True)

    if fb_staging_dir is not None:
        for cached, o in zip(fb_shard_objs, fb_objs):
            shutil.copyfile(cached, o)
        atomic_write_text(
            fb_staging_dir / "manifest.json",
            json.dumps({"objs": [o.name for o in fb_objs], "lift_failed": lift_failed}),
        )
        _finalize_cached_dir(fb_staging_dir, fb_obj_dir)
        fb_objs = [fb_obj_dir / o.name for o in fb_objs]

    t_emcc = time.monotonic() - t3
    fb_obj_bytes = sum(o.stat().st_size for o in fb_objs)
    host_obj_bytes = sum(o.stat().st_size for o in host_objs)
    top3 = ", ".join(f"{nm}:{dt:.2f}s" for dt, nm in slowest[:3]) if slowest else "all cached"
    print(
        f"[stage 3] emcc compile (compiled {len(compile_tasks) - ir_hits}, {ir_hits} same IR, "
        f"fb={'HIT' if fb_obj_hit else f'{fb_compiled} of {len(fb_objs)} built'}={fb_obj_bytes/1048576:.2f} MiB, "
        f"host/tables={host_hits} hit/{host_misses} miss={host_obj_bytes/1048576:.2f} MiB): "
        f"{t_emcc:.3f}s ({top3})",
        flush=True,
    )

    # Stage 4: Final wasm-ld / emcc link (skipped on no-op rebuild when link stamp matches).
    t4 = time.monotonic()
    out_js = wasm_dir / "mafia2.js"
    out_wasm = wasm_dir / "mafia2.wasm"
    all_objs = x2w_objs + fb_objs + host_objs
    link_flags = [
        "-O1", "-pthread", *(("--profiling-funcs",) if names else ()), f"-Wl,--threads={jobs}",
        # web/split_loader.js is the whole ?split= path: primary-first instantiateWasm, background secondary,
        # pthread table patch. A module with no placeholder imports takes its unsplit passthrough branch.
        *(("--pre-js", str(ROOT / "web/split_loader.js")) if split_loader else ()),
        # Zero-base guest (host/rt.h RN_GUARD): host static data, stack and heap start above the guest window.
        f"-sINITIAL_MEMORY={mem_end}", "-sALLOW_MEMORY_GROWTH=0", f"-sGLOBAL_BASE={guest_end}",
        *(["-sSTACK_SIZE=2MB", "-sDEFAULT_PTHREAD_STACK_SIZE=1MB"] if compact_mem else ["-sSTACK_SIZE=4MB", "-sDEFAULT_PTHREAD_STACK_SIZE=4MB"]),
        "-sPROXY_TO_PTHREAD=1", "-sPTHREAD_POOL_SIZE=Module.rnPool||32", "-sEXIT_RUNTIME=1",
        "-sERROR_ON_UNDEFINED_SYMBOLS=1", "-sMODULARIZE=1", "-sEXPORT_NAME=Mafia2",
        "-sEXPORTED_RUNTIME_METHODS=FS,ENV,HEAPU8,HEAP32,HEAPU32,callMain,wasmMemory",
        "-sEXPORTED_FUNCTIONS=_main,_malloc,_free,_rn_gpu_mailbox,_rn_input_ring,_rn_audio_ring,_rn_io_layout,_rn_physx_gpu_ring",
        "-sFORCE_FILESYSTEM=1", "-sENVIRONMENT=web,worker",
    ]
    lh = hashlib.sha256(b"link_v2_trapsig\0")
    lh.update(comp_sig + b"\0")
    lh.update("\0".join(link_flags).encode("utf-8") + b"\0")
    if split_loader:
        lh.update((ROOT / "web/split_loader.js").read_bytes() + b"\0")
    lh.update(f"opt:{int(run_wasm_opt)}:names:{int(names)}:fold:{2 if fold else 0}:hints:{int(branch_hints)}\0".encode("utf-8"))
    lh.update(f"s1:{stage1_key}\0fb:{fb_obj_key}\0".encode("utf-8"))
    for k in host_keys:
        lh.update(k.encode("ascii") + b"\0")
    link_sig = lh.hexdigest()
    link_stamp = wasm_dir / "mafia2.link.sha256"

    link_hit = (
        not force_link
        and out_wasm.is_file()
        and out_wasm.stat().st_size > 0
        and out_js.is_file()
        and out_js.stat().st_size > 0
        and link_stamp.is_file()
        and link_stamp.read_text().strip() == link_sig
    )

    # The linked module depends only on link_sig, never on out_dir: a web/ or tools edit takes the one of an earlier build.
    link_entry = link_cache / link_sig if link_cache else None
    link_files = [out_js, out_wasm, *([wasm_dir / "fold.json"] if fold else [])]
    link_reused = False
    if link_entry and not link_hit and not force_link and (link_entry / "_complete").is_file():
        try:
            for f in link_files:
                clone_file(link_entry / f.name, f)
            os.utime(link_entry)                 # newest = last used
            atomic_write_text(link_stamp, link_sig + "\n")
            link_hit = link_reused = True
        except OSError:                          # another build is pruning it: link as usual
            pass

    t_wo = 0.0
    if link_hit:
        t_link = time.monotonic() - t4
        wasm_bytes = out_wasm.stat().st_size
        print(
            f"[stage 4] emcc/wasm-ld link CACHE HIT ({link_sig[:10]}): "
            f"{t_link:.3f}s | mafia2.wasm = {wasm_bytes} B ({wasm_bytes/1048576:.2f} MiB)",
            flush=True,
        )
    else:
        rsp = wasm_dir / "objects.rsp"
        rsp.write_text("\n".join(str(o) for o in all_objs) + "\n")
        subprocess.run([cc, f"@{rsp}", "-o", str(out_js), *link_flags], check=True)
        # Preserve WASM trap function frames (e.g. @x2w_5f6020:ac1d3e) when pthread worker catch rethrows to page/RUM.
        js_txt = out_js.read_text(encoding="utf-8")
        old_catch = "if (runtimeInitialized) __emscripten_thread_crashed();\n      throw ex;"
        new_catch = (
            "if (runtimeInitialized) __emscripten_thread_crashed();\n"
            "      if (ex instanceof WebAssembly.RuntimeError) {\n"
            "        const _f = [...String(ex.stack).matchAll(/(?:at (?:.*?\\.wasm\\.)?([\\w$.]+) \\()?\\S*?wasm-function\\[(\\d+)\\]:0x([0-9a-f]+)/g)].slice(0, 4);\n"
            "        if (_f.length) throw new WebAssembly.RuntimeError(ex.message + ' @' + _f.map(m => (/^x2w|^rn_/.test(m[1]) ? m[1] : 'f' + m[2]) + ':' + m[3]).join('<'));\n"
            "      }\n"
            "      throw ex;"
        )
        if old_catch in js_txt:
            out_js.write_text(js_txt.replace(old_catch, new_catch, 1), encoding="utf-8")
        t_link = time.monotonic() - t4
        wasm_bytes_pre = out_wasm.stat().st_size
        print(f"[stage 4] emcc/wasm-ld link: {t_link:.3f}s | mafia2.wasm = {wasm_bytes_pre} B ({wasm_bytes_pre/1048576:.2f} MiB)", flush=True)

        if run_wasm_opt:
            from build_wasm import find_wasm_opt
            wo = find_wasm_opt(cc)
            if wo is None:
                raise SystemExit("wasm-opt not found")
            t5 = time.monotonic()
            subprocess.run([
                str(wo), "-O1", "--mvp-features", "--enable-threads", "--enable-bulk-memory",
                "--enable-bulk-memory-opt", "--enable-call-indirect-overlong", "--enable-multivalue",
                "--enable-mutable-globals", "--enable-nontrapping-float-to-int", "--enable-reference-types",
                "--enable-sign-ext", "--enable-simd", "--enable-tail-call",
                str(out_wasm), "-o", str(out_wasm),
            ], check=True)
            t_wo = time.monotonic() - t5
            print(f"[stage 5] wasm-opt -O1: {t_wo:.3f}s | mafia2.wasm = {out_wasm.stat().st_size} B ({out_wasm.stat().st_size/1048576:.2f} MiB)", flush=True)

        if fold:
            # x2w_rs fold: exact + parametric ICF and minimal LEB128 over the linked module. Appends shared bodies
            # and turns folded entries into thunks/forwarders, so no function index moves (elem table, dispatch
            # table, exports and the split loader keep working unchanged).
            fold_tmp = wasm_dir / "mafia2.fold.wasm"
            fold_rep = wasm_dir / "fold.json"
            subprocess.run([str(x2w_bin), "fold", "--in", str(out_wasm), "--out", str(fold_tmp),
                            "--report", str(fold_rep), "--jobs", str(jobs),
                            *(("--branch-hints",) if branch_hints else ())], check=True)
            os.replace(fold_tmp, out_wasm)
            fold_summary = json.loads(fold_rep.read_text())
            print(f"[stage 4.5] fold ICF + minimal LEB: {fold_summary['in_bytes']} -> {fold_summary['out_bytes']} B "
                  f"(-{fold_summary['delta_bytes']/1048576:.2f} MiB, {fold_summary['clusters_folded']} clusters, "
                  f"{fold_summary['folded_functions']} fns)", flush=True)

        atomic_write_text(link_stamp, link_sig + "\n")
        wasm_bytes = out_wasm.stat().st_size
        if link_entry:
            staging = link_cache / f"{link_sig}.tmp.{os.getpid()}"
            staging.mkdir(parents=True, exist_ok=True)
            for f in link_files:
                clone_file(f, staging / f.name)
            _finalize_cached_dir(staging, link_entry)
            old = sorted((d for d in link_cache.iterdir() if (d / "_complete").is_file()), key=lambda d: d.stat().st_mtime)
            for d in old[:-LINK_CACHE_KEEP]:
                shutil.rmtree(d, ignore_errors=True)

    images_json_text = json.dumps(images)
    images_json_path = wasm_dir / "images.json"
    if not (images_json_path.is_file() and images_json_path.read_text() == images_json_text):
        atomic_write_text(images_json_path, images_json_text)
    top_link = out_dir / "mafia2.wasm"
    if not (top_link.is_symlink() and os.readlink(top_link) == str(out_wasm)):
        if top_link.is_symlink() or top_link.exists():
            top_link.unlink()
        top_link.symlink_to(out_wasm)

    stat_cache.save()
    fold_rep_path = wasm_dir / "fold.json"
    fold_summary = json.loads(fold_rep_path.read_text()) if fold and fold_rep_path.is_file() else None
    total_s = time.monotonic() - t_total
    summary = {
        "out_wasm": str(out_wasm),
        "cache_dir": str(cache_root),
        "wasm_bytes": wasm_bytes,
        "wasm_mib": round(wasm_bytes / 1048576.0, 2),
        "wasm_mb": round(wasm_bytes / 1e6, 2),
        "total_functions": x2w_rep["total_functions"],
        "direct_functions": x2w_rep["total_ok"],
        "fallback_functions": total_fb,
        "fold": fold_summary,
        "cache": {
            "stage0_hit": stage0_hit,
            "stage1_x2w_hit": stage1_hit,
            "stage2_fb_obj_hit": fb_obj_hit,
            "stage2_fb_c_hit": fb_c_hit,
            "stage2_disp_hit": disp_hit,
            "stage3_host_hits": host_hits,
            "stage3_host_misses": host_misses,
            "stage3_compiled": len(compile_tasks) - ir_hits,
            "stage3_same_ir": ir_hits,
            "stage4_link_hit": link_hit,
            "stage4_link_reused": link_reused,
        },
        "timing_s": {
            "stage0_image_tables": round(t_img, 3),
            "stage1_x2w_rs_batch": round(t_x2w, 3),
            "stage2_fallback_lift": round(t_lift, 3),
            "stage3_emcc_compile": round(t_emcc, 3),
            "stage4_wasm_ld_link": round(t_link, 3),
            "stage5_wasm_opt": round(t_wo, 3),
            "total_s": round(total_s, 3),
            "total_cold_s": round(total_s, 3),
        },
        "jobs": jobs,
        "base": hex(base),
        "par": par,
    }
    atomic_write_text(out_dir / "build_summary.json", json.dumps(summary, indent=2) + "\n")
    mode_tag = "no-op" if link_hit else ("incremental" if (stage1_hit and fb_obj_hit) else "cold")
    print(
        f"DONE ({mode_tag}): {wasm_bytes} B ({wasm_bytes/1048576:.2f} MiB / {wasm_bytes/1e6:.2f} MB) "
        f"in {total_s:.2f}s (x2w={t_x2w:.2f}s, lift={t_lift:.2f}s, emcc={t_emcc:.2f}s, link={t_link:.2f}s)",
        flush=True,
    )
    return summary


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", type=Path, default=m2env.WORK / "x2w-rs")
    ap.add_argument("--cache-dir", type=Path, default=None, help="Content-addressed .o/x2w/fallback cache dir (default: <out-dir>/obj_cache)")
    ap.add_argument("--pe-dir", type=Path, default=m2env.PE_DIR)
    ap.add_argument("--tsv-dir", type=Path, default=target.CENSUS)
    ap.add_argument("--x2w-bin", type=str, default=None)
    ap.add_argument("--emcc", type=str, default=None)
    ap.add_argument("--jobs", "-j", type=int, default=os.cpu_count() or 10)
    ap.add_argument("--opt", default="-O2")
    ap.add_argument("--wasm-opt", action="store_true", help="Also run binaryen wasm-opt -O1 after link")
    ap.add_argument("--names", action="store_true", help="Keep the wasm name section (--profiling-funcs; no DWARF)")
    ap.add_argument("--split-loader", action="store_true",
                    help="link web/split_loader.js with --pre-js so the page can boot ?split= primaries")
    ap.add_argument("--force-link", action="store_true", help="Always relink even when mafia2.link.sha256 matches")
    ap.add_argument("--superopt", action="store_true", help="x2w_rs --superopt (DR1 passes)")
    ap.add_argument("--fast-nan", action="store_true", help="x2w_rs --fast-nan")
    ap.add_argument("--gil", action="store_true", help="disable -DRN_PAR parallel guest threads (build single-core GIL)")
    ap.add_argument("--fold", action="store_true",
                    help="x2w_rs fold: exact + parametric ICF and minimal LEB128 over the linked module")
    ap.add_argument("--branch-hints", action="store_true",
                    help="emit metadata.code.branch_hint custom section during fold (from x2w.bh)")
    ap.add_argument("--exclude", default="", help="Extra hex VAs to keep in C (comma-separated)")
    args = ap.parse_args()
    cc = args.emcc or shutil.which("emcc")
    if not cc:
        raise SystemExit("emcc not found")
    extra = [int(x.strip(), 16) for x in args.exclude.split(",") if x.strip()]
    build_rust_10img(
        out_dir=args.out_dir,
        pe_dir=args.pe_dir,
        tsv_dir=args.tsv_dir,
        x2w_bin=find_x2w_bin(args.x2w_bin),
        cc=cc,
        jobs=args.jobs,
        opt=args.opt,
        run_wasm_opt=args.wasm_opt,
        names=args.names,
        split_loader=args.split_loader,
        extra_c_only=extra,
        cache_dir=args.cache_dir,
        force_link=args.force_link,
        superopt=args.superopt,
        fast_nan=args.fast_nan,
        gil=args.gil,
        fold=args.fold,
        branch_hints=getattr(args, "branch_hints", False),
    )


if __name__ == "__main__":
    main()
