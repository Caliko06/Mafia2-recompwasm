#!/usr/bin/env python3
"""Disassemble a guest address range of a target image with imports named (Capstone, build/<target>/img).

  python3 tools/recomp/calls_at.py <image file in build/.../img> <lo hex> <hi hex> [--all]
Prints calls (IAT slots and jump thunks resolved to dll!name) and immediate pushes; --all prints every instruction.
"""
import sys
import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32

path, lo, hi = sys.argv[1], int(sys.argv[2], 16), int(sys.argv[3], 16)
pe = pefile.PE(path)
base, img = pe.OPTIONAL_HEADER.ImageBase, pe.get_memory_mapped_image()
iat = {i.address: f"{e.dll.decode().lower()}!{i.name.decode() if i.name else '#%d' % i.ordinal}"
       for e in pe.DIRECTORY_ENTRY_IMPORT for i in e.imports}
md = Cs(CS_ARCH_X86, CS_MODE_32)


def name_of(t):
    if t in iat:
        return iat[t]
    # an incremental-link thunk: jmp rel32, or jmp [iat]
    for i in md.disasm(img[t - base:t - base + 6], t):
        if i.mnemonic == "jmp" and i.op_str.startswith("dword ptr [0x"):
            return iat.get(int(i.op_str[13:-1], 16), i.op_str)
        if i.mnemonic == "jmp" and i.op_str.startswith("0x"):
            return f"thunk->{i.op_str}"
        break
    return None


for i in md.disasm(img[lo - base:hi - base], lo):
    s = None
    if i.mnemonic == "call":
        if i.op_str.startswith("dword ptr [0x"):
            s = iat.get(int(i.op_str[13:-1], 16), i.op_str)
        elif i.op_str.startswith("0x"):
            s = name_of(int(i.op_str, 16)) or i.op_str
        else:
            s = i.op_str
        print(f"{i.address:08x}  call {s}")
    elif "--all" in sys.argv or (i.mnemonic == "push" and i.op_str.startswith("0x")):
        print(f"{i.address:08x}  {i.mnemonic} {i.op_str}")
