// Loads the guest images (build/gen/image_tables*.c, the RnImage contract of host/images.h) the way the Windows loader
// does: maps each PE at its base, binds every import slot to a guest export or a host API, runs each DLL's DllMain in
// dependency order, then the entry point of mafia2.exe. Ported from Max Payne 2 (payne2-RE host/main.c).
// Usage: build/gog/full/mafia2_full [<install root>]   (run from the repository root; default rn_default_root, the
// target's install root from tools/recomp/target.py: .downloads/gog/game, or build/demo/Mafia II - Public Demo)
// The root is C:\MafiaII: pc\mafia2.exe, pc\sds, edit, ... Native runs end after RN_SECS seconds (default 60, 0 = none).
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <pthread.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include "host.h"
#include "gpu.h"
#include "images.h"
#include "snap.h"

Ctx *g_ctx;
extern const char rn_default_root[];
void dispatch_report(void);
void rn_heap_report(Ctx *c);
void rn_stop_context(Ctx *c);
void win32_set_root(const char *game_dir);

static uint8_t *read_file(const char *path, long *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *size = ftell(f);
    if (*size <= 0) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc((size_t)*size);
    if (!p || fread(p, 1, (size_t)*size, f) != (size_t)*size) { fclose(f); free(p); return NULL; }
    fclose(f);
    return p;
}

// Return addresses on the guest stack: values inside an image that follow a call instruction.
void rn_backtrace(Ctx *c) {
    char line[512] = "";
    int n = 0;
    uint32_t hi = ld(c, c->fs + 4, 4);
    for (uint32_t a = c->r[ESP]; a + 4 <= hi && n < 40; a += 4) {
        uint32_t v = ld(c, a, 4);
        if (image_of(v) < 0 || v < IMAGE_BASE + 0x1006) continue;
        const uint8_t *p = c->mem + v;
        if (p[-5] == 0xe8 || (p[-2] == 0xff && (p[-1] & 0x38) == 0x10) || (p[-6] == 0xff && (p[-5] & 0x38) == 0x10) ||
            (p[-3] == 0xff && (p[-2] & 0x38) == 0x10) || (p[-7] == 0xff && (p[-6] & 0x38) == 0x10)) {
            snprintf(line + strlen(line), sizeof line - strlen(line), " %08x", v);
            n++;
        }
    }
    rn_log("stack:%s", line);
}

#ifndef __EMSCRIPTEN__
static void *watchdog(void *arg) {
    unsigned secs = (unsigned)(uintptr_t)arg;
    // RN_SAMPLE=<s>: every s seconds, the main thread's guest return addresses (where a long stall spends time).
    unsigned every = getenv("RN_SAMPLE") ? (unsigned)atoi(getenv("RN_SAMPLE")) : 0;
    for (unsigned t = 1; t <= secs; t++) {
        sleep(1);
        if (every && t % every == 0) { rn_log("sample at %u s, esp %08x:", t, g_ctx->r[ESP]); rn_backtrace(g_ctx); rn_heap_report(g_ctx); }
    }
    dispatch_report();
    dispatch_threads_report();
    rn_prof_va_stop();
    rn_log("RN_SECS: stopped after %u s (no stop reached)", secs);
    _exit(0);
}
#endif

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

// Maps one guest image (a PE already based at m->base) at its base: headers, then each section's raw data.
static int map_image(Ctx *c, const RnImage *m) {
    long fsize;
    uint8_t *pe = read_file(m->file, &fsize);
    if (!pe) { fprintf(stderr, "cannot read %s (run from the repository root)\n", m->file); return 0; }
    const uint8_t *nt = pe + rd32(pe + 0x3c);
    const uint8_t *opt = nt + 24;
    uint32_t nsec = rd16(nt + 6), optsz = rd16(nt + 20);
    if (rd32(opt + 28) != m->base) { fprintf(stderr, "%s: image base %08x, table says %08x\n", m->name, rd32(opt + 28), m->base); return 0; }
    memcpy(c->mem + m->base, pe, rd32(opt + 60));
    const uint8_t *sec = opt + optsz;
    uint32_t al = rd32(opt + 32);                       // SectionAlignment
    for (uint32_t k = 0; k < nsec; k++, sec += 40) {
        uint32_t va = rd32(sec + 12), raw = rd32(sec + 16), off = rd32(sec + 20), vs = rd32(sec + 8);
        // Like the Windows loader: min(SizeOfRawData, VirtualSize rounded up to SectionAlignment) bytes from the file.
        uint32_t span = vs ? (vs + al - 1) / al * al : raw;
        memcpy(c->mem + m->base + va, pe + off, raw < span ? raw : span);
    }
    free(pe);
    return 1;
}

