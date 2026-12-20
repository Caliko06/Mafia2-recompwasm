#!/usr/bin/env python3
"""Max Payne 2: lift every function of the 25 lifted guest images (census/images.json) to C in build/gen, then compile.
binkw32.dll and oleacc.dll are mapped by the loader but never lifted (host HLE).

build/gen/<image>_NNN.c  lifted functions, in chunks
build/gen/funcs.h        prototypes
build/gen/table.c        sorted guest address -> function table for rn_call (all images in one table)
build/gen/image_tables.c loader tables (tools/recomp/images2.py)
census/lift_report.json  counts per image: functions, traps by reason
Usage: [RN_JOBS=n] [RN_RELIFT=1] python3 tools/recomp/build.py [native|lift|web]   (default: native, 4 jobs). Run images2.py and frontend.py first.
Web: host -O3, cold DLLs -Oz, hot guest images -O2 (RN_WEBHOT=-O3 to compare). RN_PROF=1 keeps function names for CPU profiles.
"""
import collections, concurrent.futures, glob, hashlib, inspect, json, multiprocessing as mp, os, re, shutil, subprocess, sys
sys.path.insert(0, os.path.dirname(__file__))
from lift import Lifter, Unsupported
import patches

CHUNK_INSNS = 60000         # lifted instructions per C file (compile parallelism)
GEN = "build/gen"
def default_jobs():
    """Workers = min(cores - 1, free RAM / 512 MB), overriding the old flat 4 when RAM allows.
    Measured 2026-12-09 on 16 GB M4: cold emcc -O2 jobs=4->9 sped up 1.42-1.6x (peak 1.7-1.8 GB RSS);
    largest lift (maxpayne2.exe, 11242 funcs) jobs=4->9: 2.66->2.08 s (peak 1.75->1.99 GB, byte-identical).
    RN_JOBS always takes precedence."""
    n = max(2, (os.cpu_count() or 4) - 1)
    try:
        out = subprocess.run(["vm_stat"], capture_output=True, text=True).stdout
        pg = os.sysconf("SC_PAGESIZE")
        pages = {}
        for l in out.splitlines()[1:]:
            if ":" in l:
                k, v = l.split(":", 1)
                pages[k.strip()] = int(v.strip().rstrip(".") or 0)
        free = (pages.get("Pages free", 0) + pages.get("Pages inactive", 0) + pages.get("Pages speculative", 0)) * pg
        n = min(n, int(free // (512 << 20)))
    except (OSError, ValueError):
        pass
    return max(4, n)


JOBS = int(os.environ.get("RN_JOBS", 0)) or default_jobs()
# Lift stamp: a build whose lift inputs are unchanged since the last lift reuses build/gen (RN_RELIFT=1 or `build.py lift` forces it).
STAMP = f"{GEN}/lift.stamp"
STAMP_IN = ["tools/recomp/lift.py", "tools/recomp/patches.py", "tools/recomp/frontend.py", "tools/recomp/images2.py", "census/images.json"]
SKIP = {"binkw32.dll", "oleacc.dll"}   # pre-agreed: Bink movies and accessibility are host HLE, never lifted
STAMP_ENV = ("RN_LIFT_PROBES", "RN_LIFT_TRACE")     # both change the lifted C
MAN = json.load(open("census/images.json"))
L = FUNCS = None


def functions(name):
    f = {int(l.split()[0], 16): l.split()[1] for l in open(f"census/fn/{name}_functions.tsv")}
    # C++ EH funclets, catch continuations, SEH filters/handlers and setjmp returns census/fn lacks (tools/recomp/eh2.py).
    # Kind "eh": a lifted entry in the dispatch table, never a call boundary (lift.py is_func), like "data" but never dropped.
    # census/eh/snap_continuations.txt: the return addresses host/snap.c resumes through after a restore (docs/snapshot.md);
    # a file of its own because eh2.py rewrites aux_continuations.txt.
    for path in ("census/eh/aux_continuations.txt", "census/eh/snap_continuations.txt"):
        for l in open(path):
            a, kind, image = l.split()
            if image == name:
                f.setdefault(int(a, 16), kind)
    return f


def init(name):
    global L, FUNCS
    FUNCS = functions(name)
    L = Lifter(MAN["images"][name]["image"], FUNCS)
    # RN_LIFT_TRACE=<image,...>: rn_trace_step before every instruction of these images (host/difftrace.c).
    L.trace = name in os.environ.get("RN_LIFT_TRACE", "").split(",")


def work(e):
    try:
        src = L.lift(e, set(FUNCS))
        cover = [(a, i.size) for a, i in L.body(e)[0].items()] if FUNCS[e] != "data" else []
        return e, src, L.info, cover, None
    except Unsupported as x:
        return e, None, None, [], str(x)


def write_if_changed(path, text):
    if os.path.exists(path) and open(path).read() == text:
        return
    open(path, "w").write(text)


def lift_image(name):
    funcs = functions(name)
    with mp.Pool(JOBS, initializer=init, initargs=(name,)) as pool:
        res = pool.map(work, sorted(funcs), chunksize=64)
    # A data pointer that lands inside an instruction of real code is not a code start.
    inside = set()
    for e, src, info, cover, err in res:
        for a, n in cover:
            inside.update(range(a + 1, a + n))
    traps, failed, dropped, out = collections.Counter(), {}, 0, []
    for e, src, info, cover, err in res:
        if err:
            failed[hex(e)] = err
            continue
        if funcs[e] == "data" and e in inside:
            dropped += 1
            continue
        out.append((e, src))
        for t in info["traps"]:
            traps[t.split(" 0x")[0]] += 1
    return out, dict(functions=len(out), data_seeds_inside_instructions=dropped, failed=failed,
                     trap_sites_by_reason=dict(traps.most_common()))


def lift_stamp():
    h = hashlib.sha256(repr((CHUNK_INSNS, [os.environ.get(k, "") for k in STAMP_ENV])).encode())
    for fn in (functions, init, lift_image, lift_all):      # the emitter (funcs.h, table.c, the split): changing it must reach build/gen; the rest of build.py need not
        h.update(inspect.getsource(fn).encode())
    for f in STAMP_IN + sorted(glob.glob("census/fn/*")) + sorted(glob.glob("build/img/*")) + sorted(glob.glob("census/eh/*_continuations.txt")):
        h.update(f.encode())
        h.update(open(f, "rb").read())
    return h.hexdigest()


def gen_sources():
    return sorted(f"{GEN}/{f}" for f in os.listdir(GEN) if re.search(r"_\d{3}\.c$", f))


def lift_all(force=False):
    os.makedirs(GEN, exist_ok=True)
    stamp = lift_stamp()
    if not force and os.environ.get("RN_RELIFT") in (None, "", "0") and os.path.exists(STAMP) and open(STAMP).read() == stamp \
            and os.path.exists(f"{GEN}/table.c") and gen_sources():
        print(f"lift inputs unchanged ({STAMP}): reusing {GEN}")
        return gen_sources()
    if os.path.exists(STAMP):
        os.remove(STAMP)
    allout, rep, files = [], {"patches": [f"{p['addr']:#x}" for p in patches.active()]}, []
    for name in MAN["images"]:
        if name in SKIP:
            continue
        out, r = lift_image(name)
        rep[name] = r
        allout += out
        stem = name.replace(".", "_")
        k, part, n = 0, [], 0
        for e, src in out:
            part.append(src)
            n += src.count(";")
            if n >= CHUNK_INSNS:
                files.append((f"{GEN}/{stem}_{k:03d}.c", part)); k, part, n = k + 1, [], 0
        if part:
            files.append((f"{GEN}/{stem}_{k:03d}.c", part))
        print(f"{name}: lifted {r['functions']}, dropped {r['data_seeds_inside_instructions']} false data seeds, "
              f"failed {len(r['failed'])}, trap sites {sum(r['trap_sites_by_reason'].values())}")
    allout.sort()
    import lift as _lift
    write_if_changed(f"{GEN}/funcs.h", '#pragma once\n#define RN_LIFTED\n' + _lift.PROLOGUE + "".join(f"void f_{e:x}(Ctx *c);\n" for e, _ in allout))
    for path, part in files:
        write_if_changed(path, '#include "funcs.h"\n' + "\n".join(part))
    keep = {p for p, _ in files}
    for f in os.listdir(GEN):           # chunks of an older split
        if re.search(r"_\d{3}\.c$", f) and f"{GEN}/{f}" not in keep and f not in ("table.c", "image_tables.c"):
            os.remove(f"{GEN}/{f}")
    write_if_changed(f"{GEN}/table.c", '#include "funcs.h"\n'
                     f"const uint32_t rn_fn_count = {len(allout)};\n"
                     "const uint32_t rn_fn_addr[] = {" + ",".join(f"0x{e:x}" for e, _ in allout) + "};\n"
                     "void (*const rn_fn_ptr[])(Ctx *) = {" + ",".join(f"f_{e:x}" for e, _ in allout) + "};\n"
                     + patches.c_table())
    json.dump(rep, open("census/lift_report.json", "w"), indent=1)
    open(STAMP, "w").write(stamp)
    print(f"total lifted functions: {len(allout)} in {len(files)} files")
    return [p for p, _ in files]


# MP2 host (ported from Max Payne 1 host/, MP2 deltas from ref/rv4102/host, see host/NOTICE).
HOST = ["host/main.c", "host/dispatch.c", "host/win32.c", "host/user32.c", "host/threads.c", "host/cpu.c",
        "host/files.c", "host/input.c", "host/gpu.c", "host/images.c", "host/sm1.c", "host/dinput8.c", "host/dsound.c",
        "host/gdi32.c", "host/d3d8.c", "host/ffp.c", "host/win32_mp2.c", "host/bink.c", "host/snap.c", "host/fast_driver.c", "host/fast_phys.c", "host/widescreen.c", "host/cheats.c"]


# Lifted functions the host replaces with native C (host/fast_*.c declares each as f_<va>_lifted, its fallback): the
# chunk that defines one is compiled from a private copy (<dir>/repl/) with the definition renamed f_<va>_lifted, so direct
# calls from every chunk and the function table link to the host's f_<va>. build/gen stays the native lift's alone.
def host_replaced():
    out = set()
    for p in sorted(glob.glob("host/fast_*.c")):
        for m in re.findall(r"^void f_([0-9a-f]+)_lifted\(Ctx \*c\);", open(p).read(), re.M):
            out.add(int(m, 16))
    return sorted(out)


def replaced_sources(srcs, d):
    os.makedirs(d, exist_ok=True)
    out, left = [], set(host_replaced())
    for s in srcs:
        text = open(s).read() if left else ""
        hits = [e for e in sorted(left) if f"void f_{e:x}(Ctx *c) {{\n" in text]
        for e in hits:
            text = text.replace(f"void f_{e:x}(Ctx *c) {{\n", f"void f_{e:x}_lifted(Ctx *c) {{\n", 1)
            left.discard(e)
        if hits:
            copy = os.path.join(d, os.path.basename(s))
            write_if_changed(copy, text)
            out.append(copy)
        else:
            out.append(s)
    if left:
        sys.exit("host/fast_driver.c: no lifted function at " + ",".join(f"{e:#x}" for e in sorted(left)))
    return out


def compile_native(srcs):
    srcs = replaced_sources(srcs, "build/obj/repl") + [f"{GEN}/table.c"]
    os.makedirs("build/obj", exist_ok=True)
    flags = ["-O1", "-w", "-Ihost", f"-I{GEN}", "-fno-strict-aliasing"]
    hflags = ["-O1", "-g", "-Wall", "-Wno-unused-function", "-ffp-contract=off", "-Ihost", f"-I{GEN}"]
    hdr = max(os.path.getmtime(p) for p in ("host/rt.h", f"{GEN}/funcs.h") if os.path.exists(p))
    hhdr = max(os.path.getmtime(p) for p in [*glob.glob("host/*.h"), f"{GEN}/funcs.h"] if os.path.exists(p))
    jobs = []
    for s in srcs:
        o = "build/obj/" + os.path.basename(s)[:-2] + ".o"
        if not os.path.exists(o) or os.path.getmtime(o) < max(os.path.getmtime(s), hdr):
            jobs.append(["clang", *flags, "-c", s, "-o", o])
    hsrcs = [*HOST, f"{GEN}/image_tables.c"]
    hobjs = []
    if not os.environ.get("RN_GEN_ONLY"):
        for s in hsrcs:
            o = "build/obj/host_" + os.path.basename(s)[:-2] + ".o"
            hobjs.append(o)
            if not os.path.exists(o) or os.path.getmtime(o) < max(os.path.getmtime(s), hhdr):
                sf = ["-O2", *hflags[1:]] if s == "host/fast_phys.c" else (["-O3", *hflags[1:]] if s.startswith("host/fast_") else hflags)
                jobs.append(["clang", *sf, "-c", s, "-o", o])
    run_jobs(jobs)
    if os.environ.get("RN_GEN_ONLY"):
        return
    objs = ["build/obj/" + os.path.basename(s)[:-2] + ".o" for s in srcs]
    if jobs or not os.path.exists("build/maxpayne2"):
        subprocess.run(["clang", "-O1", "-g", *hobjs, *objs, "-lm", "-lpthread", "-o", "build/maxpayne2"], check=True)
        print("built build/maxpayne2")
    else:
        print("native up to date: build/maxpayne2")


# Web (Chrome, WebGPU): same lifted C and host under emcc (MP1 compile_web, ~/maxpayne-re tools/recomp/build.py).
# Objects in build/wobj, output build/web/maxpayne2.{js,wasm}; web/ holds the page. Gen chunks -O2 (MP1 WEB_OPT:
# 5.8 s per chunk vs 4.3 s at -O1, 0.50 vs 0.74 MB of wasm, measured 2026-12-08), host -O3.
# Dev link RN_WEBLINK=-O1 skips binaryen's whole-module pass (MP1 ships -Oz: 146 -> 110 MB raw).
WEB_OPT = os.environ.get("RN_WEBOPT", "-O2")
# Profile-hot guest DLLs in 03_First_Hospital (~78% of active WASM CPU): RN_WEBHOT=-O3 compiles them at -O3 (default WEB_OPT).
WEB_HOT_OPT = os.environ.get("RN_WEBHOT", WEB_OPT)
WEB_HOT_PRE = ("e2_d3d8_driver_mfc_dll_", "e2mfc_dll_", "x_gameobjectsmfc_dll_", "x_physicalsimulationmfc_dll_",
               "msvcr71_dll_", "kf2mfc_dll_", "psyslibmfc_dll_", "t_graphmfc_dll_", "x_levelruntimemfc_dll_")
WEB_LINK_OPT = os.environ.get("RN_WEBLINK", "-O1")
# RN_WEBOUT=build/web_<name>: a private output for one agent on the shared checkout. Host objects go to <out>/obj, gen
# chunks stay shared in build/wobj (they change only on a relift). web/serve.py reads the same variable for /out/.
WEB_OUT = os.environ.get("RN_WEBOUT", "build/web")
WEB_HOST_OBJ = "build/wobj" if WEB_OUT == "build/web" else WEB_OUT + "/obj"
WEB_EXPORTS = "_main,_free,_rn_gpu_mailbox,_rn_input_ring,_rn_audio_ring,_rn_telem_addr,_rn_sound_report,_rn_snap_buf,_rn_snap_stage,_rn_prefetch_buf,_rn_prefetch_go,_rn_cheat_box"


# Landmark counters for the web ladder (host/dispatch.c landmark: 1st, 10th, 100th... call of each entry), the same line
# lift.py emits under RN_LIFT_PROBES, put into private copies of the chunks (build/wobj/probe/): build/gen keeps one
# writer (the native lift) and its lift stamp. Default: build/run.sh's entry 0x4d34f0, AfxWinMain, Run, frame 0x4028a0.
WEB_PROBES = [int(x, 16) for x in os.environ.get("RN_WEB_PROBES", "4d34f0,12c32f6f,403f70,4028a0").split(",") if x]


def web_probe_sources(srcs):
    os.makedirs("build/wobj/probe", exist_ok=True)
    out, left = [], set(WEB_PROBES)
    for s in srcs:
        text = open(s).read() if left else ""
        hits = [e for e in sorted(left) if f"void f_{e:x}(Ctx *c) {{\n" in text]
        for e in hits:
            head = f"void f_{e:x}(Ctx *c) {{\n"
            if f"{head}rn_probe(c,0x{e:x}u);" not in text:
                text = text.replace(head, f"{head}rn_probe(c,0x{e:x}u);\n", 1)
            left.discard(e)
        if hits:
            copy = "build/wobj/probe/" + os.path.basename(s)
            write_if_changed(copy, text)
            out.append(copy)
        else:
            out.append(s)
    if left:
        sys.exit("RN_WEB_PROBES: no lifted function at " + ",".join(f"{e:#x}" for e in sorted(left)))
    print("web probes: " + ",".join(f"{e:#x}" for e in WEB_PROBES))
    return out


def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _hash_files(paths):
    h = hashlib.sha256()
    for p in paths:
        b = p.encode()
        h.update(len(b).to_bytes(4, "little") + b)
        d = _sha256_file(p).encode()
        h.update(len(d).to_bytes(4, "little") + d)
    return h.hexdigest()


def _compiler_id(cc):
    resolved = os.path.realpath(shutil.which(cc) or cc)
    h = hashlib.sha256()
    b = resolved.encode()
    h.update(len(b).to_bytes(4, "little") + b)
    if os.path.isfile(resolved):
        d = _sha256_file(resolved).encode()
        h.update(len(d).to_bytes(4, "little") + d)
    r = subprocess.run([cc, "--version"], capture_output=True, text=True)
    ver = (r.stdout if r.returncode == 0 else "").encode()
    h.update(len(ver).to_bytes(4, "little") + ver)
    return h.hexdigest()


def web_iter_self_sources(srcs, min_lines=350):
    """Lower heavy direct self-recursion (e.g. f_4aca40 depth 337 on 21_The_Manor) to an O(1) iterative goto loop.

    All guest frame state already lives on c->mem[esp], so flattening direct self-calls preserves bit-exact x86
    semantics while keeping native WASM worker stacks under WebKit/Safari JSC's 512 KB limit.
    """
    fn_re = re.compile(r"^void (f_([0-9a-f]+))\(Ctx \*c\) \{\n", re.M)
    os.makedirs("build/wobj/iter", exist_ok=True)
    out, nfn, nch = [], 0, 0
    for s in srcs:
        text = open(s).read()
        ms = list(fn_re.finditer(text))
        parts, pos, ch = [], 0, 0
        for i, m in enumerate(ms):
            start = m.start()
            end = ms[i + 1].start() if i + 1 < len(ms) else len(text)
            body = text[start:end]
            name, va = m.group(1), m.group(2)
            if f"\n{name}(c);\n" not in body or body.count("\n") < min_lines or f"\nL{va}:;" not in body or "rn_probe(" in body:
                parts.append(text[pos:end]); pos = end; continue
            call_pat = re.compile(
                r"CHK\(esp-4,4,(0x[0-9a-f]+u?)\); esp-=4; st\(c,esp,0x([0-9a-f]+)u,4\); (.*?)c->r\[0\]=eax;[^\n]*\n"
                rf"{re.escape(name)}\(c\);\n"
                r"[^\n]*if \(c->halt\) return; if \(c->ret!=0x([0-9a-f]+)u\) \{ if \(c->uw\) return; TRAP\((0x[0-9a-f]+u?),\"return address changed\"\); \}\n"
            )
            rets, ok = [], True
            def repl(cm):
                nonlocal ok
                at, nxt, pre_save, nxt2 = cm.group(1), cm.group(2), cm.group(3), cm.group(4)
                if nxt != nxt2 or f"\nL{nxt}:;" not in body:
                    ok = False
                    return cm.group(0)
                rets.append((at, nxt))
                # Preserve any pre-save x87 flush (lift.py fx mode) before looping back to L{va}.
                return f"CHK(esp-4,4,{at}); esp-=4; st(c,esp,0x{nxt}u,4); {pre_save}_rd++; goto L{va};\n"
            nb = call_pat.sub(repl, body)
            done_m = re.search(r"\ndone: (.*?)(c->r\[0\]=eax;[^\n]+?) return;\n", nb) if rets and ok else None
            if not done_m or f"\n{name}(c);\n" in nb:
                parts.append(text[pos:end]); pos = end; continue
            fx_pre, save = done_m.group(1), done_m.group(2)
            fx_rst = "ftd=99u; " if "ftd" in fx_pre else ""
            uniq = list(dict.fromkeys(nxt for _, nxt in rets))
            if len(uniq) == 1:
                at0, nxt0 = rets[0]
                drep = f"\ndone: {fx_pre}{fx_rst}if (_rd) {{ _rd--; if (c->ret==0x{nxt0}u) goto L{nxt0}; if (c->uw) {{ {save} return; }} TRAP({at0},\"return address changed\"); }} {save} return;\n"
            else:
                cases = " ".join(f"case 0x{nx}u: goto L{nx};" for nx in uniq)
                drep = f"\ndone: {fx_pre}{fx_rst}if (_rd) {{ _rd--; switch (c->ret) {{ {cases} default: if (c->uw) {{ {save} return; }} TRAP(0x{va}u,\"return address changed\"); }} }} {save} return;\n"
            hdr_ins = "uint32_t _rd=0;\n"
            nb = nb[:done_m.start()] + drep + nb[done_m.end():]
            nb = nb.replace(m.group(0), m.group(0) + hdr_ins, 1)
            parts.append(text[pos:start] + nb); pos = end; ch += 1
        if ch:
            parts.append(text[pos:])
            copy = "build/wobj/iter/" + os.path.basename(s)
            write_if_changed(copy, "".join(parts))
            out.append(copy)
            nfn += ch; nch += 1
        else:
            out.append(s)
    if nfn:
        print(f"web iter-self: flattened {nfn} self-recursive functions across {nch} chunks (O(1) JSC stack)")
    return out


def _web_transform_sources(srcs, l_stamp, check=None):
    """Cache probe/iter-self/replaced source rewrites by content key + output SHA-256 (skips 1.2s regex scan when unchanged)."""
    xfile = "build/wobj/xform.json"
    key_h = hashlib.sha256()
    for part in (
        "v1", l_stamp or "", repr(WEB_PROBES), repr(host_replaced()), repr(srcs),
        inspect.getsource(web_probe_sources), inspect.getsource(web_iter_self_sources), inspect.getsource(replaced_sources),
    ):
        b = part.encode()
        key_h.update(len(b).to_bytes(4, "little") + b)
    key = key_h.hexdigest()
    if os.path.exists(xfile):
        try:
            cached = json.load(open(xfile))
            if cached.get("key") == key and len(cached.get("srcs", [])) == len(srcs):
                digests = cached.get("digests", {})
                if all(os.path.exists(p) for p in digests):
                    with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, JOBS)) as ex:
                        got = dict(zip(digests.keys(), ex.map(_sha256_file, digests.keys())))
                    if got == digests:
                        return cached["srcs"]
        except (OSError, ValueError, KeyError):
            pass
    out = replaced_sources(web_iter_self_sources(web_probe_sources(srcs)), "build/wobj/repl")
    if check is None:
        os.makedirs("build/wobj", exist_ok=True)
        src_set = set(srcs)
        mod = [p for p in out if p not in src_set]
        with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, JOBS)) as ex:
            digests = dict(zip(mod, ex.map(_sha256_file, mod)))
        write_if_changed(xfile, json.dumps({"key": key, "srcs": out, "digests": digests}))
    return out


