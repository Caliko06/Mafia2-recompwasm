"""Compile complete lifted translation units in memory-bounded batches with a content-addressed .o cache."""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import threading
import time

DEFINITION = re.compile(rb'\nvoid f_([0-9a-fA-F]+)\(Ctx \*c\) \{')
INCLUDE_RE = re.compile(rb'^[ \t]*#[ \t]*include[ \t]*"([^"]+)"', re.M)

# Backwards-compatible default flags snapshot (also computed dynamically in lifted_flags()).
BASE_LIFTED_FLAGS = ['-pthread', '-msimd128', '-w', '-Ihost', '-DRN_LIFTED', '-fno-strict-aliasing']
# Only definitions start a chunk. A shard preamble also declares every f_/icf_ it references (`void f_x(Ctx *c);`);
# matching declarations would split the file before its declarations and every later chunk would call undeclared
# functions (38b2307). icf_ bodies (lift_all.finalize_icf_shards) take (Ctx *c, uint32_t _d).
CHUNK_SPLIT = re.compile(rb'\nvoid (?:f|icf)_[0-9a-fA-F]+\(Ctx \*c[^)]*\) \{')


def lifted_flags(env: dict[str, str] | None = None) -> list[str]:
    e = os.environ if env is None else env
    flags = list(BASE_LIFTED_FLAGS)
    if e.get('RN_PAR', '1') != '0':
        flags.append('-DRN_PAR')
    # RN_FAULT_TRAP=1: a guest memory fault traps instead of halting with its address (host/rt.h). Measured on shard_016 +
    # PhysXCore_003: wasm code -34%, gzip -40%, Chrome eager Liftoff -37% (census/wasm-budget.md). Debug builds keep the halt.
    if e.get('RN_FAULT_TRAP') == '1':
        flags.append('-DRN_FAULT_TRAP')
    # RN_GUARD=1: guest memory at a constant wasm base, V8's guard region does the bounds checks (host/rt.h RN_GUARD).
    if e.get('RN_GUARD') == '1':
        flags.append('-DRN_GUARD')
    # RN_TAILCALL=1: lift.py emits __attribute__((musttail)) tail calls; the backend needs the feature switched on.
    if e.get('RN_TAILCALL') == '1':
        flags.append('-mtail-call')
    return flags


# Kept for external callers that import FLAGS directly.
FLAGS = lifted_flags()


def compiler_signature(cc: str) -> bytes:
    """Return a stable signature for the compiler binary (independent of the cc invocation path)."""
    return subprocess.check_output([cc, '--version'])


def collect_host_headers(host_dir: Path, source_bytes: bytes, *, head_limit: int | None = None) -> list[Path]:
    """Return sorted transitive host/*.h files included by source_bytes via #include \"...\"."""
    found: set[Path] = set()
    stack: list[bytes] = [source_bytes[:head_limit] if head_limit else source_bytes]
    while stack:
        text = stack.pop()
        for raw_name in INCLUDE_RE.findall(text):
            name = raw_name.decode('utf-8', errors='replace')
            h = (host_dir / name).resolve()
            if h.is_file() and h not in found:
                found.add(h)
                stack.append(h.read_bytes())
    return sorted(found)


def header_digest(host_dir: Path, headers: list[Path]) -> bytes:
    """Hash a sorted list of host header paths and their contents."""
    h = hashlib.sha256()
    root = host_dir.resolve()
    for p in headers:
        try:
            rel = p.relative_to(root).as_posix()
        except ValueError:
            rel = p.name
        h.update(rel.encode('utf-8'))
        h.update(b'\0')
        h.update(p.read_bytes())
        h.update(b'\0')
    return h.digest()


def default_cache_dir(out_dir: Path) -> Path:
    env_cache = os.environ.get('RN_OBJ_CACHE')
    if env_cache:
        return Path(env_cache).expanduser()
    # Default: <build>/obj_cache (sibling of wasm/ when out_dir is <build>/wasm/obj).
    if out_dir.name == 'obj' and out_dir.parent.name == 'wasm':
        return out_dir.parent.parent / 'obj_cache'
    return out_dir.parent / 'obj_cache'


