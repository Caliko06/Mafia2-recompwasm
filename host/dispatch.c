// Address -> code: lifted guest functions and host API dispatch.
#include <pthread.h>
#include <stdarg.h>
#include <strings.h>
#include <time.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif
#include "host.h"
#include "bink.h"
#include "snap.h"

extern const uint32_t rn_fn_count;
extern const uint32_t rn_fn_addr[];
extern void (*const rn_fn_ptr[])(Ctx *);

typedef struct { char dll[32], name[96]; int nargs, nolock, feel_stage; HostFn fn; _Atomic uint32_t calls; } HostEntry;
static HostEntry hosts[4096];
static _Atomic int nhosts;

extern int rn_feel_gm_init_on(void);
extern uint64_t rn_feel_now_ns(void);
extern void rn_feel_gm_reset_tls(void);
extern void rn_feel_gm_add_exclude(uint64_t sleep_ns, uint64_t gm_wait_ns);
extern void rn_feel_gm_take_tls(uint64_t *excl_out, uint64_t *reacq_out, uint64_t *wake_out);
extern void rn_feel_gm_enter(uint32_t k, uint64_t *wait_ns_out, uint32_t *blk_k_out);
extern void rn_feel_gm_leave(void);
extern void rn_feel_gm_reacq(uint32_t k, uint64_t *wait_ns_out, uint32_t *blk_k_out);
extern void rn_feel_gm_record(uint32_t k, int stage, uint64_t wait_ns, uint64_t work_ns, uint64_t sleep_ns, uint64_t wake_ns, uint32_t blk_k, double t_end_ms);
static inline int feel_gm_on(void) {
    static int cached = -1;
    if (__builtin_expect(cached < 0, 0)) cached = rn_feel_gm_init_on();
    return cached;
}
static int feel_classify(const char *dll, const char *name) {
    if (!strcasecmp(dll, "dinput8.dll") || !strcasecmp(dll, "dinput.dll")) return 1;
    if (!strcasecmp(dll, "user32.dll")) {
        if (!strncmp(name, "PeekMessage", 11) || !strncmp(name, "GetMessage", 10) ||
            !strncmp(name, "DispatchMessage", 15) || !strcmp(name, "TranslateMessage") ||
            !strcmp(name, "WaitMessage") || !strncmp(name, "MsgWaitForMultipleObjects", 25) ||
            !strcmp(name, "GetAsyncKeyState") || !strcmp(name, "GetKeyState") ||
            !strcmp(name, "GetKeyboardState") || !strcmp(name, "GetCursorPos") ||
            !strcmp(name, "SetCursorPos") || !strncmp(name, "CallWindowProc", 14) ||
            !strncmp(name, "SendMessage", 11)) return 2;
        return 3;
    }
    if (!strcasecmp(dll, "d3d9.dll")) {
        return !strcmp(name, "IDirect3DDevice9::Present") ? 4 : 5;
    }
    if (!strcasecmp(dll, "kernel32.dll")) {
        if (!strncmp(name, "ReadFile", 8) || !strncmp(name, "WriteFile", 9) ||
            !strncmp(name, "CreateFile", 10) || !strncmp(name, "SetFilePointer", 14) ||
            !strcmp(name, "CloseHandle") || !strncmp(name, "FindFirstFile", 13) ||
            !strncmp(name, "FindNextFile", 12) || !strcmp(name, "FindClose") ||
            !strncmp(name, "GetFileSize", 11) || !strncmp(name, "GetFileAttributes", 17) ||
            !strcmp(name, "FlushFileBuffers")) return 6;
        if (!strncmp(name, "WaitForSingleObject", 19) || !strncmp(name, "WaitForMultipleObjects", 22) ||
            !strncmp(name, "Sleep", 5) || !strcmp(name, "SetEvent") || !strcmp(name, "ResetEvent") ||
            !strcmp(name, "PulseEvent") || !strcmp(name, "ReleaseSemaphore") || !strcmp(name, "ReleaseMutex") ||
            !strncmp(name, "EnterCriticalSection", 20) || !strncmp(name, "TryEnterCriticalSection", 23) ||
            !strncmp(name, "LeaveCriticalSection", 20) || !strcmp(name, "SwitchToThread") ||
            !strncmp(name, "InitializeCriticalSection", 25) || !strncmp(name, "DeleteCriticalSection", 21)) return 7;
        if (strstr(name, "Heap") || !strncmp(name, "Virtual", 7) || !strncmp(name, "Local", 5) || !strncmp(name, "Global", 6)) return 8;
    }
    if (!strcasecmp(dll, "dsound.dll") || !strcasecmp(dll, "winmm.dll") || !strcasecmp(dll, "binkw32.dll")) return 9;
    return 10;
}

