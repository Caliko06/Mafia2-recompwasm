# Browser Performance & Fidelity Notes (Mafia II recompiled WASM port)

This file records the internet-researched methods for keeping the port smooth in the
browser **without changing the original game** (the recompiled `mafia2.wasm` and the
game's own rendering behavior are untouched; every fix here lives in the browser/runtime
layer, `web/`). It also marks which methods are already implemented in this repo and which
one needs build-time work the sandbox cannot do (no game binaries / toolchain here).

## What is already implemented (verified in `web/gpu.js`, `web/boot.js`)

These come straight from the WebGPU / WASM performance best-practices research and are
already in the codebase, so no change was needed:

- **Render bundles** — draw sequences recorded once into `GPURenderBundle`s and replayed
  via `executeBundles`. Bundle creation is device-aware (disabled on WebKit / perf /
  integrated non-Apple GPUs where it costs more than it saves). *(research: render
  bundles near-free for repeated draws; rebuild only when command/attachment compat
  changes.)*
- **Async pipeline creation** — `createRenderPipelineAsync` on a compile-helper worker,
  with a boot pre-warm that prices the machine and yields to the first picture. *(research:
  async `createRenderPipelineAsync` avoids hitches; per-frame bind-group/pipeline
  recreation is the #1 regression — this code creates pipelines/bind groups once and
  reuses them.)*
- **Pooled GPU buffers + coalesced staging** — `blobStage` grows-only staging,
  pre-encoder coalescing, and DISCARD/NOOVERWRITE buffer renames reuse retired buffers
  instead of allocating per lock. *(research: pre-allocate, arena/pool allocators, keep
  data GPU-resident.)*
- **Pre-allocated scratch arrays** in the draw hot path (`vbT/vbTo/vbB/vbO/uoffs/
  blendColor`, CDC bundle-scan arrays) — zero per-frame heap churn. *(research: batch
  array ops, avoid per-frame allocation → GC jank.)*
- **Instanced draws** + indirect-free path; occlusion-query readbacks are **pipelined
  across frames** and use wait/notify parking (`onLoss.wait`) instead of blocking the
  main thread. *(research: instanced draws <0.1 ms JS; SAB/Atomics wait-notify over
  spinlocks; never block main thread on `Atomics.wait`.)*
- **Adaptive presets** — `autoPreset()` probes adapter/CPU/memory/load-time and picks
  `quality` vs `perf`; `rn-auto-perf-res` auto-downgrades 720p→960x540 after measured
  slow frames; `rn-auto-preset` switches to the light preset if in-play frame time is too
  high. *(research: profile first, adaptive quality/LOD.)*

## Change applied in this session

`web/boot.js` — **low-end default preset**: a machine with `<=4` CPU cores or
`<=4 GB` RAM now starts on the lighter `perf` preset by default (instead of `quality`
1080p/SMAA/16x-AF, which such hardware cannot sustain). An explicit `?preset=` still
wins, and a preset chosen via the in-page selector is remembered in `localStorage`
(`rn_preset`) so a relaunch does not re-probe. `autoPreset()` still refines this once
the adapter is inspected, so capable machines keep full quality. This directly targets
the "laggy in the browser" goal on weak hardware while preserving the original look on
capable hardware.

## Opportunities that need build-time / asset work (not doable in this sandbox)

### KTX2 / Basis texture compression (highest remaining win)

Research (Don McCurdy, three.js KTX2 guide, niallarnfield VRAM benchmarks): GPUs keep
pixel data compressed in BC/ETC/ASTC formats and decompress on sample at no meaningful
cost. For a 2048² texture with mip chain:

| format | VRAM |
|---|---|
| RGBA8 (current) | 21.3 MiB |
| ETC1S (color) | ~2.7 MiB (−87.5%) |
| UASTC (normals/high-quality) | ~5.3 MiB (−75%) |

A 6-texture PBR material drops ~128 MiB → ~16–32 MiB. For this port the game streams
textures via HTTP Range + block cache and uploads them as-is (`uploadTexBytes`/`texData`).
To apply KTX2 the texture blobs would need to be **re-encoded to KTX2 (ETC1S for color,
UASTC for normals) at build time** and the loader transcoded with `basis_transcoder.wasm`
(`KTX2Loader.detectSupport(device)` before load, then transcode to BC7/ASTC/ETC2 or
RGBA fallback). This is a build-pipeline change against the user's own GOG Mafia II
assets, so it cannot be done in this sandbox (no game binaries, no re-encode toolchain).
The browser side already has a BC/ASTC/ETC2 texture-upload pipeline with software BC
fallback and VRAM accounting, so the runtime half is ready — only the asset re-encoding
step is missing.

### Indirect-draw single-buffer args (not applicable)

Research (toji.dev, Dawn/D3D12): Dawn injects a validation compute dispatch per indirect
buffer; hundreds of indirect draws in separate buffers cost ~3 ms vs ~10 µs when args
are combined into one `GPUBuffer`. **Not applicable here** — `grep` shows no
`drawIndirect`/`drawIndexedIndirect`/`INDIRECT` usage in `web/gpu.js`; the port uses
direct draws only, so there is nothing to combine.

## How to verify locally

The sandbox has only `node`/`python3` (no `emcc`/`cargo`/`zstd`/`7z`/game binaries), so
build/run must happen on the user's machine:

```
tools/setup.sh        # one-time tool + game checks
tools/ship.sh build   # recompile + bundle
tools/ship.sh play    # serve + open
```

Open with `?dev=1` to see the telemetry bar (`?fps=`, `?aa=`, `?af=`, `?gpustats=1` for
live draw/pass/pipe counters, `?preset=` to force a preset).
