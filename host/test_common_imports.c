// Proves that every Steam API import of the GOG mafia2.exe resolves in the host dispatch table with the exact calling
// convention the exe was compiled against. GOG's common.dll is not a guest image (tools/recomp/target.py): the host
// answers its 18 exports with the demo's steam_api.dll handlers (host/mafia.c STEAM_EXPORTS). This test links the real
// host/dispatch.c and host/mafia.c, so host_addr_of/find_api/call_host are the code that runs at boot.
//
// tools/recomp/verify_common_imports.py reads the 18 imports and their call sites from the GOG exe, writes
// build/<target>/test/steam_imports.inc (name, bytes the caller pops, expected return) and runs this binary.
//
// Exit status: 0 when all imports resolve, none halts, and every cdecl entry pops only its return address.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "host.h"
#include "images.h"

// ---- the guest: 1 MiB of flat memory, an 8 KiB stack at the top, a bump allocator for host-owned objects ----
enum { MEM_SZ = 1 << 20, STACK = 0x80000, ALLOC_LO = 0x20000, RET = 0xdeadbeef, ESP0 = STACK - 0x100 };
static Ctx ctx;
static uint32_t alloc_at = ALLOC_LO;

// host/dispatch.c's opt-in VA profiler and live-snapshot hooks (host/prof_va.c, host/snap.c). Steam import resolution
// never enables either, so this harness resolves them with no-op stubs instead of linking the full runtime.
int rn_prof_va_on = 0;
uint64_t rn_prof_va_call(Ctx *c, uint32_t target) { (void)c; (void)target; return 0; }
uint64_t rn_prof_va_note_ra(uint32_t ra) { (void)ra; return 0; }
void rn_prof_va_leave(uint64_t prev) { (void)prev; }
int rn_snap_armed = 0;
volatile int rn_snap_stop = 0;
void snap_after_api(Ctx *c, uint32_t api) { (void)c; (void)api; }
void snap_park(uint32_t api, uint32_t *in, uint32_t *busy_api) { (void)api; (void)in; (void)busy_api; }

uint32_t guest_alloc(uint32_t size) {
    uint32_t p = (alloc_at + 15) & ~15u;
    alloc_at = p + ((size + 15) & ~15u);
    if (alloc_at >= STACK - 0x1000) { fprintf(stderr, "test: guest memory exhausted\n"); exit(2); }
    return p;
}
void guest_free(uint32_t p) { (void)p; }
void set_error(Ctx *c, uint32_t e) { (void)c; (void)e; }
int image_of(uint32_t addr) { (void)addr; return -1; }
const char *files_last_open(void) { return "test"; }
void rn_heap_usage(uint32_t *used, uint32_t *peak) { *used = *peak = 0; }
void gil_acquire(void) {}
void gil_release(void) {}
void gil_slice(void) {}
uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + t.tv_nsec; }
int gf_open(const char *path) { (void)path; return -1; }
uint64_t gf_size(int id) { (void)id; return 0; }
int64_t gf_read(int id, uint64_t off, uint8_t *dst, uint32_t n) { (void)id; (void)off; (void)dst; (void)n; return -1; }
void gf_close(int id) { (void)id; }
int input_gamepad_connected(uint32_t idx) { (void)idx; return 0; }
int input_gamepad_get(uint32_t idx, uint32_t *packet, uint16_t *buttons, uint8_t *lt, uint8_t *rt,
                      int16_t *lx, int16_t *ly, int16_t *rx, int16_t *ry) {
    (void)idx; (void)packet; (void)buttons; (void)lt; (void)rt; (void)lx; (void)ly; (void)rx; (void)ry;
    return 0;
}
int input_gamepad_set_rumble(uint32_t idx, uint16_t left, uint16_t right) { (void)idx; (void)left; (void)right; return 0; }

