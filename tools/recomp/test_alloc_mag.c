// Verification, adversarial edge-case, multi-thread conservation, Quick Resume drain,
// and 4-core contention benchmark for host/alloc_mag.inc (compiled with host/fast.c).
//
// Build & run:
//   clang -O2 -pthread -Ihost tools/recomp/test_alloc_mag.c host/fast.c -lm -o /tmp/test_alloc_mag && /tmp/test_alloc_mag --bench
//   clang -O1 -g -fsanitize=address,undefined -pthread -Ihost tools/recomp/test_alloc_mag.c host/fast.c -lm -o /tmp/test_alloc_mag_asan && /tmp/test_alloc_mag_asan

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "host.h"

extern int rn_fast_dlmalloc(Ctx *c);
extern int rn_fast_dlfree(Ctx *c);
extern int rn_fast_dlmalloc_std4(Ctx *c);
extern int rn_fast_dlfree_std4(Ctx *c);

// Stubs referenced by x87 hooks in host/fast.c when linked standalone without host/main.c.
_Thread_local uint32_t rn_mxcsr = 0x1f80u;
int rn_nantrace = 0;
void rn_x87ovf(Ctx *c) { (void)c; }

#define GUEST_SZ     (64u * 1024u * 1024u)
#define LOCK_OBJ_VA  0x01b00000u
#define HEAP_START   0x02000000u
#define HEAP_LIMIT   0x03e00000u
#define STACK_BASE   0x03f00000u
#define LOCK_PTR_VA  0x01ad1b2cu
#define LEAST_VA     0x01ad1b58u

static uint8_t *g_mem;

// Simulated real dlmalloc 2.8.3 backend behind one global mutex (mirrors 0x01563fa0 / 0x01564050).
static pthread_mutex_t g_dl_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_bump = HEAP_START;
static uint32_t g_sim_live = 0;
static uint64_t g_sim_malloc_calls = 0;
static uint64_t g_sim_free_calls = 0;

// Simple size-class free list inside the simulated dlmalloc so bench doesn't exhaust 30 MB bump space.
#define SIM_NBINS 128
#define SIM_BIN_CAP 65536
static uint32_t g_sim_fl[SIM_NBINS][SIM_BIN_CAP];
static uint32_t g_sim_fl_n[SIM_NBINS];

// Ownership bitmap indexed by 8-byte heap granule to verify ZERO double-alloc / ZERO corruption.
#define HEAP_GRANULES ((HEAP_LIMIT - HEAP_START) / 8u)
static _Atomic uint8_t g_in_app[HEAP_GRANULES];

static inline uint32_t req2csize(uint32_t req) {
    return req <= 12u ? 16u : ((req + 11u) & ~7u);
}

static void sim_heap_reset(void) {
    pthread_mutex_lock(&g_dl_mu);
    memset(g_mem + HEAP_START, 0, HEAP_LIMIT - HEAP_START);
    g_bump = HEAP_START;
    g_sim_live = 0;
    g_sim_malloc_calls = 0;
    g_sim_free_calls = 0;
    memset(g_sim_fl_n, 0, sizeof g_sim_fl_n);
    memset(g_in_app, 0, sizeof g_in_app);
    pl_st(g_mem + LOCK_PTR_VA, LOCK_OBJ_VA, 4);
    memset(g_mem + LOCK_OBJ_VA, 0, 32);
    pl_st(g_mem + LEAST_VA, HEAP_START, 4);
    pthread_mutex_unlock(&g_dl_mu);
}

