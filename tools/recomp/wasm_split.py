#!/usr/bin/env python3
"""Binaryen wasm-split driver for Mafia II WASM builds (primary + lazy deferred secondary + manifest).

Memory-mapped WASM name-section reader ensures all host/libc/pthread/Emscripten
runtime functions stay in the primary module while cold lifted guest functions (`f_*`, `icf_*`) move to
`mafia2.deferred.wasm` with zero feature cuts.
"""
from __future__ import annotations

import hashlib
import json
import mmap
import os
import re
import shutil
import subprocess
import tempfile
import time
from pathlib import Path

LIFTED_FUNC_RE = re.compile(r"^(?:f|icf)_[0-9a-fA-F]+$")


def find_wasm_split(cc: str = "emcc") -> Path | None:
    """Locate Binaryen's wasm-split across RN_WASM_SPLIT, RN_BINARYEN, PATH, Homebrew Emscripten, and emsdk."""
    candidates: list[Path] = []
    if os.environ.get("RN_WASM_SPLIT"):
        candidates.append(Path(os.environ["RN_WASM_SPLIT"]))
    if os.environ.get("RN_BINARYEN"):
        candidates.append(Path(os.environ["RN_BINARYEN"]) / "wasm-split")
    if which := shutil.which("wasm-split"):
        candidates.append(Path(which))
    if cc_path := shutil.which(cc):
        prefix = Path(cc_path).resolve().parent.parent
        candidates.extend([
            prefix / "libexec/binaryen/bin/wasm-split",  # Homebrew macOS
            prefix / "bin/wasm-split",                   # emsdk sibling
            prefix.parent / "bin/wasm-split",            # emsdk upstream/emscripten -> upstream/bin
        ])
    for cand in candidates:
        if cand.is_file():
            return cand
    return None


def read_uleb(buf, pos: int) -> tuple[int, int]:
    result = shift = 0
    while True:
        b = buf[pos]
        pos += 1
        result |= (b & 0x7F) << shift
        if b < 0x80:
            return result, pos
        shift += 7


def sections(data):
    """Yield (id, payload offset, length) without copying code or custom sections."""
    if data[:4] != b"\x00asm" or len(data) < 8:
        raise ValueError("not a wasm binary")
    pos = 8
    while pos < len(data):
        sid = data[pos]
        size, pos = read_uleb(data, pos + 1)
        if pos + size > len(data):
            raise ValueError("truncated wasm section")
        yield sid, pos, size
        pos += size


def function_names(data, start, size):
    """A custom section has one name. Its remaining payload can be arbitrary bytes."""
    end = start + size
    length, pos = read_uleb(data, start)
    if length != 4 or data[pos:pos + length] != b"name":
        return {}
    pos += length
    while pos < end:
        kind = data[pos]
        length, pos = read_uleb(data, pos + 1)
        limit = pos + length
        if limit > end:
            raise ValueError("truncated wasm name subsection")
        if kind == 1:
            count, pos = read_uleb(data, pos)
            names = {}
            for _ in range(count):
                index, pos = read_uleb(data, pos)
                n, pos = read_uleb(data, pos)
                if pos + n > limit:
                    raise ValueError("truncated function name")
                names[index] = data[pos:pos + n].decode("utf-8", "replace")
                pos += n
            return names
        pos = limit
    return {}


def indexed_names(path: Path) -> dict[int, str]:
    with path.open("rb") as fp, mmap.mmap(fp.fileno(), 0, access=mmap.ACCESS_READ) as data:
        for sid, offset, size in sections(data):
            if sid == 0 and (names := function_names(data, offset, size)):
                return names
    return {}


def read_wasm_function_names(wasm_path: Path) -> list[str]:
    return list(indexed_names(wasm_path).values())


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def split_wasm_module(
    wasm_in: Path,
    primary_out: Path,
    secondary_out: Path,
    manifest_out: Path,
    *,
    cc: str = "emcc",
    keep_funcs: list[str] | None = None,
    split_funcs: list[str] | None = None,
    profile: Path | None = None,
    keep_names: bool = False,
    import_namespace: str = "primary",
    export_prefix: str = "%",
    extra_meta: dict | None = None,
) -> dict:
    """Run Binaryen wasm-split and write primary, secondary, and split.json manifest."""
    ws = find_wasm_split(cc)
    if ws is None:
        raise RuntimeError("Binaryen wasm-split not found (set RN_WASM_SPLIT or RN_BINARYEN)")

    primary_out.parent.mkdir(parents=True, exist_ok=True)
    secondary_out.parent.mkdir(parents=True, exist_ok=True)
    manifest_out.parent.mkdir(parents=True, exist_ok=True)

    t0 = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="rn-wasm-split-") as td_s:
        td = Path(td_s)
        cmd: list[str] = [
            str(ws),
            str(wasm_in),
            "--split",
            f"--import-namespace={import_namespace}",
            f"--export-prefix={export_prefix}",
            "-o1", str(primary_out),
            "-o2", str(secondary_out),
        ]
        if keep_names:
            cmd.append("-g")
        if profile is not None:
            cmd.append(f"--profile={profile}")
        if keep_funcs is not None:
            kf = td / "keep.txt"
            kf.write_text("\n".join(keep_funcs) + ("\n" if keep_funcs else ""))
            cmd.append(f"--keep-funcs=@{kf}")
        if split_funcs is not None:
            sf = td / "split.txt"
            sf.write_text("\n".join(split_funcs) + ("\n" if split_funcs else ""))
            cmd.append(f"--split-funcs=@{sf}")
        subprocess.run(cmd, check=True)
    split_s = time.monotonic() - t0

    prim_bytes = primary_out.stat().st_size
    sec_bytes = secondary_out.stat().st_size
    manifest = {
        "version": 1,
        "primary": primary_out.name,
        "primaryBytes": prim_bytes,
        "primarySha256": sha256_file(primary_out),
        "secondary": secondary_out.name,
        "secondaryBytes": sec_bytes,
        "secondarySha256": sha256_file(secondary_out),
        "importNamespace": import_namespace,
        "exportPrefix": export_prefix,
        "splitSeconds": round(split_s, 3),
    }
    if extra_meta:
        manifest.update(extra_meta)
    tmp_manifest = manifest_out.with_suffix(".json.tmp")
    tmp_manifest.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    os.replace(tmp_manifest, manifest_out)
    return manifest


def instrument_wasm_module(
    wasm_in: Path,
    out_wasm: Path,
    *,
    cc: str = "emcc",
    keep_names: bool = True,
) -> dict:
    """Emit an instrumented .wasm whose __write_profile export produces a wasm-split binary profile."""
    ws = find_wasm_split(cc)
    if ws is None:
        raise RuntimeError("Binaryen wasm-split not found (set RN_WASM_SPLIT or RN_BINARYEN)")
    t0 = time.monotonic()
    cmd = [str(ws), str(wasm_in), "--instrument", "-o", str(out_wasm)]
    if keep_names:
        cmd.append("-g")
    subprocess.run(cmd, check=True)
    return {
        "instrumented": out_wasm.name,
        "bytes": out_wasm.stat().st_size,
        "seconds": round(time.monotonic() - t0, 3),
    }
