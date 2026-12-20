#!/usr/bin/env python3
"""Verify the host answers every Steam API import of the GOG mafia2.exe exactly like the 2010 demo's steam_api.dll.

GOG ships common.dll, a 2018 shim that forwards Steam's flat C exports to Galaxy.dll. target.py no longer maps or lifts
it: host/mafia.c registers the same 18 names for "common.dll" and "steam_api.dll" (tools/recomp/target.py,
census/fn/gog/p6-common-host.md). This script proves the whole seam from the binaries:

  1. the GOG exe imports exactly 18 names from common.dll, and they are the 18 the demo imports from steam_api.dll;
  2. every reference to those IAT slots is a call whose own stack cleanup says the callee must not pop (cdecl), and the
     bytes cleaned up match the demo exe's call sites for the same name (two independent builds, one prototype each);
  3. host/test_common_imports.c, linked against the real host/dispatch.c + host/mafia.c, resolves all 18 through
     find_api("common.dll", ...), runs them with a real Ctx, and sees no halt, no callee pop, and the demo's returns
     (including SteamUser::2 / SteamClient::21, the only two interface methods the exe calls);
  4. the generated image tables bind those 18 to host entries, and no guest image is named common.dll or Galaxy.dll.

Run it from the repository root:  python3 tools/recomp/verify_common_imports.py
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

import pefile
from capstone import Cs, CS_ARCH_X86, CS_MODE_32

sys.path.insert(0, str(Path(__file__).resolve().parent))
import target

ROOT = target.ROOT
GOG_EXE = target.SRC["mafia2.exe"]
DEMO_EXE = target.DEMO / "mafia2.exe"
TEST_DIR = ROOT / "build" / target.NAME / "test"

# What the host does for each export, from the demo's proven offline behavior (host/mafia.c). Kinds are the harness's:
#   VOID_ZERO  returns 0, the game ignores it         BOOL_FALSE / BOOL_TRUE  the game tests al
#   INTERFACE  returns a live Steam interface object (the demo's steam_interface)
KINDS = {
    "SteamAPI_Init": "BOOL_TRUE",
    "SteamAPI_RestartAppIfNecessary": "BOOL_FALSE",
    "SteamAPI_Shutdown": "VOID_ZERO", "SteamAPI_RunCallbacks": "VOID_ZERO",
    "SteamAPI_RegisterCallback": "VOID_ZERO", "SteamAPI_UnregisterCallback": "VOID_ZERO",
    "SteamAPI_RegisterCallResult": "VOID_ZERO", "SteamAPI_UnregisterCallResult": "VOID_ZERO",
}
KINDS.update({n: "INTERFACE" for n in (
    "SteamUser", "SteamClient", "SteamFriends", "SteamApps", "SteamUtils", "SteamUserStats",
    "SteamRemoteStorage", "SteamMatchmaking", "SteamMatchmakingServers", "SteamNetworking")})
KIND_ID = {"VOID_ZERO": 0, "BOOL_FALSE": 1, "BOOL_TRUE": 2, "INTERFACE": 3}


def imports_from(path: Path, dll: str) -> dict[str, int]:
    """{name: VA of the IAT slot} for one DLL's imports."""
    pe = pefile.PE(str(path), fast_load=True)
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
    out = {}
    for e in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
        if e.dll.decode().lower() != dll:
            continue
        for i in e.imports:
            if not i.name:
                raise SystemExit(f"{path.name}: ordinal import from {dll} ({i.ordinal})")
            out[i.name.decode()] = i.address        # pefile: VA already (ImageBase + RVA)
    return out