// rn_par: APIs that run without the host lock. Each touches only the calling thread's TEB, constants, or guest memory
// through atomics (par_apis in host/threads.c); every other API runs under the host lock (call_host_par).
static int host_nolock(const Api *a) {
    static const char *const ok[] = {"TlsGetValue", "TlsSetValue", "FlsGetValue", "FlsSetValue", "SwitchToThread",
                                     "GetCurrentThreadId", "GetLastError", "SetLastError",
                                     "GetCurrentThread", "GetCurrentProcess", "GetCurrentProcessId", "GetTickCount", "GetTickCount64",
                                     "QueryPerformanceCounter", "QueryPerformanceFrequency", "EncodePointer", "DecodePointer", NULL};
    static const char *const d3d9_hot[] = {
        "IDirect3DDevice9::SetVertexShaderConstantF", "IDirect3DDevice9::SetPixelShaderConstantF",
        "IDirect3DDevice9::SetVertexShaderConstantI", "IDirect3DDevice9::SetPixelShaderConstantI",
        "IDirect3DDevice9::SetVertexShaderConstantB", "IDirect3DDevice9::SetPixelShaderConstantB",
        "IDirect3DDevice9::SetRenderState", "IDirect3DDevice9::GetRenderState",
        "IDirect3DDevice9::SetSamplerState", "IDirect3DDevice9::GetSamplerState",
        "IDirect3DDevice9::SetTexture", "IDirect3DDevice9::SetTextureStageState",
        "IDirect3DDevice9::SetStreamSource", "IDirect3DDevice9::SetStreamSourceFreq",
        "IDirect3DDevice9::SetIndices", "IDirect3DDevice9::SetVertexShader",
        "IDirect3DDevice9::SetPixelShader", "IDirect3DDevice9::SetVertexDeclaration",
        "IDirect3DDevice9::SetViewport", "IDirect3DDevice9::SetScissorRect",
        "IDirect3DDevice9::SetClipPlane", "IDirect3DDevice9::SetTransform",
        "IDirect3DDevice9::SetRenderTarget", "IDirect3DDevice9::SetDepthStencilSurface",
        "IDirect3DDevice9::BeginScene", "IDirect3DDevice9::EndScene",
        "IDirect3DDevice9::Clear", "IDirect3DDevice9::StretchRect", "IDirect3DDevice9::ColorFill",
        "IDirect3DVertexBuffer9::Lock", "IDirect3DVertexBuffer9::Unlock",
        "IDirect3DIndexBuffer9::Lock", "IDirect3DIndexBuffer9::Unlock",
        NULL
    };
    if (!rn_par) return 0;
    for (int k = 0; k < par_api_count; k++) if (a == &par_apis[k]) return 1;
    if (!strcasecmp(a->dll, "winmm.dll") && !strcmp(a->name, "timeGetTime")) return 1;
    if (!strcasecmp(a->dll, "d3d9.dll")) {
        if (!strcmp(a->name, "IDirect3DDevice9::DrawIndexedPrimitive") ||
            !strcmp(a->name, "IDirect3DDevice9::DrawPrimitive")) return 5; // hot draw: d3d9_lock only when ps bound
        for (int k = 0; d3d9_hot[k]; k++) if (!strcmp(a->name, d3d9_hot[k])) return 3; // hot d3d9 state: d3d9_lock only
        return 4; // cold d3d9 API: gm -> d3d9_lock
    }
    if (strcasecmp(a->dll, "kernel32.dll")) return 0;
    if (!strcmp(a->name, "EnterCriticalSection") || !strcmp(a->name, "TryEnterCriticalSection") ||
        !strcmp(a->name, "LeaveCriticalSection")) return 2;  // packed sections need the serialized path
    if (!strcmp(a->name, "SetEvent") || !strcmp(a->name, "ResetEvent") ||
        !strcmp(a->name, "ReleaseSemaphore")) return 6;      // per-Handle atomic futex signalers
    if (!strcmp(a->name, "WaitForSingleObject") ||
        !strcmp(a->name, "WaitForSingleObjectEx")) return 7; // per-Handle atomic futex wait (gm fallback for non-event/sem)
    for (int k = 0; ok[k]; k++) if (!strcmp(a->name, ok[k])) return 1;
    return 0;
}

uint32_t host_addr_of(const char *dll, const char *name) {
    for (int k = 0; k < nhosts; k++)
        if (!strcasecmp(hosts[k].dll, dll) && !strcmp(hosts[k].name, name)) return HOST_BASE + 16u * (uint32_t)k;
    if (nhosts == 4096) { fprintf(stderr, "host table full\n"); exit(1); }
    HostEntry *h = &hosts[nhosts];
    snprintf(h->dll, sizeof h->dll, "%s", dll);
    snprintf(h->name, sizeof h->name, "%s", name);
    const Api *a = find_api(dll, name);
    h->feel_stage = feel_classify(dll, name);
    if (a) { h->fn = a->fn; h->nargs = a->nargs; h->nolock = host_nolock(a); }
    return HOST_BASE + 16u * (uint32_t)nhosts++;
}

const Api *find_api(const char *dll, const char *name) {
    static const Api *tables[] = {
        win32_apis, user32_apis, thread_apis, gdi32_apis,
        d3d9_apis, dinput8_apis, dsound_apis, bink_apis, mafia_apis, galaxy_apis, net_apis, nt6_apis, parbench_apis
    };
    const int *counts[] = {
        &win32_api_count, &user32_api_count, &thread_api_count, &gdi32_api_count,
        &d3d9_api_count, &dinput8_api_count, &dsound_api_count, &bink_api_count, &mafia_api_count, &galaxy_api_count, &net_api_count, &nt6_api_count,
        &parbench_api_count
    };
    if (rn_par)
        for (int k = 0; k < par_api_count; k++)
            if (!strcasecmp(par_apis[k].dll, dll) && !strcmp(par_apis[k].name, name)) return &par_apis[k];
    for (int t = 0; t < (int)(sizeof tables / sizeof tables[0]); t++)
        for (int k = 0; k < *counts[t]; k++)
            if (!strcasecmp(tables[t][k].dll, dll) && !strcmp(tables[t][k].name, name)) return &tables[t][k];
    return NULL;
}

