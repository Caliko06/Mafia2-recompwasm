// Bonwick-Adams (USENIX 2001) per-thread lock-free magazine + 128-byte-sharded depot shim
// for GOG mafia2.exe's statically linked dlmalloc 2.8.3 wrappers:
//   0x01563fa0  cdecl   void *malloc(size_t)        -> 0x0062d4b0 (dlmalloc) under [0x01ad1b2c]+4 CS
//   0x01564050  cdecl   void  free(void *)          -> 0x0062d740 (dlfree)   under [0x01ad1b2c]+4 CS
//   0x01569f40  stdcall void *malloc_s(size_t)      -> 0x01563fa0, ret 4
//   0x01569f50  stdcall void  free_s(void *)        -> if (p) 0x01564050, ret 4
//
// Why: RN_PROF_VA measured 8.9% self / 13%+ inclusive CPU across 18+ concurrent workers contending
// on the single global dlmalloc CRITICAL_SECTION ([0x01ad1b2c]+4). Intercepted chunks remain valid
// CINUSE=1 dlmalloc chunks (zero writes to chunk headers -> zero race with dlfree(prev) clearing
// PINUSE), so realloc / _msize / direct dlfree work transparently with zero guest memory corruption.
//
// Double-free safety: cached chunks store a pointer-salted 64-bit sentinel in payload [ptr..ptr+7]
// (strictly disjoint from all dlmalloc headers for every csize >= 16). On free(), a 1-load check
// detects any cached duplicate (same-thread or cross-thread) and verifies before ignoring as a no-op
// (matching dlfree 0x0062d75e's CINUSE==0 silent return).
//
// Quick Resume safety: host/snap.c calls rn_alloc_mag_drain_all() after threads_quiesced(), which
// verifies [0x01ad1b2c] is unlocked, enables bypass, and returns 100% of cached chunks to 0x01564050.
// Opt-out: RN_NO_ALLOC_MAG=1 or RN_NO_FAST=1. Optional stats on exit: RN_ALLOC_MAG_STAT=1.

#include <stdalign.h>
#include <stddef.h>

#define DLMALLOC_LOCK_PTR_VA 0x01ad1b2cu
#define DLMALLOC_LEAST_VA    0x01ad1b58u
#define DLMALLOC_MALLOC_VA   0x01563fa0u
#define DLMALLOC_FREE_VA     0x01564050u

#define ALLOC_MAX_REQ   508u    // (508 + 11) & ~7 == 512 (matches 0x0062d4c4 & 0x0062d664)
#define ALLOC_MAX_CSIZE 512u
#define ALLOC_NBINS     63u     // chunk sizes 16, 24, 32, ..., 512 (8-byte steps)
#define ALLOC_MAG_CAP   32u
#define ALLOC_MAG_BATCH 16u
#define ALLOC_MAG_MAX_B 262144u // 256 KiB per-thread retention budget
#define ALLOC_MAX_MAGS  64u     // 64 * 8 KiB = 512 KiB BSS
#define ALLOC_DEPOT_MAX 8u      // up to 8 batches (128 ptrs) per size class

// Exactly 8,192 bytes (64 x 128-byte Apple Silicon cache lines) per thread magazine:
// Line 0 (128 B): metadata + bin counts + thread-private stats; Lines 1..63: pointer stacks.
typedef struct {
    alignas(128) _Atomic uint32_t in_use;
    uint32_t bytes;
    uint8_t n[ALLOC_NBINS];
    uint8_t _pad0;
    uint64_t stat_m_hit, stat_m_dep, stat_m_miss;
    uint64_t stat_f_hit, stat_f_dep, stat_f_miss, stat_dup;
    uint32_t ptrs[ALLOC_NBINS][ALLOC_MAG_CAP];
} AllocMag;

// Per-size-class sharded global depot (isolated on 128-byte cache lines -> zero cross-bin false sharing).
typedef struct {
    alignas(128) _Atomic uint32_t lock;
    _Atomic uint32_t nbatches;
    uint8_t bcount[ALLOC_DEPOT_MAX];
    uint32_t batch[ALLOC_DEPOT_MAX][ALLOC_MAG_BATCH];
} AllocDepotBin;

_Static_assert(sizeof(AllocMag) == 8192, "AllocMag must be 64 x 128-byte cache lines");
_Static_assert(offsetof(AllocMag, ptrs) == 128, "AllocMag header must fit in 1 x 128-byte cache line");
_Static_assert(alignof(AllocMag) == 128, "AllocMag must be 128-byte aligned");
_Static_assert(alignof(AllocDepotBin) == 128 && (sizeof(AllocDepotBin) % 128) == 0,
               "AllocDepotBin must be 128-byte aligned and padded");

static AllocMag g_alloc_mags[ALLOC_MAX_MAGS];
static AllocDepotBin g_alloc_depot[ALLOC_NBINS];

