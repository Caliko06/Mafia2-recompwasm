// GPU command mailbox (web: web/gpu.js reads the packets) and, natively, a reference CPU backend (--shot oracle) plus a
// packet dump (gpu_set_dump) that tools/gpu replays in Chrome. Contract: host/gpu.h (ABI 8). Also the interning tables
// d3d9.c names pipelines and bind groups with (GpuTab).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu.h"
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

enum { A_CMD, A_VTX, A_IDX, A_UNI, A_BLOB, A_N };
typedef struct { uint8_t *p; uint32_t n, cap; } Arena;
static Arena arena[GPU_SLOTS][A_N];
static int cur;
static int lowmem(void) { static int v = -1; if (v < 0) v = getenv("RN_LOWMEM") != NULL; return v; }

int gpu_queued(void) {
    static int limit;
    if (!limit) {
        const char *q = getenv("RN_GPU_QUEUED");
        limit = (q && !strcmp(q, "1")) ? 1 : 2;
        if (limit > GPU_QUEUED) limit = GPU_QUEUED;
    }
    return limit;
}

#ifdef __EMSCRIPTEN__
static void packet_check(void);         // the slot about to be written must not be the one the page is reading
static int at_packet_start = 1;
#endif
static uint8_t *room(int a, uint32_t n, uint32_t align, uint32_t *off) {
#ifdef __EMSCRIPTEN__
    if (at_packet_start) { at_packet_start = 0; packet_check(); }
#endif
    Arena *r = &arena[cur][a];
    uint32_t o = (r->n + align - 1) / align * align;
    if (o + n > r->cap) {
        r->cap = lowmem() || o + n > r->cap * 2 ? o + n : r->cap * 2;
        if (r->cap < (1u << 20)) r->cap = 1u << 20;
        r->p = realloc(r->p, r->cap);
        if (!r->p) { fprintf(stderr, "gpu: out of memory (%u bytes)\n", r->cap); exit(1); }
    }
    r->n = o + n;
    if (off) *off = o;
    return r->p + o;
}

void gpu_cmd(int op, int n, const uint32_t *w) {
    uint32_t *d = (uint32_t *)room(A_CMD, 4u * (1 + (uint32_t)n), 4, NULL);
    d[0] = (uint32_t)op | ((uint32_t)n << 8);
    if (n > 0 && w) memcpy(d + 1, w, 4u * (uint32_t)n);
}
uint32_t *gpu_draw(uint32_t n) {
    uint32_t *d = (uint32_t *)room(A_CMD, 4u * (1 + n), 4, NULL);
    d[0] = GPU_DRAW | (n << 8);
    return d + 1;
}
uint8_t *gpu_vtx(uint32_t n, uint32_t *off) { return room(A_VTX, n, 4, off); }
uint32_t *gpu_idx(uint32_t n, uint32_t *off) { return (uint32_t *)room(A_IDX, 4 * n, 4, off); }
uint8_t *gpu_blob(uint32_t n, uint32_t *off) { return room(A_BLOB, n, 4, off); }
void *gpu_uni(uint32_t bytes, uint32_t *off) { return room(A_UNI, bytes, 256, off); }
void *gpu_uni16(uint32_t bytes, uint32_t *off) { return room(A_UNI, bytes, 16, off); }
// bytes already written at off in the current packet's uniform arena, or NULL past its end
const uint8_t *gpu_uni_at(uint32_t off, uint32_t bytes) { Arena *r = &arena[cur][A_UNI]; return off + bytes <= r->n ? r->p + off : NULL; }
static uint32_t serial;
uint32_t gpu_serial(void) { return serial; }

// ---- interning: chained hash of word keys -> dense ids, with a reverse index object -> ids for gpu_tab_kill --------
typedef struct { uint32_t hash, off, len, nref, next, live; } TabE;
struct GpuTab {
    uint32_t *pool, npool, cpool, dead;     // key words then ref words of every entry
    TabE *e; uint32_t ne, ce;               // entry id = index (0 unused)
    uint32_t *head, nb, live;               // buckets (power of two)
    uint32_t *freeid, nfree, cfree;
    uint32_t **rl, *rn, *rc;                // per object id: entry ids that named it (may hold stale ids)
    uint32_t fast_id[256];                  // direct-mapped (hash & 255) -> entry id L1 cache
};
static void *grow(void *p, uint32_t *cap, uint32_t need, size_t esz) {
    if (need <= *cap) return p;
    uint32_t c = *cap ? *cap : 64;
    while (c < need) c *= 2;
    p = realloc(p, c * esz);
    if (!p) { fprintf(stderr, "gpu: out of memory (tab)\n"); exit(1); }
    memset((char *)p + (size_t)*cap * esz, 0, (size_t)(c - *cap) * esz);
    *cap = c;
    return p;
}
GpuTab *gpu_tab_new(void) {
    GpuTab *t = calloc(1, sizeof *t);
    t->nb = 1024; t->head = calloc(t->nb, 4); t->ne = 1;
    t->rl = calloc(GPU_MAXID + 1, sizeof *t->rl); t->rn = calloc(GPU_MAXID + 1, 4); t->rc = calloc(GPU_MAXID + 1, 4);
    return t;
}
// Four independent multiply chains, so the words of a key hash in parallel: a pipeline key is ~130 words and one chain
// made every word wait for the one before it (tools/bench/d3d9_wasm_bench.c). Ids come from insertion order, not from
// the hash, so the packets do not depend on this function.
static inline uint32_t khash(const uint32_t *k, uint32_t n) {
#ifdef __wasm_simd128__
    v128_t acc = wasm_u32x4_make(2166136261u ^ n, 0x9e3779b9u, 0x85ebca6bu, 0xc2b2ae35u);
    const v128_t prime = wasm_u32x4_splat(16777619u);
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4)
        acc = wasm_i32x4_mul(wasm_v128_xor(acc, wasm_v128_load(k + i)), prime);
    uint32_t a = wasm_u32x4_extract_lane(acc, 0), b = wasm_u32x4_extract_lane(acc, 1);
    uint32_t c = wasm_u32x4_extract_lane(acc, 2), d = wasm_u32x4_extract_lane(acc, 3);
#else
    uint32_t a = 2166136261u ^ n, b = 0x9e3779b9u, c = 0x85ebca6bu, d = 0xc2b2ae35u, i = 0;
    for (; i + 4 <= n; i += 4) {
        a = (a ^ k[i]) * 16777619u; b = (b ^ k[i + 1]) * 16777619u;
        c = (c ^ k[i + 2]) * 16777619u; d = (d ^ k[i + 3]) * 16777619u;
    }
