#!/usr/bin/env python3
"""Prepare what the build reads from your own Mafia II install (tools/setup.sh runs this).

  M2_PHYSX/Engine/v2.8.3/PhysXCore.dll, PhysXCooking.dll   the PhysX 2.8.3 runtime the game loads. A GOG install has it
      inside 3rd/PhysX_9.10.0513_SystemSoftware.msi (unpacked here with 7z). On Windows the same two files are under
      "Program Files (x86)/NVIDIA Corporation/PhysX/Engine/v2.8.3" once that installer has run: copy that Engine folder
      to M2_PHYSX instead.
  M2_PE_DIR/<10 images>    mafia2.exe as it is, and the 9 DLLs with their base relocations applied for the address each
      one is mapped at (tools/recomp/target.py bases): PhysXLoader.dll and APEX_*.dll from pc/, PhysXCore.dll and
      NxCooking.dll (the PhysXCooking.dll above) from the PhysX runtime. No other byte changes.
Every output is checked against the SHA-256 of the release this port's function census was made from: the GOG
release whose pc/mafia2.exe is 24,338,944 bytes, md5 fa3fbcb858cc674cc6142622ed6ba234.
"""
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent / "recomp"))
import m2env  # noqa: E402

PHYSX_SRC = {  # file in Engine/v2.8.3 -> (name inside the installer, sha256)
    "PhysXCore.dll": ("PhysXCore.dll", "8768aade3d87fa1e782f445554582d88b62f2a2fb6070ed616fa8bb64b6f9e85"),
    "PhysXCooking.dll": ("NxCooking.dll", "fd5d8ad74b8d4dcf5ad4814622c9d14569b678a2eb5a803440fb3a241f21cd6f"),
}
IMAGES = {  # image as mapped -> sha256
    "mafia2.exe": "16c79a3be483e582719e43d7b451e887e89414be81ca7ecfc0536dd8185e6c2f",
    "PhysXCore.dll": "8768aade3d87fa1e782f445554582d88b62f2a2fb6070ed616fa8bb64b6f9e85",
    "PhysXLoader.dll": "731db5919ca9d75129a491610021f2fc18beec921f4f6140e47366d589c00ec0",
    "NxCooking.dll": "66ebf7e948776d6293bccbb81cb5f1bc2ba1c1a59c766e91769258e548cbacc5",
    "APEX_release.dll": "e3a631849e2f268286ff7a1c387799f5d5fdb81944210249ab839184d3cbc9f6",
    "APEX_Clothing.dll": "5a674503d2713ef9b966ea31c0eb74db1b1780828687c63a0813a5478b9a3e8f",
    "APEX_Destructible.dll": "906685a606c26a2e064881ed426365c33e8f11387046126fd348f0476c23c31b",
    "APEX_Emitter.dll": "c8535c5e0f1165f7c319a54cd0893310ae70802d74a586358464b1cf35ed3554",
    "APEX_IOFX.dll": "d4ee8a077884a8a408780340968d4054f2c6394b4060ec4805ca66fe74999045",
    "APEX_Particles.dll": "cb901ea7758e4cc83d5d8b584be5a940a4fdc7e14299afc381b2bbb861ac5e0f",
}


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def find(folder, name):
    """`name` in `folder`, whatever its case (the install may come from a case-sensitive unpack)."""
    return next((p for p in folder.iterdir() if p.name.lower() == name.lower()), None) if folder.is_dir() else None


def physx(game):
    dst = m2env.PHYSX / "Engine/v2.8.3"
    if all((dst / f).is_file() and sha(dst / f) == h for f, (_, h) in PHYSX_SRC.items()):
        return print(f"setup: PhysX 2.8.3 runtime already in {dst}")
    third = find(game, "3rd")
    msi = sorted(third.glob("PhysX*SystemSoftware*.msi")) if third else []
    z = shutil.which("7zz") or shutil.which("7z")
    where = ("Copy the Engine folder of an installed PhysX System Software (Windows: Program Files (x86)/NVIDIA "
             f"Corporation/PhysX/Engine, it must hold v2.8.3/PhysXCore.dll and PhysXCooking.dll) to {m2env.PHYSX}/Engine.")
    if not msi:
        sys.exit(f"setup: {game}/3rd holds no PhysX_*_SystemSoftware.msi (the GOG installer puts it there). {where}")
    if not z:
        sys.exit(f"setup: 7z is needed to unpack {msi[0].name}: brew install sevenzip")
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([z, "x", "-y", f"-o{tmp}", str(msi[0]), "PhysXCore.dll.*", "NxCooking.dll.*"],
                       check=True, stdout=subprocess.DEVNULL)
        dst.mkdir(parents=True, exist_ok=True)
        for f, (inner, h) in PHYSX_SRC.items():   # the installer carries every engine version: take 2.8.3 by content
            hit = next((p for p in Path(tmp).glob(inner + ".*") if sha(p) == h), None)
            if not hit:
                sys.exit(f"setup: {msi[0].name} has no {inner} with the 2.8.3 contents this port expects. {where}")
            shutil.copyfile(hit, dst / f)
    print(f"setup: PhysX 2.8.3 runtime unpacked from 3rd/{msi[0].name} into {dst}")


def images(game):
    import images as rebase_tool   # tools/recomp/images.py: rebase()
    import target
    pc, px = find(game, "pc"), m2env.PHYSX / "Engine/v2.8.3"
    src = {"PhysXCore.dll": px / "PhysXCore.dll", "NxCooking.dll": px / "PhysXCooking.dll"}
    m2env.PE_DIR.mkdir(parents=True, exist_ok=True)
    bad = []
    for name, base in target.bases()[0].items():
        s = src.get(name) or find(pc, name)
        if not s or not s.is_file():
            sys.exit(f"setup: {name} not found in {pc}: M2_GAME must be the folder that holds pc/mafia2.exe")
        raw = bytes(rebase_tool.rebase(s, base))
        (m2env.PE_DIR / name).write_bytes(raw)
        if hashlib.sha256(raw).hexdigest() != IMAGES[name]:
            bad.append(name)
    if bad:
        sys.exit(f"setup: {', '.join(bad)} differ from the release this port was made from (the GOG release whose mafia2.exe "
                 "is 24,338,944 bytes). The function census in census/fn/gog is for those exact files: a build from other "
                 "files is not expected to run.")
    print(f"setup: 10 program images verified by SHA-256 in {m2env.PE_DIR}")


if __name__ == "__main__":
    game = m2env.GAME
    if not find(game, "pc") or not find(find(game, "pc"), "mafia2.exe"):
        sys.exit(f"setup: no pc/mafia2.exe under {game}: pass your GOG Mafia II folder (tools/setup.sh <folder>)")
    physx(game)
    images(game)
