#!/usr/bin/env python3
"""strip_ir (x2w_rs_build.py) may drop only the file name and inline-asm source offsets: a wrong hit would ship an old object."""
import os
from pathlib import Path
import sys

os.environ.setdefault("RN_TARGET", "gog")
sys.path.insert(0, str(Path(__file__).resolve().parent))
from x2w_rs_build import strip_ir  # noqa: E402

A = (b"; ModuleID = 'a.c'\nsource_filename = \"a.c\"\nx, !srcloc !2\ny, !srcloc !3\nz, !range !4\n"
     b"!2 = !{i64 10}\n!3 = !{i64 20}\n!4 = !{i64 0, i64 2}\n")
assert strip_ir(A) == strip_ir(A.replace(b"a.c", b"b.c").replace(b"10}", b"99}")), "same code, moved: must match"
assert strip_ir(A) != strip_ir(A.replace(b"i64 2}", b"i64 3}")), "a value range is code"
shared = A.replace(b"!range !4", b"!range !2")
assert strip_ir(shared) != strip_ir(shared.replace(b"10}", b"99}")), "a node that something else also reads is code"
assert strip_ir(A) != strip_ir(A.replace(b"srcloc !3", b"srcloc !2")), "two asm statements must stay two"
print("test_ir_key: ok")
