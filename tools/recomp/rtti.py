#!/usr/bin/env python3
"""MSVC RTTI of an image: every vtable with its class, and every slot's function. Writes TSV to stdout:
vtable, class (undecorated tail of .?AV...), this_offset, slot, function. Class names of the unnamed exe come from here.
frontend.py seeds every slot of a relocated image from vtables() (mfc71 0x12c10e02, the only slot of _AFX_THREAD_STATE's
vtable 0x12c0f74c, was never lifted: thread exit stopped there).
Usage: python3 tools/recomp/rtti.py build/img/MaxPayne2.exe > /tmp/MaxPayne2.exe.vtables.tsv"""
import re, struct, sys
import pefile


def vtables(pe, img=None):
    """[(vtable, class, this_offset, [slot targets])]. In an image with base relocations every slot is a relocated dword
    and the run ends at the first one that is not, or that points at a locator (the next vtable's header): mfc71 keeps
    its vtables and locators in .text, where 'points into .text' alone runs on into the next table. The exe has no
    relocations: there a slot only has to point into .text (two such false tails in MaxPayne2.exe, 0x440062 0x49412e,
    land mid-instruction and build.py drops them)."""
    base = pe.OPTIONAL_HEADER.ImageBase
    img = img if img is not None else pe.get_memory_mapped_image()
    u32 = lambda a: struct.unpack_from("<I", img, a - base)[0] if 0 <= a - base <= len(img) - 4 else 0
    text = next(s for s in pe.sections if s.Name.startswith(b".text"))
    tlo, thi = base + text.VirtualAddress, base + text.VirtualAddress + text.Misc_VirtualSize
    relocs = {base + e.rva for blk in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []) for e in blk.entries if e.type == 3}
    slot_ok = (lambda a: a in relocs) if relocs else (lambda a: True)
    tds = {base + m.start() - 8: m.group()[4:-1].decode("latin1").removesuffix("@@") for m in re.finditer(rb"\.\?A[VU][^\0]{1,300}\0", img)}
    cols = {a: (tds[u32(a + 12)], u32(a + 4)) for a in range(base, base + len(img) - 20, 4) if u32(a) == 0 and u32(a + 12) in tds}   # complete object locators
    out = []
    for a in range(base, base + len(img) - 8, 4):           # a vtable is the word after a pointer to its locator
        if u32(a) in cols and slot_ok(a):
            name, off = cols[u32(a)]
            slots, s = [], a + 4
            while slot_ok(s) and tlo <= u32(s) < thi and u32(s) not in cols:
                slots.append(u32(s))
                s += 4
            out.append((a + 4, name, off, slots))
    return out


if __name__ == "__main__":
    print("vtable\tclass\tthis_offset\tslot\tfunction")
    for vt, name, off, slots in vtables(pefile.PE(sys.argv[1])):
        for k, f in enumerate(slots):
            print(f"{vt:08x}\t{name}\t{off}\t{k}\t{f:08x}")
