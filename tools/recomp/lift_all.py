#!/usr/bin/env python3
"""Parallel full-census Mafia II lifter for the target exe (tools/recomp/target.py, RN_TARGET).

Usage:
  python3 tools/recomp/lift_all.py [--jobs N] [--shards N]
  python3 tools/recomp/lift_all.py --only-va 0x18ba3fd[,0x...] [--full-shard]
  python3 tools/recomp/lift_all.py --only-shards 10[,0] [--jobs N]

Writes <gen>/shard_NNN.c, <gen>/dispatch_table.c and an exact run report. dispatch_table.c then lists only the exe:
run lift_dlls.py and lift_late.py after it, in that order, to merge the DLL and late entries back.
In surgical mode (--only-va / --only-shards), only the affected shard(s) are updated; dispatch_table.c and
lift_all_stats.json are left intact so DLL and late entries are never clobbered.
"""
from __future__ import annotations

import argparse
import bisect
import collections
import json
import multiprocessing as mp
import os
from pathlib import Path
import pickle
import re
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import lift
import target

ROOT = target.ROOT
EXE = target.EXE
CENSUS = target.EXE_CENSUS
OUT = target.GEN
STATS = target.CENSUS / "lift_all_stats.json"
MAX_BODY = 2 * 1024 * 1024    # Galaxy.dll: one 8 KB OpenSSL asm block (0x1141c580..) lifts to 1.5 MB per entry

FUNC_DEF_RE = re.compile(r"(?m)^(?:int\s+\w+\(Ctx\s*\*c\);\n)?void\s+f_([0-9a-f]+)\(Ctx\s*\*c\)\s*\{")
CALL_REF_RE = re.compile(r"\bf_([0-9a-f]+)\s*\(")
# Cross-shard ICF (finalize_icf_shards): a delta-folded group shares one icf_<canon>(Ctx *c, uint32_t _d) body.
ICF_DEF_RE = re.compile(r"(?m)^void\s+icf_([0-9a-f]+)\(Ctx\s*\*c,\s*uint32_t _d\)\s*\{")
ICF_REF_RE = re.compile(r"\bicf_([0-9a-f]+)\s*\(")

_LIFTER = None
_ALL_FUNCS = None
_ALL_FUNC_SET = None


def parse_va_list(raw_values: list[str] | None) -> list[int]:
    if not raw_values:
        return []
    out: list[int] = []
    for item in raw_values:
        for tok in item.split(","):
            tok = tok.strip().lower()
            if not tok:
                continue
            out.append(int(tok[2:] if tok.startswith("0x") else tok, 16))
    return out


def parse_shard_list(raw_values: list[str] | None, num_shards: int) -> list[int]:
    if not raw_values:
        return []
    out: list[int] = []
    for item in raw_values:
        for tok in item.split(","):
            tok = tok.strip()
            if not tok:
                continue
            m = re.fullmatch(r"(?:shard_)?(\d+)(?:\.c)?", tok)
            if not m:
                raise ValueError(f"invalid shard selector: {tok!r}")
            idx = int(m.group(1))
            if not (0 <= idx < num_shards):
                raise ValueError(f"shard index {idx} out of range 0..{num_shards - 1}")
            if idx not in out:
                out.append(idx)
    return out


