#!/usr/bin/env python3
"""Byte-for-byte A/B of x2w_rs against x86_to_wasm.py: same function list -> both emit a standalone module (x2w_rs
single-threaded, so the x87 signature memo sees functions in the python order); compare the whole files and, on a
mismatch, each function body of the code section.
Usage: bytecmp.py <x2w_rs binary> <function list file> <out dir> [--bench]"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
RECOMP = os.path.dirname(os.path.dirname(HERE))


def uleb(b, k):
    n = s = 0
    while True:
        x = b[k]
        k += 1
        n |= (x & 0x7f) << s
        s += 7
        if not x & 0x80:
            return n, k


def bodies(w):
    k = 8
    while k < len(w):
        sid = w[k]
        n, k2 = uleb(w, k + 1)
        if sid == 10:
            cnt, j = uleb(w, k2)
            out = []
            for _ in range(cnt):
                sz, j2 = uleb(w, j)
                out.append(w[j:j2 + sz])
                j = j2 + sz
            return out
        k = k2 + n
    return []


def main():
    rs, flist, out = sys.argv[1:4]
    extra = sys.argv[4:]
    os.makedirs(out, exist_ok=True)
    subprocess.run([sys.executable, os.path.join(RECOMP, "x86_to_wasm.py"), "emit", "--funcs", flist,
                    "--out", out + "/py.wasm"] + extra, check=True, stdout=open(out + "/py.json", "w"))
    subprocess.run([rs, "emit", "--funcs", flist, "--out", out + "/rs.wasm", "--report", out + "/rs.json", "--jobs", "1"]
                   + extra, check=True, stdout=subprocess.DEVNULL)
    a, b = open(out + "/py.wasm", "rb").read(), open(out + "/rs.wasm", "rb").read()
    entries = [int(x, 16) for x in open(flist).read().split()]
    if a == b:
        print(f"IDENTICAL: {len(a)} bytes, {len(entries)} functions")
        return
    ba, bb = bodies(a), bodies(b)
    diff = [k for k in range(min(len(ba), len(bb))) if ba[k] != bb[k]]
    print(f"DIFFER: py {len(a)} B rs {len(b)} B; bodies {len(ba)} vs {len(bb)}; {len(diff)} bodies differ")
    for k in diff[:20]:
        print("  ", hex(entries[k]) if k < len(entries) else f"helper#{k - len(entries)}", len(ba[k]), len(bb[k]))


if __name__ == "__main__":
    main()