static inline int guest_ok(Ctx *c, uint64_t p, uint64_t n) { return p >= LOW && p + n <= c->memsz; }
// Per guest thread: the last API and where it stands (in: 0 guest code after it, 1 running it, 2 queued before it runs:
// the GIL turn, or parked by a snapshot) and cb, the guest callbacks (call_guest) the thread is inside. host/snap.c reads
// them to decide whether every thread can be resumed from its guest stack.
#define MAX_BUSY 256
// Isolate each thread's busy[] record onto its own 128-byte cache line (eliminates 4-threads/line
// false sharing on Apple Silicon M-series and 2-threads/line on x86-64 across 18+ parallel workers).
static struct { _Alignas(128) uint32_t tid, api, ra, in, cb; uint64_t seq; } busy[MAX_BUSY];
static int nbusy;
static _Alignas(128) uint64_t busy_seq;
static __thread int slot = -1;
__attribute__((weak)) void rn_alloc_mag_thread_exit(void) {}
void dispatch_thread_exit(uint32_t tid) {
    rn_alloc_mag_thread_exit();
    if (slot >= 0 && slot < MAX_BUSY && busy[slot].tid == tid) {
        memset(&busy[slot], 0, sizeof busy[slot]);
        slot = -1;
        return;
    }
    for (int s = 0; s < nbusy && s < MAX_BUSY; s++)
        if (busy[s].tid == tid) { memset(&busy[s], 0, sizeof busy[s]); break; }
    slot = -1;
}
static int busy_slot(Ctx *c);
static uint32_t guest_call(Ctx *c, uint32_t fn, int n, const uint32_t *args, int callee_pops) {
    if (c->skipped) return 0;
    uint32_t saved[8], saved_ret = c->ret;
    memcpy(saved, c->r, sizeof saved);
    for (int k = n - 1; k >= 0; k--) { c->r[ESP] -= 4; st(c, c->r[ESP], args[k], 4); }
    static uint32_t back;
    if (!back) back = host_addr_of("rn", "callback_return");
    c->r[ESP] -= 4;
    st(c, c->r[ESP], back, 4);
    // rn_par: guest code never runs under the host lock, so a callback that spins on another thread (a guest spinlock,
    // a polled flag) cannot wait on a thread that needs the host lock. Host code already lets other threads run during
    // a callback (any callback may block), so it cannot rely on holding the lock across one.
    int unlocked = rn_par && rn_hl_held;
    uint64_t cb_t0 = (unlocked && feel_gm_on()) ? rn_feel_now_ns() : 0;
    if (unlocked) gil_release();
    int bs = busy_slot(c);
    if (bs >= 0) busy[bs].cb++;
    rn_call(c, fn);
    if (bs >= 0) busy[bs].cb--;
    if (unlocked) {
        if (cb_t0) {
            uint64_t cb_t1 = rn_feel_now_ns();
            uint64_t wns = 0; uint32_t b = 0;
            rn_feel_gm_reacq(0, &wns, &b);
            rn_feel_gm_add_exclude(cb_t1 > cb_t0 ? (cb_t1 - cb_t0) : 0, wns);
        } else {
            gil_acquire();
        }
    }
    uint32_t v = c->r[EAX];
    if (c->halt) return v;
    // callee_pops 2 (call_guest_thread): either convention, as Windows' thread thunk calls ExitThread(eax) whatever the
    // proc popped. GOG mafia2 starts a thread at 0x776d06 that ends `leave; ret` (0x776da0); Exit Game joins it.
    uint32_t esp_ok = c->r[ESP] == saved[ESP] - (callee_pops ? 0 : 4u * (uint32_t)n) ||
                      (callee_pops == 2 && c->r[ESP] == saved[ESP] - 4u * (uint32_t)n);
    c->skipped = c->uw && (c->ret != back || !esp_ok);
    if (c->skipped) return v;
    if (c->ret != back) { c->halt_at = fn; rn_halt(c, "callback %08x returned to %08x", fn, c->ret); return v; }
    if (callee_pops && !esp_ok) { c->halt_at = fn; rn_halt(c, "callback %08x is not stdcall/%d", fn, n); return v; }
    memcpy(c->r, saved, sizeof saved);
    c->ret = saved_ret;
    return v;
}
uint32_t call_guest(Ctx *c, uint32_t fn, int n, const uint32_t *args) { return guest_call(c, fn, n, args, 1); }
uint32_t call_guest_cdecl(Ctx *c, uint32_t fn, int n, const uint32_t *args) { return guest_call(c, fn, n, args, 0); }
uint32_t call_guest_thread(Ctx *c, uint32_t fn, int n, const uint32_t *args) { return guest_call(c, fn, n, args, 2); }

#define RING 64
static int ring[RING];
static uint32_t ring_ret[RING];
static unsigned ring_n;

static int traced(const char *name) {
    static const char *f;
    if (!f) f = getenv("RN_API") ? getenv("RN_API") : "";
    if (!*f) return 1;
    for (const char *p = f; *p;) {
        size_t n = strcspn(p, ",");
        for (const char *q = name; *q; q++) if (!strncmp(q, p, n)) return 1;
        p += n + (p[n] == ',');
    }
    return 0;
}


void dispatch_threads_report(void) {
    for (int k = 0; k < nbusy && k < MAX_BUSY; k++) {
        if (!busy[k].tid) continue;
        int newer = 0;
        for (int j = 0; j < nbusy && j < MAX_BUSY; j++) newer |= j != k && busy[j].tid == busy[k].tid && busy[j].seq > busy[k].seq;
        if (!newer) rn_log("  thread %x: %s %s!%s (ret %08x)", busy[k].tid, busy[k].in ? "in" : "guest code after",
               hosts[busy[k].api].dll, hosts[busy[k].api].name, busy[k].ra);
    }
}

// RN_APITRACE=path: every import call as C/R records (tools/apitrace/relay_filter.py has the format), the port half of
// the differential init harness tools/apitrace/apidiff.py. Noisy APIs are counted (N records at exit), not recorded.
#include "images.h"
static FILE *at_f;
static uint64_t at_seq;
static int at_noise(const char *n) {
    static const char *const w[] = {"HeapAlloc", "HeapFree", "HeapReAlloc", "HeapSize", "HeapValidate", "GetProcessHeap",
        "EnterCriticalSection", "LeaveCriticalSection", "TryEnterCriticalSection", "InitializeCriticalSection",
        "InitializeCriticalSectionAndSpinCount", "InitializeCriticalSectionEx", "DeleteCriticalSection", "TlsGetValue",
        "TlsSetValue", "FlsGetValue", "FlsSetValue", "GetCurrentThreadId", "GetCurrentThread", "GetCurrentProcessId",
        "QueryPerformanceCounter", "GetTickCount", "timeGetTime", "EncodePointer", "DecodePointer", NULL};
    if (!strncmp(n, "Interlocked", 11)) return 1;
    for (int k = 0; w[k]; k++) if (!strcmp(n, w[k])) return 1;
    return 0;
}
static void at_noise_dump(void) {
    for (int k = 0; k < nhosts; k++)
        if (hosts[k].calls && at_noise(hosts[k].name)) fprintf(at_f, "N\t*\t%s.%s\t%u\n", hosts[k].dll, hosts[k].name, hosts[k].calls);
    fflush(at_f);
}
static void at_str(Ctx *c, uint32_t p, FILE *f) {           // Wine relay style: "ascii" or L"utf16", else nothing
    char s[260];
    int n = 0, w = guest_ok(c, p, 4) && ld(c, p + 1, 1) == 0 && ld(c, p, 1) >= 0x20;
    for (uint32_t q = p; n < 256 && guest_ok(c, q, 2); q += w ? 2 : 1) {
        uint32_t ch = ld(c, q, w ? 2 : 1);
        if (!ch) { s[n] = 0; if (n) fprintf(f, " %s\"%s\"", w ? "L" : "", s); return; }
        if (ch < 0x20 || ch > 0x7e) return;
        if (ch == '"' || ch == '\\') s[n++] = '\\';
        s[n++] = (char)ch;
    }
}
static uint64_t apitrace_call(Ctx *c, const HostEntry *h, uint32_t ra) {
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) {
        const char *p = getenv("RN_APITRACE");
        if ((on = p && *p && (at_f = fopen(p, "w")) != NULL)) {
            setvbuf(at_f, NULL, _IOLBF, 1 << 16);
            for (uint32_t k = 0; k < rn_image_count; k++) fprintf(at_f, "M\t%s\t%08x\tnative\t%s\n", rn_images[k].name, rn_images[k].base, rn_images[k].file);
            atexit(at_noise_dump);
        }
    }
    if (!on || !strcmp(h->dll, "rn") || at_noise(h->name)) return 0;
    int img = image_of(ra);
    uint32_t tid = guest_ok(c, (uint64_t)c->fs + 0x24, 4) ? ld(c, c->fs + 0x24, 4) : 0, n = (uint32_t)abs(h->nargs);
    fprintf(at_f, "C\t%llu\t%04x\t%s\t%x\t%s.%s\t", (unsigned long long)++at_seq, tid, img < 0 ? "?" : rn_images[img].name,
            img < 0 ? ra : ra - rn_images[img].base, h->dll, h->name);
    for (uint32_t k = 0; k < n && k < 16; k++) {
        uint32_t a = guest_ok(c, c->r[ESP] + 4 + 4 * k, 4) ? ld(c, c->r[ESP] + 4 + 4 * k, 4) : 0;
        fprintf(at_f, "%s%08x", k ? "," : "", a);
        if (a >= 0x10000) at_str(c, a, at_f);
    }
    fputc('\n', at_f);
    return at_seq;
}
static void apitrace_ret(Ctx *c, uint64_t seq, uint32_t v) {
    if (seq) fprintf(at_f, "R\t%llu\t%08x\t%08x\n", (unsigned long long)seq, v, ld(c, c->fs + 0x34, 4));
}
#define APITRACE_MISSING(seq) do { if (seq) fprintf(at_f, "R\t%llu\tMISSING\t-\n", (unsigned long long)(seq)); } while (0)