class ObjCache:
    """Content-addressed .o cache safe for concurrent threads, processes, and shared across worktrees."""

    def __init__(self, root: Path):
        self.root = Path(root)
        self.root.mkdir(parents=True, exist_ok=True)
        self._buckets_created: set[str] = set()
        self._lock = threading.Lock()

    def path_for(self, key: str) -> Path:
        return self.root / key[:2] / f'{key}.o'

    def _ensure_bucket(self, key: str) -> Path:
        bucket = key[:2]
        if bucket not in self._buckets_created:
            with self._lock:
                if bucket not in self._buckets_created:
                    (self.root / bucket).mkdir(parents=True, exist_ok=True)
                    self._buckets_created.add(bucket)
        return self.root / bucket

    def get(self, key: str) -> Path | None:
        p = self.path_for(key)
        try:
            st = p.stat()
            if st.st_size > 0:
                return p
        except FileNotFoundError:
            pass
        return None

    def put_file(self, key: str, src_tmp: Path) -> Path:
        """Atomically move src_tmp into the cache under key."""
        bucket = self._ensure_bucket(key)
        dst = bucket / f'{key}.o'
        try:
            os.replace(src_tmp, dst)
        except OSError:
            # Cross-device rename fallback: copy to bucket temp then atomic replace.
            tmp = bucket / f'{key}.{os.getpid()}.{threading.get_ident()}.tmp'
            shutil.copyfile(src_tmp, tmp)
            os.replace(tmp, dst)
            try:
                src_tmp.unlink()
            except FileNotFoundError:
                pass
        return dst

    def put_bytes(self, key: str, data: bytes) -> Path:
        bucket = self._ensure_bucket(key)
        dst = bucket / f'{key}.o'
        if dst.exists():
            try:
                if dst.stat().st_size == len(data):
                    return dst
            except FileNotFoundError:
                pass
        tmp = bucket / f'{key}.{os.getpid()}.{threading.get_ident()}.tmp'
        tmp.write_bytes(data)
        os.replace(tmp, dst)
        return dst

    def materialize(self, cached: Path, dest: Path) -> Path:
        """Expose cached .o at dest via zero-copy hardlink (fallback to copy if cross-device)."""
        try:
            c_st = cached.stat()
            d_st = dest.stat()
            if c_st.st_ino == d_st.st_ino and c_st.st_dev == d_st.st_dev:
                return dest
        except FileNotFoundError:
            pass
        dest.parent.mkdir(parents=True, exist_ok=True)
        tmp = dest.parent / f'.{dest.name}.{os.getpid()}.{threading.get_ident()}.tmp'
        try:
            os.link(cached, tmp)
            os.replace(tmp, dest)
        except OSError:
            try:
                tmp.unlink()
            except FileNotFoundError:
                pass
            shutil.copyfile(cached, tmp)
            os.replace(tmp, dest)
        return dest


def _fn_compile_weight(size: int) -> int:
    """Superlinear compile-cost proxy so large PhysX functions don't pile into one straggler chunk."""
    if size <= 100_000:
        return size
    return size + (size * size) // 150_000


def split_shard_chunks(
    path: Path,
    base_sig_bytes: bytes,
    max_chunk_weight: int = 2_000_000,
) -> tuple[list[int], list[dict]]:
    """Split one lifted shard into memory-bounded chunks and compute each chunk's content-addressed key."""
    data = path.read_bytes()
    defs = [int(m.group(1), 16) for m in DEFINITION.finditer(data)]
    starts = [m.start() + 1 for m in CHUNK_SPLIT.finditer(data)]
    if not starts:
        return [], []
    header = data[:starts[0]]
    header_hash = hashlib.sha256(header).hexdigest()

    base = hashlib.sha256()
    base.update(base_sig_bytes)
    base.update(header)

    chunks: list[dict] = []
    chunk_start = starts[0]
    chunk_weight = 0
    max_fn = 0
    part = 0
    total = len(data)

    for idx, fn_start in enumerate(starts):
        fn_end = starts[idx + 1] if idx + 1 < len(starts) else total
        fn_size = fn_end - fn_start
        fn_w = _fn_compile_weight(fn_size)
        # Flush the current chunk before appending a huge function that would push weight far over budget.
        if chunk_weight > 0 and chunk_weight + fn_w > max_chunk_weight and chunk_weight >= 250_000:
            body = data[chunk_start:fn_start]
            h = base.copy()
            h.update(body)
            chunks.append({
                'name': f'{path.stem}_{part:03d}',
                'key': h.hexdigest(),
                'header_hash': header_hash,
                'header': header,
                'body': body,
                'bytes': len(body),
                'max_fn': max_fn,
                'weight': chunk_weight,
            })
            chunk_start = fn_start
            chunk_weight = 0
            max_fn = 0
            part += 1

        chunk_weight += fn_w
        if fn_size > max_fn:
            max_fn = fn_size

        is_last = idx + 1 == len(starts)
        if is_last or chunk_weight >= max_chunk_weight:
            body = data[chunk_start:fn_end]
            h = base.copy()
            h.update(body)
            chunks.append({
                'name': f'{path.stem}_{part:03d}',
                'key': h.hexdigest(),
                'header_hash': header_hash,
                'header': header,
                'body': body,
                'bytes': len(body),
                'max_fn': max_fn,
                'weight': chunk_weight,
            })
            chunk_start = fn_end
            chunk_weight = 0
            max_fn = 0
            part += 1

    return defs, chunks