static uint32_t sim_dlmalloc(uint32_t req) {
    pthread_mutex_lock(&g_dl_mu);
    g_sim_malloc_calls++;
    uint32_t csize = req2csize(req);
    uint32_t bin = (csize >> 3) - 2u;
    uint32_t ptr = 0;
    if (bin < SIM_NBINS && g_sim_fl_n[bin] > 0) {
        ptr = g_sim_fl[bin][--g_sim_fl_n[bin]];
        uint32_t chunk = ptr - 8u;
        // Restore CINUSE | PINUSE on chunk and PINUSE on next_chunk (single-copy-atomic 32-bit guest stores).
        __atomic_store_n((uint32_t *)(g_mem + chunk + 4u), csize | 3u, __ATOMIC_RELAXED);
        uint32_t nh = __atomic_load_n((uint32_t *)(g_mem + chunk + csize + 4u), __ATOMIC_RELAXED);
        __atomic_store_n((uint32_t *)(g_mem + chunk + csize + 4u), nh | 1u, __ATOMIC_RELAXED);
    } else {
        uint32_t chunk = g_bump;
        if (chunk + csize + 16u > HEAP_LIMIT) {
            pthread_mutex_unlock(&g_dl_mu);
            return 0;
        }
        g_bump += csize;
        __atomic_store_n((uint32_t *)(g_mem + chunk + 0u), 0u, __ATOMIC_RELAXED);
        __atomic_store_n((uint32_t *)(g_mem + chunk + 4u), csize | 3u, __ATOMIC_RELAXED);   // CINUSE | PINUSE
        __atomic_store_n((uint32_t *)(g_mem + chunk + csize + 4u), 1u, __ATOMIC_RELAXED);   // sentinel next PINUSE=1
        ptr = chunk + 8u;
    }
    g_sim_live++;
    pthread_mutex_unlock(&g_dl_mu);
    return ptr;
}

static void sim_dlfree(uint32_t ptr) {
    if (!ptr) return;
    pthread_mutex_lock(&g_dl_mu);
    g_sim_free_calls++;
    uint32_t chunk = ptr - 8u;
    uint32_t head = __atomic_load_n((uint32_t *)(g_mem + chunk + 4u), __ATOMIC_RELAXED);
    assert((head & 2u) != 0);   // Must still be CINUSE=1 when returned to real dlfree!
    uint32_t csize = head & ~7u;
    assert(csize >= 16u && (csize & 7u) == 0);
    uint32_t nh = __atomic_load_n((uint32_t *)(g_mem + chunk + csize + 4u), __ATOMIC_RELAXED);
    assert((nh & 1u) != 0);     // Next chunk must still have PINUSE=1!
    __atomic_store_n((uint32_t *)(g_mem + chunk + 4u), csize | 1u, __ATOMIC_RELAXED);       // clear CINUSE
    __atomic_store_n((uint32_t *)(g_mem + chunk + csize + 4u), nh & ~1u, __ATOMIC_RELAXED); // clear next PINUSE
    uint32_t bin = (csize >> 3) - 2u;
    if (bin < SIM_NBINS && g_sim_fl_n[bin] < SIM_BIN_CAP)
        g_sim_fl[bin][g_sim_fl_n[bin]++] = ptr;
    assert(g_sim_live > 0);
    g_sim_live--;
    pthread_mutex_unlock(&g_dl_mu);
}

static uint32_t drain_guest_cdecl(Ctx *c, uint32_t fn, int n, const uint32_t *args) {
    (void)c;
    assert(fn == 0x01564050u && n == 1);
    // Verify bypass is active by calling rn_fast_dlfree inside drain: must return 0!
    Ctx probe = *c;
    uint32_t sp = STACK_BASE + 0x400u;
    probe.r[ESP] = sp;
    pl_st(g_mem + sp, 0xdeadbeefu, 4);
    pl_st(g_mem + sp + 4u, args[0], 4);
    assert(rn_fast_dlfree(&probe) == 0);
    sim_dlfree(args[0]);
    return 0;
}

static uint32_t call_malloc(Ctx *c, uint32_t sp, uint32_t req, int std4) {
    c->r[ESP] = sp;
    c->ret = 0;
    pl_st(g_mem + sp, 0x00abcdefu, 4);
    pl_st(g_mem + sp + 4u, req, 4);
    int hit = std4 ? rn_fast_dlmalloc_std4(c) : rn_fast_dlmalloc(c);
    if (hit) {
        assert(c->ret == 0x00abcdefu);
        assert(c->r[ESP] == sp + (std4 ? 8u : 4u));
        return c->r[EAX];
    }
    assert(c->r[ESP] == sp);    // Fallback must leave guest state untouched
    return sim_dlmalloc(req);
}

static void call_free(Ctx *c, uint32_t sp, uint32_t ptr, int std4) {
    c->r[ESP] = sp;
    c->ret = 0;
    pl_st(g_mem + sp, 0x00fedcbau, 4);
    pl_st(g_mem + sp + 4u, ptr, 4);
    int hit = std4 ? rn_fast_dlfree_std4(c) : rn_fast_dlfree(c);
    if (hit) {
        assert(c->ret == 0x00fedcbau);
        assert(c->r[ESP] == sp + (std4 ? 8u : 4u));
        return;
    }
    assert(c->r[ESP] == sp);
    sim_dlfree(ptr);
}

