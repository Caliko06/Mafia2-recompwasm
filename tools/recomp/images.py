#!/usr/bin/env python3
"""Build the guest PE set of the target (tools/recomp/target.py, RN_TARGET) and the loader's RnImage tables.
Run python3 tools/recomp/images.py from the repository root.
"""
import json
from pathlib import Path
import pefile

import target
from target import DLLS

BASES, HEAP_LO = target.bases()


# From Max Payne's images.py. Patch only HIGHLOW words and ImageBase, preserving import names.
def rebase(path, base):
    """The file's bytes with its base relocations applied for `base` (pefile.relocate_image also rewrites the
    import name tables on write, so the relocations are applied here, on the raw file)."""
    raw = bytearray(path.read_bytes())
    pe = pefile.PE(data=bytes(raw))
    delta = (base - pe.OPTIONAL_HEADER.ImageBase) & 0xffffffff
    if not delta:
        return raw
    for blk in pe.DIRECTORY_ENTRY_BASERELOC:
        for e in blk.entries:
            if e.type == 3:                     # IMAGE_REL_BASED_HIGHLOW
                o = pe.get_offset_from_rva(e.rva)
                v = int.from_bytes(raw[o:o + 4], "little")
                raw[o:o + 4] = ((v + delta) & 0xffffffff).to_bytes(4, "little")
            elif e.type != 0:                   # ABSOLUTE is padding
                raise ValueError(f"{path}: relocation type {e.type}")
    o = pe.OPTIONAL_HEADER.get_file_offset() + 28    # ImageBase
    raw[o:o + 4] = base.to_bytes(4, "little")
    return raw


def main():
    target.IMG.mkdir(parents=True, exist_ok=True)
    target.GEN.mkdir(parents=True, exist_ok=True)
    images, exports, addresses = {}, [], {}
    names = [file.lower() for file in BASES]
    limits = [*list(BASES.values())[1:], HEAP_LO]
    for idx, (file, base) in enumerate(BASES.items()):
        raw = rebase(target.SRC[file], base)
        pe = pefile.PE(data=bytes(raw))
        if base + pe.OPTIONAL_HEADER.SizeOfImage > limits[idx]:
            raise ValueError(f"{file} exceeds slot")
        path = (target.IMG / file).relative_to(target.ROOT)
        (target.ROOT / path).write_bytes(raw)
        images[names[idx]] = (pe, path)
        for s in pe.DIRECTORY_ENTRY_EXPORT.symbols:
            if s.forwarder:
                raise ValueError(f"{file}: unexpected forwarded export {s.forwarder}")
            va = base + s.address
            addresses[names[idx], s.ordinal] = va
            name = s.name.decode() if s.name else None
            if name:
                addresses[names[idx], name] = va
            exports.append(f'  {{{idx}, {s.ordinal}, 0x{va:x}u, {json.dumps(name) if name else "0"}}},')

    slots, deps, man = [], {}, {}
    for n, (pe, path) in images.items():
        base = pe.OPTIONAL_HEADER.ImageBase
        deps[n] = []                # import-descriptor order: the loader's initialization order follows it
        host_n = guest_n = 0
        # Leave delay-load thunks (nvcuda.dll) intact for guest LoadLibrary/GetProcAddress.
        for e in pe.DIRECTORY_ENTRY_IMPORT:
            dll = e.dll.decode().lower()
            for i in e.imports:
                key = i.name.decode() if i.name else i.ordinal
                name = key if i.name else f"#{key}"
                if dll in images:
                    va = addresses[dll, key]
                    if dll not in deps[n]:
                        deps[n].append(dll)
                    guest_n += 1
                else:
                    va = 0
                    host_n += 1
                slots.append(f'  {{0x{i.address:x}u, 0x{va:x}u, "{dll}", {json.dumps(name)}}},')
        man[n] = {"file": path.name, "image": str(path), "base": hex(base),
                  "size": hex(pe.OPTIONAL_HEADER.SizeOfImage),
                  "entry": hex(base + pe.OPTIONAL_HEADER.AddressOfEntryPoint),
                  "dll": bool(pe.FILE_HEADER.Characteristics & 0x2000),
                  "imports_guest": guest_n, "imports_host": host_n,
                  "relocated": base != pefile.PE(str(target.SRC[path.name]), fast_load=True).OPTIONAL_HEADER.ImageBase}

    # As in Payne 2, only boot dependencies run DllMain at startup. Order = the Windows loader's: depth-first over the
    # import descriptors in table order, dependencies first. GOG: apex_release, physxloader, mafia2.exe (its common.dll
    # imports are host-handled, target.py, so the GOG layer has no DllMain to run; RN_GOG_WRAPPER=keep puts Galaxy and
    # common back in front, as Wine oracle o5 initializes them).
    order = []

    def visit(n):
        for d in deps[n]:
            if d not in order:
                visit(d)
        order.append(n)

    visit("mafia2.exe")
    plugins = sorted(set(names) - set(order))
    manifest = {"target": target.NAME, "heap_lo": hex(HEAP_LO), "plugins": plugins, "init_order": order, "images": man}
    target.MANIFEST.parent.mkdir(parents=True, exist_ok=True)
    target.MANIFEST.write_text(json.dumps(manifest, indent=2) + "\n")
    c = ['#include "images.h"', "const RnImage rn_images[] = {"]
    for n, m in man.items():
        c.append(f'  {{"{n}", "{m["image"]}", {m["base"]}u, {m["size"]}u, {m["entry"]}u, {int(m["dll"])}, {int(n in plugins)}}},')
    c += ["};", f"const uint32_t rn_image_count = {len(names)};",
          "const uint32_t rn_init_order[] = {" + ",".join(str(names.index(n)) for n in order) + "};",
          f"const uint32_t rn_init_count = {len(order)};",
          "const RnSlot rn_slots[] = {", *slots, "};",
          f"const uint32_t rn_slot_count = {len(slots)};",
          "const RnExport rn_exports[] = {", *exports, "};",
          f"const uint32_t rn_export_count = {len(exports)};",
          f"const uint32_t rn_heap_lo = 0x{HEAP_LO:x}u;           // host.h HEAP_LO: the heap starts above the last image",
          f"const char rn_default_root[] = {json.dumps(target.INSTALL)};   // host/main.c: install root (C:\\MafiaII)",
          f"const int rn_sse2 = {int(target.SSE2)};                      // host/cpu.c: CPUID reports SSE and SSE2",
          f"const char rn_physx_path[] = {json.dumps(target.PHYSX_PATH)};   // host/win32.c: AGEIA PhysXCore Path",
          f"const uint32_t rn_winver = 0x{target.WINVER:04x}u;             // host/nt6.c, win32.c: OS profile version"]
    (target.GEN / "image_tables.c").write_text("\n".join(c) + "\n")
    print(f"images={len(images)} guest_imports={sum(m['imports_guest'] for m in man.values())} "
          f"host_imports={sum(m['imports_host'] for m in man.values())} heap_lo={HEAP_LO:#x}")


if __name__ == "__main__":
    main()
