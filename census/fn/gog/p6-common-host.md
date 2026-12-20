# P6: GOG's common.dll answered by the host, Galaxy.dll dropped (Dec 13 2026)

P4 showed the GOG layer is not game code: `mafia2.exe` imports nothing from `Galaxy.dll`, and its 18 imports from
`common.dll` are the exact 18 Steam API names the 2010 demo imports from `steam_api.dll`. This step wires that surface at
the host boundary, so GOG's `common.dll` (1,219 fns) and `Galaxy.dll` (63,085 fns) are never mapped, lifted or dispatched.

## 1. The 18 imports (GOG `mafia2.exe` -> `common.dll`)

Measured by `tools/recomp/verify_common_imports.py` (pefile + Capstone): the IAT slot of each import, every reference to
it in `.text`/`.textnc`, and the stack cleanup the caller performs after each `call [slot]`. All 18 are `S_API ... __cdecl`
in the Steam SDK: **the caller pops its own arguments, so the callee pops only the return address** (`nargs < 0` in
`host/mafia.c`, `host/dispatch.c` call_host pops 4 bytes). "pops" is the immediate of the `add esp` (or the `pop` run)
right after the call, in bytes; the demo exe (`steam_api.dll`, Feb 2011) cleans up the same amount for every one of the 18.

| # | symbol | IAT | refs | call sites | pops | host entry | returns |
|---|---|---|---|---|---|---|---|
| 1 | SteamAPI_Init | 0x018e2570 | 2 | 1 | 0 | `SteamAPI_Init_` | true (al=1, game tests al) |
| 2 | SteamAPI_Shutdown | 0x018e2584 | 3 | 2 | 0 | `SteamAPI_Shutdown_` | 0, ignored |
| 3 | SteamAPI_RunCallbacks | 0x018e2574 | 2 | 0 | 0 | `SteamAPI_RunCallbacks_` | 0, ignored (never posted offline) |
| 4 | SteamAPI_RestartAppIfNecessary | 0x018e259c | 3 | 2 | 4 | `SteamAPI_RestartAppIfNecessary_` | false (al=0) |
| 5 | SteamAPI_RegisterCallback | 0x018e2588 | 8 | 7 | 8 | `SteamAPI_RegisterCallback_` | 0, ignored |
| 6 | SteamAPI_UnregisterCallback | 0x018e2580 | 22 | 21 | 4 | `SteamAPI_UnregisterCallback_` | 0, ignored |
| 7 | SteamAPI_RegisterCallResult | 0x018e257c | 4 | 3 | 12 | `SteamAPI_RegisterCallResult_` | 0, ignored |
| 8 | SteamAPI_UnregisterCallResult | 0x018e2578 | 13 | 12 | 12 | `SteamAPI_UnregisterCallResult_` | 0, ignored |
| 9 | SteamUser | 0x018e255c | 10 | 6 | 0 | `SteamUser_` | live `ISteamUser` object |
| 10 | SteamClient | 0x018e2564 | 13 | 12 | 0 | `SteamClient_` | live `ISteamClient` object |
| 11 | SteamFriends | 0x018e256c | 9 | 7 | 0 | `SteamFriends_` | live `ISteamFriends` object |
| 12 | SteamApps | 0x018e2590 | 8 | 6 | 0 | `SteamApps_` | live `ISteamApps` object |
| 13 | SteamUtils | 0x018e258c | 7 | 5 | 0 | `SteamUtils_` | live `ISteamUtils` object |
| 14 | SteamUserStats | 0x018e2568 | 8 | 7 | 0 | `SteamUserStats_` | live `ISteamUserStats` object |
| 15 | SteamRemoteStorage | 0x018e2598 | 7 | 6 | 0 | `SteamRemoteStorage_` | live `ISteamRemoteStorage` object |
| 16 | SteamMatchmaking | 0x018e25a0 | 5 | 4 | 0 | `SteamMatchmaking_` | live `ISteamMatchmaking` object |
| 17 | SteamMatchmakingServers | 0x018e2594 | 5 | 4 | 0 | `SteamMatchmakingServers_` | live `ISteamMatchmakingServers` object |
| 18 | SteamNetworking | 0x018e2560 | 8 | 7 | 0 | `SteamNetworking_` | live `ISteamNetworking` object |