def compile_web(srcs, check=None, l_stamp=None):
    # check = a directory holding the served maxpayne2.js/.wasm: compile nothing, exit 1 unless every object, the link and that
    # directory's files match the stamps below (tools/ship.sh refuses a stale engine; `build.py web-check [dir]`).
    if l_stamp is None:
        l_stamp = lift_stamp()
    srcs = _web_transform_sources(srcs, l_stamp, check=check) + [f"{GEN}/table.c", f"{GEN}/image_tables.c"] + HOST
    os.makedirs("build/wobj", exist_ok=True)
    os.makedirs(WEB_HOST_OBJ, exist_ok=True)
    wobj = lambda s: ("build/wobj/" if s not in HOST else WEB_HOST_OBJ + "/") + os.path.basename(s)[:-2] + ".o"
    flags = ["-w", "-Ihost", f"-I{GEN}", "-fno-strict-aliasing", "-pthread"]
    # Content-addressed stamps (v2): compiler identity + cflags + header hash + source hash + output .o hash.
    # Zero mtime trust: touching headers/sources is a no-op (<0.5 s), while tampered .o or toolchain changes rebuild.
    cc_id = _compiler_id("emcc")
    gen_hash = _hash_files(["host/rt.h", f"{GEN}/funcs.h"])
    host_hash = _hash_files(sorted(glob.glob("host/*.h")) + [f"{GEN}/funcs.h"])
    objs_all = [wobj(s) for s in srcs]
    to_hash = list(dict.fromkeys([*srcs, *(o for o in objs_all if os.path.exists(o))]))
    with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, JOBS)) as ex:
        fhash = dict(zip(to_hash, ex.map(_sha256_file, to_hash)))
    jobs, pending, obj_hashes = [], {}, {}
    for s, o in zip(srcs, objs_all):
        bn = os.path.basename(s)
        opt = "-O2" if s == "host/fast_phys.c" else ("-O3" if s in HOST else (WEB_HOT_OPT if bn.startswith(WEB_HOT_PRE) else WEB_OPT))
        cflags = [opt, *flags]
        if s in HOST:       # _GNU_SOURCE: musl declares strcasestr (host/win32.c) only with it
            cflags += ["-ffp-contract=off", "-D_GNU_SOURCE"]
            if s in ("host/d3d8.c", "host/fast_driver.c", "host/fast_phys.c"):
                cflags.append("-msimd128")
        stamp = o + ".flags"
        hh = host_hash if s in HOST else gen_hash
        cflag_str = " ".join(cflags)
        src_h = fhash[s]
        parts = open(stamp).read().split("\x1f") if os.path.exists(stamp) else []
        fresh = (o in fhash and len(parts) == 6
                 and parts[0] == "v2" and parts[1] == cc_id and parts[2] == cflag_str
                 and parts[3] == hh and parts[4] == src_h and fhash[o] == parts[5])
        if fresh:
            obj_hashes[o] = parts[5]
        else:
            if check is None:
                write_if_changed(stamp, "")
            pending[o] = (cc_id, cflag_str, hh, src_h)
            jobs.append(["emcc", *cflags, "-c", s, "-o", o])
    if check is not None and jobs:
        sys.exit(f"STALE: {len(jobs)} objects differ from their sources, headers or flags (first: {', '.join(os.path.basename(j[-1]) for j in jobs[:4])}): rebuild")
    run_jobs(jobs)
    for j in jobs:      # only after every compile succeeded; record actual output .o digest
        o = j[-1]
        oh = _sha256_file(o)
        obj_hashes[o] = oh
        open(o + ".flags", "w").write("\x1f".join(["v2", *pending[o], oh]))
    if os.environ.get("RN_GEN_ONLY"):
        return
    objs = [wobj(s) for s in srcs]
    os.makedirs(WEB_OUT, exist_ok=True)
    # main() runs in a worker (PROXY_TO_PTHREAD) so guest threads and waits may block; game files are read with
    # synchronous XHR range requests from the workers (host/files.c web_read) against tools/serve.py.
    link_cmd = ["emcc", WEB_LINK_OPT, "-pthread", "-Ihost", f"-I{GEN}", *objs, "-o", f"{WEB_OUT}/maxpayne2.js",
                *(["--profiling-funcs"] if os.environ.get("RN_PROF") not in (None, "", "0") else []),
                "-sINITIAL_MEMORY=256MB", "-sALLOW_MEMORY_GROWTH=1", "-sMAXIMUM_MEMORY=1920MB",
                "-sINCOMING_MODULE_JS_API=ENVIRONMENT,arguments,canvas,instantiateWasm,locateFile,noExitRuntime,noInitialRun,onAbort,onExit,onRuntimeInitialized,postRun,preInit,preRun,print,printErr,setStatus,thisProgram,wasm,wasmMemory",
                "-sSTACK_SIZE=4MB", "-sDEFAULT_PTHREAD_STACK_SIZE=4MB",
                "-sPROXY_TO_PTHREAD=1", "-sPTHREAD_POOL_SIZE=Module.rnPool||8",
                "-sEXIT_RUNTIME=1", "-sERROR_ON_UNDEFINED_SYMBOLS=1",
                "-sMODULARIZE=1", "-sEXPORT_NAME=MaxPayne2", "-sEXPORTED_RUNTIME_METHODS=FS,ENV,HEAPU8,HEAP32,HEAPU32,HEAPF64",
                f"-sEXPORTED_FUNCTIONS={WEB_EXPORTS}",
                "-sFORCE_FILESYSTEM=1", "-sENVIRONMENT=web,worker"]
    # Skip link only when compiler, link argv, every object hash, and both output file hashes match verbatim.
    lh = hashlib.sha256()
    for item in (cc_id, repr([c for c in link_cmd if c not in objs])):
        b = item.encode()
        lh.update(len(b).to_bytes(4, "little") + b)
    for o in objs:
        for item in (o, obj_hashes[o]):
            b = item.encode()
            lh.update(len(b).to_bytes(4, "little") + b)
    link_key, link_stamp = lh.hexdigest(), f"{WEB_OUT}/maxpayne2.js.linkstamp"
    out_js, out_wasm = f"{WEB_OUT}/maxpayne2.js", f"{WEB_OUT}/maxpayne2.wasm"
    if check is not None:
        lp = open(link_stamp).read().split("\x1f") if os.path.exists(link_stamp) else []
        got = [_sha256_file(f"{check}/maxpayne2.{e}") if os.path.exists(f"{check}/maxpayne2.{e}") else "" for e in ("js", "wasm")]
        if len(lp) != 4 or lp[:2] != ["v2", link_key] or got != lp[2:]:
            sys.exit(f"STALE: {check}/maxpayne2.js+wasm is not the link of these {len(objs)} objects ({link_stamp})")
        print(f"fresh: {check}/maxpayne2.wasm is the link of {len(objs)} objects built from these sources")
        return
    if not jobs and os.path.exists(out_js) and os.path.exists(out_wasm) and os.path.exists(link_stamp):
        lp = open(link_stamp).read().split("\x1f")
        if len(lp) == 4 and lp[0] == "v2" and lp[1] == link_key and _sha256_file(out_js) == lp[2] and _sha256_file(out_wasm) == lp[3]:
            print(f"link skipped (inputs unchanged): {out_js}")
            return
    subprocess.run(link_cmd, check=True)
    open(link_stamp, "w").write("\x1f".join(["v2", link_key, _sha256_file(out_js), _sha256_file(out_wasm)]))
    print(f"built {WEB_OUT}/maxpayne2.js + maxpayne2.wasm ({os.path.getsize(WEB_OUT + '/maxpayne2.wasm') >> 10} KB)")