// This thread's busy[] record (assigned at its first API).
static int busy_slot(Ctx *c) {
    if (__builtin_expect(slot < 0, 0)) {
        uint32_t tid = guest_ok(c, (uint64_t)c->fs + 0x24, 4) ? ld(c, c->fs + 0x24, 4) : 0;
        for (int s = 0; s < nbusy && s < MAX_BUSY; s++) if (busy[s].tid == tid || !busy[s].tid) { slot = s; break; }
        if (slot < 0 && nbusy < MAX_BUSY) slot = nbusy++;
        if (slot >= 0 && slot < MAX_BUSY) busy[slot].tid = tid;
    }
    return slot;
}
// host/snap.c: where guest thread `tid` stands (0 when it never called an API).
void dispatch_set_in(uint32_t in_val) {
    if (__builtin_expect(slot >= 0, 1)) __atomic_store_n(&busy[slot].in, in_val, __ATOMIC_SEQ_CST);
}
int dispatch_thread_state(uint32_t tid, uint32_t *api, uint32_t *in, uint32_t *cb) {
    for (int k = 0; k < nbusy && k < MAX_BUSY; k++)
        if (busy[k].tid == tid) {
            *api = busy[k].api;
            *in = __atomic_load_n(&busy[k].in, __ATOMIC_SEQ_CST);
            *cb = busy[k].cb;
            return 1;
        }
    return 0;
}
// host/park.inc: a guest thread that moves to another host thread takes its busy[] record along.
int dispatch_slot_get(void) { return slot; }
void dispatch_slot_set(int s) { slot = s; }
// host/threads.c resume_run: a restored thread's trampoline stands in for the call_guest of its thread proc.
void dispatch_callback_depth(Ctx *c, int d) { int bs = busy_slot(c); if (bs >= 0) busy[bs].cb += (uint32_t)d; }
const char *dispatch_api_name(uint32_t k) { return k < (uint32_t)nhosts ? hosts[k].name : "?"; }
void dispatch_api_full(uint32_t k, char *out, int cap) {
    if (k < (uint32_t)nhosts) snprintf(out, (size_t)cap, "%s!%s", hosts[k].dll, hosts[k].name);
    else snprintf(out, (size_t)cap, "host#%u", k);
}

static void call_host(Ctx *c, uint32_t target) {
    uint32_t k = (target - HOST_BASE) >> 4;
    if (__builtin_expect(k >= (uint32_t)nhosts || (target & 15), 0)) { rn_halt(c, "jump into host space %08x", target); return; }
    HostEntry *h = &hosts[k];
    if (__builtin_expect(!guest_ok(c, c->r[ESP], 4), 0)) { rn_halt(c, "bad esp %08x at %s!%s", c->r[ESP], h->dll, h->name); return; }
    uint32_t ra = ld(c, c->r[ESP], 4);
    uint64_t prof = __builtin_expect(rn_prof_va_on, 0) ? rn_prof_va_note_ra(ra) : 0;
    unsigned ri = ring_n++ & (RING - 1);
    ring[ri] = (int)k; ring_ret[ri] = ra;
    h->calls++;
    uint64_t at = apitrace_call(c, h, ra);
    if (__builtin_expect(!h->fn, 0)) { APITRACE_MISSING(at); c->halt_at = ra; rn_halt(c, "missing API %s!%s", h->dll, h->name); return; }
    static int trace_on = -1;
    if (__builtin_expect(trace_on < 0, 0)) trace_on = rn_trace();
    if (__builtin_expect(trace_on && traced(h->name), 0)) rn_log("api %s!%s (ret %08x)", h->dll, h->name, ra);
    busy_slot(c);
    if (__builtin_expect(slot >= 0, 1)) { busy[slot].api = k; busy[slot].ra = ra; busy[slot].in = 2; busy[slot].seq = ++busy_seq; }
    gil_slice();
    if (__builtin_expect(slot >= 0, 1)) busy[slot].in = 1;
    c->skipped = 0;
    // Only the d3d9 kinds (3, 4, 5). 6 and 7 are SetEvent and WaitForSingleObject: with `>= 3` a thread that entered a wait while
    // a save was quiescing slept with d3d9_lock held, and every d3d9 call of the game stopped until its event came.
    int need_d3d = h->nolock >= 3 && h->nolock <= 5;
    if (need_d3d) d3d9_lock();
    uint32_t v = h->fn(c);
    if (need_d3d) d3d9_unlock();
    if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_leave(prof);
    apitrace_ret(c, at, v);
    if (__builtin_expect(slot >= 0, 1)) busy[slot].in = 0;
    if (__builtin_expect(c->halt, 0)) { if (!c->halt_at) c->halt_at = ra; return; }
    if (__builtin_expect(c->skipped, 0)) return;
    c->ret = ra;
    c->r[ESP] += 4 + (h->nargs > 0 ? 4u * (uint32_t)h->nargs : 0);
    c->r[EAX] = v;
    if (__builtin_expect(rn_snap_armed, 0)) snap_after_api(c, k);   // RN_SNAP_SAVE only (host/snap.c): one load and branch
}

