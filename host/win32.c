#define _GNU_SOURCE                 // strnlen, strtok_r, strdup, clock_gettime, nanosleep, strcasestr under -std=c11 (emcc/musl)
#include <math.h>
#include <stdatomic.h>
// kernel32/user32/advapi32/winmm... as documented by Microsoft. We present Windows XP SP2, one CPU,
// code page 1252, the game installed at C:\MafiaII (exe at C:\MafiaII\pc\mafia2.exe). Ported from Max Payne 2's host.
#include <ctype.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "host.h"
#include "images.h"

#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_INVALID_HANDLE 6
#define ERROR_NOT_ENOUGH_MEMORY 8
#define ERROR_NO_MORE_FILES 18
#define ERROR_ALREADY_EXISTS 183
#define INVALID_HANDLE 0xffffffffu

static const char *MODULE_PATH = "C:\\MafiaII\\pc\\mafia2.exe";
static const char *GAME_DIR = "C:\\MafiaII\\pc";      // the exe's folder: the DLLs sit next to it, and the first current directory
void win32_set_root(const char *dir) { files_set_root(dir); }

void set_error(Ctx *c, uint32_t e) { st(c, c->fs + 0x34, e, 4); }
static uint32_t gstrlen(Ctx *c, uint32_t p) { return (uint32_t)strnlen(G(p), c->memsz - p); }
static void put_str(Ctx *c, uint32_t dst, const char *s) { memcpy(G(dst), s, strlen(s) + 1); }

Telem rn_telem;
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
EMSCRIPTEN_KEEPALIVE uint32_t rn_telem_addr(void) { return (uint32_t)(uintptr_t)&rn_telem; }
#endif

static struct timespec t0;
static _Atomic int t0_set;          // rn_guest_ms: the page can ask before the host has a clock origin
static _Atomic uint32_t t0_gen;     // bumped on win32_init / win32_snap_load to re-sync per-thread emscripten_get_now()
static uint64_t real_ns_mono(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)((int64_t)(ts.tv_sec - t0.tv_sec) * 1000000000 + (ts.tv_nsec - t0.tv_nsec));   // signed: nsec may be below t0's
}
#ifdef __EMSCRIPTEN__
// Calibrated emscripten_get_now() with per-thread coalesced monotonic fast path:
// Mafia II queries QPC/GetTickCount ~1,430-1,612x/frame (~4 us apart), burning >500 ms in WASM->JS crossings.
// Between syncs (every 16th call, plus mandatory resync on every Present via g_clk_epoch and on every Sleep/Wait),
// return a strictly monotonic +250 ns step floored by g_clk_shared_ns (<65 us worst-case intra-frame lag, 0 frame-dt drift).
// Opt out with RN_EXACT_CLOCK=1.
// Isolate the shared clock floor onto its own 128-byte cache line so periodic stores never
// RFO-invalidate read-mostly t0_gen / g_clk_epoch / g_clk_fz / g_clk_exact across 18+ workers.
static _Alignas(128) _Atomic uint64_t g_clk_shared_ns;
static _Alignas(128) _Atomic uint32_t g_clk_epoch;
typedef struct { uint64_t freeze_ns, frozen_at; } ClkFreeze;
static ClkFreeze g_clk_fz[2];
static _Atomic uint32_t g_clk_fz_i;
void win32_io_freeze_begin(void) {
    uint32_t cur = atomic_load_explicit(&g_clk_fz_i, memory_order_relaxed);
    ClkFreeze prev = g_clk_fz[cur & 1];
    if (prev.frozen_at) return;
    uint64_t raw = real_ns_mono();
    ClkFreeze next = { prev.freeze_ns, raw ? raw : 1u };
    uint32_t ni = cur + 1;
    g_clk_fz[ni & 1] = next;
    atomic_store_explicit(&g_clk_fz_i, ni, memory_order_release);
    atomic_fetch_add_explicit(&g_clk_epoch, 1u, memory_order_release);
}
void win32_io_freeze_end(void) {
    uint32_t cur = atomic_load_explicit(&g_clk_fz_i, memory_order_relaxed);
    ClkFreeze prev = g_clk_fz[cur & 1];
    if (!prev.frozen_at) return;
    uint64_t raw = real_ns_mono();
    // Leave at least 1 ms of elapsed guest time across a paused Present so Mafia II 0x5acae0 never sees dt == 0.0f.
    uint64_t dt = raw > prev.frozen_at + 1000000ULL ? (raw - prev.frozen_at - 1000000ULL) : 0;
    ClkFreeze next = { prev.freeze_ns + dt, 0 };
    uint32_t ni = cur + 1;
    g_clk_fz[ni & 1] = next;
    atomic_store_explicit(&g_clk_fz_i, ni, memory_order_release);
    atomic_fetch_add_explicit(&g_clk_epoch, 1u, memory_order_release);
}
static _Atomic int g_clk_exact = -1;
static __thread int64_t t_clk_bias_ns;
static __thread uint32_t t_clk_gen;
static __thread uint64_t t_clk_last_ns;
static __thread uint32_t t_clk_fast;
static __thread uint32_t t_clk_ep;
static inline int clk_exact_on(void) {
    int v = atomic_load_explicit(&g_clk_exact, memory_order_relaxed);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("RN_EXACT_CLOCK");
        v = (e && *e && strcmp(e, "0") != 0) ? 1 : 0;
        atomic_store_explicit(&g_clk_exact, v, memory_order_relaxed);
    }
    return v;
}
void win32_clock_sync(void) { t_clk_fast = 0; }
static uint64_t real_ns(void) {
    uint32_t g = atomic_load_explicit(&t0_gen, memory_order_acquire);
    if (__builtin_expect(!g || t_clk_gen != g, 0)) {
        if (!g) return real_ns_mono();
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t mono = (int64_t)(ts.tv_sec - t0.tv_sec) * 1000000000LL + (ts.tv_nsec - t0.tv_nsec);
        int64_t now_e = (int64_t)(emscripten_get_now() * 1e6);
        t_clk_bias_ns = mono - now_e;
        t_clk_gen = g;
        ClkFreeze fz = g_clk_fz[atomic_load_explicit(&g_clk_fz_i, memory_order_acquire) & 1];
        int64_t eff = (fz.frozen_at ? (int64_t)fz.frozen_at : mono) - (int64_t)fz.freeze_ns;
        uint64_t u = eff < 0 ? 0 : (uint64_t)eff;
        t_clk_last_ns = u;
        t_clk_fast = 0;
        return u;
    }
    uint32_t ep = atomic_load_explicit(&g_clk_epoch, memory_order_relaxed);
    if (__builtin_expect(t_clk_fast > 0 && t_clk_ep == ep, 1)) {
        t_clk_fast--;
        uint64_t u = t_clk_last_ns + 250u;
        uint64_t sh = atomic_load_explicit(&g_clk_shared_ns, memory_order_relaxed);
        if (sh > u) u = sh;
        t_clk_last_ns = u;
        return u;
    }
    ClkFreeze fz = g_clk_fz[atomic_load_explicit(&g_clk_fz_i, memory_order_acquire) & 1];
    int64_t raw = fz.frozen_at ? (int64_t)fz.frozen_at : ((int64_t)(emscripten_get_now() * 1e6) + t_clk_bias_ns);
    int64_t v = raw - (int64_t)fz.freeze_ns;
    uint64_t u = v < 0 ? 0 : (uint64_t)v;
    if (u <= t_clk_last_ns) u = t_clk_last_ns + 1u;
    t_clk_last_ns = u;
    uint64_t sh = atomic_load_explicit(&g_clk_shared_ns, memory_order_relaxed);
    // Throttle cross-core RFO stores to 50 us steps (still within <65 us intra-frame floor bound).
    if (u > sh + 50000ULL) atomic_store_explicit(&g_clk_shared_ns, u, memory_order_relaxed);
    t_clk_ep = ep;
    t_clk_fast = (clk_exact_on() || fz.frozen_at) ? 0u : 15u;
    return u;
}
#else
void win32_clock_sync(void) {}
void win32_io_freeze_begin(void) {}
void win32_io_freeze_end(void) {}
static uint64_t real_ns(void) { return real_ns_mono(); }
#endif
// RN_FFWD_UNTIL_S / RN_FFWD_RATE (host/ffwd.inc): the guest clock is the real one plus ffwd_bonus, which only Presents
// before the hand-off raise. Off: the bonus stays 0 and every path below is the plain real clock.
#include "ffwd.inc"
static Ffwd ffwd;                               // written by Present only (one device thread)
static _Atomic uint64_t ffwd_bonus;
static _Atomic int ffwd_state = -1;             // -1 not read yet, 0 off or handed off, 1 fast-forwarding
static uint64_t bonus_us(void) { return atomic_load_explicit(&ffwd_bonus, memory_order_relaxed); }
// Bullet time (the page's B key, web/input.js): the guest clock runs at s/65536 of the raw one (real + bonus). Each
// Present eases s toward the target and re-anchors where the old line meets the new one, so the clock stays continuous;
// a per-thread floor keeps it monotonic for a thread whose fast-path raw read lags the anchor by a few us. Every guest
// time source goes through now_us/now_ns, so the whole game (physics, animation, AI, the DirectSound mixer clock) slows
// together, and web/audio.js plays the mixer at the same rate (pitched down). Off (never pressed): identity, one load.
typedef struct { uint64_t ar, ag; uint32_t s; } Warp;          // guest_ns = ag + (raw_ns - ar) * s / 65536
static Warp warps[2];
static _Atomic uint32_t warp_i, warp_used, warp_target = 65536, warp_gen;
static _Atomic uint32_t warp_cur = 65536;                       // the scale now (web/audio.js reads it from the heap)
static __thread uint64_t t_warp_last;
static __thread uint32_t t_warp_gen;
static uint64_t warp_line(const Warp *w, uint64_t raw) {
    int64_t d = (int64_t)(raw - w->ar);
    int64_t q = d >> 16, r = d & 0xffff;                         // no overflow for any d
    return w->ag + (uint64_t)(q * (int64_t)w->s + ((r * (int64_t)w->s) >> 16));
}
static uint64_t warp_ns(uint64_t raw) {
    uint32_t wg = atomic_load_explicit(&warp_gen, memory_order_acquire);
    if (t_warp_gen != wg) { t_warp_last = 0; t_warp_gen = wg; }
    if (__builtin_expect(!atomic_load_explicit(&warp_used, memory_order_acquire), 1)) return raw;
    uint64_t g = warp_line(&warps[atomic_load_explicit(&warp_i, memory_order_acquire) & 1], raw);
    if (g < t_warp_last) g = t_warp_last;
    return t_warp_last = g;
}
static void warp_present(void) {                                 // the presenting thread only
    uint32_t tgt = atomic_load_explicit(&warp_target, memory_order_relaxed), used = atomic_load(&warp_used);
    uint32_t s = used ? warps[warp_i & 1].s : 65536;
    if (s == tgt) return;
    int32_t step = ((int32_t)tgt - (int32_t)s) / 5;                // ~8 Presents to 95 %: a 130 ms ease at 60 fps
    uint32_t ns = (step > -256 && step < 256) ? tgt : (uint32_t)((int32_t)s + step);
    uint64_t raw = real_ns() + bonus_us() * 1000;
    Warp n = { raw, used ? warp_line(&warps[warp_i & 1], raw) : raw, ns };
    uint32_t i = atomic_load(&warp_i) + 1;
    warps[i & 1] = n;
    atomic_store_explicit(&warp_i, i, memory_order_release);
    atomic_store_explicit(&warp_used, 1, memory_order_release);
    atomic_store_explicit(&warp_cur, ns, memory_order_relaxed);
}
#ifdef __EMSCRIPTEN__
// q16 = 65536 * scale (0.05x .. 2x); returns the scale in effect. 0 only reads. 2x (N, "skip the drive") is the game's
// own 30 fps step at 60 fps, a frame time the console versions ran at.
EMSCRIPTEN_KEEPALIVE uint32_t rn_timewarp(uint32_t q16) {
    if (q16) {
        if (q16 < 3277) q16 = 3277;
        if (q16 > 131072) q16 = 131072;
        if (q16 != atomic_load(&warp_target)) rn_log("timewarp: guest clock to %.2fx", q16 / 65536.0);
        atomic_store(&warp_target, q16);
    }
    return atomic_load(&warp_cur);
}
EMSCRIPTEN_KEEPALIVE uint32_t rn_timewarp_addr(void) { return (uint32_t)(uintptr_t)&warp_cur; }
#endif
uint64_t now_us(void);
uint64_t now_ns(void) {     // the same clock in ns (rn_rdtsc): restored with now_us
    int rn_vclock(void);
    if (rn_vclock()) return now_us() * 1000;
    uint64_t b = bonus_us();
    return warp_ns(real_ns() + b * 1000);
}
// RN_VCLOCK=1 (test only): the guest's clock is virtual. Every guest clock read (GetTickCount, QueryPerformanceCounter,
// timeGetTime, RDTSC via now_ns, Bink, DirectSound) goes through now_us, so this one switch decides the game's time:
// +1 us per read (spin-waits still end), +1/60 s per Present (rn_vclock_frame), Sleep(ms) adds ms without sleeping.
// The game then simulates as fast as the CPU allows, and its timing no longer depends on machine load.
static _Atomic int vclock = -1;
static _Atomic uint64_t vclock_us;
int rn_vclock(void) { if (vclock < 0) { const char *e = getenv("RN_VCLOCK"); vclock = e && atoi(e) > 0; } return vclock; }
void rn_vclock_add(uint64_t us) { vclock_us += us; }
static uint64_t real_us(void) { return real_ns() / 1000; }
uint64_t now_us(void) {
    if (rn_vclock()) return ++vclock_us;
    if (__builtin_expect(!atomic_load_explicit(&warp_used, memory_order_acquire), 1)) return ffwd_now_us(&ffwd_bonus, real_us);
    return now_ns() / 1000;
}
// 1 while fast-forwarding. The first call reads the environment; the first call at or past the target hands off.
int rn_ffwd_on(void) {
    int s = atomic_load_explicit(&ffwd_state, memory_order_relaxed);
    if (s < 0) {
        Ffwd f;
        ffwd_config(&f, getenv("RN_FFWD_UNTIL_S"), getenv("RN_FFWD_RATE"));
        int want = f.until_us && !rn_vclock(), unread = -1;
        if (atomic_compare_exchange_strong(&ffwd_state, &unread, 2)) {      // 2: this thread configures
            ffwd = f;
            atomic_store(&ffwd_state, want);
            if (want) rn_log("ffwd: fast-forward to guest %.3f s, at least %.2f ms of guest time per Present, no screen wait, sound muted",
                             (double)f.until_us / 1e6, (double)f.step_us / 1e3);
        } else while (atomic_load(&ffwd_state) == 2) {}
        s = atomic_load(&ffwd_state);
    }
    if (s != 1) return 0;
    uint64_t g = now_us();
    if (ffwd_running(&ffwd, g)) return 1;
    int on = 1;
    if (atomic_compare_exchange_strong(&ffwd_state, &on, 0))
        rn_log("ffwd: hand-off at guest %.3f s, real %.3f s (%u Presents fast-forwarded, %.2fx); real time, screen wait and sound from here",
               (double)g / 1e6, (double)(g - bonus_us()) / 1e6, ffwd.presents, (double)g / (double)(g - bonus_us() ? g - bonus_us() : 1));
    return 0;
}
// host/d3d9.c Present, after the frame is submitted: the frame's guest time is at least ffwd.step_us.
void rn_ffwd_present(void) {
#ifdef __EMSCRIPTEN__
    atomic_fetch_add_explicit(&g_clk_epoch, 1, memory_order_relaxed);
    t_clk_fast = 0;
#endif
    warp_present();
    if (!rn_ffwd_on()) return;
    uint64_t add = ffwd_present_bonus(&ffwd, now_us());
    if (add) atomic_fetch_add_explicit(&ffwd_bonus, add, memory_order_relaxed);
    if (ffwd.done) rn_ffwd_on();                // at the target: hand off now
}
#ifdef __EMSCRIPTEN__
// tools/air/web_boot.mjs: guest milliseconds for RN_WEB_KEYS "g<seconds>:<key>" (reads the clock without moving RN_VCLOCK).
// Before host init t0 is zero and real_ns() is the raw monotonic clock, past any g<seconds> key (ffwd1: g41 pressed at
// guest 162 ms); until then the guest has had no time.
EMSCRIPTEN_KEEPALIVE double rn_guest_ms(void) { if (!atomic_load(&t0_set)) return 0; return rn_vclock() ? (double)vclock_us / 1000 : (double)now_us() / 1000; }   // what the game sees (bullet time included)
#endif

// ---- guest heap: boundary tags, size-class free lists, coalescing ----------------------------
// Block: [size|used] header (8 bytes: size, prev size), payload 16-aligned. Sizes in bytes.
static uint32_t brk_ptr, vtop, heap_top, heap_used, heap_high, heap_base, heap_limit;
#define NBIN 64
static uint32_t bins[NBIN];     // free list heads (guest addresses of blocks)
static uint64_t bin_mask;       // bit k set iff bins[k] != 0
#define HDR 16u
#define B_SIZE(b) ld(c, (b), 4)
#define B_PREV(b) ld(c, (b) + 4, 4)
#define B_NEXTF(b) ld(c, (b) + 8, 4)
#define B_PREVF(b) ld(c, (b) + 12, 4)
static int bin_of(uint32_t sz) {       // two bins per power of two
    if (sz < 64) return 0;
    int msb = 31 - __builtin_clz(sz);
    int b = (msb - 6) * 2 + (int)((sz >> (msb - 1)) & 1u) + 1;
    return b < NBIN ? b : NBIN - 1;
}
static void unlink_free(Ctx *c, uint32_t b) {
    uint32_t n = B_NEXTF(b), p = B_PREVF(b), sz = B_SIZE(b) & ~1u;
    if (p) st(c, p + 8, n, 4);
    else { int k = bin_of(sz); bins[k] = n; if (!n) bin_mask &= ~(1ull << k); }
    if (n) st(c, n + 12, p, 4);
}
static void push_free(Ctx *c, uint32_t b, uint32_t sz) {
    int k = bin_of(sz);
    st(c, b, sz, 4);
    st(c, b + 8, bins[k], 4);
    st(c, b + 12, 0, 4);
    if (bins[k]) st(c, bins[k] + 12, b, 4);
    bins[k] = b;
    bin_mask |= 1ull << k;
    if (b + sz < brk_ptr) st(c, b + sz + 4, sz, 4);
}
// The guest heap in boundary-tag order: totals and blocks in use by size, powers of two (the walk is O(blocks); on a failed
// allocation and with RN_SAMPLE).
void rn_heap_report(Ctx *c) {
    uint32_t used = 0, nused = 0, fr = 0, nfr = 0, big = 0, hn[32] = {0}, hb[32] = {0};
    for (uint32_t b = heap_base, sz; b < brk_ptr && (sz = B_SIZE(b) & ~1u); b += sz)
        if (B_SIZE(b) & 1) { int k = 31 - __builtin_clz(sz); used += sz; nused++; hn[k]++; hb[k] += sz; }
        else { fr += sz; nfr++; if (sz > big) big = sz; }
    rn_log("heap: brk %08x used %u MB in %u blocks, free %u MB in %u (largest %u MB)", brk_ptr, used >> 20, nused, fr >> 20, nfr, big >> 20);
    for (int k = 0; k < 32; k++)
        if (hb[k] > (4u << 20)) rn_log("heap:   %8u..%-9u %6u blocks %5u MB", 1u << k, (2u << k) - 1, hn[k], hb[k] >> 20);
}
// RN_HEAPPEAK: one line each time the guest's span in use (brk + VirtualAlloc regions from the top) grows by 32 MB; it sizes
// GUEST_MEM (host.h) and compact-heap headroom. Web also prints the wasm heap top (guest block + host mallocs), which sizes INITIAL_MEMORY (build.py).
static void heap_peak(Ctx *c) {
    static int on = -1;
    static uint32_t mark;
    if (on < 0) on = getenv("RN_HEAPPEAK") != NULL;
    if (!on) return;
    uint32_t virt = c->memsz - vtop;
    uint32_t need = brk_ptr + virt;
    if (need < mark + (32u << 20)) return;
    mark = need;
#ifdef __EMSCRIPTEN__
    unsigned host = (unsigned)((uintptr_t)sbrk(0) >> 20);
#else
    unsigned host = 0;
#endif
    rn_log("heap peak: guest needs %u MB (brk %08x, virtual %u MB), wasm heap %u MB", need >> 20, brk_ptr, virt >> 20, host);
}
static void heap_charge(uint32_t size) {
    heap_used += size;
    if (heap_used > heap_high) heap_high = heap_used;
}

void rn_heap_usage(uint32_t *used, uint32_t *peak) {
    *used = heap_used;
    *peak = heap_high;
}

// Known-zero guest memory. wasm memory starts zeroed, and a restore leaves every page a save skipped (the brk..vtop gap among
// them) at zero. So [brk_hw, vtop_lw) holds zeroes, brk_hw being the highest break and vtop_lw the lowest vtop since boot or
// restore (releasing the lowest region raises vtop again over pages the game wrote: tools/mem/image_hole_test.c), and [fresh_lo, fresh_hi) is the part of the block the last heap_alloc
// took from it. Zero-fill skips both: writing zeroes there only makes the OS back pages the game may never touch.
// VirtualAlloc also serves the hole between mafia2.exe and the first DLL (image_hole below); [hole_hw, hole_hi) is its part
// never handed out, zero for the same reason.
static uint32_t brk_hw, vtop_lw, fresh_lo, fresh_hi, hole_lo, hole_hw, hole_hi;
static void zero_fill(Ctx *c, uint32_t lo, uint32_t hi) {
    uint32_t zl = brk_hw > brk_ptr ? brk_hw : brk_ptr, zh = heap_base == HEAP_LO ? vtop_lw : 0;
    for (int pass = 0; pass < 3 && lo < hi; pass++) {
        uint32_t a = pass == 2 ? hole_hw : pass ? fresh_lo : zl, b = pass == 2 ? hole_hi : pass ? fresh_hi : zh;
        if (a >= b || b <= lo || a >= hi) continue;
        if (a <= lo && b >= hi) return;
        if (a <= lo) { lo = b; continue; }
        if (b >= hi) { hi = a; continue; }
        memset(G(lo), 0, a - lo); lo = b;                    // the known-zero part is inside: fill both sides
    }
    if (lo < hi) memset(G(lo), 0, hi - lo);
}
static uint32_t heap_alloc(Ctx *c, uint32_t n) {
    if (n >= (8u << 20) && getenv("RN_SNAPCENSUS")) rn_log("census: heap alloc %u KB, guest caller %08x %08x", n >> 10, ld(c, c->r[ESP], 4), ld(c, c->r[ESP] + 4, 4));
    fresh_lo = fresh_hi = 0;
    uint32_t need = (n + HDR + 15) & ~15u;
    if (need < 32) need = 32;
    if (need < n) return 0;
    for (uint64_t m = bin_mask & (~0ull << bin_of(need)); m; m &= m - 1) {
        int k = __builtin_ctzll(m);
        for (uint32_t b = bins[k], tries = 0; b && tries < 64; b = B_NEXTF(b), tries++) {
            uint32_t sz = B_SIZE(b);
            if (sz < need) continue;
            unlink_free(c, b);
            if (sz - need >= 64) {
                push_free(c, b + need, sz - need);
                st(c, b + need + 4, need, 4);
                sz = need;
            }
            st(c, b, sz | 1, 4);
            heap_charge(sz);
            return b + HDR;
        }
    }
    uint32_t end = vtop < heap_limit ? vtop : heap_limit;
    if (need >= end - brk_ptr) {   // report the first few failures with the heap's state
        static int fails;
        if (fails++ < 5) {
            fprintf(stderr, "heap: alloc of %u bytes failed: limit %08x vtop %08x\n", n, end, vtop);
            rn_heap_report(c);
        }
        return 0;
    }
    uint32_t b = brk_ptr;
    if (heap_base == HEAP_LO && b + need > brk_hw) { fresh_lo = (b + HDR > brk_hw ? b + HDR : brk_hw); fresh_hi = b + need < vtop_lw ? b + need : vtop_lw; }
    st(c, b, need | 1, 4);
    st(c, b + 4, heap_top, 4);           // size of the previous block
    brk_ptr += need;
    if (brk_ptr > brk_hw) brk_hw = brk_ptr;
    heap_top = need;
    heap_charge(need);
    heap_peak(c);
    return b + HDR;
}
static uint32_t heap_size(Ctx *c, uint32_t p) { return (B_SIZE(p - HDR) & ~1u) - HDR; }
static void heap_free(Ctx *c, uint32_t p) {
    uint32_t b = p - HDR, hdr = B_SIZE(b);
    if (!(hdr & 1)) return;                // already free: a double free would corrupt bins[]
    uint32_t sz = hdr & ~1u;
    heap_used -= sz;
    uint32_t nx = b + sz;
    if (nx < brk_ptr && !(B_SIZE(nx) & 1)) { unlink_free(c, nx); sz += B_SIZE(nx); }
    uint32_t pv = B_PREV(b);
    if (b > heap_base && pv && !(B_SIZE(b - pv) & 1)) { b -= pv; unlink_free(c, b); sz += pv; }
    if (b + sz == brk_ptr) { brk_ptr = b; heap_top = B_PREV(b); return; }
    push_free(c, b, sz);
}
void guest_free(uint32_t p) { if (p) heap_free(g_ctx, p); }           // of guest_alloc: the guest must hold no pointer to it
uint32_t guest_alloc(uint32_t size) {
    Ctx *c = g_ctx;
    uint32_t p = heap_alloc(c, size);
    if (p) zero_fill(c, p, p + size);
    return p;
}

// ---- VirtualAlloc: 64 KB granularity, top down from the end of guest memory --------------------
#define MAX_REGIONS 16384
typedef struct { uint32_t base, size, commit, protect; int free; } Region;
static Region regions[MAX_REGIONS];
// Committed pages, one bit per 4 KB page, as Windows keeps them: a page of a reservation is readable only once committed, and
// the game's pool reserves 128 MB twice and commits what it uses (mafia2 0x155eea4 reserves, 0x155eed0 commits). A save skips
// pages never committed; reading them would make them resident on macOS (about 250 MB in Ch2).
static uint8_t commit_map[(HOST_BASE >> 12) >> 3];
static void commit_set(uint32_t lo, uint32_t hi, int on) {
    for (uint32_t q = lo >> 12, e = (hi + 0xfffu) >> 12; q < e && q < (HOST_BASE >> 12); q++)
        if (on) commit_map[q >> 3] |= (uint8_t)(1u << (q & 7)); else commit_map[q >> 3] &= (uint8_t)~(1u << (q & 7));
}
static int committed(uint32_t q) { return commit_map[q >> 3] >> (q & 7) & 1; }
static int nregions;
// The address space between mafia2.exe's image and the first DLL (GOG: 0x01d60000..0x10000000, 226 MB) is free on Windows
// too. It starts as one free region, so VirtualAlloc fills it before it goes down from the top; that is 226 MB the guest
// window (RN_GUEST_END, x2w_rs_build.py --compact-mem) does not have to reserve and, on Windows, commit.
static void image_hole(uint32_t lo, uint32_t hi) {
    lo = (lo + 0xffffu) & ~0xffffu; hi &= ~0xffffu;
    if (lo >= hi) return;
    hole_lo = hole_hw = lo; hole_hi = hi;
    regions[nregions++] = (Region){lo, hi - lo, 0, 4, 1};
}
// The game's two TinyAlloc pools reserve 128 MB each and commit at most 4 MB of it: the grow step (mafia2 0x622a10) commits
// one page at base + used only while used < cap ([pool+0xc], 0x622a47), then falls back to the game's central allocator.
// The window (x2w_rs_build.py --compact-mem, --mobile-mem) has no room for 248 MB of dead address space, so the constructor's reserve
// argument becomes the cap. It must change in the guest, not only here: free and realloc take [base, base + reserve) as the
// pool's own (0x625672..0x625680, [pool+8]), so a shorter region behind the old value would send foreign blocks to the pool.
#define TINY_POOL_WINDOW (1536u << 20)      // 1,536 MiB and up keep the original reservation
static void tiny_pool_args(Ctx *c, uint32_t esp) {     // at 0x6234d0, thiscall: [esp] return, +4 reserve, +8 cap
    uint32_t reserve = ld(c, esp + 4, 4), cap = (ld(c, esp + 8, 4) + 0xffffu) & ~0xffffu;
    if (c->memsz >= TINY_POOL_WINDOW || !cap || cap >= reserve) return;
    st(c, esp + 4, cap, 4);
    rn_log("tiny pool: reserve %u -> %u KB (cap)", reserve >> 10, cap >> 10);
}
void rn_tiny_pool(Ctx *c) { tiny_pool_args(c, c->r[ESP]); }
#include "language.inc"
static uint32_t va_reused_cnt, va_released_cnt;
static Region *region_at(uint32_t a) {
    for (int k = 0; k < nregions; k++)
        if (!regions[k].free && a >= regions[k].base && a < regions[k].base + regions[k].size) return &regions[k];
    return NULL;
}
static uint32_t virtual_alloc_mem(Ctx *c, uint32_t sz, uint32_t commit, uint32_t prot) {
    if (!sz) return 0;
    int best = -1;
    for (int k = 0; k < nregions; k++)
        if (regions[k].free && regions[k].size >= sz && (best < 0 || regions[k].size < regions[best].size))
            best = k;
    if (best >= 0) {
        Region *r = &regions[best];
        uint32_t base = r->base;
        if (r->size > sz && nregions < MAX_REGIONS) {
            r->base += sz;
            r->size -= sz;
            regions[nregions++] = (Region){base, sz, commit, prot, 0};
        } else {
            r->free = 0;
            r->commit = commit;
            r->protect = prot;
            sz = r->size;
        }
        va_reused_cnt++;
        zero_fill(c, base, base + sz);
        if (base < hole_hi && base + sz > hole_hw) hole_hw = base + sz;
        commit_set(base, base + sz, commit);
        return base;
    }
    uint32_t floor = brk_ptr > HEAP_LO ? brk_ptr : HEAP_LO;
    if (nregions == MAX_REGIONS || sz >= vtop - floor) {
        static int fails;
        if (fails++ < 5) {
            uint32_t used = 0, fr = 0, big = 0; int nfr = 0;
            for (int k = 0; k < nregions; k++) {
                if (!regions[k].free) { used += regions[k].size; continue; }
                fr += regions[k].size; nfr++;
                if (regions[k].size > big) big = regions[k].size;
            }
            rn_log("virtual: alloc of %u bytes failed: brk %08x vtop %08x, %d regions (%u MB used; %d free, %u MB, largest %u KB)",
                   sz, brk_ptr, vtop, nregions, used >> 20, nfr, fr >> 20, big >> 10);
            rn_heap_report(c);
        }
        return 0;
    }
    zero_fill(c, vtop - sz, vtop);                          // its part below vtop_lw is already zero
    vtop -= sz;
    if (vtop < vtop_lw) vtop_lw = vtop;
    regions[nregions++] = (Region){vtop, sz, commit, prot, 0};
    commit_set(vtop, vtop + sz, commit);
    heap_peak(c);
    return vtop;
}
static void region_release(Region *r) {
    int idx = (int)(r - regions);
    va_released_cnt++;
    commit_set(r->base, r->base + r->size, 0);
    r->free = 1;
    r->commit = 0;
    for (;;) {
        int merged = 0;
        for (int k = 0; k < nregions; k++) {
            if (k == idx || !regions[k].free) continue;
            if (regions[k].base + regions[k].size == regions[idx].base) {
                regions[idx].base = regions[k].base;
                regions[idx].size += regions[k].size;
            } else if (regions[idx].base + regions[idx].size == regions[k].base) {
                regions[idx].size += regions[k].size;
            } else {
                continue;
            }
            int last = --nregions;
            if (k != last) {
                regions[k] = regions[last];
                if (idx == last) idx = k;
            }
            merged = 1;
            break;
        }
        if (!merged) break;
    }
    for (;;) {
        int popped = 0;
        for (int k = 0; k < nregions; k++) {
            if (regions[k].free && regions[k].base == vtop) {
                vtop += regions[k].size;
                regions[k] = regions[--nregions];
                popped = 1;
                break;
            }
        }
        if (!popped) break;
    }
}
// Guest memory no guest pointer can reach: the gap between the heap's break and the lowest VirtualAlloc region, and released
// regions. VirtualAlloc zeroes a region before handing it out again (virtual_alloc_mem), and a restore zeroes every page a
// save left out (snap_load), so a fresh break extension reads zeroes there as on Windows. Quick Save skips these ranges.
// Fills [lo, hi) page-aligned pairs sorted by lo; returns how many.
static int dead_cmp(const void *a, const void *b) { uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b; return x < y ? -1 : x > y; }
uint32_t *win32_heap(uint32_t *lo) { *lo = heap_base; return &brk_ptr; }        // where the heap's end is kept
int win32_dead_ranges(uint32_t (*out)[2], int max) {
    int n = 0;
    uint32_t brk = (brk_ptr + 0xfffu) & ~0xfffu;
    if (heap_base == HEAP_LO) { if (brk < vtop) out[n][0] = brk, out[n++][1] = vtop; }
    else {
        if (brk < heap_limit) out[n][0] = brk, out[n++][1] = heap_limit;
        if (HEAP_LO < vtop) out[n][0] = HEAP_LO, out[n++][1] = vtop;
    }
    for (int k = 0; k < nregions && n < max; k++)
        if (regions[k].free) out[n][0] = regions[k].base, out[n++][1] = regions[k].base + regions[k].size;
    for (int k = 0; k < nregions && n < max; k++) {         // pages of a live reservation never committed (or decommitted)
        if (regions[k].free) continue;
        uint32_t lo = regions[k].base >> 12, hi = (regions[k].base + regions[k].size) >> 12;
        for (uint32_t q = lo; q < hi && n < max; q++) {
            if (committed(q)) continue;
            uint32_t e = q; while (e < hi && !committed(e)) e++;
            out[n][0] = q << 12; out[n++][1] = e << 12; q = e;
        }
    }
    // [IMAGE_BASE, HEAP_LO) outside the images: free address space on Windows. Nothing can have written it, except in the
    // image hole, whose dead parts the two region loops above have listed.
    if (heap_base == HEAP_LO) {
        uint32_t a = IMAGE_BASE;
        for (;;) {
            uint32_t nb = HEAP_LO, ne = HEAP_LO;            // the lowest image at or above a
            for (uint32_t i = 0; i < rn_image_count; i++) {
                uint32_t b = rn_images[i].base & ~0xfffu, e = (rn_images[i].base + rn_images[i].size + 0xfffu) & ~0xfffu;
                if (e > a && b < nb) nb = b < a ? a : b, ne = e;
            }
            uint32_t e = hole_hi > hole_lo && nb == hole_hi ? hole_lo : nb;
            if (e > a && n < max) out[n][0] = a, out[n++][1] = e;
            if (ne >= HEAP_LO) break;
            a = ne;
        }
    }
    qsort(out, (size_t)n, sizeof *out, dead_cmp);
    return n;
}
// RN_SNAPCENSUS: what a Quick Save's page scan reads, by owner: heap blocks in use, free-block interiors, VirtualAlloc
// regions ever committed or only reserved, and the rest (images). Zero pages are the ones the scan makes resident for
// nothing on macOS. Also the eight regions or blocks holding the most zero pages.
static int pz(Ctx *c, uint32_t a) { const uint64_t *w = (const uint64_t *)(const void *)G(a); for (int i = 0; i < 512; i++) if (w[i]) return 0; return 1; }
void win32_mem_census(Ctx *c) {
    static const char *nm[6] = {"gap", "heap used", "heap free", "region committed", "region reserved", "image"};
    uint32_t np = c->memsz >> 12, tot[6] = {0}, zer[6] = {0}, gz[8][2] = {{0}}, run0 = 0, runn = 0;
    uint8_t *cls = calloc(np, 1);
    if (!cls) return;
    typedef struct { uint32_t base, size, zero; uint8_t k; } Top;
    Top top[8] = {{0}};
    for (uint32_t b = heap_base, sz; b < brk_ptr && (sz = B_SIZE(b) & ~1u); b += sz) {
        uint32_t lo = (b + 0xfffu) >> 12, hi = (b + sz) >> 12;
        for (uint32_t q = lo; q < hi && q < np; q++) cls[q] = (B_SIZE(b) & 1) ? 1 : 2;
    }
    for (int k = 0; k < nregions; k++)
        if (!regions[k].free) for (uint32_t q = regions[k].base >> 12; q < (regions[k].base + regions[k].size) >> 12 && q < np; q++) cls[q] = regions[k].commit ? 3 : 4;
    for (uint32_t i = 0; i < rn_image_count; i++) for (uint32_t q = rn_images[i].base >> 12; q < (rn_images[i].base + rn_images[i].size + 0xfffu) >> 12 && q < np; q++) if (!cls[q]) cls[q] = 5;
    static uint32_t dr[16386][2];
    int nd = win32_dead_ranges(dr, 16386), d = 0;
    for (uint32_t q = 0; q < np; q++) {
        uint32_t a = q << 12;
        while (d < nd && dr[d][1] <= a) d++;
        if (d < nd && a >= dr[d][0]) { q = (dr[d][1] >> 12) - 1; continue; }
        int z = pz(c, a);
        tot[cls[q]]++; if (z) zer[cls[q]]++;
        if (!cls[q] && z) { if (!runn) run0 = a; runn++; }
        if ((cls[q] || !z || q + 1 == np) && runn) {          // close a zero run of the gap class: keep the eight longest
            int m = 0; for (int t = 1; t < 8; t++) if (gz[t][1] < gz[m][1]) m = t;
            if (runn > gz[m][1]) gz[m][0] = run0, gz[m][1] = runn;
            runn = 0;
        }
    }
    // biggest zero holders: live regions and heap blocks of 1 MB or more
    #define TOP_ADD(B, S, K) do { uint32_t z = 0; for (uint32_t a = (B + 0xfffu) & ~0xfffu; a + 4096u <= (B) + (S); a += 4096u) z += pz(c, a); \
        int m = 0; for (int t = 1; t < 8; t++) if (top[t].zero < top[m].zero) m = t; if (z > top[m].zero) top[m] = (Top){B, S, z, K}; } while (0)
    for (int k = 0; k < nregions; k++) if (!regions[k].free && regions[k].size >= (1u << 20)) TOP_ADD(regions[k].base, regions[k].size, (uint8_t)(regions[k].commit ? 3 : 4));
    for (uint32_t b = heap_base, sz; b < brk_ptr && (sz = B_SIZE(b) & ~1u); b += sz) if (sz >= (1u << 20)) TOP_ADD(b, sz, (uint8_t)((B_SIZE(b) & 1) ? 1 : 2));
    #undef TOP_ADD
    for (int t = 0; t < 8; t++) if (gz[t][1]) rn_log("census: gap zero run %08x +%u KB", gz[t][0], gz[t][1] << 2);
    for (int k = 0; k < nd; k++) {                         // data in a dead range: stale above the break or in a free region
        uint32_t nz = 0, first = 0;                         // (zeroed again before reuse), never in the image gaps or uncommitted pages
        for (uint32_t a = dr[k][0]; a < dr[k][1]; a += 4096u) if (!pz(c, a)) { if (!nz) first = a; nz++; }
        Region *r = region_at(dr[k][0]);
        rn_log("census: dead %08x..%08x %6u KB %s: %u non-zero pages from %08x", dr[k][0], dr[k][1], (dr[k][1] - dr[k][0]) >> 10,
               r ? "uncommitted" : dr[k][1] <= HEAP_LO ? "image gap" : "free/brk", nz, first);
    }
    for (int k = 0; k < 6; k++) rn_log("census: %-16s %5u MB scanned, %5u MB zero", nm[k], tot[k] >> 8, zer[k] >> 8);
    rn_log("census: heap %08x..%08x brk %08x vtop %08x memsz %08x, %d regions", heap_base, heap_limit, brk_ptr, vtop, c->memsz, nregions);
    for (int t = 0; t < 8; t++) if (top[t].size) rn_log("census: top %08x +%6u KB %-16s %5u KB zero", top[t].base, top[t].size >> 10, nm[top[t].k], top[t].zero << 2);
    free(cls);
}
void virtual_free(uint32_t base) {
    if (!base) return;
    Region *r = region_at(base);
    if (r && r->base == base) region_release(r);
}