def prepare_lifted_chunks(
    sources: list[Path],
    cc: str,
    opt: str,
    *,
    host_dir: Path = Path('host'),
    jobs: int = 6,
    flags_override: list[str] | None = None,
    cc_sig: bytes | None = None,
) -> tuple[list[int], list[dict], list[str], bytes]:
    """Split and content-hash all lifted shards in parallel.

    Returns (definitions, chunks, compile_flags_without_cc, base_signature_digest).
    """
    flags = [opt, *(lifted_flags() if flags_override is None else flags_override)]
    sig_cc = compiler_signature(cc) if cc_sig is None else cc_sig
    # Collect all transitive headers from rt.h (what every lifted shard includes).
    rt_headers = collect_host_headers(host_dir, b'#include "rt.h"\n')
    sig = hashlib.sha256()
    sig.update(b'lifted-v2\0')
    sig.update(repr(flags).encode('utf-8'))
    sig.update(b'\0')
    sig.update(sig_cc)
    sig.update(b'\0')
    sig.update(header_digest(host_dir, rt_headers))
    base_sig = sig.digest()

    scan_workers = max(1, min(jobs, len(sources), 8))
    all_defs: list[int] = []
    all_chunks: list[dict] = []
    if scan_workers == 1 or len(sources) <= 1:
        results = [split_shard_chunks(p, base_sig) for p in sources]
    else:
        with concurrent.futures.ThreadPoolExecutor(scan_workers) as pool:
            results = list(pool.map(lambda p: split_shard_chunks(p, base_sig), sources))
    for defs, chunks in results:
        all_defs.extend(defs)
        all_chunks.extend(chunks)
    return all_defs, all_chunks, flags, base_sig


def compile_chunk_list(
    chunks: list[dict],
    out: Path,
    jobs: int,
    cc: str,
    flags_no_cc: list[str],
    cache: ObjCache,
    *,
    materialize_to_out: bool = True,
    verbose: bool = True,
) -> tuple[dict[str, Path], dict[str, float | int]]:
    """Compile only cache-missing chunks locally in LPT (hardest-first) order.

    Returns ({chunk_name: obj_path}, stats).
    """
    out.mkdir(parents=True, exist_ok=True)
    t_lookup = time.monotonic()
    resolved: dict[str, Path] = {}
    misses: list[dict] = []
    for ch in chunks:
        cached = cache.get(ch['key'])
        if cached is not None:
            resolved[ch['name']] = cache.materialize(cached, out / (ch['name'] + '.o')) if materialize_to_out else cached
        else:
            misses.append(ch)
    lookup_s = time.monotonic() - t_lookup

    # Schedule hardest chunks first (largest individual function / highest compile weight) to eliminate tail stragglers.
    misses.sort(key=lambda c: (c['max_fn'], c['weight'], c['bytes']), reverse=True)

    full_cmd = [cc, *flags_no_cc, '-c', '-x', 'c', '-', '-o']
    t_comp = time.monotonic()

    def _compile_one(ch: dict) -> tuple[str, Path]:
        # Re-check cache in case duplicate identical chunks exist in the same run.
        cached = cache.get(ch['key'])
        if cached is None:
            t0 = time.monotonic()
            tmp = out / f".{ch['name']}.{os.getpid()}.{threading.get_ident()}.tmp.o"
            subprocess.run([*full_cmd, str(tmp)], input=ch['header'] + ch['body'], check=True)
            cached = cache.put_file(ch['key'], tmp)
            if verbose:
                print(f"{ch['name']} {time.monotonic()-t0:.2f}s {cached.stat().st_size} B", flush=True)
        dst = cache.materialize(cached, out / (ch['name'] + '.o')) if materialize_to_out else cached
        return ch['name'], dst

    if misses:
        with concurrent.futures.ThreadPoolExecutor(max(1, min(jobs, len(misses)))) as pool:
            for name, obj_path in pool.map(_compile_one, misses):
                resolved[name] = obj_path
    comp_s = time.monotonic() - t_comp

    stats = {
        'total': len(chunks),
        'hits': len(chunks) - len(misses),
        'misses': len(misses),
        'lookup_s': lookup_s,
        'compile_s': comp_s,
    }
    return resolved, stats