def read_census(path=CENSUS):
    rows = []
    for line_no, line in enumerate(path.read_text().splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        fields = line.split("\t")
        try:
            addr = int(fields[0], 16)
            kind = fields[1].strip()
        except (ValueError, IndexError) as exc:
            raise ValueError(f"bad census row {line_no}: {line!r}") from exc
        rows.append((addr, kind))
    if len({a for a, _ in rows}) != len(rows):
        raise ValueError("duplicate addresses in census")
    return rows


def init_worker(census_map, image=EXE):
    global _LIFTER, _ALL_FUNCS, _ALL_FUNC_SET
    sys.path.insert(0, str(ROOT / "tools/recomp"))
    import lift
    _ALL_FUNCS = {a: k for a, k in census_map}
    _ALL_FUNC_SET = set(_ALL_FUNCS)
    _LIFTER = lift.Lifter(str(image), funcs=_ALL_FUNCS)


def _lift_one_addr(addr: int, lifter, all_func_set: set[int]):
    """Lift a single function with the standard oversize guard and error handling."""
    trap_hist = collections.Counter()
    oversized = None
    failed = None
    try:
        code = lifter.lift(addr, lifted=all_func_set)
        size = len(code.encode("utf-8"))
        for reason in lifter.info["traps"]:
            trap_hist[str(reason)] += 1
        if size > MAX_BODY:
            oversized = {"address": f"0x{addr:08x}", "c_bytes": size}
            code = (f"void f_{addr:x}(Ctx *c) {{\n"
                    f"  c->halt=1; c->ret=0; c->halt_at=0x{addr:x}u; c->why=\"lift body exceeds 2048 KiB guard\"; return;\n"
                    "}\n")
        return code, size, trap_hist, oversized, failed, 1
    except Exception as exc:
        failed = {"address": f"0x{addr:08x}", "error": f"{type(exc).__name__}: {exc}"}
        code = f"void f_{addr:x}(Ctx *c) {{ c->halt=1; c->ret=0; c->halt_at=0x{addr:x}u; c->why=\"lift failed\"; return; }}\n"
        trap_hist["lift failure"] += 1
        return code, 0, trap_hist, oversized, failed, 0


def _write_if_changed(path: Path, tmp: Path) -> bool:
    if path.exists() and path.stat().st_size == tmp.stat().st_size and path.read_bytes() == tmp.read_bytes():
        tmp.unlink()
        return False
    tmp.replace(path)
    return True


def lift_shard_raw(task, prefix="shard", raw_dir=None):
    """Lift one shard's functions and return metadata; when raw_dir is set, write pickled items for cross-shard ICF."""
    shard, addrs = task
    trap_hist = collections.Counter()
    sizes = []
    oversized = []
    failed = []
    lifted = 0
    start = time.perf_counter()
    items = []
    for addr in addrs:
        try:
            code = _LIFTER.lift(addr, lifted=_ALL_FUNC_SET)
            size = len(code.encode("utf-8"))
            sizes.append(size)
            for reason in _LIFTER.info["traps"]:
                trap_hist[str(reason)] += 1
            icf_sig = _LIFTER.info["icf"]
            if size > MAX_BODY:
                oversized.append({"address": f"0x{addr:08x}", "c_bytes": size})
                code = (f"void f_{addr:x}(Ctx *c) {{\n"
                        f"  c->halt=1; c->ret=0; c->halt_at=0x{addr:x}u; c->why=\"lift body exceeds 2048 KiB guard\"; return;\n"
                        "}\n")
                icf_sig = ("unique", f"{addr:x}")
            lifted += 1
        except Exception as exc:
            failed.append({"address": f"0x{addr:08x}", "error": f"{type(exc).__name__}: {exc}"})
            code = f"void f_{addr:x}(Ctx *c) {{ c->halt=1; c->ret=0; c->halt_at=0x{addr:x}u; c->why=\"lift failed\"; return; }}\n"
            icf_sig = ("unique", f"{addr:x}")
            trap_hist["lift failure"] += 1
        items.append((addr, icf_sig, code))
    if raw_dir is not None:
        (Path(raw_dir) / f"{prefix}_{shard:03d}.pkl").write_bytes(pickle.dumps(items, protocol=pickle.HIGHEST_PROTOCOL))
        items = None
    return {"shard": shard, "functions": len(addrs), "lifted": lifted,
            "elapsed_seconds": time.perf_counter() - start, "c_bytes_before_guards": sum(sizes),
            "max_function_c_bytes": max(sizes, default=0), "oversized": oversized,
            "known_measurements": {},
            "failures": failed, "trap_histogram": dict(trap_hist)}, items


def _write_text_if_changed(path, text_writer):
    tmp = path.with_suffix(".c.tmp")
    with tmp.open("w") as out:
        text_writer(out)
        out.flush()
        os.fsync(out.fileno())
    return _write_if_changed(path, tmp)


def _icf_bodies(path: Path) -> str:
    """The icf_ definitions of an existing shard. A surgical relift lifts without ICF, but other shards still call the
    delta-folded bodies defined here, so they are carried over (stale only if the lifter change touched that group)."""
    if not path.is_file():
        return ""
    text = path.read_text(encoding="utf-8")
    bounds = sorted([m.start() for m in FUNC_DEF_RE.finditer(text)] + [m.start() for m in ICF_DEF_RE.finditer(text)])
    out = []
    for m in ICF_DEF_RE.finditer(text):
        nxt = [b for b in bounds if b > m.start()]
        out.append(text[m.start():nxt[0] if nxt else len(text)])
    return "".join(out)


def _write_shard_header(out, body: str, addrs) -> None:
    out.write(lift.PROLOGUE)
    for target_fn in sorted(set(CALL_REF_RE.findall(body)) | {f"{a:x}" for a in addrs}):
        out.write(f"void f_{target_fn}(Ctx *c);\n")
    for target_icf in sorted(set(ICF_REF_RE.findall(body))):
        out.write(f"void icf_{target_icf}(Ctx *c, uint32_t _d);\n")


def finalize_icf_shards(shard_items, image, census_map, prefix="shard", out_dir=OUT):
    """Apply cross-shard Identical Code Folding (strict 0-byte alias + delta-parameterized) and write C shards."""
    groups = collections.defaultdict(list)
    for shard_id, items in shard_items:
        for addr, sig, _ in items:
            groups[sig].append(addr)

    alias_map = {}      # strict duplicate -> canonical addr
    delta_canon = {}    # canonical addr -> list of group addrs (for delta groups len > 1)
    delta_member = {}   # addr -> (canon, delta)
    for sig, grp in groups.items():
        if sig[0] == "unique" or len(grp) <= 1:
            continue
        grp.sort()
        canon = grp[0]
        if sig[0] == "strict":
            for dup in grp[1:]:
                alias_map[dup] = canon
        else:
            delta_canon[canon] = grp
            for dup in grp:
                delta_member[dup] = (canon, (dup - canon) & 0xffffffff)

    # Re-lift only delta canonicals with icf_delta=True
    delta_bodies = {}
    if delta_canon:
        lf = lift.Lifter(str(image), funcs={a: k for a, k in census_map})
        fset = {a for a, _ in census_map}
        for canon in sorted(delta_canon):
            delta_bodies[canon] = lf.lift(canon, lifted=fset, icf_delta=True)

    re_fcall = re.compile(r"\bf_([0-9a-f]+)\(c\);")
    re_fref = re.compile(r"\bf_([0-9a-f]+)\s*\(")
    re_icfref = re.compile(r"\bicf_([0-9a-f]+)\s*\(")

    def rewrite_aliases(code):
        if not alias_map:
            return code
        return re_fcall.sub(lambda m: f"f_{alias_map.get(int(m.group(1), 16), int(m.group(1), 16)):x}(c);", code)

    out_dir.mkdir(parents=True, exist_ok=True)
    for shard_id, items in shard_items:
        path = out_dir / f"{prefix}_{shard_id:03d}.c"
        chunks = []
        defined_f = set()
        for addr, sig, code in items:
            if addr in alias_map:
                continue
            if addr in delta_member:
                canon, d = delta_member[addr]
                defined_f.add(f"{addr:x}")
                chunks.append(f"void f_{addr:x}(Ctx *c) {{ icf_{canon:x}(c,0x{d:x}u); }}\n")
                if addr == canon:
                    chunks.append(rewrite_aliases(delta_bodies[canon]))
            else:
                defined_f.add(f"{addr:x}")
                chunks.append(rewrite_aliases(code))
        body_text = "".join(chunks)
        f_refs = set(re_fref.findall(body_text)) | defined_f
        icf_refs = set(re_icfref.findall(body_text))

        def write_shard(out):
            out.write(lift.PROLOGUE)
            for target_fn in sorted(f_refs):
                out.write(f"void f_{target_fn}(Ctx *c);\n")
            for target_icf in sorted(icf_refs):
                out.write(f"void icf_{target_icf}(Ctx *c, uint32_t _d);\n")
            out.write(body_text)

        _write_text_if_changed(path, write_shard)

    icf_file = out_dir / f"{prefix}_icf.json"
    icf_file.write_text(json.dumps({f"{k:x}": f"{v:x}" for k, v in sorted(alias_map.items())}, indent=2) + "\n")
    return {
        "strict_folded": len(alias_map),
        "delta_folded": sum(len(g) - 1 for g in delta_canon.values()),
        "delta_groups": len(delta_canon),
    }


def load_icf_aliases(out_dir=None):
    out_dir = OUT if out_dir is None else out_dir      # --out rebinds OUT after import
    merged = {}
    for p in sorted(out_dir.glob("*_icf.json")):
        for k, v in json.loads(p.read_text()).items():
            merged[int(k, 16)] = int(v, 16)
    return merged


def lift_shard(task, prefix="shard"):
    shard, addrs = task
    path = OUT / f"{prefix}_{shard:03d}.c"
    trap_hist = collections.Counter()
    sizes = []
    oversized = []
    failed = []
    known_measurements = {}
    lifted = 0
    start = time.perf_counter()
    tmp = path.with_suffix(".c.tmp")
    icf = _icf_bodies(path)
    refs = set(CALL_REF_RE.findall(icf))
    with tempfile.TemporaryFile(mode="w+t", encoding="utf-8") as body:
        for addr in addrs:
            code, size, th, ov, fl, ok = _lift_one_addr(addr, _LIFTER, _ALL_FUNC_SET)
            trap_hist.update(th)
            if ok:
                sizes.append(size)
                lifted += 1
                if ov:
                    oversized.append(ov)
                refs.update(CALL_REF_RE.findall(code))
            else:
                failed.append(fl)
            body.write(code)
        body.seek(0)
        with tmp.open("w") as out:
            out.write(lift.PROLOGUE)
            for target_fn in sorted(refs | {f"{a:x}" for a in addrs}):
                out.write(f"void f_{target_fn}(Ctx *c);\n")
            for target_icf in sorted(set(ICF_REF_RE.findall(icf))):
                out.write(f"void icf_{target_icf}(Ctx *c, uint32_t _d);\n")
            while chunk := body.read(1 << 20):
                out.write(chunk)
            out.write(icf)
            out.flush()
            os.fsync(out.fileno())
    # An unchanged file keeps its mtime, so dist_build.py recompiles only the parts a lifter change touched.
    changed = _write_if_changed(path, tmp)
    return {"shard": shard, "functions": len(addrs), "lifted": lifted, "changed": changed,
            "elapsed_seconds": time.perf_counter() - start, "c_bytes_before_guards": sum(sizes),
            "max_function_c_bytes": max(sizes, default=0), "oversized": oversized,
            "known_measurements": known_measurements,
            "failures": failed, "trap_histogram": dict(trap_hist)}


def _lift_subslice(addrs: list[int]):
    """Worker helper for parallel single-shard lifting."""
    parts: list[str] = []
    refs: set[str] = set()
    trap_hist = collections.Counter()
    sizes: list[int] = []
    oversized = []
    failed = []
    lifted = 0
    for addr in addrs:
        code, size, th, ov, fl, ok = _lift_one_addr(addr, _LIFTER, _ALL_FUNC_SET)
        trap_hist.update(th)
        if ok:
            sizes.append(size)
            lifted += 1
            if ov:
                oversized.append(ov)
            refs.update(CALL_REF_RE.findall(code))
        else:
            failed.append(fl)
        parts.append(code)
    return {
        "code": "".join(parts),
        "refs": refs,
        "trap_hist": dict(trap_hist),
        "sizes": sizes,
        "oversized": oversized,
        "failed": failed,
        "lifted": lifted,
    }


def lift_shard_parallel(shard: int, addrs: list[int], census_map, image: Path, jobs: int, prefix: str = "shard"):
    """Lift one shard across multiple worker processes, producing byte-for-byte identical output to lift_shard."""
    start = time.perf_counter()
    workers = max(1, min(jobs, max(1, len(addrs) // 64)))
    if workers <= 1:
        init_worker(census_map, image)
        return lift_shard((shard, addrs), prefix=prefix)

    # Contiguous slices keep function order identical to lift_shard.
    step = (len(addrs) + workers - 1) // workers
    slices = [addrs[i : i + step] for i in range(0, len(addrs), step)]
    ctx = mp.get_context("spawn")
    with ctx.Pool(len(slices), initializer=init_worker, initargs=(census_map, image)) as pool:
        sub_reports = pool.map(_lift_subslice, slices)

    path = OUT / f"{prefix}_{shard:03d}.c"
    tmp = path.with_suffix(".c.tmp")
    icf = _icf_bodies(path)
    refs: set[str] = set(CALL_REF_RE.findall(icf))
    trap_hist = collections.Counter()
    sizes: list[int] = []
    oversized = []
    failed = []
    lifted = 0
    for sub in sub_reports:
        refs.update(sub["refs"])
        trap_hist.update(sub["trap_hist"])
        sizes.extend(sub["sizes"])
        oversized.extend(sub["oversized"])
        failed.extend(sub["failed"])
        lifted += sub["lifted"]

    with tmp.open("w") as out:
        out.write(lift.PROLOGUE)
        for target_fn in sorted(refs | {f"{a:x}" for a in addrs}):
            out.write(f"void f_{target_fn}(Ctx *c);\n")
        for target_icf in sorted(set(ICF_REF_RE.findall(icf))):
            out.write(f"void icf_{target_icf}(Ctx *c, uint32_t _d);\n")
        for sub in sub_reports:
            out.write(sub["code"])
        out.write(icf)
        out.flush()
        os.fsync(out.fileno())
    changed = _write_if_changed(path, tmp)
    return {"shard": shard, "functions": len(addrs), "lifted": lifted, "changed": changed,
            "elapsed_seconds": time.perf_counter() - start, "c_bytes_before_guards": sum(sizes),
            "max_function_c_bytes": max(sizes, default=0), "oversized": oversized,
            "known_measurements": {},
            "failures": failed, "trap_histogram": dict(trap_hist)}


def resolve_vas_in_rows(
    vas: list[int],
    rows: list[tuple[int, str]],
    num_shards: int,
    lifter,
    prefix: str,
) -> dict[int, set[int]]:
    """Map requested VAs (function entries or mid-function addresses) to {shard_idx: {entry_va, ...}}."""
    addr_to_idx = {a: idx for idx, (a, _) in enumerate(rows)}
    sorted_addrs = sorted(addr_to_idx)
    shard_to_entries: dict[int, set[int]] = collections.defaultdict(set)

    for va in vas:
        if va in addr_to_idx:
            shard_to_entries[addr_to_idx[va] % num_shards].add(va)
            continue
        # Mid-function VA (e.g. patches.MID_HOOKS[0x18ba3fd]): locate enclosing entry via sorted census.
        pos = bisect.bisect_right(sorted_addrs, va) - 1
        found_entries: list[int] = []
        if pos >= 0:
            cand = sorted_addrs[pos]
            body, _, bad = lifter.body(cand)
            if va in body or va in bad:
                found_entries.append(cand)
        if not found_entries:
            # Fallback for non-contiguous blocks / shared tails: scan existing shard files for label L<va>:;.
            needle = f"\nL{va:x}:;".encode("ascii")
            for shard_idx in range(num_shards):
                p = OUT / f"{prefix}_{shard_idx:03d}.c"
                if not p.is_file():
                    continue
                raw = p.read_bytes()
                off = raw.find(needle)
                while off != -1:
                    fn_off = raw.rfind(b"\nvoid f_", 0, off)
                    if fn_off != -1:
                        m = re.match(rb"\nvoid f_([0-9a-f]+)\(Ctx \*c\)", raw[fn_off : fn_off + 64])
                        if m:
                            found_entries.append(int(m.group(1), 16))
                    off = raw.find(needle, off + len(needle))
        if not found_entries:
            raise ValueError(f"VA 0x{va:x} not found in {prefix} census or lifted shards")
        for entry in found_entries:
            if entry not in addr_to_idx:
                raise ValueError(f"enclosing entry 0x{entry:x} for VA 0x{va:x} missing from census")
            shard_to_entries[addr_to_idx[entry] % num_shards].add(entry)
    return dict(shard_to_entries)


def splice_functions_in_shard(
    shard: int,
    shard_addrs: list[int],
    target_entries: set[int],
    lifter,
    all_func_set: set[int],
    prefix: str = "shard",
):
    """Surgically re-lift ONLY target_entries and splice them into an existing shard C file.

    Preserves every untouched function byte-for-byte and rebuilds the declaration header so the
    resulting file is byte-for-byte identical to a full relift of the shard.
    """
    start = time.perf_counter()
    path = OUT / f"{prefix}_{shard:03d}.c"
    text = path.read_text(encoding="utf-8")
    matches = list(FUNC_DEF_RE.finditer(text))
    if not matches:
        raise ValueError(f"{path}: no function definitions found; run full shard lift instead")

    # icf_ bodies bound the f_ slices but are kept as they are: other shards call them.
    bounds = sorted([m.start() for m in matches] + [m.start() for m in ICF_DEF_RE.finditer(text)])
    body_start = bounds[0]
    slices: dict[int, tuple[int, int]] = {}
    for m in matches:
        va = int(m.group(1), 16)
        end = next((b for b in bounds if b > m.start()), len(text))
        slices[va] = (m.start(), end)

    missing = target_entries - slices.keys()
    if missing:
        raise ValueError(f"{path}: target entry(ies) missing from existing shard (ICF-folded into another entry? "
                         f"run a full lift): {[hex(x) for x in sorted(missing)]}")

    trap_hist = collections.Counter()
    sizes: list[int] = []
    oversized = []
    failed = []
    lifted = 0
    replacements: list[tuple[int, int, str]] = []
    for entry in sorted(target_entries):
        code, size, th, ov, fl, ok = _lift_one_addr(entry, lifter, all_func_set)
        trap_hist.update(th)
        if ok:
            sizes.append(size)
            lifted += 1
            if ov:
                oversized.append(ov)
        else:
            failed.append(fl)
        s0, s1 = slices[entry]
        replacements.append((s0, s1, code))

    replacements.sort(key=lambda r: r[0])
    pieces: list[str] = []
    cursor = body_start
    for s0, s1, code in replacements:
        pieces.append(text[cursor:s0])
        pieces.append(code)
        cursor = s1
    pieces.append(text[cursor:])
    new_body = "".join(pieces)

    # Folded duplicates are absent from the shard: declare what the body defines and calls, not all shard_addrs.
    tmp = path.with_suffix(".c.tmp")
    with tmp.open("w", encoding="utf-8") as out:
        _write_shard_header(out, new_body, [int(m.group(1), 16) for m in FUNC_DEF_RE.finditer(new_body)])
        out.write(new_body)
        out.flush()
        os.fsync(out.fileno())
    changed = _write_if_changed(path, tmp)
    return {
        "shard": shard,
        "mode": "splice",
        "path": str(path),
        "functions": len(target_entries),
        "entries": [f"0x{e:x}" for e in sorted(target_entries)],
        "lifted": lifted,
        "changed": changed,
        "elapsed_seconds": time.perf_counter() - start,
        "c_bytes_before_guards": sum(sizes),
        "max_function_c_bytes": max(sizes, default=0),
        "oversized": oversized,
        "failures": failed,
        "trap_histogram": dict(trap_hist),
    }


def write_dispatch(all_addrs, alias_map=None):
    # Full declarations make cross-shard direct calls compile without relying on implicit declarations.
    if alias_map is None:
        alias_map = load_icf_aliases()
    dispatch = OUT / "dispatch_table.c"
    tmp = dispatch.with_suffix(".c.tmp")
    with tmp.open("w") as f:
        f.write('#include "rt.h"\n')
        for target_fn in sorted({alias_map.get(a, a) for a in all_addrs}):
            f.write(f"void f_{target_fn:x}(Ctx *c);\n")
        f.write(f"const uint32_t rn_fn_count = {len(all_addrs)};\n")
        f.write("const uint32_t rn_fn_addr[] = {\n")
        for a in all_addrs:
            f.write(f"  0x{a:08x}u,\n")
        f.write("};\nvoid (*const rn_fn_ptr[])(Ctx *) = {\n")
        for a in all_addrs:
            f.write(f"  f_{alias_map.get(a, a):x},\n")
        f.write("};\n")
        f.flush()
        os.fsync(f.fileno())
    if dispatch.exists() and dispatch.read_bytes() == tmp.read_bytes():
        tmp.unlink()
    else:
        tmp.replace(dispatch)
    return dispatch


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    ap.add_argument("--shards", type=int, default=32)
    ap.add_argument("--only-va", action="append", help="Relift only the function/shard containing these hex VA(s) (comma-separated or repeatable)")
    ap.add_argument("--only-shards", action="append", help="Relift only these shard index(es) (e.g. 10 or 0,10 or shard_010)")
    ap.add_argument("--full-shard", action="store_true", help="With --only-va, relift the entire containing shard instead of splicing in-place")
    ap.add_argument("--out", type=Path, help="write shards here instead of <gen> (A/B codegen experiments)")
    args = ap.parse_args()
    global OUT
    if args.out:
        OUT = args.out
    if args.jobs < 1 or args.shards < 1:
        ap.error("--jobs and --shards must be positive")
    rows = read_census()
    census_map = [(a, k) for a, k in rows]
    # Stable, address ordered, near-equal partitions make compile costs reproducible.
    shards = [rows[i::args.shards] for i in range(args.shards)]
    OUT.mkdir(parents=True, exist_ok=True)

    only_vas = parse_va_list(args.only_va)
    only_shards = parse_shard_list(args.only_shards, args.shards)

    if only_vas or only_shards:
        started = time.perf_counter()
        exe_ranges = target.exec_ranges(EXE)
        exe_vas = [va for va in only_vas if any(lo <= va < hi for lo, hi in exe_ranges)]
        dll_vas = [va for va in only_vas if va not in exe_vas]

        reports = []
        if exe_vas or only_shards:
            shard_entries: dict[int, set[int]] = {}
            if exe_vas:
                init_worker(census_map, EXE)
                shard_entries = resolve_vas_in_rows(exe_vas, rows, args.shards, _LIFTER, "shard")

            full_shards = set(only_shards)
            splice_shards: dict[int, set[int]] = {}
            for s, entries in shard_entries.items():
                shard_path = OUT / f"shard_{s:03d}.c"
                if s in full_shards or args.full_shard or not shard_path.is_file():
                    full_shards.add(s)
                else:
                    splice_shards[s] = entries

            for s in sorted(splice_shards):
                shard_addrs = [a for a, _ in shards[s]]
                reports.append(splice_functions_in_shard(s, shard_addrs, splice_shards[s], _LIFTER, _ALL_FUNC_SET, "shard"))

            if full_shards:
                sorted_full = sorted(full_shards)
                if len(sorted_full) == 1 and args.jobs > 1:
                    s = sorted_full[0]
                    reports.append(lift_shard_parallel(s, [a for a, _ in shards[s]], census_map, EXE, args.jobs, "shard"))
                else:
                    ctx = mp.get_context("spawn")
                    with ctx.Pool(min(args.jobs, len(sorted_full)), initializer=init_worker, initargs=(census_map,)) as pool:
                        reports.extend(pool.map(lift_shard, [(s, [a for a, _ in shards[s]]) for s in sorted_full]))

        dll_reports = []
        if dll_vas:
            import lift_dlls
            dll_reports = lift_dlls.relift_vas(dll_vas, jobs=args.jobs, full_shard=args.full_shard)

        elapsed = time.perf_counter() - started
        all_reports = reports + dll_reports
        failed = sum(len(r["failures"]) for r in all_reports)
        print(json.dumps({
            "mode": "surgical",
            "elapsed_seconds": round(elapsed, 4),
            "exe_reports": reports,
            "dll_reports": dll_reports,
            "failed_functions": failed,
        }, indent=2))
        return 2 if failed else 0

    started = time.perf_counter()
    ctx = mp.get_context("spawn")
    with tempfile.TemporaryDirectory(prefix="icf-raw-", dir=OUT) as raw_dir:
        raw_path = Path(raw_dir)
        with ctx.Pool(min(args.jobs, args.shards), initializer=init_worker, initargs=(census_map,)) as pool:
            results = pool.starmap(
                lift_shard_raw,
                [((shard, [a for a, _ in part]), "shard", str(raw_path)) for shard, part in enumerate(shards)],
            )
        reports = [r for r, _ in results]
        shard_items = [(s, pickle.loads((raw_path / f"shard_{s:03d}.pkl").read_bytes())) for s in range(args.shards)]
        icf_stats = finalize_icf_shards(shard_items, EXE, census_map, prefix="shard", out_dir=OUT)
    elapsed = time.perf_counter() - started

    dispatch = write_dispatch(sorted(a for a, _ in rows))

    histogram = collections.Counter()
    for report in reports:
        histogram.update(report["trap_histogram"])
    total_bytes = sum(r["c_bytes_before_guards"] for r in reports)
    stats = {
        "schema": 1, "binary": str(EXE), "census": str(CENSUS),
        "census_functions": len(rows), "lifted_functions": sum(r["lifted"] for r in reports),
        "failed_functions": sum(len(r["failures"]) for r in reports),
        "jobs": min(args.jobs, args.shards), "shards": args.shards,
        "max_body_c_bytes": MAX_BODY, "elapsed_seconds": elapsed,
        "functions_per_second": len(rows) / elapsed if elapsed else None,
        "c_bytes_before_oversize_guards": total_bytes,
        "icf": icf_stats,
        "oversized_functions": [x for r in reports for x in r["oversized"]],
        "known_function_measurements": {k: v for r in reports for k, v in r["known_measurements"].items()},
        "trap_events": sum(histogram.values()),
        "trap_histogram": dict(sorted(histogram.items())),
        "shard_reports": reports,
        "outputs": [str(OUT / f"shard_{i:03d}.c") for i in range(args.shards)] + [str(dispatch)],
    }
    STATS.write_text(json.dumps(stats, indent=2, sort_keys=True) + "\n")
    print(json.dumps({"census_functions": stats["census_functions"], "lifted_functions": stats["lifted_functions"],
                      "failed_functions": stats["failed_functions"], "jobs": stats["jobs"], "shards": stats["shards"],
                      "elapsed_seconds": stats["elapsed_seconds"], "functions_per_second": stats["functions_per_second"],
                      "icf": icf_stats,
                      "oversized_functions": len(stats["oversized_functions"]), "trap_events": stats["trap_events"],
                      "trap_reasons": len(stats["trap_histogram"])}, indent=2))
    if stats["failed_functions"]:
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