#endif
    for (; i < n; i++) a = (a ^ k[i]) * 16777619u;
    uint32_t h = a;
    h = (h ^ (h >> 15) ^ b) * 0x85ebca6bu;
    h = (h ^ (h >> 13) ^ c) * 0xc2b2ae35u;
    h = (h ^ (h >> 16) ^ d) * 0x9e3779b1u;
    return h ^ (h >> 15);
}
static inline int words_eq(const uint32_t *a, const uint32_t *b, uint32_t n) {
#ifdef __wasm_simd128__
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4)
        if (!wasm_i32x4_all_true(wasm_i32x4_eq(wasm_v128_load(a + i), wasm_v128_load(b + i)))) return 0;
    for (; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
#else
    return !memcmp(a, b, 4u * n);
#endif
}
static void relink(GpuTab *t, uint32_t nb) {
    free(t->head);
    t->nb = nb; t->head = calloc(nb, 4);
    for (uint32_t i = 1; i < t->ne; i++) if (t->e[i].live) { uint32_t b = t->e[i].hash & (nb - 1); t->e[i].next = t->head[b]; t->head[b] = i; }
}
uint32_t gpu_tab_get(GpuTab *t, const uint32_t *key, uint32_t n, const uint32_t *refs, uint32_t nrefs, int *fresh) {
    uint32_t h = khash(key, n);
    uint32_t fi = t->fast_id[h & 255u];
    if (__builtin_expect(fi != 0, 1)) {
        TabE *fe = &t->e[fi];
        if (__builtin_expect(fe->hash == h && fe->len == n && words_eq(t->pool + fe->off, key, n), 1)) {
            *fresh = 0;
            return fi;
        }
    }
    for (uint32_t i = t->head[h & (t->nb - 1)]; i; i = t->e[i].next)
        if (t->e[i].hash == h && t->e[i].len == n && words_eq(t->pool + t->e[i].off, key, n)) {
            t->fast_id[h & 255u] = i;
            *fresh = 0;
            return i;
        }
    *fresh = 1;
    if (t->dead > (1u << 16) && t->dead > t->npool / 2) {      // compact the key pool
        uint32_t *np = malloc(4u * (t->npool - t->dead + 1)), at = 0;
        for (uint32_t i = 1; i < t->ne; i++) if (t->e[i].live) {
            uint32_t w = t->e[i].len + t->e[i].nref;
            memcpy(np + at, t->pool + t->e[i].off, 4u * w); t->e[i].off = at; at += w;
        }
        free(t->pool); t->pool = np; t->npool = t->cpool = at; t->dead = 0;
    }
    uint32_t id = t->nfree ? t->freeid[--t->nfree] : t->ne++;
    t->e = grow(t->e, &t->ce, t->ne, sizeof *t->e);
    t->pool = grow(t->pool, &t->cpool, t->npool + n + nrefs, 4);
    TabE *e = &t->e[id];
    e->hash = h; e->off = t->npool; e->len = n; e->nref = nrefs; e->live = 1;
    memcpy(t->pool + t->npool, key, 4u * n); memcpy(t->pool + t->npool + n, refs, 4u * nrefs);
    t->npool += n + nrefs;
    uint32_t b = h & (t->nb - 1);
    e->next = t->head[b]; t->head[b] = id;
    t->fast_id[h & 255u] = id;
    for (uint32_t r = 0; r < nrefs; r++) {
        uint32_t o = refs[r];
        if (!o || o > GPU_MAXID) continue;
        // Compact stale reverse-index entries on long-lived objects (e.g. default textures/shaders/decls)
        // before growing t->rl[o], preventing unbounded host heap growth across multi-chapter sessions.
        if (t->rn[o] == t->rc[o] && t->rc[o] >= 64) {
            uint32_t dst = 0;
            for (uint32_t k = 0; k < t->rn[o]; k++) {
                uint32_t eid = t->rl[o][k];
                if (eid >= t->ne || !t->e[eid].live) continue;
                TabE *ee = &t->e[eid];
                uint32_t hit = 0;
                for (uint32_t j = 0; j < ee->nref && !hit; j++) hit = t->pool[ee->off + ee->len + j] == o;
                if (hit) t->rl[o][dst++] = eid;
            }
            t->rn[o] = dst;
        }
        t->rl[o] = grow(t->rl[o], &t->rc[o], t->rn[o] + 1, 4);
        t->rl[o][t->rn[o]++] = id;
    }
    if (++t->live > t->nb) relink(t, t->nb * 2);
    return id;
}
uint32_t gpu_tab_live(const GpuTab *t) { return t ? t->live : 0; }
void gpu_tab_free(GpuTab *t) {
    if (!t) return;
    for (uint32_t k = 0; k <= GPU_MAXID; k++) free(t->rl[k]);
    free(t->rl); free(t->rn); free(t->rc); free(t->pool); free(t->e); free(t->head); free(t->freeid); free(t);
}
void gpu_tab_kill(GpuTab *t, uint32_t obj, void (*drop)(uint32_t id)) {
    if (!obj || obj > GPU_MAXID) return;
    for (uint32_t k = 0; k < t->rn[obj]; k++) {
        uint32_t id = t->rl[obj][k], hit = 0;
        if (id >= t->ne || !t->e[id].live) continue;
        TabE *e = &t->e[id];
        for (uint32_t r = 0; r < e->nref && !hit; r++) hit = t->pool[e->off + e->len + r] == obj;
        if (!hit) continue;                                   // a reused id that no longer names obj
        uint32_t *pp = &t->head[e->hash & (t->nb - 1)];
        while (*pp != id) pp = &t->e[*pp].next;
        *pp = e->next;
        if (t->fast_id[e->hash & 255u] == id) t->fast_id[e->hash & 255u] = 0;
        e->live = 0; t->live--; t->dead += e->len + e->nref;
        t->freeid = grow(t->freeid, &t->cfree, t->nfree + 1, 4);
        t->freeid[t->nfree++] = id;
        drop(id);
    }
    t->rn[obj] = 0;
}
int gpu_packet_empty(void) { return !arena[cur][A_CMD].n; }
int gpu_full(void) {
    Arena *a = arena[cur];
    int s = lowmem() ? 2 : 0;
    return a[A_BLOB].n > (32u << 20) >> s || a[A_VTX].n > (16u << 20) >> s ||
           a[A_IDX].n > (8u << 20) >> s || a[A_UNI].n > (16u << 20) >> s || a[A_CMD].n > (4u << 20) >> s;
}

// A readback: queued, sent at once (the caller has a free slot: gpu_wait_slot), then gpu_wait_read.
static uint32_t reads_sent;
void gpu_read(uint32_t id, uint32_t level, uint32_t layer, uint32_t w, uint32_t h, uint32_t pitch, void *dst) {
    uint64_t p = (uint64_t)(uintptr_t)dst;
    uint32_t a[8] = {id, level, layer, w, h, pitch, (uint32_t)p, (uint32_t)(p >> 32)};
    gpu_cmd(GPU_READ, 8, a);
    reads_sent++;
    gpu_submit(0);
}

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>

#ifdef RING_TEST
// tools/gpu/ring_test.c: natively the arenas live above 4 GiB, so packet pointers travel as registry indexes.
static void *ring_ptrs[4096];
static uint32_t ring_n;
static uint32_t PKPTR(void *p) {
    if (!p) return 0;
    for (uint32_t k = 0; k < ring_n; k++) if (ring_ptrs[k] == p) return k + 1;
    if (ring_n == sizeof ring_ptrs / sizeof ring_ptrs[0]) return 0;
    ring_ptrs[ring_n] = p;
    return ++ring_n;
}
void *gpu_test_ptr(uint32_t v) { return v ? ring_ptrs[v - 1] : NULL; }
#else
#define PKPTR(p) ((uint32_t)(uintptr_t)(p))
#endif
static GpuBox box = {.abi = GPU_ABI};
#ifdef __EMSCRIPTEN__
// The last `done` a game thread read. `done` only grows, so while this already shows a free slot the page's line is not
// touched.
static uint32_t done_seen;
static int slot_free(uint32_t n) {
    if (n - __atomic_load_n(&done_seen, __ATOMIC_ACQUIRE) < GPU_SLOTS) return 1;
    uint32_t d = __atomic_load_n(&box.done, __ATOMIC_SEQ_CST);
    __atomic_store_n(&done_seen, d, __ATOMIC_RELEASE);
    return n - d < GPU_SLOTS;
}
// The page runs packet `done` in slot done % GPU_SLOTS; a packet may start only when at most GPU_SLOTS-1 are published
// and unread, otherwise the arena and the descriptor this packet writes belong to the page (d3d9.c submit / read_now
// wait on both sides of a publish). They give d3d9_mu up while they wait, so another game thread can get here first: it
// waits here, under the lock (the page needs no game lock to advance `done`). Without it the page reads a packet while
// it is rewritten: tools/gpu/ring_test.c, pair-old. One atomic load per packet otherwise.
#ifdef RING_TEST
static int gpu_test_nowait;
#else
enum { gpu_test_nowait = 0 };
#endif
static void packet_check(void) {
    if (!gpu_test_nowait && !slot_free(__atomic_load_n(&box.seq, __ATOMIC_SEQ_CST))) gpu_wait_slot();
}
#endif
EMSCRIPTEN_KEEPALIVE uint32_t rn_gpu_mailbox(void) { return (uint32_t)(uintptr_t)&box; }
#ifdef RING_TEST
// tools/gpu/ring_test.c compiles this file natively (-D__EMSCRIPTEN__) and needs the mailbox and its field offsets.
uint32_t *gpu_test_box(void) { return (uint32_t *)&box; }
#endif
void gpu_set_shot(const char *path) { (void)path; }
void gpu_set_dump(const char *path) { (void)path; }
void gpu_set_oracle(int on) { (void)on; }

// RN_PKSTAT=1: per-frame packet bytes per arena every 600 presents, and what the uni arena would hold under other
// layouts (counted by host/d3d9.c behind gpu_pkstat_on): exact 16-byte blocks, VS vs PS, 256-register blocks, blocks
// clamped to the highest register the game wrote, and only the dirty 16-register groups. Bench, M4, 2026-12-13:
// uni 1.4-3.0 MB/frame, exact-16 -9.5%, clamp-to-written -0.5%, dirty groups only ~30% of it (3.2x less).
int gpu_pkstat_on;
uint64_t gpu_stat_uni_dupg, gpu_stat_uni_pack, gpu_stat_uni_k[2], gpu_stat_uni_rel, gpu_stat_uni_hw, gpu_stat_uni_delta;
static void pkstat(const Arena *a, int present) {
    static uint64_t s[A_N], np, npk;
    static int init;
    if (!init) { const char *e = getenv("RN_PKSTAT"); gpu_pkstat_on = e && *e == '1'; init = 1; }
    if (!gpu_pkstat_on) return;
    for (int k = 0; k < A_N; k++) s[k] += a[k].n;
    npk++;
    if (present && ++np == 600) {
        fprintf(stderr, "pkstat %llu presents %llu packets: per frame cmd %.0f vtx %.0f idx %.0f uni %.0f (exact-16 %.0f; vs %.0f ps %.0f; "
               "256-reg blocks %.0f; clamped to written %.0f; dirty groups only %.0f; deduped groups %.0f) blob %.0f B\n",
               (unsigned long long)np, (unsigned long long)npk, s[A_CMD] / 600.0, s[A_VTX] / 600.0, s[A_IDX] / 600.0,
               s[A_UNI] / 600.0, gpu_stat_uni_pack / 600.0, gpu_stat_uni_k[0] / 600.0, gpu_stat_uni_k[1] / 600.0,
               gpu_stat_uni_rel / 600.0, gpu_stat_uni_hw / 600.0, gpu_stat_uni_delta / 600.0, gpu_stat_uni_dupg / 600.0, s[A_BLOB] / 600.0);
        memset(s, 0, sizeof s); np = npk = 0; gpu_stat_uni_pack = gpu_stat_uni_k[0] = gpu_stat_uni_k[1] = gpu_stat_uni_rel = gpu_stat_uni_hw = gpu_stat_uni_delta = gpu_stat_uni_dupg = 0;
    }
}

