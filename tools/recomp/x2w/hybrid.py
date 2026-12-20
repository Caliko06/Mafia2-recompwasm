#!/usr/bin/env python3
"""Hybrid link test: direct-emitted wasm object (x2w_obj.py) + C-lifted fallback functions (lift.py, compiled by emcc)
+ a host runtime (hybrid_rt.c), linked by emcc/wasm-ld into one module, run in Node against the Unicorn oracle.

The set is the call closure of the roots. Functions the direct emitter cannot compile go to C; of the rest, every
other one (by address order) also goes to C, so direct -> C and C -> direct calls both happen. Every function of the
set is then entered at its f_<va> symbol (direct wrapper or C function) with the oracle's seeded cases (difftest.py).
Usage: hybrid.py <roots hex,...|file> <closure cap> <out dir> [cases per fn]
"""
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import lift  # noqa: E402
import x86_to_wasm as X  # noqa: E402
import x2w_obj  # noqa: E402
from capstone import x86  # noqa: E402

ROOT = X.ROOT
BASE = 0xf9ff0000
LLVM = "/opt/homebrew/opt/emscripten/libexec/llvm/bin"


def run(cmd, **kw):
    t = time.perf_counter()
    subprocess.run(cmd, check=True, **kw)
    return time.perf_counter() - t