// Read-mostly control globals isolated from contended magazines/depots.
static alignas(128) _Atomic int g_alloc_mag_env = -1;
static _Atomic int g_loki_mag_env = -1;
static _Atomic int g_alloc_mag_bypass = 0;
static _Atomic uint32_t g_alloc_mag_used = 0;
static _Atomic int g_alloc_mag_stat_on = 0;
static __thread AllocMag *t_alloc_mag = NULL;

static void alloc_mag_dump_stats(void) {
    uint64_t mh = 0, md = 0, mm = 0, fh = 0, fd = 0, fm = 0, dup = 0, live_b = 0;
    for (uint32_t i = 0; i < ALLOC_MAX_MAGS; i++) {
        mh  += g_alloc_mags[i].stat_m_hit;
        md  += g_alloc_mags[i].stat_m_dep;
        mm  += g_alloc_mags[i].stat_m_miss;
        fh  += g_alloc_mags[i].stat_f_hit;
        fd  += g_alloc_mags[i].stat_f_dep;
        fm  += g_alloc_mags[i].stat_f_miss;
        dup += g_alloc_mags[i].stat_dup;
        live_b += g_alloc_mags[i].bytes;
    }
    uint64_t dep_ptrs = 0;
    for (uint32_t b = 0; b < ALLOC_NBINS; b++) {
        uint32_t nb = atomic_load_explicit(&g_alloc_depot[b].nbatches, memory_order_relaxed);
        for (uint32_t k = 0; k < nb && k < ALLOC_DEPOT_MAX; k++) dep_ptrs += g_alloc_depot[b].bcount[k];
    }
    fprintf(stderr,
            "alloc_mag: malloc hit=%llu depot=%llu miss=%llu | free hit=%llu depot=%llu miss=%llu dup=%llu | cached=%llu B depot_ptrs=%llu\n",
            (unsigned long long)mh, (unsigned long long)md, (unsigned long long)mm,
            (unsigned long long)fh, (unsigned long long)fd, (unsigned long long)fm,
            (unsigned long long)dup, (unsigned long long)live_b, (unsigned long long)dep_ptrs);
}

static __attribute__((cold, noinline)) int alloc_mag_init(void) {
    const char *e = getenv("RN_NO_ALLOC_MAG");
    int on = !(e && *e && strcmp(e, "0") != 0);
    const char *se = getenv("RN_ALLOC_MAG_STAT");
    if (se && *se && strcmp(se, "0") != 0) {
        if (atomic_exchange_explicit(&g_alloc_mag_stat_on, 1, memory_order_acq_rel) == 0)
            atexit(alloc_mag_dump_stats);
    }
    // Opt-in via RN_LOKI_MAG=1: default-on triggered a 40000015 dlfree abort on Exit Game
    // (tools/exit_test.sh: 0x150cf40 -> 0x401a06 -> 0x1569f5e -> 0x1564085; clean with RN_NO_LOKI_MAG=1).
    const char *le = getenv("RN_LOKI_MAG");
    int lon = on && (le && *le && strcmp(le, "0") != 0);
    atomic_store_explicit(&g_loki_mag_env, lon, memory_order_release);
    atomic_store_explicit(&g_alloc_mag_env, on, memory_order_release);
    return on;
}

// Sticky boot-time gate for Loki SmallObjAllocator/FixedAllocator replacement.
// Unlike alloc_mag_on(), NEVER flips to 0 during g_alloc_mag_bypass so Loki pointers
// and dlmalloc pointers are never mixed in the same process.
static inline int loki_mag_on(void) {
#ifdef RN_REF_MAP
    return 0;
#else
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    int on = atomic_load_explicit(&g_loki_mag_env, memory_order_relaxed);
    if (__builtin_expect(on >= 0, 1)) return on;
    alloc_mag_init();
    return atomic_load_explicit(&g_loki_mag_env, memory_order_acquire);
#endif
}

static inline int alloc_mag_on(void) {
#ifdef RN_REF_MAP
    return 0;   // Unicorn single-function difftest expects exact guest heap bytes
#else
    if (__builtin_expect(!rn_fast_on(), 0)) return 0;
    if (__builtin_expect(atomic_load_explicit(&g_alloc_mag_bypass, memory_order_relaxed), 0)) return 0;
    int on = atomic_load_explicit(&g_alloc_mag_env, memory_order_relaxed);
    return __builtin_expect(on >= 0, 1) ? on : alloc_mag_init();
#endif
}

static inline uint64_t alloc_mag_magic(uint32_t ptr) {
    return ((uint64_t)ptr * 0x9E3779B97F4A7C15ULL) ^ 0xD1A110C4CAFEBABEULL;
}