static Ctx make_ctx(void) {
    Ctx c;
    memset(&c, 0, sizeof c);
    c.mem = g_mem;
    c.memsz = GUEST_SZ;
    return c;
}

// ---- Test 1: Exact size-class mapping, NULL, stdcall, adversarial chunk rejection, double-free ----
static void test_unit_and_edge_cases(void) {
    sim_heap_reset();
    Ctx c = make_ctx();
    uint32_t sp = STACK_BASE + 0x1000u;

    // 1a. Exact request2size across 0..520 (alloc -> free -> realloc must reuse exact same ptr!)
    for (uint32_t req = 0; req <= 520; req++) {
        uint32_t p1 = call_malloc(&c, sp, req, req & 1);
        assert(p1 >= HEAP_START && (p1 & 7u) == 0);
        uint32_t head_before = pl_ld(g_mem + p1 - 4u, 4);
        call_free(&c, sp, p1, req & 1);
        if (req <= 508u) {
            // Chunk header must be 100% untouched while cached in magazine!
            assert(pl_ld(g_mem + p1 - 4u, 4) == head_before);
            // Re-allocating any size in the same 8B chunk class must hit the magazine and return p1!
            uint32_t p2 = call_malloc(&c, sp, req, (req + 1) & 1);
            assert(p2 == p1);
            // Sentinel must have been cleared on pop.
            uint64_t z;
            memcpy(&z, g_mem + p2, 8);
            assert(z == 0);
            call_free(&c, sp, p2, 0);
        } else {
            // >508 must have fallen back to sim_dlfree (CINUSE cleared)
            assert((pl_ld(g_mem + p1 - 4u, 4) & 2u) == 0);
        }
    }

    // 1b. Size-class boundary check: req=0..12 all share bin 0 (csize=16), req=13..20 share bin 1 (csize=24)
    rn_alloc_mag_drain_all(&c, drain_guest_cdecl);
    assert(g_sim_live == 0);
    uint32_t p12 = call_malloc(&c, sp, 12, 0);
    call_free(&c, sp, p12, 0);
    assert(call_malloc(&c, sp, 0, 0) == p12);
    call_free(&c, sp, p12, 0);
    assert(call_malloc(&c, sp, 11, 0) == p12);
    call_free(&c, sp, p12, 0);

    uint32_t p20 = call_malloc(&c, sp, 20, 0);
    call_free(&c, sp, p20, 0);
    assert(call_malloc(&c, sp, 13, 0) == p20);
    call_free(&c, sp, p20, 0);

    // 1c. free(NULL) cdecl & stdcall
    c.r[ESP] = sp; c.r[EAX] = 0x12345678u;
    pl_st(g_mem + sp, 0x00112233u, 4); pl_st(g_mem + sp + 4u, 0u, 4);
    assert(rn_fast_dlfree(&c) == 1 && c.r[ESP] == sp + 4u && c.ret == 0x00112233u);

    c.r[ESP] = sp; c.r[EAX] = 0x12345678u;
    pl_st(g_mem + sp, 0x00445566u, 4); pl_st(g_mem + sp + 4u, 0u, 4);
    assert(rn_fast_dlfree_std4(&c) == 1 && c.r[ESP] == sp + 8u && c.ret == 0x00445566u && c.r[EAX] == 0u);

    // 1d. Adversarial invalid chunks MUST return 0 without touching memory
    uint32_t adv = sim_dlmalloc(64);
    // Unaligned
    c.r[ESP] = sp; pl_st(g_mem + sp + 4u, adv + 4u, 4);
    assert(rn_fast_dlfree(&c) == 0);
    // Below least_addr
    c.r[ESP] = sp; pl_st(g_mem + sp + 4u, HEAP_START - 16u, 4);
    assert(rn_fast_dlfree(&c) == 0);
    // CINUSE == 0
    uint32_t saved_h = pl_ld(g_mem + adv - 4u, 4);
    pl_st(g_mem + adv - 4u, saved_h & ~2u, 4);
    c.r[ESP] = sp; pl_st(g_mem + sp + 4u, adv, 4);
    assert(rn_fast_dlfree(&c) == 0);
    // IS_MMAPPED (PINUSE=0 && prev_foot bit 0 = 1)
    pl_st(g_mem + adv - 4u, (saved_h & ~1u) | 2u, 4);
    pl_st(g_mem + adv - 8u, 1u, 4);
    c.r[ESP] = sp; pl_st(g_mem + sp + 4u, adv, 4);
    assert(rn_fast_dlfree(&c) == 0);
    // PINUSE=0 && prev_foot bit 0 = 0 (preceded by free chunk!) -> VALID normal chunk, MUST succeed when next PINUSE=1
    pl_st(g_mem + adv - 8u, 32u, 4);
    // First break next_chunk PINUSE=0 -> MUST reject!
    uint32_t csize = saved_h & ~7u;
    uint32_t saved_nh = pl_ld(g_mem + adv - 8u + csize + 4u, 4);
    pl_st(g_mem + adv - 8u + csize + 4u, saved_nh & ~1u, 4);
    c.r[ESP] = sp; pl_st(g_mem + sp + 4u, adv, 4);
    assert(rn_fast_dlfree(&c) == 0);
    // Restore next PINUSE=1 -> NOW valid even with PINUSE=0 (previous chunk free)
    pl_st(g_mem + adv - 8u + csize + 4u, saved_nh | 1u, 4);
    c.r[ESP] = sp; pl_st(g_mem + sp + 4u, adv, 4);
    assert(rn_fast_dlfree(&c) == 1);
    assert(call_malloc(&c, sp, 64, 0) == adv);
    pl_st(g_mem + adv - 4u, saved_h, 4);
    sim_dlfree(adv);

    // 1e. Same-thread double-free immunity
    uint32_t pd = call_malloc(&c, sp, 40, 0);
    call_free(&c, sp, pd, 0);
    call_free(&c, sp, pd, 0);   // duplicate free: MUST be silently dropped, NOT pushed twice!
    uint32_t r1 = call_malloc(&c, sp, 40, 0);
    uint32_t r2 = call_malloc(&c, sp, 40, 0);
    assert(r1 == pd);
    assert(r2 != pd);           // MUST NOT hand out pd twice!
    call_free(&c, sp, r1, 0);
    call_free(&c, sp, r2, 0);

    // 1f. Magic-coincidence non-false-positive (user wrote magic bytes into a LIVE chunk before free)
    uint32_t pm = call_malloc(&c, sp, 48, 0);
    uint64_t magic = ((uint64_t)pm * 0x9E3779B97F4A7C15ULL) ^ 0xD1A110C4CAFEBABEULL;
    memcpy(g_mem + pm, &magic, 8);
    call_free(&c, sp, pm, 0);   // NOT actually cached -> MUST still accept pm!
    assert(call_malloc(&c, sp, 48, 0) == pm);
    call_free(&c, sp, pm, 0);

    // 1g. Quick Resume deadlock-avoidance test (lock held -> drain skips cleanly, no call to guest_cdecl!)
    pl_st(g_mem + LOCK_OBJ_VA, 1u, 4);
    uint32_t live_before = g_sim_live;
    assert(live_before > 0);
    rn_alloc_mag_drain_all(&c, drain_guest_cdecl);
    assert(g_sim_live == live_before);   // skipped safely!
    pl_st(g_mem + LOCK_OBJ_VA, 0u, 4);
    // Also test CS OwningThread != 0
    pl_st(g_mem + LOCK_OBJ_VA + 16u, 0x1234u, 4);
    rn_alloc_mag_drain_all(&c, drain_guest_cdecl);
    assert(g_sim_live == live_before);
    pl_st(g_mem + LOCK_OBJ_VA + 16u, 0u, 4);
    // Now unlocked -> drains 100% cleanly!
    rn_alloc_mag_drain_all(&c, drain_guest_cdecl);
    assert(g_sim_live == 0);

    rn_alloc_mag_thread_exit();
    printf("[PASS] unit & edge cases (exact sizes 0..520, NULL, std4, invalid chunks, double-free, magic coincidence, QR drain)\n");
}

