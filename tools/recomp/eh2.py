#!/usr/bin/env python3
"""Every C++ EH and SEH control-flow target of the 25 lifted MP2 images, from the bytes of build/img (rebased).

Representation (MP1's, already in host/: win32.c RaiseException_/RtlUnwind_ set c->uw, lifted call sites return on a
foreign return address once it is set): a target the runtime reaches by address must be a lifted entry in the dispatch
table. Nothing else is needed, so this file only finds those addresses.

  cxx_stub    __ehhandler$: `mov eax, FuncInfo; jmp __CxxFrameHandler` (the SEH frame handler RaiseException calls)
  cxx_unwind  unwind-map action funclet (msvcr71 _CallSettingFrame calls it)
  cxx_catch   catch handler funclet (msvcr71 _CallSettingFrame calls it)
  cxx_cont    continuation a catch funclet returns in eax (msvcr71 _JumpToContinuation jumps to it)
  seh_filter  __except filter (_except_handler3 calls it)
  seh_finally __finally block, scope entry with filter 0 (_local_unwind2 calls it)
  seh_except  __except body (_except_handler3 jumps to it after the unwind)
  setjmp_ret  the address after a call to _setjmp/_setjmp3 (longjmp resumes there)

Two independent ways to find FuncInfo per image: A) walk every 4-aligned dword of every section for the magic
0x1993052[0-2] and validate the whole record (unwind map, try map, handler arrays); B) capstone on every
`B8 imm32` in .text followed by a jmp that resolves (IAT slot, import thunk or own export) to __CxxFrameHandler.

Outputs census/eh/funcinfo.tsv, census/eh/catch_funclets.tsv (every target, seeded or not), census/eh/scopetables.tsv,
census/eh/aux_continuations.txt (`addr<TAB>eh<TAB>image`, the targets not in census/fn: same first two columns as
census/fn/*_functions.tsv) and census/eh/summary.json.
Usage: python3 tools/recomp/eh2.py      (repo root; ~1 min, one core)
"""
import bisect, collections, json, os, struct, sys
import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone import x86

SKIP = {"binkw32.dll", "oleacc.dll"}
MAGIC = {0x19930520, 0x19930521, 0x19930522}
CXXFH = {"__CxxFrameHandler", "__CxxFrameHandler3"}
EH3 = {"_except_handler3", "_except_handler4"}
SETJMP = {"_setjmp", "_setjmp3"}
NORETURN = {"_CxxThrowException", "abort", "exit", "_exit", "ExitProcess", "_amsg_exit", "longjmp", "terminate",
            "?terminate@@YAXXZ", "_invalid_parameter_noinfo", "__CxxThrowException@8"}
OUT = "census/eh"
# msvcr71 __CxxFrameHandler's first 34 bytes (up to its first rel32 call): eax.dll links its own copy (libcmt), unnamed.
CXXFH_SIG = bytes.fromhex("558bec83ec04535657fc8945fc33c0505050ff75fcff7514ff7510ff750cff7508")
md = Cs(CS_ARCH_X86, CS_MODE_32)
md.detail = True


