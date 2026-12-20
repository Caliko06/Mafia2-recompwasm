// The guest images (tools/recomp/images2.py): lookups for the loader and for GetModuleHandle/LoadLibrary/GetProcAddress.
#include <strings.h>
#include "host.h"
#include "images.h"

static int inited[64];

int image_by_name(const char *path) {
    const char *b = path;
    for (const char *p = path; *p; p++) if (*p == '\\' || *p == '/') b = p + 1;
    char n[64];
    snprintf(n, sizeof n, "%s", b);
    if (!strchr(n, '.')) strncat(n, ".dll", sizeof n - strlen(n) - 1);
    for (uint32_t k = 0; k < rn_image_count; k++) if (!strcasecmp(n, rn_images[k].name)) return (int)k;
    return -1;
}

int image_of(uint32_t addr) {
    for (uint32_t k = 0; k < rn_image_count; k++)
        if (addr >= rn_images[k].base && addr < rn_images[k].base + rn_images[k].size) return (int)k;
    return -1;
}

uint32_t image_proc(int img, const char *name) {
    uint32_t ord = 0;
    if (name[0] == '#') ord = (uint32_t)atoi(name + 1);
    for (uint32_t k = 0; k < rn_export_count; k++) {
        const RnExport *e = &rn_exports[k];
        if (e->image != (uint32_t)img) continue;
        if (ord ? e->ordinal == ord : (e->name && !strcmp(e->name, name))) return e->va;
    }
    return 0;
}

int image_loaded(int img) { return img >= 0 && img < 64 && inited[img]; }

// DllMain(hinst, DLL_PROCESS_ATTACH, 0), once per image.
int image_load(Ctx *c, int img) {
    if (img < 0 || img >= 64) return 0;
    const RnImage *m = &rn_images[img];
    if (!m->dll || inited[img]) return 1;
    inited[img] = 1;
    uint32_t args[3] = {m->base, 1, 0};
    image_tls_callbacks(c, img, 1);
    if (c->halt) return 0;
    rn_log("DllMain %s (%08x)", m->name, m->entry);
    uint32_t ok = call_guest(c, m->entry, 3, args);
    if (c->halt) return 0;
    if (!ok) { rn_halt(c, "DllMain of %s returned FALSE", m->name); return 0; }
    rn_log("DllMain %s -> TRUE (%u)", m->name, ok);
    return 1;
}

// ---- implicit TLS (IMAGE_DIRECTORY_ENTRY_TLS), as the Windows loader does it ----------------------------------------
// The k-th image with a TLS directory gets index k, written to its AddressOfIndex. Each thread's
// ThreadLocalStoragePointer (TEB+0x2c) is an array of blocks, block k a copy of image k's template
// [StartAddressOfRawData, EndAddressOfRawData) followed by SizeOfZeroFill zero bytes: compiler code reads a
// __declspec(thread) variable as [[fs:0x2c] + 4*[AddressOfIndex]] + offset. TlsAlloc slots stay at TEB+0xe10.
// The TLS callbacks run with each image's DllMain reasons: PROCESS_ATTACH just before DllMain (or the exe entry),
// THREAD_ATTACH / THREAD_DETACH in a thread created by CreateThread as it starts and ends.
typedef struct { int img; uint32_t start, end, zero, callbacks; } Tls;
static Tls tls[16];
static uint32_t ntls;

static uint32_t tls_dir(Ctx *c, uint32_t base) {
    uint32_t nt = base + ld(c, base + 0x3c, 4), opt = nt + 24;
    if (ld(c, opt + 92, 4) <= 9) return 0;                 // NumberOfRvaAndSizes
    uint32_t rva = ld(c, opt + 96 + 9 * 8, 4);
    return rva && ld(c, opt + 96 + 9 * 8 + 4, 4) ? base + rva : 0;
}

void image_tls_init(Ctx *c) {
    for (uint32_t k = 0; k < rn_image_count; k++) {
        uint32_t d = tls_dir(c, rn_images[k].base);
        if (!d) continue;
        if (ntls == 16) { rn_halt(c, "tls: more than 16 images with a TLS directory"); return; }
        tls[ntls] = (Tls){(int)k, ld(c, d, 4), ld(c, d + 4, 4), ld(c, d + 16, 4), ld(c, d + 12, 4)};
        st(c, ld(c, d + 8, 4), ntls, 4);
        rn_log("tls: %s index %u, template %08x-%08x + %u zero, callbacks %08x", rn_images[k].name, ntls,
               tls[ntls].start, tls[ntls].end, tls[ntls].zero, tls[ntls].callbacks);
        ntls++;
    }
}

