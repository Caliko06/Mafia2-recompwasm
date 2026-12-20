# x2w_rs: Native Rust x86-32 -> Binary WASM AOT Compiler (P1-TURBO + Multi-PE)

Native Rust + `iced-x86` direct AOT compiler (`x86-32 -> .wasm` standalone & relocatable `.o` for `wasm-ld`/Emscripten), compounding:
- **`b37f917` coverage**: flags-live-at-entry via flags home (`Ctx.cf..af` at `G_XB - 188..`), `rcl`/`rcr` by 1, `fsincos`, undecoded branch exits via dispatcher (`mafia2.exe` **99.33%**, 9 GOG PhysX/APEX DLLs **99.66%**).
- **`e49bba7` + `6384dfd` x87 fixes**: non-transparent x87-free call/tail wrappers (`sigaudit`: 0 dropped ST0) and `unknown_ret` stopping at subsequent calls/returns (fixing virtual-call `0x174a4d0`).
- **`0c6449c` + `75abb39` + `218eea9` object-mode fixes**: dynamic `gsize = 0xFFFF0000 - base`, `rn_ret_slow` on return-address mismatch, `x2w_mxcsr_get`/`x2w_mxcsr_set` sync with C `rn_mxcsr`, `+atomics` feature, late C thunks without duplicate `f_<va>` wrappers, and Emscripten-compatible `i64` `G_ST0`/`G_ST1` globals.
- **`470459a` (`P1-TURBO`) SOTA passes**: thread-local `G_ST0`/`G_ST1` globals (`8x9` ABI), in-place 1-byte ULEB `Code::finalize_locals` trimming, single-pass barrier-synchronized slim Multi-Value ABI (`4x2`/`5x2`/`4x4`/`5x4`/`9x2`), per-site inline 1-probe hash `call_indirect`, WASM EH (`try_table`/`throw` Tag 0 `unwind`), `metadata.code.branch_hint`, stack-direct `cmp`/`test`/`or`/`and`+`jcc` fusion, shared `ABI_FULL` epilogue, and `offset=G+disp` folding.
- **Lock-free `SharedSigs` cross-thread x87 signature cache** + **`batch` multi-PE driver** across all 10 GOG images (`mafia2.exe` + 9 PhysX/APEX DLLs; excludes `Galaxy.dll` and `common.dll`).

## Build (set `M2_CARGO_TARGET` to keep `target/` where you want it)

```sh
CARGO_TARGET_DIR="$M2_CARGO_TARGET" cargo build --release --offline --manifest-path tools/recomp/x2w_rs/Cargo.toml
```

## Usage

```sh
x2w_rs census [--exe PE] [--tsv TSV] [--jobs N] [--out census.json]
x2w_rs emit [--exe PE] [--tsv TSV] --funcs a,b|file|all [--closure N] --out m.wasm [--bench] [--inline [--inline-max N]] [--intrinsics] [--no-slim-abi] [--no-persite-icall] [--no-eh] [--no-branch-hints] [--report r.json]
x2w_rs obj [--exe PE] [--tsv TSV] --funcs a,b|file|all [--cfuncs c,d|file] [--base 0x9fff0000] --out x.o [--report r.json]
x2w_rs batch --pe-dir DIR --tsv-dir DIR --out-dir DIR [--mode obj|emit|census] [--base 0x9fff0000] [--report r.json]
x2w_rs sigaudit [--out a.json]
```

## Measured Results (Mac mini M4, 10 threads, 2026-12-13)