// ---- Test 2: Multi-threaded producer-consumer + thread churn + exact pointer conservation ----
#define STRESS_THREADS 8
#define STRESS_ITERS   150000
#define XFER_RING_SZ   256

static _Atomic uint32_t g_xfer[XFER_RING_SZ];

static void *stress_worker(void *arg) {
    int tid = (int)(intptr_t)arg;
    Ctx c = make_ctx();
    uint32_t sp = STACK_BASE + 0x4000u + (uint32_t)tid * 0x1000u;
    uint32_t rng = 0x13579bdfu ^ ((uint32_t)tid * 0x9e3779b9u);
    uint32_t held[64] = {0};

    for (int it = 0; it < STRESS_ITERS; it++) {
        rng = rng * 1664525u + 1013904223u;
        uint32_t slot = (rng >> 16) & 63u;
        uint32_t req = (rng & 511u);    // 0..511 (mix of cached <=508 and uncached >508)
        if (held[slot]) {
            uint32_t p = held[slot];
            held[slot] = 0;
            uint32_t gi = (p - HEAP_START) >> 3;
            uint8_t prev = atomic_exchange_explicit(&g_in_app[gi], 0, memory_order_acq_rel);
            assert(prev == 1);
            // 25% of frees handed to another thread via lock-free exchange ring (producer-consumer!)
            if ((rng & 0x3000u) == 0) {
                uint32_t ri = (rng >> 24) & (XFER_RING_SZ - 1u);
                uint32_t old = atomic_exchange_explicit(&g_xfer[ri], p, memory_order_acq_rel);
                if (old) call_free(&c, sp, old, it & 1);
            } else {
                call_free(&c, sp, p, it & 1);
            }
        } else {
            uint32_t p = call_malloc(&c, sp, req, it & 1);
            assert(p != 0);
            uint32_t gi = (p - HEAP_START) >> 3;
            uint8_t prev = atomic_exchange_explicit(&g_in_app[gi], 1, memory_order_acq_rel);
            assert(prev == 0);   // ZERO double-allocation allowed!
            held[slot] = p;
        }
        // Periodically test cross-thread double-free immunity on a cached ptr from ring
        if (it == STRESS_ITERS / 2 && tid == 0) {
            uint32_t p = call_malloc(&c, sp, 64, 0);
            call_free(&c, sp, p, 0);
            call_free(&c, sp, p, 0);   // must be ignored
        }
    }
    for (int s = 0; s < 64; s++) {
        if (held[s]) {
            uint32_t gi = (held[s] - HEAP_START) >> 3;
            assert(atomic_exchange_explicit(&g_in_app[gi], 0, memory_order_acq_rel) == 1);
            call_free(&c, sp, held[s], 0);
        }
    }
    rn_alloc_mag_thread_exit();
    return NULL;
}

