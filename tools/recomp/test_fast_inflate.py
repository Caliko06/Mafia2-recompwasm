#!/usr/bin/env python3
"""Gate for host/fast.c rn_fast_inflate against the original zlib 1.2.3 x86 in GOG mafia2.exe (Unicorn).

  test_fast_inflate.py <mafia2.exe> <tunel.sds> <scratch dir>      (needs unicorn, pefile, clang, emcc, node)

Differential: same initial z_stream/state (made by the original inflateInit2_), original inflate vs the hook.
Accepted call: EAX, z_stream, inflate_state header fields and every other byte outside the callee's stack and
the state's decoding scratch are identical. Declined call: the hook wrote nothing.
Then the 128-block tunel.sds gate in wasm (with MB/s) and natively under ASan/UBSan with corrupt input.
"""
import ctypes, os, random, struct, subprocess, sys, zlib
from pathlib import Path

import pefile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_32
from unicorn.x86_const import UC_X86_REG_EAX, UC_X86_REG_ESP

ROOT = Path(__file__).resolve().parents[2]
EXE, SDS, OUTDIR = sys.argv[1], sys.argv[2], Path(sys.argv[3])
OUTDIR.mkdir(parents=True, exist_ok=True)
INIT2, INFLATE, VERSION = 0x6126b0, 0x6128a0, 0x1916688
MEMSZ, STRM, STUBS, HEAP, IN, OUT, SP = 0x400000, 0x20000, 0x30000, 0x40000, 0x100000, 0x200000, 0x3f0000
RET = STUBS + 0x100

pe = pefile.PE(EXE, fast_load=True)
image = pe.get_memory_mapped_image()
uc = Uc(UC_ARCH_X86, UC_MODE_32)
uc.mem_map(0x400000, (len(image) + 0xffff) & ~0xffff)
uc.mem_write(0x400000, image)
uc.mem_map(0x10000, MEMSZ - 0x10000)


def call(fn, *args):
    uc.mem_write(SP, struct.pack(f"<{1 + len(args)}I", RET, *args))
    uc.reg_write(UC_X86_REG_ESP, SP)
    uc.emu_start(fn, RET, count=50_000_000)
    assert uc.reg_read(UC_X86_REG_ESP) == SP + 4, "not a plain cdecl ret"
    return uc.reg_read(UC_X86_REG_EAX)


def init(wbits=15):
    uc.mem_write(0x10000, bytes(MEMSZ - 0x10000))
    # zalloc: bump allocator (64 KiB steps); zfree: ret
    uc.mem_write(STUBS, b"\xa1" + struct.pack("<I", STUBS + 0x80) + b"\x81\x05" +
                 struct.pack("<II", STUBS + 0x80, 0x10000) + b"\xc3")
    uc.mem_write(STUBS + 0x40, b"\xc3")
    uc.mem_write(STUBS + 0x80, struct.pack("<I", HEAP))
    uc.mem_write(STRM + 0x20, struct.pack("<II", STUBS, STUBS + 0x40))
    assert call(INIT2, STRM, wbits, VERSION, 0x38) == 0


def snapshot():
    return bytearray(0x10000) + bytearray(uc.mem_read(0x10000, MEMSZ - 0x10000))


native = OUTDIR / "libfastinf.dylib"
subprocess.run(["clang", "-O2", "-w", "-shared", "-DT_LIB", f"-I{ROOT}/host", "-o", str(native),
                str(ROOT / "host/fast.c"), str(ROOT / "tools/recomp/test_fast_inflate.c")], check=True)
lib = ctypes.CDLL(str(native))


def hook(mem):
    buf = (ctypes.c_uint8 * MEMSZ).from_buffer(mem)
    eax, esp = ctypes.c_uint32(), ctypes.c_uint32()
    hit = lib.t_call(buf, MEMSZ, SP, ctypes.byref(eax), ctypes.byref(esp))
    return hit, eax.value, esp.value