void gpu_submit(int present) {
    if (at_packet_start) packet_check();      // an empty packet: no command has checked the slot it publishes into
    GpuPacket *p = &box.slot[box.seq % GPU_SLOTS];
    Arena *a = arena[cur];
    pkstat(a, present);
    p->cmd = PKPTR(a[A_CMD].p); p->ncmd = a[A_CMD].n / 4;
    p->vtx = PKPTR(a[A_VTX].p); p->nvtx = a[A_VTX].n;
    p->idx = PKPTR(a[A_IDX].p); p->nidx = a[A_IDX].n;
    p->uni = PKPTR(a[A_UNI].p); p->nuni = a[A_UNI].n;
    p->blob = PKPTR(a[A_BLOB].p); p->nblob = a[A_BLOB].n;
    cur = (cur + 1) % GPU_SLOTS;
    for (int k = 0; k < A_N; k++) arena[cur][k].n = 0;
    serial++;
    at_packet_start = 1;
    if (present) __atomic_add_fetch(&box.presents, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&box.seq, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&box.r_wait, __ATOMIC_SEQ_CST)) emscripten_futex_wake(&box.seq, 1);
}
// Sleep while the page's word still reads v: a bounded spin first (a few microseconds; never on the browser's main
// thread), then a futex with w_wait raised so the page notifies.
#define GPU_SPIN 512
static void page_wait(uint32_t *word, uint32_t v, double ms) {
    if (!emscripten_is_main_browser_thread())
        for (int k = 0; k < GPU_SPIN; k++)
            if (__atomic_load_n(word, __ATOMIC_ACQUIRE) != v) return;
    __atomic_add_fetch(&box.w_wait, 1, __ATOMIC_SEQ_CST);
    emscripten_futex_wait(word, v, ms);                     // returns at once if the word already changed
    __atomic_sub_fetch(&box.w_wait, 1, __ATOMIC_SEQ_CST);
}
int gpu_screen_free(void) {
    uint32_t q = (uint32_t)gpu_queued();
    return __atomic_load_n(&box.presents, __ATOMIC_SEQ_CST) - __atomic_load_n(&box.shown, __ATOMIC_SEQ_CST) < (q > 1 ? q - 1 : 1);
}
double gpu_wait_slot(void) {
    uint32_t n = __atomic_load_n(&box.seq, __ATOMIC_SEQ_CST);
    if (slot_free(n)) return 0.0;
    double t0 = emscripten_get_now();
    for (;;) {
        uint32_t d = __atomic_load_n(&box.done, __ATOMIC_SEQ_CST);
        if (n - d < GPU_SLOTS) return emscripten_get_now() - t0;
        page_wait(&box.done, d, 100);
    }
}
double gpu_wait(void) {
    uint32_t f = __atomic_load_n(&box.presents, __ATOMIC_SEQ_CST);
    gpu_wait_slot();
    double t0 = emscripten_get_now(), warned = 0;
    for (;;) {
        uint32_t s = __atomic_load_n(&box.shown, __ATOMIC_SEQ_CST);
        if (f - s < (uint32_t)gpu_queued()) break;
        page_wait(&box.shown, s, 100);
        if (emscripten_get_now() - t0 >= warned + 30000) {
            warned += 30000;
            fprintf(stderr, "WARN gpu_wait: the page has not shown a frame for %d s\n", (int)(warned / 1000));
        }
    }
    return emscripten_get_now() - t0;
}
void gpu_wait_read(void) {
    for (;;) {
        uint32_t r = __atomic_load_n(&box.reads, __ATOMIC_SEQ_CST);
        if ((int32_t)(r - reads_sent) >= 0) break;
        page_wait(&box.reads, r, 100);
    }
}
uint32_t gpu_queries_done(void) { return __atomic_load_n(&box.queries, __ATOMIC_SEQ_CST); }
uint32_t gpu_device_gen(void) { return __atomic_load_n(&box.device_gen, __ATOMIC_SEQ_CST); }
uint32_t gpu_wait_queries(uint32_t want, uint32_t us) {
    double until = emscripten_get_now() + us / 1000.0;
    for (;;) {
        uint32_t q = __atomic_load_n(&box.queries, __ATOMIC_SEQ_CST);
        double left = until - emscripten_get_now();
        if ((int32_t)(q - want) >= 0 || left <= 0) return q;
        page_wait(&box.queries, q, left);
    }
}

#else

// ---- Native: packet dump and the reference CPU rasterizer ---------------------------------------------
// The CPU backend is an oracle for single-sample color work: triangle lists/strips, depth/stencil-less depth test,
// blending, BGRA8/BC1-3/float textures (point sampled), streams and instancing. Not modeled: points and lines,
// stencil, depth bias, PCF compare sampling, mip selection, sRGB. Those are what web/gpu.js renders in Chrome.
#include <math.h>
#include "sm3.h"

typedef struct {
    uint32_t w, h, d, levels, layers, gf, kind;     // kind: 0 none, 1 color target/texture, 2 depth
    uint32_t *lv[6][16];                           // BGRA8 texels per face/slice-set and level (color)
    float *z;
    uint8_t *stencil;
} Img;
typedef struct { uint8_t *p; uint32_t size; } Buf;

static Img imgs[GPU_MAXID + 1];
static Sm3 *shaders[GPU_MAXID + 1];
static uint32_t *decls[GPU_MAXID + 1], ndecl[GPU_MAXID + 1];
static Buf bufs[GPU_MAXID + 1];
static const char *shot;
static FILE *dump;
static uint32_t frames, queries_done, q_count[GPU_MAXID + 1], q_live[64], nq_live;
static uint8_t gamma_lut[3][256];
static int gamma_set;

void gpu_set_shot(const char *path) { shot = path; }
void gpu_set_dump(const char *path) { if (dump) fclose(dump); dump = path ? fopen(path, "wb") : NULL; }
static int oracle = 1;
void gpu_set_oracle(int on) { oracle = on; }
uint32_t gpu_queries_done(void) { return queries_done; }
uint32_t gpu_device_gen(void) { return 0; }
uint32_t gpu_wait_queries(uint32_t want, uint32_t us) { (void)want; (void)us; return queries_done; }   // answered at submit

static void img_free(uint32_t id) {
    if (!id || id > GPU_MAXID) return;
    Img *g = &imgs[id];
    for (int f = 0; f < 6; f++) for (int l = 0; l < 16; l++) free(g->lv[f][l]);
    free(g->z); free(g->stencil);
    memset(g, 0, sizeof *g);
}
static uint32_t lw(const Img *g, uint32_t l) { return g->w >> l ? g->w >> l : 1; }
static uint32_t lh(const Img *g, uint32_t l) { return g->h >> l ? g->h >> l : 1; }
static uint32_t *level(Img *g, uint32_t face, uint32_t l) {
    if (face >= 6 || l >= 16 || g->kind != 1) return NULL;
    if (!g->lv[face][l]) g->lv[face][l] = calloc((size_t)lw(g, l) * lh(g, l) * (g->d > 1 ? (g->d >> l ? g->d >> l : 1) : 1), 4);
    return g->lv[face][l];
}
static void img_new(uint32_t id, uint32_t w, uint32_t h, uint32_t d, uint32_t levels, uint32_t layers, uint32_t gf) {
    img_free(id);
    if (!id || id > GPU_MAXID) return;
    Img *g = &imgs[id];
    g->w = w; g->h = h; g->d = d ? d : 1; g->levels = levels ? levels : 1; g->layers = layers; g->gf = gf;
    g->kind = gf == GF_DEPTH ? 2 : gf == GF_NONE ? 0 : 1;
    if (g->kind == 2) { g->z = calloc((size_t)w * h, 4); g->stencil = calloc((size_t)w * h, 1); }
}

