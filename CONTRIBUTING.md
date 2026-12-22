# Contributing

Bug reports, device and browser fixes, and reverse-engineering notes are welcome. Keep changes small and grounded in what runs.

## Good places to help

- **Browsers and machines the game does not start on.** Most failed page loads in the field are `REQ GPU` (no WebGPU adapter). Reports with the browser, OS, GPU and the text of the error card are useful; fixes in `web/boot.js` and `web/gpu.js` more so.
- **Memory on 8 GB machines.** The page needs one 1.9 GB block; saves, the archive cache and the pipeline cache all compete with it (`host/snap.c`, `host/files.c`, `web/io.js`, `web/snap.js`).
- **D3D9 to WebGPU.** Shader translation, pipeline warm-up and compatibility-mode devices live in `host/d3d9.c` and `web/gpu.js`.
- **The lifter.** `tools/recomp/x2w_rs` (Rust) turns x86-32, x87 and SSE into WebAssembly functions. `tools/recomp/x87gate.py` is the gate a change must pass.

## Ground rules

- **Never commit game files.** No `.exe`, `.dll`, `.sds`, movies, saves, extracted textures or audio, or anything derived from a Mafia II install. `.gitignore` covers the usual ones; it is not a filter you can lean on.
- **No personal data or secrets.** No home paths, volume names, host names, private addresses, e-mail addresses or keys. `python3 tools/public/opsec.py --root .` checks a tree and fails closed.
- **Paths come from configuration.** A tool that needs a folder outside the repository reads it from `tools/local.env` or the environment. A default never names a machine.
- **A change to the original program's bytes needs two independent sources** (a disassembly at the address and a runtime observation), stated in the commit.
- **No speedup bought by cutting a game feature.**

## Checks that need no game

```bash
node tools/sota/check_invariants.mjs     # invariants that cost a measured regression when broken
python3 tools/public/opsec.py --root . --words /dev/null
```

Everything else needs your own copy: follow [Build it yourself](README.md#build-it-yourself).
