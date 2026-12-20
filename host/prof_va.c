// Opt-in zero-overhead Guest VA Hotspot Profiler (RN_PROF_VA=1 or RN_PROF_VA=<frames>).
//
// When RN_PROF_VA is unset or "0", rn_prof_va_on stays 0, rn_call_dbg stays 0, and no sampler thread
// is created: zero cost on lifted guest code and zero cost on indirect dispatch fast-path.
//
// When enabled (RN_PROF_VA=1 -> dump every 300 Presents; RN_PROF_VA=N -> every N Presents, plus on
// rn_stop and on demand via EMSCRIPTEN_KEEPALIVE rn_prof_va_dump()):
//   1. Routes indirect calls (rn_call) through rn_call_slow to count Top-25 indirect targets. Each indirect call and
//      host API call records (target, return address) for its thread and restores the previous pair when it returns
//      (lock-free atomics, RN_PAR-safe).
//   2. Runs a 500 Hz sampler thread that inspects every active (non-waiting) guest thread's cur_va
//      and live guest stack return addresses, resolving each PC to its lifted function entry via
//      binary search on rn_fn_addr[], producing Top-25 self + inclusive CPU hotspots in Sicily &
//      Empire Bay (both Chrome WebGPU and native runs).
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif
#include "host.h"
#include "images.h"

extern const uint32_t rn_fn_count;
extern const uint32_t rn_fn_addr[];

int rn_prof_va_on;

#define PROF_MAX_THREADS 64
#define PROF_TAB_BITS    14
#define PROF_TAB_SIZE    (1u << PROF_TAB_BITS)
#define PROF_TAB_MASK    (PROF_TAB_SIZE - 1u)
#define PROF_TOP_N       25

typedef struct {
    Ctx *ctx;
    // The innermost indirect-call target (or host-API caller) and the return address its call pushed, packed
    // va | ra << 32. Saved and restored around every indirect and host call (host/dispatch.c), so it never outlives
    // the call; the sampler trusts it only while that return address is the innermost one on the guest stack.
    _Atomic uint64_t cur;
    _Atomic int state;          // 0 = free/done, 1 = active guest CPU, 2 = idle/waiting
    _Atomic uint32_t act, idl;  // GEN-0: sampler ticks seen active / idle since the last dump (per-thread CPU share)
    uint32_t start_va;          // thread entry VA (0 = main thread)
    int tidx;                   // threads_self_index()
} ProfThread;

typedef struct {
    _Atomic uint32_t va;
    _Atomic uint32_t count;
} ProfCallSlot;

typedef struct {
    uint32_t va;
    _Atomic uint32_t self_hits;
    _Atomic uint32_t incl_hits;
} ProfSampleSlot;

static ProfThread prof_threads[PROF_MAX_THREADS];
static _Atomic int prof_nthreads;
static __thread int prof_slot = -1;

static ProfCallSlot call_tab[PROF_TAB_SIZE];
static ProfSampleSlot sample_tab[PROF_TAB_SIZE];
static _Atomic uint64_t total_samples;
static _Atomic uint64_t total_icalls;
static _Atomic int sampler_stop;
static uint32_t dump_interval = 300;
static uint32_t present_counter;

static inline uint32_t va_hash(uint32_t va) {
    return (va * 2654435761u) >> (32 - PROF_TAB_BITS);
}