static uint32_t crc32(const uint8_t *p, size_t n) {
    uint32_t c = ~0u;
    for (size_t i = 0; i < n; i++) { c ^= p[i]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ ((c & 1) ? 0xedb88320u : 0); }
    return ~c;
}
static void png_chunk(FILE *f, const char *type, const uint8_t *d, size_t n) {
    uint8_t b[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
    fwrite(b, 1, 4, f); fwrite(type, 1, 4, f);
    if (n) fwrite(d, 1, n, f);
    uint8_t *all = malloc(4 + n);
    memcpy(all, type, 4); if (n) memcpy(all + 4, d, n);
    uint32_t c = crc32(all, 4 + n); free(all);
    uint8_t cb[4] = {(uint8_t)(c >> 24), (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
    fwrite(cb, 1, 4, f);
}
static void write_png(const char *path, uint32_t w, uint32_t h, const uint32_t *argb) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t ihdr[13] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                        (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0};
    png_chunk(f, "IHDR", ihdr, 13);
    size_t row = 1 + 3 * (size_t)w, raw_n = row * h;
    uint8_t *raw = malloc(raw_n);
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *d = raw + y * row;
        *d++ = 0;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t p = argb[(size_t)y * w + x];
            uint8_t r = (uint8_t)(p >> 16), g = (uint8_t)(p >> 8), b = (uint8_t)p;
            if (gamma_set) { r = gamma_lut[0][r]; g = gamma_lut[1][g]; b = gamma_lut[2][b]; }
            d[0] = r; d[1] = g; d[2] = b; d += 3;
        }
    }
    size_t nblk = (raw_n + 65534) / 65535, zp = 0;
    uint8_t *z = malloc(2 + raw_n + 5 * nblk + 4);
    z[zp++] = 0x78; z[zp++] = 0x01;
    uint32_t s1 = 1, s2 = 0;
    for (size_t i = 0; i < raw_n; i++) { s1 = (s1 + raw[i]) % 65521; s2 = (s2 + s1) % 65521; }
    for (size_t off = 0; off < raw_n; off += 65535) {
        size_t len = raw_n - off < 65535 ? raw_n - off : 65535;
        z[zp++] = off + len == raw_n;
        z[zp++] = (uint8_t)len; z[zp++] = (uint8_t)(len >> 8);
        z[zp++] = (uint8_t)~len; z[zp++] = (uint8_t)((~len) >> 8);
        memcpy(z + zp, raw + off, len); zp += len;
    }
    uint32_t adler = (s2 << 16) | s1;
    z[zp++] = (uint8_t)(adler >> 24); z[zp++] = (uint8_t)(adler >> 16); z[zp++] = (uint8_t)(adler >> 8); z[zp++] = (uint8_t)adler;
    png_chunk(f, "IDAT", z, zp);
    png_chunk(f, "IEND", NULL, 0);
    free(z); free(raw); fclose(f);
}

static uint32_t clamp8(float x) { return (uint32_t)lrintf((!(x > 0.f) ? 0.f : x > 1.f ? 1.f : x) * 255.f); }
static float half(uint16_t h) {
    uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023, f;
    if (!e) { float v = ldexpf((float)m, -24); return s ? -v : v; }
    f = e == 31 ? s | 0x7f800000u | (m << 13) : s | ((e + 112) << 23) | (m << 13);
    float v; memcpy(&v, &f, 4); return v;
}
static uint32_t pack(const float c[4]) { return clamp8(c[3]) << 24 | clamp8(c[0]) << 16 | clamp8(c[1]) << 8 | clamp8(c[2]); }
static uint32_t rgb565(uint32_t v) { return ((v >> 11) * 255 / 31) << 16 | (((v >> 5) & 63) * 255 / 63) << 8 | (v & 31) * 255 / 31; }
static void bc_block(uint32_t gf, const uint8_t *b, uint32_t out[16]) {
    const uint8_t *cb = gf == GF_BC1 ? b : b + 8;
    uint32_t c0 = cb[0] | cb[1] << 8, c1 = cb[2] | cb[3] << 8, pal[4], bits = cb[4] | cb[5] << 8 | cb[6] << 16 | (uint32_t)cb[7] << 24;
    pal[0] = rgb565(c0); pal[1] = rgb565(c1);
    int four = gf != GF_BC1 || c0 > c1;
    for (int ch = 0; ch < 3; ch++) {
        uint32_t a = (pal[0] >> (8 * ch)) & 255, z = (pal[1] >> (8 * ch)) & 255;
        uint32_t m2 = four ? (2 * a + z) / 3 : (a + z) / 2, m3 = four ? (a + 2 * z) / 3 : 0;
        if (!ch) { pal[2] = m2; pal[3] = m3; } else { pal[2] |= m2 << (8 * ch); pal[3] |= m3 << (8 * ch); }
    }
    for (int k = 0; k < 4; k++) pal[k] |= 0xff000000u;
    if (!four) pal[3] = 0;
    for (int i = 0; i < 16; i++) out[i] = pal[(bits >> (2 * i)) & 3];
    if (gf == GF_BC2) for (int i = 0; i < 16; i++) { uint32_t a = (b[i / 2] >> (4 * (i & 1))) & 15; out[i] = (out[i] & 0xffffff) | (a * 17) << 24; }
    if (gf == GF_BC3) {
        uint32_t a0 = b[0], a1 = b[1], ap[8] = {a0, a1};
        for (int k = 2; k < 8; k++) ap[k] = a0 > a1 ? ((8 - k) * a0 + (k - 1) * a1) / 7 : k < 6 ? ((6 - k) * a0 + (k - 1) * a1) / 5 : k == 6 ? 0 : 255;
        uint64_t ab = 0; for (int k = 0; k < 6; k++) ab |= (uint64_t)b[2 + k] << (8 * k);
        for (int i = 0; i < 16; i++) out[i] = (out[i] & 0xffffff) | ap[(ab >> (3 * i)) & 7] << 24;
    }
}
// One texel row of a GF layout -> BGRA8 (CPU oracle precision).
static void to_bgra(uint32_t gf, const uint8_t *s, uint32_t n, uint32_t *o) {
    for (uint32_t x = 0; x < n; x++) {
        float c[4] = {0, 0, 0, 1};
        switch (gf) {
        case GF_BGRA8: memcpy(&o[x], s + 4 * x, 4); continue;
        case GF_RGBA16F: for (int k = 0; k < 4; k++) c[k] = half((uint16_t)(s[8 * x + 2 * k] | s[8 * x + 2 * k + 1] << 8)); break;
        case GF_RG16F: c[0] = half((uint16_t)(s[4 * x] | s[4 * x + 1] << 8)); c[1] = half((uint16_t)(s[4 * x + 2] | s[4 * x + 3] << 8)); break;
        case GF_R16F: c[0] = half((uint16_t)(s[2 * x] | s[2 * x + 1] << 8)); break;
        case GF_RGBA32F: memcpy(c, s + 16 * x, 16); break;
        case GF_RG32F: memcpy(c, s + 8 * x, 8); break;
        case GF_R32F: memcpy(c, s + 4 * x, 4); break;
        case GF_RGB10A2: { uint32_t p; memcpy(&p, s + 4 * x, 4); c[0] = (p & 1023) / 1023.f; c[1] = ((p >> 10) & 1023) / 1023.f; c[2] = ((p >> 20) & 1023) / 1023.f; c[3] = (p >> 30) / 3.f; break; }
        case GF_RG16: { uint16_t v[2]; memcpy(v, s + 4 * x, 4); c[0] = v[0] / 65535.f; c[1] = v[1] / 65535.f; break; }
        case GF_RGBA8S: c[0] = fmaxf((int8_t)s[4 * x] / 127.f, -1.f); c[1] = fmaxf((int8_t)s[4 * x + 1] / 127.f, -1.f); c[2] = c[3] = 1.f; break;
        }
        o[x] = pack(c);
    }
}
static void tex_data(const uint32_t *p, const uint8_t *blob) {
    Img *g = p[0] && p[0] <= GPU_MAXID ? &imgs[p[0]] : NULL;
    if (!g || g->kind != 1 || p[1] >= g->levels) return;
    uint32_t l = p[1], face = g->layers == 6 ? p[2] : 0, z0 = g->layers == 6 ? 0 : p[2];
    uint32_t x0 = p[3], y0 = p[4], w = p[5], h = p[6], dd = p[7] ? p[7] : 1, bpr = p[8];
    uint32_t W = lw(g, l), H = lh(g, l);
    uint32_t *dst = level(g, face, l);
    if (!dst) return;
    int bc = g->gf == GF_BC1 || g->gf == GF_BC2 || g->gf == GF_BC3;
    for (uint32_t z = 0; z < dd; z++) {
        const uint8_t *src = blob + p[9] + (size_t)z * bpr * (bc ? (h + 3) / 4 : h);
        uint32_t *plane = dst + (size_t)(z0 + z) * W * H;
        if (bc) {
            uint32_t bs = g->gf == GF_BC1 ? 8 : 16;
            for (uint32_t by = 0; by < (h + 3) / 4; by++) for (uint32_t bx = 0; bx < (w + 3) / 4; bx++) {
                uint32_t t[16];
                bc_block(g->gf, src + by * bpr + bx * bs, t);
                for (int i = 0; i < 16; i++) {
                    uint32_t x = x0 + bx * 4 + (uint32_t)(i & 3), y = y0 + by * 4 + (uint32_t)(i >> 2);
                    if (x < W && y < H) plane[(size_t)y * W + x] = t[i];
                }
            }
        } else {
            for (uint32_t y = 0; y < h && y0 + y < H; y++) {
                uint32_t n = w; if (x0 + n > W) n = W - x0;
                to_bgra(g->gf, src + (size_t)y * bpr, n, plane + (size_t)(y0 + y) * W + x0);
            }
        }
    }
}

