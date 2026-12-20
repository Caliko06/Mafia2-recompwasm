#!/usr/bin/env python3
"""Recompiler front end: find every function and basic block in one guest image (build/img, tools/recomp/images2.py).

Recursive descent from the entry point, the exports and from code pointers found in data.
Writes census/fn/<image>.json: imports, functions, indirect branches, jump tables, instruction mix,
and census/fn/<image>_functions.tsv. Usage: .venv/bin/python tools/recomp/frontend.py <image> <out.json>
"""
import collections, glob, json, os, struct, sys
import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32, CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET, CS_GRP_INT
from capstone import x86

EXE, OUT = sys.argv[1], sys.argv[2]

pe = pefile.PE(EXE)
base = pe.OPTIONAL_HEADER.ImageBase
img = pe.get_memory_mapped_image()
def mapped(s): al = pe.OPTIONAL_HEADER.SectionAlignment; return min(s.SizeOfRawData, -(-s.Misc_VirtualSize // al) * al) or s.Misc_VirtualSize
exec_secs = [s for s in pe.sections if s.Characteristics & 0x20000000]
exec_ranges = [(base + s.VirtualAddress, base + s.VirtualAddress + max(s.Misc_VirtualSize, mapped(s))) for s in exec_secs]
t0 = min(lo for lo, _ in exec_ranges)
t1 = max(hi for _, hi in exec_ranges)
total_text_bytes = sum(hi - lo for lo, hi in exec_ranges)
data_secs = [s for s in pe.sections if not (s.Characteristics & 0x20000000)]

def in_text(a): return any(lo <= a < hi for lo, hi in exec_ranges)
def u32(a): return struct.unpack_from("<I", img, a - base)[0]

# Imports: IAT slot address -> "dll!name"
iat = {}
for e in pe.DIRECTORY_ENTRY_IMPORT:
    for i in e.imports:
        iat[i.address] = f"{e.dll.decode().lower()}!{i.name.decode() if i.name else '#%d' % i.ordinal}"

md = Cs(CS_ARCH_X86, CS_MODE_32)
md.detail = True

insn_at = {}          # addr -> (size, mnemonic)
block_starts = set()
funcs = {}            # entry -> how it was found
jump_tables = {}      # jmp addr -> [targets]
indirect_jmp = []     # unresolved jmp reg / [mem]
indirect_call = collections.Counter()   # kind -> count
import_calls = collections.Counter()
groups = collections.Counter()
bad = []              # decode failures inside reached code

def mem_operand(ins):
    for op in ins.operands:
        if op.type == x86.X86_OP_MEM:
            return op.mem
    return None

def read_table(table, idx_scale):
    out = []
    a = table
    while len(out) < 4096 and any(s.VirtualAddress + base <= a < s.VirtualAddress + base + s.Misc_VirtualSize
                                  for s in pe.sections):
        v = u32(a)
        if not in_text(v):
            break
        out.append(v)
        a += 4
    return out

work = collections.deque()

# Base relocations: each fixup covers the 4 bytes of one absolute address, and no instruction starts there (its first
# byte is an opcode or a prefix) or straddles one. MP2 mfc71.dll has no .rdata: its vtables, locators and message maps
# sit in .text, and `mov [reg], offset vtable` looks like a code pointer. Decoding a vtable as code hid its slots: 484
# tables and 310 slots in 8b70160, which still let 1- and 2-slot tables through (three relocated dwords in a row), so
# 0x12c10e02, the only slot of _AFX_THREAD_STATE's vtable 0x12c0f74c (`call [eax]` at 0x12c10dfe, thread exit), was never
# lifted and the game stopped when that thread exited. Now an address inside a relocated dword is never code (a table),
# and every RTTI vtable slot is seeded below. Images without relocations (the exe) are unchanged.
RELOCS = {base + e.rva for blk in getattr(pe, "DIRECTORY_ENTRY_BASERELOC", []) for e in blk.entries if e.type == 3}
def in_reloc(a): return any(a - k in RELOCS for k in range(4))
def splits_reloc(a, n): return any(r in RELOCS and not (a < r and r + 4 <= a + n) for r in range(a - 3, a + n))
def zero_start(v): return img[v - base:v - base + 2] == b"\0\0"    # data merged into .text (a locator, a zero run)
tables = set()

def add_func(a, why):
    if not in_text(a) or a in funcs:
        return
    if in_reloc(a):
        tables.add(a)
        return
    if next(md.disasm(bytes(img[a - base:a - base + 16]), a), None) is None:     # `ff ff`: an EH unwind map, not code
        return
    funcs[a] = why
    work.append(a)

def add_block(a):
    if in_text(a) and a not in block_starts and not in_reloc(a):
        block_starts.add(a)
        work.append(a)

reloc_stops = []      # decoding ran into a relocated dword: data after a call that never returns, or a wrong seed

def walk(a):
    while in_text(a):
        if a in insn_at:
            return
        off = a - base
        ins = next(md.disasm(bytes(img[off:off + 16]), a), None)
        if ins is None:
            bad.append(a)
            return
        if splits_reloc(a, ins.size):
            reloc_stops.append(a)
            return
        insn_at[a] = (ins.size, ins.mnemonic)
        for g in ins.groups:
            groups[ins.group_name(g)] += 1
        nxt = a + ins.size
        m = ins.mnemonic
        op = ins.operands[0] if ins.operands else None
        if ins.group(CS_GRP_RET) or m in ("hlt", "ud2"):
            return
        if m == "int3":
            return
        if ins.group(CS_GRP_CALL):
            if op.type == x86.X86_OP_IMM:
                add_func(op.imm, "call")
            elif op.type == x86.X86_OP_MEM and op.mem.base == 0 and op.mem.index == 0 and op.mem.disp in iat:
                name = iat[op.mem.disp]
                import_calls[name] += 1
                if name.endswith(("!ExitProcess", "!_exit", "!exit")):
                    return
            else:
                indirect_call["reg" if op.type == x86.X86_OP_REG else "mem"] += 1
            a = nxt
            continue
        if ins.group(CS_GRP_JUMP):
            if op.type == x86.X86_OP_IMM:
                if m == "jmp":
                    if op.imm in funcs:      # tail call
                        return
                    add_block(op.imm)
                    return
                add_block(op.imm)
                add_block(nxt)
                return
            mm = mem_operand(ins)
            if mm is not None and mm.base == 0 and mm.index == 0 and mm.disp in iat:
                import_calls[iat[mm.disp]] += 1     # import thunk
                return
            if mm is not None and mm.index != 0 and mm.scale == 4 and mm.base == 0:
                tgts = read_table(mm.disp, 4)
                jump_tables[a] = tgts
                for t in tgts:
                    add_block(t)
                return
            indirect_jmp.append(a)
            return
        a = nxt

add_func(base + pe.OPTIONAL_HEADER.AddressOfEntryPoint, "entry")
sys.path.insert(0, os.path.dirname(__file__))
import patches
me = os.path.basename(EXE).lower()     # the image's own name keys LIFT_SEEDS and import tables, wherever OUT goes
for a in patches.LIFT_SEEDS.get(me, ()):
    add_func(a, "seed")
# A DLL's exports are entries too (callers live in other images). Exported data lies outside .text.
# MFC42 (6388 exports) and MSVCP60 (2104) are runtimes the game uses a sliver of: there only the exports some guest
# image imports are entries (145 + 19). No other export name appears as a string in any image, and GetProcAddress
# lookups are logged with RN_GPALOG=1 (host/win32.c); one a run shows goes to patches.LIFT_SEEDS. rea/map/mobile_rea.md 2A.
imported = None
if me in ("mfc42.dll", "msvcp60.dll"):
    imported = set()
    for p in (p for p in glob.glob(os.path.join(os.path.dirname(EXE), "*")) if p.lower().endswith((".exe", ".dll"))):
        for e in getattr(pefile.PE(p), "DIRECTORY_ENTRY_IMPORT", []):
            if e.dll.decode().lower() == me:
                imported.update(i.name.decode() if i.name else i.ordinal for i in e.imports)
export_data = []      # exported data (CWnd::messageMap, imported by MaxPayne.exe) roots the data closure below
for s in getattr(getattr(pe, "DIRECTORY_ENTRY_EXPORT", None), "symbols", []):
    if not s.forwarder and (imported is None or s.ordinal in imported or (s.name and s.name.decode() in imported)):
        add_func(base + s.address, "call")
        export_data.append(base + s.address)

# Code pointers in data seed only where reached code reaches the data (rea/map/mobile_rea.md 2B): from every address
# a reached instruction names (immediate or displacement), a run of dwords is read until 8 in a row are neither code
# nor data pointers nor zero (a null entry or linker padding: e2_d3d8_driver_mfc's __xc_a 0x10472000, pushed at
# 0x104559bc, has 64 zero dwords before its first initializer); data pointers in a run are followed the same way. C++ EH
# funclets and catch handlers (only __CxxFrameHandler reaches them) need nothing of their own: the `mov eax, FuncInfo` stub
# names the FuncInfo, and its UnwindMap {toState, action} and TryBlockMap {4 ints, pHandlerArray} runs never hold 8
# non-pointers in a row (a dedicated FuncInfo parser seeded 0 extra entries in all 10 images, 2026-12-05).
def in_data(a): return any(base + s.VirtualAddress <= a < base + s.VirtualAddress + mapped(s) for s in data_secs)
code_at, data_at = {}, {}
for s in data_secs:
    raw = s.get_data()
    for o in range(0, len(raw) - 3, 4):
        # In relocatable DLLs an absolute pointer requires a HIGHLOW fixup.
        if RELOCS and base + s.VirtualAddress + o not in RELOCS:
            continue
        v = struct.unpack_from("<I", raw, o)[0]
        if in_text(v):
            code_at[base + s.VirtualAddress + o] = v
        elif in_data(v):
            data_at[base + s.VirtualAddress + o] = v
data_ptrs = set(code_at.values())

def drain():
    while work:
        walk(work.popleft())

refs, scanned, pend, imm_ptrs = set(), set(), export_data, set()
def follow(a):
    if a in refs or not in_data(a):
        return
    refs.add(a)
    a &= ~3
    gap = 0
    while gap <= 8 and in_data(a):
        if a in code_at:
            add_func(code_at[a], "data")
            gap = 0
        elif a in data_at:
            pend.append(data_at[a])
            gap = 0
        elif u32(a):
            gap += 1
        a += 4

drain()
reached_before_data = sum(sz for sz, _ in insn_at.values())
while True:
    new = sorted(set(insn_at) - scanned)
    if not new:
        break
    for a in new:
        scanned.add(a)
        ins = next(md.disasm(bytes(img[a - base:a - base + 16]), a), None)
        for op in ins.operands if ins else ():
            v = (op.imm if op.type == x86.X86_OP_IMM else op.mem.disp if op.type == x86.X86_OP_MEM else 0) & 0xffffffff
            if in_data(v):
                pend.append(v)
            # Code pointers as immediates (push offset f, mov reg/mem, offset f): callbacks, atexit, vtables. One
            # already decoded inside another flow still needs its own function (0x504010: a destructor pushed
            # for the CRT array iterator 0x672188).
            elif op.type == x86.X86_OP_IMM and op.size == 4 and in_text(v) and ins.mnemonic in ("push", "mov"):
                imm_ptrs.add(v)
                add_func(v, "data")
    while pend:
        follow(pend.pop())
    drain()

# Every vtable slot of a relocated image is a function (tools/recomp/rtti.py; relocations make the slot runs exact). Last
# of the pointer seeds: in an image with .rdata the data closure above already found them all, with the same kinds.
import rtti
rtti_slots = {f for _, _, _, slots in rtti.vtables(pe, img) for f in slots} if RELOCS else set()
for f in sorted(rtti_slots):
    add_func(f, "data")
drain()

# MP2 mfc71.dll has no .rdata: MSVC 7.1 merged it into .text, so its vtables and message maps sit in .text, out of reach
# of the data scan above (mfc71 0x12c85980 `push ebp; mov ebp,esp; pop ebp; ret`, only referenced from the vtable slot
# 0x12c4381c, was never lifted; that table alternates {id, code pointer} and {code pointer, .data pointer}). For an image
# without .rdata: a relocated dword in .text that no decoded instruction and no jump table covers, pointing into .text,
# with another such uncovered relocated dword 4 or 8 bytes away (a table of stride 4 or 8), is a code pointer.
# Repeat to a fixpoint.
text_table_seeds = 0
if not any(s.Name.rstrip(b"\0") == b".rdata" for s in pe.sections):
    in_jt = set()
    for t, targets in jump_tables.items():
        in_jt.update(range(t, t + 4 * len(targets)))
    while True:
        cover = set(in_jt)
        for a, (sz, _) in insn_at.items():
            cover.update(range(a, a + sz))
        loose = {r for r in RELOCS if in_text(r) and r not in cover and r + 3 not in cover}
        new = 0
        for r in sorted(loose):
            v = u32(r)
            if in_text(v) and v not in funcs and any(r + k in loose for k in (-8, -4, 4, 8)) and not zero_start(v):
                add_func(v, "data")
                new += v in funcs       # a slot that points at another table is refused by add_func: not new
        if not new:
            break
        text_table_seeds += new
        drain()

# Packed tables (e.g. the CRT math dispatch) hold code pointers at unaligned offsets. One counts if it hits
# an instruction start already decoded, or if the same value appears at least twice (random bytes rarely do).
unaligned = 0
seen_unaligned = collections.Counter()
for sec in data_secs:
    raw = sec.get_data()
    for o in range(len(raw) - 3):
        if o % 4 and (not RELOCS or base + sec.VirtualAddress + o in RELOCS):
            v = struct.unpack_from("<I", raw, o)[0]
            if in_text(v):
                seen_unaligned[v] += 1
for v, n in sorted(seen_unaligned.items()):
    if v not in funcs and (v in insn_at or n >= 2):
        add_func(v, "data")
        unaligned += 1
drain()

# Pointers that land inside an already-decoded instruction are not code starts.
mid = 0
starts = set(insn_at)
for v in data_ptrs:
    if v not in starts:
        mid += 1

covered = sum(sz for sz, _ in insn_at.values())
mn = collections.Counter(m for _, m in insn_at.values())
fpu = sum(c for m, c in mn.items() if m.startswith("f"))
by_dll = collections.Counter(n.split("!")[0] for n in iat.values())

res = {
    "exe": EXE, "image_base": hex(base), "text": [hex(t0), hex(t1)], "text_bytes": total_text_bytes,
    "exec_sections": [[s.Name.rstrip(b"\0").decode("latin1"), hex(lo), hex(hi)] for s, (lo, hi) in zip(exec_secs, exec_ranges)],
    "imports": {"total": len(iat), "by_dll": dict(by_dll), "names": sorted(iat.values())},
    "functions": {"total": len(funcs), "from_entry_and_calls": sum(1 for w in funcs.values() if w != "data"),
                  "from_data_pointers": sum(1 for w in funcs.values() if w == "data")},
    "instructions": len(insn_at), "distinct_mnemonics": len(mn),
    "bytes_decoded": covered, "text_coverage": round(covered / total_text_bytes, 4),
    "bytes_decoded_before_data_seeds": reached_before_data,
    "jump_tables": {"count": len(jump_tables), "targets": sum(len(t) for t in jump_tables.values())},
    "indirect_jmp_unresolved": len(indirect_jmp),
    "indirect_call": dict(indirect_call),
    "import_call_sites": sum(import_calls.values()),
    "imports_called": len(import_calls),
    "imports_never_called": sorted(set(iat.values()) - set(import_calls)),
    "x87_instructions": fpu,
    "groups": dict(groups.most_common()),
    "decode_failures": len(bad),
    "data_pointers_into_text": len(data_ptrs), "data_pointers_mid_instruction": mid,
    "immediate_pointers_into_text": len(imm_ptrs), "unaligned_pointers_to_code": unaligned,
    "data_refs_followed": len(refs), "text_table_seeds": text_table_seeds,
    "tables_in_text": len(tables), "reloc_stops": len(reloc_stops),
    "rtti_slots": len(rtti_slots), "rtti_slots_not_functions": sorted(hex(f) for f in rtti_slots - set(funcs)),
    "top_mnemonics": dict(mn.most_common(40)),
    "all_mnemonics": sorted(mn),
    "unresolved_jmp_sites": [hex(a) for a in indirect_jmp],
}
with open(OUT, "w") as f:
    json.dump(res, f, indent=1)
with open(OUT.rsplit(".", 1)[0] + "_functions.tsv", "w") as f:
    for a in sorted(funcs):
        f.write(f"{a:08x}\t{funcs[a]}\n")
for k in ("text_bytes", "functions", "instructions", "distinct_mnemonics", "text_coverage", "jump_tables",
          "indirect_jmp_unresolved", "indirect_call", "import_call_sites", "imports_called", "x87_instructions",
          "decode_failures", "data_pointers_into_text", "data_pointers_mid_instruction", "immediate_pointers_into_text",
          "unaligned_pointers_to_code", "data_refs_followed", "tables_in_text", "reloc_stops", "rtti_slots"):
    print(f"{k}: {res[k]}")
print("imports by dll:", res["imports"]["by_dll"])
print("groups:", {g: c for g, c in groups.most_common() if g not in ("jump", "call", "ret", "branch_relative", "int")})