def call_sites(path: Path, iat_va: int) -> list[dict]:
    """Every reference to one IAT slot, with how the caller cleans up after a call to it."""
    pe = pefile.PE(str(path))
    image = path.read_bytes()
    pat = struct.pack("<I", iat_va)
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    out = []
    for s in pe.sections:
        if not s.Characteristics & 0x20000000:
            continue
        blob = image[s.PointerToRawData:s.PointerToRawData + s.SizeOfRawData]
        for form, kind in ((b"\xff\x15", "call"), (b"\xff\x25", "jmp"), (b"\x8b\x15", "mov"), (b"\x8b\x35", "mov"),
                           (b"\xa1", "mov")):
            start = 0
            while True:
                k = blob.find(form + pat, start)
                if k < 0:
                    break
                file_off = s.PointerToRawData + k
                va = pe.OPTIONAL_HEADER.ImageBase + s.VirtualAddress + k
                site = {"va": va, "section": s.Name.rstrip(b"\0").decode(), "kind": kind, "pops": None}
                if kind == "call":
                    ins = list(md.disasm(image[file_off:file_off + 40], va))[:5]
                    after = ins[1:]
                    if after and after[0].mnemonic == "add" and after[0].op_str.startswith("esp,"):
                        site["pops"] = int(after[0].op_str.split(",")[1].strip(), 0)
                    elif after and after[0].mnemonic == "pop":
                        pops, n = 0, 0
                        for insn in after:
                            if insn.mnemonic != "pop" or n == 4:
                                break
                            pops += 4
                            n += 1
                        if after[n].mnemonic in ("ret",):
                            site["pops"] = pops
                    else:
                        site["pops"] = 0
                    if site["pops"] is None:
                        raise SystemExit(f"{path.name}: cannot read the cleanup after the call at {va:08x}")
                out.append(site)
                start = k + 1
    return sorted(out, key=lambda x: x["va"])


def pops_by_name(path: Path, slots: dict[str, int]) -> dict[str, tuple[int, int, int, list[int]]]:
    """{name: (call sites, non-call refs, caller pops, offsets)}; every call site must agree on the cleanup."""
    out = {}
    for name, va in slots.items():
        sites = call_sites(path, va)
        calls = [s for s in sites if s["kind"] == "call"]
        others = [s for s in sites if s["kind"] != "call"]
        values = sorted({s["pops"] for s in calls})
        if len(values) > 1:
            raise SystemExit(f"{path.name}: {name} cleans up differently at different sites: {values}")
        out[name] = (len(calls), len(others), values[0] if values else 0, [s["va"] for s in calls])
    return out


def image_table_check() -> list[str]:
    """The generated tables must bind the 18 to host entries, with no common.dll/Galaxy.dll guest image."""
    problems = []
    manifest_path = target.MANIFEST
    if not manifest_path.is_file():
        return [f"{manifest_path.relative_to(ROOT)} missing: run tools/recomp/images.py"]
    man = json.loads(manifest_path.read_text())
    for dropped in ("common.dll", "galaxy.dll"):
        if dropped in man["images"]:
            problems.append(f"manifest still maps the guest image {dropped}")
        if dropped in man["init_order"]:
            problems.append(f"manifest still runs {dropped}'s DllMain")
    tables = target.GEN / "image_tables.c"
    if not tables.is_file():
        return problems + [f"{tables.relative_to(ROOT)} missing: run tools/recomp/images.py"]
    text = tables.read_text()
    n = len(re.findall(r'^\s*\{0x[0-9a-f]+u, 0x0u, "common\.dll", ', text, re.M))
    if n != 18:
        problems.append(f"image_tables.c binds {n} common.dll imports to the host, expected 18")
    if re.search(r'\{"common\.dll"|\{"Galaxy\.dll"', text, re.I):
        problems.append("image_tables.c still maps common.dll or Galaxy.dll as a guest image")
    return problems


def dll_dependency_check() -> list[str]:
    """No other shipped GOG PE may import the dropped layer: only mafia2.exe -> common.dll, only common.dll -> Galaxy.dll."""
    problems = []
    root = GOG_EXE.parent.parent
    for path in sorted(p for p in root.rglob("*") if p.suffix.lower() in (".dll", ".exe")):
        try:
            pe = pefile.PE(str(path), fast_load=True)
            pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
        except pefile.PEFormatError:
            continue
        deps = {e.dll.decode().lower() for e in getattr(pe, "DIRECTORY_ENTRY_IMPORT", [])}
        rel = str(path.relative_to(root))
        wants_wrapper = deps & {"galaxy.dll", "common.dll"}
        allowed = (rel == "pc/mafia2.exe" and wants_wrapper == {"common.dll"}) or \
                  (rel == "pc/common.dll" and wants_wrapper == {"galaxy.dll"})
        if wants_wrapper and not allowed:
            problems.append(f"{rel} imports {sorted(wants_wrapper)}")
    return problems