#ifdef __EMSCRIPTEN__
uint32_t rn_guest_mem = 0x50000000u;
#endif
#if defined(RN_GUARD) && defined(__EMSCRIPTEN__) && !defined(RN_REF_MAP)
// RN_GUARD (host/rt.h): guest memory is wasm [0, RN_GUEST_END). Linked with -sGLOBAL_BASE=RN_GUEST_END
// (tools/recomp/x2w_rs_build.py): static data, the stack and every malloc lie above it, so no host byte is guest memory.
extern char __global_base;
#define RN_GUARD_MEM 1
#endif
struct timespec rn_proc_t0;
int main(int argc, char **argv) {
    clock_gettime(CLOCK_MONOTONIC, &rn_proc_t0);
    const char *root = argc >= 2 ? argv[1] : rn_default_root;
    win32_set_root(root);
    if (argc > 3 && !strcmp(argv[2], "--shot")) gpu_set_shot(argv[3]);
    // RN_RASTER=0 (native diagnostics only): skip the CPU reference rasterizer (host/gpu.c), which interprets every pixel
    // shader on the CPU; GOG boot13 spent 98% of the main thread in sm3_run_ps under one GetRenderTargetData. Packets are
    // then dropped: readbacks leave their destination as it was and no query completes. Not a renderer, a way to reach
    // later boot stages natively; the frames themselves are web/gpu.js's (Chrome) or the oracle's with RN_RASTER unset.
    if (getenv("RN_RASTER") && !strcmp(getenv("RN_RASTER"), "0")) gpu_set_oracle(0);
    rn_nantrace = getenv("RN_NANTRACE") && *getenv("RN_NANTRACE") == '1';
#ifndef __EMSCRIPTEN__
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *lim = getenv("RN_SECS");
    unsigned secs = lim ? (unsigned)atoi(lim) : 60;
    pthread_t wd;
    if (secs) { pthread_create(&wd, NULL, watchdog, (void *)(uintptr_t)secs); pthread_detach(wd); }
#endif

    static Ctx ctx;
    Ctx *c = g_ctx = &ctx;
    c->memsz = GUEST_MEM;
    const char *s = getenv("RN_GUEST_MB");
    if (s && *s) {
        char *end;
        unsigned long mb = strtoul(s, &end, 10);
        if (*end || mb <= (HEAP_LO >> 20) || mb > (HOST_BASE >> 20)) {
            fprintf(stderr, "RN_GUEST_MB must be between %u and %u\n", (HEAP_LO >> 20) + 1, HOST_BASE >> 20);
            return 2;
        }
        c->memsz = (uint32_t)mb << 20;
    }
    // Only an explicit low-memory profile shrinks the file cache. Compact builds also
    // set RN_LOWMEM below for stacks and GPU arenas, even on high-memory desktops.
    const char *lowmem = getenv("RN_LOWMEM");
    if (lowmem && !strcmp(lowmem, "1")) setenv("RN_FILECACHE_MB", "24", 0);
#if RN_GUARD_MEM
#if RN_MEM_END < 0xffff0000u
    // Compact zero-base profile (2.375 GiB SAB, --compact-mem): bound host thread stacks (2 MB vs 16 MB), file cache (48 MB), and GPU arenas.
    if (!getenv("RN_LOWMEM")) setenv("RN_LOWMEM", "1", 0);
    if (!getenv("RN_FILECACHE_MB")) setenv("RN_FILECACHE_MB", "48", 0);
#endif
    if (c->memsz > RN_GUEST_END) {
        rn_log("RN_GUARD: clamping RN_GUEST_MB %u -> %u MB (compact zero-base build)", c->memsz >> 20, RN_GUEST_END >> 20);
        c->memsz = RN_GUEST_END;
    }
    if ((uintptr_t)&__global_base < RN_GUEST_END ||
        __builtin_wasm_memory_size(0) != RN_MEM_END >> 16) {
        fprintf(stderr, "RN_GUARD: guest memory %#x must fit [0, %#x), host data (global base %#lx) above it, "
                "in a %u-page memory\n", c->memsz, RN_GUEST_END, (unsigned long)(uintptr_t)&__global_base, RN_MEM_END >> 16);
        return 2;
    }
    rn_guest_mem = c->memsz;
    uintptr_t base = RN_GUEST_BASE;
    __asm__("" : "+r"(base));       // c->mem is the null pointer: keep clang from treating c->mem + a as UB here
    c->mem = (uint8_t *)base;       // fresh wasm pages are zero, never handed out by malloc (its heap is above)
#else
#ifdef __EMSCRIPTEN__
    rn_guest_mem = c->memsz;
    c->mem = malloc(c->memsz);      // fresh wasm pages are zero; only the pages the game touches become resident
#else
    c->mem = calloc(1, c->memsz);
#endif
    if (!c->mem) { fprintf(stderr, "cannot allocate guest memory\n"); return 2; }
#endif
    // RN_SNAP_LOAD=<file> (host/snap.c): the host's own init, then the saved process instead of the boot. Nothing is mapped,
    // bound or run here: guest memory, the host tables and every thread come from the snapshot.
    const char *snap = getenv("RN_SNAP_LOAD");
    if (snap && *snap) {
        win32_init(c, rn_images[0].size);
        threads_init(c);
        finit(c);
        rn_log("snap: restoring %s, guest memory %u MB", snap, c->memsz >> 20);
        if (!snap_load(c, snap)) { fprintf(stderr, "snap: cannot restore %s\n", snap); return 2; }
        return 0;
    }
    for (uint32_t k = 0; k < rn_image_count; k++)
        if (!map_image(c, &rn_images[k])) return 2;
#ifdef __EMSCRIPTEN__
    // The page wrote the PE files into MEMFS only for map_image; nothing reads them again (memdiff is native only), so
    // drop them instead of holding their JS ArrayBuffers for the whole session.
    for (uint32_t k = 0; k < rn_image_count; k++) unlink(rn_images[k].file);
#endif
    // Imports: a slot gets the export of another guest image, or the fake address of its host function.
    uint32_t n_guest = 0, n_handled = 0, n_missing = 0;
    for (uint32_t k = 0; k < rn_slot_count; k++) {
        const RnSlot *sl = &rn_slots[k];
        st(c, sl->slot, sl->guest ? sl->guest : host_addr_of(sl->dll, sl->name), 4);
        if (sl->guest) n_guest++;
        else if (find_api(sl->dll, sl->name)) n_handled++;
        else {
            n_missing++;
            int owner = image_of(sl->slot);
            if (getenv("RN_IMPORTS")) rn_log("import missing: %s %s!%s", owner >= 0 ? rn_images[owner].name : "?", sl->dll, sl->name);
        }
    }
    rn_log("imports: %u guest-bound, %u host handled, %u host missing (halt on call), total %u",
           n_guest, n_handled, n_missing, rn_slot_count);

    win32_init(c, rn_images[0].size);
    rn_chapter_install(c);       // RN_CHAPTER (host/chapter.inc): off unless set
    rn_card_install(c);          // host/lua_host.inc: the title card over the load, unless RN_CARD=0
    image_tls_init(c);
    threads_init(c);
    rn_prof_va_init(c);
    finit(c);
    c->fcw = 0x27f;              // Windows starts threads with 53-bit precision, all exceptions masked
    c->r[ESP] = STACK_HI - 16;
    rn_log("%u images mapped, guest memory %u MB, game root %s", rn_image_count, c->memsz >> 20, root);
    // The loader initialises DLLs in dependency order (tools/recomp/images.py); plugins wait for their LoadLibraryA.
    for (uint32_t k = 0; k < rn_init_count; k++) {
        int i = (int)rn_init_order[k];
        if (rn_images[i].dll && !image_load(c, i)) { if (!c->halt) rn_halt(c, "image_load failed for %s", rn_images[i].name); rn_stop(c); return 0; }
    }
    image_tls_callbacks(c, 0, 1);
    if (c->halt) { rn_stop(c); return 0; }
    uint32_t entry = rn_images[0].entry;
    c->r[ESP] -= 4;
    st(c, c->r[ESP], host_addr_of("rn", "entry_returned"), 4);
    rn_log("%s entry %08x", rn_images[0].name, entry);
    rn_call(c, entry);
    if (!c->halt && c->ret != host_addr_of("rn", "entry_returned")) rn_halt(c, "a return to %08x reached the program base", c->ret);
    rn_stop(c);
    return 0;
}