// rn_par: guest code runs without any lock; a host API runs under the host lock (the GIL's mutex, host/threads.c) unless
// the thread already holds it (a guest callback inside an API) or the API is lock-free (host_nolock).
static void call_host_par(Ctx *c, uint32_t target) {
    if (!rn_par || rn_hl_held) { call_host(c, target); return; }
    uint32_t k = (target - HOST_BASE) >> 4;
    if (k < (uint32_t)nhosts && !(target & 15)) {
        int nl = hosts[k].nolock;
        if ((nl == 1 || (nl == 2 && !(ARG(0) & 3))) && guest_ok(c, c->r[ESP], 8)) {
            HostEntry *h = &hosts[k];
            uint32_t ra = ld(c, c->r[ESP], 4);
            uint64_t prof = __builtin_expect(rn_prof_va_on, 0) ? rn_prof_va_note_ra(ra) : 0;
            if (__builtin_expect(at_f != NULL, 0)) __c11_atomic_fetch_add(&h->calls, 1, __ATOMIC_RELAXED);
            else if (__builtin_expect(__c11_atomic_load(&h->calls, __ATOMIC_RELAXED) == 0, 0)) __c11_atomic_store(&h->calls, 1, __ATOMIC_RELAXED);
            c->skipped = 0;
            uint32_t v = h->fn(c);
            if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_leave(prof);
            if (__builtin_expect(c->halt, 0)) { if (!c->halt_at) c->halt_at = ra; return; }
            c->ret = ra;
            c->r[ESP] += 4 + (h->nargs > 0 ? 4u * (uint32_t)h->nargs : 0);
            c->r[EAX] = v;
            return;
        }
        if ((nl == 6 || nl == 7) &&
            __builtin_expect(!rn_snap_stop && !at_f, 1) &&
            guest_ok(c, c->r[ESP], nl == 7 ? 12 : 8)) {
            HostEntry *h = &hosts[k];
            uint32_t ra = ld(c, c->r[ESP], 4);
            uint64_t prof = __builtin_expect(rn_prof_va_on, 0) ? rn_prof_va_note_ra(ra) : 0;
            if (__builtin_expect(__c11_atomic_load(&h->calls, __ATOMIC_RELAXED) == 0, 0)) __c11_atomic_store(&h->calls, 1, __ATOMIC_RELAXED);
            if (nl == 7) {
                busy_slot(c);
                if (__builtin_expect(slot >= 0, 1)) { busy[slot].api = k; busy[slot].ra = ra; busy[slot].seq = ++busy_seq; }
            }
            c->skipped = 0;
            uint32_t v = h->fn(c);
            if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_leave(prof);
            if (__builtin_expect(rn_snap_stop, 0)) snap_hold();
            if (nl == 7) dispatch_set_in(0);
            if (__builtin_expect(c->halt, 0)) { if (!c->halt_at) c->halt_at = ra; return; }
            if (__builtin_expect(c->skipped, 0)) return;
            c->ret = ra;
            c->r[ESP] += 4 + (h->nargs > 0 ? 4u * (uint32_t)h->nargs : 0);
            c->r[EAX] = v;
            return;
        }
        if ((nl == 3 || (nl == 5 && __c11_atomic_load(&d3d9_has_ps, __ATOMIC_RELAXED))) &&
            __builtin_expect(!rn_snap_stop && !at_f && !__c11_atomic_load(&d3d9_recording_flag, __ATOMIC_RELAXED), 1) &&
            guest_ok(c, c->r[ESP], 8)) {
            HostEntry *h = &hosts[k];
            uint32_t ra = ld(c, c->r[ESP], 4);
            uint64_t prof = __builtin_expect(rn_prof_va_on, 0) ? rn_prof_va_note_ra(ra) : 0;
            if (__builtin_expect(__c11_atomic_load(&h->calls, __ATOMIC_RELAXED) == 0, 0)) __c11_atomic_store(&h->calls, 1, __ATOMIC_RELAXED);
            c->skipped = 0;
            d3d9_lock_fast();
            uint32_t v = h->fn(c);
            d3d9_unlock_fast();
            if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_leave(prof);
            if (__builtin_expect(c->halt, 0)) { if (!c->halt_at) c->halt_at = ra; return; }
            c->ret = ra;
            c->r[ESP] += 4 + (h->nargs > 0 ? 4u * (uint32_t)h->nargs : 0);
            c->r[EAX] = v;
            return;
        }
    }
    if (__builtin_expect(rn_snap_stop, 0) && slot >= 0) snap_park(k, &busy[slot].in, &busy[slot].api);   // host/snap.c quiesce
    if (__builtin_expect(feel_gm_on(), 0) && k < (uint32_t)nhosts) {
        uint64_t wait_ns = 0, w0 = 0, w1 = 0;
        uint32_t blk_k = 0;
        int st = hosts[k].feel_stage;
        rn_feel_gm_reset_tls();
        rn_feel_gm_enter(k, &wait_ns, &blk_k);
        int do_work = (st <= 7 || st == 9 || wait_ns > 0);
        if (do_work) w0 = rn_feel_now_ns();
        call_host(c, target);
        if (do_work) w1 = rn_feel_now_ns();
        rn_feel_gm_leave();
        uint64_t excl_ns = 0, reacq_ns = 0, wake_ns = 0;
        rn_feel_gm_take_tls(&excl_ns, &reacq_ns, &wake_ns);
        uint64_t tot = (do_work && w1 > w0) ? (w1 - w0) : 0;
        uint64_t work_ns = tot > excl_ns ? (tot - excl_ns) : 0;
        uint64_t slp_ns = excl_ns > reacq_ns ? (excl_ns - reacq_ns) : 0;
        double end_ms = w1 ? ((double)w1 / 1000000.0) : 0.0;
        uint64_t entry_plus_cb_wait = (st == 4) ? wait_ns : (wait_ns + reacq_ns);
        rn_feel_gm_record(k, st, entry_plus_cb_wait, work_ns, slp_ns, wake_ns, blk_k, end_ms);
    } else {
        gil_acquire();
        call_host(c, target);
        gil_release();
    }
    // A save releases the host lock while it runs (d3d9 waits for its queries): a thread whose blocking API returned then
    // must not run guest code until the save is written, or its stack changes under the Ctx the threads section holds.
    if (__builtin_expect(rn_snap_stop, 0)) snap_hold();
}
void rn_host_call(Ctx *c, uint32_t target) { call_host_par(c, target); }