def compile_cached_sources(
    sources: list[Path],
    out: Path,
    jobs: int,
    cc: str,
    flags_no_cc: list[str],
    cache: ObjCache,
    *,
    host_dir: Path = Path('host'),
    cc_sig: bytes | None = None,
    materialize_to_out: bool = True,
) -> tuple[list[Path], dict[str, int | float]]:
    """Compile regular C files (host/*.c, dispatch_table.c, image_tables.c) through the content-addressed ObjCache."""
    out.mkdir(parents=True, exist_ok=True)
    sig_cc = compiler_signature(cc) if cc_sig is None else cc_sig
    base = hashlib.sha256()
    base.update(b'cfile-v2\0')
    base.update(repr(flags_no_cc).encode('utf-8'))
    base.update(b'\0')
    base.update(sig_cc)
    base.update(b'\0')
    base_digest = base.digest()

    header_cache: dict[tuple[Path, ...], bytes] = {}
    items: list[tuple[Path, str]] = []
    t0 = time.monotonic()
    for src in sources:
        data = src.read_bytes()
        head_limit = 8192 if len(data) > 1_000_000 else None
        headers = tuple(collect_host_headers(host_dir, data, head_limit=head_limit))
        hd = header_cache.get(headers)
        if hd is None:
            hd = header_digest(host_dir, list(headers))
            header_cache[headers] = hd
        h = hashlib.sha256()
        h.update(base_digest)
        h.update(hd)
        h.update(data)
        items.append((src, h.hexdigest()))

    resolved: list[Path | None] = [None] * len(items)
    misses: list[tuple[int, Path, str]] = []
    for idx, (src, key) in enumerate(items):
        cached = cache.get(key)
        if cached is not None:
            resolved[idx] = cache.materialize(cached, out / (src.stem + '.o')) if materialize_to_out else cached
        else:
            misses.append((idx, src, key))
    lookup_s = time.monotonic() - t0

    # Biggest first (e.g. 10 MB dispatch_table.c starts immediately).
    misses.sort(key=lambda x: x[1].stat().st_size, reverse=True)
    t_comp = time.monotonic()

    def _compile(item: tuple[int, Path, str]) -> tuple[int, Path]:
        idx, src, key = item
        tmp = out / f".{src.stem}.{os.getpid()}.{threading.get_ident()}.tmp.o"
        subprocess.run([cc, *flags_no_cc, '-c', str(src), '-o', str(tmp)], check=True)
        cached = cache.put_file(key, tmp)
        dst = cache.materialize(cached, out / (src.stem + '.o')) if materialize_to_out else cached
        return idx, dst

    if misses:
        with concurrent.futures.ThreadPoolExecutor(max(1, min(jobs, len(misses)))) as pool:
            for idx, obj_path in pool.map(_compile, misses):
                resolved[idx] = obj_path
    comp_s = time.monotonic() - t_comp

    stats = {
        'total': len(items),
        'hits': len(items) - len(misses),
        'misses': len(misses),
        'lookup_s': lookup_s,
        'compile_s': comp_s,
    }
    return [p for p in resolved if p is not None], stats


def compile_shards(
    sources: list[Path],
    out: Path,
    jobs: int,
    cc: str,
    opt: str,
    *,
    cache_dir: Path | None = None,
    host_dir: Path = Path('host'),
    return_stats: bool = False,
):
    """Compile lifted shards into out/ using the content-addressed ObjCache."""
    cache = ObjCache(default_cache_dir(out) if cache_dir is None else cache_dir)
    _, chunks, flags_no_cc, _ = prepare_lifted_chunks(sources, cc, opt, host_dir=host_dir, jobs=jobs)
    resolved, stats = compile_chunk_list(chunks, out, jobs, cc, flags_no_cc, cache)
    objects = [resolved[ch['name']] for ch in chunks]
    if return_stats:
        return objects, stats
    return objects