class Img:
    def __init__(self, name, m):
        self.name, self.file = name, m["file"]
        self.pe = pe = pefile.PE(m["image"])
        self.pe_path, self._lifter = m["image"], None
        self.base = pe.OPTIONAL_HEADER.ImageBase
        assert self.base == int(m["base"], 16), (name, hex(self.base))
        self.mem = bytes(pe.get_memory_mapped_image())
        t = next(s for s in pe.sections if s.Name.rstrip(b"\0") == b".text")
        al = pe.OPTIONAL_HEADER.SectionAlignment      # same .text bound as lift.py Lifter.t0/t1
        size = max(t.Misc_VirtualSize, min(t.SizeOfRawData, -(-t.Misc_VirtualSize // al) * al))
        self.t0, self.t1 = self.base + t.VirtualAddress, self.base + t.VirtualAddress + size
        self.secs = [(self.base + s.VirtualAddress, s.Misc_VirtualSize, s.Name.rstrip(b"\0").decode()) for s in pe.sections]
        self.iat = {}
        for e in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
            for i in e.imports:
                if i.name:
                    self.iat[i.address] = i.name.decode()
        self.exp = {}
        for s in getattr(getattr(pe, "DIRECTORY_ENTRY_EXPORT", None), "symbols", []):
            if s.name and not s.forwarder:
                self.exp[self.base + s.address] = s.name.decode()
        fn = f"census/fn/{os.path.basename(self.file)}_functions.tsv"
        self.census = {int(l.split()[0], 16): l.split()[1] for l in open(fn)}
        self.census_file = fn
        self._ins = {}

    def inimg(self, a): return self.base <= a < self.base + len(self.mem)
    def code(self, a): return self.t0 <= a < self.t1
    def u32(self, a): return struct.unpack_from("<I", self.mem, a - self.base)[0]
    def i32(self, a): return struct.unpack_from("<i", self.mem, a - self.base)[0]

    def insn(self, a):
        if a not in self._ins:
            self._ins[a] = next(md.disasm(self.mem[a - self.base:a - self.base + 16], a), None) if self.code(a) else None
        return self._ins[a]

    def resolve(self, t):
        """Name of the import/export a direct call/jmp target t reaches (own export, or `jmp [iat]` thunk)."""
        if t in self.exp:
            return self.exp[t]
        i = self.insn(t)
        if i and i.mnemonic == "jmp" and i.operands[0].type == x86.X86_OP_MEM and not i.operands[0].mem.base \
                and not i.operands[0].mem.index:
            return self.iat.get(i.operands[0].mem.disp & 0xffffffff)
        return None

    def target_name(self, i):
        """Name reached by a call/jmp instruction: through an IAT slot, a thunk or an own export."""
        if not i.operands:
            return None
        op = i.operands[0]
        if op.type == x86.X86_OP_MEM and not op.mem.base and not op.mem.index:
            return self.iat.get(op.mem.disp & 0xffffffff)
        if op.type == x86.X86_OP_IMM:
            return self.resolve(op.imm & 0xffffffff)
        return None


# ---- method A: FuncInfo by magic + full record validation --------------------------------------------------
def parse_funcinfo(im, a):
    """Validated FuncInfo at a, or (None, reason)."""
    try:
        magic, maxs, pun, ntry, ptry, nip, pip = struct.unpack_from("<7I", im.mem, a - im.base)
    except struct.error:
        return None, "truncated"
    if magic not in MAGIC:
        return None, "magic"
    if maxs > 0x4000 or ntry > 0x1000:
        return None, "counts"
    if nip or pip:
        return None, "ipmap"
    if maxs and not im.inimg(pun) or ntry and not im.inimg(ptry):
        return None, "pointers"
    unwind = []
    for s in range(maxs):
        to, act = struct.unpack_from("<iI", im.mem, pun + 8 * s - im.base)
        if not -1 <= to < s or act and not im.code(act):
            return None, f"unwind[{s}]"
        unwind.append((to, act))
    tries = []
    for k in range(ntry):
        lo, hi, ch, nc, ph = struct.unpack_from("<iiiII", im.mem, ptry + 20 * k - im.base)
        if not (0 <= lo <= hi < ch < max(maxs, 1)) or not 1 <= nc <= 256 or not im.inimg(ph):
            return None, f"try[{k}]"
        hs = []
        for h in range(nc):
            adj, ptype, disp, fn = struct.unpack_from("<IIiI", im.mem, ph + 16 * h - im.base)
            if not im.code(fn) or ptype and not im.inimg(ptype) and not ptype >> 28:
                return None, f"try[{k}].handler[{h}]"
            hs.append((adj, ptype, disp, fn))
        tries.append((lo, hi, ch, ph, hs))
    ext = [(a, 28), (pun, 8 * maxs), (ptry, 20 * ntry)] + [(t[3], 16 * len(t[4])) for t in tries]
    return dict(magic=magic, max_state=maxs, unwind=unwind, tries=tries, ext=ext), None


def table_walk(im):
    found, rejected = {}, collections.Counter()
    for s in im.pe.sections:
        lo = im.base + s.VirtualAddress
        raw = im.mem[s.VirtualAddress:s.VirtualAddress + s.Misc_VirtualSize]
        for o in range(0, len(raw) - 27, 4):
            if struct.unpack_from("<I", raw, o)[0] in MAGIC:
                fi, why = parse_funcinfo(im, lo + o)
                if fi:
                    found[lo + o] = fi
                else:
                    rejected[(lo + o, why)] += 1
    return found, rejected


# ---- method B: `mov eax, FuncInfo; jmp __CxxFrameHandler` stubs by capstone -------------------------------
def thunk_scan(im):
    stubs = {}
    text = im.mem[im.t0 - im.base:im.t1 - im.base]
    o = text.find(b"\xb8")
    while o >= 0:
        a = im.t0 + o
        nx = text[o + 5:o + 6]
        if nx in (b"\xe9", b"\xff", b"\xeb"):
            i1 = im.insn(a)
            i2 = im.insn(a + 5) if i1 and i1.size == 5 else None
            t2 = i2.operands[0].imm & 0xffffffff if i2 and i2.operands[0].type == x86.X86_OP_IMM else None
            if i2 and i2.mnemonic == "jmp" and (im.target_name(i2) in CXXFH or t2 and im.code(t2)
                                                 and im.mem[t2 - im.base:t2 - im.base + len(CXXFH_SIG)] == CXXFH_SIG):
                stubs[a] = i1.operands[1].imm & 0xffffffff
        o = text.find(b"\xb8", o + 1)
    return stubs


# ---- catch funclet -> continuation ------------------------------------------------------------------------
def funclet_returns(im, va, limit=3000):
    """eax constants reaching a `ret` from va; 'rethrow' if every path ends in a no-return call; 'open' paths."""
    conts, ends, todo, seen = set(), collections.Counter(), [(va, None)], set()
    while todo:
        a, eax = todo.pop()
        for _ in range(limit):
            if (a, eax) in seen:
                break
            seen.add((a, eax))
            i = im.insn(a)
            if i is None:
                ends["undecodable"] += 1
                break
            m = i.mnemonic
            ops = i.operands
            if m == "mov" and ops[0].type == x86.X86_OP_REG and ops[0].reg == x86.X86_REG_EAX:
                eax = ops[1].imm & 0xffffffff if ops[1].type == x86.X86_OP_IMM else None
            elif m == "call":
                if im.target_name(i) in NORETURN:
                    ends["noreturn"] += 1
                    break
                eax = None
            elif ops and ops[0].type == x86.X86_OP_REG and ops[0].reg == x86.X86_REG_EAX and m not in ("cmp", "test", "push"):
                eax = None
            if m == "ret":
                if eax is not None and im.code(eax):
                    conts.add(eax)
                else:
                    ends["ret_eax_unknown"] += 1
                break
            if m == "jmp":
                if ops[0].type == x86.X86_OP_IMM:
                    a = ops[0].imm & 0xffffffff
                    continue
                ends["indirect_jmp"] += 1
                break
            if m.startswith("j") and ops and ops[0].type == x86.X86_OP_IMM:
                todo.append((ops[0].imm & 0xffffffff, eax))
            a += i.size
        else:
            ends["limit"] += 1
    return conts, ends


# ---- SEH: _except_handler3 frames and scope tables -------------------------------------------------------
def seh_scan(im):
    eh3 = {a for a, n in im.iat.items() if n in EH3}          # push dword ptr [iat] is not used by VC7.1 prologues
    eh3_code = {a for a, n in im.exp.items() if n in EH3}
    text = im.mem[im.t0 - im.base:im.t1 - im.base]
    for o in range(0, len(text) - 6):
        if text[o] == 0xff and text[o + 1] == 0x25 and struct.unpack_from("<I", text, o + 2)[0] in eh3:
            eh3_code.add(im.t0 + o)
    if not eh3_code:
        return {}, {}, 0
    pat = {struct.pack("<BI", 0x68, h) for h in eh3_code}
    tables, prologs, other = {}, set(), 0
    for p in pat:
        o = text.find(p)
        while o >= 0:
            a = im.t0 + o
            if o >= 7 and text[o - 7:o - 5] == b"\x6a\xff" and text[o - 5] == 0x68:
                tables[struct.unpack_from("<I", text, o - 4)[0]] = ("frame", a - 7)
            elif text[o + 5:o + 11] == b"\x64\xa1\x00\x00\x00\x00":
                prologs.add(a)                                # __SEH_prolog: push eh3; mov eax, fs:[0]
            else:
                other += 1
            o = text.find(p, o + 1)
    for o in range(0, len(text) - 10):                        # push scopetable; call __SEH_prolog
        if text[o] == 0x68 and text[o + 5] == 0xe8:
            t = (im.t0 + o + 10 + struct.unpack_from("<i", text, o + 6)[0]) & 0xffffffff
            if t in prologs:
                tables[struct.unpack_from("<I", text, o + 1)[0]] = ("seh_prolog", im.t0 + o)
    starts = sorted(tables)
    out = {}
    for st in starts:
        if not im.inimg(st):
            continue
        ent = []
        for i in range(64):
            a = st + 12 * i
            if i and a in tables or not im.inimg(a + 11):
                break
            enc, filt, hand = struct.unpack_from("<III", im.mem, a - im.base)
            if not (enc == 0xffffffff or enc < i) or not im.code(hand) or filt and not im.code(filt):
                break
            ent.append((enc, filt, hand))
        out[st] = ent
    return out, tables, other


def setjmp_scan(im):
    rets = set()
    text = im.mem[im.t0 - im.base:im.t1 - im.base]
    for o in range(len(text) - 6):
        b = text[o]
        if b == 0xe8 or b == 0xff and text[o + 1] == 0x15:
            i = im.insn(im.t0 + o)
            if i and i.mnemonic == "call" and im.target_name(i) in SETJMP:
                rets.add((im.t0 + o + i.size, im.t0 + o))
    return rets


# ---- validation: decodes and sits on an instruction boundary ---------------------------------------------
def boundary(im, t, anchors, data_ends=(), owners=()):
    """'entry' if t is a census call/entry; else 'sweep@<anchor>' if a linear capstone sweep from one of the 8 nearest
    preceding anchors (census entries and other EH targets) lands exactly on t; else 'NO'."""
    i = im.insn(t)
    if i is None or im.mem[t - im.base:t - im.base + 2] in (b"\x00\x00", b"\xcc\xcc"):
        return "NO(decode)"
    if im.census.get(t) in ("call", "entry"):
        return "entry"
    if t in data_ends:
        return "after_eh_data"      # mfc71 keeps FuncInfo/unwind maps in .text: the stub starts where its map ends
    k = bisect.bisect_left(anchors, t)
    for a in reversed(anchors[max(0, k - 8):k]):
        while a < t:
            j = im.insn(a)
            if j is None:
                break
            a += j.size
        if a == t:
            return "sweep"
    # Fallback: the lifter's own recursive descent (lift.py Lifter.body) of the 4 census entries before t; t is a
    # boundary if it is one of their instructions, or a linear sweep from their nearest instruction lands on it.
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import lift
    if getattr(im, "_lifter", None) is None:
        im._lifter = lift.Lifter(im.pe_path, im.census)
    real = sorted(e for e, k in im.census.items() if k in ("call", "entry") and e < t)[-4:]
    # mfc71 splits functions into far chunks: also descend from where the owning stub is named (`mov eax/push offset stub`).
    for o in owners:
        pat, k = struct.pack("<I", o), 0
        while (k := im.mem.find(pat, k + 1)) > 0:
            if im.mem[k - 1] in (0x68, 0xb8) and im.code(im.base + k - 1):
                real.append(im.base + k - 1)
    starts = set()
    for e in real:
        try:
            starts.update(im._lifter.body(e)[0])
        except lift.Unsupported:
            pass
    if t in starts:
        return "lifter_body"
    for a in sorted((x for x in starts if x < t), reverse=True)[:8]:
        while a < t:
            j = im.insn(a)
            if j is None:
                break
            a += j.size
        if a == t:
            return "sweep_from_lifter_body"
    return "NO(boundary)"


def main():
    man = json.load(open("census/images.json"))
    os.makedirs(OUT, exist_ok=True)
    fi_rows, tgt_rows, st_rows, aux, summary = [], [], [], [], {}
    for name, m in man["images"].items():
        if name in SKIP:
            continue
        im = Img(name, m)
        A, rej = table_walk(im)
        B = thunk_scan(im)
        bset = set(B.values())
        targets = collections.defaultdict(set)     # addr -> kinds
        owners = collections.defaultdict(set)      # addr -> the code that makes it reachable (stub, scope-table push, setjmp call)
        conts_from = collections.defaultdict(set)
        ends_all = collections.Counter()
        data_ends = set()
        refs = {a: im.mem.count(struct.pack("<I", a)) for a in A}   # absolute references anywhere in the mapped image
        live = {a for a in A if refs[a]}
        by_fi = collections.defaultdict(list)
        for stub, fi in B.items():
            targets[stub].add("cxx_stub")
            owners[stub].add(stub)
            by_fi[fi].append(stub)
        for a, fi in sorted(A.items()):
            data_ends.update(x + n for x, n in fi["ext"])
            nun = sum(1 for _, act in fi["unwind"] if act)
            nh = sum(len(t[4]) for t in fi["tries"])
            stubs = by_fi.get(a, [])
            fi_rows.append(f"{name}\t{a:08x}\t{fi['magic']:08x}\t{fi['max_state']}\t{len(fi['tries'])}\t{nun}\t{nh}\t"
                           f"{refs[a]}\t{'live' if a in live else 'dead(0 refs)'}\t{','.join(f'{s:08x}' for s in stubs) or '-'}")
            if a not in live:
                continue
            for _, act in fi["unwind"]:
                if act:
                    targets[act].add("cxx_unwind")
                    owners[act].update(stubs)
            for lo, hi, ch, ph, hs in fi["tries"]:
                for adj, ptype, disp, fn in hs:
                    targets[fn].add("cxx_catch")
                    owners[fn].update(stubs)
                    conts, ends = funclet_returns(im, fn)
                    ends_all.update(ends)
                    for c in conts:
                        targets[c].add("cxx_cont")
                        owners[c].update(stubs)
                        conts_from[c].add(fn)
                    if not conts:
                        ends_all["catch_no_cont"] += 1
        sts, frames, other = seh_scan(im)
        nscope = 0
        for st, ent in sorted(sts.items()):
            st_rows.append(f"{name}\t{st:08x}\t{frames[st][0]}\t{frames[st][1]:08x}\t{len(ent)}")
            data_ends.add(st + 12 * len(ent))
            for enc, filt, hand in ent:
                nscope += 1
                if filt:
                    targets[filt].add("seh_filter")
                    targets[hand].add("seh_except")
                    owners[filt].add(frames[st][1])
                else:
                    targets[hand].add("seh_finally")
                owners[hand].add(frames[st][1])
        for r, site in setjmp_scan(im):
            targets[r].add("setjmp_ret")
            owners[r].add(site)
        anchors = sorted(set(im.census) | set(targets) | {d for d in data_ends if im.code(d)})
        kinds_n, missing, bad = collections.Counter(), collections.Counter(), []
        for t in sorted(targets):
            ks = ",".join(sorted(targets[t]))
            b = boundary(im, t, anchors, data_ends, owners.get(t, ()))
            seeded = im.census.get(t, "-")
            for k in targets[t]:
                kinds_n[k] += 1
                if seeded == "-":
                    missing[k] += 1
            if b.startswith("NO"):
                bad.append(f"{t:08x}:{ks}:{b}")
            via = ",".join(f"{f:08x}" for f in sorted(conts_from.get(t, ())))
            own = ",".join(f"{f:08x}" for f in sorted(owners.get(t, ())))
            # cxx targets are owned by their __ehhandler stub (an entry or not); SEH/setjmp targets by a mid-function site
            own_seeded = ("yes" if any(o in im.census for o in owners.get(t, ())) else "no") \
                if targets[t] & {"cxx_stub", "cxx_unwind", "cxx_catch", "cxx_cont"} else "n/a(site)"
            tgt_rows.append(f"{name}\t{t:08x}\t{ks}\t{seeded}\t{b}\t{via or '-'}\t{own}\t{own_seeded}")
            if seeded == "-":
                aux.append(f"{t:08x}\teh\t{name}")
        summary[name] = dict(
            funcinfo_table_walk=len(A), funcinfo_table_walk_live=len(live), funcinfo_thunk_scan=len(bset), stubs=len(B),
            both=len(set(A) & bset), live_eq_thunk=live == bset,
            table_only=[f"{a:08x}:refs={refs[a]}" for a in sorted(set(A) - bset)],
            thunk_only=[f"{a:08x}" for a in sorted(bset - set(A))],
            magic_rejected=[f"{a:08x}:{w}" for (a, w) in sorted(rej)],
            scope_tables=len(sts), scope_entries=nscope, eh3_push_unclassified=other,
            targets=len(targets), by_kind=dict(kinds_n), missing_from_census=dict(missing),
            missing_total=sum(1 for t in targets if t not in im.census),
            bad_targets=bad, funclet_ends=dict(ends_all))
        s = summary[name]
        print(f"{name}: FuncInfo walk {s['funcinfo_table_walk']} (live {len(live)}) thunk {s['funcinfo_thunk_scan']} "
              f"both {s['both']} live==thunk {s['live_eq_thunk']} | "
              f"scope tables {s['scope_tables']} ({nscope} entries) | targets {len(targets)} valid "
              f"{len(targets) - len(bad)} of {len(targets)} | missing seeds {s['missing_total']} {dict(missing)}", flush=True)
    hdr = "# image\tfuncinfo\tmagic\tmax_state\tn_try\tn_unwind_actions\tn_catch_handlers\tabs_refs\tstatus\tstubs\n"
    open(f"{OUT}/funcinfo.tsv", "w").write(hdr + "\n".join(fi_rows) + "\n")
    open(f"{OUT}/catch_funclets.tsv", "w").write("# image\taddr\tkinds\tcensus_kind(- = missing)\tboundary\tcont_from_catch\towners\towner_in_census\n"
                                                + "\n".join(tgt_rows) + "\n")
    open(f"{OUT}/scopetables.tsv", "w").write("# image\tscopetable\tform\tref_at\tentries\n" + "\n".join(st_rows) + "\n")
    open(f"{OUT}/aux_continuations.txt", "w").write("\n".join(aux) + "\n")
    json.dump(summary, open(f"{OUT}/summary.json", "w"), indent=1)
    print(f"TOTAL targets {len(tgt_rows)}, missing seeds {len(aux)}")


if __name__ == "__main__":
    main()
