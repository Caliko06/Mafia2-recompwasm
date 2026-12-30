<div align="center">

# Mafia II in the Browser

**Static x86-32 / x87 / SSE to WebAssembly recompiler and WebGPU runtime for Mafia II (PC, 2010).**

[![Play live at mafia2.cc](https://img.shields.io/badge/Play_live-mafia2.cc-c9a227?style=flat-square&logo=googlechrome&logoColor=white)](https://mafia2.cc)
[![Latest release](https://img.shields.io/github/v/release/Caliko06/Mafia2-recompwasm?style=flat-square&color=2b2d30)](https://github.com/Caliko06/Mafia2-recompwasm/releases)
[![Lifted functions](https://img.shields.io/badge/lifted_functions-130%2C476-4c6ef5?style=flat-square)](#how-the-pipeline-fits-together)
[![License: MIT](https://img.shields.io/badge/license-MIT-34a853?style=flat-square)](LICENSE)

[Play Live](https://mafia2.cc) · [Screenshots](#screenshots) · [How It Works](#how-the-pipeline-fits-together) · [Build It Yourself](#build-it-yourself) · [Compatibility](#what-works-and-what-does-not) · [FAQ](#faq) · [Releases](https://github.com/Caliko06/Mafia2-recompwasm/releases)

</div>

---

Run **Mafia II (PC, 2010)** natively in your browser with **WebAssembly** and **WebGPU** — no CPU emulator, no interpreter, and no cloud streaming. The game's 10 original PE binaries (`mafia2.exe`, six APEX modules, `PhysXCore.dll`, `PhysXLoader.dll`, and `NxCooking.dll`) are loaded into one flat 32-bit guest address space and statically lifted function by function to WebAssembly by `tools/recomp/x2w_rs`, running against a C reimplementation of the Windows (Win32), Direct3D 9, DirectSound, and XInput APIs.

![Mafia II running in a Chrome tab at mafia2.cc: a warehouse yard on fire, with the page's status bar reading 60.1 fps at 1920x1080](docs/img/browser-warehouse-fire.webp)

*The live site ([mafia2.cc](https://mafia2.cc)) in a Chrome tab. The bar at the bottom is the page's own: 60.1 fps at 1920×1080 on Apple silicon.*

## Highlights

- **Static recompilation, not emulation:** 130,476 functions across 10 x86-32 PE images lifted to WebAssembly with Emscripten pthreads and verified by `x87gate.py`.
- **Direct3D 9 to WebGPU:** D3D9 draw calls recorded into packets, decoded on a dedicated worker, translated to WGSL shaders, and warmed from a pipeline seed.
- **Original PhysX & APEX:** PhysX 2.8.3 and six APEX modules run as lifted code, with WebGPU worker support for cloth and particles.
- **On-demand archive streaming:** Game data is read with HTTP Range requests through a block cache — nothing is downloaded up front.
- **Save anywhere (OPFS):** Quick Save, Quick Load, and Quick Resume snapshot guest memory and host threads to the Origin Private File System.

## Screenshots

| Daytime traffic in Empire Bay (local build) | Empire Bay in the snow at night (local build) |
|---|---|
| ![Mafia II in WebAssembly: driving a turquoise sedan past a yellow taxi and a delivery truck in Empire Bay](docs/img/drive-day-traffic.webp) | ![Mafia II in WebAssembly: night traffic in the snow in Empire Bay](docs/img/drive-snow-night.webp) |

### Combat

Frames from screen recordings of Mafia II running in Chrome, cropped below the address bar.

![Mafia II WebGPU port: Joe and Vito open fire in a doorway, with the page's live diagnostic log under the game](docs/img/combat-doorway-log.webp)

*The page's live log panel is open under the game.*

| | | |
|---|---|---|
| ![Mafia II combat: shotgun blast on the red stairs](docs/img/combat-stairs-shotgun.webp) | ![Mafia II combat: Vito runs past a burning police car in Chinatown](docs/img/combat-chinatown-wreck.webp) | ![Mafia II combat: shootout with the police, siren lighting a storefront red](docs/img/combat-police-shootout.webp) |

![Mafia II in a browser tab: Vito in a burning office in Chinatown](docs/img/vito-office.webp)

## How the pipeline fits together

```text
10 PE binaries (your own copy of Mafia II, GOG release)
  -> tools/recomp/x2w_rs (Rust)       x86 / x87 / SSE -> WebAssembly functions, one per original function
  -> census/fn/gog/*_functions.tsv    the function tables the lifter works from (130,476 functions in the 10 images)
  -> host/*.c                         Win32, D3D9, DirectSound, XInput, files, threads, snapshots
  -> Emscripten (-pthread)            mafia2.wasm, 112 MB (12.8 MB as Brotli)
  -> web/*.js                         WebGPU worker, audio, OPFS saves, input, boot
```

<details>
<summary>The 10 lifted PE images</summary>

| PE image | Base | Functions |
|---|---|---:|
| `mafia2.exe` | `0x00400000` | 108,379 |
| `PhysXCore.dll` | `0x10000000` | 9,170 |
| `APEX_Destructible.dll` | `0x10800000` | 2,493 |
| `APEX_Emitter.dll` | `0x10900000` | 2,193 |
| `APEX_IOFX.dll` | `0x10a00000` | 2,183 |
| `APEX_Clothing.dll` | `0x10700000` | 1,816 |
| `APEX_release.dll` | `0x10600000` | 1,646 |
| `APEX_Particles.dll` | `0x10b00000` | 1,196 |
| `NxCooking.dll` | `0x10500000` | 1,123 |
| `PhysXLoader.dll` | `0x10400000` | 277 |
| **Total** | | **130,476** |

Counts come from `census/fn/gog/*_functions.tsv` plus the runtime `*_late.tsv` tables.

</details>

### Under the hood

- **Lifter (`tools/recomp/x2w_rs`, `tools/recomp/x87gate.py`).** Each original function becomes one WebAssembly function over a shared `Ctx` and the guest's linear memory. The x87 stack is tracked statically where the function allows it; `x87gate.py` compares the lifter's x87 contracts with the bytes of the executable and stops a build that would miscompile.
- **Threads (`host/threads.c`, `host/dispatch.c`).** Guest threads are real threads. Guest code never runs under the host lock; the lock is taken per host call.
- **Direct3D 9 to WebGPU (`host/d3d9.c`, `web/gpu.js`, `web/gpu_worker.js`).** The host records D3D9 calls into packets; a worker turns them into WebGPU, translates the game's shaders to WGSL, and warms pipelines from a seed so the first frames do not wait for the compiler. Compatibility-mode adapters are supported.
- **Files (`host/files.c`, `web/io.js`, `web/opfs_io.js`).** The game reads its archives with Range requests through a block cache; nothing is downloaded up front.
- **Save anywhere (`host/snap.c`, `web/snap.js`, `web/snap_worker.js`).** Quick Save, Quick Load and Quick Resume write the guest's memory and the host's state to OPFS and restore every thread where it stood. On machines with 8 GB or less the save streams from memory instead of copying it.
- **Physics (`web/physx_gpu_worker.js`).** PhysX 2.8.3 and APEX run as lifted code; cloth and particles can use a WebGPU worker.

## Build it yourself

You need your own copy of **Mafia II (PC, GOG release)**. No game binaries or data are in this repository, and the build does not download any. `pc/mafia2.exe` should have md5 `fa3fbcb858cc674cc6142622ed6ba234`.

What you need: macOS on Apple silicon (the tested path; nothing in the build is Mac-only on purpose, but nothing else has been tried), Python 3, Node 22 or later, Rust, [Emscripten](https://emscripten.org), `zstd`, `wabt` and `7z`. `tools/setup.sh` lists what is missing.

```sh
brew install emscripten rust node zstd sevenzip wabt ffmpeg
python3 -m pip install pefile capstone numpy

git clone https://github.com/Caliko06/Mafia2-recompwasm.git && cd Mafia2-recompwasm
tools/setup.sh "/path/to/Mafia II"    # checks the tools, prepares the 10 program images and PhysX from your copy
tools/ship.sh play                    # builds, then serves the game and prints http://127.0.0.1:5180/
```

`tools/setup.sh` copies `mafia2.exe`, applies the relocations of the nine DLLs for the address each one is mapped at, and takes `PhysXCore.dll` and `NxCooking.dll` out of `3rd/PhysX_9.10.0513_SystemSoftware.msi` of the same install. It checks every image by SHA-256 and tells you which tool is missing.

On an Apple M4 a cold build, lifter included, took 101 s and gave a 112,043,835-byte `mafia2.wasm`; from a clone of this repository with only the game folder set, Chapter 2 was driving at 60 fps at 106 s of a headless run. Without the converted movies each film the game asks for costs about 10 s of black screen before it gives up.

Optional:

```sh
tools/setup.sh --movies               # converts the 25 Bink movies with ffmpeg; without them the game runs and skips them
npm install playwright && npx playwright install chromium
tools/ship.sh smoke play              # headless run of Chapter 2, screenshots in build/runs
```

Paths outside the repository (the game folder, where builds go) come from the environment or from an untracked `tools/local.env`. Nothing is read from a fixed location.

| Variable | Default | What it is |
|---|---|---|
| `M2_GAME` | `.downloads/gog/game` | your Mafia II folder: the one that holds `pc/` and `3rd/` |
| `M2_WORK` | `build/work` | object cache, lifter binaries and other scratch |
| `M2_BUILDS` | `build/builds` | finished builds |
| `M2_RUNS` | `build/runs` | logs and screenshots of browser runs |
| `M2_SAVES` | `build/saves` | save files of the play server |
| `M2_PORT` | `5180` | port of the play server; saves in the browser belong to the origin, so keep it |
| `M2_CHROME` | Playwright's Chromium | browser for the headless tests |

`python3 tools/m2env.py --table` prints all of them with the values in effect. The environment wins over `tools/local.env`, which wins over the default.

## What works and what does not

- **Target hardware is modest:** Windows, 8 GB of RAM, an integrated GPU, 4 threads, a slow disk. The developer machines are Apple silicon and are only a lab; a change is not accepted on Apple silicon numbers alone.
- **Needs** WebGPU, SharedArrayBuffer (COOP and COEP headers), WebAssembly SIMD and one 1.9 GB block of memory in the tab.
- **Does not run** on machines where the browser finds no WebGPU adapter (graphics acceleration off, or a blocked driver).
- **Experimental:** iPhone, iPad and Android. There are no touch controls yet, and on many phones the game is slow or the tab closes.
- **Barely tested:** Firefox (160 starts and plays in a short test) and Safari (only its engine, WebKit, in automated runs).
- **Not measured** by the developer: any real Windows machine. Field telemetry of mafia2.cc is the only Windows evidence.

## Layout

| Path | What it is |
|---|---|
| `tools/recomp/` | the lifter (`x2w_rs`, Rust) and the scripts that drive a build |
| `host/` | the C side: the Windows, D3D9, audio, input, file and thread surface the game calls |
| `web/` | the page: boot, WebGPU worker, audio, saves, input |
| `census/fn/gog/` | function tables of the 10 PE images |
| `tools/ship.sh`, `tools/serve_demo.py`, `tools/fast_test.mjs` | build, serve, and a headless run to a chosen log line |
| `tools/setup.sh`, `tools/m2env.py` | first-time setup and the one place paths come from |
| `tools/sota/` | invariant checks of the source |
| `tools/public/` | fail-closed check for personal data and secrets |

## FAQ

<details>
<summary><strong>Is this an emulator or cloud streaming?</strong></summary>

No. The original x86-32 game binaries are statically recompiled ahead of time to WebAssembly (`mafia2.wasm`). Everything executes locally inside your browser tab using WebAssembly and WebGPU.
</details>

<details>
<summary><strong>Are game assets or binaries included in this repository?</strong></summary>

No. This repository contains only the static recompiler, C runtime, browser front-end, function tables, and build tooling. To build locally you must supply your own legal copy of Mafia II (PC, GOG release).
</details>

<details>
<summary><strong>Which browsers are supported?</strong></summary>

Desktop Chrome and Edge with WebGPU enabled are the supported targets. Firefox and Safari are only lightly tested, and mobile browsers (iOS / Android) are experimental with no touch controls yet.
</details>

<details>
<summary><strong>Why does the page need COOP/COEP headers and 1.9 GB of memory?</strong></summary>

Emscripten pthreads require `SharedArrayBuffer`, which browsers only enable under cross-origin isolation (`Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: require-corp`). The lifted 32-bit guest address space runs inside a single contiguous WebAssembly memory block.
</details>

## License and credits

Code: MIT, see [LICENSE](LICENSE). Mafia II is a 2K Czech game published by 2K; this project ships none of it and is not affiliated with its owners.

Made by [Angel Miranda (@Caliko06)](https://angelmiranda.dev/).
