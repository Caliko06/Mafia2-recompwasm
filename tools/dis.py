#!/usr/bin/env python3
"""Disassemble x86-32 at a VA in a staged game image (capstone). The fast check before citing an address.

  python3 -I tools/dis.py mafia2.exe:0x473c80 [PhysXCore.dll:0x100805e0:40 ...]   # image:va[:count], count default 16
Images resolve from $PE_DIR (default: M2_PE_DIR of tools/m2env.py, the images tools/setup.sh staged) or take a path. For pseudocode,
xrefs and Evidence IDs use REA (open_binary / procedure_pseudo_code); this only reads bytes.
"""
import os
from pathlib import Path
import struct
import sys

from capstone import CS_ARCH_X86, CS_MODE_32, Cs

sys.path.append(str(Path(__file__).resolve().parent))   # python3 -I leaves the script folder off sys.path
PE_DIR = Path(os.environ.get("PE_DIR") or __import__("m2env").PE_DIR)


_PE_CACHE = {}


def open_pe(path):
    key = str(path)
    hit = _PE_CACHE.get(key)
    if hit is not None:
        return hit
    f = path.open("rb")
    f.seek(0x3C)
    pe = struct.unpack("<I", f.read(4))[0]
    f.seek(pe + 6)
    hdr = f.read(50)
    nsec, opt = struct.unpack_from("<H", hdr, 0)[0], struct.unpack_from("<H", hdr, 14)[0]
    base = struct.unpack_from("<I", hdr, 46)[0]
    f.seek(pe + 24 + opt)
    tbl = f.read(nsec * 40)
    secs = [(base + va, max(vs, rs), ra) for vs, va, rs, ra in
            (struct.unpack_from("<IIII", tbl, i * 40 + 8) for i in range(nsec))]
    _PE_CACHE[key] = (f, secs)
    return f, secs


if len(sys.argv) < 2:
    sys.exit(__doc__)
md = Cs(CS_ARCH_X86, CS_MODE_32)
try:
    for spec in sys.argv[1:]:
        img, va, *cnt = spec.split(":")
        path = Path(img) if "/" in img else PE_DIR / img
        va, cnt = int(va, 16), int(cnt[0]) if cnt else 16
        f, secs = open_pe(path)
        sec = next(((s, n, ra) for s, n, ra in secs if s <= va < s + n), None)
        if not sec:
            sys.exit(f"{img}: 0x{va:x} is outside every section")
        f.seek(sec[2] + va - sec[0])
        buf = f.read(cnt * 15)
        print(f"== {path.name} 0x{va:x}")
        for k, i in enumerate(md.disasm(buf, va)):
            if k >= cnt:
                break
            print(f"  {i.address:08x}  {i.bytes.hex():<20} {i.mnemonic} {i.op_str}")
finally:
    for f, _ in _PE_CACHE.values():
        f.close()