// Called with the GIL held by the thread that stopped: report and end every thread.
// RN_MEMDIFF=lo-hi (hex): at the stop, the runs of guest bytes in [lo, hi) that differ from the image file as mapped
// (what an integrity hash over that range sees changed). Native only.
static void memdiff(Ctx *c, const char *spec) {
    uint32_t lo = 0, hi = 0;
    if (sscanf(spec, "%x-%x", &lo, &hi) != 2 || hi <= lo) return;
    int img = image_of(lo);
    if (img < 0) { rn_log("memdiff: %08x is in no image", lo); return; }
    long fsize;
    uint8_t *pe = read_file(rn_images[img].file, &fsize);
    if (!pe) return;
    const uint8_t *nt = pe + rd32(pe + 0x3c), *opt = nt + 24, *sec = opt + rd16(nt + 20);
    uint32_t base = rn_images[img].base, runs = 0, bytes = 0;
    for (uint32_t k = 0; k < rd16(nt + 6); k++, sec += 40) {
        uint32_t va = base + rd32(sec + 12), raw = rd32(sec + 16), off = rd32(sec + 20);
        for (uint32_t a = va > lo ? va : lo; a < hi && a < va + raw; a++) {
            if (c->mem[a] == pe[off + a - va]) continue;
            uint32_t e = a;
            while (e < hi && e < va + raw && c->mem[e] != pe[off + e - va]) e++;
            if (runs++ < 24) rn_log("memdiff: %08x..%08x (%u bytes) first %02x -> %02x", a, e, e - a, pe[off + a - va], c->mem[a]);
            bytes += e - a;
            a = e;
        }
    }
    rn_log("memdiff %08x-%08x: %u runs, %u bytes differ from %s", lo, hi, runs, bytes, rn_images[img].file);
    free(pe);
}