// A new thread's blocks (TEB at teb, already zeroed); 0 when guest memory is exhausted.
int image_tls_thread(Ctx *c, uint32_t teb) {
    if (!ntls) return 1;
    uint32_t arr = guest_alloc(4 * ntls);
    if (!arr) return 0;
    for (uint32_t k = 0; k < ntls; k++) {
        uint32_t n = tls[k].end - tls[k].start, b = guest_alloc(n + tls[k].zero ? n + tls[k].zero : 4);   // never 0 bytes
        if (!b) return 0;
        memcpy(c->mem + b, c->mem + tls[k].start, n);      // guest_alloc zeroes the rest
        st(c, arr + 4 * k, b, 4);
    }
    st(c, teb + 0x2c, arr, 4);
    return 1;
}

void image_tls_free(Ctx *c, uint32_t teb) {
    uint32_t arr = ld(c, teb + 0x2c, 4);
    if (!ntls || !arr) return;
    for (uint32_t k = 0; k < ntls; k++) guest_free(ld(c, arr + 4 * k, 4));
    guest_free(arr);
    st(c, teb + 0x2c, 0, 4);
}

// The TLS callbacks of image img for one reason (1 PROCESS_ATTACH, 2 THREAD_ATTACH, 3 THREAD_DETACH).
void image_tls_callbacks(Ctx *c, int img, uint32_t reason) {
    for (uint32_t k = 0; k < ntls; k++) {
        if (tls[k].img != img || !tls[k].callbacks) continue;
        for (uint32_t p = tls[k].callbacks, cb; (cb = ld(c, p, 4)) && !c->halt; p += 4) {
            uint32_t args[3] = {rn_images[img].base, reason, 0};
            if (reason == 1) rn_log("tls callback %s %08x (process attach)", rn_images[img].name, cb);
            call_guest(c, cb, 3, args);
        }
    }
}

// A thread's start and end, as ntdll's LdrpInitializeThread / LdrShutdownThread (ReactOS dll/ntdll/ldr/ldrinit.c): each
// initialised DLL gets its TLS callbacks and then DllMain(hinst, reason, 0), unless it called DisableThreadLibraryCalls;
// THREAD_ATTACH in initialisation order, THREAD_DETACH in reverse; the exe's TLS callbacks come last. The Wine oracle (o3)
// runs the APEX_release and PhysXLoader CRT DllMain on every new thread (GetModuleHandleA "KERNEL32.DLL" at
// APEX_release+0x30eaf, PhysXLoader+0x2f0d). Load order stands in for the loader's in-memory order (UNVERIFIED there).
static int no_thread_calls[64];
void image_disable_thread_calls(uint32_t base) {
    int k = image_of(base);
    if (k >= 0 && k < 64 && rn_images[k].base == base) no_thread_calls[k] = 1;
}
static void thread_notify_one(Ctx *c, int img, uint32_t reason) {
    const RnImage *m = &rn_images[img];
    if (!m->dll || !image_loaded(img) || c->halt) return;
    image_tls_callbacks(c, img, reason);
    if (no_thread_calls[img] || c->halt) return;
    uint32_t args[3] = {m->base, reason, 0};
    call_guest(c, m->entry, 3, args);
}
void image_tls_notify(Ctx *c, uint32_t reason) {
    if (reason == 2) for (uint32_t k = 0; k < rn_init_count; k++) thread_notify_one(c, (int)rn_init_order[k], reason);
    else for (uint32_t k = rn_init_count; k-- > 0;) thread_notify_one(c, (int)rn_init_order[k], reason);
    for (uint32_t k = 0; k < ntls && !c->halt; k++)
        if (!rn_images[tls[k].img].dll) image_tls_callbacks(c, tls[k].img, reason);
}

// ---- snapshot (host/snap.c) ----
#include "snap.h"
int images_snap_save(FILE *f) { SNAP_W(f, inited); SNAP_W(f, no_thread_calls); SNAP_W(f, tls); SNAP_W(f, ntls); return 1; }
int images_snap_load(FILE *f, Ctx *c) { (void)c; return SNAP_R(f, inited) && SNAP_R(f, no_thread_calls) && SNAP_R(f, tls) && SNAP_R(f, ntls); }