static void test_mt_stress_and_conservation(void) {
    sim_heap_reset();
    memset(g_xfer, 0, sizeof g_xfer);

    // Run 3 waves of 8 threads to also verify thread-exit magazine recycling across 24 thread lifetimes!
    for (int wave = 0; wave < 3; wave++) {
        pthread_t th[STRESS_THREADS];
        for (int i = 0; i < STRESS_THREADS; i++)
            assert(pthread_create(&th[i], NULL, stress_worker, (void *)(intptr_t)(wave * STRESS_THREADS + i)) == 0);
        for (int i = 0; i < STRESS_THREADS; i++)
            pthread_join(th[i], NULL);
    }

    // Drain any remaining pointers in the cross-thread transfer ring.
    Ctx c = make_ctx();
    uint32_t sp = STACK_BASE + 0x1000u;
    for (int i = 0; i < XFER_RING_SZ; i++) {
        uint32_t p = atomic_exchange(&g_xfer[i], 0);
        if (p) call_free(&c, sp, p, 0);
    }
    rn_alloc_mag_thread_exit();

    // Verify 100% exact conservation after Quick Resume drain!
    rn_alloc_mag_drain_all(&c, drain_guest_cdecl);
    assert(g_sim_live == 0);
    printf("[PASS] MT stress + producer-consumer + 24 thread exits + 100%% conservation (sim_live=0 after drain, sim_malloc=%llu)\n",
           (unsigned long long)g_sim_malloc_calls);
}

// ---- Test 3: Apple M4 1-thread & 4-thread contention benchmark ----
static _Atomic int g_bench_use_mag;
#define BENCH_OPS 500000

