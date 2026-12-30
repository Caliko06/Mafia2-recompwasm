"""Which Mafia II build the recompiler pipeline targets: RN_TARGET=gog (default) or RN_TARGET=demo.

Every script (images.py, frontend census, lift_all.py, lift_dlls.py, lift_late.py, dist_build.py) reads its inputs,
outputs and per-image host hooks from here, so a target is data, not a fork. No guest address is shared between targets:
the demo exe (Feb 2011 relink) and the GOG exe (Jan 2011) differ (census/gog-full.md).

  gog   GOG Director's Cut, DRM-free: .downloads/gog/game (install root C:\\MafiaII: pc\\mafia2.exe, pc\\sds, edit).
        GOG's common.dll (a shim forwarding Steam's 18 flat exports to Galaxy.dll) is not a guest image: the host answers
        those 18 names itself, so common.dll and Galaxy.dll stay out of the image set, the lift and the dispatch table
        (census/fn/gog/p6-common-host.md). RN_GOG_WRAPPER=keep maps and lifts them again, for oracle comparisons only.
        PhysXCore/NxCooking come from the demo's pc/v2.8.3 (PhysX System Software, not in the GOG pc folder).
  demo  Public demo (Steam CEG): census/pc-demo, outputs in the original build/gen, build/img, build/full.
"""
import os
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NAME = os.environ.get("RN_TARGET", "gog")
DEMO = ROOT / "census/pc-demo"
PHYSX = ["PhysXCore.dll", "PhysXLoader.dll", "NxCooking.dll", "APEX_release.dll", "APEX_Clothing.dll",
         "APEX_Destructible.dll", "APEX_Emitter.dll", "APEX_IOFX.dll", "APEX_Particles.dll"]
MB = 0x100000

if NAME == "demo":
    SRC = {"mafia2.exe": DEMO / "mafia2.exe", **{d: DEMO / d for d in PHYSX}}
    # Guest DLL slots from 0x10000000, in this order: (file, slot size). Core gets 4 MiB, the rest 1 MiB each.
    SLOTS = [("PhysXCore.dll", 4 * MB)] + [(d, MB) for d in PHYSX[1:]]
    GEN, IMG, FULL = ROOT / "build/gen", ROOT / "build/img", ROOT / "build/full"
    CENSUS = ROOT / "census/fn"
    MANIFEST = ROOT / "census/images.json"
    INSTALL = "build/demo/Mafia II - Public Demo"
    # Host functions answering a lifted entry (lift.py): statically linked ceglib Steam IPC gate -> true (host/mafia.c).
    HOST_FUNCS = {"mafia2.exe": {0x00445200: "rn_ceg_ok"}}
    # The CPU host/cpu.c presents: the demo keeps the x87/MMX Pentium 4 its boot was proven on.
    SSE2 = False
    WINVER = 0x0501    # host OS profile: Windows XP SP2 (the 2010 demo)
    # HKLM\Software\AGEIA Technologies "PhysXCore Path" (host/win32.c): the demo ships its engine in pc/v2.8.3.
    PHYSX_PATH = "C:\\MafiaII\\pc"