// Vertex attribute of a D3DDECLTYPE.
static void read_attr(const uint8_t *v, uint32_t type, float o[4]) {
    o[0] = o[1] = o[2] = 0; o[3] = 1;
    float f[4]; memcpy(f, v, type <= 3 ? 4 * (type + 1) : 0);
    int16_t s[4]; memcpy(s, v, type == 6 || type == 9 ? 4 : type == 7 || type == 10 ? 8 : 0);
    uint16_t h[4]; memcpy(h, v, type == 15 ? 4 : type == 16 ? 8 : 0);
    switch (type) {
    case 0: case 1: case 2: case 3: for (uint32_t k = 0; k <= type; k++) o[k] = f[k]; break;
    case 4: o[0] = v[2] / 255.f; o[1] = v[1] / 255.f; o[2] = v[0] / 255.f; o[3] = v[3] / 255.f; break;   // D3DCOLOR
    case 5: for (int k = 0; k < 4; k++) o[k] = v[k]; break;                                            // UBYTE4
    case 6: o[0] = s[0]; o[1] = s[1]; break;
    case 7: for (int k = 0; k < 4; k++) o[k] = s[k]; break;
    case 8: for (int k = 0; k < 4; k++) o[k] = v[k] / 255.f; break;                                    // UBYTE4N
    case 9: o[0] = fmaxf(s[0] / 32767.f, -1.f); o[1] = fmaxf(s[1] / 32767.f, -1.f); break;
    case 10: for (int k = 0; k < 4; k++) o[k] = fmaxf(s[k] / 32767.f, -1.f); break;
    case 11: o[0] = ((const uint16_t *)v)[0] / 65535.f; o[1] = ((const uint16_t *)v)[1] / 65535.f; break;
    case 12: for (int k = 0; k < 4; k++) o[k] = ((const uint16_t *)v)[k] / 65535.f; break;
    case 13: { uint32_t p; memcpy(&p, v, 4); o[0] = p & 1023; o[1] = (p >> 10) & 1023; o[2] = (p >> 20) & 1023; o[3] = 1; break; }
    case 14: { uint32_t p; memcpy(&p, v, 4); int32_t a = (int32_t)(p << 22) >> 22, b = (int32_t)(p << 12) >> 22, c = (int32_t)(p << 2) >> 22;
               o[0] = a / 511.f; o[1] = b / 511.f; o[2] = c / 511.f; o[3] = 1; break; }
    case 15: o[0] = half(h[0]); o[1] = half(h[1]); break;
    case 16: for (int k = 0; k < 4; k++) o[k] = half(h[k]); break;
    }
}

typedef struct { const uint32_t *tex; } CpuPsCtx;
static int wrap_coord(uint32_t mode, int c, int n) {
    if (n <= 1) return 0;
    if (mode == 1) { c %= n; return c < 0 ? c + n : c; }
    if (mode == 2) { int p = 2 * n; c %= p; if (c < 0) c += p; return c < n ? c : p - 1 - c; }
    return c < 0 ? 0 : c >= n ? n - 1 : c;
}
static void cpu_sample(void *vctx, int stage, const float uvw[3], float lod, int is_cube, float out[4]) {
    (void)lod;
    const uint32_t *t = ((CpuPsCtx *)vctx)->tex + stage * D_TEXN;
    out[0] = out[1] = out[2] = 0; out[3] = 1;
    if (!t[T_ID] || t[T_ID] > GPU_MAXID) return;
    Img *tx = &imgs[t[T_ID]];
    if (tx->kind == 2) { out[0] = out[1] = out[2] = out[3] = 1.f; return; }   // depth: PCF not modeled (lit)
    float u = uvw[0], v = uvw[1];
    uint32_t face = 0;
    if (is_cube && tx->layers == 6) {
        float ax = fabsf(uvw[0]), ay = fabsf(uvw[1]), az = fabsf(uvw[2]), sc, tc, ma;
        if (ax >= ay && ax >= az) { ma = ax; face = uvw[0] >= 0 ? 0 : 1; sc = uvw[0] >= 0 ? -uvw[2] : uvw[2]; tc = -uvw[1]; }
        else if (ay >= az) { ma = ay; face = uvw[1] >= 0 ? 2 : 3; sc = uvw[0]; tc = uvw[1] >= 0 ? uvw[2] : -uvw[2]; }
        else { ma = az; face = uvw[2] >= 0 ? 4 : 5; sc = uvw[2] >= 0 ? uvw[0] : -uvw[0]; tc = -uvw[1]; }
        if (ma > 0) { u = 0.5f * (sc / ma + 1.f); v = 0.5f * (tc / ma + 1.f); }
    }
    const uint32_t *px = tx->lv[face][0];
    if (!px) return;
    int x = wrap_coord(t[T_AU], (int)floorf(u * (float)tx->w), (int)tx->w);
    int y = wrap_coord(t[T_AV], (int)floorf(v * (float)tx->h), (int)tx->h);
    uint32_t c = px[(size_t)y * tx->w + (size_t)x];
    out[0] = ((c >> 16) & 255) / 255.f; out[1] = ((c >> 8) & 255) / 255.f; out[2] = (c & 255) / 255.f; out[3] = (c >> 24) / 255.f;
}
static int cmp_fn(uint32_t fn, float a, float b) {
    switch (fn) {
    case 1: return 0; case 2: return a < b; case 3: return a == b; case 4: return a <= b;
    case 5: return a > b; case 6: return a != b; case 7: return a >= b; default: return 1;
    }
}
static void blend_factor(uint32_t f, const float s[4], const float d[4], const float bf[4], float o[4]) {
    for (int k = 0; k < 4; k++) {
        float v = 1.f;
        switch (f) {
        case 1: v = 0; break; case 2: v = 1; break; case 3: v = s[k]; break; case 4: v = 1 - s[k]; break;
        case 5: v = s[3]; break; case 6: v = 1 - s[3]; break; case 7: v = d[3]; break; case 8: v = 1 - d[3]; break;
        case 9: v = d[k]; break; case 10: v = 1 - d[k]; break;
        case 11: v = k == 3 ? 1 : fminf(s[3], 1 - d[3]); break;
        case 14: v = bf[k]; break; case 15: v = 1 - bf[k]; break;
        }
        o[k] = v;
    }
}
static float blend_op(uint32_t op, float a, float b) {
    switch (op) { case 2: return a - b; case 3: return b - a; case 4: return fminf(a, b); case 5: return fmaxf(a, b); default: return a + b; }
}

static void run_clear(const uint32_t *a) {
    Img *rt = a[0] && a[0] <= GPU_MAXID ? &imgs[a[0]] : NULL, *ds = a[1] && a[1] <= GPU_MAXID ? &imgs[a[1]] : NULL;
    uint32_t flags = a[2], color = a[3], lvl = a[10] & 255, face = a[10] >> 8;
    float z; memcpy(&z, &a[4], 4);
    uint32_t *px = rt && (flags & 1) ? level(rt, face, lvl) : NULL, W = rt ? lw(rt, lvl) : 0, H = rt ? lh(rt, lvl) : 0;
    for (uint32_t y = a[7]; y < a[9]; y++) for (uint32_t x = a[6]; x < a[8]; x++) {
        if (px && x < W && y < H) px[(size_t)y * W + x] = color;
        if (ds && ds->z && x < ds->w && y < ds->h) {
            if (flags & 2) ds->z[(size_t)y * ds->w + x] = z;
            if (flags & 4) ds->stencil[(size_t)y * ds->w + x] = (uint8_t)a[5];
        }
    }
}

static uint32_t draws;
// The uniforms of one draw, gathered from its three blocks (the layout ABI 7 sent whole).
typedef struct { float vc[GPU_NVC][4]; float pc[GPU_NPC][4]; GpuMisc m; } CpuU;
// One triangle after the vertex stage: screen position, 1/w, and its clipped bounding box.
typedef struct { const Sm3VsOut *v[3]; float sx[3], sy[3], sz[3], iw[3], area; int x0, x1, y0, y1; } Tri;
typedef struct {
    const uint32_t *w; const CpuU *u; Img *ds; uint32_t *color, W; const Sm3 *ps; const float *bf;
    const Tri *tri; uint32_t ntri; int ylo;
} Raster;
enum { BAND = 8 };      // rows per job

