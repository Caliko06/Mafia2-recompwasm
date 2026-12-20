// RN_PARBENCH=<file>: measure parallel guest threads on the game's own SDS decompression, then exit (census/parallel-threads.md).
// The file holds real zlib blocks cut from an .sds file ([u32 count] then per block [u32 clen][u32 rawlen][clen bytes]).
// For T = 1, 2, 4, 8 host threads, each with its own guest stack, inflates every block RN_PARBENCH_REPS times (default 20)
// through the GOG exe's statically linked zlib 1.2.3: inflateInit2_ 0x6126b0, inflate 0x6128a0, inflateEnd 0x613db0
// (the SDS block reader 0x60b740 calls them; host-side allocation through z_stream.zalloc/zfree).
// inflate is answered by host/fast.c rn_fast_inflate; RN_NO_FAST_INFLATE=1 measures the lifted body. Prints wall time and MB/s
// per T and an FNV-1a checksum of all output, which must match across T, builds and modes. Under the GIL (non-RN_PAR build
// or RN_GIL=1) the threads take turns; under rn_par they run at once. GOG target only.
#include <pthread.h>
#include "host.h"

#define INFLATE_INIT2 0x6126b0u
#define INFLATE 0x6128a0u
#define INFLATE_END 0x613db0u
#define ZLIB_VERSION_STR 0x1916688u     // "1.2.3" in the exe (.rdata)

static uint32_t blk_in[256], blk_clen[256], blk_rlen[256], nblocks, reps;
static Ctx base_ctx;
static uint32_t zalloc_at, zfree_at;

static uint32_t bench_zalloc_(Ctx *c) { return guest_alloc(ARG(1) * ARG(2)); }
static uint32_t bench_zfree_(Ctx *c) { guest_free(ARG(1)); return 0; }
const Api parbench_apis[] = {{"rn", "bench_zalloc", -3, bench_zalloc_}, {"rn", "bench_zfree", -2, bench_zfree_}};
const int parbench_api_count = 2;

typedef struct { pthread_t pt; Ctx c; uint32_t out, strm; uint64_t sum, bytes; int bad; } Worker;

static void *work(void *arg) {
    Worker *w = arg;
    Ctx *c = &w->c;
    if (!rn_par) gil_acquire();
    for (uint32_t r = 0; r < reps && !w->bad; r++)
        for (uint32_t b = 0; b < nblocks && !w->bad; b++) {
            uint32_t s = w->strm;
            memset(G(s), 0, 0x38);
            st(c, s + 0x20, zalloc_at, 4);
            st(c, s + 0x24, zfree_at, 4);
            uint32_t a4[4] = {s, 15, ZLIB_VERSION_STR, 0x38};
            if (call_guest_cdecl(c, INFLATE_INIT2, 4, a4) != 0 || c->halt) { w->bad = 1; break; }
            st(c, s + 0x00, blk_in[b], 4); st(c, s + 0x04, blk_clen[b], 4);
            st(c, s + 0x0c, w->out, 4); st(c, s + 0x10, blk_rlen[b], 4);
            uint32_t a2[2] = {s, 4};       // Z_FINISH
            uint32_t z = call_guest_cdecl(c, INFLATE, 2, a2);
            if (z != 1 || ld(c, s + 0x14, 4) != blk_rlen[b] || c->halt) { w->bad = 2; break; }
            uint32_t a1[1] = {s};
            call_guest_cdecl(c, INFLATE_END, 1, a1);
            if (r == 0) {
                const uint8_t *p = (const uint8_t *)G(w->out);
                for (uint32_t k = 0; k < blk_rlen[b]; k++) w->sum = (w->sum ^ p[k]) * 0x100000001b3ull;
            }
            w->bytes += blk_rlen[b];
        }
    if (!rn_par) gil_release();
    return NULL;
}

void rn_parbench(Ctx *c) {
    const char *path = getenv("RN_PARBENCH");
    if (!path) return;
    reps = getenv("RN_PARBENCH_REPS") ? (uint32_t)atoi(getenv("RN_PARBENCH_REPS")) : 20;
    FILE *f = fopen(path, "rb");
    if (!f) { rn_log("parbench: cannot open %s", path); exit(2); }
    uint32_t n = 0;
    if (fread(&n, 4, 1, f) != 1 || n > 256) exit(2);
    for (uint32_t k = 0; k < n; k++) {
        uint32_t h[2];
        if (fread(h, 4, 2, f) != 2) exit(2);
        blk_clen[k] = h[0]; blk_rlen[k] = h[1]; blk_in[k] = guest_alloc(h[0]);
        if (!blk_in[k] || fread(G(blk_in[k]), 1, h[0], f) != h[0]) exit(2);
    }
    fclose(f);
    nblocks = n;
    host_addr_of("rn", "callback_return");     // registered before the threads (call_guest reads it)
    zalloc_at = host_addr_of("rn", "bench_zalloc"); zfree_at = host_addr_of("rn", "bench_zfree");
    base_ctx = *c;
    if (!rn_par) gil_release();     // the main thread holds the GIL after threads_init
    rn_log("parbench: %u zlib blocks, %u reps, rn_par=%d", n, reps, rn_par);
    for (int T = 1; T <= 8; T *= 2) {
        Worker w[8];
        memset(w, 0, sizeof w);
        uint64_t t0 = now_us();
        for (int k = 0; k < T; k++) {
            w[k].c = base_ctx;
            w[k].c.r[ESP] = virtual_reserve(&w[k].c, 1u << 20) + (1u << 20) - 64;
            w[k].out = guest_alloc(1u << 20);
            w[k].strm = guest_alloc(0x40);
            pthread_attr_t a;
            pthread_attr_init(&a);
            pthread_attr_setstacksize(&a, 16u << 20);
            pthread_create(&w[k].pt, &a, work, &w[k]);
            pthread_attr_destroy(&a);
        }
        uint64_t bytes = 0, sum = 0;
        int bad = 0;
        for (int k = 0; k < T; k++) {
            pthread_join(w[k].pt, NULL);
            bytes += w[k].bytes;
            bad |= w[k].bad;
            if (k == 0) sum = w[k].sum;
            else if (w[k].sum != sum) bad |= 4;
        }
        double s = (double)(now_us() - t0) / 1e6;
        rn_log("parbench T=%d: %.3f s, %.1f MB/s out, checksum %016llx%s", T, s, bytes / s / 1048576.0,
               (unsigned long long)sum, bad ? " BAD" : "");
    }
    exit(0);
}