// ---- handles ---------------------------------------------------------------------------------
#define MAX_HANDLES 4096
static Handle handles[MAX_HANDLES];
static uint32_t handles_peak;
static uint32_t handle_born[MAX_HANDLES];      // counts the objects each slot has held. Host only: a wait outlives its handle (host/threads.c), a slot is reused
uint32_t handle_birth(uint32_t h) { uint32_t k = (h - 0x100) / 4; return get_handle(h) ? 1 + __atomic_load_n(&handle_born[k], __ATOMIC_ACQUIRE) : 0; }   // never 0 for a live one: a restored save brings handles, not this count
uint32_t new_handle(int kind) {
    uint32_t live = 0;
    int free_k = -1;
    for (int k = 1; k < MAX_HANDLES; k++) {
        if (handles[k].kind == H_FREE) { if (free_k < 0) free_k = k; }
        else live++;
    }
    if (free_k >= 0) {
        memset(&handles[free_k], 0, sizeof handles[free_k]);
        __atomic_add_fetch(&handle_born[free_k], 1, __ATOMIC_RELEASE);
        handles[free_k].kind = kind;
        if (live + 1 > handles_peak) handles_peak = live + 1;
        return 0x100 + 4 * (uint32_t)free_k;
    }
    static int fails;
    if (fails++ < 5) rn_log("handles: table full (%d), kind %d", MAX_HANDLES, kind);
    return 0;
}
Handle *get_handle(uint32_t h) {
    uint32_t k = (h - 0x100) / 4;
    if (h < 0x100 || (h & 3) || k >= MAX_HANDLES || handles[k].kind == H_FREE || handles[k].closed) return NULL;
    if (handles[k].same) return &handles[(handles[k].same - 0x100) / 4];
    return &handles[k];
}
uint32_t dup_handle(uint32_t h) {
    Handle *o = get_handle(h);
    uint32_t k = (h - 0x100) / 4, obj = handles[k].same ? handles[k].same : h, d = o ? new_handle(o->kind) : 0;
    if (!d) return 0;
    handles[(d - 0x100) / 4].same = obj;
    o->dups++;
    return d;
}

// =================================== kernel32 ==================================================
// The OS profile (rn_winver, tools/recomp/target.py WINVER): the demo's XP SP2 5.1.2600, GOG's Windows 7 SP1 x86 6.1.7601
// (GetVersion 0x1db10106; census/wine-vs-windows.md, lead decision). What NT 6 flips: mafia2 0x181e170 returns
// major <= 5 into [obj+0x880] (0x637fcf), and set it makes 0x634b50 / 0x634c00 return at once (Capstone, row 2); PhysXCore
// 0x10168070 starts nvapi only when major > 5 (REA ev_b102c1ad); Galaxy 0x1115e2c3..d1 (row 4); 0x1842cd0 names 6.1
// "Windows 7" in the benchmark text. The Wine oracle answers 6.2.9200 (Windows 10 to a non-manifested exe): a profile
// difference, not a target.
typedef struct { uint32_t major, minor, build, sp; const char *csd; } WinVer;
static const WinVer *winver(void) {
    static const WinVer xp = {5, 1, 2600, 2, "Service Pack 2"}, w7 = {6, 1, 7601, 1, "Service Pack 1"};
    return rn_winver >= 0x0600 ? &w7 : &xp;
}
static uint32_t GetVersion_(Ctx *c) { (void)c; const WinVer *v = winver(); return v->build << 16 | v->minor << 8 | v->major; }
static uint32_t GetVersionExA_(Ctx *c) {
    uint32_t p = ARG(0), sz = ld(c, p, 4);
    const WinVer *v = winver();
    if (sz != 148 && sz != 156) { set_error(c, 122); return 0; }
    memset(G(p + 4), 0, sz - 4);
    st(c, p + 4, v->major, 4); st(c, p + 8, v->minor, 4); st(c, p + 12, v->build, 4); st(c, p + 16, 2, 4);
    put_str(c, p + 20, v->csd);
    if (sz == 156) { st(c, p + 148, v->sp, 2); st(c, p + 154, 1, 1); }            // wProductType VER_NT_WORKSTATION
    return 1;
}
// VerSetConditionMask(DWORDLONG mask, DWORD type, BYTE cond) -> DWORDLONG in EDX:EAX: cond (3 bits) at 3 * bit index of the
// highest VER_* bit of type (as Windows; Wine ntdll/version.c the same). Galaxy.dll 0x10518cc0 (VersionHelpers-style
// check: major/minor VER_EQUAL, service pack VER_GREATER_EQUAL) builds its mask with it; Wine oracle o3: (0, 2, cond 1) = 8.
static uint32_t VerSetConditionMask_(Ctx *c) {
    uint64_t m = ARG(0) | (uint64_t)ARG(1) << 32;
    uint32_t type = ARG(2), cond = ARG(3) & 7;
    if (cond && type)
        for (int i = 7; i >= 0; i--)
            if (type & 1u << i) { m |= (uint64_t)cond << (3 * i); break; }
    c->r[EDX] = (uint32_t)(m >> 32);
    return (uint32_t)m;
}
// VerifyVersionInfoA(OSVERSIONINFOEXA*, type, DWORDLONG mask) against the version GetVersionExA reports (winver(),
// workstation). Galaxy.dll 0x1115e29a asks major >= 6 (IsWindowsVistaOrGreater): the oracle's TRUE sets the object field
// +0x28 to -1, XP's FALSE to 500 (0x1115e2c3..0x1115e2d1, objdump). Major, minor, SP major, SP minor compare hierarchically: a level is checked only while the levels above
// are equal, and the last checked level decides (Wine RtlVerifyVersionInfo). Failure: FALSE, ERROR_OLD_WIN_VERSION.
static uint32_t ver_ok(uint32_t have, uint32_t want, uint32_t cond) {
    switch (cond) {
    case 1: return have == want; case 2: return have > want; case 3: return have >= want;
    case 4: return have < want; case 5: return have <= want; default: return 0;
    }
}
static uint32_t VerifyVersionInfoA_(Ctx *c) {
    uint32_t p = ARG(0), type = ARG(1);
    uint64_t m = ARG(2) | (uint64_t)ARG(3) << 32;
    if (!type || !m) { set_error(c, 87); return 0; }
#define VCOND(bit) ((uint32_t)(m >> (3 * __builtin_ctz(bit))) & 7)
    const WinVer *v = winver();
    const uint32_t sys[] = {v->major, v->minor, v->sp, 0};                   // major, minor, SP major, SP minor
    static const uint32_t bits[] = {2, 1, 0x20, 0x10}, offs[] = {4, 8, 148, 150}, sizes[] = {4, 4, 2, 2};
    int ok = 1, next = 1, any = 0;
    for (int k = 0; k < 4 && next; k++) {
        if (!(type & bits[k])) continue;
        uint32_t want = ld(c, p + offs[k], (int)sizes[k]), cond = VCOND(bits[k]);
        ok = (int)ver_ok(sys[k], want, cond);
        next = sys[k] == want && cond >= 1 && cond <= 5;
        any = 1;
    }
    if (any && !ok) { set_error(c, 1150); return 0; }
    if ((type & 4) && !ver_ok(v->build, ld(c, p + 12, 4), VCOND(4))) { set_error(c, 1150); return 0; }
    if ((type & 8) && !ver_ok(2, ld(c, p + 16, 4), VCOND(8))) { set_error(c, 1150); return 0; }
    if ((type & 0x80) && !ver_ok(1, ld(c, p + 154, 1), VCOND(0x80))) { set_error(c, 1150); return 0; }
    if (type & 0x40) { rn_halt(c, "VerifyVersionInfoA VER_SUITENAME"); return 0; }
#undef VCOND
    return 1;
}
// FreeLibraryAndExitThread(module, code): the VS2015+ CRT thread end (Galaxy.dll 0x103c7941 after its GetModuleHandleExW
// reference at 0x103c798f; Wine oracle o3 thread 012c). Guest images stay mapped (FreeLibrary_), then ExitThread(code).
static uint32_t FreeLibraryAndExitThread_(Ctx *c) {
    static HostFn exit_thread;
    if (!exit_thread) exit_thread = find_api("kernel32.dll", "ExitThread")->fn;
    st(c, c->r[ESP] + 4, ARG(1), 4);        // ExitThread's dwExitCode slot: the thread never returns to this frame
    return exit_thread(c);
}
static uint32_t GetCommandLineA_(Ctx *c) { (void)c; return STR_ADDR; }
// GetProcessVersion(pid): the subsystem version in the exe's PE header (major << 16 | minor); 0 = this process.
static uint32_t GetProcessVersion_(Ctx *c) {
    if (ARG(0) && ARG(0) != ld(c, c->fs + 0x20, 4)) { set_error(c, 87); return 0; }
    uint32_t opt = IMAGE_BASE + ld(c, IMAGE_BASE + 0x3c, 4) + 24;
    return ld(c, opt + 48, 2) << 16 | ld(c, opt + 50, 2);
}
static uint32_t GetCommandLineW_(Ctx *c) { (void)c; return STR_ADDR + 0x800; }   // UTF-16 copy (win32_init)
static uint32_t GetEnvironmentStrings_(Ctx *c) { (void)c; return STR_ADDR + 0x400; }
static uint32_t FreeEnvironmentStrings_(Ctx *c) { (void)c; return 1; }
static uint32_t GetEnvironmentStringsW_(Ctx *c) {
    uint32_t src = STR_ADDR + 0x400, n = 0;
    while (G(src)[n] || G(src)[n + 1]) n++;
    n += 2;
    uint32_t w = heap_alloc(c, 2 * n);
    for (uint32_t k = 0; k < n; k++) st(c, w + 2 * k, to_wide((uint8_t)G(src)[k]), 2);
    return w;
}
static uint32_t FreeEnvironmentStringsW_(Ctx *c) { heap_free(c, ARG(0)); return 1; }
static uint32_t GetModuleFileNameA_(Ctx *c) {
    uint32_t h = ARG(0), buf = ARG(1), n = ARG(2);
    char path[300];
    int img = h ? image_of(h) : 0;
    if (img < 0 || (h && rn_images[img].base != h)) { rn_halt(c, "GetModuleFileNameA of module %08x", h); return 0; }
    if (img == 0) snprintf(path, sizeof path, "%s", MODULE_PATH);
    else {
        const char *f = strrchr(rn_images[img].file, '/');
        snprintf(path, sizeof path, "%s\\%s", GAME_DIR, f ? f + 1 : rn_images[img].file);
    }
    uint32_t len = (uint32_t)strlen(path);
    if (!n) return 0;
    uint32_t w = len < n ? len : n - 1;
    memcpy(G(buf), path, w); G(buf)[w] = 0;
    return w;
}
static uint32_t GetStartupInfoA_(Ctx *c) {
    uint32_t p = ARG(0);
    memset(G(p), 0, 68);
    st(c, p, 68, 4);
    return 0;
}
static uint32_t GetStdHandle_(Ctx *c) { (void)c; return 0; }   // a GUI process has no standard handles
static uint32_t SetStdHandle_(Ctx *c) { (void)c; return 1; }
static uint32_t GetFileType_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (h && h->kind == H_FILE) return 1;     // FILE_TYPE_DISK
    set_error(c, ERROR_INVALID_HANDLE);
    return 0;
}
static uint32_t SetHandleCount_(Ctx *c) { return ARG(0); }
static uint32_t GetACP_(Ctx *c) { (void)c; return 1252; }
static uint32_t GetOEMCP_(Ctx *c) { (void)c; return 437; }
static uint32_t IsValidCodePage_(Ctx *c) { uint32_t cp = ARG(0); return cp == 1252 || cp == 437 || cp == 20127; }
static uint32_t GetCPInfo_(Ctx *c) {
    uint32_t cp = ARG(0), p = ARG(1);
    if (cp != 0 && cp != 1 && cp != 1252 && cp != 437) { set_error(c, 87); return 0; }
    memset(G(p), 0, 20);
    st(c, p, 1, 4);            // MaxCharSize
    st(c, p + 4, '?', 1);      // DefaultChar
    return 1;
}

// Code page 1252: bytes 0x80..0x9f are not Latin-1.
static const uint16_t cp1252_hi[32] = {
    0x20ac, 0x0081, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021, 0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008d, 0x017d, 0x008f,
    0x0090, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014, 0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x009d, 0x017e, 0x0178};
uint16_t to_wide(uint8_t b) { return b >= 0x80 && b < 0xa0 ? cp1252_hi[b - 0x80] : b; }
static int to_narrow(uint16_t w) {
    if (w < 0x80 || (w >= 0xa0 && w < 0x100)) return w;
    for (int k = 0; k < 32; k++) if (cp1252_hi[k] == w) return 0x80 + k;
    return -1;
}
void narrow_z(Ctx *c, uint32_t w, char *s, size_t cap) {
    size_t k = 0;
    if (w) for (uint16_t ch; k + 1 < cap && (ch = (uint16_t)ld(c, w + 2 * (uint32_t)k, 2)); k++) {
        int b = to_narrow(ch);
        s[k] = b < 0 ? '?' : (char)b;
    }
    s[k] = 0;
}
// One UTF-8 character of s (n bytes left) into *w; its length, or 0 when the bytes are not one of two or three bytes.
static uint32_t utf8_get(const uint8_t *s, uint32_t n, uint32_t *w) {
    if (s[0] < 0x80) { *w = s[0]; return 1; }
    if (s[0] >= 0xc2 && s[0] < 0xe0 && n > 1 && (s[1] & 0xc0) == 0x80) { *w = (s[0] & 31u) << 6 | (s[1] & 63u); return 2; }
    if ((s[0] & 0xf0) == 0xe0 && n > 2 && (s[1] & 0xc0) == 0x80 && (s[2] & 0xc0) == 0x80) {
        *w = (s[0] & 15u) << 12 | (s[1] & 63u) << 6 | (s[2] & 63u);
        return *w >= 0x800 && (*w < 0xd800 || *w > 0xdfff) ? 3 : 0;
    }
    return 0;
}
static uint32_t MultiByteToWideChar_(Ctx *c) {
    uint32_t cp = ARG(0), src = ARG(2), n = ARG(3), dst = ARG(4), dn = ARG(5), out = 0;
    if ((int32_t)n == -1) n = gstrlen(c, src) + 1;
    const uint8_t *s = (const uint8_t *)G(src);
    for (uint32_t k = 0, w, len; k < n; k += len, out++) {
        if (cp != 65001) { w = to_wide(s[k]); len = 1; }
        else if (!(len = utf8_get(s + k, n - k, &w))) { w = 0xfffd; len = 1; }
        if (!dn) continue;
        if (out == dn) { set_error(c, 122); return 0; }
        st(c, dst + 2 * out, w, 2);
    }
    return out;
}
static uint32_t WideCharToMultiByte_(Ctx *c) {
    uint32_t cp = ARG(0), src = ARG(2), n = ARG(3), dst = ARG(4), dn = ARG(5), used = ARG(7), out = 0;
    if ((int32_t)n == -1) { n = 0; while (ld(c, src + 2 * n, 2)) n++; n++; }
    if (used) st(c, used, 0, 4);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t w = ld(c, src + 2 * k, 2), len = 1;
        uint8_t b[3];
        if (cp == 65001) {
            if (w < 0x80) b[0] = (uint8_t)w;
            else if (w < 0x800) { b[0] = 0xc0 | w >> 6; b[1] = 0x80 | (w & 63); len = 2; }
            else { b[0] = 0xe0 | w >> 12; b[1] = 0x80 | (w >> 6 & 63); b[2] = 0x80 | (w & 63); len = 3; }
        } else {
            int v = to_narrow((uint16_t)w);
            if (v < 0) { v = '?'; if (used) st(c, used, 1, 4); }
            b[0] = (uint8_t)v;
        }
        if (dn) {
            if (out + len > dn) { set_error(c, 122); return 0; }
            memcpy(G(dst) + out, b, len);
        }
        out += len;
    }
    return out;
}
// CT_CTYPE1 for UTF-16 code units below 0x100 (Latin-1); others are reported as 0.
static uint16_t ctype1(uint32_t w) {
    uint16_t t = 0;
    if (w >= 0x100) return 0;
    if (w < 0x20 || w == 0x7f || (w >= 0x80 && w < 0xa0)) t |= 0x20;
    if (w == ' ' || w == '\t' || (w >= 0x0a && w <= 0x0d) || w == 0xa0) t |= 0x08;
    if (w == ' ' || w == '\t' || w == 0xa0) t |= 0x40;
    if (w >= '0' && w <= '9') t |= 0x04 | 0x80;
    if ((w >= 'a' && w <= 'f') || (w >= 'A' && w <= 'F')) t |= 0x80;
    if ((w >= 'A' && w <= 'Z') || (w >= 0xc0 && w <= 0xde && w != 0xd7)) t |= 0x01 | 0x100;
    if ((w >= 'a' && w <= 'z') || (w >= 0xdf && w <= 0xff && w != 0xf7) || w == 0xaa || w == 0xb5 || w == 0xba) t |= 0x02 | 0x100;
    if (((w >= 0x21 && w <= 0x2f) || (w >= 0x3a && w <= 0x40) || (w >= 0x5b && w <= 0x60) || (w >= 0x7b && w <= 0x7e) ||
         (w >= 0xa1 && w <= 0xbf && w != 0xaa && w != 0xb5 && w != 0xba) || w == 0xd7 || w == 0xf7)) t |= 0x10;
    return t;
}
static uint32_t GetStringTypeW_(Ctx *c) {
    uint32_t type = ARG(0), src = ARG(1), n = ARG(2), out = ARG(3);
    if (type != 1) { rn_halt(c, "GetStringTypeW type %u", type); return 0; }
    if ((int32_t)n == -1) { n = 0; while (ld(c, src + 2 * n, 2)) n++; n++; }
    for (uint32_t k = 0; k < n; k++) st(c, out + 2 * k, ctype1(ld(c, src + 2 * k, 2)), 2);
    return 1;
}
static uint32_t GetStringTypeA_(Ctx *c) {
    uint32_t type = ARG(1), src = ARG(2), n = ARG(3), out = ARG(4);
    if (type != 1) { rn_halt(c, "GetStringTypeA type %u", type); return 0; }
    if ((int32_t)n == -1) n = gstrlen(c, src) + 1;
    for (uint32_t k = 0; k < n; k++) st(c, out + 2 * k, ctype1(to_wide((uint8_t)G(src)[k])), 2);
    return 1;
}
static uint32_t case_map(uint32_t w, uint32_t flags) {
    if (flags & 0x100) {   // LCMAP_LOWERCASE
        if ((w >= 'A' && w <= 'Z') || (w >= 0xc0 && w <= 0xde && w != 0xd7)) return w + 0x20;
        if (w == 0x160 || w == 0x152 || w == 0x17d) return w + 1;
        if (w == 0x178) return 0xff;
    } else if (flags & 0x200) {
        if ((w >= 'a' && w <= 'z') || (w >= 0xe0 && w <= 0xfe && w != 0xf7)) return w - 0x20;
        if (w == 0x161 || w == 0x153 || w == 0x17e) return w - 1;
        if (w == 0xff) return 0x178;
    }
    return w;
}
static uint32_t LCMapStringW_(Ctx *c) {
    uint32_t flags = ARG(1), src = ARG(2), n = ARG(3), dst = ARG(4), dn = ARG(5);
    if (flags & ~0x300u) { rn_halt(c, "LCMapStringW flags %08x", flags); return 0; }
    if ((int32_t)n == -1) { n = 0; while (ld(c, src + 2 * n, 2)) n++; n++; }
    if (!dn) return n;
    if (dn < n) { set_error(c, 122); return 0; }
    for (uint32_t k = 0; k < n; k++) st(c, dst + 2 * k, case_map(ld(c, src + 2 * k, 2), flags), 2);
    return n;
}
static uint32_t LCMapStringA_(Ctx *c) {
    uint32_t flags = ARG(1), src = ARG(2), n = ARG(3), dst = ARG(4), dn = ARG(5);
    if (flags & ~0x300u) { rn_halt(c, "LCMapStringA flags %08x", flags); return 0; }
    if ((int32_t)n == -1) n = gstrlen(c, src) + 1;
    if (!dn) return n;
    if (dn < n) { set_error(c, 122); return 0; }
    for (uint32_t k = 0; k < n; k++) {
        int b = to_narrow((uint16_t)case_map(to_wide((uint8_t)G(src)[k]), flags));
        G(dst)[k] = (char)(b < 0 ? G(src)[k] : b);
    }
    return n;
}
static int cmp_units(uint32_t a, uint32_t b, uint32_t flags) {
    if (flags & 1) { a = case_map(a, 0x100); b = case_map(b, 0x100); }   // NORM_IGNORECASE
    return a < b ? -1 : a > b;
}
static uint32_t CompareStringA_(Ctx *c) {
    uint32_t flags = ARG(1), s1 = ARG(2), n1 = ARG(3), s2 = ARG(4), n2 = ARG(5);
    if (flags & ~1u) { rn_halt(c, "CompareStringA flags %08x", flags); return 0; }
    if ((int32_t)n1 < 0) n1 = gstrlen(c, s1);
    if ((int32_t)n2 < 0) n2 = gstrlen(c, s2);
    for (uint32_t k = 0; k < n1 && k < n2; k++) {
        int r = cmp_units(to_wide((uint8_t)G(s1)[k]), to_wide((uint8_t)G(s2)[k]), flags);
        if (r) return r < 0 ? 1 : 3;
    }
    return n1 < n2 ? 1 : n1 > n2 ? 3 : 2;
}
static uint32_t CompareStringW_(Ctx *c) {
    uint32_t flags = ARG(1), s1 = ARG(2), n1 = ARG(3), s2 = ARG(4), n2 = ARG(5);
    if (flags & ~1u) { rn_halt(c, "CompareStringW flags %08x", flags); return 0; }
    if ((int32_t)n1 < 0) { n1 = 0; while (ld(c, s1 + 2 * n1, 2)) n1++; }
    if ((int32_t)n2 < 0) { n2 = 0; while (ld(c, s2 + 2 * n2, 2)) n2++; }
    for (uint32_t k = 0; k < n1 && k < n2; k++) {
        int r = cmp_units(ld(c, s1 + 2 * k, 2), ld(c, s2 + 2 * k, 2), flags);
        if (r) return r < 0 ? 1 : 3;
    }
    return n1 < n2 ? 1 : n1 > n2 ? 3 : 2;
}
// lstrcmp(i)A = CompareStringA(LOCALE_USER_DEFAULT, 0 or NORM_IGNORECASE, s1, -1, s2, -1) - 2.
static uint32_t lstrcmp_any(Ctx *c, uint32_t s1, uint32_t s2, uint32_t flags) {
    uint32_t n1 = gstrlen(c, s1), n2 = gstrlen(c, s2);
    for (uint32_t k = 0; k < n1 && k < n2; k++) {
        int r = cmp_units(to_wide((uint8_t)G(s1)[k]), to_wide((uint8_t)G(s2)[k]), flags);
        if (r) return (uint32_t)r;
    }
    return n1 < n2 ? 0xffffffffu : n1 > n2;
}
static uint32_t lstrcmpiA_(Ctx *c) { return lstrcmp_any(c, ARG(0), ARG(1), 1); }
static uint32_t lstrcmpA_(Ctx *c) { return lstrcmp_any(c, ARG(0), ARG(1), 0); }
// Locale 0x0409 (English, United States).
static const char *locale_info(uint32_t type) {
    switch (type & 0xffff) {
    case 0x0001: return "0409";            // LOCALE_ILANGUAGE
    case 0x0003: return "ENU";             // LOCALE_SABBREVLANGNAME
    case 0x0006: return "United States";   // LOCALE_SCOUNTRY
    case 0x0007: return "USA";             // LOCALE_SABBREVCTRYNAME
    case 0x1001: return "English";         // LOCALE_SENGLANGUAGE
    case 0x1002: return "United States";   // LOCALE_SENGCOUNTRY
    case 0x0005: return "1";               // LOCALE_ICOUNTRY
    case 0x000b: return "437";             // LOCALE_IDEFAULTCODEPAGE
    case 0x1004: return "1252";            // LOCALE_IDEFAULTANSICODEPAGE
    case 0x000e: return ".";               // LOCALE_SDECIMAL
    case 0x000f: return ",";               // LOCALE_STHOUSAND
    case 0x0014: return "$";               // LOCALE_SCURRENCY
    case 0x0016: return ".";               // LOCALE_SMONDECIMALSEP
    case 0x0017: return ",";               // LOCALE_SMONTHOUSANDSEP
    case 0x001d: return "/";               // LOCALE_SDATE
    case 0x001e: return ":";               // LOCALE_STIME
    case 0x001f: return "M/d/yyyy";        // LOCALE_SSHORTDATE
    // The rest of the en-US NLS data a CRT locale/time init reads (UCRT __acrt_locale_initialize_*: Galaxy.dll).
    case 0x0002: return "English (United States)";      // LOCALE_SLANGUAGE
    case 0x0004: return "English";         // LOCALE_SNATIVELANGNAME
    case 0x0008: return "United States";   // LOCALE_SNATIVECTRYNAME
    case 0x0009: return "0409";            // LOCALE_IDEFAULTLANGUAGE
    case 0x000a: return "1";               // LOCALE_IDEFAULTCOUNTRY
    case 0x000c: return ",";               // LOCALE_SLIST
    case 0x000d: return "1";               // LOCALE_IMEASURE (U.S.)
    case 0x0010: return "3;0";             // LOCALE_SGROUPING
    case 0x0011: return "2";               // LOCALE_IDIGITS
    case 0x0012: return "1";               // LOCALE_ILZERO
    case 0x0013: return "0123456789";      // LOCALE_SNATIVEDIGITS
    case 0x0015: return "USD";             // LOCALE_SINTLSYMBOL
    case 0x0018: return "3;0";             // LOCALE_SMONGROUPING
    case 0x0019: return "2";               // LOCALE_ICURRDIGITS
    case 0x001a: return "2";               // LOCALE_IINTLCURRDIGITS
    case 0x001b: return "0";               // LOCALE_ICURRENCY
    case 0x001c: return "0";               // LOCALE_INEGCURR
    case 0x0020: return "dddd, MMMM dd, yyyy";          // LOCALE_SLONGDATE
    case 0x0021: return "0";               // LOCALE_IDATE (M/D/Y)
    case 0x0022: return "0";               // LOCALE_ILDATE
    case 0x0023: return "0";               // LOCALE_ITIME (12-hour)
    case 0x0024: return "1";               // LOCALE_ICENTURY
    case 0x0025: return "0";               // LOCALE_ITLZERO
    case 0x0026: return "0";               // LOCALE_IDAYLZERO
    case 0x0027: return "0";               // LOCALE_IMONLZERO
    case 0x0028: return "AM";              // LOCALE_S1159
    case 0x0029: return "PM";              // LOCALE_S2359
    case 0x0050: return "";                // LOCALE_SPOSITIVESIGN
    case 0x0051: return "-";               // LOCALE_SNEGATIVESIGN
    case 0x0052: return "3";               // LOCALE_IPOSSIGNPOSN
    case 0x0053: return "0";               // LOCALE_INEGSIGNPOSN
    case 0x0054: return "1";               // LOCALE_IPOSSYMPRECEDES
    case 0x0055: return "0";               // LOCALE_IPOSSEPBYSPACE
    case 0x0056: return "1";               // LOCALE_INEGSYMPRECEDES
    case 0x0057: return "0";               // LOCALE_INEGSEPBYSPACE
    case 0x0059: return "en";              // LOCALE_SISO639LANGNAME
    case 0x005a: return "US";              // LOCALE_SISO3166CTRYNAME
    case 0x1003: return "h:mm:ss tt";      // LOCALE_STIMEFORMAT
    case 0x1005: return "0";               // LOCALE_ITIMEMARKPOSN
    case 0x1007: return "1";               // LOCALE_ICALENDARTYPE (Gregorian)
    case 0x1009: return "10000";           // LOCALE_IDEFAULTMACCODEPAGE
    case 0x100b: return "0";               // LOCALE_IOPTIONALCALENDAR
    case 0x100c: return "6";               // LOCALE_IFIRSTDAYOFWEEK (Sunday)
    case 0x100d: return "0";               // LOCALE_IFIRSTWEEKOFYEAR
    case 0x1012: return "037";             // LOCALE_IDEFAULTEBCDICCODEPAGE
    }
    static const char *const days[] = {"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
    static const char *const months[] = {"January", "February", "March", "April", "May", "June", "July", "August",
                                         "September", "October", "November", "December"};
    static char abbr[4];
    uint32_t t = type & 0xffff;
    if (t >= 0x2a && t <= 0x30) return days[t - 0x2a];                                   // LOCALE_SDAYNAME1..7
    if (t >= 0x31 && t <= 0x37) { memcpy(abbr, days[t - 0x31], 3); return abbr; }        // LOCALE_SABBREVDAYNAME1..7
    if (t >= 0x38 && t <= 0x43) return months[t - 0x38];                                 // LOCALE_SMONTHNAME1..12
    if (t >= 0x44 && t <= 0x4f) { memcpy(abbr, months[t - 0x44], 3); return abbr; }      // LOCALE_SABBREVMONTHNAME1..12
    return NULL;
}
// LOCALE_RETURN_NUMBER (0x20000000): the value as a DWORD, cchData counted in characters (2 for W, 4 for A).
static int locale_number(Ctx *c, uint32_t type, uint32_t buf, uint32_t n, uint32_t chars, uint32_t *ret) {
    if (!(type & 0x20000000u)) return 0;
    const char *s = locale_info(type);
    if (!s) { rn_halt(c, "GetLocaleInfo type %08x", type); *ret = 0; return 1; }
    if (!n) { *ret = chars; return 1; }
    if (n < chars) { set_error(c, 122); *ret = 0; return 1; }
    st(c, buf, (uint32_t)strtoul(s, NULL, 10), 4);
    *ret = chars;
    return 1;
}
// LOCALE_ILANGUAGE of LOCALE_USER_DEFAULT, asked once by the game (0x1872050): its table 0x44d760 gives a new player miles or
// kilometres by country. The rest of the program's locale questions come from the C runtime and stay English (US).
// Spanish is Mexico: the table has no entry for Spain (its number 40 is past the end) and would give miles.
static const char *user_language(void) {
    static const char *const by[][2] = {{"de", "0407"}, {"fr", "040c"}, {"it", "0410"}, {"spa", "080a"}, {"pl", "0415"}, {"cz", "0405"}, {"ru", "0419"}};
    const char *l = getenv("RN_LANG");
    for (size_t k = 0; l && k < sizeof by / sizeof *by; k++) if (!strcmp(l, by[k][0])) return by[k][1];
    return "0409";
}
static uint32_t GetLocaleInfoA_(Ctx *c) {
    uint32_t type = ARG(1), buf = ARG(2), n = ARG(3), r;
    if (locale_number(c, type, buf, n, 4, &r)) return r;
    const char *s = type == 1 && ARG(0) == 0x400u ? user_language() : locale_info(type);
    if (!s) { rn_halt(c, "GetLocaleInfoA type %08x", type); return 0; }
    uint32_t len = (uint32_t)strlen(s) + 1;
    if (!n) return len;
    if (n < len) { set_error(c, 122); return 0; }
    memcpy(G(buf), s, len);
    return len;
}
static uint32_t GetLocaleInfoW_(Ctx *c) {
    uint32_t type = ARG(1), buf = ARG(2), n = ARG(3), r;
    if (locale_number(c, type, buf, n, 2, &r)) return r;
    const char *s = locale_info(type);
    if (!s) { rn_halt(c, "GetLocaleInfoW type %08x", type); return 0; }
    uint32_t len = (uint32_t)strlen(s) + 1;
    if (!n) return len;
    if (n < len) { set_error(c, 122); return 0; }
    for (uint32_t k = 0; k < len; k++) st(c, buf + 2 * k, (uint8_t)s[k], 2);
    return len;
}
static uint32_t GetUserDefaultLCID_(Ctx *c) { (void)c; return 0x0409; }
static uint32_t IsValidLocale_(Ctx *c) { return ARG(0) == 0x0409; }

static int nbig;
static uint32_t big_min(void) { static int v = -1; if (v < 0) v = getenv("RN_BIGALLOC") ? atoi(getenv("RN_BIGALLOC")) : 0; return (uint32_t)v; }
static uint32_t HeapCreate_(Ctx *c) { (void)c; return new_handle(H_HEAP); }
static uint32_t HeapDestroy_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (h && h->kind == H_HEAP) h->kind = H_FREE;       // the handle slot; HeapAlloc does not tell heaps apart
    return 1;
}
static uint32_t HeapAlloc_(Ctx *c) {
    uint32_t flags = ARG(1), n = ARG(2);
    uint32_t p = heap_alloc(c, n ? n : 1);
    // RN_BIGALLOC=<bytes>: log the first 4096 allocations and frees of at least that size, with the guest stack (debug).
    if (big_min() && n >= big_min() && nbig++ < 4096) { rn_log("bigalloc %u -> %08x", n, p); rn_backtrace(c); }
    if (!p) { if (flags & 4) rn_halt(c, "HeapAlloc(%u) out of memory", n); return 0; }
    if (flags & 8) zero_fill(c, p, p + n);
    return p;
}
static uint32_t HeapFree_(Ctx *c) {
    if (ARG(2) && big_min() && heap_size(c, ARG(2)) >= big_min() && nbig++ < 4096) { rn_log("bigfree %08x", ARG(2)); rn_backtrace(c); }
    if (ARG(2)) heap_free(c, ARG(2));
    return 1;
}
static uint32_t HeapSize_(Ctx *c) { return heap_size(c, ARG(2)); }
static uint32_t HeapReAlloc_(Ctx *c) {
    uint32_t flags = ARG(1), p = ARG(2), n = ARG(3);
    if (!p) return 0;
    uint32_t old = heap_size(c, p);
    if (n <= old) return p;
    if (flags & 0x10) return 0;              // HEAP_REALLOC_IN_PLACE_ONLY
    uint32_t q = heap_alloc(c, n);
    if (!q) return 0;
    memmove(G(q), G(p), old);
    if (flags & 8) zero_fill(c, q + old, q + n);
    heap_free(c, p);
    return q;
}
// Atoms: one table for GlobalAddAtom, RegisterWindowMessage and RegisterClipboardFormat (string atoms 0xc000..0xffff,
// names compared without case). "#123" and integers below 0xc000 are integer atoms and are not stored.
#define MAX_ATOMS 2048
static char atoms[MAX_ATOMS][256];
static int atom_refs[MAX_ATOMS];
static uint32_t atom_add(Ctx *c, uint32_t p, int ref) {
    if (p < 0x10000) return p;
    const char *s = G(p);
    if (s[0] == '#') return (uint32_t)atoi(s + 1);
    for (int k = 0; k < MAX_ATOMS; k++) if (atom_refs[k] && !strcasecmp(atoms[k], s)) { atom_refs[k] += ref; return 0xc000u + k; }
    if (!ref) return 0;
    for (int k = 0; k < MAX_ATOMS; k++)
        if (!atom_refs[k]) { snprintf(atoms[k], sizeof atoms[k], "%s", s); atom_refs[k] = 1; return 0xc000u + k; }
    rn_halt(c, "atom table full"); return 0;
}
static uint32_t GlobalAddAtomA_(Ctx *c) { return atom_add(c, ARG(0), 1); }
static uint32_t GlobalFindAtomA_(Ctx *c) { return atom_add(c, ARG(0), 0); }
static uint32_t GlobalDeleteAtom_(Ctx *c) {
    uint32_t a = ARG(0) - 0xc000u;
    if (a < MAX_ATOMS && atom_refs[a] && !--atom_refs[a]) atoms[a][0] = 0;
    return 0;
}
static uint32_t GlobalGetAtomNameA_(Ctx *c) {
    uint32_t a = ARG(0), buf = ARG(1), n = ARG(2);
    char tmp[256];
    if (a < 0xc000u) snprintf(tmp, sizeof tmp, "#%u", a);
    else if (a - 0xc000u < MAX_ATOMS && atom_refs[a - 0xc000u]) snprintf(tmp, sizeof tmp, "%s", atoms[a - 0xc000u]);
    else return 0;
    if (!n) return 0;
    uint32_t len = (uint32_t)strlen(tmp) < n - 1 ? (uint32_t)strlen(tmp) : n - 1;
    memcpy(G(buf), tmp, len); G(buf)[len] = 0;
    return len;
}