// A small pool for the row bands of big draws (RN_RASTER_THREADS, default: online CPUs). The caller works too.
#include <pthread.h>
#include <unistd.h>
static pthread_mutex_t pool_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pool_go = PTHREAD_COND_INITIALIZER, pool_done = PTHREAD_COND_INITIALIZER;
static void (*pool_fn)(const void *, int);
static const void *pool_arg;
static int pool_n = -1, pool_jobs, pool_next, pool_left;
static unsigned pool_gen;
static void pool_run(void) {           // pool_m held
    while (pool_next < pool_jobs) {
        int k = pool_next++;
        pthread_mutex_unlock(&pool_m);
        pool_fn(pool_arg, k);
        pthread_mutex_lock(&pool_m);
        if (--pool_left == 0) pthread_cond_broadcast(&pool_done);
    }
}
static void *pool_main(void *x) {
    (void)x;
    unsigned seen = 0;
    pthread_mutex_lock(&pool_m);
    for (;;) {
        while (pool_gen == seen) pthread_cond_wait(&pool_go, &pool_m);
        seen = pool_gen;
        pool_run();
    }
    return NULL;
}
static void par_for(int n, void (*fn)(const void *, int), const void *arg) {
    if (pool_n < 0) {
        const char *e = getenv("RN_RASTER_THREADS");
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        pool_n = e ? atoi(e) : cpus > 1 ? (int)cpus - 1 : 0;
        if (pool_n > 31) pool_n = 31;
        for (int k = 0; k < pool_n; k++) { pthread_t t; if (pthread_create(&t, NULL, pool_main, NULL)) { pool_n = k; break; } pthread_detach(t); }
    }
    if (!pool_n || n < 2) { for (int k = 0; k < n; k++) fn(arg, k); return; }
    pthread_mutex_lock(&pool_m);
    pool_fn = fn; pool_arg = arg; pool_jobs = n; pool_next = 0; pool_left = n; pool_gen++;
    pthread_cond_broadcast(&pool_go);
    pool_run();
    while (pool_left) pthread_cond_wait(&pool_done, &pool_m);
    pthread_mutex_unlock(&pool_m);
}

static void raster_band(const void *arg, int band) {
    const Raster *r = arg;
    const uint32_t *w = r->w; const CpuU *u = r->u; Img *ds = r->ds; uint32_t *color = r->color, W = r->W;
    const Sm3 *ps = r->ps; const float *bf = r->bf;
    int by0 = r->ylo + band * BAND, by1 = by0 + BAND;
    for (uint32_t t = 0; t < r->ntri; t++) {
        const Tri *T = &r->tri[t];
        const Sm3VsOut *const *v = T->v;
        const float *sx = T->sx, *sy = T->sy, *sz = T->sz, *iw = T->iw;
        float area = T->area;
        int y0 = T->y0 > by0 ? T->y0 : by0, y1 = T->y1 < by1 ? T->y1 : by1, x0 = T->x0, x1 = T->x1;
        for (int py = y0; py < y1; py++) for (int px = x0; px < x1; px++) {
            float fx = (float)px + 0.5f, fy = (float)py + 0.5f;
            float e0 = (sx[2] - sx[1]) * (fy - sy[1]) - (sy[2] - sy[1]) * (fx - sx[1]);
            float e1 = (sx[0] - sx[2]) * (fy - sy[2]) - (sy[0] - sy[2]) * (fx - sx[2]);
            float e2 = (sx[1] - sx[0]) * (fy - sy[0]) - (sy[1] - sy[0]) * (fx - sx[0]);
            if (area < 0) { e0 = -e0; e1 = -e1; e2 = -e2; }
            if (e0 < 0 || e1 < 0 || e2 < 0) continue;
            float a0 = e0 / fabsf(area), a1 = e1 / fabsf(area), a2 = e2 / fabsf(area);
            float z = a0 * sz[0] + a1 * sz[1] + a2 * sz[2];
            size_t pi = (size_t)py * W + (size_t)px;
            if (ds && w[D_ZEN] && !cmp_fn(w[D_ZFUNC], z, ds->z[(size_t)py * ds->w + (size_t)px])) continue;
            float invw = a0 * iw[0] + a1 * iw[1] + a2 * iw[2];
            float p0 = a0 * iw[0] / invw, p1 = a1 * iw[1] / invw, p2 = a2 * iw[2] / invw;
            Sm3VsOut pin = {{0}};
            for (int k = 0; k < 2; k++) for (int c = 0; c < 4; c++) pin.c[k][c] = p0 * v[0]->c[k][c] + p1 * v[1]->c[k][c] + p2 * v[2]->c[k][c];
            for (int k = 0; k < 10; k++) for (int c = 0; c < 4; c++) pin.t[k][c] = p0 * v[0]->t[k][c] + p1 * v[1]->t[k][c] + p2 * v[2]->t[k][c];
            pin.fog = p0 * v[0]->fog + p1 * v[1]->fog + p2 * v[2]->fog;
            float vp[2] = {(float)px, (float)py}, col[4];
            CpuPsCtx pcx = {&w[D_TEX]};
            if (!sm3_run_ps(ps, (const float (*)[4])u->pc, &pin, vp, cpu_sample, &pcx, col)) continue;
            if (u->m.af[0] && !cmp_fn(u->m.af[0], clamp8(col[3]) / 255.f, u->m.ar[0])) continue;
            if (ds && w[D_ZEN] && w[D_ZWRITE]) ds->z[(size_t)py * ds->w + (size_t)px] = z;
            uint32_t dpx = color[pi];
            float dc[4] = {((dpx >> 16) & 255) / 255.f, ((dpx >> 8) & 255) / 255.f, (dpx & 255) / 255.f, (dpx >> 24) / 255.f};
            for (int k = 0; k < 4; k++) col[k] = fminf(fmaxf(col[k], 0.f), 1.f);
            if (w[D_BLEND]) {
                float sf[4], df[4], sfa[4], dfa[4], o[4];
                blend_factor(w[D_SRCB], col, dc, bf, sf); blend_factor(w[D_DSTB], col, dc, bf, df);
                blend_factor(w[D_SEPA] ? w[D_SRCBA] : w[D_SRCB], col, dc, bf, sfa);
                blend_factor(w[D_SEPA] ? w[D_DSTBA] : w[D_DSTB], col, dc, bf, dfa);
                for (int k = 0; k < 3; k++) o[k] = blend_op(w[D_BOP], col[k] * sf[k], dc[k] * df[k]);
                o[3] = blend_op(w[D_SEPA] ? w[D_BOPA] : w[D_BOP], col[3] * sfa[3], dc[3] * dfa[3]);
                memcpy(col, o, 16);
            }
            uint32_t m = w[D_CWRITE], out = pack(col);
            uint32_t keep = (m & 1 ? 0 : 0xff0000u) | (m & 2 ? 0 : 0xff00u) | (m & 4 ? 0 : 0xffu) | (m & 8 ? 0 : 0xff000000u);
            color[pi] = (out & ~keep) | (dpx & keep);
        }
    }
}