elif NAME == "gog":
    GOG = ROOT / ".downloads/gog/game/pc"
    SRC = {"mafia2.exe": GOG / "mafia2.exe", "PhysXCore.dll": DEMO / "PhysXCore.dll", "NxCooking.dll": DEMO / "NxCooking.dll",
           **{d: GOG / d for d in PHYSX if d not in ("PhysXCore.dll", "NxCooking.dll")}}
    SLOTS = [("PhysXCore.dll", 4 * MB)] + [(d, MB) for d in PHYSX[1:]]
    # The GOG layer (common.dll -> Galaxy.dll) is reached only through mafia2.exe's 18 imports from common.dll, the exact
    # Steam API surface the 2010 demo imports from steam_api.dll (set equality). host/mafia.c answers both DLL names with
    # the same handlers, so neither file is a guest image: no DllMain, no 64,304 census functions, no dispatch slots.
    # RN_GOG_WRAPPER=keep restores the 12-image set (Galaxy is 10 MiB, common 1 MiB: heap_lo 0x12000000 -> 0x11000000).
    if os.environ.get("RN_GOG_WRAPPER", "").lower() in ("1", "keep", "yes", "on"):
        SRC.update({"common.dll": GOG / "common.dll", "Galaxy.dll": GOG / "Galaxy.dll"})
        SLOTS += [("common.dll", MB), ("Galaxy.dll", 10 * MB)]
    GEN, IMG, FULL = ROOT / "build/gog/gen", ROOT / "build/gog/img", ROOT / "build/gog/full"
    CENSUS = ROOT / "census/fn/gog"
    MANIFEST = CENSUS / "images.json"
    INSTALL = ".downloads/gog/game"
    # Native WASM/host fast-paths for verified statically linked MSVC CRT and zlib functions (host/fast.c; RN_NO_FAST=1 opt-out).
    # Every VA cross-verified with Capstone + objdump against GOG mafia2.exe and PhysXCore.dll.
    HOST_FUNCS = {
        "mafia2.exe": {
            0x00e73200: "rn_fast_memcpy",       # memcpy (cdecl, overlap-safe)
            0x00e75b50: "rn_fast_memcpy",       # memmove (cdecl, identical body)
            0x00e72ba0: "rn_fast_memset",       # memset (cdecl)
            0x00e788f0: "rn_fast_memchr",       # memchr (cdecl)
            0x00e7e9c0: "rn_fast_strlen",       # strlen (cdecl)
            0x00e7ebf0: "rn_fast_strcmp",       # strcmp (cdecl, returns -1/0/+1)
            0x00e7577c: "rn_fast_strncmp",      # strncmp (cdecl, returns u8 diff)
            0x00e72ae0: "rn_fast_strchr",       # strchr (cdecl)
            0x00e7eaf0: "rn_fast_strcpy",       # strcpy (cdecl)
            0x00e729a0: "rn_fast_strncpy",      # strncpy (cdecl)
            0x00e74a00: "rn_fast_ftol2_sse_exe",# _ftol2_sse (ST(0)->EAX)
            0x00e72c20: "rn_fast_cisqrt",       # _CIsqrt (ST(0)->ST(0))
            0x00e72870: "rn_fast_floor_exe",    # floor (cdecl -> ST(0))
            0x00e72750: "rn_fast_ceil_exe",     # ceil (cdecl -> ST(0))
            0x00e72d20: "rn_fast_cicos",        # _CIcos (ST(0)->ST(0))
            0x00e730d0: "rn_fast_cisin",        # _CIsin (ST(0)->ST(0))
            0x00e72f20: "rn_fast_ciacos",       # _CIacos (ST(0)->ST(0))
            0x00e7303a: "rn_fast_ciatan2",      # _CIatan2 (ST(1),ST(0)->ST(0))
            0x00e7305a: "rn_fast_cifmod",       # _CIfmod (ST(1),ST(0)->ST(0))
            0x00e74a36: "rn_fast_ftol2",        # _ftol2 (ST(0)->EDX:EAX)
            0x006128a0: "rn_fast_inflate",      # zlib 1.2.3 inflate (cdecl; whole-stream calls, else lifted)
            0x00790817: "rn_fast_mp3_synth",    # FMOD MP3 polyphase synthesis filterbank (stdcall ret 0x10; SIMD128)
            0x007947da: "rn_fast_mp3_decode",   # FMOD MP3 Layer III whole-frame decoder (host/mp3_fast.c; thiscall ret 8)
            0x01563fa0: "rn_fast_dlmalloc",     # dlmalloc 2.8.3 cdecl wrapper (Bonwick-Adams TLS magazine, RN_NO_ALLOC_MAG=1)
            0x01564050: "rn_fast_dlfree",       # dlfree 2.8.3 cdecl wrapper (Bonwick-Adams TLS magazine)
            0x01569f40: "rn_fast_dlmalloc_std4",# dlmalloc stdcall ret 4 thunk -> 0x01563fa0
            0x01569f50: "rn_fast_dlfree_std4",  # dlfree stdcall ret 4 thunk -> 0x01564050 (NULL-guarded)
            0x00410300: "rn_fast_loki_alloc",      # Loki SmallObjAllocator::Allocate (TLS magazine + dlmalloc, RN_NO_LOKI_MAG=1)
            0x00410260: "rn_fast_loki_fixed_alloc",# Loki FixedAllocator::Allocate (8 direct callers incl. CS-wrapped 0x1573de0)
            0x0040edf0: "rn_fast_loki_dealloc",    # Loki SmallObjAllocator::Deallocate (incl. 42 E9 tail-jump sites)
            0x0040def0: "rn_fast_loki_vicinity",   # Loki FixedAllocator::VicinityFind (pure leaf; 28/28 paired with 0x40e280)
            0x0040e280: "rn_fast_loki_dodealloc",  # Loki FixedAllocator::DoDeallocate (eliminates cross-thread chunk-recycle race)
            0x01762d50: "rn_fast_cubemap_render",  # C_Renderer::RenderDynamicCubeEnvMap (perf time-slice via RN_CUBEMAP_DIV)
        },
        "PhysXCore.dll": {
            0x101e19c0: "rn_fast_memcpy",       # memcpy (cdecl, overlap-safe)
            0x101e1ea0: "rn_fast_memcpy",       # memmove (cdecl, identical body)
            0x101e1e20: "rn_fast_memset",       # memset (cdecl)
            0x101ef8e0: "rn_fast_strlen",       # strlen (cdecl)
            0x101e5d50: "rn_fast_strcmp",       # strcmp (cdecl, returns -1/0/+1)
            0x101f8366: "rn_fast_strncmp",      # strncmp (cdecl, returns u8 diff)
            0x101e1d30: "rn_fast_ftol2_sse_px", # _ftol2_sse (ST(0)->EAX)
            # 0x100cb060 (shape test) stays lifted: a native body is 1.06x the shipped wasm, less than its bridge costs
            0x100cb4f0: "rn_ff_cylinder",       # force field function: cylindrical coordinates + linear kernel 0x100ce8b0
            0x10005230: "rn_cloth_solve",       # cloth constraint solver (host/physx_cloth_solve.c)
            0x1000b8a0: "rn_cloth_friction",    # friction against the touched body, its pose made once (host/physx_cloth_solve.c)
            0x10011b50: "rn_cloth_selfc",       # cloth self-collision hash pass (host/physx_cloth_solve.c)
            0x10006190: "rn_cloth_pass",        # cloth contact pass: shapes read once, box test inline (host/physx_cloth.c)
            # floor 0x101e1600 / ceil 0x101e23d0 stay direct-wasm (x2w_rs MathIntr::Floor/Ceil + direct fallback)
        },
        "APEX_IOFX.dll": {
            0x10a164b0: "rn_iofx_spin",         # the roll of every effect particle after a step (host/iofx_spin.inc)
        },
    }
    # SSE and SSE2 present: mafia2.exe's own SIMD paths and the APEX/PhysX DLLs run SSE2 without asking CPUID; the Wine
    # oracle's IsProcessorFeaturePresent(10) is 1 (census/wine-vs-windows.md).
    SSE2 = True
    # Windows 7 SP1 x86 (6.1.7601, KB2533623): the one machine profile host/ answers as (census/wine-vs-windows.md, lead
    # decision). The GOG release itself targets Vista+ (its 2018 layer needed NT 6; mafia2.exe is the same 2011 engine),
    # and the Wine oracle answers as Windows 10 (6.2): apidiff reports those as profile differences.
    WINVER = 0x0601
    # GOG has no pc/v2.8.3: the PhysX System Software the game requires (3rd/PhysX_9.10.0513_SystemSoftware.msi,
    # Registry "PhysXCore Path" = [NVIDIAPhysX]Engine) is installed at host/files.c PHYSX_DIR, from RN_PHYSX_DIR.
    PHYSX_PATH = "C:\\Program Files\\NVIDIA Corporation\\PhysX\\Engine"