137 references = 112 direct `call [slot]` sites + 19 linker `jmp [slot]` stubs (18 in the ILT block `0x00dd139c..0x00dd1402`,
plus `0x01872e0f` for RunCallbacks; none has a direct caller, they are address-taken only) + 6 `mov reg,[slot]` loads.
No `call` site expects the callee to pop: every non-zero cleanup is on the caller side, and the demo's identical set is
the second witness for each prototype (`RegisterCallback` 2 args, `UnregisterCallback` 1,
`RegisterCallResult`/`UnregisterCallResult` 3, `RestartAppIfNecessary` 1).

Interface objects came out of `host/mafia.c steam_interface` before this change, and the exe calls two of their methods
the demo also calls: `ISteamUser::2` `GetSteamID` (`0x018727b8`: `push` hidden CSteamID pointer, `this` in ecx) and
`ISteamClient::21` `SetWarningMessageHook` (`0x018727d9`: `push` hook, `this` in ecx). Both are thiscall, callee pops,
exactly what `ISteamUser_GetSteamID_` (nargs 1) and `ISteamClient_SetWarningMessageHook_` (nargs 1) already do.
`0x011a63e1`/`0x011a6408` read `ISteamApps` slots 6 and 7 through a cached pointer; that path stops in the host with its
own name (`ISteamApps::6`) exactly as it does on the demo today.

## 2. What changed

- `host/mafia.c`: the 18 flat exports live in one `STEAM_EXPORTS(X)` list that expands into **both** `steam_api.dll` and
  `common.dll` rows of `mafia_apis`, so the two DLL names cannot drift, and `find_api("common.dll", ...)` returns the same
  handler (same `nargs`, cdecl) the demo uses. Interface vtables keep their `steam_api.dll` slot names: they are the same
  handlers, and every cell is a host entry, so an unimplemented method halts with its own name.
- `tools/recomp/target.py`: GOG's `common.dll`/`Galaxy.dll` are no longer in `SRC`/`SLOTS`. Their imports stop being
  guest imports (`mafia2.exe`: 25 guest / 317 host -> **7 guest / 335 host**; images: 12 -> **10**), `rn_init_order` becomes
  the loader's order without the GOG layer (`apex_release, physxloader, mafia2.exe`), and `heap_lo` drops
  **0x12000000 -> 0x11000000**. `RN_GOG_WRAPPER=keep` restores the 12-image set for oracle work.
- `tools/recomp/lift_dlls.py`: `DLLS` is the only lift list, so the two images are not lifted; `prune_dropped_shards()`
  deletes `img_Galaxy_*.c` / `img_common_*.c` left in `build/gog/gen` by an older lift.
- `tools/recomp/build_wasm.py` + `dist_build.py`: `target.dll_shard_ok()` keeps a stale `img_*.c` of a dropped image out
  of the compile list; `build_wasm.py`'s existing `entries <= definitions` check then fails loudly on a stale
  `dispatch_table.c` instead of silently linking the old slots.
- `host/test_common_imports.c` + `tools/recomp/verify_common_imports.py`: the regression test below.

## 3. Savings (the dropped layer, measured in P4 on the same build)

| metric | dropped | of the 12-image build |
|---|---|---|
| census functions | **64,304** (Galaxy 63,085 + common 1,219) | 33.08% of 194,393 |
| x86 text | 7,833,088 B (7.47 MiB) | 22.4% of 34,923,008 B |
| lifted C | 232,761,986 B (221.98 MiB) | 26.68% of 872,417,298 B |
| wasm code in the real module | **152.42 MB** | 22.52% of 676.91 MB lifted code |
| dispatch slots (`dispatch_table.c`) | **64,304** of 194,394 | 33.08%; 514,432 B of 8-byte slots |
| emcc CPU (172 objects) | 986.1 s | 24.6% of 4,005.7 s |
| guest address space | 11 MiB of DLL slots | `heap_lo` 0x12000000 -> 0x11000000 |
| host import surface | 332 slots (Galaxy 265, common 85, -18 now host) | 1,531 -> 1,199 |