void rn_stop(Ctx *c) {
    if (getenv("RN_MEMDIFF")) memdiff(c, getenv("RN_MEMDIFF"));
    rn_stop_context(c);
    reg_flush();
    dispatch_report();
    dispatch_threads_report();
    rn_prof_va_stop();
    rn_log("eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x",
           c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7]);
    // The words each register points at: an object's vtable (RTTI in the exe) and its first members.
    static const char *const rname[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    for (int k = 0; k < 8; k++) {
        uint32_t a = c->r[k];
        if (k != 4 && a >= 0x10000 && a <= c->memsz - 16)
            rn_log("  [%s] %08x %08x %08x %08x", rname[k], ld(c, a, 4), ld(c, a + 4, 4), ld(c, a + 8, 4), ld(c, a + 12, 4));
    }
    rn_backtrace(c);
    // A native run that stops on anything but a clean ExitProcess(0) or a plain return must not look like success.
    exit(c->why && strcmp(c->why, "ExitProcess(0)") ? 2 : 0);
}

// MID_HOOK at GOG mafia2 0x18ba3fd (tools/recomp/patches.py): ragdoll bone world pose. 0x18ba3c0 asks the skeleton at
// [this+0x40] for bone matrix B (vtable +0x54, mode 3; pointer stored at [esp+0xc]), the entity matrix A (0x1410bc0 into
// esp+0x40), multiplies them and orthonormalizes (0xfc6ec0). The 3D Chapter 1 stop at 0x01612390 has NaN bone poses: the
// actor wrappers (ctor 0x15e9bc0) get no NxActor from createActor (NxScene vtable +0x1c, 0x15ea032) and the D6 joint
// builder 0x1611d70 calls getScene on NULL. Logs the first NaN B or A with the skeleton callee that returned it.
static int f32_nan(Ctx *c, uint32_t p, int n) {
    if (p < LOW || p + 4u * n > c->memsz) return -1;
    for (int k = 0; k < n; k++) if ((ld(c, p + 4u * k, 4) & 0x7fffffffu) > 0x7f800000u) return 1;
    return 0;
}
// PhysXCore 2.8.3 0x10001090: the SDK error reporter (code, file, line, 0, fmt, ...). NpScene::createJoint (0x100e6210)
// reports through it before each NULL it returns: desc.isValid() (line 0x437), hardware/software actors (0x43e), no
// dynamic actor (0x442), and the write-lock skip ("WriteLock is still acquired", 0x1020a2b8 via 0x100e6ee0).
static const char *guest_str(Ctx *c, uint32_t p) {
    if (p < LOW || p >= c->memsz) return "?";
    return memchr(c->mem + p, 0, c->memsz - p > 256 ? 256 : c->memsz - p) ? (const char *)c->mem + p : "?";
}
// mafia2 0x1613036, just after NxScene::createJoint(&desc) at 0x1613034: on NULL, dump the NxD6JointDesc (esp+0x20) and
// evaluate the checks of its isValid (0x15771b0) here, so one run names the rejected field.
static void dump_joint_desc(Ctx *c, uint32_t d, int n) {
    uint32_t a0 = ld(c, d + 8, 4), a1 = ld(c, d + 0xc, 4);
    float f[0x68 / 4];
    for (int k = 0; k < 0x68 / 4; k++) { uint32_t v = ld(c, d + 4 * k, 4); memcpy(&f[k], &v, 4); }
    rn_log("joint desc #%d tid %x desc %08x vt %08x type %u actor %08x/%08x (vt %08x/%08x) maxF %g maxT %g extrap %g accel %u",
           n, ld(c, c->fs + 0x24, 4), d, ld(c, d, 4), ld(c, d + 4, 4), a0, a1, a0 >= LOW ? ld(c, a0, 4) : 0,
           a1 >= LOW ? ld(c, a1, 4) : 0, f[0x58 / 4], f[0x5c / 4], f[0x60 / 4], ld(c, d + 0x64, 4));
    for (int i = 0; i < 2; i++) {
        float *nn = &f[0x10 / 4 + 3 * i], *ax = &f[0x28 / 4 + 3 * i], *an = &f[0x40 / 4 + 3 * i];
        rn_log("  [%d] normal %g %g %g (|n|^2-1 %g) axis %g %g %g (|a|^2-1 %g) dot %g anchor %g %g %g", i, nn[0], nn[1], nn[2],
               nn[0] * nn[0] + nn[1] * nn[1] + nn[2] * nn[2] - 1, ax[0], ax[1], ax[2], ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2] - 1,
               nn[0] * ax[0] + nn[1] * ax[1] + nn[2] * ax[2], an[0], an[1], an[2]);
    }
    for (int r = 0x68; r < 0x1b0; r += 0x20)
        rn_log("  desc+%03x %08x %08x %08x %08x %08x %08x %08x %08x", r, ld(c, d + r, 4), ld(c, d + r + 4, 4), ld(c, d + r + 8, 4),
               ld(c, d + r + 12, 4), ld(c, d + r + 16, 4), ld(c, d + r + 20, 4), ld(c, d + r + 24, 4), ld(c, d + r + 28, 4));
}
void rn_probe_joint_null(Ctx *c) {
    static _Atomic int n;
    if (c->r[EAX] || n++ >= 16) return;
    dump_joint_desc(c, c->r[ESP] + 0x20, n);
}
extern int rn_nantrace; void rn_nan_ring_dump(Ctx *c, const char *why);
void rn_probe_physx_error(Ctx *c) {
    static _Atomic int n, nj;
    uint32_t esp = c->r[ESP], fmt = ld(c, esp + 0x14, 4), joint = ld(c, esp, 4) == 0x100e626cu;
    if (joint ? nj++ >= 16 : n >= 64) return;
    n++;
    if (n == 2 && rn_nantrace) rn_nan_ring_dump(c, "physx error #2");
    rn_log("physx error #%d tid %x code %u line %u caller %08x: %s [%s]", n, ld(c, c->fs + 0x24, 4), ld(c, esp + 4, 4),
           ld(c, esp + 0xc, 4), ld(c, esp, 4), guest_str(c, fmt), strstr(guest_str(c, fmt), "%s") ? guest_str(c, ld(c, esp + 0x18, 4)) : "");
    if (!joint) return;                          // createJoint's desc.isValid() exit: ebx is the desc (0x100e622e)
    void rn_backtrace(Ctx *);
    rn_backtrace(c);
    dump_joint_desc(c, c->r[EBX], n);
}
// mafia2 0x1612434: the ragdoll D6 builder 0x1611d70 calls NxScene::createJoint(&desc). Its frames come from the two bone
// records (args 0/1 at builder esp+0x214/0x218: +4 NxActor, +8 NxMat34 world pose) and two world matrices (args 2/3):
// 0x1580b40 / 0x1580c30 take each world anchor/axis/normal into the bone's frame. On a frame isValid (0x15771b0) rejects,
// dump the four matrices with their row norms so one run says whether the bone pose or the transform is wrong.
static float fget(Ctx *c, uint32_t a) { uint32_t v = ld(c, a, 4); float f; memcpy(&f, &v, 4); return f; }
static int frame_bad(Ctx *c, uint32_t d, int i) {
    float n[3], a[3];
    for (int k = 0; k < 3; k++) { n[k] = fget(c, d + 0x10 + 12 * i + 4 * k); a[k] = fget(c, d + 0x28 + 12 * i + 4 * k); }
    float nn = n[0] * n[0] + n[1] * n[1] + n[2] * n[2], aa = a[0] * a[0] + a[1] * a[1] + a[2] * a[2], dt = n[0] * a[0] + n[1] * a[1] + n[2] * a[2];
    return !(fabsf(nn - 1) <= 0.1f && fabsf(aa - 1) <= 0.1f && fabsf(dt) <= 0.1f);
}
static void dump_mat34(Ctx *c, const char *tag, uint32_t m) {
    float f[12];
    for (int k = 0; k < 12; k++) f[k] = fget(c, m + 4 * k);
    rn_log("  %s %08x rows (%g %g %g) (%g %g %g) (%g %g %g) t (%g %g %g) |r|^2 %g %g %g", tag, m, f[0], f[1], f[2], f[3], f[4], f[5],
           f[6], f[7], f[8], f[9], f[10], f[11], f[0] * f[0] + f[1] * f[1] + f[2] * f[2], f[3] * f[3] + f[4] * f[4] + f[5] * f[5],
           f[6] * f[6] + f[7] * f[7] + f[8] * f[8]);
}
void rn_probe_d6_build(Ctx *c) {
    static _Atomic int n;
    uint32_t esp = c->r[ESP], d = ld(c, esp, 4);
    int b0 = frame_bad(c, d, 0), b1 = frame_bad(c, d, 1);
    if (!(b0 | b1) || n++ >= 8) return;
    uint32_t r0 = ld(c, esp + 4 + 0x214, 4), r1 = ld(c, esp + 4 + 0x218, 4);
    rn_log("d6-build #%d tid %x desc %08x bad frame0 %d frame1 %d; bone records %08x (actor %08x) %08x (actor %08x); ret %08x",
           n, ld(c, c->fs + 0x24, 4), d, b0, b1, r0, ld(c, r0 + 4, 4), r1, ld(c, r1 + 4, 4), ld(c, esp + 4 + 0x210, 4));
    uint32_t snap[2][12];
    for (int b = 0; b < 2; b++) for (int k = 0; k < 12; k++) snap[b][k] = ld(c, (b ? r1 : r0) + 8 + 4 * k, 4);
    dump_mat34(c, "bone0", r0 + 8);
    dump_mat34(c, "bone1", r1 + 8);
    nanosleep(&(struct timespec){0, 2000000}, NULL);   // a concurrent writer of the pose changes it under us
    for (int b = 0; b < 2; b++) {
        int diff = 0;
        for (int k = 0; k < 12; k++) diff += snap[b][k] != ld(c, (b ? r1 : r0) + 8 + 4 * k, 4);
        rn_log("  bone%d pose words changed within 2 ms: %d", b, diff);
        if (diff) dump_mat34(c, b ? "bone1'" : "bone0'", (b ? r1 : r0) + 8);
    }
    dump_mat34(c, "arg2 ", ld(c, esp + 4 + 0x21c, 4));
    dump_mat34(c, "arg3 ", ld(c, esp + 4 + 0x220, 4));
}
// Largest |cos| between the columns of a 3x4 row-major pose (rotation in lanes 0-2): 0 for a rotation, any scale allowed.
static float pose_skew(Ctx *c, uint32_t p) {
    if (p < LOW || p + 48 > c->memsz) return -1;
    float m[3][3], col[3][3], worst = 0;
    for (int r = 0; r < 3; r++) for (int k = 0; k < 3; k++) m[r][k] = fget(c, p + 16 * r + 4 * k);
    for (int k = 0; k < 3; k++) {
        float l = sqrtf(m[0][k] * m[0][k] + m[1][k] * m[1][k] + m[2][k] * m[2][k]);
        for (int r = 0; r < 3; r++) col[k][r] = l > 0 ? m[r][k] / l : 0;
    }
    for (int i = 0; i < 3; i++) for (int j = i + 1; j < 3; j++) {
        float d = fabsf(col[i][0] * col[j][0] + col[i][1] * col[j][1] + col[i][2] * col[j][2]);
        if (d > worst) worst = d;
    }
    return worst;
}
static void log_pose(Ctx *c, const char *tag, uint32_t p) {
    rn_log("  %s %08x (%g %g %g %g) (%g %g %g %g) (%g %g %g %g) skew %g", tag, p, fget(c, p), fget(c, p + 4), fget(c, p + 8),
           fget(c, p + 12), fget(c, p + 16), fget(c, p + 20), fget(c, p + 24), fget(c, p + 28), fget(c, p + 32), fget(c, p + 36),
           fget(c, p + 40), fget(c, p + 44), pose_skew(c, p));
}
int rn_nantrace;
void rn_nan_birth(Ctx *c) {
    uint32_t n = ld(c, 0x1004, 4);
    st(c, 0x4000 + 4 * (n & 0x1fff), ld(c, 0x1000, 4), 4);
    st(c, 0x1004, n + 1, 4);
}
// sse_lift.py X2W_NAN_TRACE: lane k of r is NaN while lane k of a and b are not.
void rn_sse_birth(Ctx *c, const void *a, const void *b, const void *r, int dbl) {
    if (!rn_nantrace) return;
    for (int k = 0; k < (dbl ? 2 : 4); k++) {
        int na, nb, nr;
        if (dbl) { double x, y, z; memcpy(&x, (const char *)a + 8 * k, 8); memcpy(&y, (const char *)b + 8 * k, 8); memcpy(&z, (const char *)r + 8 * k, 8); na = x != x; nb = y != y; nr = z != z; }
        else { float x, y, z; memcpy(&x, (const char *)a + 4 * k, 4); memcpy(&y, (const char *)b + 4 * k, 4); memcpy(&z, (const char *)r + 4 * k, 4); na = x != x; nb = y != y; nr = z != z; }
        if (nr && !na && !nb) { uint32_t v = ld(c, 0x1000, 4); st(c, 0x1000, v | 0x80000000u, 4); rn_nan_birth(c); st(c, 0x1000, v, 4); return; }
    }
}
// x2w_rs --nan-trace ring (tools/recomp/x2w_rs/src/fc.rs NAN_TRACE): guest VAs of NaNs born from non-NaN operands.
void rn_nan_ring_dump(Ctx *c, const char *why) {
    uint32_t n = ld(c, 0x1004, 4);
    rn_log("NANRING %s: %u births (last 8192, oldest first)", why, n);
    uint32_t lo = n > 0x2000 ? n - 0x2000 : 0;
    for (uint32_t i = lo; i < n; i += 8) {
        char b[160]; int k = 0;
        for (uint32_t j = i; j < i + 8 && j < n; j++) k += snprintf(b + k, sizeof b - k, " %08x", ld(c, 0x4000 + 4 * (j & 0x1fff), 4));
        rn_log("NANRING %6u:%s", i, b);
    }
}
// X2W_NAN_TRACE build + RN_NANTRACE=1: lifted C calls this at every function entry. The x87 stack there holds only
// the callee's ST arguments (MSVC: none, or 1-2 for the CRT _CI* intrinsics); more means a direct<->C boundary pushed
// without popping (wrong x87 signature, tools/recomp/patches.py X87_SIGS), which ends in a push onto a full stack.
void rn_x87chk(Ctx *c, uint32_t va) {
    static int n;
    int pc = __builtin_popcount(c->ftag & 0xff);
    if (pc >= 1 && !(va >= 0xe70000 && va < 0xe90000) && n++ < 60) // skip the exe's CRT x87 intrinsics (ST args)
        rn_log("X87IN f_%x ret %08x depth %d st0 %g st1 %g", va, ld(c, c->r[ESP], 4), pc, *fr(c, 0), *fr(c, 1));
}
void rn_x87ovf(Ctx *c) { static int n; if (n++ < 20) rn_log("X87OVF #%d push onto a full x87 stack near %08x", n, ld(c, 0x1000, 4)); }
void rn_probe_bone_pose(Ctx *c) {
    static int hits;
    static _Atomic int skews;
    uint32_t esp = c->r[ESP], self = c->r[ESI], b = ld(c, esp + 0xc, 4), a = esp + 0x40;
    int nb = f32_nan(c, b, 12), na = f32_nan(c, a, 12);
    float sb = pose_skew(c, b), sa = pose_skew(c, a);
    if ((sb > 0.05f || sa > 0.05f) && nb <= 0 && na <= 0 && skews++ < 24) {
        uint32_t skel = ld(c, self + 0x40, 4), vt = skel >= LOW ? ld(c, skel, 4) : 0, fn = vt >= LOW ? ld(c, vt + 0x54, 4) : 0;
        uint32_t snap[12];
        for (int k = 0; k < 12; k++) snap[k] = ld(c, b + 4 * k, 4);
        rn_log("bone-skew #%d tid %x this %08x bone %u: B skew %g A skew %g; skeleton %08x +0x54 -> %08x; entity %08x", skews,
               ld(c, c->fs + 0x24, 4), self, c->mem[c->r[EBP] + 0xc], sb, sa, skel, fn, ld(c, self + 0x3c, 4));
        log_pose(c, "B", b);
        log_pose(c, "A", a);
        nanosleep(&(struct timespec){0, 2000000}, NULL);
        int diff = 0;
        for (int k = 0; k < 12; k++) diff += snap[k] != ld(c, b + 4 * k, 4);
        rn_log("  B words changed within 2 ms: %d", diff);
        if (diff) log_pose(c, "B'", b);
        // The world-matrix cache (0x14704f0 makes it, ctor 0x1463480): +0x24 world[count], +0x34/+0x38 two local-pose
        // layers [count] (48 B each), +0x3c/+0x40 per-bone 16-bit arrays, +0x08 count. Which stage is already wrong?
        uint32_t own = skel >= LOW ? ld(c, skel + 0x3c, 4) : 0, cache = own >= LOW ? ld(c, own + 0xcc, 4) : 0;
        if (cache >= LOW) {
            uint32_t world = ld(c, cache + 0x24, 4), cnt = ld(c, cache + 8, 4), idx = (b - world) / 48;
            rn_log("  cache %08x count %u world %08x idx %u (exact %d) +0c %u +10 %08x +14 %08x +18 %08x +1c %08x +20 %08x +55 %u +56 %u",
                   cache, cnt, world, idx, (b - world) % 48 == 0, ld(c, cache + 0xc, 4), ld(c, cache + 0x10, 4), ld(c, cache + 0x14, 4),
                   ld(c, cache + 0x18, 4), ld(c, cache + 0x1c, 4), ld(c, cache + 0x20, 4), c->mem[cache + 0x55], c->mem[cache + 0x56]);
            if ((b - world) % 48 == 0 && idx < cnt)
                for (int L = 0; L < 2; L++) {
                    uint32_t lay = ld(c, cache + 0x34 + 4 * L, 4), w = ld(c, cache + 0x3c + 4 * L, 4);
                    if (lay >= LOW) log_pose(c, L ? "local1" : "local0", lay + 48 * idx);
                    if (w >= LOW) rn_log("  weight%d[%u] %04x", L, idx, ld(c, w + 2 * idx, 2));
                }
        }
    }
    if (nb <= 0 && na <= 0) return;
    if (hits++ >= 16) return;
    uint32_t skel = ld(c, self + 0x40, 4), vt = skel >= LOW ? ld(c, skel, 4) : 0, fn = vt >= LOW ? ld(c, vt + 0x54, 4) : 0;
    uint32_t idx = c->mem[c->r[EBP] + 0xc], bones = ld(c, self + 0xc, 4), bone = bones + idx * 16 + 8;
    rn_log("bone-nan #%d this %08x bone %u: B %08x nan=%d A nan=%d; skeleton %08x vtable %08x +0x54 -> %08x; entity %08x",
           hits, self, idx, b, nb, na, skel, vt, fn, ld(c, self + 0x3c, 4));
    for (int r = 0; r < 3 && nb >= 0; r++)
        rn_log("  B[%d] %08x %08x %08x %08x", r, ld(c, b + 16 * r, 4), ld(c, b + 16 * r + 4, 4), ld(c, b + 16 * r + 8, 4), ld(c, b + 16 * r + 12, 4));
    for (int r = 0; r < 3; r++)
        rn_log("  A[%d] %08x %08x %08x %08x", r, ld(c, a + 16 * r, 4), ld(c, a + 16 * r + 4, 4), ld(c, a + 16 * r + 8, 4), ld(c, a + 16 * r + 12, 4));
    if (bone >= LOW && bone + 16 <= c->memsz)
        rn_log("  bone entry %08x: %08x %08x %08x %08x", bone, ld(c, bone, 4), ld(c, bone + 4, 4), ld(c, bone + 8, 4), ld(c, bone + 12, 4));
}