def run_jobs(jobs):
    if not jobs:
        return
    with concurrent.futures.ThreadPoolExecutor(max_workers=JOBS) as ex:
        bad = sum(r != 0 for r in ex.map(lambda j: subprocess.run(j).returncode, jobs))
    if bad:
        sys.exit("compile failed")
    print(f"compiled {len(jobs)} files")


if __name__ == "__main__":
    what = sys.argv[1] if len(sys.argv) > 1 else "native"
    if what == "web-check":
        ls = lift_stamp()
        if not os.path.exists(STAMP) or open(STAMP).read() != ls:
            sys.exit(f"STALE: {STAMP} does not match the lift inputs (census/fn, build/img, emitter): relift")
        compile_web(gen_sources(), check=sys.argv[2] if len(sys.argv) > 2 else WEB_OUT, l_stamp=ls)
        sys.exit(0)
    if what == "lift-web":
        # gen_sources() order, as web-check uses: a relift returns lift order and the object order is in the link key,
        # so every ship that relifted refused its own engine as STALE (2026-12-11, r_7152e7b).
        lift_all()
        compile_web(gen_sources(), l_stamp=open(STAMP).read())
        sys.exit(0)
    if what == "web":
        # build/gen has one writer (the native lane's lift); the web build compiles what is there.
        ls = lift_stamp()
        if not os.path.exists(STAMP) or open(STAMP).read() != ls:
            print(f"warning: {STAMP} is stale against the lift inputs; compiling build/gen as it is")
        compile_web(gen_sources(), l_stamp=ls)
        sys.exit(0)
    srcs = lift_all(force=what == "lift")
    if what == "native":
        compile_native(srcs)