static __attribute__((cold, noinline)) AllocMag *alloc_mag_claim(void) {
    for (uint32_t i = 0; i < ALLOC_MAX_MAGS; i++) {
        uint32_t expected = 0;
        if (atomic_compare_exchange_strong_explicit(&g_alloc_mags[i].in_use, &expected, 1u,
                                                    memory_order_acquire, memory_order_relaxed)) {
            t_alloc_mag = &g_alloc_mags[i];
            return t_alloc_mag;
        }
    }
    return NULL;
}

static inline AllocMag *alloc_mag_get(void) {
    AllocMag *m = t_alloc_mag;
    return __builtin_expect(m != NULL, 1) ? m : alloc_mag_claim();
}

static inline void depot_lock(AllocDepotBin *d) {
    while (atomic_exchange_explicit(&d->lock, 1u, memory_order_acquire) != 0u) {
        while (atomic_load_explicit(&d->lock, memory_order_relaxed) != 0u) {
#if defined(__aarch64__)
            __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
            __asm__ __volatile__("pause");
#endif
        }
    }
}

static inline void depot_unlock(AllocDepotBin *d) {
    atomic_store_explicit(&d->lock, 0u, memory_order_release);
}

static int depot_push(uint32_t bin, const uint32_t *ptrs, uint32_t count) {
    AllocDepotBin *d = &g_alloc_depot[bin];
    if (atomic_load_explicit(&d->nbatches, memory_order_relaxed) >= ALLOC_DEPOT_MAX) return 0;
    depot_lock(d);
    uint32_t nb = atomic_load_explicit(&d->nbatches, memory_order_relaxed);
    if (nb >= ALLOC_DEPOT_MAX) {
        depot_unlock(d);
        return 0;
    }
    memcpy(d->batch[nb], ptrs, count * sizeof(uint32_t));
    d->bcount[nb] = (uint8_t)count;
    atomic_store_explicit(&d->nbatches, nb + 1u, memory_order_release);
    depot_unlock(d);
    return 1;
}

static uint32_t depot_pop(uint32_t bin, uint32_t *dst) {
    AllocDepotBin *d = &g_alloc_depot[bin];
    if (atomic_load_explicit(&d->nbatches, memory_order_acquire) == 0u) return 0;
    depot_lock(d);
    uint32_t nb = atomic_load_explicit(&d->nbatches, memory_order_relaxed);
    if (nb == 0u) {
        depot_unlock(d);
        return 0;
    }
    nb--;
    uint32_t count = d->bcount[nb];
    memcpy(dst, d->batch[nb], count * sizeof(uint32_t));
    atomic_store_explicit(&d->nbatches, nb, memory_order_release);
    depot_unlock(d);
    return count;
}

// Cold-path exact double-free verification: only called when [ptr..ptr+7] matches the 64-bit
// pointer-salted sentinel (probability 2^-64 for live user payloads, 100% for cached duplicates).
static __attribute__((cold, noinline)) int alloc_mag_contains(const AllocMag *self, uint32_t bin, uint32_t ptr) {
    uint32_t n = self->n[bin];
    for (uint32_t i = 0; i < n; i++)
        if (self->ptrs[bin][i] == ptr) return 1;

    AllocDepotBin *d = &g_alloc_depot[bin];
    if (atomic_load_explicit(&d->nbatches, memory_order_acquire) > 0u) {
        depot_lock(d);
        uint32_t nb = atomic_load_explicit(&d->nbatches, memory_order_relaxed);
        for (uint32_t k = 0; k < nb; k++) {
            uint32_t bc = d->bcount[k];
            for (uint32_t j = 0; j < bc; j++) {
                if (d->batch[k][j] == ptr) {
                    depot_unlock(d);
                    return 1;
                }
            }
        }
        depot_unlock(d);
    }

    for (uint32_t m = 0; m < ALLOC_MAX_MAGS; m++) {
        const AllocMag *other = &g_alloc_mags[m];
        if (other == self) continue;
        uint32_t on = __atomic_load_n(&other->n[bin], __ATOMIC_ACQUIRE);
        if (on > ALLOC_MAG_CAP) on = ALLOC_MAG_CAP;
        for (uint32_t j = 0; j < on; j++)
            if (__atomic_load_n(&other->ptrs[bin][j], __ATOMIC_RELAXED) == ptr) return 1;
    }
    return 0;
}

