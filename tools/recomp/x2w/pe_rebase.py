#!/usr/bin/env python3
"""Rebase a PE (base relocations applied, like the Windows loader) and shift its census tsv, for the direct emitter.

The emitter and its Unicorn difftest place one image at 0x400000 inside 96 MiB of guest memory; the GOG DLLs prefer
0x10000000+, so they are tested where a loader could put them. Writes <out>/<stem>.dll, <out>/<stem>_functions.tsv
and <out>/<stem>.img (the mapped image, as difftest.py/difftest.mjs read it).
Usage: pe_rebase.py <pe> <functions.tsv> <out dir> [new base, default 0x400000]
"""
import os
import sys
from pathlib import Path

import pefile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from images import rebase  # noqa: E402  (raw HIGHLOW patching: pefile.relocate_image breaks the import tables)


def main():
    pe_path, tsv, out = sys.argv[1:4]
    nb = int(sys.argv[4], 16) if len(sys.argv) > 4 else 0x400000
    os.makedirs(out, exist_ok=True)
    pe = pefile.PE(pe_path)
    ob, size = pe.OPTIONAL_HEADER.ImageBase, pe.OPTIONAL_HEADER.SizeOfImage
    if not hasattr(pe, "DIRECTORY_ENTRY_BASERELOC") and ob != nb:
        raise SystemExit(f"{pe_path}: no relocations, cannot move it from {ob:#x}")
    stem = os.path.splitext(os.path.basename(pe_path))[0]
    open(os.path.join(out, stem + ".dll"), "wb").write(rebase(Path(pe_path), nb))
    pe = pefile.PE(os.path.join(out, stem + ".dll"))
    assert hasattr(pe, "DIRECTORY_ENTRY_IMPORT"), pe.get_warnings()[:2]
    open(os.path.join(out, stem + ".img"), "wb").write(pe.get_memory_mapped_image())
    with open(os.path.join(out, stem + "_functions.tsv"), "w") as f:
        for line in open(tsv):
            a, k = line.split()
            a = int(a, 16)
            assert ob <= a < ob + size, line
            f.write(f"{a - ob + nb:08x}\t{k}\n")
    print(f"{stem}: {ob:#x} -> {nb:#x}, size {size:#x}")


if __name__ == "__main__":
    main()