def compile_batch_dir(batch_dir: Path, out_dir: Path, jobs: int, cc: str, opt: str, cache_dir: Path) -> None:
    """Remote worker entrypoint: compile deduplicated headers/ + chunks/ described in manifest.tsv.

    Each manifest line is: <key>\t<header_hash>\t<max_fn>\t<body_bytes>\t<chunk_name>
    Outputs <out_dir>/<key>.o for every entry (hitting remote cache_dir whenever possible).
    """
    out_dir.mkdir(parents=True, exist_ok=True)
    cache = ObjCache(cache_dir)
    flags_no_cc = [opt, *lifted_flags()]
    sig_cc = compiler_signature(cc)
    rt_headers = collect_host_headers(Path('host'), b'#include "rt.h"\n')
    remote_sig = hashlib.sha256(
        b'remote-batch-v2\0' + repr(flags_no_cc).encode('utf-8') + b'\0' + sig_cc + b'\0'
        + header_digest(Path('host'), rt_headers)
    ).hexdigest()

    headers_cache: dict[str, bytes] = {}
    entries: list[tuple[str, str, int, int, str]] = []
    for line in (batch_dir / 'manifest.tsv').read_text().splitlines():
        if not line.strip():
            continue
        key, hhash, max_fn_s, body_sz_s, name = line.split('\t')
        entries.append((key, hhash, int(max_fn_s), int(body_sz_s), name))
        if hhash not in headers_cache:
            headers_cache[hhash] = (batch_dir / 'headers' / f'{hhash}.h').read_bytes()

    # Hardest first on the remote worker too.
    entries.sort(key=lambda e: (e[2], e[3]), reverse=True)
    full_cmd = [cc, *flags_no_cc, '-c', '-x', 'c', '-', '-o']

    def _one(entry: tuple[str, str, int, int, str]) -> tuple[str, bool, float, int]:
        key, hhash, _, _, name = entry
        # Remote cache key mixes remote compiler/flags/header sig with coordinator key.
        rkey = hashlib.sha256(f'{remote_sig}:{key}'.encode('utf-8')).hexdigest()
        cached = cache.get(rkey)
        hit = cached is not None
        t0 = time.monotonic()
        if cached is None:
            body = (batch_dir / 'chunks' / f'{key}.body').read_bytes()
            tmp = out_dir / f'.{key}.{os.getpid()}.{threading.get_ident()}.tmp.o'
            subprocess.run([*full_cmd, str(tmp)], input=headers_cache[hhash] + body, check=True)
            cached = cache.put_file(rkey, tmp)
        dst = cache.materialize(cached, out_dir / f'{key}.o')
        return name, hit, time.monotonic() - t0, dst.stat().st_size

    hits = 0
    with concurrent.futures.ThreadPoolExecutor(max(1, min(jobs, len(entries)))) as pool:
        for name, hit, dt, sz in pool.map(_one, entries):
            if hit:
                hits += 1
            else:
                print(f'[remote] {name} {dt:.2f}s {sz} B', flush=True)
    print(f'[remote] done: {len(entries)} chunks ({hits} cache hits, {len(entries)-hits} compiled)', flush=True)


if __name__ == '__main__':
    p = argparse.ArgumentParser()
    p.add_argument('--compile-batch', type=Path, help='Compile a remote batch directory (manifest.tsv + headers/ + chunks/)')
    p.add_argument('--out', type=Path, default=Path('obj'))
    p.add_argument('--cache', type=Path, help='Content-addressed .o cache directory (default: RN_OBJ_CACHE or obj_cache)')
    p.add_argument('--cc', default='emcc')
    p.add_argument('jobs', type=int)
    p.add_argument('opt')
    p.add_argument('sources', nargs='*', type=Path)
    a = p.parse_args()
    opt_flag = a.opt if a.opt.startswith('-') else '-' + a.opt
    if a.compile_batch:
        cache_dir = a.cache or default_cache_dir(a.out)
        compile_batch_dir(a.compile_batch, a.out, a.jobs, a.cc, opt_flag, cache_dir)
    else:
        if not a.sources:
            p.error('sources required unless --compile-batch is set')
        objects = compile_shards(a.sources, a.out, a.jobs, a.cc, opt_flag, cache_dir=a.cache)
        Path('objects.txt').write_text(''.join(str(x) + '\n' for x in objects))
