#!/usr/bin/env python3
"""Guest call graph from the lifted C, and the boot cone wasm-split should keep in the primary module.

The cone is a BFS over direct calls (`f_x(c);`, `icf_x(c, d);`) starting at the image entry point and the
documented boot landmarks. It is a static upper bound for "what boot needs": every function it keeps is one the
boot path can reach without an indirect call. `--depth` bounds the hops so the cone stays a hot subset.

  python3 tools/recomp/hotset.py --depth 8 --out build/bench/hot_d8.txt
  python3 tools/recomp/hotset.py --depth 100 --stats
Writes one wasm function name per line (wasm-split --keep-funcs @file) and prints counts.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/recomp"))
import target  # noqa: E402

FUNC = re.compile(rb"(?m)^void (f|icf)_([0-9a-f]+)\((?:Ctx \*c[^)]*)\) \{")
CALL = re.compile(rb"\b(f|icf)_([0-9a-f]+)\(")
# Boot landmarks measured on the native build (HANDOFF.md): CRT start, WinMain dispatch, the PhysX gate.
BOOT = ["e98aad", "e90035", "e0f3c6", "453b65"]


def graph() -> tuple[dict[str, set[str]], set[str]]:
    nodes: dict[str, set[str]] = {}
    icf_members: dict[str, set[str]] = defaultdict(set)   # canonical -> wrappers that jump into it
    files = sorted(target.GEN.glob("*.c"))
    if not files:
        raise SystemExit(f"no lifted C in {target.GEN}; run lift_all.py")
    for path in files:
        data = path.read_bytes()
        ms = list(FUNC.finditer(data))
        for idx, m in enumerate(ms):
            name = f"{m.group(1).decode()}_{m.group(2).decode()}"
            end = ms[idx + 1].start() if idx + 1 < len(ms) else len(data)
            edges = {f"{k.decode()}_{v.decode()}" for k, v in CALL.findall(data[m.end():end])}
            edges.discard(name)
            nodes[name] = edges
        # f_x(Ctx *c) { icf_y(c,0x0u); } is the wrapper of an ICF group: f_x and icf_y are one unit.
        for m in re.finditer(rb"\nvoid f_([0-9a-f]+)\(Ctx \*c\) \{ icf_([0-9a-f]+)\(c,0x", data):
            icf_members[f"icf_{m.group(2).decode()}"].add(f"f_{m.group(1).decode()}")
    for canon, wrappers in icf_members.items():
        if canon in nodes:
            nodes[canon] |= wrappers
        for w in wrappers:
            nodes.setdefault(w, set()).add(canon)
    return nodes, set(nodes)


def cone(nodes, depth: int, seeds: list[str]) -> tuple[set[str], dict[str, int]]:
    dist = {s: 0 for s in seeds if s in nodes}
    frontier = list(dist)
    for d in range(1, depth + 1):
        nxt = []
        for name in frontier:
            for e in nodes.get(name, ()):
                if e in nodes and e not in dist:
                    dist[e] = d
                    nxt.append(e)
        if not nxt:
            break
        frontier = nxt
    return set(dist), dist


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--depth", type=int, default=8)
    ap.add_argument("--out", type=Path)
    ap.add_argument("--seed", action="append")
    ap.add_argument("--stats", action="store_true")
    ap.add_argument("--in-degree-fraction", type=float,
                    help="instead of the boot cone: keep the top N function count by static in-degree (N = fraction)")
    ap.add_argument("--also-seeds", action="store_true", help="union the boot cone with the in-degree selection")
    a = ap.parse_args()
    nodes, _ = graph()
    seeds = [f"f_{s}" for s in (a.seed or BOOT)]
    hot, dist = cone(nodes, a.depth, seeds)
    per_depth = defaultdict(int)
    for d in dist.values():
        per_depth[d] += 1
    rec = {"functions": len(nodes), "hot": len(hot), "hot_fraction": round(len(hot) / len(nodes), 4),
           "by_depth": dict(sorted(per_depth.items()))}
    if a.in_degree_fraction:
        indeg = defaultdict(int)
        for name, edges in nodes.items():
            for e in edges:
                if e in nodes:
                    indeg[e] += 1
        ranked = sorted(nodes, key=lambda n: (-indeg[n], n))
        take = max(1, round(a.in_degree_fraction * len(nodes)))
        ranked = ranked[:take]
        sel = set(ranked) | (hot if a.also_seeds else set())
        for name in list(sel):
            if name.startswith("icf_"):
                sel |= {e for e in nodes.get(name, ()) if e.startswith("f_")}
        hot = sel
        rec.update({"selection": "in-degree", "target_fraction": a.in_degree_fraction,
                    "hot": len(hot), "hot_fraction": round(len(hot) / len(nodes), 4),
                    "min_in_degree": indeg[ranked[-1]], "max_in_degree": indeg[ranked[0]]})
    print(json.dumps(rec, sort_keys=True))
    if a.out:
        a.out.parent.mkdir(parents=True, exist_ok=True)
        a.out.write_text("\n".join(sorted(hot)) + "\n")
        print(f"wrote {a.out} ({len(hot)} names)")


if __name__ == "__main__":
    main()