// Resolve any guest PC inside a lifted image to its owning function entry VA (binary search on sorted rn_fn_addr).
static uint32_t resolve_fn_va(uint32_t pc) {
    if (!pc || !rn_fn_count) return pc;
    uint32_t lo = 0, hi = rn_fn_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (rn_fn_addr[mid] <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return pc;
    uint32_t fn = rn_fn_addr[lo - 1];
    // Stay within the same mapped image so a gap never attributes across images.
    if (image_of(fn) != image_of(pc)) return pc;
    return fn;
}

static void sample_tab_add(uint32_t fn_va, int is_self) {
    if (!fn_va) return;
    uint32_t idx = va_hash(fn_va);
    for (uint32_t probe = 0; probe < 64; probe++) {
        uint32_t s = (idx + probe) & PROF_TAB_MASK;
        uint32_t cur = sample_tab[s].va;
        if (cur == fn_va) {
            if (is_self) atomic_fetch_add_explicit(&sample_tab[s].self_hits, 1, memory_order_relaxed);
            else atomic_fetch_add_explicit(&sample_tab[s].incl_hits, 1, memory_order_relaxed);
            return;
        }
        if (cur == 0) {
            sample_tab[s].va = fn_va;
            if (is_self) atomic_fetch_add_explicit(&sample_tab[s].self_hits, 1, memory_order_relaxed);
            else atomic_fetch_add_explicit(&sample_tab[s].incl_hits, 1, memory_order_relaxed);
            return;
        }
    }
}

static inline uint64_t cur_swap(uint64_t v) {
    int s = prof_slot;
    if (__builtin_expect(s < 0, 0)) return 0;
    uint64_t prev = atomic_load_explicit(&prof_threads[s].cur, memory_order_relaxed);
    atomic_store_explicit(&prof_threads[s].cur, v, memory_order_relaxed);
    return prev;
}

void rn_prof_va_leave(uint64_t prev) {
    int s = prof_slot;
    if (__builtin_expect(s >= 0, 1)) atomic_store_explicit(&prof_threads[s].cur, prev, memory_order_relaxed);
}

// An indirect call to target: its return address is already pushed (tools/recomp/lift.py call_to). Returns the pair to
// hand back to rn_prof_va_leave when the call returns.
uint64_t rn_prof_va_call(Ctx *c, uint32_t target) {
    if (__builtin_expect(!rn_prof_va_on || !target || target >= HOST_BASE, 0)) return cur_swap(0);
    uint32_t esp = c->r[ESP];
    uint32_t ra = esp >= LOW && esp + 4u <= c->memsz ? *(const uint32_t *)(c->mem + esp) : 0;
    uint64_t prev = cur_swap(target | (uint64_t)ra << 32);
    atomic_fetch_add_explicit(&total_icalls, 1, memory_order_relaxed);
    uint32_t idx = va_hash(target);
    for (uint32_t probe = 0; probe < 32; probe++) {
        uint32_t slot = (idx + probe) & PROF_TAB_MASK;
        uint32_t cur = atomic_load_explicit(&call_tab[slot].va, memory_order_relaxed);
        if (cur == target) {
            atomic_fetch_add_explicit(&call_tab[slot].count, 1, memory_order_relaxed);
            return prev;
        }
        if (cur == 0) {
            uint32_t zero = 0;
            if (atomic_compare_exchange_strong_explicit(&call_tab[slot].va, &zero, target,
                                                        memory_order_relaxed, memory_order_relaxed) || zero == target) {
                atomic_fetch_add_explicit(&call_tab[slot].count, 1, memory_order_relaxed);
                return prev;
            }
        }
    }
    return prev;
}

// A host API called from guest address ra: its time is the caller's, while ra is the innermost return address.
uint64_t rn_prof_va_note_ra(uint32_t ra) {
    if (__builtin_expect(!ra || ra >= HOST_BASE, 0)) return cur_swap(0);
    return cur_swap(ra | (uint64_t)ra << 32);
}

void rn_prof_va_thread_begin(Ctx *c) {
    if (__builtin_expect(!rn_prof_va_on || !c, 1)) return;
    if (prof_slot >= 0) {
        prof_threads[prof_slot].ctx = c;
        atomic_store_explicit(&prof_threads[prof_slot].state, 1, memory_order_release);
        return;
    }
    int n = atomic_fetch_add_explicit(&prof_nthreads, 1, memory_order_acq_rel);
    if (n >= PROF_MAX_THREADS) return;
    prof_threads[n].ctx = c;
    atomic_store_explicit(&prof_threads[n].cur, 0, memory_order_relaxed);
    atomic_store_explicit(&prof_threads[n].state, 1, memory_order_release);
    prof_slot = n;
}

void rn_prof_va_thread_label(uint32_t start_va, int tidx) {
    if (__builtin_expect(!rn_prof_va_on, 1)) return;
    int s = prof_slot;
    if (s >= 0) { prof_threads[s].start_va = start_va; prof_threads[s].tidx = tidx; }
}

void rn_prof_va_thread_end(void) {
    if (__builtin_expect(!rn_prof_va_on, 1)) return;
    int s = prof_slot;
    if (s >= 0) atomic_store_explicit(&prof_threads[s].state, 0, memory_order_release);
}

void rn_prof_va_idle(int idle) {
    if (__builtin_expect(!rn_prof_va_on, 1)) return;
    int s = prof_slot;
    if (s >= 0) atomic_store_explicit(&prof_threads[s].state, idle ? 2 : 1, memory_order_relaxed);
}

static int is_call_return(const uint8_t *mem, uint32_t memsz, uint32_t v) {
    if (v < IMAGE_BASE + 0x1006u || v >= memsz || image_of(v) < 0) return 0;
    const uint8_t *p = mem + v;
    return p[-5] == 0xe8 ||
           (p[-2] == 0xff && (p[-1] & 0x38) == 0x10) ||
           (p[-6] == 0xff && (p[-5] & 0x38) == 0x10) ||
           (p[-3] == 0xff && (p[-2] & 0x38) == 0x10) ||
           (p[-7] == 0xff && (p[-6] & 0x38) == 0x10);
}

static void sample_one_thread(ProfThread *pt) {
    if (atomic_load_explicit(&pt->state, memory_order_acquire) != 1) return;
    Ctx *c = pt->ctx;
    if (!c || !c->memsz || c->halt) return;      // c->mem is 0 under RN_GUARD: test memsz
    const uint8_t *mem = c->mem;
    uint32_t memsz = c->memsz;

    uint32_t seen[8];
    int nseen = 0;
    uint32_t first_ra = 0;      // the innermost return address on the stack, as pushed (not resolved)

    // 1. Sample stack return addresses (captures direct-call hot loops as well as indirect calls).
    uint32_t esp = __atomic_load_n(&c->r[ESP], __ATOMIC_RELAXED);
    uint32_t fs  = __atomic_load_n(&c->fs, __ATOMIC_RELAXED);
    uint32_t hi  = 0;
    if (fs >= LOW && fs + 8u <= memsz)
        hi = __atomic_load_n((const uint32_t *)(mem + fs + 4u), __ATOMIC_RELAXED);
    if (esp >= LOW && esp + 4u <= memsz && hi > esp && hi <= memsz) {
        uint32_t scan_end = hi - esp > 65536u ? esp + 65536u : hi;
        for (uint32_t a = esp & ~3u; a + 4u <= scan_end && nseen < 6; a += 4u) {
            uint32_t v = __atomic_load_n((const uint32_t *)(mem + a), __ATOMIC_RELAXED);
            if (!is_call_return(mem, memsz, v)) continue;
            if (!first_ra) first_ra = v;
            uint32_t fn = resolve_fn_va(v);
            int dup = 0;
            for (int k = 0; k < nseen; k++) if (seen[k] == fn) { dup = 1; break; }
            if (!dup) seen[nseen++] = fn;
        }
    }

    // 2. Self: the innermost indirect-call target (or host API caller) while its own return address is still the innermost
    // one, i.e. the thread runs in that function itself. Otherwise the function holding the innermost return address:
    // the sample is in it or in a direct callee of it, which the stack cannot tell apart (no guest PC is kept).
    uint64_t cur = atomic_load_explicit(&pt->cur, memory_order_relaxed);
    uint32_t cur_va = (uint32_t)cur, cur_ra = (uint32_t)(cur >> 32);
    uint32_t self_fn = cur_va && cur_ra && cur_ra == first_ra ? resolve_fn_va(cur_va) : (nseen > 0 ? seen[0] : 0);
    if (!self_fn) return;

    atomic_fetch_add_explicit(&total_samples, 1, memory_order_relaxed);
    sample_tab_add(self_fn, 1);
    sample_tab_add(self_fn, 0);
    for (int k = 0; k < nseen; k++) {
        if (seen[k] != self_fn) sample_tab_add(seen[k], 0);
    }
}

static void *prof_sampler_fn(void *arg) {
    (void)arg;
    struct timespec ts = { 0, 2000000L };   // 500 Hz (2 ms)
    while (!atomic_load_explicit(&sampler_stop, memory_order_relaxed)) {
        nanosleep(&ts, NULL);
        int n = atomic_load_explicit(&prof_nthreads, memory_order_acquire);
        if (n > PROF_MAX_THREADS) n = PROF_MAX_THREADS;
        for (int i = 0; i < n; i++) {
            int st = atomic_load_explicit(&prof_threads[i].state, memory_order_relaxed);
            if (st == 1) atomic_fetch_add_explicit(&prof_threads[i].act, 1, memory_order_relaxed);
            else if (st == 2) atomic_fetch_add_explicit(&prof_threads[i].idl, 1, memory_order_relaxed);
            sample_one_thread(&prof_threads[i]);
        }
    }
    return NULL;
}

typedef struct { uint32_t va, a, b; } RankRow;
static int cmp_rank_desc(const void *x, const void *y) {
    const RankRow *rx = (const RankRow *)x, *ry = (const RankRow *)y;
    if (ry->a != rx->a) return ry->a > rx->a ? 1 : -1;
    if (ry->b != rx->b) return ry->b > rx->b ? 1 : -1;
    return rx->va < ry->va ? -1 : (rx->va > ry->va ? 1 : 0);
}

static const char *va_img_name(uint32_t va) {
    int img = image_of(va);
    return img >= 0 ? rn_images[img].name : "?";
}

#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE
#endif
void rn_prof_va_dump(void) {
    if (!rn_prof_va_on) return;
    uint64_t tsamp = atomic_load_explicit(&total_samples, memory_order_relaxed);
    uint64_t tic   = atomic_load_explicit(&total_icalls, memory_order_relaxed);
    rn_log("PROF_VA: samples=%llu icalls=%llu presents=%u",
           (unsigned long long)tsamp, (unsigned long long)tic, rn_telem.presents);

    RankRow *rows = (RankRow *)malloc(PROF_TAB_SIZE * sizeof *rows);
    if (!rows) return;

    // 1. Top-25 CPU sampled guest functions (self + inclusive)
    uint32_t nr = 0;
    for (uint32_t i = 0; i < PROF_TAB_SIZE; i++) {
        uint32_t va = sample_tab[i].va;
        if (!va) continue;
        uint32_t sh = atomic_load_explicit(&sample_tab[i].self_hits, memory_order_relaxed);
        uint32_t ih = atomic_load_explicit(&sample_tab[i].incl_hits, memory_order_relaxed);
        if (sh || ih) { rows[nr].va = va; rows[nr].a = sh; rows[nr].b = ih; nr++; }
    }
    qsort(rows, nr, sizeof *rows, cmp_rank_desc);
    rn_log("PROF_VA Top-%d CPU sampled guest VAs (of %u distinct):", PROF_TOP_N, nr);
    double denom = tsamp ? (double)tsamp : 1.0;
    for (uint32_t i = 0; i < nr && i < PROF_TOP_N; i++) {
        rn_log("  #%02u  %5.1f%% self (%6u)  %5.1f%% incl (%6u)  %s!0x%08x",
               i + 1, 100.0 * rows[i].a / denom, rows[i].a,
               100.0 * rows[i].b / denom, rows[i].b, va_img_name(rows[i].va), rows[i].va);
    }

    // 2. Top-25 indirect dispatch (rn_call) targets
    nr = 0;
    for (uint32_t i = 0; i < PROF_TAB_SIZE; i++) {
        uint32_t va = atomic_load_explicit(&call_tab[i].va, memory_order_relaxed);
        if (!va) continue;
        uint32_t cnt = atomic_load_explicit(&call_tab[i].count, memory_order_relaxed);
        if (cnt) { rows[nr].va = va; rows[nr].a = cnt; rows[nr].b = 0; nr++; }
    }
    qsort(rows, nr, sizeof *rows, cmp_rank_desc);
    rn_log("PROF_VA Top-%d indirect dispatch (rn_call) VAs (of %u distinct):", PROF_TOP_N, nr);
    double icd = tic ? (double)tic : 1.0;
    for (uint32_t i = 0; i < nr && i < PROF_TOP_N; i++) {
        rn_log("  #%02u  %5.1f%% (%9u calls)  %s!0x%08x",
               i + 1, 100.0 * rows[i].a / icd, rows[i].a, va_img_name(rows[i].va), rows[i].va);
    }
    free(rows);

    // 3. GEN-0 per-thread CPU share: 500 Hz ticks a thread was running guest code (state 1) vs parked in a host wait
    // (state 2) since the last dump. A thread spinning on QPC/SwitchToThread counts as active: that is the point.
    int nt = atomic_load_explicit(&prof_nthreads, memory_order_acquire);
    if (nt > PROF_MAX_THREADS) nt = PROF_MAX_THREADS;
    for (int i = 0; i < nt; i++) {
        uint32_t a = atomic_exchange_explicit(&prof_threads[i].act, 0, memory_order_relaxed);
        uint32_t d = atomic_exchange_explicit(&prof_threads[i].idl, 0, memory_order_relaxed);
        if (!a && !d) continue;
        rn_log("PROF_VA thread slot %d tidx %d entry %s!0x%08x: active %5.1f%% (%u ticks) idle %u ticks",
               i, prof_threads[i].tidx, prof_threads[i].start_va ? va_img_name(prof_threads[i].start_va) : "main",
               prof_threads[i].start_va, 100.0 * a / (double)(a + d), a, d);
    }
}

void rn_prof_va_present(void) {
    if (__builtin_expect(!rn_prof_va_on, 1)) return;
    if (++present_counter >= dump_interval) {
        present_counter = 0;
        rn_prof_va_dump();
    }
}

void rn_prof_va_init(Ctx *main_ctx) {
    const char *e = getenv("RN_PROF_VA");
    if (!e || !*e || !strcmp(e, "0")) return;
    int v = atoi(e);
    dump_interval = v > 1 ? (uint32_t)v : 300u;
    rn_prof_va_on = 1;
    rn_call_dbg = 1;        // route indirect rn_call through rn_call_slow for target counting
    rn_prof_va_thread_begin(main_ctx);
    pthread_t pt;
    if (pthread_create(&pt, NULL, prof_sampler_fn, NULL) == 0) {
        pthread_detach(pt);
        rn_log("PROF_VA: enabled (500 Hz sampler + rn_call counter, dump every %u Presents)", dump_interval);
    } else {
        rn_log("PROF_VA: enabled (rn_call counter only; sampler pthread_create failed)");
    }
}

void rn_prof_va_stop(void) {
    if (!rn_prof_va_on) return;
    atomic_store_explicit(&sampler_stop, 1, memory_order_relaxed);
    rn_prof_va_dump();
}
