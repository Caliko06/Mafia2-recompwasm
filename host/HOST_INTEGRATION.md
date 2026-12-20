# First-frame host integration map

## Decision

Use the Max Payne 2 host as the execution/runtime base and lift its GPU command mailbox plus WebGPU renderer. Port Need for Speed Underground's D3D9 COM implementation onto that mailbox. Do not start with a new D3D9 implementation or the native software rasterizer: NFSU already implements D3D9 state/resource semantics and Payne already has the browser GPU transport and shader machinery. The source binary is `census/pc-demo/mafia2.exe`; `census/fn/mafia2.json` records 351 imports across 20 DLLs.

## Exact sibling files to bring over

Start with these source files (copy from the named sibling; adapt only compile/runtime seams and Mafia-specific semantics):

| Source | Files | Role |
| --- | --- | --- |
| `payne2-RE/host` | `win32.c`, `files.c`, `threads.c`, `dinput8.c`, `bink.c`, `gpu.c`, `sm1.c`, `gpu.h`, `sm1.h`, `host.h`, `rt.h` | Win32 import dispatch, virtual files, thread/timer/event services, input COM objects, Bink API, GPU mailbox/renderer, D3D shader token decode and WGSL translation, ABI/types. |
| `RE-NFSU/host` | `d3d9.c` | Direct3DCreate9 and the D3D9 COM object graph, resources, state, draw submission. Adapt GPU calls to Payne `gpu_cmd`/mailbox contract. |

Also bring the Payne renderer's required implementation units, not just the seven requested comparison files: `main.c`, `user32.c`, `gdi32.c`, `input.c`, `dispatch.c`, `dsound.c`, `free.c`, and `native.h`; inspect includes and symbols before selecting additional files. Do not copy Payne's `cpu.c` as a way around static recompilation. Its native CPU is not the target runtime. `files.c` requires Payne's file-layer interfaces; map the game's case-insensitive paths and SDS virtual filesystem onto them.

## Import delta against those implementations

These are exact imported DLL/name pairs in the census that need host coverage. Existing sibling code is a starting point, not proof the implementation has correct Mafia behavior; the final gap is confirmed only by compiling its import tables against all 351 census names.

* **D3D9:** `d3d9.dll!Direct3DCreate9` is present in NFSU `host/d3d9.c`.
* **D3DX9:** add `d3dx9_42.dll!D3DXCompileShader` and `d3dx9_42.dll!D3DXDisassembleShader`. Prefer consuming the shipped shader cache for initial rendering; implement compile/disassemble compatibility if the game calls these imports during startup.
* **PhysX:** add `physxloader.dll!NxCreatePhysicsSDK`, `NxGetCookingLib`, `NxGetFoundationSDK`, `NxGetPhysicsSDK`, `NxGetUtilLib`.
* **APEX:** add `apex_release.dll!NxCreateApexSDK`, `NxGetApexSDK`.
* **Steam:** add all 18 `steam_api.dll` imports: `SteamAPI_Init`, `SteamAPI_RegisterCallResult`, `SteamAPI_RegisterCallback`, `SteamAPI_RestartAppIfNecessary`, `SteamAPI_RunCallbacks`, `SteamAPI_Shutdown`, `SteamAPI_UnregisterCallResult`, `SteamAPI_UnregisterCallback`, `SteamApps`, `SteamClient`, `SteamFriends`, `SteamMatchmaking`, `SteamMatchmakingServers`, `SteamNetworking`, `SteamRemoteStorage`, `SteamUser`, `SteamUserStats`, `SteamUtils`. These require interface/vtable objects, not only flat function stubs.
* **Remaining DLL surface to reconcile:** `winmm` has 13 imports, `xinput1_3` 4 ordinal imports (`#2`–`#5`), `binkw32` 17 imports, `msacm32` 6, `wtsapi32` 2, `userenv` 2, `version` 3, `kernel32` 181, `user32` 55, `gdi32` 9, `advapi32` 17, `shell32` 2, `ole32` 9, `oleaut32` 2. Payne has broad kernel/user/GDI/registry/time/COM and Bink support across the named host plus `user32.c`, `gdi32.c`, `threads.c`, `win32_mp2.c`, and `bink.c`, but not all Mafia imports are registered. Generate the exact symbol-level residual from the sibling `Import` tables before integration; do not infer coverage from implementation function names. `wtsapi32`, `userenv`, `version`, `oleaut32`, `msacm32`, and XInput have no dedicated implementation among the requested files and require explicit import coverage.

The 351-import breakdown above comes from the JSON census. The paths and candidate coverage come from the actual sibling source trees. Build a mechanical set difference at integration time because aliases, ordinal imports, and COM methods make textual function-name matching incomplete.

## Shader cache format observed in the demo ZIP

The four files under `pc/shaders/` are `.sc` caches: `ShaderCache[ATF4].sc` (18,821,080 bytes), `[ATI_]` (16,903,644), `[NV__]` (16,713,052), `[UNKN]` (16,713,052). The observed cache starts with bytes `RCSC 01 00 00 00`, then a little-endian size, then `RDSC 03 00 00 00`; following fields include a record count/size and the ASCII GPU tag (`ATF4` in the sample). Records contain little-endian DWORD Direct3D shader tokens: the shown first token `0xFFFF0300` is a pixel shader 3.0 version token, followed by standard SM3 instruction/register tokens. These are compiled token streams, not HLSL text and not `.cso` blobs with a D3D9 container. Use `payne2-RE/host/sm1.c`'s SM1/SM3 token decoder as the first parser/translator candidate, but first implement/cache-index the RCSC/RDSC record framing and verify it against all four cache variants. Do not pass the complete `.sc` file directly to the token decoder.

## Assets to serve for the first boot/frame

Run `python3 tools/extract_demo_assets.py [path/to/demo.zip]`. It reads the archive in place and lists matching paths and uncompressed lengths. On the located `~/RE-MAFIA2/.downloads/demo.zip`, the requested broad roots contain 117 files totaling **133,671,027 bytes (127.48 MiB)**: `pc/shaders/`, `edit/tables/`, `pc/sds/gui/`, and all of `pc/sds_en/`. This is an inventory boundary, not a proven minimal boot set. Use runtime file-open traces to reduce the served set after the first successful scene frame; the initial gameplay scene also requires its map/city/character SDS files outside these roots.

## Fastest falsifiable sequence

1. Make the import-table set-difference report against the census and sibling registries; wire unresolved names to explicit functions/COM objects.
2. Port D3D9 calls into Payne's GPU mailbox, initially selecting cached SM3 shaders from one matching cache; parse cache framing before shader translation.
3. Run the actual statically recompiled demo through `Direct3DCreate9` and the first `Present`; record every file open and shader-cache lookup. The first frame is established only by a captured non-clear game draw in the browser renderer, not by reaching `Present` or returning success from stubs.