// ---- snapshot (host/snap.c): the host function table in registration order (guest memory holds HOST_BASE + 16k) ----
void dispatch_snap_save(FILE *f) {
    int n = nhosts;
    fwrite(&n, 4, 1, f);
    for (int k = 0; k < n; k++) { fwrite(hosts[k].dll, sizeof hosts[k].dll, 1, f); fwrite(hosts[k].name, sizeof hosts[k].name, 1, f); }
}
int dispatch_snap_load(FILE *f) {
    int n;
    if (fread(&n, 4, 1, f) != 1 || n < 0 || n > 4096) return 0;
    for (int k = 0; k < n; k++) {
        char dll[32], name[96];
        if (fread(dll, sizeof dll, 1, f) != 1 || fread(name, sizeof name, 1, f) != 1) return 0;
        dll[31] = name[95] = 0;
        if (host_addr_of(dll, name) != HOST_BASE + 16u * (uint32_t)k) { rn_log("snap: host %d is not %s!%s", k, dll, name); return 0; }
    }
    return 1;
}
void (*rn_mod_find(Ctx *c, uint32_t target, uint32_t *mb))(Ctx *) { (void)c; (void)target; (void)mb; return NULL; }
void rn_probe(Ctx *c, uint32_t entry) { (void)c; (void)entry; }
void rn_trace_step(Ctx *c, uint32_t addr) { (void)c; (void)addr; }

#ifdef RN_PAR
const RnCallSlot *rn_call_pcache[1 << 16];
#else
RnCallSlot rn_call_cache[1 << 16];
#endif
int rn_lk_mis;          // the spinlock of misaligned locked guest operations (host/rt.h lk_*, host/threads.c par_apis)
int rn_call_dbg = 0;
volatile uint32_t rn_cold_calls;
EMSCRIPTEN_KEEPALIVE uint32_t rn_cold_calls_get(void) { return rn_cold_calls; }

// Every lifted entry, prefilled once into an open-addressing table at load <= 0.5 (2 MB for 130,903 entries on wasm32):
// a miss in rn_call_cache costs ~1.45 probes, not a 17-step binary search. Measured on the real dispatch addresses
// (census/wasm-budget.md): equal with a hot set, 1.3-2.3x faster per call once more than ~4K targets are live.
// Read-only after it is built. wasm builds it before main (a constructor): RN_PAR's rn_call_pcache points into it from
// the start, and the x2w_icall tables it fills must hold HT_EMPTY keys before the first indirect call. Elsewhere it is
// built at the first miss by the GIL holder (guest code only runs under the GIL).
static RnCallSlot *fn_tab;
static uint32_t fn_tab_shift, fn_tab_mask;
// RN_ICALL_PROFILE=1 (a measuring run, slow): no function is put in any x2w_icall hash table, so every indirect call
// reaches call_guest_slow (rn_call_dbg skips the call caches), which counts its target. rn_icall_profile() then lists
// "VA count" lines: the --hot-tab input of x2w_rs (tools/icall_hot.py picks the hot set).
static uint32_t *icall_seen;   // call count per fn_tab slot
EMSCRIPTEN_KEEPALIVE const char *rn_icall_profile(void) {
    if (!icall_seen) return "";
    size_t n = 0, cap = 1u << 20; char *o = malloc(cap);
    for (uint32_t i = 0; i <= fn_tab_mask; i++)
        if (icall_seen[i]) {
            if (n + 24 > cap) o = realloc(o, cap *= 2);
            n += (size_t)snprintf(o + n, 24, "%x %u\n", fn_tab[i].addr, icall_seen[i]);
        }
    o[n] = 0;
    return o;
}
#ifdef __wasm__
// One block per x2w image (tools/recomp/x2w_rs/src/obj.rs, struct Tab): its x2w_icall table, stored nowhere and filled
// here, and the entry and table index of each direct function (rn_fn_ptr holds only the C functions then).
extern const uint32_t __start_x2w_tabs[] __attribute__((weak)), __stop_x2w_tabs[] __attribute__((weak));
static void x2w_tabs_load(RnCallSlot *t, uint32_t shift, uint32_t mask) {
    // Pass 1: initialize every ht to HT_EMPTY (0xffffffff). Two-pass is required when all 10 PE images share one unified x2w_ht.
    for (const uint32_t *p = __start_x2w_tabs; p < __stop_x2w_tabs;) {
        uint32_t *ht = (uint32_t *)p[0], bits = p[1], ngroups = p[2];
        memset(ht, 0xff, 8u << bits);   // every key HT_EMPTY (x2w_rs fc.rs): a probe needs no `target != 0` test
        for (p += 3; ngroups--;) {
            uint32_t n = p[1];
            p += 2 + 2u * n;
        }
    }
    // Pass 2: insert every image's entries into ht (unified or per-image) and fn_tab.
    for (const uint32_t *p = __start_x2w_tabs; p < __stop_x2w_tabs;) {
        uint32_t *ht = (uint32_t *)p[0], bits = p[1], ngroups = p[2];
        uint32_t hmask = (1u << bits) - 1u;
        for (p += 3; ngroups--;) {
            void (*enter)(Ctx *) = (void (*)(Ctx *))p[0];
            uint32_t n = p[1];
            for (p += 2; n--; p += 2) {
                uint32_t h = (p[0] * 2654435761u) >> (32 - bits);
                while (ht[2 * h] != 0xffffffffu && ht[2 * h] != p[0]) h = (h + 1) & hmask;
                // A cold id (x2w_rs --hot-tab, obj.rs COLD_BASE) is no table slot: a probe must miss and take x2w_dyn.
                if (p[1] < 0x80000000u && !icall_seen) { ht[2 * h] = p[0]; ht[2 * h + 1] = p[1]; }
                if (!enter) continue;
                uint32_t i = (p[0] * 2654435761u) >> shift;
                while (t[i].addr && t[i].addr != p[0]) i = (i + 1) & mask;
                if (!t[i].addr) { fprintf(stderr, "dispatch table: x2w entry %08x not in rn_fn_addr\n", p[0]); exit(1); }
                t[i].fn = enter; t[i].arg = p[1];
            }
        }
    }
}
#endif
static void fn_tab_build(void) {
    uint32_t bits = 1;
    while ((1u << bits) < 2 * rn_fn_count) bits++;
    RnCallSlot *t = calloc(1u << bits, sizeof *t);
    if (!t) { fprintf(stderr, "dispatch table: out of memory\n"); exit(1); }
    fn_tab_shift = 32 - bits; fn_tab_mask = (1u << bits) - 1;
    for (uint32_t k = 0; k < rn_fn_count; k++) {
        uint32_t i = (rn_fn_addr[k] * 2654435761u) >> fn_tab_shift;
        while (t[i].addr) i = (i + 1) & fn_tab_mask;
        t[i].addr = rn_fn_addr[k]; t[i].fn = rn_fn_ptr[k];
    }
    if (getenv("RN_ICALL_PROFILE")) { icall_seen = calloc(fn_tab_mask + 1, sizeof *icall_seen); rn_call_dbg = 1; }
#ifdef __wasm__
    x2w_tabs_load(t, fn_tab_shift, fn_tab_mask);
#endif
    for (uint32_t i = 0; i <= fn_tab_mask; i++)
        if (t[i].addr && !t[i].fn) { fprintf(stderr, "dispatch table: no code for %08x\n", t[i].addr); exit(1); }
    fn_tab = t;
}
#ifdef RN_PAR
static const RnCallSlot no_slot;
__attribute__((constructor)) static void pcache_init(void) {
    fn_tab_build();
    for (uint32_t k = 0; k < (1u << 16); k++) rn_call_pcache[k] = &no_slot;
}
#elif defined(__wasm__)
// Before any guest code: an x2w_icall table that is still .bss zeros has no HT_EMPTY key, so a probe would never end.
__attribute__((constructor)) static void x2w_tab_init(void) { fn_tab_build(); }
#endif