static void run_draw(const uint32_t *w, const Arena *a, const CpuU *u) {
    uint32_t topo = w[D_TOPO];
    if (topo != 4 && topo != 5) { static int once; if (!once++) fprintf(stderr, "gpu(cpu): topology %u not rasterized\n", topo); return; }
    if (w[D_RT] > GPU_MAXID || w[D_VS] > GPU_MAXID || w[D_PS] > GPU_MAXID || w[D_DECL] > GPU_MAXID) return;
    Img *rt = &imgs[w[D_RT]], *ds = w[D_DS] && w[D_DS] <= GPU_MAXID && imgs[w[D_DS]].z ? &imgs[w[D_DS]] : NULL;
    const Sm3 *vs = shaders[w[D_VS]], *ps = shaders[w[D_PS]];
    const uint32_t *dl = decls[w[D_DECL]];
    uint32_t lvl = w[D_RTL] & 255, face = w[D_RTL] >> 8;
    uint32_t *color = level(rt, face, lvl), W = lw(rt, lvl), H = lh(rt, lvl);
    if (!color || !vs || !ps || !dl) return;
    const uint8_t *ib = w[D_IFMT] ? (w[D_IB] ? (bufs[w[D_IB]].p ? bufs[w[D_IB]].p : NULL) : a[A_IDX].p) : NULL;
    if (w[D_IFMT] && !ib) return;
    ib = ib ? ib + w[D_IOFF] : NULL;
    uint32_t n = w[D_COUNT], isz = w[D_IFMT] == 2 ? 4 : 2;
    int32_t basev; memcpy(&basev, &w[D_BASEV], 4);
    uint32_t nd = ndecl[w[D_DECL]];
    float vpx = (float)w[D_VP], vpy = (float)w[D_VP + 1], vpw = (float)w[D_VP + 2], vph = (float)w[D_VP + 3], zmin, zmax, bf[4];
    memcpy(&zmin, &w[D_VP + 4], 4); memcpy(&zmax, &w[D_VP + 5], 4);
    uint32_t bfc = w[D_BFACTOR];
    bf[0] = ((bfc >> 16) & 255) / 255.f; bf[1] = ((bfc >> 8) & 255) / 255.f; bf[2] = (bfc & 255) / 255.f; bf[3] = (bfc >> 24) / 255.f;
    Sm3VsOut *vo = malloc(sizeof(Sm3VsOut) * (n ? n : 1));
    for (uint32_t inst = 0; inst < (w[D_NINST] ? w[D_NINST] : 1); inst++) {
        for (uint32_t i = 0; i < n; i++) {
            uint32_t vi;
            if (ib) { vi = 0; memcpy(&vi, ib + (size_t)(w[D_FIRST] + i) * isz, isz); vi = (uint32_t)((int32_t)vi + basev); }
            else vi = w[D_FIRST] + i;
            float attr[16][4] = {{0}};
            for (int k = 0; k < 16; k++) if (vs->inputs >> k & 1) {
                attr[k][3] = 1.f;
                for (uint32_t e = 0; e + 1 < nd; e++) {
                    uint32_t w0 = dl[2 * e], w1 = dl[2 * e + 1], s = w0 & 0xffff;
                    if (s >= 16 || ((w1 >> 16) & 255) != vs->in_usage[k] || (w1 >> 24) != vs->in_index[k]) continue;
                    const uint32_t *sw = &w[D_STREAM + 4 * s];
                    const uint8_t *base = sw[S_BUF] ? bufs[sw[S_BUF] <= GPU_MAXID ? sw[S_BUF] : 0].p : a[A_VTX].p;
                    if (!base) continue;
                    size_t at = sw[S_OFF] + (size_t)(sw[S_STEP] ? inst : vi) * sw[S_STRIDE] + (w0 >> 16);
                    read_attr(base + at, w1 & 255, attr[k]);
                }
            }
            sm3_run_vs(vs, (const float (*)[4])u->vc, attr, &vo[i]);
            // D3D9 pixel centers: what sm3_wgsl's half-pixel shift does on the GPU
            vo[i].pos[0] += u->m.hp[0] * vo[i].pos[3]; vo[i].pos[1] -= u->m.hp[1] * vo[i].pos[3];
            vo[i].pos[2] += u->m.hp[2] * vo[i].pos[3];
        }
        uint32_t nt = topo == 4 ? n / 3 : n >= 2 ? n - 2 : 0;
        Tri *tri = malloc(sizeof(Tri) * (nt ? nt : 1));
        uint32_t ntri = 0; int ylo = (int)H, yhi = 0; double area_px = 0;
        for (uint32_t t = 0; t < nt; t++) {
            uint32_t ii[3] = {topo == 4 ? 3 * t : t, topo == 4 ? 3 * t + 1 : t + 1, topo == 4 ? 3 * t + 2 : t + 2};
            if (topo == 5 && (t & 1)) { uint32_t tmp = ii[1]; ii[1] = ii[2]; ii[2] = tmp; }
            Tri *T = &tri[ntri];
            const Sm3VsOut *v[3] = {&vo[ii[0]], &vo[ii[1]], &vo[ii[2]]};
            if (v[0]->pos[3] <= 0 || v[1]->pos[3] <= 0 || v[2]->pos[3] <= 0) continue;
            for (int k = 0; k < 3; k++) {
                T->v[k] = v[k];
                T->iw[k] = 1.f / v[k]->pos[3];
                T->sx[k] = vpx + (v[k]->pos[0] * T->iw[k] * 0.5f + 0.5f) * vpw;
                T->sy[k] = vpy + (0.5f - v[k]->pos[1] * T->iw[k] * 0.5f) * vph;
                T->sz[k] = zmin + v[k]->pos[2] * T->iw[k] * (zmax - zmin);
            }
            const float *sx = T->sx, *sy = T->sy;
            float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sx[2] - sx[0]) * (sy[1] - sy[0]);
            // D3DCULL_CW (2) culls clockwise triangles: positive area in y-down screen space
            if (area == 0 || (w[D_CULL] == 2 && area > 0) || (w[D_CULL] == 3 && area < 0)) continue;
            T->area = area;
            T->x0 = (int)fmaxf((float)w[D_SC], floorf(fminf(sx[0], fminf(sx[1], sx[2]))));
            T->x1 = (int)fminf((float)w[D_SC + 2], ceilf(fmaxf(sx[0], fmaxf(sx[1], sx[2]))));
            T->y0 = (int)fmaxf((float)w[D_SC + 1], floorf(fminf(sy[0], fminf(sy[1], sy[2]))));
            T->y1 = (int)fminf((float)w[D_SC + 3], ceilf(fmaxf(sy[0], fmaxf(sy[1], sy[2]))));
            if (T->x1 > (int)W) T->x1 = (int)W;
            if (T->y1 > (int)H) T->y1 = (int)H;
            if (T->x0 >= T->x1 || T->y0 >= T->y1) continue;
            if (T->y0 < ylo) ylo = T->y0;
            if (T->y1 > yhi) yhi = T->y1;
            area_px += (double)(T->x1 - T->x0) * (T->y1 - T->y0);
            ntri++;
        }
        Raster r = {w, u, ds, color, W, ps, bf, tri, ntri, ylo};
        // Pixels are independent within a draw and each row band keeps the triangle order, so the bands give the
        // serial result bit for bit. Small draws stay on the caller.
        int bands = yhi > ylo ? (yhi - ylo + BAND - 1) / BAND : 0;
        if (area_px < 16384) for (int k = 0; k < bands; k++) raster_band(&r, k);
        else par_for(bands, raster_band, &r);
        free(tri);
    }
    free(vo);
    draws++;
}

static void run_blit(const uint32_t *p) {
    Img *s = p[0] <= GPU_MAXID ? &imgs[p[0]] : NULL, *d = p[6] <= GPU_MAXID ? &imgs[p[6]] : NULL;
    if (!s || !d) return;
    if (s->kind == 2 && d->kind == 2) { if (s->w == d->w && s->h == d->h) { memcpy(d->z, s->z, (size_t)s->w * s->h * 4); memcpy(d->stencil, s->stencil, (size_t)s->w * s->h); } return; }
    uint32_t *sp = level(s, p[1] >> 8, p[1] & 255), *dp = level(d, p[7] >> 8, p[7] & 255);
    if (!sp || !dp) return;
    uint32_t SW = lw(s, p[1] & 255), DW = lw(d, p[7] & 255);
    for (uint32_t y = p[9]; y < p[11]; y++) for (uint32_t x = p[8]; x < p[10]; x++) {
        uint32_t sx = p[2] + (uint32_t)((uint64_t)(x - p[8]) * (p[4] - p[2]) / (p[10] - p[8]));
        uint32_t sy = p[3] + (uint32_t)((uint64_t)(y - p[9]) * (p[5] - p[3]) / (p[11] - p[9]));
        dp[(size_t)y * DW + x] = sp[(size_t)sy * SW + sx];
    }
}
static void run_read(const uint32_t *p) {
    Img *g = p[0] <= GPU_MAXID ? &imgs[p[0]] : NULL;
    uint8_t *dst = (uint8_t *)(uintptr_t)((uint64_t)p[6] | (uint64_t)p[7] << 32);
    if (!g || !dst) return;
    if (g->kind == 2) { for (uint32_t y = 0; y < p[4] && y < g->h; y++) memcpy(dst + (size_t)y * p[5], g->z + (size_t)y * g->w, 4u * (p[3] < g->w ? p[3] : g->w)); return; }
    uint32_t *px = level(g, p[2], p[1]), W = lw(g, p[1]);
    if (!px) return;
    for (uint32_t y = 0; y < p[4] && y < lh(g, p[1]); y++) memcpy(dst + (size_t)y * p[5], px + (size_t)y * W, 4u * (p[3] < W ? p[3] : W));
}