stats = {"hit": 0, "declined": 0}


def diff(data, avail_out, flush=4, avail_in=None, wbits=15, totals=(0, 0), expect=None, tag=""):
    init(wbits)
    state = struct.unpack("<I", uc.mem_read(STRM + 0x1c, 4))[0]
    uc.mem_write(IN, bytes(data))
    uc.mem_write(OUT, b"\xee" * min(avail_out + 64, 0x1c0000))
    uc.mem_write(STRM, struct.pack("<6I", IN, len(data) if avail_in is None else avail_in, totals[0],
                                   OUT, avail_out, totals[1]))
    uc.mem_write(SP, struct.pack("<3I", RET, STRM, flush))
    before = snapshot()
    mine = bytearray(before)
    hit, eax, esp = hook(mine)
    if expect is not None:
        assert hit == expect, f"{tag}: hit={hit}, expected {expect}"
    if not hit:
        stats["declined"] += 1
        assert mine == before, f"{tag}: declined but wrote guest memory"
        return 0
    stats["hit"] += 1
    orig_eax = call(INFLATE, STRM, flush)
    orig = snapshot()
    assert (eax, esp) == (orig_eax, SP + 4), f"{tag}: eax {eax}/{orig_eax}"
    # not compared: the callee's own stack frame, and state past the header fields (decode tables)
    for lo, hi in ((0x10000, state + 0x40), (state + 0x2530, SP - 0x400), (SP, MEMSZ)):
        if mine[lo:hi] != orig[lo:hi]:
            at = next(i for i in range(lo, hi) if mine[i] != orig[i])
            raise AssertionError(f"{tag}: differs at 0x{at:x} (strm+0x{at-STRM:x}, state+0x{at-state:x})")
    # the next original call on the hook's state behaves as on its own
    again = call(INFLATE, STRM, flush)
    a = bytes(uc.mem_read(STRM, 0x38))
    uc.mem_write(0x10000, bytes(mine[0x10000:]))
    assert call(INFLATE, STRM, flush) == again and bytes(uc.mem_read(STRM, 0x38)) == a, f"{tag}: resume differs"
    return 1


def uezl_blocks(path, want):
    d = open(path, "rb").read()
    off, xml = d.find(b"UEzl"), struct.unpack_from("<I", d, 24)[0]
    p, out = off + 9, []
    while p < xml and len(out) < want:
        size, packed = struct.unpack_from("<IB", d, p)
        p += 5
        if not size:
            break
        if packed:
            z = d[p + struct.unpack_from("<I", d, p + 4)[0]:p + size]
            out.append((z, zlib.decompress(z)))
        p += size
    return out


blocks = uezl_blocks(SDS, 128)
assert len(blocks) == 128
packed = OUTDIR / "tunel128.bin"
packed.write_bytes(struct.pack("<I", 128) + b"".join(struct.pack("<II", len(z), len(r)) + z for z, r in blocks))
fnv = 0
for _, raw in blocks:
    for b in raw:
        fnv = ((fnv ^ b) * 0x100000001b3) & (1 << 64) - 1
print(f"python zlib fnv {fnv:016x}")
assert fnv == 0xbb1e3a21c1aa35cb
init()
tmpl = OUTDIR / "init_state.bin"
st = struct.unpack("<I", uc.mem_read(STRM + 0x1c, 4))[0]
tmpl.write_bytes(bytes(uc.mem_read(STRM, 0x38)) + bytes(uc.mem_read(st, 0x2530)))

for i, (z, raw) in enumerate(blocks):
    diff(z, len(raw), flush=4 if i & 1 else 2, totals=(i * 7, i * 1000), expect=1, tag=f"sds{i}")
print("128 real blocks identical to the original x86")

rng = random.Random(1)