else:
    raise SystemExit(f"RN_TARGET={NAME!r}: expected gog or demo")

DLLS = [d for d, _ in SLOTS]
EXE = IMG / "mafia2.exe"          # what the lifters read: the image as mapped (images.py writes it; no relocations)
EXE_CENSUS = CENSUS / "mafia2_functions.tsv"
LATE = CENSUS / "mafia2_late.tsv"
BIN = FULL / "mafia2_full"

# lift_late.py lifts each image's late entries into img_<stem>_late_000.c (mafia2_late for the exe); every other img_*.c
# belongs to a target DLL.
_EXE_LATE = "mafia2_late"
_SHARD_RE = re.compile(r"img_(.+)_\d{3}\.c$")


def dll_shard_ok(path) -> bool:
    """True when a generated img_<dll>_NNN.c belongs to the images this target lifts.

    build/gog/gen keeps the shards of images that were dropped (GOG's common.dll and Galaxy.dll when the host answers
    their 18 Steam exports, RN_GOG_WRAPPER); compiling those again would re-add 64,304 functions the dispatch table no
    longer names. lift_dlls.py prunes them, and both build paths filter them, so a stale tree cannot silently grow back.
    """
    m = _SHARD_RE.search(Path(path).name)
    if not m:
        return False
    stem = m.group(1).lower()
    stems = {Path(d).stem.lower() for d in DLLS}
    return stem == _EXE_LATE or stem in stems or (stem.endswith("_late") and stem[:-5] in stems)


def bases():
    """{file: base}: the exe at its own base (no relocations), DLL slots packed upward from 0x10000000."""
    out, at = {"mafia2.exe": 0x00400000}, 0x10000000
    for dll, size in SLOTS:
        out[dll] = at
        at += size
    return out, (at + 0xffffff) & ~0xffffff      # heap_lo: the next 16 MiB boundary above the last slot


def exec_ranges(path):
    """[(lo, hi)] of the executable sections of a PE, mapped like the loader (frontend.py, lift.py)."""
    import pefile
    pe = pefile.PE(str(path), fast_load=True)
    base, al = pe.OPTIONAL_HEADER.ImageBase, pe.OPTIONAL_HEADER.SectionAlignment
    return [(base + s.VirtualAddress,
             base + s.VirtualAddress + max(s.Misc_VirtualSize, min(s.SizeOfRawData, -(-s.Misc_VirtualSize // al) * al)))
            for s in pe.sections if s.Characteristics & 0x20000000]