// ABI 8 draws: the interned pipeline and binding words plus the record's dynamic words, back into one D_* vector.
static uint32_t **pipe_w, npipe_w, **bind_w, nbind_w;
static void keep(uint32_t ***tab, uint32_t *n, uint32_t id, const uint32_t *p, uint32_t nw) {
    if (id >= *n) { uint32_t m = id + 64; *tab = realloc(*tab, m * sizeof **tab); memset(*tab + *n, 0, (m - *n) * sizeof **tab); *n = m; }
    free((*tab)[id]);
    (*tab)[id] = p ? memcpy(malloc(4u * nw), p, 4u * nw) : NULL;
}
static void run_draw8(const uint32_t *x, const Arena *a) {
    if (x[X_PIPE] >= npipe_w || !pipe_w[x[X_PIPE]]) return;
    uint32_t w[D_N];
    memcpy(w, pipe_w[x[X_PIPE]] + 3, sizeof w);
    if (x[X_BINDS] && x[X_BINDS] < nbind_w && bind_w[x[X_BINDS]]) memcpy(&w[D_TEX], bind_w[x[X_BINDS]] + 5, 4u * GPU_STAGES * D_TEXN);
    w[D_RT] = x[X_RT]; w[D_RTL] = x[X_RTL]; w[D_DS] = x[X_DS];
    memcpy(&w[D_VP], &x[X_VP], 40);
    w[D_SREF] = x[X_SREF]; w[D_BFACTOR] = x[X_BF];
    w[D_COUNT] = x[X_COUNT]; w[D_FIRST] = x[X_FIRST]; w[D_BASEV] = x[X_BASEV]; w[D_NINST] = x[X_NINST];
    w[D_IB] = x[X_IB]; w[D_IFMT] = x[X_IFMT]; w[D_IOFF] = x[X_IOFF];
    for (uint32_t s = 0, k = 0; s < GPU_STREAMS; s++) if (x[X_SMASK] >> s & 1) {
        w[D_STREAM + 4 * s + S_BUF] = x[X_STREAM + 2 * k]; w[D_STREAM + 4 * s + S_OFF] = x[X_STREAM + 2 * k + 1]; k++;
    }
    static CpuU u;
    uint32_t nu = a[A_UNI].n;
    #define TAKE(dst, off, sz) memcpy(dst, a[A_UNI].p + (off), (off) + (sz) <= nu ? (sz) : (off) < nu ? nu - (off) : 0)
    TAKE(u.vc, x[X_UV], sizeof u.vc); TAKE(u.pc, x[X_UP], sizeof u.pc); TAKE(&u.m, x[X_UM], sizeof u.m);
    #undef TAKE
    run_draw(w, a, &u);
}

static void dump_packet(int present) {
    if (!dump) return;
    Arena *a = arena[cur];
    uint32_t h[8] = {0x304b5047u + (GPU_ABI << 24) /* "GPK8" */, (uint32_t)present, a[A_CMD].n, a[A_VTX].n, a[A_IDX].n, a[A_UNI].n, a[A_BLOB].n, 0};
    fwrite(h, 4, 8, dump);
    static const uint8_t zero[256];
    for (int k = 0; k < A_N; k++) {
        fwrite(a[k].p, 1, a[k].n, dump);
        uint32_t pad = (256 - a[k].n % 256) % 256;      // every arena starts 256-aligned in the file (uniform offsets)
        fwrite(zero, 1, pad, dump);
    }
    fflush(dump);
}

void gpu_submit(int present) {
    dump_packet(present);
    serial++;
    Arena *a = arena[cur];
    if (!oracle) { for (int k = 0; k < A_N; k++) a[k].n = 0; return; }
    const uint32_t *h = (const uint32_t *)a[A_CMD].p;
    uint32_t end = a[A_CMD].n / 4;
    for (uint32_t i = 0; i < end;) {
        uint32_t op = h[i] & 255, n = h[i] >> 8;
        const uint32_t *p = &h[i + 1];
        i += 1 + n;
        switch (op) {
        case GPU_TARGET: img_new(p[0], p[1], p[2], 1, 1, 1, p[3]); break;
        case GPU_TEXTURE: img_new(p[0], p[1], p[2], 1, p[3], 1, p[4]); break;
        case GPU_CUBE: img_new(p[0], p[1], p[1], 1, p[2], 6, p[3]); break;
        case GPU_VOLUME: img_new(p[0], p[1], p[2], p[3], p[4], 1, p[5]); break;
        case GPU_TEXDATA: tex_data(p, a[A_BLOB].p); break;
        case GPU_CLEAR: run_clear(p); break;
        case GPU_PIPE: keep(&pipe_w, &npipe_w, p[0], p + 1, 3 + D_N); break;
        case GPU_BINDS: keep(&bind_w, &nbind_w, p[0], p + 1, 5 + GPU_STAGES * D_TEXN); break;
        case GPU_UNPIPE: keep(&pipe_w, &npipe_w, p[0], NULL, 0); break;
        case GPU_UNBINDS: keep(&bind_w, &nbind_w, p[0], NULL, 0); break;
        case GPU_DRAW:
            run_draw8(p, a);
            for (uint32_t k = 0; k < nq_live; k++) q_count[q_live[k]]++;   // a draw: counted as passing
            break;
        case GPU_BLIT: run_blit(p); break;
        case GPU_READ: run_read(p); break;
        case GPU_BUF:
            if (p[0] && p[0] <= GPU_MAXID) { free(bufs[p[0]].p); bufs[p[0]].p = calloc(1, p[2] ? p[2] : 4); bufs[p[0]].size = p[2]; }
            break;
        case GPU_BUFDATA:
            if (p[0] && p[0] <= GPU_MAXID && bufs[p[0]].p && p[1] + p[2] <= bufs[p[0]].size + 3) {
                uint32_t nb = p[1] + p[2] <= bufs[p[0]].size ? p[2] : bufs[p[0]].size - p[1];
                memcpy(bufs[p[0]].p + p[1], a[A_BLOB].p + p[3], nb);
            }
            break;
        case GPU_FREE:
            if (p[0] && p[0] <= GPU_MAXID) {
                img_free(p[0]);
                free(bufs[p[0]].p); bufs[p[0]].p = NULL; bufs[p[0]].size = 0;
                if (shaders[p[0]]) { sm3_free(shaders[p[0]]); free(shaders[p[0]]); shaders[p[0]] = NULL; }
                free(decls[p[0]]); decls[p[0]] = NULL;
            }
            break;
        case GPU_SHADER: {
            if (!p[0] || p[0] > GPU_MAXID) break;
            if (shaders[p[0]]) { sm3_free(shaders[p[0]]); free(shaders[p[0]]); }
            shaders[p[0]] = calloc(1, sizeof(Sm3));
            char err[128];
            if (sm3_decode(shaders[p[0]], p + 22, p[2], err, sizeof err)) { free(shaders[p[0]]); shaders[p[0]] = NULL; }
            break;
        }
        case GPU_DECL:
            if (!p[0] || p[0] > GPU_MAXID) break;
            free(decls[p[0]]);
            decls[p[0]] = malloc(8u * p[1]);
            ndecl[p[0]] = p[1];
            memcpy(decls[p[0]], p + 2, 8u * p[1]);
            break;
        case GPU_GAMMA: {
            const uint16_t *g = (const uint16_t *)(a[A_BLOB].p + p[0]);
            for (int k = 0; k < 256; k++) for (int c = 0; c < 3; c++) gamma_lut[c][k] = (uint8_t)(g[256 * c + k] >> 8);
            gamma_set = 1;
            break;
        }
        case GPU_QUERY: {
            // The CPU oracle counts draws, not samples: enough for "visible or not" logic, not for exact counts.
            uint32_t q = p[0] <= GPU_MAXID ? p[0] : 0;
            uint32_t *res = (uint32_t *)(uintptr_t)((uint64_t)p[2] | (uint64_t)p[3] << 32);
            if (p[1] == 0) { q_count[q] = 0; if (nq_live < 64) q_live[nq_live++] = q; }
            else {
                if (p[1] == 1) {
                    for (uint32_t k = 0; k < nq_live; k++) if (q_live[k] == q) { q_live[k] = q_live[--nq_live]; break; }
                    if (res) *res = 1000 * q_count[q];
                }
                queries_done++;
            }
            break;
        }
        case GPU_PRESENT:
            frames++;
            if (shot && p[0] <= GPU_MAXID && imgs[p[0]].lv[0][0]) write_png(shot, p[1], p[2], imgs[p[0]].lv[0][0]);
            break;
        }
    }
    for (int k = 0; k < A_N; k++) arena[cur][k].n = 0;
}

int gpu_screen_free(void) { return 1; }
double gpu_wait_slot(void) { return 0.0; }
double gpu_wait(void) { return 0; }
void gpu_wait_read(void) {}
#endif

#ifdef __EMSCRIPTEN__
#include <malloc.h>
// Host heap census (bytes): [0..4] GPU packet arena capacity by kind summed over slots (cmd, vtx, idx, uni, blob),
// [5] mallinfo in use, [6] mallinfo free inside the heap, [7] heap size (arena).
static uint32_t host_mem_buf[8];
EMSCRIPTEN_KEEPALIVE uint32_t rn_host_mem(void) {
    memset(host_mem_buf, 0, sizeof host_mem_buf);
    for (int s = 0; s < GPU_SLOTS; s++) for (int k = 0; k < A_N; k++) host_mem_buf[k] += arena[s][k].cap;
    struct mallinfo mi = mallinfo();
    host_mem_buf[5] = (uint32_t)mi.uordblks; host_mem_buf[6] = (uint32_t)mi.fordblks; host_mem_buf[7] = (uint32_t)mi.arena;
    return (uint32_t)(uintptr_t)host_mem_buf;
}
#endif