def comp(data, level=9, wbits=15, strategy=0, pieces=1):
    o = zlib.compressobj(level, zlib.DEFLATED, wbits, 8, strategy)
    step = max(1, len(data) // pieces)
    out = b"".join(o.compress(data[k:k + step]) + (o.flush(zlib.Z_FULL_FLUSH) if pieces > 1 else b"")
                   for k in range(0, max(1, len(data)), step))
    return out + o.flush()


words = [bytes(rng.randrange(256) for _ in range(rng.randrange(1, 12))) for _ in range(60)]
text = b"".join(rng.choice(words) for _ in range(4000))
payloads = [b"", b"a", b"ab" * 4000, b"a" * 65536, b"abc" * 100, b"abcdefg" * 900,
            bytes(rng.randrange(256) for _ in range(20000)), text[:16384], text[:65536],
            bytes(int(rng.expovariate(0.05)) & 255 for _ in range(30000))]
crafted = []
for data in payloads:
    for kw in ({}, {"level": 0}, {"level": 1}, {"strategy": zlib.Z_FIXED}, {"strategy": zlib.Z_HUFFMAN_ONLY},
               {"strategy": zlib.Z_RLE}, {"pieces": 4}, {"wbits": 9}):
        z = comp(data, **kw)
        ok = len(data) <= 0x10000 and len(z) >= 8
        crafted.append((z, len(data)))
        if len(data):
            diff(z, len(data) + rng.choice((0, 1, 100)), expect=int(ok), tag=f"crafted {len(data)} {kw}")
        else:
            diff(z, 16, expect=int(ok), tag="empty")
z, n = comp(text[:9000]), 9000
diff(z + b"trailing bytes", 0x100000, expect=1, tag="trailing")
for tag, kw in [("cut-half", dict(avail_in=len(z) // 2)), ("cut-1", dict(avail_in=len(z) - 1)),
                ("short-out", dict(avail_out=n - 1)), ("block-flush", dict(flush=5)),
                ("small-window", dict(wbits=9)), ("tiny", dict(avail_in=4))]:
    diff(z, kw.pop("avail_out", n), expect=0, tag=tag, **kw)
diff(z[:-1] + bytes([z[-1] ^ 1]), n, expect=0, tag="bad-adler")
diff(b"\x78\xbb" + z[2:], n, expect=0, tag="preset-dictionary")
diff(b"\x78\x9d" + z[2:], n, expect=0, tag="bad-header")
diff(comp(b"x" * 70000), 80000, expect=0, tag="over INF_CAP")
print("crafted and refusal cases ok")

corpus = [(z, len(r)) for z, r in blocks[:16]] + [(z, n) for z, n in crafted if 8 <= len(z) and 0 < n <= 0x10000]
for it in range(1500):
    z, n = rng.choice(corpus)
    m = bytearray(z)
    for _ in range(rng.randrange(1, 4)):
        at = rng.randrange(min(len(m), 80)) if it % 3 else rng.randrange(len(m))
        m[at] ^= 1 << rng.randrange(8)
    diff(m, n + rng.choice((0, 7, 500)), avail_in=rng.choice((len(m), len(m), rng.randrange(1, len(m) + 1))),
         tag=f"mutant {it}")
print(f"differential ok: {stats['hit']} accepted and identical, {stats['declined']} declined with memory untouched")

flags = [f"-I{ROOT}/host", "-w", str(ROOT / "host/fast.c"), str(ROOT / "tools/recomp/test_fast_inflate.c")]
js = OUTDIR / "test_fast_inflate.js"
subprocess.run(["emcc", "-O3", "-msimd128", "-sNODERAWFS=1", "-sINITIAL_MEMORY=64MB", "-sEXIT_RUNTIME=1",
                "-o", str(js), *flags], check=True)
subprocess.run(["node", str(js), str(packed), str(tmpl)], check=True)
asan = OUTDIR / "test_fast_inflate_asan"
subprocess.run(["clang", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-o", str(asan), *flags], check=True)
subprocess.run([str(asan), str(packed), str(tmpl), "200000"], check=True)