// Global*/Local* memory: every block is fixed, so a handle is its own pointer (GMEM_MOVEABLE included:
// Lock returns the same address, Unlock and Flags report no lock count). GMEM_ZEROINIT = 0x40.
static uint32_t mem_alloc(Ctx *c, uint32_t flags, uint32_t n) {
    uint32_t p = heap_alloc(c, n ? n : 1);
    if (!p) { set_error(c, ERROR_NOT_ENOUGH_MEMORY); return 0; }
    if (flags & 0x40) zero_fill(c, p, p + n);
    return p;
}
static uint32_t mem_realloc(Ctx *c, uint32_t p, uint32_t n, uint32_t flags) {
    if (!p) return mem_alloc(c, flags, n);
    uint32_t old = heap_size(c, p);
    if (n <= old) return p;
    uint32_t q = heap_alloc(c, n);
    if (!q) { set_error(c, ERROR_NOT_ENOUGH_MEMORY); return 0; }
    memmove(G(q), G(p), old);
    if (flags & 0x40) zero_fill(c, q + old, q + n);
    heap_free(c, p);
    return q;
}
static uint32_t GlobalAlloc_(Ctx *c) { return mem_alloc(c, ARG(0), ARG(1)); }
static uint32_t GlobalReAlloc_(Ctx *c) { return mem_realloc(c, ARG(0), ARG(1), ARG(2)); }
static uint32_t GlobalFree_(Ctx *c) { if (ARG(0)) heap_free(c, ARG(0)); return 0; }
static uint32_t GlobalSize_(Ctx *c) { return ARG(0) ? heap_size(c, ARG(0)) : 0; }
static uint32_t GlobalLock_(Ctx *c) { return ARG(0); }
static uint32_t GlobalUnlock_(Ctx *c) { (void)c; set_error(c, 0); return 0; }     // not locked any more
static uint32_t GlobalHandle_(Ctx *c) { return ARG(0); }
static uint32_t GlobalFlags_(Ctx *c) { (void)c; return 0; }
// GlobalMemoryStatus(MEMORYSTATUS*): 512 MB of RAM, the guest's user address space (host.h GUEST_MEM); nothing is swapped.
// The NT 6 profile is one 2 GB machine (GlobalMemoryStatusEx): mafia2.exe is not large-address-aware (characteristics
// 0x103, pefile), so Windows caps what does not fit a DWORD; the exe's 0x1843070 discards it (row 13). The demo keeps its
// proven 512 MB XP answer.
static uint32_t mem_avail(void) { return heap_base == HEAP_LO ? vtop - brk_ptr : heap_limit - brk_ptr + vtop - HEAP_LO; }
static void mem_ex(Ctx *c, uint64_t v[6]) {
    uint64_t m[6] = {2048ull << 20, 1536ull << 20, 4096ull << 20, 3072ull << 20, c->memsz - LOW, mem_avail()};
    memcpy(v, m, sizeof m);
}
static uint32_t GlobalMemoryStatus_(Ctx *c) {
    uint32_t p = ARG(0);
    uint32_t available = mem_avail();
    uint32_t v[8] = {32, 50, 512u << 20, 256u << 20, 1024u << 20, 768u << 20, c->memsz - LOW, available};
    if (rn_winver >= 0x0600) {
        uint64_t e[6];
        mem_ex(c, e);
        v[1] = 25;
        for (int k = 0; k < 6; k++) v[2 + k] = e[k] > 0xffffffffu ? 0xffffffffu : (uint32_t)e[k];
    }
    for (int k = 0; k < 8; k++) st(c, p + 4 * k, v[k], 4);
    return 0;
}

static uint32_t VirtualAlloc_(Ctx *c) {
    uint32_t addr = ARG(0), size = ARG(1), type = ARG(2), prot = ARG(3);
    if (!size) { set_error(c, 87); return 0; }
    if (addr) {
        Region *r = region_at(addr);
        if (r && (type & 0x1000) && size <= r->size - (addr - r->base)) {   // commit inside a reservation
            r->commit = 1;
            commit_set(addr & ~0xfffu, addr + size, 1);
            return addr & ~0xfffu;
        }
        rn_log("VirtualAlloc(%08x, %u, %x) -> 487: %s %08x+%u", addr, size, type, r ? "past reservation" : "no reservation",
               r ? r->base : 0, r ? r->size : 0);
        set_error(c, 487);
        return 0;
    }
    uint32_t sz = (size + 0xffffu) & ~0xffffu;
    uint32_t base = virtual_alloc_mem(c, sz, (type & 0x1000) != 0, prot);
    if (sz >= (8u << 20) && getenv("RN_SNAPCENSUS")) rn_log("census: VirtualAlloc %u KB type %x -> %08x, guest caller %08x", sz >> 10, type, base, ld(c, c->r[ESP], 4));
    if (!base) { set_error(c, ERROR_NOT_ENOUGH_MEMORY); return 0; }
    return base;
}
uint32_t virtual_reserve(Ctx *c, uint32_t size) {
    if (!size) return 0;
    uint32_t sz = (size + 0xffffu) & ~0xffffu;
    return virtual_alloc_mem(c, sz, 1, 4);
}
static uint32_t VirtualFree_(Ctx *c) {
    uint32_t addr = ARG(0), size = ARG(1), type = ARG(2);
    Region *r = region_at(addr);
    if (!r) { set_error(c, 487); return 0; }
    if (type & 0x8000) {                                    // MEM_RELEASE: the whole reservation, from its base
        if (size || addr != r->base) { set_error(c, 87); return 0; }
        region_release(r);
    } else if (type & 0x4000) {
        // MEM_DECOMMIT: Windows gives zero pages at the next commit; the game's pool relies on it (mafia2 0x155eef0
        // decommits, 0x155eed0 commits again). The pages are unreadable until then, so zeroing them now is the same.
        if (!size && addr != r->base) { set_error(c, 87); return 0; }
        uint32_t lo = addr & ~0xfffu, hi = size ? (addr + size + 0xfffu) & ~0xfffu : r->base + r->size;
        if (hi < lo || hi > r->base + r->size) { set_error(c, 87); return 0; }
        for (uint32_t a = lo; a < hi; a += 4096u) if (committed(a >> 12)) memset(G(a), 0, 4096);   // the others are zero
        commit_set(lo, hi, 0);
        if (!size) r->commit = 0;
    } else { set_error(c, 87); return 0; }
    return 1;
}
static uint32_t VirtualQuery_(Ctx *c) {
    uint32_t addr = ARG(0), p = ARG(1), n = ARG(2);
    if (n < 28) return 0;
    Region *r = region_at(addr);
    uint32_t base = addr & ~0xfffu, abase = base, size = 0x1000, state = 0x1000, prot = 4, type = 0x20000;
    if (r) { abase = r->base; size = r->base + r->size - base; prot = r->protect; }
    else if (addr >= IMAGE_BASE && addr < HEAP_LO && !(addr >= heap_base && addr < heap_limit)) {
        abase = IMAGE_BASE; type = 0x1000000; prot = 0x20;
    }
    else if (addr >= STACK_LO && addr < STACK_HI) { abase = STACK_LO; size = STACK_HI - base; }
    st(c, p, base, 4); st(c, p + 4, abase, 4); st(c, p + 8, prot, 4); st(c, p + 12, size, 4);
    st(c, p + 16, state, 4); st(c, p + 20, prot, 4); st(c, p + 24, type, 4);
    return 28;
}
static uint32_t VirtualProtect_(Ctx *c) { if (ARG(3)) st(c, ARG(3), 4, 4); return 1; }

// TLS_MINIMUM_AVAILABLE = 64 indexes: PEB.TlsBitmapBits is two dwords (+0x44, +0x48), the slots are TEB+0xe10.
static uint32_t TlsAlloc_(Ctx *c) {
    for (int k = 0; k < 64; k++) {
        uint32_t word = PEB_ADDR + 0x44 + 4 * (k / 32), bits = ld(c, word, 4), bit = 1u << (k & 31);
        if (!(bits & bit)) { st(c, word, bits | bit, 4); st(c, c->fs + 0xe10 + 4 * k, 0, 4); return k; }
    }
    rn_log("TlsAlloc: all 64 indexes are in use");
    set_error(c, 259);
    return 0xffffffffu;
}
static uint32_t TlsFree_(Ctx *c) {
    uint32_t k = ARG(0), word = PEB_ADDR + 0x44 + 4 * (k / 32);
    if (k >= 64) { set_error(c, 87); return 0; }
    st(c, word, ld(c, word, 4) & ~(1u << (k & 31)), 4);
    return 1;
}
static uint32_t TlsGetValue_(Ctx *c) { uint32_t k = ARG(0); set_error(c, 0); return k < 64 ? ld(c, c->fs + 0xe10 + 4 * k, 4) : 0; }
static uint32_t TlsSetValue_(Ctx *c) { uint32_t k = ARG(0); if (k >= 64) return 0; st(c, c->fs + 0xe10 + 4 * k, ARG(1), 4); return 1; }

// One thread runs at a time, so a critical section only counts recursion.
static uint32_t InterlockedExchange_(Ctx *c) { uint32_t p = ARG(0), old = ld(c, p, 4); st(c, p, ARG(1), 4); return old; }
// Guest threads run one at a time under the GIL, so these need no host atomics.
static uint32_t InterlockedIncrement_(Ctx *c) { uint32_t v = ld(c, ARG(0), 4) + 1; st(c, ARG(0), v, 4); return v; }
static uint32_t InterlockedDecrement_(Ctx *c) { uint32_t v = ld(c, ARG(0), 4) - 1; st(c, ARG(0), v, 4); return v; }
// MulDiv(a, b, c): a*b/c with a 64-bit intermediate, rounded half away from zero; -1 when c is 0.
static uint32_t MulDiv_(Ctx *c) {
    int64_t a = (int32_t)ARG(0), b = (int32_t)ARG(1), d = (int32_t)ARG(2);
    if (!d) return 0xffffffffu;
    int64_t p = a * b, q = (p < 0) != (d < 0) ? (p - d / 2) / d : (p + d / 2) / d;
    return q > INT32_MAX || q < INT32_MIN ? 0xffffffffu : (uint32_t)(int32_t)q;
}
// lstr*: the C string functions on guest memory. Code page 1252 has no DBCS lead bytes.
static uint32_t lstrlenA_(Ctx *c) { return ARG(0) ? gstrlen(c, ARG(0)) : 0; }
static uint32_t lstrlenW_(Ctx *c) { uint32_t p = ARG(0), n = 0; if (p) while (ld(c, p + 2 * n, 2)) n++; return n; }
static uint32_t lstrcpyA_(Ctx *c) { memmove(G(ARG(0)), G(ARG(1)), gstrlen(c, ARG(1)) + 1); return ARG(0); }
static uint32_t lstrcpyW_(Ctx *c) {
    uint32_t d = ARG(0), s = ARG(1), n = 0;
    do st(c, d + 2 * n, ld(c, s + 2 * n, 2), 2); while (ld(c, s + 2 * n++, 2));
    return d;
}
static uint32_t lstrcpynA_(Ctx *c) {
    uint32_t d = ARG(0), s = ARG(1), n = ARG(2);
    if (!n) return d;
    uint32_t len = gstrlen(c, s);
    if (len > n - 1) len = n - 1;
    memmove(G(d), G(s), len); G(d)[len] = 0;
    return d;
}
static uint32_t lstrcatA_(Ctx *c) { uint32_t d = ARG(0); memmove(G(d + gstrlen(c, d)), G(ARG(1)), gstrlen(c, ARG(1)) + 1); return d; }
static uint32_t IsDBCSLeadByte_(Ctx *c) { (void)c; return 0; }
static uint32_t CharNextA_(Ctx *c) { return ARG(0) + (G(ARG(0))[0] != 0); }
static uint32_t GetThreadLocale_(Ctx *c) { (void)c; return 0x0409; }   // = GetUserDefaultLCID

static uint32_t GetCurrentProcess_(Ctx *c) { (void)c; return 0xffffffffu; }
static uint32_t GetCurrentThread_(Ctx *c) { (void)c; return 0xfffffffeu; }
static uint32_t GetCurrentProcessId_(Ctx *c) { return ld(c, c->fs + 0x20, 4); }
static uint32_t GetLastError_(Ctx *c) { return ld(c, c->fs + 0x34, 4); }
static uint32_t SetLastError_(Ctx *c) { set_error(c, ARG(0)); return 0; }
static uint32_t exc_filter, error_mode;     // file scope: the snapshot keeps them (host/snap.c)
static uint32_t SetUnhandledExceptionFilter_(Ctx *c) {
    uint32_t prev = exc_filter;
    uint32_t old = prev;
    exc_filter = ARG(0);
    (void)c;
    return old;
}
static uint32_t SetErrorMode_(Ctx *c) { uint32_t old = error_mode; error_mode = ARG(0); (void)c; return old; }
static int bad_range(Ctx *c, uint32_t p, uint32_t n) { return p < LOW || p > c->memsz || n > c->memsz - p; }
static uint32_t IsBadReadPtr_(Ctx *c) { return ARG(1) && bad_range(c, ARG(0), ARG(1)); }
static uint32_t IsBadCodePtr_(Ctx *c) { uint32_t p = ARG(0); return !(p >= HOST_BASE || (p >= IMAGE_BASE && p < c->memsz)); }
static uint32_t GetSystemInfo_(Ctx *c) {
    uint32_t p = ARG(0);
    memset(G(p), 0, 36);
    st(c, p + 4, 4096, 4); st(c, p + 8, LOW, 4); st(c, p + 12, c->memsz - LOW - 1, 4);
    st(c, p + 16, rn_cpu_mask(), 4); st(c, p + 20, rn_cpu_count(), 4); st(c, p + 24, 586, 4); st(c, p + 28, 0x10000, 4);
    st(c, p + 32, rn_sse2 ? 15 : 6, 2); st(c, p + 34, rn_sse2 ? 0x0209 : 0x0101, 2);   // host/cpu.c leaf 1: family, model/stepping
    return 0;
}
// Same CPU as rn_cpuid: PF_COMPARE_EXCHANGE_DOUBLE 2, PF_RDTSC 8; with rn_sse2 (GOG's Pentium 4 HT) also PF_MMX 3, PF_XMMI 6,
// PF_PAE_ENABLED 9, PF_XMMI64 10, as its cpuid leaf 1 says; no NX (12) or SSE3 (13). Only 0 and 10 are asked before the
// first Present (census/wine-vs-windows.md row 7): 3 and 9 are for coherence. The demo keeps its proven answers.
static uint32_t IsProcessorFeaturePresent_(Ctx *c) {
    uint32_t f = ARG(0);
    return f == 2 || f == 8 || ((f == 3 || f == 6 || f == 9 || f == 10) && rn_sse2);
}
// A tight loop at one return address can consume the entire 20 ms ticket.
// Hand off early only with a queued peer. Preserve every real QPC timestamp.
// rn_par: a guest spin-wait polling the clock at one return address (e.g. the frame limiter's QPC loop) is
// parked briefly instead of burning a core; the timestamp returned is read after the park, so time never jumps.
static uint64_t guest_clock(Ctx *c) {
    static __thread uint32_t last, streak, clk_batch, loop_ra, loop_streak;
    static __thread uint64_t loop_us;
    if (__builtin_expect(++clk_batch >= 256, 0)) {
        __c11_atomic_fetch_add((_Atomic uint32_t *)&rn_telem.clock_calls, clk_batch, __ATOMIC_RELAXED);
        clk_batch = 0;
    }
    uint32_t ra = ld(c, c->r[ESP], 4);
    if (!rn_par && !rn_gil_off && !rn_vclock()) {
        if (ra != last) { last = ra; streak = 0; }
        if (++streak == 1024) { streak = 0; gil_poll_yield(); }
    }
    uint64_t now = now_us();
    if (rn_par && !rn_hl_held && !rn_gil_off && !rn_vclock() && !rn_ffwd_on()) {
        // Distinguish real spin-waits from normal calls routed through shared QPC wrappers in mafia2.exe
        // (each passes &local_8 at [esp+4], colliding distinct callers at equal stack depth):
        //   0x00f38d80 (ret 0x00f38d8d) / 0x00f38b00 (ret 0x00f38b0d): sub esp,8; push eax; call [QPC]        -> [esp+16]
        //   0x00f38ad0 (ret 0x00f38ae1) / 0x00f38cd0 (ret 0x00f38ce1): sub esp,8; push esi; push eax; call    -> [esp+20]
        //   0x0132bdf0 (ret 0x0132bdf7):                               push ecx; call [QPC]; ret              -> [esp+8]
        //   0x0132be00 (ret 0x0132be11):                               sub esp,16; push esi; push eax; call   -> [esp+28]
        //   0x00773eea (ret 0x00773efa):                               push ebp; mov ebp,esp; sub esp,16; ... -> [esp+28]
        uint32_t ra2;
        if (ra == 0x00f38d8du || ra == 0x00f38b0du) ra2 = ld(c, c->r[ESP] + 16, 4);
        else if (ra == 0x00f38ae1u || ra == 0x00f38ce1u) ra2 = ld(c, c->r[ESP] + 20, 4);
        else if (ra == 0x0132bdf7u) ra2 = ld(c, c->r[ESP] + 8, 4);
        else if (ra == 0x0132be11u || ra == 0x00773efau) ra2 = ld(c, c->r[ESP] + 28, 4);
        else ra2 = ld(c, c->r[ESP] + 4, 4);
        uint32_t key = ra ^ (ra2 * 2654435761u);
        if (key == loop_ra && now >= loop_us && now - loop_us < 15) {
            if (++loop_streak >= 128) {
                loop_streak = 0;
                win32_clock_sync();
                host_nap(100);
                win32_clock_sync();
                now = now_us();
            }
        } else {
            loop_ra = key;
            loop_streak = 0;
        }
        loop_us = now;
    }
    return now;
}
static uint32_t GetTickCount_(Ctx *c) { (void)c; return (uint32_t)(guest_clock(c) / 1000); }
static uint32_t GetTickCount64_(Ctx *c) { uint64_t ms = guest_clock(c) / 1000; c->r[EDX] = (uint32_t)(ms >> 32); return (uint32_t)ms; }
// Interlocked singly linked lists (x86 SLIST_HEADER: Next, Depth:16, Sequence:16). Atomic under the GIL. The Galaxy.dll
// CRT (VS2015+) makes its type_info list one at startup.
static uint32_t InitializeSListHead_(Ctx *c) { st(c, ARG(0), 0, 4); st(c, ARG(0) + 4, 0, 4); return 0; }
static uint32_t InterlockedPushEntrySList_(Ctx *c) {
    uint32_t h = ARG(0), e = ARG(1), old = ld(c, h, 4);
    st(c, e, old, 4); st(c, h, e, 4);
    st(c, h + 4, (ld(c, h + 4, 2) + 1) & 0xffff, 2); st(c, h + 6, (ld(c, h + 6, 2) + 1) & 0xffff, 2);
    return old;
}
static uint32_t InterlockedFlushSList_(Ctx *c) { uint32_t h = ARG(0), old = ld(c, h, 4); st(c, h, 0, 4); st(c, h + 4, 0, 2); return old; }
static void reg_flush_due(uint64_t now);
// The frame governor 0x5a0e70 takes dt from one clock read (returns to 0x5a0e80 through the wrapper 0xf38d80). On a PC a
// blocking Present wakes it on the display's own beat; here it wakes 3 ms early or late (worker scheduling), so evenly shown
// pictures hold uneven steps of motion. Only this read snaps to the display's beat: phase-locked, a late frame counts its
// whole refreshes, and real time is followed (never more than 1.25 periods apart). RN_FRAMECLOCK=0 turns it off.
extern uint32_t gpu_display_us(void);
static uint64_t frame_clock(uint64_t now) {
    static int on = -1; static double v, P = 1e6 / 60; static uint32_t n_f; static double s_in, s_out, l_now, l_v;
    if (on < 0) { const char *e = getenv("RN_FRAMECLOCK"); on = !(e && *e == '0'); }
    double t = (double)now, d = t - v;
    if (!on) return now;
    uint32_t D = gpu_display_us(); if (!D) return now;                                         // no screen beat known: the clock as it is
    static uint32_t D0; if (D != D0) { D0 = D; P = D; v = 0; }
    if (v == 0 || d > 6 * P || d < -1.25 * P) { v = l_v = l_now = t; return now; }         // start, load, pause: real time
    double n = floor(d / P + 0.5); if (n < 1) n = 1;
    double p = v + n * P, e = t - p;
    if (e < -1.25 * P) p = v + 1000 > t ? v + 1000 : t; else { p += 0.03 * e; if (n == 1 && fabs(e) < 0.3 * P) { P += 0.0005 * e; if (P < .99 * D) P = .99 * D; if (P > 1.01 * D) P = 1.01 * D; } }
    v = p;
    double a = t - l_now - P * n, b = v - l_v - P * n; s_in += a * a; s_out += b * b; l_now = t; l_v = v;
    if (++n_f % 600 == 0) { rn_log("FRAMECLOCK: dt sd %.2f ms in, %.2f ms out, phase %.2f ms, period %.3f ms", sqrt(s_in / 600) / 1e3, sqrt(s_out / 600) / 1e3, e / 1e3, P / 1e3); s_in = s_out = 0; }
    return (uint64_t)v;
}
static uint32_t QueryPerformanceCounter_(Ctx *c) {
    uint64_t now = guest_clock(c);
    if (__builtin_expect(ld(c, c->r[ESP], 4) == 0x00f38d8du && ld(c, c->r[ESP] + 16, 4) == 0x005a0e80u, 0) && !rn_vclock() && !rn_ffwd_on()) { st64(c, ARG(0), frame_clock(now)); return 1; }
    st64(c, ARG(0), now);
    reg_flush_due(now);
    return 1;
}
static uint32_t QueryPerformanceFrequency_(Ctx *c) { st64(c, ARG(0), 1000000); return 1; }
// The PC's clock runs on UTC: time zone "Greenwich Standard Time" (bias 0, no daylight saving),
// so local time = system time. GetTimeZoneInformation then answers TIME_ZONE_ID_UNKNOWN.
static uint32_t GetTimeZoneInformation_(Ctx *c) {
    uint32_t p = ARG(0);
    memset(G(p), 0, 172);
    const char *name = "Greenwich Standard Time";
    for (int k = 0; name[k]; k++) { st(c, p + 4 + 2 * k, (uint8_t)name[k], 2); st(c, p + 88 + 2 * k, (uint8_t)name[k], 2); }
    return 0;
}
static uint64_t now_ft(void);
static uint32_t GetSystemTimeAsFileTime_(Ctx *c) { st64(c, ARG(0), now_ft()); return 0; }
// FILETIME (100 ns since 1601-01-01) <-> SYSTEMTIME {year, month, weekday, day, hour, minute, second, ms} (WORDs).
// Local time = UTC on this PC (GetTimeZoneInformation).
static void ft_to_st(Ctx *c, uint64_t ft, uint32_t p) {
    uint64_t ms = ft / 10000, days = ms / 86400000, rem = ms % 86400000;
    int64_t z = (int64_t)days - 134774 + 719468;                 // days since 0000-03-01 (civil_from_days)
    int64_t era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153, d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    int64_t y = yoe + era * 400 + (m <= 2);
    uint32_t v[8] = {(uint32_t)y, (uint32_t)m, (uint32_t)((days + 1) % 7), (uint32_t)d, (uint32_t)(rem / 3600000),
                     (uint32_t)(rem / 60000 % 60), (uint32_t)(rem / 1000 % 60), (uint32_t)(rem % 1000)};
    for (int k = 0; k < 8; k++) st(c, p + 2 * k, v[k], 2);
}
static int st_to_ft(Ctx *c, uint32_t p, uint64_t *ft) {
    int64_t y = ld(c, p, 2), m = ld(c, p + 2, 2), d = ld(c, p + 6, 2);
    uint64_t h = ld(c, p + 8, 2), mi = ld(c, p + 10, 2), s = ld(c, p + 12, 2), ms = ld(c, p + 14, 2);
    if (y < 1601 || m < 1 || m > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || s > 59 || ms > 999) return 0;
    y -= m <= 2;                                                 // days_from_civil
    int64_t era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468 + 134774;
    *ft = (((uint64_t)days * 86400 + h * 3600 + mi * 60 + s) * 1000 + ms) * 10000;
    return 1;
}
static uint64_t now_ft(void) {     // wall time on the guest's clock: a fast-forward moves it too (bonus 0 when off)
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 10000000ull + (uint64_t)ts.tv_nsec / 100 + 116444736000000000ull + bonus_us() * 10;
}
static uint32_t FileTimeToLocalFileTime_(Ctx *c) { st64(c, ARG(1), ld64(c, ARG(0))); return 1; }
static uint32_t LocalFileTimeToFileTime_(Ctx *c) { st64(c, ARG(1), ld64(c, ARG(0))); return 1; }
static uint32_t FileTimeToSystemTime_(Ctx *c) {
    uint64_t ft = ld64(c, ARG(0));
    if (ft >> 63) { set_error(c, 87); return 0; }
    ft_to_st(c, ft, ARG(1));
    return 1;
}
static uint32_t SystemTimeToFileTime_(Ctx *c) {
    uint64_t ft;
    if (!st_to_ft(c, ARG(0), &ft)) { set_error(c, 87); return 0; }
    st64(c, ARG(1), ft);
    return 1;
}
// SystemTimeToTzSpecificLocalTime(tz, utc, local): tz NULL = this PC's zone (UTC). TIME_ZONE_INFORMATION holds Bias (minutes,
// UTC = local + Bias) at 0 and the StandardDate / DaylightDate SYSTEMTIMEs at 68 / 152; a zone with daylight saving halts.
static uint32_t SystemTimeToTzSpecificLocalTime_(Ctx *c) {
    uint32_t tz = ARG(0), utc = ARG(1), local = ARG(2);
    if (!utc || !local) { set_error(c, 87); return 0; }
    if (!tz) { memmove(G(local), G(utc), 16); return 1; }
    if (ld(c, tz + 70, 2) || ld(c, tz + 154, 2)) { rn_halt(c, "SystemTimeToTzSpecificLocalTime with daylight saving"); return 0; }
    uint64_t ft;
    if (!st_to_ft(c, utc, &ft)) { set_error(c, 87); return 0; }
    int64_t t = (int64_t)ft - (int64_t)(int32_t)ld(c, tz, 4) * 600000000;
    if (t < 0) { set_error(c, 87); return 0; }
    ft_to_st(c, (uint64_t)t, local);
    return 1;
}
static uint32_t GetSystemTime_(Ctx *c) { ft_to_st(c, now_ft(), ARG(0)); return 0; }
static uint32_t GetLocalTime_(Ctx *c) { ft_to_st(c, now_ft(), ARG(0)); return 0; }
static uint32_t ExitProcess_(Ctx *c) { rn_halt(c, "ExitProcess(%u)", ARG(0)); return 0; }
static uint32_t FatalAppExitA_(Ctx *c) { rn_halt(c, "FatalAppExitA: %s", ARG(1) ? G(ARG(1)) : ""); return 0; }
static uint32_t OutputDebugStringA_(Ctx *c) { rn_log("debug: %s", G(ARG(0))); return 0; }
static uint32_t OutputDebugStringW_(Ctx *c) {
    char s[1024];
    narrow_z(c, ARG(0), s, sizeof s);
    rn_log("debug: %s", s);
    return 0;
}

