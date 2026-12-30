"""Mafia II recompilation patches and manual seeds, per image of the target (tools/recomp/target.py).

Forked from payne2-RE@b6fe1ba; empty until runtime/binary evidence demands an entry.
"""
import target

LIFT_SEEDS = {
    "mafia2.exe": [],
}
PATCHES = {}
MID_HOOKS = {}
# x87 signatures (ST pops, ST pushes) of functions whose flow x2w_rs cannot derive, as their direct callers see them.
# Per image (the VAs are absolute and the images occupy disjoint ranges, so the merged flat map below is what
# x2w_rs_build.py passes as --x87-sigs; x2w_rs matches seeds by absolute VA, fc.rs X87_SEEDS).
X87_SIGS = {}
X87_SIGS_BY_IMAGE = {}
if target.NAME == "gog":
    # MSVC CRT x87 intrinsics (_CIatan2 0xe7303a, _CIfmod 0xe7305a, _CIexp 0xe7e9b1, ...): the classifiers fxam their
    # ST args and `jmp [ebx]` into the per-function handler table (atan2 0x1ab0ea0: 0xe864ac fpatan = (2,1)), so the
    # flow analysis saw no exit push and derived (2,0) for _CIatan2. The callers then pushed their two args again
    # (Ch2.1 car ride: camera 0xae3c70 leaked 2 ST slots per call -> x87 stack overflow -> real-indefinite NaN camera).
    _exe = {
        0xe84c47: (2, 1),  # two-arg classifier -> handler
        0xe84be0: (1, 1),  # one-arg classifier -> handler
        0xe8660a: (1, 1),  # result check: fstl ST0, matherr path, ST0 stays
        0xe86603: (1, 1),  # same, entry that clears a flag first
        0xe86784: (0, 1),  # fld the double at [esp+4] (fldt for NaN/inf)
    }
    X87_SIGS_BY_IMAGE["mafia2.exe"] = _exe
    X87_SIGS.update(_exe)
    # The 9 PhysX/APEX DLLs (and Galaxy/common) carry the same statically linked CRT copy: the classifier blocks are
    # byte-identical to the exe's (e.g. PhysXCore 0x101e7e60/0x101e7ec7 = exe 0xe84be0/0xe84c47). Unlike the exe they
    # are dead code there: zero inbound branch or data references in all 9 DLLs (their _CI* math took the SSE paths),
    # so no DLL caller can be poisoned - the seeds are defensive, verified per image by Unicorn (classify result:
    # exactly one ST value, the handler's math result, nothing else live).
    _dll_classifiers = {
        "PhysXCore.dll": (0x101e7e60, 0x101e7ec7),
        "NxCooking.dll": (0x10538d20, 0x10538d87),
        "APEX_release.dll": (0x10669f00, 0x10669f67),
        "APEX_Clothing.dll": (0x107a3440, 0x107a34a7),
        "APEX_Destructible.dll": (0x10850900, 0x10850967),
        "APEX_Emitter.dll": (0x10933440, 0x109334a7),
        "APEX_IOFX.dll": (0x10a2d910, 0x10a2d977),
        "APEX_Particles.dll": (0x10b19850, 0x10b198b7),
        # Galaxy's classifier is NOT dead (1 live call site 0x10d175e9/0x10d175f8) but Galaxy is only mapped under
        # RN_GOG_WRAPPER=keep (oracle runs); the seeds protect that path too.
        "Galaxy.dll": (0x110e9690, 0x110e96f7),
    }
    for _img, (_one, _two) in _dll_classifiers.items():
        _sigs = {_one: (1, 1), _two: (2, 1)}
        X87_SIGS_BY_IMAGE[_img] = _sigs
        X87_SIGS.update(_sigs)
    # host/main.c rn_probe_bone_pose: first NaN ragdoll bone pose and the skeleton callee that returned it
    # (Chapter 1 stop 0x01612390: 0x18d7f30 -> D6 builder 0x1611d70 -> getScene on a NULL NxActor).
    MID_HOOKS[0x18ba3fd] = "rn_probe_bone_pose"
    # host/main.c: Chapter 1 fault 0x0159c3f6 (NULL NxD6Joint): every PhysXCore error report, and the desc createJoint rejected.
    MID_HOOKS[0x10001090] = "rn_probe_physx_error"
    MID_HOOKS[0x1613036] = "rn_probe_joint_null"
    MID_HOOKS[0x1612434] = "rn_probe_d6_build"
    # Static CRT longjmp 0xe796f?..0xe79796 (VC20 check 0xe79751): it calls RtlUnwind (0xe79735, sets c->uw) only when the
    # SEH chain changed since _setjmp3 (0xe797a0), then `jmp [edx+0x14]` resumes past host frames. Lua errors in the
    # benchmark take the no-RtlUnwind path, so the jump itself marks the unwind (host/win32.c rn_longjmp_uw).
    MID_HOOKS[0xe79796] = "rn_longjmp_uw"
    # TinyAlloc pool constructor (this, reserve, cap): both live call sites (0x62407d Lua, 0x15b4746) pass 128 MB and 4 MB, and
    # the pool never commits past cap (0x622a47). host/win32.c rn_tiny_pool lowers the reserve argument to cap on a small window.
    MID_HOOKS[0x6234d0] = "rn_tiny_pool"
    # host/language.inc: the game's one lookup of a text by its number, 0x11ee570, has found it (zword and objdump agree): the text is
    # in ecx or in edx, its number in ebp. The player's language gives its own.
    MID_HOOKS[0x11ee5c5] = "rn_language_text"
    MID_HOOKS[0x11ee647] = "rn_language_text2"
    # Frame time 0x5a0e70(this = timer in esi): [esi+8] holds the milliseconds since the last frame, the only field its one caller
    # reads (0x4ed0a4). The game enforces its 1 ms minimum only when [0x1abfe30]+0xe is set (0x5a0eab), so a loading tick under
    # 1 ms gave 0 and 0x5acae0 divided by it. host/user32.c rn_frame_ms makes it 1 here, after the timer's base time was worked out
    # from the real number: raising eax at 0x5a0f3a instead ran the base ahead of the clock, and a negative difference gets 2^32
    # added (0x5a0f49). zword 0.2.4 and objdump agree on the bytes; zword does not model the x87 lines.
    MID_HOOKS[0x5a0f82] = "rn_frame_ms"
    # The interface's string from char* (0x486bf0): UTF-8 becomes the game's own 16-bit kind (0x486c60). zword and REA + Ghidra agree
    # (evidence ids in census/lang/NATIVE.md).
    MID_HOOKS[0x486c19] = "rn_text_room"
    MID_HOOKS[0x486c54] = "rn_text_wide"
    MID_HOOKS[0x758cf9] = "rn_language_voice"             # FMOD System::createSound: the same clip in the player's language
    # host/fast.c: DynamicCubeEnvMap 6-face loop time-slicing (1 face per call under RN_CUBEMAP_DIV; quality untouched).
    MID_HOOKS[0x1763208] = "rn_cubemap_loop_enter"
    MID_HOOKS[0x176367b] = "rn_cubemap_loop_exit"
NO_RETURN = set()


def apply(img, base, size):
    pass


def host_func(image, entry):
    """The host function answering this lifted entry of `image` (file name, any case), from target.HOST_FUNCS."""
    return {k.lower(): v for k, v in target.HOST_FUNCS.items()}.get(image.lower(), {}).get(entry)
