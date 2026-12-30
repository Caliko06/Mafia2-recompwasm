#!/usr/bin/env python3
"""Builds the boot pack web/opfs_io.js reads, from the requests one boot made.

  serve_demo.py --dir <game> --record build/boot.req          play the boot once (without ?pack=1)
  boot_pack.py build/boot.req --dir <game> -o build/boot.pack
  serve_demo.py --dir <game> --pack build/boot.pack           open the page with ?pack=1
  boot_pack.py --ensure       the pack of this machine (tools/m2env.py: M2_PACK, M2_GAME, M2_PHYSX): rebuilt from the
                              tracked tools/boot.req when it is missing or older than the game folder. Prints its path,
                              or nothing (and one line on stderr) when there is no pack to serve.
  boot_pack.py --packs OUT [--lean DIR]      every pack the page can ask for (serve_demo.py --packs OUT --lean DIR):
                              boot.pack from tools/boot.req, street.<entry>.pack from tools/street.<entry>.req less what
                              the boot pack holds, and with --lean the same two over the light preset's archives. A street
                              pack's index is also beside it, street.<entry>.json.

The data is each asked byte once, in first-asked order, so the page can use it while it streams in. It holds game bytes:
keep it under build/, never in git. Saves are never packed.
"""
import argparse
import json
import os
import struct
import sys
from pathlib import Path


def add(segs, off, end, pos, emit):
    """segs: sorted [off, len, pos] of one file. Appends the parts of off..end not packed yet; the next free pos."""
    gaps, at = [], off
    for o, n, _ in segs:
        if o + n <= at or o >= end:
            continue
        if o > at:
            gaps.append((at, o))
        at = o + n
    if at < end:
        gaps.append((at, end))
    for a, b in gaps:
        emit(a, b - a)
        segs.append([a, b - a, pos])
        pos += b - a
    segs.sort()
    return pos


def build(requests, store, out, lean=False, held=None):
    """lean: an archive the light preset replaces is packed whole under its lean/ name (offsets of the original mean nothing in it).
    held: header of a pack that comes before: what it has is left out."""
    listings = {"/game-files.lean.json" if lean else "/game-files.json": store.lean_json if lean else store.listing_json, "/game-z.json": b'{"piece":1,"files":{}}'}
    files, sizes, stats, whole, chunks, pos, skipped = {}, {}, {}, {}, [], 0, 0
    for line in requests:
        if lean and line == "/game-files.json":
            line = "/game-files.lean.json"
        if line in listings:
            if held:
                continue
            if line not in whole:
                whole[line] = [pos, len(listings[line])]
                chunks.append(listings[line])
                pos += len(listings[line])
            continue
        rel, off, n = line.split("\t")
        key = rel.lower()
        hit = store.entries.get(key)
        if hit is None:
            skipped += 1
            continue
        if lean and "lean/" + key in store.entries:
            key = "lean/" + key
            hit, off, n = store.entries[key], 0, 1 << 40
        _, path, size = hit
        off, n = int(off), int(n)
        if held and covers(held["files"].get(key), off, min(off + n, size)):
            continue
        sizes[key] = size
        stats[key] = path.stat().st_mtime_ns

        def emit(a, k, path=path):
            with open(path, "rb") as fp:
                fp.seek(a)
                chunks.append(fp.read(k))

        pos = add(files.setdefault(key, []), off, min(off + n, size), pos, emit)
    header = json.dumps({"sizes": sizes, "mtimes": stats, "whole": whole,
                         "files": {k: [v for seg in segs for v in seg] for k, segs in files.items()}},
                        separators=(",", ":")).encode()
    out.parent.mkdir(parents=True, exist_ok=True)
    with open(out, "wb") as fp:
        fp.write(b"RNPK" + struct.pack("<I", len(header)) + header)
        for c in chunks:
            fp.write(c)
    if held:
        out.with_suffix(".json").write_bytes(header)
    return {"files": len(files), "skipped": skipped, "header_bytes": len(header), "data_bytes": pos}