// The system DLLs of this PC (and the ones the game ships that the host implements): fake module handles 0x70000000 +
// 0x10000 * index, so GetModuleHandle/LoadLibrary/GetProcAddress find the host layer's exports by DLL name.
static const char *const known_dlls[] = {"kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "winmm.dll", "d3d8.dll",
    "dinput8.dll", "dsound.dll", "ddraw.dll", "shell32.dll", "shfolder.dll", "ntdll.dll", "dinput.dll", "shlwapi.dll",
    "wsock32.dll", "ole32.dll", "oleaut32.dll", "version.dll", "comctl32.dll", "imm32.dll", "winspool.drv", "comdlg32.dll",
    "d3d9.dll", "userenv.dll", "wtsapi32.dll", "msacm32.dll", "xinput1_3.dll", "d3dx9_42.dll", "steam_api.dll",
    "binkw32.dll", "iphlpapi.dll", "ws2_32.dll", "bcrypt.dll", "crypt32.dll", "mswsock.dll", "secur32.dll",   // Galaxy.dll
    "kernelbase.dll",   // Windows 7 and later (Wine oracle o5: 0x7bbf0000, apart from kernel32 0x7bea0000)
    "physxdevice.dll", "nvapi.dll", "nvcuda.dll"};   // Opt-in HW PhysX diagnostic shims (RN_PHYSX_GPU_DIAG=1)
#define NKNOWN (sizeof known_dlls / sizeof known_dlls[0])
static uint32_t module_handle(const char *name) {
    char n[64];
    const char *b = name;
    for (const char *p = name; *p; p++) if (*p == '\\' || *p == '/') b = p + 1;
    snprintf(n, sizeof n, "%s", b);
    // API sets: the CRTs of Galaxy.dll (+0x3a6fcf, +0x3e2938) and common.dll (+0x11a62, +0x1947d) load
    // api-ms-win-core-{synch-l1-2-0, fibers-l1-1-1, localization-l1-2-1, sysinfo-l1-2-1} and appmodel-runtime-l1-1-1 with
    // LOAD_LIBRARY_SEARCH_SYSTEM32 (oracle o5), all Windows 8+ schema versions: Windows 7 has none of them, so the CRTs
    // use kernel32, their next module (the oracle, as Windows 10, maps them to kernelbase).
    if (!strncasecmp(n, "api-ms-win-", 11)) return 0;
    if (rn_winver < 0x0601 && !strcasecmp(n, "kernelbase.dll")) return 0;         // Windows 7 and later
    if (!strchr(n, '.')) strncat(n, ".dll", sizeof n - strlen(n) - 1);
    if (!getenv("RN_PHYSX_GPU_DIAG") && !(getenv("RN_PHYSX_GPU") && !strcmp(getenv("RN_PHYSX_GPU"), "1")) &&
        (!strcasecmp(n, "physxdevice.dll") || !strcasecmp(n, "nvapi.dll") || !strcasecmp(n, "nvcuda.dll")))
        return 0;
    for (uint32_t k = 0; k < NKNOWN; k++) if (!strcasecmp(n, known_dlls[k])) return 0x70000000u + 0x10000u * k;
    return 0;
}
static const char *module_name(uint32_t h) {
    uint32_t k = (h - 0x70000000u) / 0x10000u;
    return h >= 0x70000000u && k < NKNOWN && !(h & 0xffff) ? known_dlls[k] : NULL;
}
// A probe the game repeats (d3d8 driver init asks for DebugSetMute and d3d8d.dll ~700 times per level load) is logged once:
// on the web every log line is a synchronous write proxied to the page's thread (_fd_write, 0.26 s of a 03 load).
static int first_time(const char *a, const char *b) {
    static uint32_t seen[512];
    uint32_t h = 2166136261u;
    for (const char *s = a; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    for (const char *s = b; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    h |= 1;
    for (uint32_t i = h & 511, n = 0; n < 512; i = (i + 1) & 511, n++) {
        if (seen[i] == h) return 0;
        if (!seen[i]) { seen[i] = h; return 1; }
    }
    return 1;
}
static int image_loaded_as(const char *name);
static uint32_t GetModuleHandleA_(Ctx *c);
// GetModuleHandleExA(flags, name or address, &module). FROM_ADDRESS (4): the guest image holding the address; an address in
// no image (host code included: the host layer has no PE image) fails with ERROR_MOD_NOT_FOUND, as Windows does.
static uint32_t GetModuleHandleExA_(Ctx *c) {
    uint32_t flags = ARG(0), a = ARG(1), out = ARG(2), h = 0;
    if (!out) { set_error(c, 87); return 0; }
    if (flags & 4) {
        int img = image_of(a);
        h = img >= 0 ? rn_images[img].base : 0;
        static int said;
        if (!said++) rn_log("GetModuleHandleExA(%#x, %08x) -> %08x", flags, a, h);
    } else {
        uint32_t args1 = ARG(1);
        h = !args1 ? IMAGE_BASE : 0;
        if (args1) {
            int img = image_loaded_as(G(args1));
            if (img >= 0 && (!rn_images[img].plugin || image_loaded(img))) h = rn_images[img].base;
            else h = module_handle(G(args1));
        }
    }
    st(c, out, h, 4);
    if (!h) { set_error(c, 126); return 0; }
    return 1;
}
static uint32_t GetModuleHandleA_(Ctx *c) {
    uint32_t p = ARG(0);
    if (!p) return IMAGE_BASE;
    int img = image_loaded_as(G(p));
    if (img >= 0 && (!rn_images[img].plugin || image_loaded(img))) return rn_images[img].base;
    uint32_t h = module_handle(G(p));
    if (!h) { if (first_time("gmh", G(p))) rn_log("GetModuleHandleA(%s) -> not loaded", G(p)); set_error(c, 126); }
    return h;
}
// LoadLibraryA as Windows resolves it: a module already loaded under that base name, a system DLL of the host layer, else
// the file (the path given; a bare name in the exe's directory, then the current one). A file is the lifted image with the
// same PE identity (TimeDateStamp, SizeOfImage, CheckSum), whatever its name: the PhysX installer ships NxCooking.dll as
// v2.8.3\PhysXCooking.dll. A DLL on disk with no lifted image halts with its path.
static int pe_identity_file(const char *path, uint32_t id[3]) {
    int f = gf_open(path);
    if (f < 0) return 0;
    uint8_t h[4096] = {0};
    int64_t n = gf_read(f, 0, h, sizeof h);
    gf_close(f);
    uint32_t pe;
    memcpy(&pe, h + 0x3c, 4);
    if (n < 0x40 || h[0] != 'M' || h[1] != 'Z' || pe > sizeof h - 0x60 || memcmp(h + pe, "PE\0\0", 4)) return -1;
    memcpy(&id[0], h + pe + 8, 4); memcpy(&id[1], h + pe + 24 + 56, 4); memcpy(&id[2], h + pe + 24 + 64, 4);
    return 1;
}
static int image_by_identity(Ctx *c, const uint32_t id[3]) {
    for (uint32_t k = 0; k < rn_image_count; k++) {
        uint32_t b = rn_images[k].base, pe = ld(c, b + 0x3c, 4);
        if (ld(c, b + pe + 8, 4) == id[0] && ld(c, b + pe + 24 + 56, 4) == id[1] && ld(c, b + pe + 24 + 64, 4) == id[2]) return (int)k;
    }
    return -1;
}
static char loaded_as[64][64];          // base name each image was loaded under
static const char *base_name(const char *p) {
    const char *b = p;
    for (; *p; p++) if (*p == '\\' || *p == '/') b = p + 1;
    return b;
}
static int image_loaded_as(const char *name) {
    char n[64];
    snprintf(n, sizeof n, "%s", base_name(name));
    if (!strchr(n, '.')) strncat(n, ".dll", sizeof n - strlen(n) - 1);
    for (uint32_t k = 0; k < rn_image_count && k < 64; k++) if (loaded_as[k][0] && !strcasecmp(loaded_as[k], n)) return (int)k;
    int img = image_by_name(n);                                   // images mapped at start are loaded under their own name
    return img >= 0 && !rn_images[img].plugin ? img : -1;
}
static uint32_t LoadLibraryA_(Ctx *c) {
    const char *name = G(ARG(0));
    int img = image_loaded_as(name);
    if (img >= 0) return image_load(c, img) ? rn_images[img].base : 0;
    uint32_t h = module_handle(name);
    if (h) return h;
    char cand[2][600], cwd[512];
    int nc = 0;
    if (strpbrk(name, "\\/:")) snprintf(cand[nc++], sizeof cand[0], "%s", name);
    else {
        gf_get_cwd(cwd, sizeof cwd);
        snprintf(cand[nc++], sizeof cand[0], "%s\\%s", GAME_DIR, name);
        snprintf(cand[nc++], sizeof cand[0], "%s\\%s", cwd, name);
    }
    for (int k = 0; k < nc; k++) {
        uint32_t id[3];
        int r = pe_identity_file(cand[k], id);
        if (!r) continue;
        if (r < 0 || (img = image_by_identity(c, id)) < 0) { rn_halt(c, "LoadLibraryA(%s): %s has no lifted image", name, cand[k]); return 0; }
        snprintf(loaded_as[img], sizeof loaded_as[img], "%s", base_name(cand[k]));
        if (strcasecmp(loaded_as[img], rn_images[img].name)) rn_log("LoadLibraryA(%s) -> lifted %s", name, rn_images[img].name);
        return image_load(c, img) ? rn_images[img].base : 0;
    }
    rn_log("LoadLibraryA(%s) -> not found", name);
    set_error(c, 126);                                            // ERROR_MOD_NOT_FOUND
    return 0;
}
// GetComputerNameA(buffer, size*): the NetBIOS name; *size is in/out (characters without the terminator).
static uint32_t GetComputerNameA_(Ctx *c) {
    static const char name[] = "PLAYER";
    uint32_t buf = ARG(0), np = ARG(1), n = ld(c, np, 4);
    if (n < sizeof name) { st(c, np, sizeof name, 4); set_error(c, 111); return 0; }   // ERROR_BUFFER_OVERFLOW
    memcpy(G(buf), name, sizeof name);
    st(c, np, sizeof name - 1, 4);
    return 1;
}
static uint32_t FreeLibrary_(Ctx *c) { (void)c; return 1; }          // guest images stay mapped
static uint32_t DisableThreadLibraryCalls_(Ctx *c) { image_disable_thread_calls(ARG(0)); return 1; }
// %SystemRoot%: XP setup spells it C:\WINDOWS, Windows 7 C:\Windows.
static const char *sys_root(void) { return rn_winver >= 0x0600 ? "C:\\Windows" : "C:\\WINDOWS"; }
static uint32_t put_dir(Ctx *c, const char *dir) {
    uint32_t buf = ARG(0), n = ARG(1), len = (uint32_t)strlen(dir);
    if (n <= len) return len + 1;
    memcpy(G(buf), dir, len + 1);
    return len;
}
static uint32_t GetSystemDirectoryA_(Ctx *c) { char d[32]; snprintf(d, sizeof d, "%s\\system32", sys_root()); return put_dir(c, d); }
static uint32_t GetProcAddress_(Ctx *c) {
    uint32_t h = ARG(0), p = ARG(1);
    int img = image_of(h);
    if (img >= 0 && rn_images[img].base == h) {
        char ord[16];
        const char *name = p < 0x10000 ? (snprintf(ord, sizeof ord, "#%u", p), ord) : G(p);
        uint32_t va = image_proc(img, name);
        // RN_GPALOG=1: every lookup into a guest image; the runtime half of the export pruning in frontend.py (mobile_rea.md 2A).
        static int log = -1;
        if (log < 0) log = getenv("RN_GPALOG") != NULL;
        if (log) rn_log("gpa: %s!%s -> %08x", rn_images[img].name, name, va);
        if (!va) set_error(c, 127);
        return va;
    }
    const char *dll = module_name(h);
    if (!dll) { rn_halt(c, "GetProcAddress on module %08x", h); return 0; }
    if (!strcasecmp(dll, "kernelbase.dll")) dll = "kernel32.dll";             // one implementation of both
    if (p < 0x10000) { rn_log("GetProcAddress(%s, #%u) -> NULL (not in the layer)", dll, p); set_error(c, 127); return 0; }
    if (find_api(dll, G(p)) && !nt6_hidden(G(p))) return host_addr_of(dll, G(p));
    if (nt6_declared(G(p))) return host_addr_of(dll, G(p));       // a real export the host lacks: calling it halts (call_host)
    // MSVC 7.1 CRT (msvcr71 _mtinit) probes the fiber-local-storage API and falls back to TLS when it is missing, as on
    // Windows XP (ref/rv4102 docs/bring-up.md). NULL here is the XP answer, not a stub.
    if (!strncmp(G(p), "Fls", 3)) { rn_log("GetProcAddress(%s, %s) -> NULL (XP: no FLS)", dll, G(p)); set_error(c, 127); return 0; }
    // Any other API the layer lacks: NULL and ERROR_PROC_NOT_FOUND, as Windows answers for a missing export. The callers
    // in MP2's images test the pointer (mfc71 0x12c09de3 stores NotifyWinEvent and checks it before use).
    if (first_time(dll, G(p))) rn_log("GetProcAddress(%s, %s) -> NULL (not in the layer)", dll, G(p));
    set_error(c, 127);
    return 0;
}

// ---- resources: the PE resource directory of a mapped image ------------------------------------
// A level entry is {name or id, offset}: bit 31 of the name = a counted UTF-16 string, bit 31 of the
// offset = a subdirectory. An id argument below 0x10000 is MAKEINTRESOURCE; "#123" is the same id.
static uint32_t res_module(Ctx *c, uint32_t h) {
    if (!h) return IMAGE_BASE;
    int img = image_of(h);
    return img >= 0 && rn_images[img].base == h ? h : 0;
}
static int res_match(Ctx *c, uint32_t root, uint32_t e, uint32_t want, int wide) {
    uint32_t name = ld(c, e, 4);
    if (want < 0x10000) return !(name >> 31) && (name & 0xffff) == want;
    char w[256]; uint32_t n = 0;
    if (wide) { for (uint16_t ch; (ch = (uint16_t)ld(c, want + 2 * n, 2)) && n < 255; n++) w[n] = (char)ch; }
    else { for (; G(want)[n] && n < 255; n++) w[n] = G(want)[n]; }
    w[n] = 0;
    if (w[0] == '#') return !(name >> 31) && (name & 0xffff) == (uint32_t)atoi(w + 1);
    if (!(name >> 31)) return 0;
    uint32_t str = root + (name & 0x7fffffff), len = ld(c, str, 2);
    if (len != n) return 0;
    for (uint32_t k = 0; k < len; k++) if (toupper((uint8_t)w[k]) != toupper(ld(c, str + 2 + 2 * k, 2))) return 0;
    return 1;
}
// One directory level: the entry whose name matches (want == ~0u: the first one, used for the language).
static uint32_t res_find(Ctx *c, uint32_t root, uint32_t dir, uint32_t want, int wide) {
    uint32_t n = ld(c, dir + 12, 2) + ld(c, dir + 14, 2);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t e = dir + 16 + 8 * k;
        if (want == ~0u || res_match(c, root, e, want, wide)) return ld(c, e + 4, 4);
    }
    return ~0u;
}
// HRSRC = guest address of the IMAGE_RESOURCE_DATA_ENTRY {rva, size, codepage, 0}.
uint32_t find_resource(Ctx *c, uint32_t h, uint32_t name, uint32_t type, int wide) {
    uint32_t base = res_module(c, h);
    if (!base) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    uint32_t opt = base + ld(c, base + 0x3c, 4) + 24, rva = ld(c, opt + 96 + 8 * 2, 4);
    if (!rva) { set_error(c, 1812); return 0; }                       // ERROR_RESOURCE_DATA_NOT_FOUND
    uint32_t root = base + rva, o;
    if ((o = res_find(c, root, root, type, wide)) == ~0u || !(o >> 31)) { set_error(c, 1813); return 0; }
    if ((o = res_find(c, root, root + (o & 0x7fffffff), name, wide)) == ~0u || !(o >> 31)) { set_error(c, 1814); return 0; }
    if ((o = res_find(c, root, root + (o & 0x7fffffff), ~0u, 0)) == ~0u || (o >> 31)) { set_error(c, 1815); return 0; }
    return root + o;
}
static uint32_t FindResourceA_(Ctx *c) { return find_resource(c, ARG(0), ARG(1), ARG(2), 0); }
static uint32_t FindResourceW_(Ctx *c) { return find_resource(c, ARG(0), ARG(1), ARG(2), 1); }
// FindResourceExA(module, type, name, language): type comes before name, unlike FindResourceA; like it, the first language.
static uint32_t FindResourceExA_(Ctx *c) { return find_resource(c, ARG(0), ARG(2), ARG(1), 0); }
// EnumResourceLanguagesA(module, type, name, callback, lparam): callback(module, type, name, language, lparam) per
// language entry until it returns FALSE. A module with no such resource (or a system DLL the layer stands in for):
// FALSE and ERROR_RESOURCE_TYPE_NOT_FOUND / NAME_NOT_FOUND, as Windows answers.
static uint32_t EnumResourceLanguagesA_(Ctx *c) {
    uint32_t h = ARG(0), type = ARG(1), name = ARG(2), fn = ARG(3), lp = ARG(4);
    uint32_t base = res_module(c, h);
    if (!base) { set_error(c, 1813); return 0; }
    uint32_t opt = base + ld(c, base + 0x3c, 4) + 24, rva = ld(c, opt + 96 + 8 * 2, 4);
    if (!rva) { set_error(c, 1812); return 0; }
    uint32_t root = base + rva, o;
    if ((o = res_find(c, root, root, type, 0)) == ~0u || !(o >> 31)) { set_error(c, 1813); return 0; }
    if ((o = res_find(c, root, root + (o & 0x7fffffff), name, 0)) == ~0u || !(o >> 31)) { set_error(c, 1814); return 0; }
    uint32_t dir = root + (o & 0x7fffffff), n = ld(c, dir + 12, 2) + ld(c, dir + 14, 2);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t args[5] = {h ? h : IMAGE_BASE, type, name, ld(c, dir + 16 + 8 * k, 4) & 0xffff, lp};
        if (!call_guest(c, fn, 5, args) || c->halt) break;
    }
    return 1;
}
static uint32_t LoadResource_(Ctx *c) {
    uint32_t base = res_module(c, ARG(0)), r = ARG(1);
    return base && r ? base + ld(c, r, 4) : 0;
}
static uint32_t LockResource_(Ctx *c) { return ARG(0); }
static uint32_t SizeofResource_(Ctx *c) { return ARG(1) ? ld(c, ARG(1) + 4, 4) : 0; }
static uint32_t FreeResource_(Ctx *c) { (void)c; return 0; }
// LoadAcceleratorsA(module, name): HACCEL = the guest address of the RT_ACCELERATOR table (user32 TranslateAcceleratorA).
static uint32_t LoadAcceleratorsA_(Ctx *c) {
    uint32_t r = find_resource(c, ARG(0), ARG(1), 9, 0);
    return r ? res_module(c, ARG(0)) + ld(c, r, 4) : 0;
}
// LoadStringA(module, id, buffer, size): string id lives in RT_STRING block id/16+1, entry id%16
// (counted UTF-16 strings). Returns the characters copied, without the terminator.
static uint32_t LoadStringA_(Ctx *c) {
    uint32_t h = ARG(0), id = ARG(1), buf = ARG(2), n = ARG(3);
    uint32_t r = find_resource(c, h, id / 16 + 1, 6, 0);
    if (!r || !n) { if (n) G(buf)[0] = 0; return 0; }
    uint32_t p = res_module(c, h) + ld(c, r, 4);
    for (uint32_t k = 0; k < id % 16; k++) p += 2 + 2 * ld(c, p, 2);
    uint32_t len = ld(c, p, 2);
    if (len > n - 1) len = n - 1;
    for (uint32_t k = 0; k < len; k++) { uint16_t ch = (uint16_t)ld(c, p + 2 + 2 * k, 2); G(buf)[k] = ch < 0x100 ? (char)ch : '?'; }
    G(buf)[len] = 0;
    return len;
}

// ---- files -------------------------------------------------------------------------------------
// CreateFile{A,W}(name, access, share, security, disposition, flags, template).
static uint32_t create_file(Ctx *c, const char *name) {
    uint32_t access = ARG(1), disp = ARG(4);
    int id, existed = 0;
    if ((access & 0x50000006u) || disp == 1 || disp == 2 || disp == 5 || (disp == 4 && gf_stat(name) != -2 && gf_stat(name) != 0)) {   // write/all access or create/truncate
        id = gf_create(name, (int)disp, &existed);
        static const uint32_t err[] = {0, ERROR_FILE_NOT_FOUND, 0, 5, 80, 5, ERROR_PATH_NOT_FOUND};
        if (id == -2) { rn_halt(c, "CreateFileA outside the game and save folders: %s", name); return INVALID_HANDLE; }
        if (id < 0) { set_error(c, err[-id]); return INVALID_HANDLE; }
        uint32_t h = new_handle(H_FILE);
        if (!h) { gf_close(id); set_error(c, 8); return INVALID_HANDLE; }
        get_handle(h)->gf = id;
        snprintf(get_handle(h)->path, sizeof get_handle(h)->path, "%s", name);
        if (rn_trace() || getenv("RN_FILELOG")) rn_log("open for writing %s (disp %u) -> %x", name, disp, h);
        set_error(c, existed && (disp == 2 || disp == 4) ? ERROR_ALREADY_EXISTS : 0);
        return h;
    }
    id = gf_open(name);
    if (getenv("RN_FILELOG")) rn_log("open %s -> %s", name, id >= 0 ? "ok" : id == -3 ? "directory" : id == -2 ? "outside" : "missing");
    if (id == -2) { rn_halt(c, "CreateFileA outside the game folder: %s", name); return INVALID_HANDLE; }
    if (id < 0) {
        if (rn_trace()) rn_log("file missing: %s", name);
        set_error(c, id == -3 ? 5 : ERROR_FILE_NOT_FOUND);   // a directory: ERROR_ACCESS_DENIED
        return INVALID_HANDLE;
    }
    uint32_t h = new_handle(H_FILE);
    if (!h) { gf_close(id); set_error(c, 8); return INVALID_HANDLE; }
    get_handle(h)->gf = id;
    snprintf(get_handle(h)->path, sizeof get_handle(h)->path, "%s", name);
    if (rn_trace()) rn_log("open %s -> %x", name, h);
    set_error(c, 0);
    return h;
}
static uint32_t CreateFileA_(Ctx *c) { return create_file(c, G(ARG(0))); }
static uint32_t ReadFile_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2), got = ARG(3);
    if (!h || h->kind != H_FILE) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    if (ARG(4)) { rn_halt(c, "ReadFile with OVERLAPPED"); return 0; }
    if (bad_range(c, buf, n)) { rn_halt(c, "ReadFile buffer %08x+%u", buf, n); return 0; }
    int64_t r = gf_read(h->gf, h->pos, (uint8_t *)G(buf), n);
    static int ft = -1;                     // RN_FILETRACE=1: every read, with its thread, handle and position
    if (ft < 0) ft = getenv("RN_FILETRACE") != NULL;
    if (ft) rn_log("read t%x h%x @%u n%u -> %d %s", ld(c, c->fs + 0x24, 4), ARG(0), h->pos, n, (int)r, h->path);
    if (r < 0) { rn_halt(c, "ReadFile I/O error on %s", h->path); return 0; }
    h->pos += (uint32_t)r;
    if (got) st(c, got, (uint32_t)r, 4);
    return 1;
}
static uint32_t WriteFile_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2), put = ARG(3);
    if (!h || h->kind != H_FILE) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    if (ARG(4)) { rn_halt(c, "WriteFile with OVERLAPPED"); return 0; }
    if (!gf_is_save(h->gf)) { set_error(c, 5); return 0; }        // opened for reading only
    if (bad_range(c, buf, n)) { rn_halt(c, "WriteFile buffer %08x+%u", buf, n); return 0; }
    if (gf_write(h->gf, h->pos, (const uint8_t *)G(buf), n) < 0) { set_error(c, 5); return 0; }
    h->pos += n;
    if (put) st(c, put, n, 4);
    return 1;
}
static uint32_t SetEndOfFile_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (!h || h->kind != H_FILE) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    if (gf_truncate(h->gf, h->pos)) { set_error(c, 5); return 0; }
    return 1;
}
static uint32_t FlushFileBuffers_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (!h || h->kind != H_FILE) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    if (gf_flush(h->gf)) { rn_halt(c, "FlushFileBuffers: cannot write %s", h->path); return 0; }
    return 1;
}
static uint32_t CreateDirectoryA_(Ctx *c) {
    const char *name = G(ARG(0));
    int r = gf_mkdir(name);
    if (r == -2) { rn_log("CreateDirectoryA outside the save folder, refused: %s", name); set_error(c, 5); return 0; }   // screenshots, CombinationMaps
    if (r) { set_error(c, r == 1 ? ERROR_ALREADY_EXISTS : ERROR_PATH_NOT_FOUND); return 0; }
    if (rn_trace()) rn_log("mkdir %s", name);
    return 1;
}
extern int gf_copy(const char *src, const char *dst, int fail_if_exists, int move);   // host/files.c
static uint32_t copy_move(Ctx *c, int fail_if_exists, int move) {
    int r = gf_copy(G(ARG(0)), G(ARG(1)), fail_if_exists, move);
    if (r) set_error(c, r == -1 ? ERROR_FILE_NOT_FOUND : r == -3 ? 80 : 5);
    return !r;
}
static uint32_t CopyFileA_(Ctx *c) { return copy_move(c, ARG(2) != 0, 0); }
static uint32_t MoveFileA_(Ctx *c) { return copy_move(c, 1, 1); }
static uint32_t MoveFileExA_(Ctx *c) { return copy_move(c, !(ARG(2) & 1u), 1); }   // MOVEFILE_REPLACE_EXISTING = 1
static uint32_t DeleteFileA_(Ctx *c) {
    const char *name = G(ARG(0));
    int r = gf_delete(name);
    if (r == -2) { set_error(c, 5); return 0; }                     // the game folder is read-only
    if (r) { set_error(c, ERROR_FILE_NOT_FOUND); return 0; }
    return 1;
}
static uint32_t RemoveDirectoryA_(Ctx *c) {
    const char *name = G(ARG(0));
    int r = gf_rmdir(name);
    if (r == -2) { set_error(c, 5); return 0; }
    if (r == -3) { set_error(c, 145); return 0; }                   // ERROR_DIR_NOT_EMPTY
    if (r) { set_error(c, ERROR_PATH_NOT_FOUND); return 0; }
    return 1;
}
// The host's file layer keeps no timestamps: every file of this PC was created, read and written at one time,
// 2010-08-24 (the game's release). Three FILETIMEs (creation, last access, last write) at p, as the file structures hold them.
#define FILE_TIME 0x01cb43a080000000ull
static void put_times(Ctx *c, uint32_t p) { for (int k = 0; k < 3; k++) st64(c, p + 8 * k, FILE_TIME); }
// FindFirstFileA(pattern, WIN32_FIND_DATAA*): 320 bytes; attributes, 3 FILETIMEs, size hi/lo, 2 reserved,
// cFileName[260] at 44, cAlternateFileName[14] at 304.
static uint32_t FindFirstFileA_(Ctx *c) {
    const char *pat = G(ARG(0));
    uint32_t fd = ARG(1);
    char name[260];
    int dir = 0;
    uint64_t size = 0;
    int r = gf_find(pat, 0, name, sizeof name, &dir, &size);
    if (r == -2) { rn_halt(c, "FindFirstFileA outside the game and save folders: %s", pat); return INVALID_HANDLE; }
    if (rn_trace()) rn_log("find %s -> %s", pat, r ? "none" : name);
    if (r) { set_error(c, ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
    memset(G(fd), 0, 320);
    st(c, fd, dir ? 0x10 : 0x20, 4);                                 // FILE_ATTRIBUTE_DIRECTORY / ARCHIVE
    put_times(c, fd + 4);
    st(c, fd + 32, (uint32_t)size, 4);
    memcpy(G(fd + 44), name, strlen(name) + 1);
    uint32_t h = new_handle(H_FIND);
    if (!h) { set_error(c, 8); return INVALID_HANDLE; }
    snprintf(get_handle(h)->pattern, sizeof get_handle(h)->pattern, "%s", pat);
    get_handle(h)->pos = 1;
    return h;
}
// GetShortPathNameA(long, short, size): a component that is already a valid 8.3 name stays as it is; a longer one
// becomes its first six characters (upper case, no spaces) + "~1" + the first three of its extension.
static uint32_t GetShortPathNameA_(Ctx *c) {
    const char *in = G(ARG(0));
    if (gf_stat(in) < 0) { set_error(c, ERROR_FILE_NOT_FOUND); return 0; }
    char out[600] = "", part[300];
    for (const char *p = in; *p;) {
        size_t n = strcspn(p, "\\/");
        snprintf(part, sizeof part, "%.*s", (int)n, p);
        const char *dot = strrchr(part, '.');
        size_t base = dot ? (size_t)(dot - part) : strlen(part), ext = dot ? strlen(dot + 1) : 0;
        int ok = base <= 8 && ext <= 3 && !strchr(part, ' ') && (!dot || strchr(part, '.') == dot);
        if (!ok && !(n == 2 && part[1] == ':')) {
            char sh[16] = "";
            int k = 0;
            for (size_t i = 0; i < base && k < 6; i++) if (part[i] != ' ' && part[i] != '.') sh[k++] = (char)toupper((unsigned char)part[i]);
            sh[k] = 0;
            snprintf(part, sizeof part, "%s~1%s%.3s", sh, dot ? "." : "", dot ? dot + 1 : "");
            for (char *q = part; *q; q++) *q = (char)toupper((unsigned char)*q);
        }
        strncat(out, part, sizeof out - strlen(out) - 1);
        p += n;
        if (*p) { strncat(out, "\\", sizeof out - strlen(out) - 1); p++; }
    }
    uint32_t len = (uint32_t)strlen(out);
    if (ARG(2) <= len) return len + 1;
    memcpy(G(ARG(1)), out, len + 1);
    return len;
}
// GetDiskFreeSpaceA(root, sectorsPerCluster, bytesPerSector, freeClusters, totalClusters): drive C: of this PC,
// 40 GB NTFS with 4 KB clusters, 10 GB free.
static uint32_t GetDiskFreeSpaceA_(Ctx *c) {
    uint32_t v[4] = {8, 512, 10u * 262144, 40u * 262144};                   // 262144 clusters of 4 KB = 1 GB
    for (int k = 0; k < 4; k++) if (ARG(1 + k)) st(c, ARG(1 + k), v[k], 4);
    return 1;
}
// GetDiskFreeSpaceExA(dir, freeBytesAvail, totalBytes, totalFreeBytes): 64-bit equivalent of GetDiskFreeSpaceA.
static uint32_t GetDiskFreeSpaceExA_(Ctx *c) {
    const uint64_t avail = 10ull << 30, total = 40ull << 30;
    if (ARG(1)) st64(c, ARG(1), avail);
    if (ARG(2)) st64(c, ARG(2), total);
    if (ARG(3)) st64(c, ARG(3), avail);
    return 1;
}
// GetFileAttributesA: FILE_ATTRIBUTE_DIRECTORY (0x10) or ARCHIVE (0x20); INVALID_FILE_ATTRIBUTES when missing.
// GetFileAttributesExA(name, GetFileExInfoStandard, WIN32_FILE_ATTRIBUTE_DATA*): attributes, 3 FILETIMEs (put_times),
// size high, size low.
static uint32_t GetFileAttributesExA_(Ctx *c) {
    const char *name = G(ARG(0));
    uint32_t out = ARG(2);
    if (ARG(1) != 0) { set_error(c, 87); return 0; }
    int r = gf_stat(name);
    if (r < 0) { set_error(c, r == -2 ? ERROR_PATH_NOT_FOUND : ERROR_FILE_NOT_FOUND); return 0; }
    uint64_t size = 0;
    if (r == 0) { int id = gf_open(name); if (id >= 0) { size = gf_size(id); gf_close(id); } }
    memset(G(out), 0, 36);
    st(c, out, r == 1 ? 0x10 : 0x20, 4);
    put_times(c, out + 4);
    st(c, out + 28, (uint32_t)(size >> 32), 4);
    st(c, out + 32, (uint32_t)size, 4);
    return 1;
}
// Windows: a missing name in a missing folder is ERROR_PATH_NOT_FOUND, in an existing one ERROR_FILE_NOT_FOUND (Wine
// oracle o5: mafia2 0x43bd8b GetFileAttributesA("<local appdata>\\2K Games\\Mafia II\\Data\\sds_en\\info") err 3).
static int parent_exists(const char *name) {
    char p[600];
    snprintf(p, sizeof p, "%s", name);
    size_t n = strlen(p);
    while (n > 3 && (p[n - 1] == '\\' || p[n - 1] == '/')) p[--n] = 0;
    char *s = strrchr(p, '\\'), *t = strrchr(p, '/');
    if (t > s) s = t;
    if (!s) return 1;
    if (s == p + 2 && p[1] == ':') return 1;                      // "C:\\x": the drive root exists
    *s = 0;
    return gf_stat(p) == 1;
}
static uint32_t GetFileAttributesA_(Ctx *c) {
    int r = gf_stat(G(ARG(0)));
    if (rn_trace()) rn_log("attributes %s -> %d", G(ARG(0)), r);
    if (strcasestr(G(ARG(0)), ".ldb")) { static int n; if (n++ < 8) rn_log("files: game probes %s -> %d", G(ARG(0)), r); }
    if (r < 0) { set_error(c, r == -2 || !parent_exists(G(ARG(0))) ? ERROR_PATH_NOT_FOUND : ERROR_FILE_NOT_FOUND); return 0xffffffffu; }
    return r == 1 ? 0x10 : 0x20;
}
// FindNextFileA(handle, WIN32_FIND_DATAA*): the next match of the FindFirstFileA pattern.
static uint32_t FindNextFileA_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    uint32_t fd = ARG(1);
    if (!h || h->kind != H_FIND) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    char name[260];
    int dir = 0;
    uint64_t size = 0;
    if (gf_find(h->pattern, (int)h->pos, name, sizeof name, &dir, &size)) { set_error(c, ERROR_NO_MORE_FILES); return 0; }
    h->pos++;
    memset(G(fd), 0, 320);
    st(c, fd, dir ? 0x10 : 0x20, 4);
    put_times(c, fd + 4);
    st(c, fd + 32, (uint32_t)size, 4);
    memcpy(G(fd + 44), name, strlen(name) + 1);
    return 1;
}
static uint32_t GetCurrentDirectoryA_(Ctx *c) {
    char d[512];
    gf_get_cwd(d, sizeof d);
    uint32_t len = (uint32_t)strlen(d), n = ARG(0), buf = ARG(1);
    if (n <= len) return len + 1;
    memcpy(G(buf), d, len + 1);
    return len;
}
static uint32_t SetCurrentDirectoryA_(Ctx *c) {
    int r = gf_set_cwd(G(ARG(0)));
    if (rn_trace() || r) rn_log("SetCurrentDirectoryA(%s) -> %d", G(ARG(0)), r);
    if (r) { set_error(c, r == -1 ? ERROR_PATH_NOT_FOUND : 5); return 0; }
    return 1;
}
// GetEnvironmentVariableA(name, buffer, size): from the environment block (win32_init); 0 and
// ERROR_ENVVAR_NOT_FOUND when it is not set.
static uint32_t GetEnvironmentVariableA_(Ctx *c) {
    const char *name = G(ARG(0));
    size_t nl = strlen(name);
    for (const char *e = G(STR_ADDR + 0x400); *e; e += strlen(e) + 1)
        if (!strncasecmp(e, name, nl) && e[nl] == '=') {
            uint32_t len = (uint32_t)strlen(e + nl + 1);
            if (ARG(2) <= len) return len + 1;
            memcpy(G(ARG(1)), e + nl + 1, len + 1);
            return len;
        }
    set_error(c, 203);
    return 0;
}
static uint32_t FindClose_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (!h || h->kind != H_FIND) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    if (h->dir) { closedir(h->dir); h->dir = NULL; }
    h->kind = H_FREE;
    return 1;
}
// File mappings: the view of a file is a private copy of it in fresh guest memory, never written back.
// Sections. A file mapping (PAGE_READONLY, PAGE_WRITECOPY, or PAGE_READWRITE read only) reads the file into each view. A pagefile-backed section (file
// INVALID_HANDLE_VALUE, PhysXCore 0x10133050) is zeroed guest memory made once; a name finds the same section again with
// ERROR_ALREADY_EXISTS. Reference-counted by open handles + active views; released when both drop to 0.
#define NSECTIONS 256
static struct { char name[128]; uint32_t base, size, refs, views; } sections[NSECTIONS];
static int nsections;
static void section_maybe_free(int k) {
    if (k < 0 || k >= nsections || !sections[k].base) return;
    if (sections[k].refs == 0 && sections[k].views == 0) {
        virtual_free(sections[k].base);
        memset(&sections[k], 0, sizeof sections[k]);
    }
}
static uint32_t CreateFileMappingA_(Ctx *c) {
    uint32_t prot = ARG(2), size = ARG(4), name = ARG(5);
    if (ARG(0) == 0xffffffffu) {
        if (ARG(3) || !size) { set_error(c, 87); return 0; }
        int k = -1, free_k = -1;
        for (int i = 0; i < nsections; i++) {
            if (!sections[i].base) { if (free_k < 0) free_k = i; continue; }
            if (name && sections[i].name[0] && !strcasecmp(sections[i].name, G(name))) { k = i; break; }
        }
        int existed = k >= 0;
        if (!existed) {
            if (free_k >= 0) k = free_k;
            else if (nsections < NSECTIONS) k = nsections++;
            else { rn_halt(c, "CreateFileMappingA: more than %d sections", NSECTIONS); return 0; }
            uint32_t base = virtual_reserve(c, size);
            if (!base) { set_error(c, ERROR_NOT_ENOUGH_MEMORY); return 0; }
            memset(&sections[k], 0, sizeof sections[k]);
            snprintf(sections[k].name, sizeof sections[k].name, "%s", name ? G(name) : "");
            sections[k].base = base; sections[k].size = size;
        }
        uint32_t h = new_handle(H_MAPPING);
        if (!h) { if (!existed) section_maybe_free(k); set_error(c, ERROR_NOT_ENOUGH_MEMORY); return 0; }
        sections[k].refs++;
        get_handle(h)->gf = -1;
        get_handle(h)->count = (uint32_t)k;
        set_error(c, existed ? ERROR_ALREADY_EXISTS : 0);
        return h;
    }
    Handle *f = get_handle(ARG(0));
    if (!f || f->kind != H_FILE) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    uint32_t page = prot & 0xff;                                  // the rest are SEC_* flags
    if (page != 2 && page != 4 && page != 8) { rn_halt(c, "CreateFileMappingA protect %#x on a file", prot); return 0; }
    uint32_t h = new_handle(H_MAPPING);
    if (!h) { set_error(c, ERROR_NOT_ENOUGH_MEMORY); return 0; }
    gf_retain(f->gf);
    get_handle(h)->gf = f->gf;
    get_handle(h)->manual = page == 4;                            // a mapping: PAGE_READWRITE (MapViewOfFile)
    return h;
}
// OpenFileMappingA(access, inherit, name): a named pagefile-backed section of this process.
static uint32_t OpenFileMappingA_(Ctx *c) {
    uint32_t name = ARG(2);
    int k = 0;
    for (; k < nsections; k++) if (sections[k].base && name && sections[k].name[0] && !strcasecmp(sections[k].name, G(name))) break;
    if (k == nsections) { set_error(c, ERROR_FILE_NOT_FOUND); return 0; }
    uint32_t h = new_handle(H_MAPPING);
    if (!h) { set_error(c, ERROR_NOT_ENOUGH_MEMORY); return 0; }
    sections[k].refs++;
    get_handle(h)->gf = -1;
    get_handle(h)->count = (uint32_t)k;
    return h;
}
static uint32_t MapViewOfFile_(Ctx *c) {
    Handle *m = get_handle(ARG(0));
    uint32_t off = ARG(3), n = ARG(4);
    if (!m || m->kind != H_MAPPING) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    if (ARG(2)) { rn_halt(c, "MapViewOfFile beyond 4 GB"); return 0; }
    if (m->gf < 0) {
        uint32_t base = sections[m->count].base, size = sections[m->count].size;
        if (off > size || n > size - off) { set_error(c, 8); return 0; }        // ERROR_NOT_ENOUGH_MEMORY, as Windows
        sections[m->count].views++;
        return base + off;
    }
    if (m->manual && (ARG(1) & 2)) { rn_halt(c, "MapViewOfFile: a writable view of a file (no write-back)"); return 0; }
    uint64_t size = gf_size(m->gf);
    if (!n) n = (uint32_t)(size - off);
    uint32_t p = virtual_reserve(c, n);
    if (!p) { set_error(c, ERROR_NOT_ENOUGH_MEMORY); return 0; }
    if (gf_read(m->gf, off, (uint8_t *)G(p), n) < 0) { rn_halt(c, "MapViewOfFile: I/O error"); return 0; }
    return p;
}
static uint32_t UnmapViewOfFile_(Ctx *c) {
    for (int k = 0; k < nsections; k++)
        if (sections[k].base && ARG(0) - sections[k].base < sections[k].size) {
            if (sections[k].views) sections[k].views--;
            section_maybe_free(k);
            return 1;
        }
    Region *r = region_at(ARG(0));
    if (r && r->base == ARG(0)) region_release(r);
    return 1;
}