// ---- the rest of the dispatch contract, empty: this test resolves host DLLs only ----
Ctx *g_ctx;
int rn_par;
__thread int rn_hl_held;
const uint32_t rn_winver = 0x0601;
static void no_fn(Ctx *c) { (void)c; }
const uint32_t rn_fn_count = 1;
const uint32_t rn_fn_addr[1] = {0x00400000u};
void (*const rn_fn_ptr[1])(Ctx *) = {no_fn};
const RnImage rn_images[1] = {{0}};
const uint32_t rn_image_count = 0;
#define EMPTY_TABLE(name) const Api name##_apis[] = {{"", "", 0, 0}}; const int name##_api_count = 0;
EMPTY_TABLE(win32) EMPTY_TABLE(user32) EMPTY_TABLE(thread) EMPTY_TABLE(gdi32) EMPTY_TABLE(d3d9) EMPTY_TABLE(dinput8)
EMPTY_TABLE(dsound) EMPTY_TABLE(bink) EMPTY_TABLE(galaxy) EMPTY_TABLE(net) EMPTY_TABLE(nt6) EMPTY_TABLE(par)
EMPTY_TABLE(parbench)

// ---- the table the verifier generates from the GOG exe ----
enum { K_VOID_ZERO, K_BOOL_FALSE, K_BOOL_TRUE, K_INTERFACE };
typedef struct { const char *name; int caller_pops; int kind; } TestImport;
#include "steam_imports.inc"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fputs("FAIL ", stdout); printf(__VA_ARGS__); fputc('\n', stdout); fails++; } } while (0)

// One host call the way the guest does it: [esp] = return address, arguments above it, `this` in ecx.
static uint32_t host_call(const char *dll, const char *name, const uint32_t *args, int nargs, uint32_t ecx,
                          uint32_t *esp_after) {
    st(&ctx, ESP0, RET, 4);
    for (int k = 0; k < nargs; k++) st(&ctx, ESP0 + 4 + 4u * (uint32_t)k, args[k], 4);
    ctx.r[ESP] = ESP0;
    ctx.r[ECX] = ecx;
    ctx.halt = ctx.halt_at = 0;
    ctx.why = NULL;
    ctx.skipped = 0;
    rn_host_call(&ctx, host_addr_of(dll, name));
    *esp_after = ctx.r[ESP];
    return ctx.r[EAX];
}