// The game's own race: a resource load (0x12fe000) points the allocator global [0x1ac18f8] at its allocator and clears it
// again under a lock, while the post-load step of another thread reads it twice with no lock, between calls to two getters.
// Cleared in between, the second call goes through a null object. Field stop on main1224s, 4517 s and 5546 s into play.
// At these six return sites the getters take no stack arguments and feed only statistics, so 0 is a safe answer.
// Returns 1 if the call was answered. tools/compat/alloc_race.js forces it.
static int null_getter(Ctx *c) {
    if (!guest_ok(c, c->r[ESP], 4)) return 0;
    uint32_t ra = ld(c, c->r[ESP], 4);
    if (ra != 0x012af07d && ra != 0x012af08a && ra != 0x012afea0 && ra != 0x012afeaf &&
        ra != 0x01288f67 && ra != 0x01288f76) return 0;
    rn_log("null getter at return %08x: the allocator global was cleared by another thread, going on", ra);
    c->r[EAX] = 0; c->r[ESP] += 4; c->ret = ra;      // without ret the caller takes it for a return to somewhere else and the game ends
    return 1;
}

static void call_guest_slow(Ctx *c, uint32_t target);
void rn_call_slow(Ctx *c, uint32_t target) {
    if (target >= HOST_BASE) { call_host_par(c, target); return; }
    if (__builtin_expect(rn_prof_va_on, 0)) {
        uint64_t prev = rn_prof_va_call(c, target);
        call_guest_slow(c, target);
        rn_prof_va_leave(prev);
        return;
    }
    call_guest_slow(c, target);
}
static void call_guest_slow(Ctx *c, uint32_t target) {
    if (__builtin_expect(icall_seen != NULL && fn_tab != NULL, 0)) {
        uint32_t j = (target * 2654435761u) >> fn_tab_shift;
        while (fn_tab[j].addr && fn_tab[j].addr != target) j = (j + 1) & fn_tab_mask;
        if (fn_tab[j].addr == target) __atomic_fetch_add(&icall_seen[j], 1, __ATOMIC_RELAXED);
    }
    uint32_t slot_i = (target * 2654435761u) >> 16;
#ifdef RN_PAR
    const RnCallSlot *s = __atomic_load_n(&rn_call_pcache[slot_i], __ATOMIC_RELAXED);
    if (__builtin_expect(s->addr == target && target, 1)) { rn_enter(c, s); return; }
#else
    if (__builtin_expect(rn_call_cache[slot_i].addr == target && target, 1)) { rn_enter(c, &rn_call_cache[slot_i]); return; }
#endif
    if (__builtin_expect(!fn_tab, 0)) fn_tab_build();
    uint32_t i = (target * 2654435761u) >> fn_tab_shift;
    while (fn_tab[i].addr && fn_tab[i].addr != target) i = (i + 1) & fn_tab_mask;
    if (__builtin_expect(target && fn_tab[i].addr == target, 1)) {
#ifdef RN_PAR
        __atomic_store_n(&rn_call_pcache[slot_i], &fn_tab[i], __ATOMIC_RELAXED);
#else
        rn_call_cache[slot_i] = fn_tab[i];
#endif
        rn_enter(c, &fn_tab[i]);
        return;
    }
    if (!target && null_getter(c)) return;
    c->halt_at = target;
    char hex[2 * 32 + 1] = "";
    for (uint32_t k = 0; k < 32 && (uint64_t)target + k < c->memsz; k++) snprintf(hex + 2 * k, 3, "%02x", c->mem[target + k]);
    uint32_t ra = guest_ok(c, c->r[ESP], 4) ? ld(c, c->r[ESP], 4) : 0;
    rn_halt(c, "no lifted function at %08x (bytes %s, ret %08x)", target, hex, ra);
}

// host/snap.c: a lifted function starts at a.
int dispatch_has_entry(uint32_t a) {
    if (!fn_tab) fn_tab_build();
    uint32_t i = (a * 2654435761u) >> fn_tab_shift;
    while (fn_tab[i].addr && fn_tab[i].addr != a) i = (i + 1) & fn_tab_mask;
    return a && fn_tab[i].addr == a;
}