static inline int alloc_mag_malloc_impl(Ctx *c, uint32_t pop_bytes) {
    if (__builtin_expect(!alloc_mag_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 8u) || fast_ref_gap(sp, 8u), 0)) return 0;
    uint32_t req = pl_ld(c->mem + sp + 4u, 4);
    if (__builtin_expect(req > ALLOC_MAX_REQ, 0)) return 0;
    AllocMag *mag = alloc_mag_get();
    if (__builtin_expect(!mag, 0)) return 0;

    uint32_t csize = (req <= 12u) ? 16u : ((req + 11u) & ~7u);
    uint32_t bin = (csize >> 3) - 2u;
    uint8_t cnt = mag->n[bin];
    uint32_t ptr;
    if (__builtin_expect(cnt > 0u, 1)) {
        cnt--;
        ptr = mag->ptrs[bin][cnt];
        __atomic_store_n(&mag->n[bin], cnt, __ATOMIC_RELAXED);
        mag->bytes -= csize;
        mag->stat_m_hit++;
    } else {
        uint32_t got = depot_pop(bin, mag->ptrs[bin]);
        if (!got) {
            mag->stat_m_miss++;
            return 0;
        }
        got--;
        ptr = mag->ptrs[bin][got];
        __atomic_store_n(&mag->n[bin], (uint8_t)got, __ATOMIC_RELAXED);
        mag->bytes += got * csize;
        mag->stat_m_dep++;
    }

    uint64_t zero = 0;
    memcpy(c->mem + ptr, &zero, 8);
    c->r[EAX] = ptr;
    c->ret = pl_ld(c->mem + sp, 4);
    c->r[ESP] = sp + pop_bytes;
    return 1;
}

static inline int alloc_mag_free_impl(Ctx *c, uint32_t pop_bytes, int is_std4) {
    if (__builtin_expect(!alloc_mag_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 8u) || fast_ref_gap(sp, 8u), 0)) return 0;
    uint32_t ptr = pl_ld(c->mem + sp + 4u, 4);
    if (__builtin_expect(ptr == 0u, 0)) {
        if (!is_std4) {
            // 0x01564050 touches [0x01ad1b2c] before checking ptr==0; confirm heap lock ptr is live.
            if (!fast_ok(c, DLMALLOC_LOCK_PTR_VA, 4u)) return 0;
            uint32_t lp = pl_ld(c->mem + DLMALLOC_LOCK_PTR_VA, 4);
            if (lp < LOW || (uint64_t)lp + 28u > c->memsz) return 0;
        } else {
            c->r[EAX] = 0;
        }
        c->ret = pl_ld(c->mem + sp, 4);
        c->r[ESP] = sp + pop_bytes;
        return 1;
    }

    // Validate all dlmalloc 2.8.3 (0x0062d740) chunk invariants before caching.
    if (__builtin_expect((ptr & 7u) != 0u || ptr < LOW + 8u || ptr >= c->memsz, 0)) return 0;
    if (__builtin_expect(!fast_ok(c, DLMALLOC_LOCK_PTR_VA, 4u) || !fast_ok(c, DLMALLOC_LEAST_VA, 4u), 0)) return 0;
    uint32_t lock_ptr = pl_ld(c->mem + DLMALLOC_LOCK_PTR_VA, 4);
    uint32_t least = __atomic_load_n((uint32_t *)(c->mem + DLMALLOC_LEAST_VA), __ATOMIC_RELAXED);
    if (__builtin_expect(lock_ptr < LOW || (uint64_t)lock_ptr + 28u > c->memsz || least < LOW || least >= c->memsz, 0))
        return 0;

    uint32_t chunk = ptr - 8u;
    if (__builtin_expect(chunk < least, 0)) return 0;
    uint32_t head = __atomic_load_n((uint32_t *)(c->mem + chunk + 4u), __ATOMIC_RELAXED);
    if (__builtin_expect((head & 2u) == 0u, 0)) return 0;  // !CINUSE -> fall back to dlfree (ignores double-free)
    if (__builtin_expect((head & 1u) == 0u, 0)) {
        // PINUSE==0: reject IS_MMAPPED chunks (prev_foot bit 0 set) per 0x0062d77b..0x0062d783.
        uint32_t pfoot = __atomic_load_n((uint32_t *)(c->mem + chunk), __ATOMIC_RELAXED);
        if (pfoot & 1u) return 0;
    }
    uint32_t csize = head & ~7u;
    if (__builtin_expect(csize < 16u || csize > ALLOC_MAX_CSIZE, 0)) return 0;
    uint64_t next_chunk = (uint64_t)chunk + csize;
    if (__builtin_expect(next_chunk + 8u > c->memsz || fast_ref_gap(chunk, csize + 8u), 0)) return 0;
    uint32_t next_head = __atomic_load_n((uint32_t *)(c->mem + next_chunk + 4u), __ATOMIC_RELAXED);
    if (__builtin_expect((next_head & 1u) == 0u, 0)) return 0;  // next chunk must have PINUSE=1

    AllocMag *mag = alloc_mag_get();
    if (__builtin_expect(!mag, 0)) return 0;

    uint32_t bin = (csize >> 3) - 2u;
    uint64_t magic = alloc_mag_magic(ptr), cur_p0;
    memcpy(&cur_p0, c->mem + ptr, 8);
    if (__builtin_expect(cur_p0 == magic, 0)) {
        if (alloc_mag_contains(mag, bin, ptr)) {
            mag->stat_dup++;
            c->ret = pl_ld(c->mem + sp, 4);
            c->r[ESP] = sp + pop_bytes;
            return 1;
        }
    }

    uint8_t cnt = mag->n[bin];
    if (__builtin_expect(cnt >= ALLOC_MAG_CAP || mag->bytes + csize > ALLOC_MAG_MAX_B, 0)) {
        if (cnt >= ALLOC_MAG_BATCH && depot_push(bin, &mag->ptrs[bin][cnt - ALLOC_MAG_BATCH], ALLOC_MAG_BATCH)) {
            cnt -= ALLOC_MAG_BATCH;
            __atomic_store_n(&mag->n[bin], cnt, __ATOMIC_RELAXED);
            mag->bytes -= ALLOC_MAG_BATCH * csize;
            mag->stat_f_dep++;
        } else if (cnt >= ALLOC_MAG_CAP || mag->bytes + csize > ALLOC_MAG_MAX_B) {
            mag->stat_f_miss++;
            return 0;   // Magazine & depot full: return to real dlmalloc so heap stays bounded
        }
    }

    memcpy(c->mem + ptr, &magic, 8);
    __atomic_store_n(&mag->ptrs[bin][cnt], ptr, __ATOMIC_RELAXED);
    __atomic_store_n(&mag->n[bin], (uint8_t)(cnt + 1u), __ATOMIC_RELAXED);
    mag->bytes += csize;
    mag->stat_f_hit++;
    if (__builtin_expect(atomic_load_explicit(&g_alloc_mag_used, memory_order_relaxed) == 0u, 0))
        atomic_store_explicit(&g_alloc_mag_used, 1u, memory_order_release);

    c->ret = pl_ld(c->mem + sp, 4);
    c->r[ESP] = sp + pop_bytes;
    return 1;
}