static uint32_t SetFilePointer_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    int32_t dist = (int32_t)ARG(1);
    uint32_t hi = ARG(2), how = ARG(3);
    if (!h || h->kind != H_FILE) { set_error(c, ERROR_INVALID_HANDLE); return INVALID_HANDLE; }
    if (hi && ld(c, hi, 4) != 0 && ld(c, hi, 4) != 0xffffffffu) { rn_halt(c, "SetFilePointer beyond 4 GB"); return 0; }
    int64_t base = how == 0 ? 0 : how == 1 ? (int64_t)h->pos : (int64_t)gf_size(h->gf);
    int64_t to = base + dist;
    if (to < 0) { set_error(c, 131); return INVALID_HANDLE; }    // ERROR_NEGATIVE_SEEK
    h->pos = (uint32_t)to;
    if (hi) st(c, hi, 0, 4);
    return h->pos;
}
static uint32_t GetFileSize_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (!h || h->kind != H_FILE) { set_error(c, ERROR_INVALID_HANDLE); return INVALID_HANDLE; }
    if (ARG(1)) st(c, ARG(1), 0, 4);
    return (uint32_t)gf_size(h->gf);
}
static void close_object(uint32_t hv);
static uint32_t CloseHandle_(Ctx *c) {
    uint32_t hv = ARG(0);
    Handle *h = get_handle(hv), *slot = &handles[(hv - 0x100) / 4];
    if (!h) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    if (slot->same) {                                            // a duplicate: the object goes when its last handle does
        uint32_t obj = slot->same;
        memset(slot, 0, sizeof *slot);
        if (!--h->dups && h->closed) { h->closed = 0; close_object(obj); }   // open again for the kind-specific close
        return 1;
    }
    if (h->dups) { h->closed = 1; return 1; }
    close_object(hv);
    return 1;
}
static void close_object(uint32_t hv) {
    Handle *h = &handles[(hv - 0x100) / 4];
    if (h->kind == H_FILE || (h->kind == H_MAPPING && h->gf >= 0)) gf_close(h->gf);
    if (h->kind == H_MAPPING && h->gf < 0 && h->count < (uint32_t)nsections) {
        if (sections[h->count].refs) sections[h->count].refs--;
        section_maybe_free((int)h->count);
    }
    if (h->kind == H_MUTEX || h->kind == H_THREAD || h->kind == H_EVENT || h->kind == H_SEMAPHORE || h->kind == H_IOCP || h->kind == H_TIMER)
        threads_close_handle(hv);
    if (h->dir) { closedir(h->dir); h->dir = NULL; }
    h->kind = H_FREE;
    h->closed = 0;
}
// Windows rules: "X:rest" without a separator is relative to drive X's current directory (the process CWD when X is
// its drive, else X's root), "\rest" to the CWD's drive root, anything else to the CWD; then '/' becomes '\' and the
// "." / ".." / empty components collapse; a trailing separator stays. common.dll's std::filesystem::current_path
// (0x100034a0 -> _wgetdcwd 0x10015039) asks for "C:." and must get the CWD (Wine oracle o5: 0x27 chars, the pc folder).
static void full_path(const char *name, char *full, size_t size) {
    char d[512], tmp[1200];
    gf_get_cwd(d, sizeof d);
    if (name[0] && name[1] == ':' && name[2] != '\\' && name[2] != '/') {
        if (toupper((unsigned char)name[0]) == toupper((unsigned char)d[0])) snprintf(tmp, sizeof tmp, "%s\\%s", d, name + 2);
        else snprintf(tmp, sizeof tmp, "%c:\\%s", name[0], name + 2);
    } else if (name[0] && name[1] == ':') snprintf(tmp, sizeof tmp, "%s", name);
    else if ((name[0] == '\\' || name[0] == '/') && (name[1] == '\\' || name[1] == '/')) { snprintf(full, size, "%s", name); return; }
    else if (name[0] == '\\' || name[0] == '/') snprintf(tmp, sizeof tmp, "%c:%s", d[0], name);
    else snprintf(tmp, sizeof tmp, "%s\\%s", d, name);
    size_t len = strlen(name), o = 3, k = 3;
    int trail = len && (name[len - 1] == '\\' || name[len - 1] == '/');
    for (char *s = tmp; *s; s++) if (*s == '/') *s = '\\';
    snprintf(full, size, "%.2s\\", tmp);
    while (tmp[k]) {
        size_t e = k;
        while (tmp[e] && tmp[e] != '\\') e++;
        size_t l = e - k;
        if (l == 2 && tmp[k] == '.' && tmp[k + 1] == '.') { if (o > 3) { o--; while (o > 3 && full[o - 1] != '\\') o--; } }
        else if (l && !(l == 1 && tmp[k] == '.') && o + l + 1 < size) { memcpy(full + o, tmp + k, l); o += l; full[o++] = '\\'; }
        k = tmp[e] ? e + 1 : e;
    }
    if (o > 3 && !trail) o--;
    full[o] = 0;
}
static Handle *file_handle(Ctx *c, uint32_t h) {
    Handle *f = get_handle(h);
    if (f && f->kind == H_FILE) return f;
    set_error(c, ERROR_INVALID_HANDLE);
    return NULL;
}
// GetFileTime(h, *creation, *access, *write): each pointer is optional.
static uint32_t GetFileTime_(Ctx *c) {
    if (!file_handle(c, ARG(0))) return 0;
    for (int k = 1; k < 4; k++) if (ARG(k)) st64(c, ARG(k), FILE_TIME);
    return 1;
}
// SetFileTime / SetFileAttributesA: accepted; the file layer stores neither.
static uint32_t SetFileTime_(Ctx *c) { return file_handle(c, ARG(0)) != NULL; }
static uint32_t SetFileAttributesA_(Ctx *c) {
    if (gf_stat(G(ARG(0))) < 0) { set_error(c, ERROR_FILE_NOT_FOUND); return 0; }
    return 1;
}
// GetFileInformationByHandle(h, BY_HANDLE_FILE_INFORMATION*): 52 bytes {attributes, 3 FILETIMEs, volume serial, size hi/lo,
// links, file index hi/lo}. The index names the file, not the open (equal for two opens of one path, as std::filesystem's
// equivalent() needs): FNV-1a of the full path, case folded.
static uint32_t GetFileInformationByHandle_(Ctx *c) {
    Handle *h = file_handle(c, ARG(0));
    uint32_t p = ARG(1);
    if (!h) return 0;
    char full[1200];
    full_path(h->path, full, sizeof full);
    uint32_t index = 2166136261u;
    for (const char *s = full; *s; s++) index = (index ^ (uint32_t)tolower((unsigned char)*s)) * 16777619u;
    uint64_t size = gf_size(h->gf);
    memset(G(p), 0, 52);
    st(c, p, 0x20, 4);                                             // FILE_ATTRIBUTE_ARCHIVE
    put_times(c, p + 4);
    st(c, p + 28, 1, 4);
    st(c, p + 32, (uint32_t)(size >> 32), 4);
    st(c, p + 36, (uint32_t)size, 4);
    st(c, p + 40, 1, 4);
    st(c, p + 48, index, 4);
    return 1;
}
static uint32_t GetFullPathNameA_(Ctx *c) {
    const char *name = G(ARG(0));
    uint32_t n = ARG(1), buf = ARG(2), part = ARG(3);
    char full[600];
    full_path(name, full, sizeof full);
    uint32_t len = (uint32_t)strlen(full);
    if (n <= len) return len + 1;
    memcpy(G(buf), full, len + 1);
    if (part) { char *s = strrchr(G(buf), '\\'); st(c, part, s ? buf + (uint32_t)(s - G(buf)) + 1 : buf, 4); }
    return len;
}
// Every name on this PC is already long; the path must exist. Same buffer in and out is allowed.
static uint32_t GetLongPathNameA_(Ctx *c) {
    uint32_t src = ARG(0), dst = ARG(1), n = ARG(2);
    char p[600];
    snprintf(p, sizeof p, "%s", G(src));
    int r = gf_stat(p);
    if (r == -2) { rn_halt(c, "GetLongPathNameA outside the game folder: %s", p); return 0; }
    if (r < 0) { set_error(c, ERROR_FILE_NOT_FOUND); return 0; }
    uint32_t len = (uint32_t)strlen(p);
    if (n <= len) return len + 1;
    memcpy(G(dst), p, len + 1);
    return len;
}

// Toolhelp: the process list holds this process only.
static uint32_t CreateToolhelp32Snapshot_(Ctx *c) {
    if (ARG(0) != 2) { rn_halt(c, "CreateToolhelp32Snapshot flags %08x", ARG(0)); return INVALID_HANDLE; }
    return new_handle(H_SNAPSHOT);
}
static uint32_t process_entry(Ctx *c, int first) {
    Handle *h = get_handle(ARG(0));
    uint32_t p = ARG(1);
    if (!h || h->kind != H_SNAPSHOT) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    if (ld(c, p, 4) < 296) { set_error(c, 24); return 0; }
    if (first) h->signaled = 0;
    if (h->signaled++) { set_error(c, ERROR_NO_MORE_FILES); return 0; }
    memset(G(p + 4), 0, 292);
    st(c, p + 8, ld(c, c->fs + 0x20, 4), 4);      // th32ProcessID
    st(c, p + 20, 1, 4);                          // cntThreads
    st(c, p + 28, 8, 4);                          // pcPriClassBase: normal
    put_str(c, p + 36, "mafia2.exe");
    return 1;
}
static uint32_t Process32First_(Ctx *c) { return process_entry(c, 1); }
static uint32_t Process32Next_(Ctx *c) { return process_entry(c, 0); }

// The process and system masks: every CPU of GetSystemInfo. mafia2 0x180f3b0 counts the job system's cores from the
// highest set bit (0x180f3e3 loop; census/wine-vs-windows.md row 8).
static uint32_t GetProcessAffinityMask_(Ctx *c) { st(c, ARG(1), rn_cpu_mask(), 4); st(c, ARG(2), rn_cpu_mask(), 4); return 1; }
static uint32_t SetProcessAffinityMask_(Ctx *c) { (void)c; return 1; }
static uint32_t GetPriorityClass_(Ctx *c) { (void)c; return 0x20; }
static uint32_t SetPriorityClass_(Ctx *c) { (void)c; return 1; }
static uint32_t GetThreadPriority_(Ctx *c) { (void)c; return 0; }
static uint32_t SetThreadPriority_(Ctx *c) { (void)c; return 1; }

// =================================== winmm =====================================================
static uint32_t timeGetTime_(Ctx *c) { (void)c; return (uint32_t)(guest_clock(c) / 1000); }
static uint32_t timeBeginPeriod_(Ctx *c) { (void)c; return 0; }
static uint32_t timeEndPeriod_(Ctx *c) { (void)c; return 0; }
static uint32_t timeGetDevCaps_(Ctx *c) { st(c, ARG(0), 1, 4); st(c, ARG(0) + 4, 1000000, 4); return 0; }

// =================================== advapi32 ==================================================
// The registry of this PC: Windows XP with DirectX 8.1, plus every key and value the game writes (MFC42 reaches
// these functions through its delay-load helper: LoadLibraryA("ADVAPI32.dll") + GetProcAddress). It persists in
// save/registry.tsv (layer_store), one value per line: key \t name \t type \t hex data. ~MHz is the CPU we
// present: rn_rdtsc counts at 1 GHz.
#define ERROR_MORE_DATA 234
#define ERROR_NO_MORE_ITEMS 259
typedef struct { char key[256], name[128]; uint32_t type, len; uint8_t *data; } RegValue;
static RegValue *values;
static int nvalues, cap_values;
static char (*keys)[256];
static int nkeys, cap_keys, reg_loaded;
static const char *const hives[] = {"HKCR", "HKCU", "HKLM", "HKU"};

static int key_index(const char *path) {
    for (int k = 0; k < nkeys; k++) if (!strcasecmp(keys[k], path)) return k;
    return -1;
}
static void key_add(const char *path) {          // and its parents
    char p[256];
    snprintf(p, sizeof p, "%s", path);
    for (char *q = p; ; q++) {
        if (*q == '\\' || !*q) {
            char ch = *q; *q = 0;
            if (key_index(p) < 0) {
                if (nkeys == cap_keys) {
                    int cap = cap_keys ? 2 * cap_keys : 64;
                    char (*n)[256] = realloc(keys, sizeof *keys * cap);
                    if (!n) { rn_log("registry: out of memory, key %s dropped", p); return; }
                    keys = n; cap_keys = cap;
                }
                snprintf(keys[nkeys++], sizeof *keys, "%s", p);
            }
            *q = ch;
            if (!ch) break;
        }
    }
}
static RegValue *value_find(const char *key, const char *name) {
    for (int k = 0; k < nvalues; k++) if (!strcasecmp(values[k].key, key) && !strcasecmp(values[k].name, name)) return &values[k];
    return NULL;
}
static void reg_save(void);
static void value_set(const char *key, const char *name, uint32_t type, const uint8_t *data, uint32_t len, int save) {
    key_add(key);
    RegValue *v = value_find(key, name);
    if (!v) {
        if (nvalues == cap_values) {
            int cap = cap_values ? 2 * cap_values : 64;
            RegValue *n = realloc(values, sizeof *values * cap);
            if (!n) { rn_log("registry: out of memory, value %s\\%s dropped", key, name); return; }
            values = n; cap_values = cap;
        }
        v = &values[nvalues++];
        memset(v, 0, sizeof *v);
        snprintf(v->key, sizeof v->key, "%s", key);
        snprintf(v->name, sizeof v->name, "%s", name);
    }
    else if (v->data && v->type == type && v->len == len && !memcmp(v->data, data, len)) return;   // same value: nothing to save
    free(v->data);
    v->type = type; v->len = len;
    v->data = malloc(len ? len : 1);
    if (!v->data) { v->len = 0; rn_log("registry: out of memory, value %s\\%s emptied", key, name); return; }
    memcpy(v->data, data, len);
    if (save) reg_save();
}
// The game writes each setting on its own (309 writes of the whole 29 KB file on the way from the menu to a level, ~0.7 s of
// stalls on the web, telemetry "saves"). So reg_save only marks it; the clock call flushes it half a second later, and rn_stop.
static _Atomic int reg_dirty;
static _Atomic uint64_t reg_dirty_us;
static void reg_save(void) {
    if (!reg_dirty) reg_dirty_us = now_us();
    reg_dirty = 1;
}
void reg_flush(void) {
    if (!reg_dirty) return;
    size_t n = 0, cap = 4096;
    char *t = malloc(cap);
    if (!t) { reg_dirty_us = now_us(); rn_log("registry: out of memory, save/registry.tsv not written"); return; }   // still dirty: tried again in 0.5 s
    for (int k = 0; k < nkeys + nvalues; k++) {
        size_t need = 600 + (k < nkeys ? 0 : 2 * values[k - nkeys].len);
        if (n + need > cap) {
            char *g = realloc(t, cap = 2 * (n + need));
            if (!g) { free(t); reg_dirty_us = now_us(); rn_log("registry: out of memory, save/registry.tsv not written"); return; }
            t = g;
        }
        if (k < nkeys) { n += (size_t)snprintf(t + n, cap - n, "%s\n", keys[k]); continue; }   // a key without values
        RegValue *v = &values[k - nkeys];
        n += (size_t)snprintf(t + n, cap - n, "%s\t%s\t%u\t", v->key, v->name, v->type);
        for (uint32_t i = 0; i < v->len; i++) n += (size_t)snprintf(t + n, cap - n, "%02x", v->data[i]);
        t[n++] = '\n';
    }
    if (layer_store("registry.tsv", (const uint8_t *)t, (int)n)) { reg_dirty_us = now_us(); rn_log("registry: cannot write save/registry.tsv"); }   // 0 = written
    else reg_dirty = 0;
    free(t);
}
static void reg_flush_due(uint64_t now) {
    if (__builtin_expect(!reg_dirty, 1) || now < reg_dirty_us + 500000) return;
    int lock = rn_par && !rn_hl_held;
    if (lock) gil_acquire();
    if (reg_dirty && now >= reg_dirty_us + 500000) reg_flush();
    if (lock) gil_release();
 }

// image_tables.c (tools/recomp/images.py) defines it per target; a table generated before it existed means the demo's.
__attribute__((weak)) extern const char rn_physx_path[];
__attribute__((weak)) const char rn_physx_path[] = "C:\\MafiaII\\pc";
static void reg_load(void) {
    if (reg_loaded) return;
    reg_loaded = 1;
    key_add("HKLM\\Software\\Microsoft\\Direct3D");
    uint32_t mhz = 3200;                              // the rdtsc rate (dispatch.c); no image reads it (row 11)
    value_set("HKLM\\HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "~MHz", 4, (const uint8_t *)&mhz, 4, 0);
    // The PhysX System Software install the demo requires (3rd/PhysX_9.10.0513_SystemSoftware.msi). PhysXLoader 0x100010d0
    // reads this REG_SZ, appends "\\v2.8.3\\" and "PhysXCore.dll" and loads that path; mafia2.exe 0x015b7410 checks the
    // same file's version first. The engine files sit at <game>/pc/v2.8.3/.
    // GOG: the PhysX System Software folder (host/files.c PHYSX_DIR); rn_physx_path comes from tools/recomp/target.py.
    extern const char rn_physx_path[];
    value_set("HKLM\\Software\\AGEIA Technologies", "PhysXCore Path", 1, (const uint8_t *)rn_physx_path, (uint32_t)strlen(rn_physx_path) + 1, 0);
    // GOG's installer writes the product's uninstall entry. mafia2.exe 0x01873150 opens it, reads "InstallLocation" as a
    // REG_SZ (it checks the type against 1) and appends "pc\\mafia2.exe" to locate its own exe, the relaunch path. The
    // port models the machine that installed the copy, so the value is the install root (target.py INSTALL).
    static const char install_root[] = "C:\\MafiaII";
    value_set("HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{DE342C45-57D1-48A8-8721-A42127094495}",
              "InstallLocation", 1, (const uint8_t *)install_root, (uint32_t)sizeof install_root, 0);
    static uint8_t buf[1 << 20];
    int n = layer_load("registry.tsv", buf, sizeof buf - 1);
    if (n <= 0) return;                                  // a saved registry overrides the seed values above
    buf[n] = 0;
    for (char *l = (char *)buf, *next; *l; l = next) {
        char *e = strchr(l, '\n');
        if (e) { *e = 0; next = e + 1; } else next = l + strlen(l);     // keep a last line without its '\n'
        char *f[4] = {l, NULL, NULL, NULL};
        for (int i = 1; i < 4 && f[i - 1]; i++) { f[i] = strchr(f[i - 1], '\t'); if (f[i]) *f[i]++ = 0; }
        if (!f[1]) { key_add(l); continue; }
        if (!f[3]) continue;
        uint32_t len = (uint32_t)strlen(f[3]) / 2;
        uint8_t *d = malloc(len + 1);
        if (!d) continue;
        for (uint32_t i = 0; i < len; i++) { unsigned x = 0; sscanf(f[3] + 2 * i, "%2x", &x); d[i] = (uint8_t)x; }
        value_set(f[0], f[1], (uint32_t)strtoul(f[2], NULL, 10), d, len, 0);
        free(d);
    }
}
// The full path ("HKCU\Software\...") of a predefined key or an open key handle, plus sub; NULL for a bad handle.
static const char *key_path(Ctx *c, uint32_t hkey, uint32_t sub, char *out, size_t n) {
    if (hkey >= 0x80000000u && hkey <= 0x80000003u) snprintf(out, n, "%s", hives[hkey - 0x80000000u]);
    else {
        Handle *h = get_handle(hkey);
        if (!h || h->kind != H_KEY) return NULL;
        snprintf(out, n, "%s", h->path);
    }
    const char *s = sub ? G(sub) : "";
    while (*s == '\\') s++;
    if (*s) snprintf(out + strlen(out), n - strlen(out), "\\%s", s);
    size_t len = strlen(out);
    while (len && out[len - 1] == '\\') out[--len] = 0;
    return out;
}
static uint32_t key_handle(Ctx *c, const char *path, uint32_t out) {
    uint32_t h = new_handle(H_KEY);
    if (!h) { rn_halt(c, "out of handles"); return ERROR_NOT_ENOUGH_MEMORY; }
    snprintf(get_handle(h)->path, sizeof get_handle(h)->path, "%s", path);
    st(c, out, h, 4);
    return 0;
}
static uint32_t open_key(Ctx *c, uint32_t parent, uint32_t sub, uint32_t out, int create, uint32_t disp) {
    char path[512];
    reg_load();
    if (!key_path(c, parent, sub, path, sizeof path)) return ERROR_INVALID_HANDLE;
    int exists = !strchr(path, '\\') || key_index(path) >= 0;
    if (rn_trace()) rn_log("registry: %s %s -> %s", create ? "create" : "open", path, exists ? "exists" : "missing");
    if (!exists && !create) return ERROR_FILE_NOT_FOUND;
    if (!exists) { key_add(path); reg_save(); }
    if (disp) st(c, disp, exists ? 2 : 1, 4);       // REG_OPENED_EXISTING_KEY / REG_CREATED_NEW_KEY
    return key_handle(c, path, out);
}
static uint32_t RegOpenKeyExA_(Ctx *c) { return open_key(c, ARG(0), ARG(1), ARG(4), 0, 0); }
static uint32_t RegOpenKeyA_(Ctx *c) { return open_key(c, ARG(0), ARG(1), ARG(2), 0, 0); }
static uint32_t RegCreateKeyExA_(Ctx *c) { return open_key(c, ARG(0), ARG(1), ARG(7), 1, ARG(8)); }
static uint32_t RegCreateKeyA_(Ctx *c) { return open_key(c, ARG(0), ARG(1), ARG(2), 1, 0); }
// Copies a value out: type, size in/out, data when there is room (ERROR_MORE_DATA otherwise).
static uint32_t value_out(Ctx *c, RegValue *v, uint32_t ptype, uint32_t data, uint32_t psize) {
    if (ptype) st(c, ptype, v->type, 4);
    if (!psize) return data ? 87 : 0;
    uint32_t room = ld(c, psize, 4);
    st(c, psize, v->len, 4);
    if (!data) return 0;
    if (room < v->len) return ERROR_MORE_DATA;
    memcpy(G(data), v->data, v->len);
    return 0;
}
static uint32_t RegQueryValueExA_(Ctx *c) {
    char path[512];
    reg_load();
    if (!key_path(c, ARG(0), 0, path, sizeof path)) return ERROR_INVALID_HANDLE;
    RegValue *v = value_find(path, ARG(1) ? G(ARG(1)) : "");
    if (rn_trace()) rn_log("registry: %s \"%s\" -> %s", path, ARG(1) ? G(ARG(1)) : "", v ? "found" : "not found");
    if (!v) return ERROR_FILE_NOT_FOUND;
    return value_out(c, v, ARG(3), ARG(4), ARG(5));
}
// RegQueryValueA(key, sub, data, size*): the default (unnamed) REG_SZ value of key\sub.
static uint32_t RegQueryValueA_(Ctx *c) {
    char path[512];
    reg_load();
    if (!key_path(c, ARG(0), ARG(1), path, sizeof path)) return ERROR_INVALID_HANDLE;
    if (strchr(path, '\\') && key_index(path) < 0) return ERROR_FILE_NOT_FOUND;
    RegValue *v = value_find(path, "");
    if (!v) {                                        // a key without a default value reads as ""
        if (ARG(3)) { uint32_t room = ld(c, ARG(3), 4); st(c, ARG(3), 1, 4); if (ARG(2) && room) G(ARG(2))[0] = 0; }
        return 0;
    }
    return value_out(c, v, 0, ARG(2), ARG(3));
}
static uint32_t RegSetValueExA_(Ctx *c) {
    char path[512];
    reg_load();
    if (!key_path(c, ARG(0), 0, path, sizeof path)) return ERROR_INVALID_HANDLE;
    uint32_t type = ARG(3), len = ARG(5);
    if (rn_trace()) rn_log("registry: set %s \"%s\" type %u len %u", path, ARG(1) ? G(ARG(1)) : "", type, len);
    value_set(path, ARG(1) ? G(ARG(1)) : "", type, (const uint8_t *)G(ARG(4)), len, 1);
    return 0;
}
// RegSetValueA(key, sub, REG_SZ, data, len): the default value of key\sub, created if needed; len is ignored.
static uint32_t RegSetValueA_(Ctx *c) {
    char path[512];
    reg_load();
    if (!key_path(c, ARG(0), ARG(1), path, sizeof path)) return ERROR_INVALID_HANDLE;
    if (ARG(2) != 1) return 87;
    if (rn_trace()) rn_log("registry: set %s default = %s", path, G(ARG(3)));
    value_set(path, "", 1, (const uint8_t *)G(ARG(3)), gstrlen(c, ARG(3)) + 1, 1);
    return 0;
}
static uint32_t RegDeleteValueA_(Ctx *c) {
    char path[512];
    reg_load();
    if (!key_path(c, ARG(0), 0, path, sizeof path)) return ERROR_INVALID_HANDLE;
    RegValue *v = value_find(path, ARG(1) ? G(ARG(1)) : "");
    if (!v) return ERROR_FILE_NOT_FOUND;
    free(v->data);
    *v = values[--nvalues];
    reg_save();
    return 0;
}
// RegDeleteKeyA: a key without subkeys (Windows NT refuses one that has them), with its values.
static uint32_t RegDeleteKeyA_(Ctx *c) {
    char path[512];
    reg_load();
    if (!key_path(c, ARG(0), ARG(1), path, sizeof path)) return ERROR_INVALID_HANDLE;
    int k = key_index(path);
    if (k < 0) return ERROR_FILE_NOT_FOUND;
    size_t n = strlen(path);
    for (int j = 0; j < nkeys; j++) if (!strncasecmp(keys[j], path, n) && keys[j][n] == '\\') return 5;
    for (int j = nvalues - 1; j >= 0; j--) if (!strcasecmp(values[j].key, path)) { free(values[j].data); values[j] = values[--nvalues]; }
    nkeys--;
    if (k < nkeys) memcpy(keys[k], keys[nkeys], sizeof *keys);
    reg_save();
    return 0;
}
// RegEnumKeyA(key, index, name, size): the index-th direct subkey.
static uint32_t RegEnumKeyA_(Ctx *c) {
    char path[512];
    reg_load();
    if (!key_path(c, ARG(0), 0, path, sizeof path)) return ERROR_INVALID_HANDLE;
    size_t n = strlen(path);
    uint32_t want = ARG(1);
    for (int k = 0; k < nkeys; k++)
        if (!strncasecmp(keys[k], path, n) && keys[k][n] == '\\' && !strchr(keys[k] + n + 1, '\\') && !want--) {
            const char *name = keys[k] + n + 1;
            if (ARG(3) <= strlen(name)) return ERROR_MORE_DATA;
            memcpy(G(ARG(2)), name, strlen(name) + 1);
            return 0;
        }
    return ERROR_NO_MORE_ITEMS;
}
static uint32_t RegCloseKey_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (ARG(0) >= 0x80000000u) return 0;
    if (!h || h->kind != H_KEY) return ERROR_INVALID_HANDLE;
    h->kind = H_FREE;
    return 0;
}
// File security (NTFS ACLs): this PC's FAT32 drive has none; MFC treats the failure as "nothing to copy".
static uint32_t GetFileSecurityA_(Ctx *c) { set_error(c, 50); return 0; }   // ERROR_NOT_SUPPORTED
static uint32_t SetFileSecurityA_(Ctx *c) { set_error(c, 50); return 0; }