- **10 GOG images -> `.o` (`batch --mode obj`)**: **1.348 s** wall time, **129,266 / 130,089** functions (**99.37%**), **152.60 MB** code (**179.25 MB** `.o` total), all 10 validated in V8.
- **10 GOG images -> P1-TURBO `.wasm` (`batch --mode emit`)**: **1.656 s** wall time, **129,287 / 130,089** functions (**99.38%**: `mafia2.exe` **99.33%**, 9 PhysX/APEX DLLs **99.66%**), **114.81 MB** code (**124.39 MB** `.wasm` total), all 10 validated in V8.
- **CRT 60-fn benchmark (V8 14.6, 5-run interleaved medians)**: **1.49x geomean faster** than `emcc -O2` (`qsort256` 31,140 vs 33,266 ns, `memset_4k` 5.21x, `memcpy_small` 1.38x), code section **64,997 B vs 100,793 B** (**0.64x**), exact checksum `74582487` in both V8 14.6 and Safari 26.3 JSC; WASM EH verified `okA=true` in both V8 and JSC.

## `--inline` / `--intrinsics` (opt-in, `src/inline.rs`; measured 2026-12-13, Mac mini M4)

Both work in `emit`, `obj` and `batch`. Off by default: the output is then byte-identical to 31f74c8.

- `--inline`: a direct `call` to a leaf of at most 24 instructions (no calls, x87, SSE, string ops or fs) is replaced by
  the callee's body, sharing the caller's register locals. `mafia2.exe`: 17,715 callees, 41,674 sites, code +3%.
  `--inline-max` 8/16/24/40/64 gives 26k/35k/42k/51k/53k sites.
- `--intrinsics`: memcpy/memmove/memset become `memory.copy`/`fill`, strlen becomes SIMD128. Keyed on verified VA plus
  24 prologue bytes (`mafia2.exe` and PhysXCore). ECX/EDX and the CRT's dead stack are not reproduced (cdecl).
- Compile time with both (10 images, `batch`): obj 1.71 s, emit 1.63 s; code +0.8% / +2.6%.

Speed (CRT bench, V8 14.6 minimum of 15 interleaved runs, checksum `d2c9145b` everywhere):

| | strlen4095 | memcpy_small | memcpy_4k | memset_4k | qsort256 | geomean |
|---|---|---|---|---|---|---|
| both vs `emcc -O2` | 2.31x | 1.73x | 0.99x | 6.29x | 1.13x | **1.95x** |
| flags off vs `emcc -O2` | | | | | | 1.54x |

JSC (system `jsc`, Safari 26.3, minimum of 3): both vs flags off about 1.38x (strlen 1.9x, memcpy_small 1.9x, memset_4k 1.27x).
`memset_4k` against emcc is mostly the base emitter's `rep stos` -> `memory.fill`, not these flags.

506 real `mafia2.exe` callers with inlined leaves (random-state cases that return, timed from JS): V8 1.24-1.30x
faster (the same with `--no-wasm-inlining` on both sides), JSC 1.01-1.02x. 90 intrinsic callers: no change.

Parity: intrinsic bodies 1067/1067 against Unicorn (`x2w/intr_cases.py`). Leaf inlining on 1,200 callers: 4,625 cases
identical to the flags-off module in every register and all memory (2,029 ran a spliced callee). Both against Unicorn:
4603 pass, the same 22 fail. Intrinsic callers: 2,349 cases with the same exits and registers as flags-off (ECX/EDX
ignored), 13 differing only in dead-stack bytes, all written by a CRT body below its entry ESP.

Open: on the intrinsic-caller set the flags-off module (31f74c8) already disagrees with Unicorn on 873 of 2,400
cases (600 of them are oracle exits to address 0; the same counts with `--no-slim-abi`). Cause UNKNOWN. A suspect, not checked:
`difftest.py` takes block ownership from the older Python emitter.

Discarded, with the evidence:
- Inlining does not reach the hot virtual methods: `0x00ac7160` and `0x01648240` have no direct callers (one vtable
  pointer each). Their call time was 12.4 ns (JS entry included) with and without both flags.
- `strcmp` intrinsic (SIMD128, then 8-byte scalar): no gain below about 20 bytes, `qsort256` 3-19% slower; removed.
- `_getptd` (`0x00e81a42`) calls host imports through the IAT, so there is no guest load to inline.
- `_CIsqrt` (`0x00e72c20`) checks FCW and sign and reports domain errors through the CRT: not a bare `f64.sqrt`.