int rn_fast_dlmalloc(Ctx *c)      { return alloc_mag_malloc_impl(c, 4u); }
int rn_fast_dlfree(Ctx *c)        { return alloc_mag_free_impl(c, 4u, 0); }
int rn_fast_dlmalloc_std4(Ctx *c) { return alloc_mag_malloc_impl(c, 8u); }
int rn_fast_dlfree_std4(Ctx *c)   { return alloc_mag_free_impl(c, 8u, 1); }

// ---- SPEC-B1: Thread-safe Loki SmallObjAllocator / FixedAllocator replacement ----
// Replaces the 5-VA atomic boundary in GOG mafia2.exe:
//   0x00410300  SmallObjAllocator::Allocate(size_t)          __thiscall ret 4
//   0x00410260  FixedAllocator::Allocate(size_t)             __thiscall ret 4 (reads [ecx+0x24])
//   0x0040edf0  SmallObjAllocator::Deallocate(void*, size_t) __thiscall ret 8 (incl. 42 E9 tail-jmps)
//   0x0040def0  FixedAllocator::VicinityFind(void*)          __thiscall ret 4 (pure leaf)
//   0x0040e280  FixedAllocator::DoDeallocate(void*)          __thiscall ret 4 (28 paired sites)
// On magazine miss, bypass, or req > 508 (e.g. g_1cc8ef0's 648 B class), routes to guest
// dlmalloc/dlfree (0x01563fa0 / 0x01564050) via call_guest_cdecl — NEVER falls back to lifted Loki.

static inline int alloc_mag_try_malloc_ptr(Ctx *c, uint32_t req, uint32_t *out_ptr) {
    if (__builtin_expect(!alloc_mag_on() || req > ALLOC_MAX_REQ, 0)) return 0;
    AllocMag *mag = alloc_mag_get();
    if (__builtin_expect(!mag, 0)) return 0;

    uint32_t csize = (req <= 12u) ? 16u : ((req + 11u) & ~7u);
    uint32_t bin = (csize >> 3) - 2u;
    uint8_t cnt = mag->n[bin];
    uint32_t ptr;
    if (__builtin_expect(cnt > 0u, 1)) {
        cnt--;
        ptr = mag->ptrs[bin][cnt];
        __atomic_store_n(&mag->n[bin], cnt, __ATOMIC_RELAXED);
        mag->bytes -= csize;
        mag->stat_m_hit++;
    } else {
        uint32_t got = depot_pop(bin, mag->ptrs[bin]);
        if (!got) {
            mag->stat_m_miss++;
            return 0;
        }
        got--;
        ptr = mag->ptrs[bin][got];
        __atomic_store_n(&mag->n[bin], (uint8_t)got, __ATOMIC_RELAXED);
        mag->bytes += got * csize;
        mag->stat_m_dep++;
    }
    uint64_t zero = 0;
    memcpy(c->mem + ptr, &zero, 8);
    *out_ptr = ptr;
    return 1;
}