static void *bench_worker(void *arg) {
    int tid = (int)(intptr_t)arg;
    int use_mag = atomic_load(&g_bench_use_mag);
    Ctx c = make_ctx();
    uint32_t sp = STACK_BASE + 0x4000u + (uint32_t)tid * 0x1000u;
    uint32_t rng = 0x51a7e11du ^ ((uint32_t)tid * 0x85ebca6bu);
    uint32_t held[16] = {0};
    // Realistic Mafia II game-engine size distribution (16..256 B: Lua/PhysX/scene/string nodes).
    static const uint16_t sizes[16] = {16, 24, 32, 32, 48, 64, 64, 80, 96, 128, 128, 160, 192, 224, 256, 384};

    for (int i = 0; i < BENCH_OPS; i++) {
        rng = rng * 1664525u + 1013904223u;
        uint32_t s = (rng >> 20) & 15u;
        if (held[s]) {
            if (use_mag) call_free(&c, sp, held[s], 0);
            else sim_dlfree(held[s]);
            held[s] = 0;
        } else {
            uint32_t sz = sizes[(rng >> 12) & 15u];
            held[s] = use_mag ? call_malloc(&c, sp, sz, 0) : sim_dlmalloc(sz);
        }
    }
    for (int s = 0; s < 16; s++) {
        if (held[s]) {
            if (use_mag) call_free(&c, sp, held[s], 0);
            else sim_dlfree(held[s]);
        }
    }
    if (use_mag) rn_alloc_mag_thread_exit();
    return NULL;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void run_bench_case(int nthreads) {
    double t_base, t_mag;
    uint64_t locks_base, locks_mag;

    for (int mode = 0; mode < 2; mode++) {
        sim_heap_reset();
        atomic_store(&g_bench_use_mag, mode);
        pthread_t th[8];
        double t0 = now_s();
        for (int i = 0; i < nthreads; i++)
            assert(pthread_create(&th[i], NULL, bench_worker, (void *)(intptr_t)i) == 0);
        for (int i = 0; i < nthreads; i++)
            pthread_join(th[i], NULL);
        double dt = now_s() - t0;
        uint64_t locks = g_sim_malloc_calls + g_sim_free_calls;
        if (mode == 0) { t_base = dt; locks_base = locks; }
        else {
            t_mag = dt; locks_mag = locks;
            Ctx c = make_ctx();
            rn_alloc_mag_drain_all(&c, drain_guest_cdecl);
            assert(g_sim_live == 0);
        }
    }
    double total_ops = (double)nthreads * BENCH_OPS;
    printf("[BENCH %dT] locked dlmalloc: %.2f M ops/s (%.1f ns/op, %llu locks) | alloc_mag: %.2f M ops/s (%.1f ns/op, %llu locks) -> %.2fx faster, %.3f%% locks eliminated\n",
           nthreads,
           total_ops / t_base / 1e6, t_base * 1e9 / total_ops, (unsigned long long)locks_base,
           total_ops / t_mag / 1e6, t_mag * 1e9 / total_ops, (unsigned long long)locks_mag,
           t_base / t_mag, 100.0 * (1.0 - (double)locks_mag / (double)locks_base));
}

int main(int argc, char **argv) {
    g_mem = calloc(1, GUEST_SZ);
    assert(g_mem != NULL);

    if (getenv("RN_TEST_OPTOUT")) {
        sim_heap_reset();
        Ctx c = make_ctx();
        uint32_t sp = STACK_BASE + 0x1000u;
        uint32_t p = sim_dlmalloc(32);
        c.r[ESP] = sp; pl_st(g_mem + sp + 4u, p, 4);
        assert(rn_fast_dlfree(&c) == 0);
        c.r[ESP] = sp; pl_st(g_mem + sp + 4u, 32u, 4);
        assert(rn_fast_dlmalloc(&c) == 0);
        sim_dlfree(p);
        printf("[PASS] opt-out gate (%s)\n", getenv("RN_TEST_OPTOUT"));
        free(g_mem);
        return 0;
    }

    test_unit_and_edge_cases();
    test_mt_stress_and_conservation();

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--bench")) {
            run_bench_case(1);
            run_bench_case(4);
        }
    }
    free(g_mem);
    return 0;
}