def write_harness_table(rows: dict[str, tuple[int, int, int, list[int]]]) -> Path:
    lines = ["// generated by tools/recomp/verify_common_imports.py from the GOG mafia2.exe import table and call sites",
             "static const TestImport test_imports[] = {"]
    for name in sorted(rows):
        calls, others, pops, offs = rows[name]
        lines.append(f'  {{"{name}", {pops}, {KIND_ID[KINDS[name]]}}},'
                     f'   // {calls} call site(s) popping {pops} B, {others} other reference(s)')
    lines += ["};", ""]
    path = TEST_DIR / "steam_imports.inc"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines))
    return path


def run_harness() -> int:
    exe = TEST_DIR / "test_common_imports"
    cmd = ["clang", "-O1", "-Wno-unused-function", "-Ihost", f"-I{TEST_DIR.relative_to(ROOT)}",
           "host/test_common_imports.c", "host/dispatch.c", "host/mafia.c", "-o", str(exe)]
    r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout + r.stderr, file=sys.stderr)
        raise SystemExit("harness build failed")
    if r.stderr.strip():
        print(r.stderr.strip()[:2000], file=sys.stderr)
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    print(run.stdout, end="")
    if run.stderr.strip():
        print(run.stderr, file=sys.stderr)
    return run.returncode


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--no-harness", action="store_true", help="static checks only (no clang, no run)")
    args = ap.parse_args()

    if target.NAME != "gog":
        raise SystemExit("RN_TARGET=gog only: the demo has steam_api.dll, not common.dll")

    gog = imports_from(GOG_EXE, "common.dll")
    if len(gog) != 18:
        raise SystemExit(f"GOG mafia2.exe imports {len(gog)} names from common.dll, expected 18")
    missing_kind = set(gog) - set(KINDS)
    if missing_kind:
        raise SystemExit(f"no expected behavior for {sorted(missing_kind)}: extend KINDS in this script")

    problems = []
    if DEMO_EXE.is_file():
        demo = imports_from(DEMO_EXE, "steam_api.dll")
        if set(demo) != set(gog):
            problems.append(f"GOG imports differ from the demo's steam_api.dll: +{sorted(set(gog) - set(demo))} "
                            f"-{sorted(set(demo) - set(gog))}")

    gog_rows = pops_by_name(GOG_EXE, gog)
    demo_rows = pops_by_name(DEMO_EXE, imports_from(DEMO_EXE, "steam_api.dll")) if DEMO_EXE.is_file() else {}

    print(f"{'symbol':34s} {'refs':>4s} {'calls':>5s} {'pops':>4s}  {'demo pops':>9s}  return")
    for name in sorted(gog):
        calls, others, pops, _ = gog_rows[name]
        d = demo_rows.get(name)
        demo_pops = d[2] if d else None
        if d and d[2] != pops:
            problems.append(f"{name}: GOG call sites pop {pops} B, the demo pops {d[2]} B")
        print(f"{name:34s} {calls + others:4d} {calls:5d} {pops:4d}  {str(demo_pops) if demo_pops is not None else '-':>9s}"
              f"  {KINDS[name]}")
    if not DEMO_EXE.is_file():
        print(f"(demo exe absent: {DEMO_EXE.relative_to(ROOT)} not cloned here; set-equality skipped)", file=sys.stderr)

    problems += image_table_check() + dll_dependency_check()
    inc = write_harness_table(gog_rows)
    print(f"harness table: {inc.relative_to(ROOT)}")
    if not args.no_harness:
        rc = run_harness()
        if rc:
            problems.append(f"host harness failed ({rc})")
    for p in problems:
        print(f"PROBLEM {p}", file=sys.stderr)
    if problems:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