static inline int alloc_mag_try_free_ptr(Ctx *c, uint32_t ptr) {
    if (__builtin_expect(!alloc_mag_on(), 0)) return 0;
    if (__builtin_expect((ptr & 7u) != 0u || ptr < LOW + 8u || ptr >= c->memsz, 0)) return 0;
    if (__builtin_expect(!fast_ok(c, DLMALLOC_LOCK_PTR_VA, 4u) || !fast_ok(c, DLMALLOC_LEAST_VA, 4u), 0)) return 0;
    uint32_t lock_ptr = pl_ld(c->mem + DLMALLOC_LOCK_PTR_VA, 4);
    uint32_t least = __atomic_load_n((uint32_t *)(c->mem + DLMALLOC_LEAST_VA), __ATOMIC_RELAXED);
    if (__builtin_expect(lock_ptr < LOW || (uint64_t)lock_ptr + 28u > c->memsz || least < LOW || least >= c->memsz, 0))
        return 0;

    uint32_t chunk = ptr - 8u;
    if (__builtin_expect(chunk < least, 0)) return 0;
    uint32_t head = __atomic_load_n((uint32_t *)(c->mem + chunk + 4u), __ATOMIC_RELAXED);
    if (__builtin_expect((head & 2u) == 0u, 0)) return 0;
    if (__builtin_expect((head & 1u) == 0u, 0)) {
        uint32_t pfoot = __atomic_load_n((uint32_t *)(c->mem + chunk), __ATOMIC_RELAXED);
        if (pfoot & 1u) return 0;
    }
    uint32_t csize = head & ~7u;
    if (__builtin_expect(csize < 16u || csize > ALLOC_MAX_CSIZE, 0)) return 0;
    uint64_t next_chunk = (uint64_t)chunk + csize;
    if (__builtin_expect(next_chunk + 8u > c->memsz || fast_ref_gap(chunk, csize + 8u), 0)) return 0;
    uint32_t next_head = __atomic_load_n((uint32_t *)(c->mem + next_chunk + 4u), __ATOMIC_RELAXED);
    if (__builtin_expect((next_head & 1u) == 0u, 0)) return 0;

    AllocMag *mag = alloc_mag_get();
    if (__builtin_expect(!mag, 0)) return 0;

    uint32_t bin = (csize >> 3) - 2u;
    uint64_t magic = alloc_mag_magic(ptr), cur_p0;
    memcpy(&cur_p0, c->mem + ptr, 8);
    if (__builtin_expect(cur_p0 == magic, 0)) {
        if (alloc_mag_contains(mag, bin, ptr)) {
            mag->stat_dup++;
            return 1;
        }
    }

    uint8_t cnt = mag->n[bin];
    if (__builtin_expect(cnt >= ALLOC_MAG_CAP || mag->bytes + csize > ALLOC_MAG_MAX_B, 0)) {
        if (cnt >= ALLOC_MAG_BATCH && depot_push(bin, &mag->ptrs[bin][cnt - ALLOC_MAG_BATCH], ALLOC_MAG_BATCH)) {
            cnt -= ALLOC_MAG_BATCH;
            __atomic_store_n(&mag->n[bin], cnt, __ATOMIC_RELAXED);
            mag->bytes -= ALLOC_MAG_BATCH * csize;
            mag->stat_f_dep++;
        } else if (cnt >= ALLOC_MAG_CAP || mag->bytes + csize > ALLOC_MAG_MAX_B) {
            mag->stat_f_miss++;
            return 0;
        }
    }

    memcpy(c->mem + ptr, &magic, 8);
    __atomic_store_n(&mag->ptrs[bin][cnt], ptr, __ATOMIC_RELAXED);
    __atomic_store_n(&mag->n[bin], (uint8_t)(cnt + 1u), __ATOMIC_RELAXED);
    mag->bytes += csize;
    mag->stat_f_hit++;
    if (__builtin_expect(atomic_load_explicit(&g_alloc_mag_used, memory_order_relaxed) == 0u, 0))
        atomic_store_explicit(&g_alloc_mag_used, 1u, memory_order_release);
    return 1;
}

static inline int loki_alloc_common(Ctx *c, uint32_t sp, uint32_t req) {
    uint32_t ptr = 0;
    if (!alloc_mag_try_malloc_ptr(c, req, &ptr)) {
        uint32_t arg = req;
        ptr = call_guest_cdecl(c, DLMALLOC_MALLOC_VA, 1, &arg);
        if (c->halt || c->skipped) return 1;
    }
    c->r[EAX] = ptr;
    c->ret = pl_ld(c->mem + sp, 4);
    c->r[ESP] = sp + 8u;
    return 1;
}