The lift becomes 130,090 functions / 639.66 MB C / 524.49 MB wasm code instead of 194,394 / 872.42 MB / 676.91 MB.
Built locally on this worktree (`lift_dlls.py --reuse-census --jobs 6` 32.4 s + `lift_late.py` 1.3 s): **21 shards,
145,089,974 B of DLL C, 130,090 dispatch slots (1,040,720 B)**, and **zero slots in `0x10c00000..0x11700000`** (common's
and Galaxy's old spans) in the generated `dispatch_table.c`. The 12-image table was 194,394 slots / 1,555,152 B.

## 4. Verification (run 2026-12-13 on this worktree)

```
python3 tools/recomp/images.py                 # images=10 guest_imports=22 host_imports=1199 heap_lo=0x11000000
python3 tools/recomp/lift_dlls.py --reuse-census --jobs 6   # 21,622 DLL fns, 0 failed, 0 oversized, 32.4 s
python3 tools/recomp/lift_late.py              # +1 late fn -> 130,090 slots
python3 tools/recomp/verify_common_imports.py  # table above + harness: PASS 18/18 imports resolved, 0 failure(s)
```

`verify_common_imports.py` also checks: GOG/DEMO import sets are equal; every call site's cleanup agrees across sites and
with the demo; no shipped GOG PE imports `common.dll`/`Galaxy.dll` except `mafia2.exe -> common.dll` and
`common.dll -> Galaxy.dll`; `image_tables.c` binds exactly 18 `common.dll` imports to the host and maps neither file as a
guest image. There is no `fmodex.dll` in the GOG package and no shipped PE imports one (the exe's audio imports are
`binkw32.dll`, `msacm32.dll` and `winmm.dll`), so the "no other DLL imports the layer" sweep covers all 26 shipped PEs.

The harness links the real `host/dispatch.c` + `host/mafia.c` with a 1 MiB guest, calls each of the 18 through
`rn_host_call`, and asserts: `find_api("common.dll", name)` is non-NULL and is the `steam_api.dll` handler; `nargs < 0`;
no halt; `esp` after the call is `+4` only and the pushed argument is untouched (cdecl); `eax` is 1 / 0 / live object as
in the table; every interface vtable cell is a host entry and slots 2/21 run thiscall and pop their argument; a name the
exe does not import still halts with `missing API`. Negative control: removing the `STEAM_EXPORTS(SC)` line makes 18/18
fail with "not in the host dispatch table".

## 5. UNKNOWN until a live GOG boot

- Whether the boot reaches any interface slot beyond `ISteamUser::2`/`ISteamClient::21`; if it does, the host stops with
  that slot's name (same behavior as the demo today), and the method has to be written. `ISteamApps::6/7` are the first
  candidates (`0x011a63e1`, `0x011a6408`), and nothing has verified they are reachable in Chapter 1.
- Side effects of `common.dll`'s `DllMain` / Galaxy's client bootstrap (achievements, overlay, Galaxy peer). They never
  ran on this host and are now never loaded; the game's own writes to `GalaxyPeer_default.json` (`host/files.c` note)
  came from Galaxy's thread, not from `mafia2.exe`.
- The wasm/native builds have not been relinked on this worktree. The lift itself was rerun (DLL set + late function,
  §3/§4); the exe's 108,079 shards are unaffected by the change (an import slot is an IAT read, not lifted code), so the
  only regenerated inputs are `image_tables.c` and `dispatch_table.c`. The P4 size/time shares for the dropped images
  would only be re-measured by a full `build_wasm.py`/`dist_build.py` run.