// A GOG import is answered by the same handler the demo's steam_api.dll import gets, cdecl, and pops only its return
// address. The interfaces it returns must carry the vtable slots the exe actually calls (SteamUser::2, SteamClient::21).
static void check_flat(const TestImport *t) {
    const Api *a = find_api("common.dll", t->name), *demo = find_api("steam_api.dll", t->name);
    CHECK(a != NULL, "common.dll!%s is not in the host dispatch table", t->name);
    if (!a) return;
    CHECK(a->fn != NULL, "common.dll!%s has no handler", t->name);
    CHECK(demo != NULL && demo->fn == a->fn, "common.dll!%s is not the steam_api.dll handler", t->name);
    CHECK(a->nargs < 0, "common.dll!%s is not cdecl (nargs %d)", t->name, a->nargs);
    uint32_t arg = ALLOC_LO + 0x800, esp_after = 0;
    // Push the argument even for the 0-argument exports: a cdecl callee must never touch the caller's stack.
    uint32_t v = host_call("common.dll", t->name, &arg, 1, 0, &esp_after);
    CHECK(!ctx.halt, "common.dll!%s halted: %s", t->name, ctx.why ? ctx.why : "?");
    if (ctx.halt) return;
    // cdecl: the host pops the return address and nothing else, so the caller's own cleanup cannot double-pop.
    CHECK(esp_after == ESP0 + 4, "common.dll!%s left esp at %08x (cdecl must pop 4)", t->name, esp_after);
    CHECK(ld(&ctx, ESP0 + 4, 4) == arg, "common.dll!%s overwrote its caller's argument", t->name);
    if (t->kind == K_VOID_ZERO) CHECK(v == 0, "%s returned %u, expected 0", t->name, v);
    if (t->kind == K_BOOL_FALSE) CHECK(v == 0, "%s returned %u, expected false", t->name, v);
    if (t->kind == K_BOOL_TRUE) CHECK(v == 1, "%s returned %u, expected true", t->name, v);
    if (t->kind == K_INTERFACE) {
        uint32_t vtable = v ? ld(&ctx, v, 4) : 0;
        CHECK(v != 0 && vtable != 0, "%s returned no interface object", t->name);
        if (!v || !vtable) return;
        // Every vtable cell is a host entry, so a method the host has not written yet halts with its own name instead
        // of jumping into the guest (host/mafia.c steam_interface).
        for (int k = 0; k < 64; k++) {
            uint32_t cell = ld(&ctx, vtable + 4u * (uint32_t)k, 4);
            CHECK(cell >= HOST_BASE && !(cell & 15), "%s vtable slot %d is not a host entry (%08x)", t->name, k, cell);
        }
        // The exe calls exactly two interface methods: SteamUser::2 (0x18727b8, hidden CSteamID pointer) and
        // SteamClient::21 (0x18727d9, SetWarningMessageHook). Both are thiscall: this in ecx, callee pops its argument.
        int slot = strcmp(t->name, "SteamUser") && strcmp(t->name, "SteamClient") ? -1
                 : (t->name[5] == 'U' ? 2 : 21);
        if (slot < 0) return;
        char slot_name[64]; const char *disp = t->name + 5;                 // "SteamUser" -> "ISteamUser::2"
        snprintf(slot_name, sizeof slot_name, "ISteam%s::%d", disp, slot);
        CHECK(ld(&ctx, vtable + 4u * (uint32_t)slot, 4) == host_addr_of("steam_api.dll", slot_name),
              "%s vtable slot %d is not %s", t->name, slot, slot_name);
        const Api *m = find_api("steam_api.dll", slot_name);
        CHECK(m != NULL && m->fn != NULL, "%s has no handler", slot_name);
        if (!m || !m->fn) return;
        uint32_t out = ALLOC_LO + 0x900, e2 = 0;
        uint32_t r2 = host_call("steam_api.dll", slot_name, &out, 1, v, &e2);
        CHECK(!ctx.halt, "%s halted: %s", slot_name, ctx.why ? ctx.why : "?");
        if (ctx.halt) return;
        // thiscall: the callee pops its arguments (the exe adds no esp fixup after either call).
        CHECK(e2 == ESP0 + 4 + 4u * (uint32_t)m->nargs, "%s (thiscall, %d args) left esp at %08x", slot_name, m->nargs, e2);
        if (slot == 2)
            CHECK(r2 == out && ld(&ctx, out + 4, 4) == 0x01100001u, "ISteamUser::2 did not write CSteamID(1, public)");
    }
}

int main(void) {
    ctx.mem = calloc(1, MEM_SZ);
    if (!ctx.mem) { fprintf(stderr, "test: no memory\n"); return 2; }
    ctx.memsz = MEM_SZ;
    ctx.fs = 0x10000;                    // TEB: call_host reads the thread id at fs+0x24
    g_ctx = &ctx;
    int n = (int)(sizeof test_imports / sizeof test_imports[0]), resolved = 0;
    for (int i = 0; i < n; i++) {
        int before = fails;
        check_flat(&test_imports[i]);
        int ok = fails == before;
        resolved += ok;
        printf("%s %-32s caller_pops=%2d esp=+4\n", ok ? "OK  " : "FAIL", test_imports[i].name, test_imports[i].caller_pops);
    }
    // A name the exe does not import is still caught: host_addr_of registers it with no handler and call_host halts.
    uint32_t esp_after = 0;
    host_call("common.dll", "SteamAPI_NotAnExport", NULL, 0, 0, &esp_after);
    CHECK(ctx.halt && ctx.why && strstr(ctx.why, "missing API"), "a missing import did not halt by name");
    printf("%s: %d/%d imports resolved, %d failure(s)\n", fails ? "FAIL" : "PASS", resolved, n, fails);
    return fails != 0;
}