def main():
    roots = x2w_obj.read_list(sys.argv[1])
    cap, out = int(sys.argv[2]), sys.argv[3]
    per = sys.argv[4] if len(sys.argv) > 4 else "2"
    os.makedirs(out, exist_ok=True)
    L = lift.Lifter(X.EXE, funcs=X.load_funcs())
    S = X.closure(L, roots, cap)
    mod = X.Module(L)
    if os.environ.get("X2W_RS"):
        s_list = os.path.join(out, "s_probe.txt")
        open(s_list, "w").write("\n".join("%x" % e for e in S))
        run([os.environ["X2W_RS"], "obj", "--funcs", s_list, "--base", hex(BASE),
             "--out", os.path.join(out, "probe.o"), "--report", os.path.join(out, "probe.json")],
            stdout=subprocess.DEVNULL)
        pj = json.load(open(os.path.join(out, "probe.json")))
        uns = {int(x, 16) for x in pj.get("unsupported", {})}
        direct_ok = {e for e in S if e not in uns}
    else:
        mod.F_ICALL, mod.G_FS = 0, 0
        direct_ok = set()
        for e in S:
            try:
                X.compile_fn(mod, e)
                direct_ok.add(e)
            except Exception:
                pass
    c_ok = {}
    for e in S:
        try:
            c_ok[e] = L.lift(e, set(S))
        except Exception:
            pass
    S = [e for e in S if e in direct_ok or e in c_ok]
    alt = sorted(direct_ok & set(S) & set(c_ok))
    to_c = ({e for e in S if e not in direct_ok}) | set(alt[1::2])
    direct = sorted(set(S) - to_c)
    cfun = sorted(to_c)
    fset = set(S)
    srcs = {e: L.lift(e, fset) for e in cfun}         # final: every f_<va> of the set is a known C symbol
    edges = {"d2c": 0, "c2d": 0, "d2d": 0, "c2c": 0}
    for e in S:
        for i in L.body(e)[0].values():
            if i.mnemonic in ("call", "jmp") and i.operands and i.operands[0].type == x86.X86_OP_IMM:
                t = i.operands[0].imm
                if t in fset and t != e and L.is_func(t):
                    edges[("d" if e in direct else "c") + "2" + ("d" if t in direct else "c")] += 1
    # C side
    cfile = os.path.join(out, "cfuncs.c")
    with open(cfile, "w") as f:
        f.write("#define RN_LIFTED\n" + lift.PROLOGUE)
        f.write("".join("void f_%x(Ctx *c);\n" % e for e in sorted(S)))
        f.write("".join(srcs[e] for e in cfun))
        f.write("const uint32_t x2w_n = %d;\nconst RnCallSlot x2w_tab[] = {%s};\n" % (
            len(S), ",".join("{0x%xu, f_%x}" % (e, e) for e in sorted(S))))
    host = os.path.join(ROOT, "host")
    cflags = ["-O2", "-msimd128", "-w", "-I" + host, "-DRN_GUARD", "-DRN_GUEST_BASE=0x%xu" % BASE,
              "-fno-strict-aliasing"]
    t_c = run(["emcc", *cflags, "-c", cfile, "-o", os.path.join(out, "cfuncs.o")])
    run(["emcc", *cflags, "-c", os.path.join(HERE, "hybrid_rt.c"), "-o", os.path.join(out, "rt.o")])
    # direct side
    lists = os.path.join(out, "direct.txt")
    open(lists, "w").write("\n".join("%x" % e for e in direct))
    open(os.path.join(out, "cfun.txt"), "w").write("\n".join("%x" % e for e in cfun))
    # X2W_RS=<x2w_rs binary>: the object comes from the Rust port (tools/recomp/x2w_rs) instead of x2w_obj.py
    emitter = [os.environ["X2W_RS"], "obj"] if os.environ.get("X2W_RS") else \
        [sys.executable, os.path.join(os.path.dirname(HERE), "x2w_obj.py")]
    t_d = run(emitter + ["--funcs", lists, "--cfuncs",
                         os.path.join(out, "cfun.txt"), "--base", hex(BASE), "--out", os.path.join(out, "direct.o"),
                         "--report", os.path.join(out, "direct.json")], stdout=subprocess.DEVNULL)
    exports = ",".join(["_harness_ctx"] + ["_f_%x" % e for e in S])
    t_l = run(["emcc", "-O1", os.path.join(out, "cfuncs.o"), os.path.join(out, "rt.o"), os.path.join(out, "direct.o"),
               "-o", os.path.join(out, "hybrid.mjs"), "-sENVIRONMENT=node", "-sMODULARIZE", "-sEXPORT_ES6",
               "-sINITIAL_MEMORY=4294901760", "-sALLOW_MEMORY_GROWTH=0",
               "-sEXPORTED_FUNCTIONS=" + exports, "-sEXPORTED_RUNTIME_METHODS=HEAPU8,wasmExports",
               "-sSTACK_SIZE=1048576", "-msimd128"])
    # oracle: the module json gives the foreign-exit and flags_in maps, the list is the whole set
    dj = json.load(open(os.path.join(out, "direct.json")))
    emitj = os.path.join(out, "emit.json")
    sigs = {"%x" % e: list(mod.x87sig(e) or (0, 0)) for e in S}        # C entries too: ST-arg functions are skipped
    json.dump({"foreign": dj.get("foreign", {}), "flags_in": dj.get("flags_in", {}),
               "cfuncs": ["%x" % e for e in cfun], "x87": sigs}, open(emitj, "w"))
    allf = os.path.join(out, "all.txt")
    open(allf, "w").write("\n".join("%x" % e for e in S))
    img = os.environ.get("X2W_IMG")
    run([sys.executable, os.path.join(HERE, "difftest.py"), emitj, allf, img, out, per], stdout=subprocess.DEVNULL)
    sizes = {k: os.path.getsize(os.path.join(out, k)) for k in ("cfuncs.o", "direct.o", "hybrid.wasm")}
    info = {"set": len(S), "direct": len(direct), "c": len(cfun), "edges": edges, "direct_ok": dj["ok"],
            "x86_insns_direct": dj["x86_insns_ok"], "sizes": sizes,
            "seconds": {"emcc_c": round(t_c, 2), "x2w_obj": round(t_d, 2), "link": round(t_l, 2)}}
    json.dump(info, open(os.path.join(out, "info.json"), "w"))
    print(json.dumps(info))


if __name__ == "__main__":
    main()
