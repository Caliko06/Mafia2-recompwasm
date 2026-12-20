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


def sections(path):
    d = path.read_bytes()
    pe = struct.unpack_from("<I", d, 0x3C)[0]
    nsec, opt = struct.unpack_from("<H", d, pe + 6)[0], struct.unpack_from("<H", d, pe + 20)[0]
    base = struct.unpack_from("<I", d, pe + 24 + 28)[0]
    o = pe + 24 + opt
    return d, [(base + va, max(vs, rs), ra) for vs, va, rs, ra in
               (struct.unpack_from("<IIII", d, o + i * 40 + 8) for i in range(nsec))]


if len(sys.argv) < 2:
    sys.exit(__doc__)
md = Cs(CS_ARCH_X86, CS_MODE_32)
for spec in sys.argv[1:]:
    img, va, *cnt = spec.split(":")
    path = Path(img) if "/" in img else PE_DIR / img
    va, cnt = int(va, 16), int(cnt[0]) if cnt else 16
    d, secs = sections(path)
    sec = next(((s, n, ra) for s, n, ra in secs if s <= va < s + n), None)
    if not sec:
        sys.exit(f"{img}: 0x{va:x} is outside every section")
    off = sec[2] + va - sec[0]
    print(f"== {path.name} 0x{va:x}")
    for k, i in enumerate(md.disasm(d[off:off + cnt * 15], va)):
        if k >= cnt:
            break
        print(f"  {i.address:08x}  {i.bytes.hex():<20} {i.mnemonic} {i.op_str}")