// SHGetFolderPathA(hwnd, csidl, hToken, dwFlags, pszPath): the folders a default install gives the user Player, Windows
// XP's or (NT 6 profile) Windows 7's, all in host/files.c's writable save folder. Any other CSIDL stops loudly. mafia2
// 0x4fa6f5 and Galaxy 0x1110abc7 ask CSIDL_LOCAL_APPDATA (census/wine-vs-windows.md row 21).
static const char *xp_folder(uint32_t csidl) {
    if (rn_winver >= 0x0600)
        switch (csidl) {
        case 0x05: return "C:\\Users\\Player\\Documents";
        case 0x1a: return "C:\\Users\\Player\\AppData\\Roaming";
        case 0x1c: return "C:\\Users\\Player\\AppData\\Local";
        case 0x23: return "C:\\ProgramData";
        case 0x2e: return "C:\\Users\\Public\\Documents";
        default: return NULL;
        }
    switch (csidl) {
    case 0x05: return "C:\\Documents and Settings\\Player\\My Documents";                       // CSIDL_PERSONAL
    case 0x1a: return "C:\\Documents and Settings\\Player\\Application Data";                   // CSIDL_APPDATA
    case 0x1c: return "C:\\Documents and Settings\\Player\\Local Settings\\Application Data";   // CSIDL_LOCAL_APPDATA
    case 0x23: return "C:\\Documents and Settings\\All Users\\Application Data";                // CSIDL_COMMON_APPDATA
    case 0x2e: return "C:\\Documents and Settings\\All Users\\Documents";                       // CSIDL_COMMON_DOCUMENTS
    }
    return NULL;
}
// A default install has these folders: create the whole tree in the (initially empty) save folder before answering.
// Without it mafia2 0xfa728 CreateDirectoryA("<local appdata>\\2K Games") failed (port pb0/pw7 vs oracle o5 TRUE) and the
// game fell back from <local appdata>\\2K Games\\Mafia II\\Data to the install's edit folder (0x43bd8b).
static void folder_tree(const char *dir) {
    char p[260];
    snprintf(p, sizeof p, "%s", dir);
    for (char *s = p + 3; ; s++)
        if (*s == '\\' || !*s) { char ch = *s; *s = 0; gf_mkdir(p); if (!ch) break; *s = ch; }
}
static uint32_t SHGetFolderPathA_(Ctx *c) {
    uint32_t csidl = ARG(1) & 0xff, out = ARG(4);     // high bits: CSIDL_FLAG_CREATE and friends
    const char *dir = xp_folder(csidl);
    if (!dir) { rn_halt(c, "SHGetFolderPathA(CSIDL %#x)", csidl); return 0x80004005u; }
    put_str(c, out, dir);
    folder_tree(dir);
    rn_log("SHGetFolderPathA(CSIDL %#x) -> %s", csidl, dir);
    return 0;                                           // S_OK
}

// SHGetSpecialFolderPathA(hwnd, pszPath, csidl, fCreate) of shell32 (a game finds it with GetProcAddress).
static uint32_t SHGetSpecialFolderPathA_(Ctx *c) {
    uint32_t out = ARG(1), csidl = ARG(2);
    const char *dir = xp_folder(csidl & 0xff);
    if (!dir) { rn_halt(c, "SHGetSpecialFolderPathA(CSIDL %#x)", csidl); return 0; }
    put_str(c, out, dir);
    folder_tree(dir);
    return 1;
}

// ---- wide (UTF-16) entry points: the A function on a narrowed copy, in a guest scratch buffer ----
// Arguments k (a UTF-16 string in) is replaced by its code page 1252 copy for the call; the stack is restored after.
static uint32_t narrow_arg(Ctx *c, int k, uint32_t *saved) {
    uint32_t w = ARG(k), n = 0;
    *saved = w;
    if (!w) return 0;
    while (ld(c, w + 2 * n, 2)) n++;
    uint32_t a = guest_alloc(n + 1);
    for (uint32_t i = 0; i < n; i++) { int b = to_narrow((uint16_t)ld(c, w + 2 * i, 2)); G(a)[i] = (char)(b < 0 ? '?' : b); }
    st(c, c->r[ESP] + 4 + 4 * k, a, 4);
    return a;
}
static void restore_arg(Ctx *c, int k, uint32_t a, uint32_t saved) {
    st(c, c->r[ESP] + 4 + 4 * k, saved, 4);
    if (a) guest_free(a);
}
static void widen_into(Ctx *c, uint32_t dst, const char *s, uint32_t n) {     // n = characters with the terminator
    uint32_t k = 0;
    for (; s[k] && k + 1 < n; k++) st(c, dst + 2 * k, to_wide((uint8_t)s[k]), 2);
    if (n) st(c, dst + 2 * k, 0, 2);
}
// An A function that fills a narrow buffer (arg kb, count arg kn) and returns its length: the W twin.
static uint32_t call_out_w(Ctx *c, HostFn fa, int kb, int kn) {
    uint32_t wbuf = ARG(kb), n = ARG(kn), tmp = guest_alloc(n ? n * 2 + 2 : 2);
    st(c, c->r[ESP] + 4 + 4 * kb, tmp, 4);
    uint32_t r = fa(c);
    st(c, c->r[ESP] + 4 + 4 * kb, wbuf, 4);
    if (wbuf && n) widen_into(c, wbuf, G(tmp), n);
    guest_free(tmp);
    return r;
}
static uint32_t GetModuleHandleW_(Ctx *c) {
    uint32_t saved, a = narrow_arg(c, 0, &saved), r = GetModuleHandleA_(c);
    restore_arg(c, 0, a, saved);
    return r;
}
static uint32_t LoadLibraryW_(Ctx *c) {
    uint32_t saved, a = narrow_arg(c, 0, &saved), r = LoadLibraryA_(c);
    restore_arg(c, 0, a, saved);
    return r;
}
static uint32_t GetModuleFileNameW_(Ctx *c) { return call_out_w(c, GetModuleFileNameA_, 1, 2); }
static uint32_t GetCurrentDirectoryW_(Ctx *c) { return call_out_w(c, GetCurrentDirectoryA_, 1, 0); }
static uint32_t GetSystemDirectoryW_(Ctx *c) { return call_out_w(c, GetSystemDirectoryA_, 0, 1); }
static uint32_t GetWindowsDirectoryA_(Ctx *c) { return put_dir(c, sys_root()); }
static uint32_t GetWindowsDirectoryW_(Ctx *c) { return call_out_w(c, GetWindowsDirectoryA_, 0, 1); }
static uint32_t GetFullPathNameW_(Ctx *c) {
    uint32_t saved, a = narrow_arg(c, 0, &saved), part = ARG(3);
    st(c, c->r[ESP] + 16, 0, 4);
    uint32_t r = call_out_w(c, GetFullPathNameA_, 2, 1);
    st(c, c->r[ESP] + 16, part, 4);
    restore_arg(c, 0, a, saved);
    if (part && r && r < ARG(1)) {
        uint32_t b = ARG(2), last = b;
        for (uint32_t k = 0; ld(c, b + 2 * k, 2); k++) if (ld(c, b + 2 * k, 2) == '\\') last = b + 2 * k + 2;
        st(c, part, last, 4);
    }
    return r;
}
// STARTUPINFOW has the same layout as STARTUPINFOA (its three strings are pointers, NULL here).
static uint32_t GetStartupInfoW_(Ctx *c) { return GetStartupInfoA_(c); }
static uint32_t lstrcmpiW_(Ctx *c) {
    uint32_t a = ARG(0), b = ARG(1);
    for (uint32_t k = 0;; k++) {
        uint32_t x = ld(c, a + 2 * k, 2), y = ld(c, b + 2 * k, 2);
        if (x < 0x80) x = (uint32_t)tolower((int)x);
        if (y < 0x80) y = (uint32_t)tolower((int)y);
        if (x != y) return x < y ? 0xffffffffu : 1;
        if (!x) return 0;
    }
}
// MEMORYSTATUSEX {dwLength, dwMemoryLoad, ullTotalPhys, ullAvailPhys, ullTotalPageFile, ullAvailPageFile, ullTotalVirtual,
// ullAvailVirtual, ullAvailExtendedVirtual}: a 2 GB PC (the demo asks for 1.5 GB on XP), the guest space as virtual memory.
static uint32_t GlobalMemoryStatusEx_(Ctx *c) {
    uint32_t p = ARG(0);
    if (ld(c, p, 4) != 64) { set_error(c, 87); return 0; }
    uint64_t v[7] = {0};
    mem_ex(c, v);
    st(c, p + 4, 25, 4);
    for (int k = 0; k < 7; k++) { st(c, p + 8 + 8 * k, (uint32_t)v[k], 4); st(c, p + 12 + 8 * k, (uint32_t)(v[k] >> 32), 4); }
    return 1;
}
static uint32_t IsDebuggerPresent_(Ctx *c) { (void)c; return 0; }
// FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM [| IGNORE_INSERTS], NULL, code, lang, buf, size, args): the English system
// message of a Win32 error code; a code without a message fails with ERROR_MR_MID_NOT_FOUND, as Windows does.
static const struct { uint32_t code; const char *text; } sys_messages[] = {
    {0, "The operation completed successfully."}, {2, "The system cannot find the file specified."},
    {3, "The system cannot find the path specified."}, {5, "Access is denied."}, {6, "The handle is invalid."},
    {8, "Not enough storage is available to process this command."}, {18, "There are no more files."},
    {87, "The parameter is incorrect."}, {122, "The data area passed to a system call is too small."},
    {126, "The specified module could not be found."}, {127, "The specified procedure could not be found."},
    {183, "Cannot create a file when that file already exists."},
    {203, "The system could not find the environment option that was entered."},
};
static uint32_t FormatMessageA_(Ctx *c) {
    uint32_t flags = ARG(0), code = ARG(2), buf = ARG(4), size = ARG(5);
    if ((flags & ~0x200u) != 0x1000u) { rn_log("win32: FormatMessageA unsupported flags %#x", flags); set_error(c, 87); return 0; }
    for (size_t k = 0; k < sizeof sys_messages / sizeof sys_messages[0]; k++)
        if (sys_messages[k].code == code) {
            char t[256];
            int n = snprintf(t, sizeof t, "%s\r\n", sys_messages[k].text);
            if ((uint32_t)n + 1 > size) { set_error(c, 122); return 0; }
            memcpy(G(buf), t, (size_t)n + 1);
            return (uint32_t)n;
        }
    set_error(c, 317);
    return 0;
}
// EncodePointer/DecodePointer (XP SP2): XOR with a per-process cookie, so an encoded pointer is never a valid address.
static uint32_t EncodePointer_(Ctx *c) { return ARG(0) ^ 0x5a3c96e1u; }
static uint32_t InterlockedCompareExchange_(Ctx *c) {
    uint32_t p = ARG(0), v = ld(c, p, 4);
    if (v == ARG(2)) st(c, p, ARG(1), 4);
    rn_ice_probe(c, p, v);
    return v;
}
// A GUI process has no console: the console calls fail with ERROR_INVALID_HANDLE, GetConsoleWindow is NULL.
static uint32_t GetConsoleCP_(Ctx *c) { (void)c; return 0; }
static uint32_t GetConsoleWindow_(Ctx *c) { (void)c; return 0; }
static uint32_t WriteConsole_(Ctx *c) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
static uint32_t SetConsoleCtrlHandler_(Ctx *c) { (void)c; return 1; }
// SECURITY_DESCRIPTOR (absolute, revision 1): 20 bytes; a NULL DACL grants everyone access.
static uint32_t InitializeSecurityDescriptor_(Ctx *c) {
    if (ARG(1) != 1) { set_error(c, 1338); return 0; }
    memset(G(ARG(0)), 0, 20);
    G(ARG(0))[0] = 1;
    return 1;
}
static uint32_t SetSecurityDescriptorDacl_(Ctx *c) {
    uint32_t sd = ARG(0);
    uint16_t ctl = (uint16_t)ld(c, sd + 2, 2);
    ctl = (uint16_t)((ctl & ~0x0c) | (ARG(1) ? 0x04 : 0) | (ARG(3) ? 0x08 : 0));   // SE_DACL_PRESENT, SE_DACL_DEFAULTED
    st(c, sd + 2, ctl, 2);
    st(c, sd + 16, ARG(1) ? ARG(2) : 0, 4);
    return 1;
}
// The access token of this process: a handle the token users (CreateEnvironmentBlock, GetUserNameA) accept.
static uint32_t OpenProcessToken_(Ctx *c) {
    uint32_t h = new_handle(H_KEY);
    if (!h) { set_error(c, 8); return 0; }
    snprintf(get_handle(h)->path, sizeof get_handle(h)->path, "token");
    st(c, ARG(2), h, 4);
    return 1;
}
static uint32_t GetUserNameA_(Ctx *c) {
    static const char name[] = "Player";
    uint32_t np = ARG(1);
    if (ld(c, np, 4) < sizeof name) { st(c, np, sizeof name, 4); set_error(c, 122); return 0; }
    memcpy(G(ARG(0)), name, sizeof name);
    st(c, np, sizeof name, 4);
    return 1;
}