def covers(flat, off, end):
    for i in range(0, len(flat or ()), 3):
        if flat[i] <= off < flat[i] + flat[i + 1]:
            off = flat[i] + flat[i + 1]
    return off >= end


def head(pack):
    with open(pack, "rb") as fp:
        return json.loads(fp.read(struct.unpack("<4sI", fp.read(8))[1]))


def packs(out, lean_dir):
    import m2env
    import serve_demo
    store = serve_demo.DirAssetStore(m2env.GAME, serve_demo.game_mounts(m2env.existing(m2env.PHYSX)), exclude_prefixes=serve_demo.EXCLUDED_STORY_DLCS)
    if lean_dir:
        store.add_lean(lean_dir)
    tools = m2env.ROOT / "tools"
    for lean in (False, True)[:2 if lean_dir else 1]:
        tag = ".lean" if lean else ""
        first = out / f"boot{tag}.pack"
        print(first.name, json.dumps(build((tools / "boot.req").read_text().splitlines(), store, first, lean)))
        for req in sorted(tools.glob("street.*.req")):
            to = out / f"{req.stem}{tag}.pack"
            print(to.name, json.dumps(build(req.read_text().splitlines(), store, to, lean, head(first))))


def stale(pack, store):
    """Why the pack no longer matches the game folder, or None."""
    with open(pack, "rb") as fp:
        magic, n = struct.unpack("<4sI", fp.read(8))
        if magic != b"RNPK":
            return "not a boot pack"
        head = json.loads(fp.read(n))
        base = 8 + n
        for url, (pos, k) in head["whole"].items():
            fp.seek(base + pos)
            if url == "/game-files.json" and fp.read(k) != store.listing_json:
                return "the file list changed"
    for key, size in head["sizes"].items():
        hit = store.entries.get(key)
        if not hit or hit[2] != size or hit[1].stat().st_mtime_ns != head["mtimes"][key]:
            return key
    return None


def ensure():
    import m2env
    import serve_demo
    pack, req = m2env.PACK, m2env.ROOT / "tools/boot.req"
    if not (m2env.GAME / "pc").is_dir():
        return print(f"boot_pack: no game folder at {m2env.GAME}: no boot pack", file=sys.stderr)
    px = m2env.existing(m2env.PHYSX)
    store = serve_demo.DirAssetStore(m2env.GAME, serve_demo.game_mounts(px), exclude_prefixes=serve_demo.EXCLUDED_STORY_DLCS)
    try:
        why = stale(pack, store) if pack.is_file() else "missing"
    except (ValueError, KeyError, struct.error):
        why = "unreadable"
    if why:
        if not req.is_file():
            return print(f"boot_pack: {pack} is {why} and there is no {req}: serving without a boot pack", file=sys.stderr)
        tmp = pack.with_name(pack.name + ".tmp")
        got = build(req.read_text().splitlines(), store, tmp)
        os.replace(tmp, pack)
        print(f"boot_pack: rebuilt {pack} ({why}): {got['files']} files, {got['data_bytes'] >> 20} MiB", file=sys.stderr)
    print(pack)


def main():
    import serve_demo
    if sys.argv[1:] == ["--ensure"]:
        return ensure()
    if sys.argv[1:2] == ["--packs"]:
        p = argparse.ArgumentParser()
        p.add_argument("--packs", type=Path, required=True)
        p.add_argument("--lean", type=Path)
        args = p.parse_args()
        return packs(args.packs, args.lean)
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("requests", type=Path)
    p.add_argument("--dir", type=Path, required=True)
    p.add_argument("--physx-dir", type=Path)
    p.add_argument("--include-story-dlcs", action="store_true")
    p.add_argument("-o", "--out", type=Path, required=True)
    args = p.parse_args()
    excl = () if args.include_story_dlcs else serve_demo.EXCLUDED_STORY_DLCS
    store = serve_demo.DirAssetStore(args.dir, {"_physx": args.physx_dir} if args.physx_dir else None, exclude_prefixes=excl)
    print(json.dumps(build(args.requests.read_text().splitlines(), store, args.out)))


if __name__ == "__main__":
    main()