static inline int loki_free_common(Ctx *c, uint32_t sp, uint32_t ptr, uint32_t pop_bytes) {
    if (ptr != 0u && !alloc_mag_try_free_ptr(c, ptr)) {
        uint32_t arg = ptr;
        call_guest_cdecl(c, DLMALLOC_FREE_VA, 1, &arg);
        if (c->halt || c->skipped) return 1;
    }
    c->ret = pl_ld(c->mem + sp, 4);
    c->r[ESP] = sp + pop_bytes;
    return 1;
}

// 0x00410300: SmallObjAllocator::Allocate(size_t req) __thiscall ret 4
int rn_fast_loki_alloc(Ctx *c) {
    if (__builtin_expect(!loki_mag_on(), 0)) return 0;
    uint32_t sp = c->r[ESP], self = c->r[ECX];
    if (__builtin_expect(!fast_ok(c, sp, 8u) || !fast_ok(c, self, 0x14u), 0)) return 0;
    uint32_t req = pl_ld(c->mem + sp + 4u, 4);
    uint32_t cfg_lo = pl_ld(c->mem + self + 0x0cu, 4);
    uint32_t cfg_hi = pl_ld(c->mem + self + 0x10u, 4);
    uint32_t n = (cfg_hi >= cfg_lo) ? ((cfg_hi - cfg_lo) / 12u) : 0u;
    if (__builtin_expect(n == 0u || !fast_ok(c, cfg_lo + (n - 1u) * 12u, 4u), 0)) {
        c->r[EAX] = 0;
        c->ret = pl_ld(c->mem + sp, 4);
        c->r[ESP] = sp + 8u;
        return 1;
    }
    uint32_t max_obj = pl_ld(c->mem + cfg_lo + (n - 1u) * 12u, 4);
    if (__builtin_expect(req > max_obj, 0)) {
        c->r[EAX] = 0;
        c->ret = pl_ld(c->mem + sp, 4);
        c->r[ESP] = sp + 8u;
        return 1;
    }
    return loki_alloc_common(c, sp, req);
}

// 0x00410260: FixedAllocator::Allocate(size_t ignored) __thiscall ret 4
// Reads authoritative blockSize from [ecx+0x24] (matching 0x41027e/0x41029c/0x4102e8).
int rn_fast_loki_fixed_alloc(Ctx *c) {
    if (__builtin_expect(!loki_mag_on(), 0)) return 0;
    uint32_t sp = c->r[ESP], fa = c->r[ECX];
    if (__builtin_expect(!fast_ok(c, sp, 8u) || !fast_ok(c, fa + 0x24u, 4u), 0)) return 0;
    uint32_t req = pl_ld(c->mem + fa + 0x24u, 4);
    return loki_alloc_common(c, sp, req);
}

// 0x0040edf0: SmallObjAllocator::Deallocate(void *ptr, size_t size) __thiscall ret 8
int rn_fast_loki_dealloc(Ctx *c) {
    if (__builtin_expect(!loki_mag_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 12u), 0)) return 0;
    uint32_t ptr = pl_ld(c->mem + sp + 4u, 4);
    return loki_free_common(c, sp, ptr, 12u);
}

// 0x0040def0: FixedAllocator::VicinityFind(void *ptr) __thiscall ret 4 (pure leaf; snap_leaf_gog.inc)
// All 28/28 call sites in GOG mafia2.exe store EAX -> [fa+0x1c] and call 0x40e280 immediately.
int rn_fast_loki_vicinity(Ctx *c) {
    if (__builtin_expect(!loki_mag_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 8u), 0)) return 0;
    c->r[EAX] = 0;
    c->ret = pl_ld(c->mem + sp, 4);
    c->r[ESP] = sp + 8u;
    return 1;
}

// 0x0040e280: FixedAllocator::DoDeallocate(void *ptr) __thiscall ret 4
int rn_fast_loki_dodealloc(Ctx *c) {
    if (__builtin_expect(!loki_mag_on(), 0)) return 0;
    uint32_t sp = c->r[ESP];
    if (__builtin_expect(!fast_ok(c, sp, 8u), 0)) return 0;
    uint32_t ptr = pl_ld(c->mem + sp + 4u, 4);
    return loki_free_common(c, sp, ptr, 8u);
}