// ---- date and time text: English (United Kingdom), the language the install writes; the time zone is GMT ----
// SYSTEMTIME: wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds (u16 each).
static void now_systemtime(uint16_t t[8]) {
    time_t now = time(NULL);
    struct tm g;
    gmtime_r(&now, &g);
    uint16_t v[8] = {(uint16_t)(g.tm_year + 1900), (uint16_t)(g.tm_mon + 1), (uint16_t)g.tm_wday, (uint16_t)g.tm_mday,
                     (uint16_t)g.tm_hour, (uint16_t)g.tm_min, (uint16_t)g.tm_sec, 0};
    memcpy(t, v, sizeof v);
}
// A date/time picture (d dd ddd dddd M MM MMM MMMM y yy yyyy h hh H HH m mm s ss t tt, 'quoted text').
static int picture(const char *f, const uint16_t t[8], char *out, int n) {
    static const char *mon[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September",
                                "October", "November", "December"};
    static const char *day[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    int o = 0;
    char tmp[32];
    while (*f && o < n - 1) {
        char ch = *f;
        int k = 1;
        if (ch == '\'') {
            for (f++; *f && *f != '\'' && o < n - 1; f++) out[o++] = *f;
            if (*f) f++;
            continue;
        }
        while (f[k] == ch) k++;
        tmp[0] = 0;
        int h12 = t[4] % 12 ? t[4] % 12 : 12;
        switch (ch) {
        case 'd': if (k <= 2) snprintf(tmp, sizeof tmp, k == 1 ? "%u" : "%02u", t[3]);
                  else snprintf(tmp, sizeof tmp, "%.*s", k == 3 ? 3 : 20, day[t[2] % 7]); break;
        case 'M': if (k <= 2) snprintf(tmp, sizeof tmp, k == 1 ? "%u" : "%02u", t[1]);
                  else snprintf(tmp, sizeof tmp, "%.*s", k == 3 ? 3 : 20, mon[(t[1] + 11) % 12]); break;
        case 'y': if (k <= 2) snprintf(tmp, sizeof tmp, k == 1 ? "%u" : "%02u", t[0] % 100);
                  else snprintf(tmp, sizeof tmp, "%u", t[0]); break;
        case 'h': snprintf(tmp, sizeof tmp, k == 1 ? "%u" : "%02u", h12); break;
        case 'H': snprintf(tmp, sizeof tmp, k == 1 ? "%u" : "%02u", t[4]); break;
        case 'm': snprintf(tmp, sizeof tmp, k == 1 ? "%u" : "%02u", t[5]); break;
        case 's': snprintf(tmp, sizeof tmp, k == 1 ? "%u" : "%02u", t[6]); break;
        case 't': snprintf(tmp, sizeof tmp, "%.*s", k == 1 ? 1 : 2, t[4] < 12 ? "AM" : "PM"); break;
        default: k = 1; tmp[0] = ch; tmp[1] = 0;
        }
        f += k;
        for (char *q = tmp; *q && o < n - 1; q++) out[o++] = *q;
    }
    out[o] = 0;
    return o;
}
// Get{Date,Time}FormatA(locale, flags, SYSTEMTIME*, format, out, size): chars written with the NUL, or the
// size needed when size is 0. DATE_LONGDATE = 2; TIME_NOSECONDS = 2, TIME_NOMINUTESORSECONDS = 1.
static uint32_t date_time_format(Ctx *c, int date) {
    uint32_t flags = ARG(1), tp = ARG(2), fmt = ARG(3), out = ARG(4), n = ARG(5);
    uint16_t t[8];
    if (tp) for (int k = 0; k < 8; k++) t[k] = (uint16_t)ld(c, tp + 2 * k, 2); else now_systemtime(t);
    const char *f = fmt ? G(fmt) : date ? (flags & 2 ? "dd MMMM yyyy" : "dd/MM/yyyy")
                                        : (flags & 1 ? "HH" : flags & 2 ? "HH:mm" : "HH:mm:ss");
    char buf[256];
    int len = picture(f, t, buf, sizeof buf) + 1;
    if (!n) return (uint32_t)len;
    if ((uint32_t)len > n) { set_error(c, 122); return 0; }      // ERROR_INSUFFICIENT_BUFFER
    memcpy(G(out), buf, (size_t)len);
    return (uint32_t)len;
}
static uint32_t GetDateFormatA_(Ctx *c) { return date_time_format(c, 1); }
static uint32_t GetTimeFormatA_(Ctx *c) { return date_time_format(c, 0); }

// ---- C runtime support ----------------------------------------------------------------------------
static uint32_t heap, locale_str;     // GetProcessHeap, EnumSystemLocalesA (file scope: the snapshot keeps them)
static uint32_t GetProcessHeap_(Ctx *c) {
    if (!heap) { heap = new_handle(H_HEAP); st(c, PEB_ADDR + 0x18, heap, 4); }
    return heap;
}
// The process environment block at STR_ADDR + 0x400 ("name=value\0...\0\0", 1 KB up to the UTF-16 command line):
// SetEnvironmentVariable rewrites it, so GetEnvironmentVariable and GetEnvironmentStrings see the change.
static int env_set(const char *name, const char *value) {
    char out[0x400], *o = out;
    size_t nl = strlen(name);
    for (const char *e = (const char *)g_ctx->mem + STR_ADDR + 0x400; *e; e += strlen(e) + 1) {
        if (!strncasecmp(e, name, nl) && e[nl] == '=') continue;
        size_t l = strlen(e) + 1;
        if (o + l >= out + sizeof out - 1) return 0;
        memcpy(o, e, l); o += l;
    }
    if (value) {
        int n = snprintf(o, (size_t)(out + sizeof out - 1 - o), "%s=%s", name, value);
        if (n < 0 || o + n + 1 >= out + sizeof out - 1) return 0;
        o += n + 1;
    }
    *o++ = 0;
    memcpy(g_ctx->mem + STR_ADDR + 0x400, out, (size_t)(o - out));
    return 1;
}
static uint32_t SetEnvironmentVariableA_(Ctx *c) {
    if (!env_set(G(ARG(0)), ARG(1) ? G(ARG(1)) : NULL)) { set_error(c, 8); return 0; }
    return 1;
}
static void narrow_copy(Ctx *c, uint32_t w, char *out, size_t n) {
    size_t k = 0;
    for (uint16_t ch; w && (ch = (uint16_t)ld(c, w + 2 * (uint32_t)k, 2)) && k < n - 1; k++) { int b = to_narrow(ch); out[k] = (char)(b < 0 ? '?' : b); }
    out[k] = 0;
}
static uint32_t SetEnvironmentVariableW_(Ctx *c) {
    char name[256], value[0x400];
    narrow_copy(c, ARG(0), name, sizeof name);
    narrow_copy(c, ARG(1), value, sizeof value);
    if (!env_set(name, ARG(1) ? value : NULL)) { set_error(c, 8); return 0; }
    return 1;
}
// EnumSystemLocalesA(callback, flags): the one installed locale, English (United Kingdom).
static uint32_t EnumSystemLocalesA_(Ctx *c) {
    uint32_t str = locale_str;
    if (!str) { str = locale_str = virtual_reserve(c, 16); put_str(c, str, "00000809"); }
    uint32_t fn = ARG(0);
    call_guest(c, fn, 1, &str);
    return 1;
}
// No console is attached to a GUI program.
static uint32_t no_console(Ctx *c) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
// Structured exceptions: the walk over fs:[0] that ntdll does (RtlDispatchException, RtlUnwind; same shape as Wine
// signal_i386.c call_seh_handlers, __regs_RtlUnwind). The handlers are the lifted msvcrt ones (__CxxFrameHandler
// 0x1080ace0, _except_handler3 0x1080ef06). rea/map/game.md "C++ exceptions".
#define SEH_END 0xffffffffu
// Handlers of the dispatcher's own frame {next, handler, frame being called}, pushed around each handler call. Only these
// two walks read them. msvcrt _UnwindNestedFrames 0x1080ac90 re-links the top of the chain above the target frame and
// _JumpToContinuation 0x1080ac4f pops it, so this frame has to be there.
#define SEH_RAISE 0xfffffff0u
#define SEH_UNWIND 0xffffffe0u
enum { EH_REC = 0x50, EH_CTX = 0x2cc, EH_MARK = 12, EH_CXX = 0xe06d7363 };
enum { EH_NONCONTINUABLE = 1, EH_UNWINDING = 2, EH_EXIT_UNWIND = 4, EH_NESTED = 0x10 };
enum { CTX_EDI = 0x9c, CTX_EAX = 0xb0, CTX_EBP = 0xb4, CTX_EIP = 0xb8, CTX_EFLAGS = 0xc0, CTX_ESP = 0xc4 };
static const uint8_t ctx_reg[6] = {EDI, ESI, EBX, EDX, ECX, EAX};
static int eh_log(void) { static int on = -1; if (on < 0) on = getenv("RN_EH") != NULL; return on; }
// The thrown C++ type: ThrowInfo.pCatchableTypeArray[0].pType->name, as in ".PAVR_Exception@@".
static const char *eh_name(Ctx *c, uint32_t rec) {
    if (ld(c, rec, 4) != EH_CXX || ld(c, rec + 16, 4) != 3) return "";
    uint32_t info = ld(c, rec + 28, 4);
    if (info < LOW || info >= c->memsz - 16) return "(rethrow)";
    return (const char *)c->mem + ld(c, ld(c, ld(c, info + 12, 4) + 4, 4) + 4, 4) + 8;
}
// One handler under the dispatcher's frame. A skipped call leaves the chain to the continuation that took over.
static uint32_t eh_call(Ctx *c, uint32_t mark, uint32_t kind, uint32_t frame, uint32_t rec, uint32_t ctx, uint32_t disp) {
    uint32_t a[4] = {rec, frame, ctx, disp}, fn = ld(c, frame + 4, 4), fs0 = c->fs;
    st(c, mark, ld(c, fs0, 4), 4);
    st(c, mark + 4, kind, 4);
    st(c, mark + 8, frame, 4);
    st(c, fs0, mark, 4);
    st(c, disp, 0, 4);
    c->df = 0;
    uint32_t r = call_guest_cdecl(c, fn, 4, a);
    if (eh_log()) rn_log("eh frame %08x handler %08x flags %x -> %u%s", frame, fn, ld(c, rec + 4, 4), r, c->skipped ? " skipped" : "");
    if (!c->halt && !c->skipped) st(c, fs0, ld(c, mark, 4), 4);
    return r;
}
// CONTEXT of the raise, for the handlers that read it (offsets of the i386 CONTEXT). sp = esp after the API returns.
static void eh_context(Ctx *c, uint32_t ctx, uint32_t ip, uint32_t sp) {
    memset(c->mem + ctx, 0, EH_CTX);
    st(c, ctx, 0x10007, 4);                 // CONTEXT_FULL
    st(c, ctx + 0x90, 0x3b, 4);             // SegFs, then Es, Ds, Cs, Ss: the values of 32-bit Windows
    st(c, ctx + 0x94, 0x23, 4);
    st(c, ctx + 0x98, 0x23, 4);
    st(c, ctx + 0xbc, 0x1b, 4);
    st(c, ctx + 0xc8, 0x23, 4);
    for (int k = 0; k < 6; k++) st(c, ctx + CTX_EDI + 4 * k, c->r[ctx_reg[k]], 4);
    st(c, ctx + CTX_EBP, c->r[EBP], 4);
    st(c, ctx + CTX_EIP, ip, 4);
    // Same layout as pushfd in tools/recomp/lift.py.
    st(c, ctx + CTX_EFLAGS, (uint32_t)c->cf | 2u | (uint32_t)c->pf << 2 | (uint32_t)c->af << 4 | (uint32_t)c->zf << 6 |
       (uint32_t)c->sf << 7 | 0x200u | (uint32_t)c->df << 10 | (uint32_t)c->of << 11 | c->eflx, 4);
    st(c, ctx + CTX_ESP, sp, 4);
}
// ExceptionContinueExecution: the CONTEXT, with what the handler changed, becomes the registers (Wine NtContinue).
// Returns EAX. A handler that moves Eip or Esp has no user in the game: it stops loud.
static uint32_t eh_continue(Ctx *c, uint32_t ctx, uint32_t ip, uint32_t sp, uint32_t esp0) {
    if (ld(c, ctx + CTX_EIP, 4) != ip || ld(c, ctx + CTX_ESP, 4) != sp) {
        c->halt_at = ip;
        rn_halt(c, "a handler moved the CONTEXT to eip %08x esp %08x", ld(c, ctx + CTX_EIP, 4), ld(c, ctx + CTX_ESP, 4));
        return 0;
    }
    for (int k = 0; k < 6; k++) c->r[ctx_reg[k]] = ld(c, ctx + CTX_EDI + 4 * k, 4);
    c->r[EBP] = ld(c, ctx + CTX_EBP, 4);
    uint32_t f = ld(c, ctx + CTX_EFLAGS, 4);
    c->cf = f & 1; c->pf = f >> 2 & 1; c->af = f >> 4 & 1; c->zf = f >> 6 & 1; c->sf = f >> 7 & 1; c->df = f >> 10 & 1; c->of = f >> 11 & 1;
    c->eflx = f & 0x240000u;
    c->r[ESP] = esp0;
    return c->r[EAX];
}
static uint32_t RaiseException_(Ctx *c) {
    // MSVC SetThreadName (0x406d1388, THREADNAME_INFO {0x1000, name, thread id, flags}): logged, then dispatched as usual
    // (the namer's __except catches it). The thread census compares these names with the oracle's.
    if (ARG(0) == 0x406d1388u && ARG(2) >= 3 && ld(c, ARG(3), 4) == 0x1000)
        rn_log("thread name %x: %.64s", ld(c, ARG(3) + 8, 4), G(ld(c, ARG(3) + 4, 4)));
    // A C++ throw (0xe06d7363): params {magic, object, ThrowInfo}; ThrowInfo+12 -> CatchableTypeArray, [1] -> the
    // most derived CatchableType, +4 -> TypeDescriptor, +8 -> its decorated name. Logged for every throw (first 200).
    if (ARG(0) == 0xe06d7363u && ARG(2) >= 3) {
        static int nthrow;
        uint32_t ti = ld(c, ARG(3) + 8, 4), cta = ti ? ld(c, ti + 12, 4) : 0, ct = cta ? ld(c, cta + 4, 4) : 0, td = ct ? ld(c, ct + 4, 4) : 0;
        uint32_t obj = ld(c, ARG(3) + 4, 4);
        if (nthrow++ < 200) rn_log("throw %s (object %08x) from %08x", td ? G(td + 8) : "?", obj, ld(c, c->r[ESP], 4));
        if (nthrow < 20) {   // the throwing call chain: stack words that are return addresses (a call ends just before them)
            char line[400]; int q = 0, k = 0;
            for (uint32_t s = c->r[ESP]; (uint64_t)s + 4 <= c->memsz && s < c->r[ESP] + 0x1000 && k < 14; s += 4) {
                uint32_t r = ld(c, s, 4);
                if (r < 0x401000u || image_of(r) < 0 || r + 8 > c->memsz) continue;
                if (c->mem[r - 5] != 0xe8 && c->mem[r - 2] != 0xff && c->mem[r - 3] != 0xff && c->mem[r - 6] != 0xff) continue;
                q += snprintf(line + q, sizeof line - q, " %08x", r); k++;
            }
            rn_log("  throw stack:%s", line);
        }
        if (obj && nthrow < 4) {
            char hx[3 * 96 + 1]; int q = 0;
            for (uint32_t k = 0; k < 96; k++) q += snprintf(hx + q, sizeof hx - q, "%02x ", c->mem[obj + k]);
            rn_log("  throw object bytes: %s", hx);
        }
        // Strings the object points to (exception messages, file names), up to two levels: what the game reports.
        for (uint32_t k = 0; obj && k < 16 && nthrow < 200; k++) {
            uint32_t p = ld(c, obj + 4 * k, 4);
            for (int lv = 0; lv < 2 && p > 0x10000 && p < c->memsz - 64; lv++) {
                const char *s = G(p); int n = 0;
                while (n < 60 && s[n] >= 32 && s[n] < 127) n++;
                if (n >= 4 && !s[n]) { rn_log("  throw object +%u: \"%s\"", 4 * k, s); break; }
                p = ld(c, p, 4);
            }
        }
    }
    if (rn_trace()) { rn_log("RaiseException %08x", ARG(0)); rn_backtrace(c); }
    else if (eh_log()) {   // RN_EH: who raised the first ones, and any R_MemoryFile on the stack (rlmfc 0x1000d310: +2 data,
        static int bt;     // +6 size, +0x16 mode 1 = in memory, +0x37 stream, +0x3b position)
        if (bt++ < 3) {
            rn_backtrace(c);
            for (uint32_t a = c->r[ESP]; a < c->r[ESP] + 0x400; a += 4) {
                uint32_t p = ld(c, a, 4);
                if (p < 0x10000 || p + 0x40 > c->memsz) continue;
                uint32_t size = ld(c, p + 6, 4), pos = ld(c, p + 0x3b, 4), mode = ld(c, p + 0x16, 4), data = ld(c, p + 2, 4);
                if (size < 4096 || size > (256u << 20) || pos > size + 64 || mode > 4) continue;
                char hex[200] = "";
                if (mode == 1 && data > 0x10000 && (uint64_t)data + pos + 32 <= c->memsz)
                    for (int k = -16; k < 32; k++) snprintf(hex + strlen(hex), sizeof hex - strlen(hex), "%02x%s", c->mem[data + pos + k], k == -1 ? "|" : "");
                rn_log("eh memfile? [%08x]=%08x size %u pos %u mode %u data %08x stream %08x bytes %s", a, p, size, pos, mode, data, ld(c, p + 0x37, 4), hex);
            }
        }
    }
    uint32_t code = ARG(0), flags = ARG(1), n = ARG(2) > 15 ? 15 : ARG(2), args = ARG(3), ip = ld(c, c->r[ESP], 4);
    uint32_t esp0 = c->r[ESP], sp = esp0 + 20, fs0 = c->fs;
    uint32_t mark = (esp0 - EH_MARK) & ~3u, disp = mark - 4, rec = disp - EH_REC, ctx = rec - EH_CTX;
    memset(c->mem + rec, 0, EH_REC);
    st(c, rec, code, 4);
    st(c, rec + 4, flags & EH_NONCONTINUABLE, 4);
    st(c, rec + 12, ip, 4);
    st(c, rec + 16, n, 4);
    for (uint32_t k = 0; k < n; k++) st(c, rec + 20 + 4 * k, ld(c, args + 4 * k, 4), 4);
    eh_context(c, ctx, ip, sp);
    if (eh_log()) rn_log("raise %08x %s ip %08x esp %08x", code, eh_name(c, rec), ip, esp0);
    c->r[ESP] = ctx & ~15u;
    uint32_t nested = 0;
    for (uint32_t frame = ld(c, fs0, 4); frame != SEH_END; frame = ld(c, frame, 4)) {
        uint32_t fn = ld(c, frame + 4, 4);
        if (fn == SEH_UNWIND) continue;     // Wine unwind_handler outside an unwind: ExceptionContinueSearch
        if (fn == SEH_RAISE) {              // a handler of an outer dispatch raised: Wine raise_handler, ExceptionNestedException
            uint32_t was = ld(c, frame + 8, 4);
            if (nested < was) nested = was;
            st(c, rec + 4, ld(c, rec + 4, 4) | EH_NESTED, 4);
            continue;
        }
        uint32_t r = eh_call(c, mark, SEH_RAISE, frame, rec, ctx, disp);
        if (c->halt || c->skipped) return 0;
        if (frame == nested) { nested = 0; st(c, rec + 4, ld(c, rec + 4, 4) & ~(uint32_t)EH_NESTED, 4); }
        if (r == 0) {
            if (ld(c, rec + 4, 4) & EH_NONCONTINUABLE) { rn_halt(c, "exception %08x %s: a handler continued a noncontinuable", code, eh_name(c, rec)); return 0; }
            return eh_continue(c, ctx, ip, sp, esp0);
        }
        if (r != 1) { c->halt_at = ip; rn_halt(c, "exception %08x: handler of frame %08x answered %u", code, frame, r); return 0; }
    }
    c->halt_at = ip;
    rn_halt(c, "unhandled exception %08x %s", code, eh_name(c, rec));
    return 0;
}
// tools/recomp/patches.py MID_HOOKS[0xe79796]: the static CRT longjmp's final `jmp [jmp_buf+0x14]` returns past host frames
// like a continuation after RtlUnwind_, also when the SEH chain was unchanged and RtlUnwind was never called.
// A longjmp to 0x5d5f7a is a Lua 5.1 error caught by luaD_rawrunprotected 0x5d5f50 (setjmp at 0x5d5f75, thrown by
// luaD_throw 0x5d5e10). The game drops the message; log it. jmp_buf[0] = saved ebp of 0x5d5f50: L = [ebp+8], the
// lua_longjmp status = [ebp-4] (2 RUN, 3 SYNTAX, 4 MEM, 5 ERR). L->top = [L+8] (0x5d5dc0), TValue = 8 bytes {value,
// tt}, tt 4 = string; TString len at +0xc, chars at +0x10 (luaS_newlstr 0x5df76b/0x5df779).
static void lua_error_log(Ctx *c, uint32_t jb) {
    static int n;
    if (ld(c, jb + 0x14, 4) != 0x005d5f7au || n >= 64) return;
    uint32_t bp = ld(c, jb, 4), L = ld(c, bp + 8, 4), top = ld(c, L + 8, 4);
    uint32_t tt = ld(c, top - 4, 4), ts = ld(c, top - 8, 4);
    char msg[241] = "(not a string)";
    if (tt == 4 && ts) {
        uint32_t len = ld(c, ts + 0xc, 4), k;
        for (k = 0; k < len && k < sizeof msg - 1; k++) { uint8_t ch = (uint8_t)ld(c, ts + 0x10 + k, 1); msg[k] = ch >= 32 && ch < 127 ? (char)ch : '.'; }
        msg[k] = 0;
    }
    n++;
    rn_log("lua error #%d status %u (L %08x): %s", n, ld(c, bp - 4, 4), L, msg);
}
void rn_longjmp_uw(Ctx *c) { c->uw = 1; lua_error_log(c, c->r[EDX]); }

static uint32_t RtlUnwind_(Ctx *c) {
    uint32_t target = ARG(0), tip = ARG(1), rec = ARG(2), retval = ARG(3), ip = ld(c, c->r[ESP], 4);
    uint32_t esp0 = c->r[ESP], fs0 = c->fs;
    // Every caller resumes right after its call: _UnwindNestedFrames 0x1080acb9, _global_unwind2 0x1080ee18.
    if (tip && tip != ip) { c->halt_at = ip; rn_halt(c, "RtlUnwind resumes at %08x, not at its return %08x", tip, ip); return 0; }
    uint32_t disp = esp0 - 4, own = disp - EH_REC, ctx = own - EH_CTX, mark = (ctx - EH_MARK) & ~3u;
    c->uw = 1;                              // from here on a continuation can return past host frames
    if (!rec) {
        rec = own;
        memset(c->mem + rec, 0, EH_REC);
        st(c, rec, 0xc0000027, 4);          // STATUS_UNWIND
        st(c, rec + 12, ip, 4);
    }
    st(c, rec + 4, ld(c, rec + 4, 4) | EH_UNWINDING | (target ? 0 : EH_EXIT_UNWIND), 4);
    eh_context(c, ctx, ip, esp0 + 20);
    c->r[ESP] = mark & ~15u;
    uint32_t frame = ld(c, fs0, 4);
    while (frame != SEH_END && frame != target) {
        uint32_t fn = ld(c, frame + 4, 4);
        if (fn == SEH_UNWIND) frame = ld(c, frame + 8, 4);      // Wine unwind_handler: ExceptionCollidedUnwind, the frame the outer unwind was calling
        else if (fn != SEH_RAISE) {                             // raise_handler answers ExceptionContinueSearch in an unwind
            uint32_t r = eh_call(c, mark, SEH_UNWIND, frame, rec, ctx, disp);
            if (c->halt || c->skipped) return 0;
            // ExceptionCollidedUnwind: msvcrt _local_unwind2's own handler 0x1080ee38 answers it with its frame in *disp 0x1080ee52.
            if (r == 3) frame = ld(c, disp, 4);
            else if (r != 1) { c->halt_at = ip; rn_halt(c, "RtlUnwind: handler of frame %08x answered %u", frame, r); return 0; }
        }
        frame = ld(c, frame, 4);
        st(c, fs0, frame, 4);
    }
    c->r[ESP] = esp0;
    return retval;
}
static uint32_t UnhandledExceptionFilter_(Ctx *c) {
    uint32_t rec = ld(c, ARG(0), 4);
    c->halt_at = ld(c, rec + 12, 4);
    // Who asked for it: `at` alone is the C runtime's abort() for every bad free. The field report carries this line.
    char from[80] = "";
    uint32_t hi = ld(c, c->fs + 4, 4);
    int n = 0;
    for (uint32_t a = c->r[ESP]; a + 4 <= hi && n < 7; a += 4) {
        uint32_t v = ld(c, a, 4);
        if (v < 0x401006 || v >= 0x18e0000 || image_of(v) < 0) continue;       // mafia2.exe code
        const uint8_t *p = c->mem + v;                                          // after a call: e8 rel32, ff /2 reg or [reg+disp8]
        if (p[-5] == 0xe8 || (p[-2] == 0xff && (p[-1] & 0x38) == 0x10) || (p[-3] == 0xff && (p[-2] & 0x38) == 0x10))
            n += 1, snprintf(from + strlen(from), sizeof from - strlen(from), " %x", v);
    }
    rn_halt(c, "UnhandledExceptionFilter: exception %08x%s%s from%s", ld(c, rec, 4), *eh_name(c, rec) ? " " : "", eh_name(c, rec), from);
    return 0;
}
static uint32_t TerminateProcess_(Ctx *c) { rn_halt(c, "TerminateProcess(%u): the game quit", ARG(1)); return 0; }
// CreateFileW: the UTF-16 name narrowed (game paths are ASCII).
static uint32_t CreateFileW_(Ctx *c) {
    uint32_t w = ARG(0), k = 0;
    char name[512];
    for (uint16_t ch; (ch = (uint16_t)ld(c, w + 2 * k, 2)) && k < sizeof name - 1; k++) {
        if (ch > 0x7f) { rn_log("win32: CreateFileW non-ASCII char U+%04x", ch); set_error(c, ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
        name[k] = (char)ch;
    }
    name[k] = 0;
    return create_file(c, name);
}
// ---- W and Ex forms the VS2015+ CRTs of common.dll and Galaxy.dll call (GOG target) ----
// LOAD_LIBRARY_SEARCH_* (0x100..0x1000): Windows 7 with KB2533623, which the profile has (it also adds AddDllDirectory,
// host/nt6.c `declared`); XP answers ERROR_INVALID_PARAMETER.
static uint32_t load_flags_ok(void) { return rn_winver >= 0x0600 ? 0x1f08u : 8u; }
// LOAD_LIBRARY_SEARCH_SYSTEM32 alone: a system DLL or API set, never the game folder.
static uint32_t load_system32(Ctx *c, const char *name) {
    uint32_t h = module_handle(name);
    if (!h) { rn_log("LoadLibraryEx(%s, SEARCH_SYSTEM32) -> not found", name); set_error(c, 126); }
    return h;
}
// LoadLibraryExW(name, file, flags): 0 and LOAD_WITH_ALTERED_SEARCH_PATH (8) load like LoadLibraryA. This XP loader has
// no LOAD_LIBRARY_SEARCH_* flags (KB2533623): ERROR_INVALID_PARAMETER, and the CRT's module lookup retries without them.
static uint32_t LoadLibraryExW_(Ctx *c) {
    uint32_t flags = ARG(2);
    if (flags & 0x22) { rn_halt(c, "LoadLibraryExW as a data file (flags %#x)", flags); return 0; }
    if (flags & ~load_flags_ok()) { set_error(c, 87); return 0; }
    uint32_t saved, a = narrow_arg(c, 0, &saved), r = (flags & 0x1f00) == 0x800 ? load_system32(c, G(ARG(0))) : LoadLibraryA_(c);
    restore_arg(c, 0, a, saved);
    return r;
}
// LoadLibraryExA: an XP kernel32 export. Galaxy's curl Curl_load_library (0x11218b20) asks GetProcAddress for it and,
// with no AddDllDirectory (Win7 KB2533623), loads %SystemRoot%\system32\<dll> with LOAD_WITH_ALTERED_SEARCH_PATH (8).
static uint32_t LoadLibraryExA_(Ctx *c) {
    uint32_t flags = ARG(2);
    if (flags & 0x22) { rn_halt(c, "LoadLibraryExA as a data file (flags %#x)", flags); return 0; }
    if (flags & ~load_flags_ok()) { set_error(c, 87); return 0; }
    if ((flags & 0x1f00) == 0x800) return load_system32(c, G(ARG(0)));
    return LoadLibraryA_(c);
}
// secur32!InitSecurityInterfaceA: the SSPI dispatch table (sspi.h SecurityFunctionTableA, version 1 as on XP). Galaxy's curl
// Curl_sspi_global_init (0x111fbee9..0x111fbf1d, objdump) loads secur32.dll, calls this and fails curl_global_init with
// CURLE_FAILED_INIT when it is missing, which Galaxy throws as RuntimeError (port run p6). Wine oracle o5 #16653-16654:
// GetProcAddress(secur32, "InitSecurityInterfaceA") then the call, non-NULL. Each slot is the secur32 export of that name;
// an entry the host does not implement halts as a missing API when the game first calls it (the oracle shows none before
// the first Present: table calls bypass +relay, so that is UNKNOWN, not proof of none).
static uint32_t secur_table;                  // InitSecurityInterfaceA's guest table (file scope: the snapshot keeps it)
static uint32_t InitSecurityInterfaceA_(Ctx *c) {
    static const char *const slot[] = {"EnumerateSecurityPackagesA", "QueryCredentialsAttributesA",
        "AcquireCredentialsHandleA", "FreeCredentialsHandle", 0, "InitializeSecurityContextA", "AcceptSecurityContext",
        "CompleteAuthToken", "DeleteSecurityContext", "ApplyControlToken", "QueryContextAttributesA",
        "ImpersonateSecurityContext", "RevertSecurityContext", "MakeSignature", "VerifySignature", "FreeContextBuffer",
        "QuerySecurityPackageInfoA", "SealMessage", "UnsealMessage", "ExportSecurityContext", "ImportSecurityContextA",
        "AddCredentialsA", 0, "QuerySecurityContextToken", "EncryptMessage", "DecryptMessage"};
    if (secur_table) return secur_table;
    uint32_t n = sizeof slot / sizeof slot[0], t = guest_alloc(4 * (n + 1));
    st(c, t, 1, 4);                                               // SECURITY_SUPPORT_PROVIDER_INTERFACE_VERSION
    for (uint32_t k = 0; k < n; k++) if (slot[k]) st(c, t + 4 + 4 * k, host_addr_of("secur32.dll", slot[k]), 4);
    return secur_table = t;
}
static uint32_t GetModuleHandleExW_(Ctx *c) {
    if ((ARG(0) & 4) || !ARG(1)) return GetModuleHandleExA_(c);          // FROM_ADDRESS: arg 1 is an address
    uint32_t saved, a = narrow_arg(c, 1, &saved), r = GetModuleHandleExA_(c);
    restore_arg(c, 1, a, saved);
    return r;
}
static uint32_t AreFileApisANSI_(Ctx *c) { (void)c; return 1; }
// An A function taking a name in arg k: its W twin on the narrowed name.
static uint32_t name_w(Ctx *c, HostFn fa, int k) {
    uint32_t saved, a = narrow_arg(c, k, &saved), r = fa(c);
    restore_arg(c, k, a, saved);
    return r;
}
static uint32_t GetFileAttributesW_(Ctx *c) { return name_w(c, GetFileAttributesA_, 0); }
static uint32_t GetFileAttributesExW_(Ctx *c) { return name_w(c, GetFileAttributesExA_, 0); }
static uint32_t SetCurrentDirectoryW_(Ctx *c) { return name_w(c, SetCurrentDirectoryA_, 0); }
static uint32_t CreateDirectoryW_(Ctx *c) { return name_w(c, CreateDirectoryA_, 0); }
static uint32_t name2_w(Ctx *c, HostFn fa) {
    uint32_t s0, s1, a0 = narrow_arg(c, 0, &s0), a1 = narrow_arg(c, 1, &s1), r = fa(c);
    restore_arg(c, 1, a1, s1);
    restore_arg(c, 0, a0, s0);
    return r;
}
static uint32_t DeleteFileW_(Ctx *c) { return name_w(c, DeleteFileA_, 0); }
static uint32_t RemoveDirectoryW_(Ctx *c) { return name_w(c, RemoveDirectoryA_, 0); }
static uint32_t CopyFileW_(Ctx *c) { return name2_w(c, CopyFileA_); }
static uint32_t MoveFileW_(Ctx *c) { return name2_w(c, MoveFileA_); }
static uint32_t MoveFileExW_(Ctx *c) { return name2_w(c, MoveFileExA_); }
static uint32_t GetDiskFreeSpaceExW_(Ctx *c) { return name_w(c, GetDiskFreeSpaceExA_, 0); }
static uint32_t GetEnvironmentVariableW_(Ctx *c) {
    uint32_t saved, a = narrow_arg(c, 0, &saved), r = call_out_w(c, GetEnvironmentVariableA_, 1, 2);
    restore_arg(c, 0, a, saved);
    return r;
}
// GetDriveType: drive C: is this PC's one fixed disk; any other root does not exist.
static uint32_t drive_type(const char *root) {
    if (!root || !*root || ((root[0] == 'C' || root[0] == 'c') && root[1] == ':')) return 3;     // DRIVE_FIXED
    return 1;                                                                                    // DRIVE_NO_ROOT_DIR
}
static uint32_t GetDriveTypeA_(Ctx *c) { return drive_type(ARG(0) ? G(ARG(0)) : NULL); }
static uint32_t GetDriveTypeW_(Ctx *c) { return name_w(c, GetDriveTypeA_, 0); }
// SetFilePointerEx(h, LARGE_INTEGER distance (two dwords), LARGE_INTEGER *newpos, method).
static uint32_t SetFilePointerEx_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    int64_t dist = (int64_t)((uint64_t)ARG(2) << 32 | ARG(1));
    uint32_t out = ARG(3), how = ARG(4);
    if (!h || h->kind != H_FILE) { set_error(c, ERROR_INVALID_HANDLE); return 0; }
    if (how > 2) { set_error(c, 87); return 0; }
    int64_t to = (how == 0 ? 0 : how == 1 ? (int64_t)h->pos : (int64_t)gf_size(h->gf)) + dist;
    if (to < 0) { set_error(c, 131); return 0; }                         // ERROR_NEGATIVE_SEEK
    if (to > 0xffffffffll) { rn_halt(c, "SetFilePointerEx beyond 4 GB"); return 0; }
    h->pos = (uint32_t)to;
    if (out) { st(c, out, h->pos, 4); st(c, out + 4, 0, 4); }
    return 1;
}
// FindFirstFileExA(name, level, data, op, filter, flags): FindExInfoStandard (0) and FindExInfoBasic (1, no short name);
// FindExSearchNameMatch (0) and LimitToDirectories (1, advisory: Windows may return files too).
static uint32_t FindFirstFileExA_(Ctx *c) {
    if (ARG(1) > 1 || ARG(3) > 1 || ARG(4)) { set_error(c, 87); return INVALID_HANDLE; }
    uint32_t slot = c->r[ESP] + 8, level = ARG(1);
    st(c, slot, ARG(2), 4);                                           // FindFirstFileA(name, data)
    uint32_t h = FindFirstFileA_(c);
    st(c, slot, level, 4);
    return h;
}
// WIN32_FIND_DATAW: the A layout up to cFileName (44), then WCHAR cFileName[260] and cAlternateFileName[14].
static void find_data_w(Ctx *c, uint32_t w, uint32_t a) {
    memcpy(G(w), G(a), 44);
    widen_into(c, w + 44, G(a + 44), 260);
    widen_into(c, w + 564, G(a + 304), 14);
}
static uint32_t find_w(Ctx *c, HostFn fa, int kd) {
    uint32_t wd = ARG(kd), tmp = guest_alloc(320);
    st(c, c->r[ESP] + 4 + 4 * kd, tmp, 4);
    uint32_t r = fa(c);
    st(c, c->r[ESP] + 4 + 4 * kd, wd, 4);
    if (r && r != INVALID_HANDLE) find_data_w(c, wd, tmp);
    guest_free(tmp);
    return r;
}
static uint32_t FindFirstFileW_(Ctx *c) {
    uint32_t saved, a = narrow_arg(c, 0, &saved), r = find_w(c, FindFirstFileA_, 1);
    restore_arg(c, 0, a, saved);
    return r;
}
static uint32_t FindFirstFileExW_(Ctx *c) {
    uint32_t saved, a = narrow_arg(c, 0, &saved), r = find_w(c, FindFirstFileExA_, 2);
    restore_arg(c, 0, a, saved);
    return r;
}
static uint32_t FindNextFileW_(Ctx *c) { return find_w(c, FindNextFileA_, 1); }
// SHGetFolderPathW(hwnd, csidl, token, flags, path): the A answer, widened into the MAX_PATH buffer.
static uint32_t SHGetFolderPathW_(Ctx *c) {
    uint32_t out = ARG(4), tmp = guest_alloc(260);
    st(c, c->r[ESP] + 20, tmp, 4);
    uint32_t r = SHGetFolderPathA_(c);
    st(c, c->r[ESP] + 20, out, 4);
    if (!r) widen_into(c, out, G(tmp), 260);
    guest_free(tmp);
    return r;
}

// Serial ports and modems: this PC has none. Handles to them can never be opened.
static uint32_t no_comm(Ctx *c) { set_error(c, ERROR_INVALID_HANDLE); return 0; }

// ole32: COM is initialized; no in-process server is registered on this PC (the game's CoCreateInstance calls test
// optional interfaces: sndmfc 0x10301590 the DirectSound private property set).
// Per thread: how many initializations are open and in which model (COINIT_APARTMENTTHREADED 2, MULTITHREADED 0).
// The first is S_OK, a nested one in the same model S_FALSE, another model RPC_E_CHANGED_MODE; each success needs its
// CoUninitialize. mafia2.exe 0x00450d1f (NT 6 only, Capstone) calls CoInitializeEx(0, 2), takes S_OK or S_FALSE, then
// CoUninitialize.
static struct { uint32_t tid; int n, mode; } com_init[64];
static int com_slot(Ctx *c, int make) {
    uint32_t t = ld(c, c->fs + 0x24, 4);
    int free_k = -1;
    for (int k = 0; k < 64; k++) { if (com_init[k].n && com_init[k].tid == t) return k; if (!com_init[k].n && free_k < 0) free_k = k; }
    if (make && free_k >= 0) { com_init[free_k].tid = t; com_init[free_k].n = 0; }
    return make ? free_k : -1;
}
static uint32_t co_init(Ctx *c, uint32_t model) {
    int k = com_slot(c, 1);
    if (k < 0) { rn_halt(c, "CoInitializeEx: more than 64 COM threads"); return 0x8000ffffu; }
    if (com_init[k].n && com_init[k].mode != (int)(model & 2)) return 0x80010106u;     // RPC_E_CHANGED_MODE
    com_init[k].mode = (int)(model & 2);
    return com_init[k].n++ ? 1u : 0u;
}
static uint32_t CoInitialize_(Ctx *c) { if (ARG(0)) return 0x80070057u; return co_init(c, 2); }
static uint32_t CoInitializeEx_(Ctx *c) { if (ARG(0)) return 0x80070057u; return co_init(c, ARG(1)); }
static uint32_t CoUninitialize_(Ctx *c) { int k = com_slot(c, 0); if (k >= 0) com_init[k].n--; return 0; }
extern int dsound_cocreate(Ctx *c, uint32_t clsid, uint32_t iid, uint32_t out_p);
static uint32_t CoCreateInstance_(Ctx *c) {
    uint32_t g = ARG(0);
    if (ARG(4) && dsound_cocreate(c, g, ARG(3), ARG(4))) return 0;      // CLSID_DirectSound: host/dsound.c
    rn_log("CoCreateInstance({%08x-%04x-%04x-...}) -> REGDB_E_CLASSNOTREG", ld(c, g, 4), ld(c, g + 4, 2), ld(c, g + 6, 2));
    if (ARG(4)) st(c, ARG(4), 0, 4);
    return 0x80040154u;
}
// ============================ the calls the sweep found unimplemented ============================
// tools/iat_sweep.py lists every import of mafia2.exe and the nine guest images that has no entry in these tables; each
// one is a call that halts `missing API <dll>!<name>` the first time the guest reaches it. These are the ones with a
// documented Windows answer a single-player PC gives. What is deliberately NOT here (CreateProcess, CreatePipe, acm*,
// waveOut*, D3DXCompileShader) either spawns a process the port cannot have or needs a device that must really render;
// those keep halting with their own name (`census/FULLGAME_15CH_SWEEP.md`).

// GetVolumeInformationA(root, name, nameLen, serial*, maxComp*, flags*, fsName, fsNameLen): one fixed volume C:.
static uint32_t GetVolumeInformationA_(Ctx *c) {
    const char *root = ARG(0) ? (const char *)G(ARG(0)) : "C:\\";
    if (root[0] && root[1] == ':' && (root[0] | 0x20) != 'c') { set_error(c, 15); return 0; }   // ERROR_INVALID_DRIVE
    static const char name[] = "MAFIA2", fs[] = "NTFS";
    uint32_t nb = ARG(1), ns = ARG(2), fb = ARG(6), fsn = ARG(7);
    if (nb && ns) snprintf((char *)G(nb), ns, "%s", name);
    if (fb && fsn) snprintf((char *)G(fb), fsn, "%s", fs);
    if (ARG(3)) st(c, ARG(3), 0x1a2b3c4du, 4);       // volume serial
    if (ARG(4)) st(c, ARG(4), 255, 4);               // maximum component length of NTFS
    if (ARG(5)) st(c, ARG(5), 0x00000003u, 4);       // FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES
    return 1;
}
// SearchPathA(path, file, ext, bufLen, buf, filePart*): the game folder first (host/files.c), then the Windows folders.
static uint32_t SearchPathA_(Ctx *c) {
    char nm[260], buf[260];
    if (!ARG(1)) { set_error(c, 2); return 0; }                    // ERROR_FILE_NOT_FOUND
    snprintf(nm, sizeof nm, "%s", (const char *)G(ARG(1)));
    const char *ext = ARG(2) ? (const char *)G(ARG(2)) : NULL;
    if (ext && *ext && !strrchr(nm, '.')) snprintf(nm + strlen(nm), sizeof nm - strlen(nm), ".%s", ext);
    static const char *const dirs[] = {"", "C:\\Windows\\System32\\", "C:\\Windows\\", "C:\\Windows\\System\\", NULL};
    int found = -1;
    for (int k = 0; dirs[k] && found < 0; k++) {
        snprintf(buf, sizeof buf, "%s%s", dirs[k], nm);
        if (!dirs[k][0]) found = gf_stat(buf) == 0 ? 0 : -1;
        else {                                                       // outside the install folder: only the name matters
            static const char *const sys[] = {"kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "winmm.dll",
                "d3d9.dll", "dinput8.dll", "dsound.dll", "ole32.dll", "shell32.dll", "version.dll", NULL};
            for (int j = 0; sys[j]; j++) if (!strcasecmp(nm, sys[j])) found = 0;
        }
    }
    if (found < 0) { set_error(c, 2); return 0; }
    uint32_t len = (uint32_t)strlen(buf);
    if (ARG(3) <= len) { set_error(c, 122); return (uint32_t)(len + 1); }   // ERROR_INSUFFICIENT_BUFFER
    memcpy(G(ARG(4)), buf, len + 1);
    if (ARG(5)) st(c, ARG(5), ARG(4) + (uint32_t)(strlen(buf) - strlen(nm)), 4);
    return len;
}
// GetProcessTimes(h, create*, exit*, kernel*, user*) and GetExitCodeProcess(h, out*): this process only.
static uint32_t proc_ok(Ctx *c, uint32_t h) {
    if (h == 0xffffffffu || h == GetCurrentProcessId_(c)) return 1;
    set_error(c, 6);                                                // ERROR_INVALID_HANDLE
    return 0;
}
static uint32_t GetProcessTimes_(Ctx *c) {
    if (!proc_ok(c, ARG(0))) return 0;
    uint32_t t = (uint32_t)time(NULL);
    uint64_t ft = ((uint64_t)(t + 11644473600ull)) * 10000000ull;    // 1601 -> now, in 100 ns ticks
    for (int k = 0; k < 4; k++) { st(c, ARG(1 + k), (uint32_t)ft, 4); st(c, ARG(1 + k) + 4, (uint32_t)(ft >> 32), 4); }
    return 1;
}
static uint32_t GetExitCodeProcess_(Ctx *c) {
    if (!proc_ok(c, ARG(0))) return 0;
    st(c, ARG(1), 259, 4);                                          // STILL_ACTIVE
    return 1;
}
// OpenProcess(access, inherit, pid): the port has one process and no way to hand out a second handle to it; Windows
// itself refuses with ERROR_ACCESS_DENIED when the caller may not have one, and no game path needs more.
static uint32_t OpenProcess_(Ctx *c) { (void)c; set_error(c, 5); return 0; }
// The port cannot spawn processes. CreateProcessA sites 0xed240d/0xed257d/0xed43aa and the CRT's _popen pipe
// (CreatePipe 0xed366e, 4 pushes) and _wsystem/_spawn (CreateProcessW 0x18776f7, STARTUPINFOW.cb inline) all
// test the failure (test eax,eax -> GetLastError -> HRESULT), so the honest Windows-without-the-target answer
// is ERROR_FILE_NOT_FOUND, not a halt (census/FULLGAME_15CH_SWEEP.md, "still missing" -> implemented).
static uint32_t spawn_fail(Ctx *c, const char *what) {
    static int once;
    if (!once) { once = 1; rn_log("spawn: %s not attempted (the port has one process)", what); }
    set_error(c, 2);                                                // ERROR_FILE_NOT_FOUND
    return 0;
}
static uint32_t CreateProcessA_(Ctx *c) { return spawn_fail(c, ARG(0) ? (const char *)G(ARG(0)) : "CreateProcessA"); }
static uint32_t CreateProcessW_(Ctx *c) { (void)c; return spawn_fail(c, "CreateProcessW"); }
static uint32_t CreatePipe_(Ctx *c) { (void)c; return spawn_fail(c, "CreatePipe"); }
// OpenFile(name, reopen*, style) is the 16-bit-era open. It hands back a real host file handle, so the lifted CRT's
// _lread/_llseek/_lclose (ReadFile/SetFilePointer/CloseHandle) work on it; creating is CreateFileA's job here.
static uint32_t OpenFile_(Ctx *c) {
    const char *nm = (const char *)G(ARG(0));
    int id = gf_stat(nm) == 0 ? gf_open(nm) : -1;
    if (id < 0) { set_error(c, id == -3 ? 5 : 2); return 0xffffffffu; }   // HFILE_ERROR: ERROR_ACCESS_DENIED / FILE_NOT_FOUND
    uint32_t h = new_handle(H_FILE);
    if (!h) { gf_close(id); set_error(c, 8); return 0xffffffffu; }
    get_handle(h)->gf = id;
    snprintf(get_handle(h)->path, sizeof get_handle(h)->path, "%s", nm);
    if (rn_trace()) rn_log("OpenFile %s -> %x", nm, h);
    return h;
}
// HeapValidate / HeapWalk: this host's heap never corrupts (every block is checked on free), and the debug walk that
// PhysXCore's assert path performs has no entry list to report, so it ends immediately.
static uint32_t HeapValidate_(Ctx *c) { (void)c; return 1; }
static uint32_t HeapWalk_(Ctx *c) { (void)c; return 0; }

// RegOpenKeyExW / RegQueryValueExW over the same ANSI hive (reg_load) the A functions use: the name is narrowed
// (narrow_z) and a REG_SZ value is widened back, which is what Windows returns for a string on a UTF-16 call.
static const char *key_path_w(Ctx *c, uint32_t hkey, uint32_t subw, char *out, size_t n) {
    char sub[512];
    narrow_z(c, subw, sub, sizeof sub);
    if (hkey >= 0x80000000u && hkey <= 0x80000003u) snprintf(out, n, "%s", hives[hkey - 0x80000000u]);
    else {
        Handle *h = get_handle(hkey);
        if (!h || h->kind != H_KEY) return NULL;
        snprintf(out, n, "%s", h->path);
    }
    if (*sub) snprintf(out + strlen(out), n - strlen(out), "\\%s", sub);
    return out;
}
static uint32_t RegOpenKeyExW_(Ctx *c) {
    char path[512];
    reg_load();
    if (!key_path_w(c, ARG(0), ARG(1), path, sizeof path)) return ERROR_INVALID_HANDLE;
    int exists = !strchr(path, '\\') || key_index(path) >= 0;
    if (!exists) { set_error(c, ERROR_FILE_NOT_FOUND); return ERROR_FILE_NOT_FOUND; }
    if (ARG(4)) { uint32_t s = key_handle(c, path, ARG(4)); if (s) return s; }
    return 0;
}
static uint32_t RegQueryValueExW_(Ctx *c) {
    char path[512], name[512];
    reg_load();
    narrow_z(c, ARG(1), name, sizeof name);
    if (!key_path(c, ARG(0), 0, path, sizeof path)) return ERROR_INVALID_HANDLE;
    RegValue *v = value_find(path, name);
    if (!v) return ERROR_FILE_NOT_FOUND;
    if (ARG(3)) st(c, ARG(3), v->type, 4);
    int text = v->type == 1 || v->type == 2;                          // REG_SZ / REG_EXPAND_SZ
    uint32_t need = v->len;
    if (text) { uint32_t nch = v->len; while (nch && v->data[nch - 1] == 0) nch--; need = 2 * (nch + 1); }
    if (!ARG(5)) return 0;
    uint32_t room = ld(c, ARG(5), 4);
    st(c, ARG(5), need, 4);
    if (!ARG(4)) return 0;
    if (room < need) return ERROR_MORE_DATA;
    if (text) {
        uint32_t nch = need / 2 - 1;
        for (uint32_t k = 0; k < nch; k++) st(c, ARG(4) + 2 * k, to_wide(v->data[k]), 2);
        st(c, ARG(4) + 2 * nch, 0, 2);
    } else memcpy(G(ARG(4)), v->data, v->len);
    return 0;
}
// CryptoAPI on a machine with no key container: every call fails the way Windows does (NTE_NO_KEY), which is the answer
// the CEG gate that used to sign packets already gets from the patched code itself (tools/recomp/patches.py).
static uint32_t CryptNoKey_(Ctx *c) { (void)c; set_error(c, 0x8009000du); return 0; }   // NTE_NO_KEY

// ole32 / oleaut32: the COM memory and BSTR rules the shell helpers in this file already assume.
static uint32_t CoTaskMemFree_(Ctx *c) { if (ARG(0)) guest_free(ARG(0)); return 0; }
// PropVariantClear: VT_EMPTY with the value zeroed; the variants this port produces hold no owned resource.
static uint32_t PropVariantClear_(Ctx *c) { memset(G(ARG(0)), 0, 16); return 0; }   // PROPVARIANT is 16 bytes on x86
static uint32_t CoSetProxyBlanket_(Ctx *c) { (void)c; return 0; }     // S_OK: one process, no proxy
// CLSIDFromString("{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}", GUID*) and StringFromGUID2(GUID*, buf, cch).
static uint32_t CLSIDFromString_(Ctx *c) {
    const char *s = (const char *)G(ARG(0));
    unsigned a = 0, b = 0, cc = 0, d0 = 0, d1 = 0;
    unsigned e[8] = {0};
    if (!s || sscanf(s, "{%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x%2x%2x}", &a, &b, &cc, &d0, &d1,
                     &e[0], &e[1], &e[2], &e[3], &e[4], &e[5], &e[6], &e[7]) != 13) {
        set_error(c, 0x80070057u);                                   // E_INVALIDARG
        return 0x80070057u;
    }
    uint32_t g = ARG(1);
    st(c, g, a, 4); st(c, g + 4, b, 2); st(c, g + 6, cc, 2);
    st(c, g + 8, d0, 1); st(c, g + 9, d1, 1);
    for (int k = 0; k < 8; k++) st(c, g + 10 + k, e[k], 1);
    return 0;
}
static uint32_t StringFromGUID2_(Ctx *c) {
    if (ARG(2) < 39) return 0;
    char buf[40];
    int n = snprintf(buf, sizeof buf, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", ld(c, ARG(0), 4),
                     ld(c, ARG(0) + 4, 2), ld(c, ARG(0) + 6, 2), ld(c, ARG(0) + 8, 2), ld(c, ARG(0) + 9, 1),
                     ld(c, ARG(0) + 10, 1), ld(c, ARG(0) + 11, 1), ld(c, ARG(0) + 12, 1), ld(c, ARG(0) + 13, 1),
                     ld(c, ARG(0) + 14, 1), ld(c, ARG(0) + 15, 1));
    for (int k = 0; k <= n; k++) st(c, ARG(1) + 2 * (uint32_t)k, to_wide((uint8_t)buf[k]), 2);
    return (uint32_t)n + 1;
}
// BSTR: a length-prefixed UTF-16 string (4 bytes of byte length just before the pointer), freed by SysFreeString.
static uint32_t bstr_owned[256];
static uint32_t SysAllocString_(Ctx *c) {
    uint32_t w = ARG(0);
    if (!w) return 0;
    uint32_t n = 0;
    while (ld(c, w + 2 * n, 2)) n++;
    uint32_t p = guest_alloc(4 + 2 * (n + 1));
    if (!p) return 0;
    st(c, p, 2 * n, 4);
    for (uint32_t k = 0; k <= n; k++) st(c, p + 4 + 2 * k, ld(c, w + 2 * k, 2), 2);
    for (int k = 0; k < 256; k++) if (!bstr_owned[k]) { bstr_owned[k] = p; break; }
    return p + 4;
}
static uint32_t SysFreeString_(Ctx *c) {
    uint32_t b = ARG(0);
    if (!b) return 0;
    for (int k = 0; k < 256; k++) if (bstr_owned[k] && bstr_owned[k] + 4 == b) { guest_free(bstr_owned[k]); bstr_owned[k] = 0; break; }
    return 0;
}
// CharLowerBuffA(text, count): CP-1252 lowercases in place, returns the character count.
static uint32_t CharLowerBuffA_(Ctx *c) {
    uint32_t n = ARG(1);
    for (uint32_t k = 0; k < n; k++) {
        uint8_t b = (uint8_t)G(ARG(0))[k];
        if (b >= 'A' && b <= 'Z') G(ARG(0))[k] = (uint8_t)(b + 32);
        else if (b >= 0xc0 && b <= 0xde && b != 0xd7) G(ARG(0))[k] = (uint8_t)(b + 32);
    }
    return n;
}
// Clipboard: one item, the shape a single process needs. SetClipboardData transfers ownership of the HGLOBAL (a guest
// pointer from GlobalAlloc) and GetClipboardData hands the same pointer back, as Windows does.
static uint32_t clip_fmt, clip_mem;
static uint32_t OpenClipboard_(Ctx *c) { (void)c; return 1; }
static uint32_t CloseClipboard_(Ctx *c) { (void)c; return 1; }
static uint32_t EmptyClipboard_(Ctx *c) { (void)c; clip_fmt = clip_mem = 0; return 1; }
static uint32_t IsClipboardFormatAvailable_(Ctx *c) { (void)c; return clip_mem && clip_fmt == ARG(0); }
static uint32_t SetClipboardData_(Ctx *c) { clip_fmt = ARG(0); clip_mem = ARG(1); return ARG(1); }
static uint32_t GetClipboardData_(Ctx *c) { (void)c; return clip_mem && clip_fmt == ARG(0) ? clip_mem : 0; }

static uint32_t entry_returned(Ctx *c) { rn_halt(c, "entry point returned eax=%08x", c->r[EAX]); return 0; }

#define K(name, n) {"kernel32.dll", #name, n, name##_}
const Api win32_apis[] = {
    {"rn", "entry_returned", 0, entry_returned},
    {"ole32.dll", "CoInitialize", 1, CoInitialize_}, {"ole32.dll", "CoUninitialize", 0, CoUninitialize_},
    {"ole32.dll", "CoInitializeEx", 2, CoInitializeEx_},
    {"ole32.dll", "CoCreateInstance", 5, CoCreateInstance_},
    K(EnumResourceLanguagesA, 5), K(GetVersion, 0), K(GetVersionExA, 1), K(GetCommandLineA, 0), K(GetCommandLineW, 0), K(GetProcessVersion, 1),
    {"kernel32.dll", "GetEnvironmentStrings", 0, GetEnvironmentStrings_},
    {"kernel32.dll", "GetEnvironmentStringsA", 0, GetEnvironmentStrings_},
    {"kernel32.dll", "FreeEnvironmentStringsA", 1, FreeEnvironmentStrings_},
    K(GetEnvironmentStringsW, 0), K(FreeEnvironmentStringsW, 1),
    K(GetModuleFileNameA, 3), K(GetStartupInfoA, 1), K(GetStdHandle, 1), K(SetStdHandle, 2), K(GetFileType, 1),
    K(SetHandleCount, 1), K(GetACP, 0), K(GetOEMCP, 0), K(IsValidCodePage, 1), K(GetCPInfo, 2),
    K(MultiByteToWideChar, 6), K(WideCharToMultiByte, 8), K(GetStringTypeW, 4), K(GetStringTypeA, 5),
    K(LCMapStringW, 6), K(LCMapStringA, 6), K(CompareStringA, 6), K(CompareStringW, 6), K(lstrcmpiA, 2), K(lstrcmpA, 2),
    K(GetLocaleInfoA, 4), K(GetLocaleInfoW, 4), K(GetUserDefaultLCID, 0), K(IsValidLocale, 2),
    K(HeapCreate, 3), K(HeapDestroy, 1), K(HeapAlloc, 3), K(HeapFree, 3), K(HeapSize, 3), K(HeapReAlloc, 4),
    K(VirtualAlloc, 4), K(VirtualFree, 3), K(VirtualQuery, 3), K(VirtualProtect, 4),
    K(GlobalAlloc, 2), K(GlobalReAlloc, 3), K(GlobalFree, 1), K(GlobalSize, 1), K(GlobalLock, 1), K(GlobalUnlock, 1),
    K(GlobalHandle, 1), K(GlobalFlags, 1), K(GlobalMemoryStatus, 1),
    K(GlobalAddAtomA, 1), K(GlobalFindAtomA, 1), K(GlobalDeleteAtom, 1), K(GlobalGetAtomNameA, 3),
    {"user32.dll", "RegisterWindowMessageA", 1, GlobalAddAtomA_}, {"user32.dll", "RegisterClipboardFormatA", 1, GlobalAddAtomA_},
    {"kernel32.dll", "LocalAlloc", 2, GlobalAlloc_}, {"kernel32.dll", "LocalReAlloc", 3, GlobalReAlloc_},
    {"kernel32.dll", "LocalFree", 1, GlobalFree_}, {"kernel32.dll", "LocalLock", 1, GlobalLock_},
    {"kernel32.dll", "LocalUnlock", 1, GlobalUnlock_},
    K(TlsAlloc, 0), K(TlsFree, 1), K(TlsGetValue, 1), K(TlsSetValue, 2),
    K(InterlockedExchange, 2), K(InterlockedIncrement, 1), K(InterlockedDecrement, 1), K(MulDiv, 3),
    K(lstrlenA, 1), K(lstrlenW, 1), K(lstrcpyA, 2), K(lstrcpyW, 2), K(lstrcpynA, 3), K(lstrcatA, 2), K(IsDBCSLeadByte, 1),
    K(GetThreadLocale, 0), K(FindResourceA, 3), K(FindResourceW, 3), K(LoadResource, 2), K(LockResource, 1),
    K(SizeofResource, 2), K(FreeResource, 1), {"user32.dll", "LoadStringA", 4, LoadStringA_},
    {"user32.dll", "LoadAcceleratorsA", 2, LoadAcceleratorsA_}, {"user32.dll", "CharNextA", 1, CharNextA_}, K(GetCurrentProcess, 0), K(GetCurrentThread, 0), K(GetCurrentProcessId, 0),
    K(GetLastError, 0), K(SetLastError, 1), K(SetUnhandledExceptionFilter, 1),
    K(SetErrorMode, 1), K(IsBadReadPtr, 2), {"kernel32.dll", "IsBadWritePtr", 2, IsBadReadPtr_}, K(IsBadCodePtr, 1),
    K(GetSystemInfo, 1), K(IsProcessorFeaturePresent, 1), K(GetTickCount, 0), K(GetTickCount64, 0), K(InitializeSListHead, 1), K(InterlockedPushEntrySList, 2), K(InterlockedFlushSList, 1), K(QueryPerformanceCounter, 1), K(QueryPerformanceFrequency, 1),
    K(GetSystemTimeAsFileTime, 1), K(FileTimeToLocalFileTime, 2), K(LocalFileTimeToFileTime, 2), K(FileTimeToSystemTime, 2),
    K(SystemTimeToFileTime, 2), K(SystemTimeToTzSpecificLocalTime, 3), K(GetSystemTime, 1), K(GetLocalTime, 1), K(GetTimeZoneInformation, 1), K(ExitProcess, 1), K(OutputDebugStringA, 1),
    K(GetModuleHandleA, 1), K(GetModuleHandleExA, 3), K(LoadLibraryA, 1), K(GetProcAddress, 2), K(FreeLibrary, 1), K(DisableThreadLibraryCalls, 1),
    K(VerSetConditionMask, 4), K(VerifyVersionInfoA, 4), K(FreeLibraryAndExitThread, 2),
    K(GetSystemDirectoryA, 2), K(GetComputerNameA, 2),
    K(CreateFileA, 7), K(ReadFile, 5), K(WriteFile, 5), K(SetEndOfFile, 1), K(FlushFileBuffers, 1),
    K(CreateDirectoryA, 2), K(RemoveDirectoryA, 1), K(DeleteFileA, 1), K(CopyFileA, 3), K(MoveFileA, 2), K(MoveFileExA, 3), K(FindFirstFileA, 2), K(FindNextFileA, 2), K(FindClose, 1),
    K(GetCurrentDirectoryA, 2), K(GetFileAttributesA, 1), K(GetShortPathNameA, 3), K(GetDiskFreeSpaceA, 5), K(GetDiskFreeSpaceExA, 4), K(SetCurrentDirectoryA, 1), K(GetEnvironmentVariableA, 3),
    K(CreateFileMappingA, 6), K(MapViewOfFile, 5), K(UnmapViewOfFile, 1), K(SetFilePointer, 4), K(GetFileSize, 2), K(CloseHandle, 1), K(GetFullPathNameA, 4), K(GetLongPathNameA, 3),
    K(GetProcessAffinityMask, 3), K(SetProcessAffinityMask, 2), K(GetPriorityClass, 1), K(SetPriorityClass, 2),
    K(GetThreadPriority, 1), K(SetThreadPriority, 2),
    K(CreateToolhelp32Snapshot, 2), K(Process32First, 2), K(Process32Next, 2),
    {"winmm.dll", "timeGetTime", 0, timeGetTime_}, {"winmm.dll", "timeBeginPeriod", 1, timeBeginPeriod_},
    {"winmm.dll", "timeEndPeriod", 1, timeEndPeriod_}, {"winmm.dll", "timeGetDevCaps", 2, timeGetDevCaps_},
    {"advapi32.dll", "RegOpenKeyExA", 5, RegOpenKeyExA_}, {"advapi32.dll", "RegOpenKeyA", 3, RegOpenKeyA_},
    {"advapi32.dll", "RegOpenKeyExW", 5, RegOpenKeyExW_}, {"advapi32.dll", "RegQueryValueExW", 6, RegQueryValueExW_},
    {"advapi32.dll", "CryptGetUserKey", 3, CryptNoKey_}, {"advapi32.dll", "CryptExportKey", 6, CryptNoKey_},
    {"advapi32.dll", "CryptSignHashA", 6, CryptNoKey_},
    {"kernel32.dll", "GetVolumeInformationA", 8, GetVolumeInformationA_}, {"kernel32.dll", "SearchPathA", 6, SearchPathA_},
    {"kernel32.dll", "RemoveDirectoryA", 1, RemoveDirectoryA_}, {"kernel32.dll", "GetProcessTimes", 5, GetProcessTimes_},
    {"kernel32.dll", "GetExitCodeProcess", 2, GetExitCodeProcess_}, {"kernel32.dll", "OpenProcess", 3, OpenProcess_},
    K(CreateProcessA, 10), K(CreateProcessW, 10), K(CreatePipe, 4),
    {"kernel32.dll", "OpenFile", 3, OpenFile_}, {"kernel32.dll", "HeapValidate", 3, HeapValidate_},
    {"kernel32.dll", "HeapWalk", 2, HeapWalk_},
    {"ole32.dll", "CoTaskMemFree", 1, CoTaskMemFree_}, {"ole32.dll", "PropVariantClear", 1, PropVariantClear_},
    {"ole32.dll", "CLSIDFromString", 2, CLSIDFromString_}, {"ole32.dll", "StringFromGUID2", 3, StringFromGUID2_},
    {"ole32.dll", "CoSetProxyBlanket", 8, CoSetProxyBlanket_},
    {"oleaut32.dll", "SysAllocString", 1, SysAllocString_}, {"oleaut32.dll", "SysFreeString", 1, SysFreeString_},
    {"user32.dll", "CharLowerBuffA", 2, CharLowerBuffA_}, {"user32.dll", "OpenClipboard", 1, OpenClipboard_},
    {"user32.dll", "CloseClipboard", 0, CloseClipboard_}, {"user32.dll", "EmptyClipboard", 0, EmptyClipboard_},
    {"user32.dll", "SetClipboardData", 2, SetClipboardData_}, {"user32.dll", "GetClipboardData", 1, GetClipboardData_},
    {"user32.dll", "IsClipboardFormatAvailable", 1, IsClipboardFormatAvailable_},
    {"advapi32.dll", "RegQueryValueExA", 6, RegQueryValueExA_}, {"advapi32.dll", "RegCloseKey", 1, RegCloseKey_},
    {"advapi32.dll", "RegCreateKeyExA", 9, RegCreateKeyExA_}, {"advapi32.dll", "RegCreateKeyA", 3, RegCreateKeyA_},
    {"advapi32.dll", "RegQueryValueA", 4, RegQueryValueA_}, {"advapi32.dll", "RegSetValueExA", 6, RegSetValueExA_},
    {"advapi32.dll", "RegSetValueA", 5, RegSetValueA_}, {"advapi32.dll", "RegDeleteValueA", 2, RegDeleteValueA_},
    {"advapi32.dll", "RegDeleteKeyA", 2, RegDeleteKeyA_}, {"advapi32.dll", "RegEnumKeyA", 4, RegEnumKeyA_},
    {"advapi32.dll", "GetFileSecurityA", 5, GetFileSecurityA_}, {"advapi32.dll", "SetFileSecurityA", 3, SetFileSecurityA_},  /* Set: stdcall(str long ptr) = 3, Wine advapi32.spec + MSDN */
    {"shfolder.dll", "SHGetFolderPathA", 5, SHGetFolderPathA_},
    {"shell32.dll", "SHGetSpecialFolderPathA", 4, SHGetSpecialFolderPathA_},
    K(GetDateFormatA, 6), K(GetTimeFormatA, 6), K(GetProcessHeap, 0), K(SetEnvironmentVariableA, 2),
    K(EnumSystemLocalesA, 2), K(RaiseException, 4), K(RtlUnwind, 4), K(UnhandledExceptionFilter, 1),
    K(TerminateProcess, 2), K(CreateFileW, 7),
    K(GetFileTime, 4), K(SetFileTime, 4), K(SetFileAttributesA, 2), K(GetFileInformationByHandle, 2), K(OpenFileMappingA, 3),
    K(FindResourceExA, 4), K(FatalAppExitA, 2), K(OutputDebugStringW, 1),
    K(GetFileAttributesExA, 3), K(LoadLibraryExA, 3), K(LoadLibraryExW, 3), {"secur32.dll", "InitSecurityInterfaceA", 0, InitSecurityInterfaceA_}, K(GetModuleHandleExW, 3), K(AreFileApisANSI, 0), K(GetFileAttributesW, 1),
    K(GetFileAttributesExW, 3), K(SetCurrentDirectoryW, 1), K(CreateDirectoryW, 2), K(RemoveDirectoryW, 1), K(DeleteFileW, 1), K(CopyFileW, 3), K(MoveFileW, 2), K(MoveFileExW, 3), K(GetDiskFreeSpaceExW, 4), K(GetEnvironmentVariableW, 3),
    K(GetDriveTypeA, 1), K(GetDriveTypeW, 1), K(SetFilePointerEx, 5), K(FindFirstFileExA, 6), K(FindFirstFileExW, 6),
    K(FindFirstFileW, 2), K(FindNextFileW, 2), {"shell32.dll", "SHGetFolderPathW", 5, SHGetFolderPathW_},     K(SetEnvironmentVariableW, 2), K(GetModuleHandleW, 1), K(LoadLibraryW, 1), K(GetModuleFileNameW, 3), K(GetCurrentDirectoryW, 2), K(GetSystemDirectoryW, 2),
    K(GetWindowsDirectoryA, 2), K(GetWindowsDirectoryW, 2), K(GetFullPathNameW, 4), K(GetStartupInfoW, 1), K(lstrcmpiW, 2),
    K(GlobalMemoryStatusEx, 1), K(IsDebuggerPresent, 0), K(EncodePointer, 1), K(FormatMessageA, 7), {"kernel32.dll", "DecodePointer", 1, EncodePointer_}, K(InterlockedCompareExchange, 3),
    K(GetConsoleCP, 0), {"kernel32.dll", "GetConsoleOutputCP", 0, GetConsoleCP_}, K(GetConsoleWindow, 0),
    {"kernel32.dll", "WriteConsoleA", 5, WriteConsole_}, {"kernel32.dll", "WriteConsoleW", 5, WriteConsole_}, K(SetConsoleCtrlHandler, 2),
    {"advapi32.dll", "InitializeSecurityDescriptor", 2, InitializeSecurityDescriptor_},
    {"advapi32.dll", "SetSecurityDescriptorDacl", 4, SetSecurityDescriptorDacl_},
    {"advapi32.dll", "OpenProcessToken", 3, OpenProcessToken_}, {"advapi32.dll", "GetUserNameA", 2, GetUserNameA_},
    {"shell32.dll", "SHGetFolderPathA", 5, SHGetFolderPathA_},
    {"kernel32.dll", "GetConsoleMode", 2, no_console}, {"kernel32.dll", "GetNumberOfConsoleInputEvents", 2, no_console},
    {"kernel32.dll", "PeekConsoleInputA", 4, no_console},
    {"kernel32.dll", "GetCommConfig", 3, no_comm}, {"kernel32.dll", "GetCommState", 2, no_comm},
    {"kernel32.dll", "SetCommConfig", 3, no_comm}, {"kernel32.dll", "SetCommState", 2, no_comm},
    {"kernel32.dll", "SetCommMask", 2, no_comm}, {"kernel32.dll", "SetCommTimeouts", 2, no_comm},
    {"kernel32.dll", "SetupComm", 3, no_comm}, {"kernel32.dll", "PurgeComm", 2, no_comm},
    {"kernel32.dll", "WaitCommEvent", 3, no_comm}, {"kernel32.dll", "GetOverlappedResult", 4, no_comm},
};
const int win32_api_count = sizeof win32_apis / sizeof win32_apis[0];

int rn_screen_w = 1920, rn_screen_h = 1080;

void win32_init(Ctx *c, uint32_t image_size) {
    int sw, sh;
    const char *scr = getenv("RN_SCREEN");
    if (scr && sscanf(scr, "%dx%d", &sw, &sh) == 2 && sw >= 640 && sh >= 480 && sw <= 7680 && sh <= 4320) {
        rn_screen_w = sw & ~1; rn_screen_h = sh & ~1;
    }
    clock_gettime(CLOCK_MONOTONIC, &t0);
    atomic_store(&t0_set, 1);
#ifdef __EMSCRIPTEN__
    g_clk_fz[0] = g_clk_fz[1] = (ClkFreeze){0, 0};
    atomic_store_explicit(&g_clk_fz_i, 0, memory_order_release);
    atomic_store_explicit(&g_clk_shared_ns, 0, memory_order_release);
    atomic_fetch_add_explicit(&g_clk_epoch, 1u, memory_order_release);
#endif
    atomic_fetch_add_explicit(&t0_gen, 1, memory_order_release);
    heap_base = HEAP_LO;
    heap_limit = c->memsz;
    if (c->memsz <= (320u << 20)) {
        // The executable and the first rebased DLL leave a gap for the heap.
        // VirtualAlloc and thread stacks still grow down from the top, above every image.
        uint32_t base = (rn_images[0].base + image_size + 0xffffu) & ~0xffffu;
        uint32_t limit = HEAP_LO;
        for (uint32_t i = 1; i < rn_image_count; i++)
            if (rn_images[i].base < limit) limit = rn_images[i].base;
        if (base < limit) {
            heap_base = base;
            heap_limit = limit;
            rn_log("heap: compact range %08x-%08x", heap_base, heap_limit);
        }
    }
    brk_ptr = heap_base;
    vtop = vtop_lw = c->memsz;
    if (heap_base == HEAP_LO && rn_image_count > 1) {
        uint32_t hi = HEAP_LO;
        for (uint32_t i = 1; i < rn_image_count; i++) if (rn_images[i].base < hi) hi = rn_images[i].base;
        image_hole(rn_images[0].base + image_size, hi);
    }
    st(c, PEB_ADDR + 0x08, IMAGE_BASE, 4);
    st(c, PEB_ADDR + 0x18, 0, 4);             // process heap: set by HeapCreate users
    // RN_ARGS: the game's own switches, "/name [value ...]" (only '/' starts one; census/gog-cmdline.md lists them). The
    // ANSI copy has 0x400 bytes before the environment block; unset, the command line is the exe alone.
    const char *args = getenv("RN_ARGS");
    char cmd[0x400];
    int len = snprintf(cmd, sizeof cmd, "\"%s\"%s%s", MODULE_PATH, args && *args ? " " : "", args ? args : "");
    if (len >= (int)sizeof cmd) rn_log("RN_ARGS truncated: command line of %d bytes, %zu fit", len, sizeof cmd - 1);
    put_str(c, STR_ADDR, cmd);
    for (size_t k = 0; k <= strlen(cmd); k++) st(c, STR_ADDR + 0x800 + 2 * (uint32_t)k, to_wide((uint8_t)cmd[k]), 2);
    // Environment block: "name=value\0...\0\0" (at most 1 KB: the wide command line starts at +0x800). Windows 7's PATH has
    // the PhysX System Software's Common folder its installer adds (Wine oracle o5 WinMain block from CreateEnvironmentBlock).
    static const char xp_env[] = "PATH=C:\\WINDOWS\\system32;C:\\WINDOWS\0SystemRoot=C:\\WINDOWS\0windir=C:\\WINDOWS\0\0";
    static const char w7_env[] = "PATH=C:\\Windows\\system32;C:\\Windows;C:\\Windows\\System32\\Wbem;"
        "C:\\Program Files\\NVIDIA Corporation\\PhysX\\Common\0SystemRoot=C:\\Windows\0windir=C:\\Windows\0\0";
    if (rn_winver >= 0x0600) memcpy(G(STR_ADDR + 0x400), w7_env, sizeof w7_env);
    else memcpy(G(STR_ADDR + 0x400), xp_env, sizeof xp_env);
}


// ---- snapshot (host/snap.c) ---------------------------------------------------------------------------------------------
#include "snap.h"
int threads_index(struct Thread *t);
struct Thread *threads_at(int k1);
// The guest clock goes on from the save (now_us is the real clock since t0 plus the fast-forward bonus): a restore sets t0
// back so that the real part continues from where the save read it.
int win32_snap_save(FILE *f) {
    if (atomic_load(&ffwd_state) == 1) { rn_log("snap: fast-forward still running"); return 0; }
    for (int k = 0; k < MAX_HANDLES; k++)
        if (handles[k].kind == H_FIND && handles[k].dir) { rn_log("snap: FindFirstFile handle %03x open", 0x100 + 4 * k); return 0; }
    uint64_t bonus = bonus_us(), vus = vclock_us, nu = now_us();
    uint64_t real = rn_vclock() ? real_us() : (nu > bonus ? nu - bonus : 0);    // bullet time folded in: the restore goes on at 1x from here
    SNAP_W(f, real); SNAP_W(f, bonus); SNAP_W(f, vus); SNAP_W(f, ffwd);
    SNAP_W(f, brk_ptr); SNAP_W(f, vtop); SNAP_W(f, heap_top); SNAP_W(f, heap_used); SNAP_W(f, heap_high);
    SNAP_W(f, heap_base); SNAP_W(f, heap_limit); SNAP_W(f, bins); SNAP_W(f, bin_mask);
    SNAP_W(f, nregions); fwrite(regions, sizeof *regions, (size_t)nregions, f);
    fwrite(commit_map, 1, g_ctx->memsz >> 15, f);
    uint32_t hsz = (uint32_t)sizeof(Handle) | 0x80000000u, nlive = 0;
    for (int k = 0; k < MAX_HANDLES; k++) if (handles[k].kind != H_FREE) nlive++;
    SNAP_W(f, hsz); SNAP_W(f, nlive);
    for (int k = 0; k < MAX_HANDLES; k++) {
        if (handles[k].kind == H_FREE) continue;
        uint32_t ki = (uint32_t)k;
        Handle h = handles[k];
        h.thread = (struct Thread *)(uintptr_t)(h.thread ? threads_index(h.thread) : 0);
        h.dir = NULL;
        SNAP_W(f, ki); SNAP_W(f, h);
    }
    SNAP_W(f, atoms); SNAP_W(f, atom_refs); SNAP_W(f, loaded_as); SNAP_W(f, sections); SNAP_W(f, nsections);
    SNAP_W(f, com_init); SNAP_W(f, heap); SNAP_W(f, locale_str); SNAP_W(f, exc_filter); SNAP_W(f, error_mode);
    SNAP_W(f, secur_table); SNAP_W(f, rn_screen_w); SNAP_W(f, rn_screen_h);
    SNAP_W(f, reg_loaded); SNAP_W(f, nkeys); fwrite(keys, sizeof *keys, (size_t)nkeys, f);
    SNAP_W(f, nvalues);
    for (int k = 0; k < nvalues; k++) { RegValue v = values[k]; v.data = NULL; SNAP_W(f, v); fwrite(values[k].data, 1, values[k].len, f); }
    return 1;
}
int win32_snap_load(FILE *f, Ctx *c) {
    (void)c;
    uint64_t real, bonus, vus;
    uint32_t hsz;
    if (!SNAP_R(f, real) || !SNAP_R(f, bonus) || !SNAP_R(f, vus) || !SNAP_R(f, ffwd)) return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec - (int64_t)real * 1000;
    t0.tv_sec = ns / 1000000000; t0.tv_nsec = ns % 1000000000;
    if (t0.tv_nsec < 0) { t0.tv_nsec += 1000000000; t0.tv_sec--; }
#ifdef __EMSCRIPTEN__
    g_clk_fz[0] = g_clk_fz[1] = (ClkFreeze){0, 0};
    atomic_store_explicit(&g_clk_fz_i, 0, memory_order_release);
    atomic_store_explicit(&g_clk_shared_ns, 0, memory_order_release);
    atomic_fetch_add_explicit(&g_clk_epoch, 1u, memory_order_release);
#endif
    atomic_fetch_add_explicit(&t0_gen, 1, memory_order_release);
    atomic_store_explicit(&warp_used, 0, memory_order_release);
    atomic_store_explicit(&warp_i, 0, memory_order_release);
    atomic_store_explicit(&warp_target, 65536, memory_order_release);
    atomic_store_explicit(&warp_cur, 65536, memory_order_release);
    atomic_fetch_add_explicit(&warp_gen, 1, memory_order_release);
    atomic_store(&ffwd_bonus, bonus); vclock_us = vus; atomic_store(&ffwd_state, 0);
    if (!SNAP_R(f, brk_ptr) || !SNAP_R(f, vtop) || !SNAP_R(f, heap_top) || !SNAP_R(f, heap_used) || !SNAP_R(f, heap_high) ||
        !SNAP_R(f, heap_base) || !SNAP_R(f, heap_limit) || !SNAP_R(f, bins) || !SNAP_R(f, bin_mask)) return 0;
    {   uint32_t pre = brk_hw; brk_hw = brk_ptr > pre ? brk_ptr : pre; fresh_lo = fresh_hi = 0; if (vtop < vtop_lw) vtop_lw = vtop; }   // the pre-restore boot's break may be higher
    if (!SNAP_R(f, nregions) || nregions < 0 || nregions > MAX_REGIONS || fread(regions, sizeof *regions, (size_t)nregions, f) != (size_t)nregions) return 0;
    for (int k = 0; k < nregions; k++)              // like brk_hw: the higher of this boot's mark and the save's
        if (!regions[k].free && regions[k].base < hole_hi && regions[k].base + regions[k].size > hole_hw) hole_hw = regions[k].base + regions[k].size;
    memset(commit_map, 0, sizeof commit_map);
    if (fread(commit_map, 1, c->memsz >> 15, f) != (c->memsz >> 15)) return 0;
    if (!SNAP_R(f, hsz)) return 0;
    int h_sparse = (hsz & 0x80000000u) != 0;
    if ((hsz & 0x7fffffffu) != sizeof(Handle)) return 0;
    if (h_sparse) {
        memset(handles, 0, sizeof handles);
        uint32_t nlive = 0;
        if (!SNAP_R(f, nlive) || nlive > MAX_HANDLES) return 0;
        for (uint32_t i = 0; i < nlive; i++) {
            uint32_t k = 0;
            if (!SNAP_R(f, k) || k >= MAX_HANDLES || !SNAP_R(f, handles[k])) return 0;
            handles[k].thread = threads_at((int)(uintptr_t)handles[k].thread);
            atomic_store_explicit(&handles[k].sync_waiters, 0u, memory_order_relaxed);
            atomic_store_explicit(&handles[k].gm_waiters, 0u, memory_order_relaxed);
            atomic_store_explicit(&handles[k].sync_closing, 0u, memory_order_relaxed);
        }
    } else {
        for (int k = 0; k < MAX_HANDLES; k++) {
            if (!SNAP_R(f, handles[k])) return 0;
            handles[k].thread = threads_at((int)(uintptr_t)handles[k].thread);
            atomic_store_explicit(&handles[k].sync_waiters, 0u, memory_order_relaxed);
            atomic_store_explicit(&handles[k].gm_waiters, 0u, memory_order_relaxed);
            atomic_store_explicit(&handles[k].sync_closing, 0u, memory_order_relaxed);
        }
    }
    if (!SNAP_R(f, atoms) || !SNAP_R(f, atom_refs) || !SNAP_R(f, loaded_as) || !SNAP_R(f, sections) || !SNAP_R(f, nsections) ||
        !SNAP_R(f, com_init) || !SNAP_R(f, heap) || !SNAP_R(f, locale_str) || !SNAP_R(f, exc_filter) || !SNAP_R(f, error_mode) ||
        !SNAP_R(f, secur_table) || !SNAP_R(f, rn_screen_w) || !SNAP_R(f, rn_screen_h) || !SNAP_R(f, reg_loaded) || !SNAP_R(f, nkeys)) return 0;
    cap_keys = nkeys > 0 ? nkeys : 1;
    keys = realloc(keys, sizeof *keys * (size_t)cap_keys);
    if (fread(keys, sizeof *keys, (size_t)nkeys, f) != (size_t)nkeys || !SNAP_R(f, nvalues)) return 0;
    cap_values = nvalues > 0 ? nvalues : 1;
    values = realloc(values, sizeof *values * (size_t)cap_values);
    for (int k = 0; k < nvalues; k++) {
        if (!SNAP_R(f, values[k])) return 0;
        values[k].data = malloc(values[k].len ? values[k].len : 1);
        if (fread(values[k].data, 1, values[k].len, f) != values[k].len) return 0;
    }
    return 1;
}

#ifdef __EMSCRIPTEN__
// Live resource-churn telemetry snapshot for long-session E2E hardening verification.
// Layout (32 x uint32):
//   [0] heap_used, [1] heap_high, [2] brk_ptr, [3] vtop, [4] guest_memsz,
//   [5] regions_total, [6] regions_live, [7] regions_free, [8] va_used_bytes, [9] va_free_bytes,
//   [10] va_reused, [11] va_released,
//   [12] handles_live, [13] handles_peak, [14] files_live, [15] files_peak,
//   [16] threads_slots, [17] threads_live, [18] threads_reused, [19] threads_peak,
//   [20] d3d9_nobjs, [21] d3d9_live, [22] d3d9_reused, [23] d3d9_destroyed,
//   [24] d3d9_vram_used, [25] d3d9_var_live, [26] d3d9_dead_q, [27] d3d9_pipes_live,
//   [28] d3d9_binds_live, [29] dsound_live | (dsound_nobjs << 16),
//   [30] bink_active | (bink_opens << 8) | (bink_closes << 20),
//   [31] host_sbrk_top
static uint32_t res_stats_buf[32];
EMSCRIPTEN_KEEPALIVE uint32_t rn_res_stats_snap(void) {
    uint32_t rlive = 0, rfree = 0, vused = 0, vfree = 0, hlive = 0;
    for (int k = 0; k < nregions; k++) {
        if (regions[k].free) { rfree++; vfree += regions[k].size; }
        else { rlive++; vused += regions[k].size; }
    }
    for (int k = 1; k < MAX_HANDLES; k++) if (handles[k].kind != H_FREE) hlive++;
    uint32_t flive = 0, fpeak = 0, tslots = 0, tlive = 0, treused = 0, tpeak = 0;
    uint32_t d_n = 0, d_live = 0, d_reused = 0, d_dest = 0, d_vram = 0, d_var = 0, d_dq = 0, d_pipes = 0, d_binds = 0;
    uint32_t ds_live = 0, ds_n = 0, b_act = 0, b_op = 0, b_cl = 0;
    files_stats(&flive, &fpeak);
    threads_stats(&tslots, &tlive, &treused, &tpeak);
    d3d9_stats(&d_n, &d_live, &d_reused, &d_dest, &d_vram, &d_var, &d_dq, &d_pipes, &d_binds);
    dsound_stats(&ds_live, &ds_n);
    bink_stats(&b_act, &b_op, &b_cl);
    res_stats_buf[0] = heap_used;
    res_stats_buf[1] = heap_high;
    res_stats_buf[2] = brk_ptr;
    res_stats_buf[3] = vtop;
    res_stats_buf[4] = g_ctx ? g_ctx->memsz : 0;
    res_stats_buf[5] = (uint32_t)nregions;
    res_stats_buf[6] = rlive;
    res_stats_buf[7] = rfree;
    res_stats_buf[8] = vused;
    res_stats_buf[9] = vfree;
    res_stats_buf[10] = va_reused_cnt;
    res_stats_buf[11] = va_released_cnt;
    res_stats_buf[12] = hlive;
    res_stats_buf[13] = handles_peak;
    res_stats_buf[14] = flive;
    res_stats_buf[15] = fpeak;
    res_stats_buf[16] = tslots;
    res_stats_buf[17] = tlive;
    res_stats_buf[18] = treused;
    res_stats_buf[19] = tpeak;
    res_stats_buf[20] = d_n;
    res_stats_buf[21] = d_live;
    res_stats_buf[22] = d_reused;
    res_stats_buf[23] = d_dest;
    res_stats_buf[24] = d_vram;
    res_stats_buf[25] = d_var;
    res_stats_buf[26] = d_dq;
    res_stats_buf[27] = d_pipes;
    res_stats_buf[28] = d_binds;
    res_stats_buf[29] = (ds_live & 0xffffu) | ((ds_n & 0xffffu) << 16);
    res_stats_buf[30] = (b_act & 0xffu) | ((b_op & 0xfffu) << 8) | ((b_cl & 0xfffu) << 20);
    res_stats_buf[31] = (uint32_t)(uintptr_t)sbrk(0);
    return (uint32_t)(uintptr_t)res_stats_buf;
}
#endif