// Resumable variants (x2w_rs fc.rs Abi::Resume, obj.rs x2w_rtabs): a return site seen on a thread stopped at a snapshot
// quiesce (a `live` line, x2w_rs module.rs resume_roots) resumes in the variant of its function, entered by
// x2w_renter_<nin>_<nout>(Ctx*, variant, k). Normal play never calls them.
typedef struct { uint32_t addr, slot, k; void (*enter)(Ctx *, uint32_t, uint32_t); } ResumeSite;
static ResumeSite *rs_tab;
static uint32_t rs_mask, rs_n, rs_hash = 2166136261u;
#ifdef __wasm__
extern const uint32_t __start_x2w_rtabs[] __attribute__((weak)), __stop_x2w_rtabs[] __attribute__((weak));
// Block per image: u32 ngroups, per group u32 enter, u32 nvar, per variant u32 slot, u32 k0, u32 n, n x u32 site.
static void rs_walk(void (*put)(uint32_t a, uint32_t slot, uint32_t k, void (*enter)(Ctx *, uint32_t, uint32_t))) {
    for (const uint32_t *p = __start_x2w_rtabs; p < __stop_x2w_rtabs;)
        for (uint32_t ng = *p++; ng--;) {
            void (*enter)(Ctx *, uint32_t, uint32_t) = (void (*)(Ctx *, uint32_t, uint32_t))p[0];
            for (uint32_t nv = p[1], *q = (uint32_t *)(p += 2); nv--; q = (uint32_t *)p) {
                uint32_t slot = q[0], k0 = q[1], n = q[2];
                for (uint32_t j = 0; j < n; j++) put(q[3 + j], slot, k0 + j, enter);
                p += 3 + n;
            }
        }
}
#else
static void rs_walk(void (*put)(uint32_t, uint32_t, uint32_t, void (*)(Ctx *, uint32_t, uint32_t))) { (void)put; }
#endif
static void rs_count(uint32_t a, uint32_t slot, uint32_t k, void (*enter)(Ctx *, uint32_t, uint32_t)) {
    (void)enter; rs_n++;
    rs_hash = (((rs_hash ^ a) * 16777619u ^ k) * 16777619u ^ slot) * 16777619u;
}
static void rs_put(uint32_t a, uint32_t slot, uint32_t k, void (*enter)(Ctx *, uint32_t, uint32_t)) {
    uint32_t i = (a * 2654435761u) & rs_mask;
    while (rs_tab[i].addr && rs_tab[i].addr != a) i = (i + 1) & rs_mask;
    if (!rs_tab[i].addr) rs_tab[i] = (ResumeSite){a, slot, k, enter};   // a site in two functions: the first variant
}
static pthread_once_t rs_once = PTHREAD_ONCE_INIT;
static void rs_build(void) {
    rs_walk(rs_count);
    uint32_t size = 2;
    while (size < 2 * rs_n) size *= 2;
    rs_tab = calloc(size, sizeof *rs_tab);
    if (!rs_tab) { fprintf(stderr, "resume table: out of memory\n"); exit(1); }
    rs_mask = size - 1;
    rs_walk(rs_put);
    rn_log("resume: %u return sites have a resumable variant", rs_n);
}
static const ResumeSite *rs_find(uint32_t a) {
    pthread_once(&rs_once, rs_build);
    uint32_t i = (a * 2654435761u) & rs_mask;
    while (rs_tab[i].addr && rs_tab[i].addr != a) i = (i + 1) & rs_mask;
    return a && rs_tab[i].addr == a ? &rs_tab[i] : NULL;
}
int dispatch_has_resume(uint32_t a) { return rs_find(a) != NULL; }
uint32_t dispatch_resume_tag(void) { pthread_once(&rs_once, rs_build); return rs_hash ^ rs_n; }
// A restored thread returns to a: the lifted function there, else the variant that resumes at that return site.
void rn_resume(Ctx *c, uint32_t a) {
    if (dispatch_has_entry(a)) { rn_call(c, a); return; }
    const ResumeSite *s = rs_find(a);
    if (!s) { c->halt_at = a; rn_halt(c, "snap: no resumable variant for return address %08x", a); return; }
    s->enter(c, s->slot, s->k);
}

// The out-of-line rn_call the lifted code emits ((rn_call)(c, t), tools/recomp/lift.py call_to). rn_call_dbg (set by
// RN_PROF_VA, host/prof_va.c) sends every call to rn_call_slow, as host/rt.h rn_call_fast does.
void rn_call(Ctx *c, uint32_t target) {
    if (__builtin_expect(target >= HOST_BASE, 1)) { call_host_par(c, target); return; }
    if (__builtin_expect(rn_call_dbg, 0)) { rn_call_slow(c, target); return; }
#ifdef RN_PAR
    const RnCallSlot *s = __atomic_load_n(&rn_call_pcache[(target * 2654435761u) >> 16], __ATOMIC_RELAXED);
#else
    RnCallSlot *s = &rn_call_cache[(target * 2654435761u) >> 16];
#endif
    if (__builtin_expect(s->addr == target && target, 1)) { rn_enter(c, s); return; }
    rn_call_slow(c, target);
}

void dispatch_report(void) {
    unsigned end = ring_n, n = end < RING ? end : RING;
    rn_log("last %u API calls (oldest first):", n);
    for (unsigned k = end - n; k < end; k++)
        rn_log("  %s!%s  <- %08x", hosts[ring[k % RING]].dll, hosts[ring[k % RING]].name, ring_ret[k % RING]);
    int used = 0;
    for (int k = 0; k < nhosts; k++) used += hosts[k].calls != 0;
    rn_log("distinct APIs called: %d of %d imported", used, nhosts);
}

uint64_t rn_rdtsc(Ctx *c) {
    (void)c;
    return now_ns() * 16 / 5;
}

static char halt_msg[256];
extern const char *files_last_open(void);
extern void rn_heap_usage(uint32_t *used, uint32_t *peak);

void rn_stop_context(Ctx *c) {
    uint32_t used = 0, peak = 0;
    rn_heap_usage(&used, &peak);
    rn_log("STOP %s (at %08x tid %x) context {\"guest_mb\":%u,\"heap_used_mb\":%.2f,\"heap_peak_mb\":%.2f,\"last_file\":\"%s\"}",
           c->why ? c->why : "(no reason)", c->halt_at, ld(c, c->fs + 0x24, 4),
           c->memsz >> 20, used / 1048576.0, peak / 1048576.0, files_last_open());
}

void rn_halt(Ctx *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(halt_msg, sizeof halt_msg, fmt, ap);
    va_end(ap);
    c->halt = 1;
    c->ret = 0;                 // RC (host/rt.h): a halted callee fails its caller's return check
    c->why = halt_msg;
}

// The return check after a guest call failed (host/rt.h RC): a halt, an unwind, or the callee returned elsewhere.
__attribute__((cold, noinline)) void rn_ret_slow(Ctx *c, uint32_t at) {
    if (c->halt || c->uw) return;
    c->halt_at = at; c->why = "return address changed"; c->halt = 1; c->ret = 0;
}

void rn_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);
    fputc('\n', stdout);
    fflush(stdout);
}

int rn_trace(void) {
    static int t = -1;
    if (t < 0) t = getenv("RN_TRACE") != NULL;
    return t;
}

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
static uint8_t rn_fn_hits_buf[163840];
EMSCRIPTEN_KEEPALIVE uint32_t rn_fn_hits_ptr(void) { return (uint32_t)(uintptr_t)rn_fn_hits_buf; }
#endif
