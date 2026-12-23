# Mafia II in the browser

Static x86-32 / x87 / SSE to WebAssembly recompiler and browser runtime for **Mafia II (PC, 2010)**. Live build: **[mafia2.cc](https://mafia2.cc)** (Chrome and Edge on a desktop with WebGPU). What changed: [Releases](https://github.com/Caliko06/Mafia2-recompwasm/releases).

The game's 10 original PE binaries (`mafia2.exe`, six APEX modules, `PhysXCore.dll`, `PhysXLoader.dll`, `NxCooking.dll`) are loaded into one flat 32-bit guest address space and lifted function by function to WebAssembly by `tools/recomp/x2w_rs`. There is no CPU emulator and no interpreter: the page runs the original program's own code, against a C reimplementation of the Windows, Direct3D 9, DirectSound and XInput surface it calls.

![Mafia II in a Chrome tab at mafia2.cc: a warehouse yard on fire, with the page's status bar reading 60.1 fps at 1920x1080](docs/img/browser-warehouse-fire.webp)

*The live site in a Chrome tab. The bar at the bottom is the page's own: 60.1 fps at 1920x1080 on Apple silicon.*

| Daytime traffic in Empire Bay (local build) | Empire Bay in the snow (local build) |
|---|---|
| ![Driving a turquoise sedan past a yellow taxi and a delivery truck](docs/img/drive-day-traffic.webp) | ![Night traffic in the snow](docs/img/drive-snow-night.webp) |

### Combat

Frames from screen recordings of the game in Chrome, cropped below the address bar.

![Joe and Vito open fire in a doorway, with the page's live log under the game](docs/img/combat-doorway-log.webp)

*The page's log panel is open under the game.*

| | | |
|---|---|---|
| ![Shotgun blast on the red stairs](docs/img/combat-stairs-shotgun.webp) | ![Vito runs past a burning police car in Chinatown](docs/img/combat-chinatown-wreck.webp) | ![Shootout with the police, the siren lighting a storefront red](docs/img/combat-police-shootout.webp) |

![Vito in a burning office in Chinatown, running in a browser tab](docs/img/vito-office.webp)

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

What you need: macOS on Apple silicon (the tested path; nothing in the build is Mac-only on purpose, but nothing else has been tried), Python 3, Node 22 or later, Rust, [Emscripten](https://emscripten.org), `zstd` and `7z`. `tools/setup.sh` lists what is missing.

```sh
brew install emscripten rust node zstd sevenzip ffmpeg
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
| `tools/public/` | how this repository is produced: manifest, snapshot script, fail-closed check for personal data |

## License and credits

Code: MIT, see [LICENSE](LICENSE). Mafia II is a 2K Czech game published by 2K; this project ships none of it and is not affiliated with its owners.

Made by [Angel Miranda (@Caliko06)](https://angelmiranda.dev/).