// Called on the exiting thread itself by host/dispatch.c dispatch_thread_exit().
// Flushes cached pointers into the sharded global depot; any pointers left when a depot bin
// is already full stay safely inside this magazine slot for the next thread or Quick Resume drain.
void rn_alloc_mag_thread_exit(void) {
    AllocMag *mag = t_alloc_mag;
    if (!mag) return;
    for (uint32_t b = 0; b < ALLOC_NBINS; b++) {
        uint32_t csize = (b + 2u) << 3;
        while (mag->n[b] > 0u) {
            uint32_t take = mag->n[b] >= ALLOC_MAG_BATCH ? ALLOC_MAG_BATCH : mag->n[b];
            if (!depot_push(b, &mag->ptrs[b][mag->n[b] - take], take)) break;
            __atomic_store_n(&mag->n[b], (uint8_t)(mag->n[b] - take), __ATOMIC_RELEASE);
            mag->bytes -= take * csize;
        }
    }
    t_alloc_mag = NULL;
    atomic_store_explicit(&mag->in_use, 0u, memory_order_release);
}

// Called by host/snap.c snap_load() when restoring a Quick Resume snapshot:
// Drops all host-side cached pointers without calling any guest code (all chunks cached at save time
// remain valid CINUSE=1 allocations in the saved heap, so never re-enter guest dlmalloc while quiesced).
void rn_alloc_mag_reset(void) {
    for (uint32_t m = 0; m < ALLOC_MAX_MAGS; m++) {
        AllocMag *mag = &g_alloc_mags[m];
        mag->bytes = 0u;
        memset(mag->n, 0, sizeof mag->n);
        atomic_store_explicit(&mag->in_use, 0u, memory_order_release);
    }
    for (uint32_t b = 0; b < ALLOC_NBINS; b++) {
        AllocDepotBin *d = &g_alloc_depot[b];
        depot_lock(d);
        d->nbatches = 0u;
        depot_unlock(d);
    }
    t_alloc_mag = NULL;
    atomic_store_explicit(&g_alloc_mag_used, 0u, memory_order_release);
}

// Standalone drain helper (used by unit test tools/recomp/test_alloc_mag.c; never called inside snap_after_api).
void rn_alloc_mag_drain_all(Ctx *c, uint32_t (*guest_cdecl)(Ctx *, uint32_t, int, const uint32_t *)) {
    if (!c || !guest_cdecl) return;
    if (atomic_load_explicit(&g_alloc_mag_used, memory_order_acquire) == 0u) return;
    if (!fast_ok(c, DLMALLOC_LOCK_PTR_VA, 4u)) return;
    uint32_t lock_ptr = pl_ld(c->mem + DLMALLOC_LOCK_PTR_VA, 4);
    if (lock_ptr < LOW || (uint64_t)lock_ptr + 28u > c->memsz) return;
    // Check wrapper busy flag ([esi]), CS RecursionCount ([esi+12]), and CS OwningThread ([esi+16]).
    if (pl_ld(c->mem + lock_ptr, 4) != 0u ||
        pl_ld(c->mem + lock_ptr + 12u, 4) != 0u ||
        pl_ld(c->mem + lock_ptr + 16u, 4) != 0u) return;

    atomic_store_explicit(&g_alloc_mag_bypass, 1, memory_order_seq_cst);
    uint64_t zero = 0;

    for (uint32_t m = 0; m < ALLOC_MAX_MAGS && !c->halt && !c->skipped; m++) {
        AllocMag *mag = &g_alloc_mags[m];
        if (mag->bytes == 0u) continue;
        for (uint32_t b = 0; b < ALLOC_NBINS && !c->halt && !c->skipped; b++) {
            uint32_t csize = (b + 2u) << 3;
            while (mag->n[b] > 0u && !c->halt && !c->skipped) {
                uint32_t idx = (uint32_t)(mag->n[b] - 1u);
                uint32_t ptr = mag->ptrs[b][idx];
                mag->n[b] = (uint8_t)idx;
                mag->bytes -= csize;
                if (fast_ok(c, ptr, 8u)) memcpy(c->mem + ptr, &zero, 8);
                guest_cdecl(c, DLMALLOC_FREE_VA, 1, &ptr);
            }
        }
    }

    for (uint32_t b = 0; b < ALLOC_NBINS && !c->halt && !c->skipped; b++) {
        AllocDepotBin *d = &g_alloc_depot[b];
        uint32_t nb = atomic_load_explicit(&d->nbatches, memory_order_acquire);
        while (nb > 0u && !c->halt && !c->skipped) {
            uint32_t tmp[ALLOC_MAG_BATCH];
            uint32_t cnt = depot_pop(b, tmp);
            if (!cnt) break;
            for (uint32_t j = 0; j < cnt && !c->halt && !c->skipped; j++) {
                uint32_t ptr = tmp[j];
                if (fast_ok(c, ptr, 8u)) memcpy(c->mem + ptr, &zero, 8);
                guest_cdecl(c, DLMALLOC_FREE_VA, 1, &ptr);
            }
            nb = atomic_load_explicit(&d->nbatches, memory_order_acquire);
        }
    }

    atomic_store_explicit(&g_alloc_mag_bypass, 0, memory_order_seq_cst);
}
