// Live snapshot (census/snapshot.md): the whole process state at a Present, saved while the game runs and restored in a
// fresh process instead of the boot. Opt-in: without RN_SNAP_SAVE or RN_SNAP_LOAD this file does nothing (call_host tests
// one int after each API).
//   RN_SNAP_SAVE=<file> [RN_SNAP_AT=<n>, default 1] [RN_SNAP_EXIT=1]: save after the n-th Present returns, then go on
//   (or exit). A save the threads cannot be resumed from yet (one runs guest code outside an API, or sits in a guest
//   callback) is retried at the next Present.
//   RN_SNAP_LOAD=<file>: host/main.c maps nothing and runs no DllMain or entry point; this file restores everything and
//   runs the main thread on from the Present it was saved at.
// The quiesce point: the thread that presents (the main thread, or GOG's render thread) has just returned from
// IDirect3DDevice9::Present, every register in its Ctx (the call_host epilogue ran). Every other guest thread, the main
// one included when it is not the caller, is at a blocking wait (snap_park_api): parked at its entry (rn_par) or blocked
// in it, which has no effect until it succeeds. Other APIs run through, so a stopped stack is only a chain above a wait
// (the `live` lines of census/fn/gog/*_late.tsv), not the scene code above any API. Restore issues that wait again,
// then returns through each return address on the thread's guest stack (rn_resume): each one runs on in the resumable
// variant of its function (x2w_rs fc.rs Abi::Resume, host/dispatch.c rn_resume), which starts at that return site with
// what the code after the call takes from the callee (registers from Ctx, the x87 result, XMM from the Ctx home).
// File (format 1, little endian): SnapHdr, the main thread's Ctx, nruns SnapRun {addr, pages}, the pages of each run (4 KB, every
// page not in a run is zero), then the host sections, each {name[8], u32 length, bytes}. hash = FNV-1a 64 over the 8-byte
// words of everything after the header. build ties the file to this lift and these host structs.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE                        // fopencookie
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "snap.h"
#include "images.h"
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>
#endif
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

int rn_snap_armed;
static int epoching;                       // this stop is an epoch (below), not a whole file
int snap_is_epoch(void) { return epoching; }
volatile int rn_snap_stop;
static int loading;
static uint64_t last_snap_bytes;
int snap_loading(void) { return loading; }

#include "heap_check.inc"
// Damage in the game's heaps does not go away: a save of it, or a restore, only repeats the crash. No guest thread may run.
static int heaps_whole(const Ctx *c, char *why, size_t nwhy) {
    uint32_t lo, *hi = win32_heap(&lo);
    HeapFault f;
    if (heap_whole(c->mem, c->memsz, lo, *hi, &f)) return 1;
    snprintf(why, nwhy, "the game's memory is damaged: %s at %08x after %08x", f.why, f.at, f.prev);
    return 0;
}

#define MAGIC 0x4e534e52u              // "RNSN"
#define FORMAT 1u
typedef struct { uint32_t magic, format, memsz, ctxsz, build, nruns, npages, host_len; uint64_t hash, saved_us; } SnapHdr;
typedef struct { uint32_t addr, pages; } SnapRun;

extern const uint32_t rn_fn_count, rn_fn_addr[];
static uint32_t build_tag(void) {
    uint32_t h = 2166136261u;
    for (uint32_t k = 0; k < rn_fn_count; k++) h = (h ^ rn_fn_addr[k]) * 16777619u;
    h = (h ^ rn_fn_count) * 16777619u;
    h = (h ^ (uint32_t)sizeof(Ctx)) * 16777619u;
    h = (h ^ dispatch_resume_tag()) * 16777619u;
    return (h ^ rn_slot_count) * 16777619u;
}
static uint32_t build_tag_once(void) { static uint32_t t; return t ? t : (t = build_tag()); }
// FNV-1a 64 over 8-byte words (a byte-wise FNV is ~8x slower; this is the integrity check, not a cryptographic hash).
static uint64_t fnv64(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 1099511628211ull; }
    for (; n; n--, b++) h = (h ^ *b) * 1099511628211ull;
    return h;
}
static uint32_t dead[16386][2];            // win32_dead_ranges: pages neither a save nor a restore needs to read
static int page_nonzero(const uint8_t *p) {
#ifdef __wasm_simd128__
    for (int i = 0; i < 4096; i += 64) {
        v128_t v = wasm_v128_or(wasm_v128_or(wasm_v128_load(p + i), wasm_v128_load(p + i + 16)),
                                wasm_v128_or(wasm_v128_load(p + i + 32), wasm_v128_load(p + i + 48)));
        if (wasm_v128_any_true(v)) return 1;
    }
    return 0;
#else
    const uint64_t *w = (const uint64_t *)(const void *)p;
    for (int i = 0; i < 512; i += 8)
        if (w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] | w[i + 5] | w[i + 6] | w[i + 7]) return 1;
    return 0;
#endif
}
// Host timings on the monotonic clock (the guest clock jumps when a restore rebases it).
static uint64_t mono_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u; }
static double ms_since(uint64_t t0) { return (double)(mono_us() - t0) / 1000; }

// ---- sink and source: a file natively; on the web the page's buffers (web/snap.js), proxied to its main thread ----------
typedef struct { FILE *f; int js, ok; uint64_t hash, n; } Sink;
static void sink_put(Sink *s, const void *p, size_t n, int hashed) {
    if (!s->ok || !n) return;
    if (hashed) s->hash = fnv64(s->hash, p, n);
    s->n += n;
#ifdef __EMSCRIPTEN__
    if (s->js) {
        for (const uint8_t *b = p; n && s->ok;) {
            size_t k = n > (64u << 20) ? (64u << 20) : n;
            s->ok = MAIN_THREAD_EM_ASM_INT({ return Module.rnSnapChunk($0 >>> 0, $1) ? 1 : 0; }, (uintptr_t)b, (int)k);
            b += k; n -= k;
        }
        return;
    }
#endif
    if (fwrite(p, 1, n, s->f) != n) s->ok = 0;
}
typedef struct { FILE *f; int js; uint64_t off; } Src;
static int src_get(Src *s, void *p, size_t n) {
    if (!n) return 1;
#ifdef __EMSCRIPTEN__
    if (s->js) {
        for (uint8_t *b = p; n;) {
            size_t k = n > (64u << 20) ? (64u << 20) : n;
            int got = MAIN_THREAD_EM_ASM_INT({ return Module.rnSnapRead($0 >>> 0, $1, $2); }, (uintptr_t)b, (double)s->off, (int)k);
            if (got != (int)k) return 0;
            b += k; n -= k; s->off += k;
        }
        return 1;
    }
#endif
    if (fread(p, 1, n, s->f) != n) return 0;
    s->off += n;
    return 1;
}

// ---- sections ----------------------------------------------------------------------------------------------------------
typedef struct { const char *name; int (*save)(FILE *); int (*load)(FILE *, Ctx *); } Section;
static int disp_save(FILE *f) { dispatch_snap_save(f); return 1; }
static int disp_load(FILE *f, Ctx *c) { (void)c; return dispatch_snap_load(f); }
static const Section sections[] = {
    {"dispatch", disp_save, disp_load},       // first: guest memory holds HOST_BASE + 16k of this table
    {"threads", threads_snap_save, threads_snap_load},   // before win32: thread handles name their records
    {"win32", win32_snap_save, win32_snap_load},
    {"images", images_snap_save, images_snap_load},
    {"files", files_snap_save, files_snap_load},
    {"user32", user32_snap_save, user32_snap_load},
    {"dsound", dsound_snap_save, dsound_snap_load},
    {"dinput8", dinput8_snap_save, dinput8_snap_load},
    {"nt6", nt6_snap_save, nt6_snap_load},
    {"chapter", chapter_snap_save, chapter_snap_load},   // RN_CHAPTER / ?chapter hook state (its slot is guest memory)
    {"d3d9", d3d9_snap_save, d3d9_snap_load},  // last: its load replays the GPU objects
};
#define NSEC (int)(sizeof sections / sizeof sections[0])

// The host sections go into one stream of 1 MiB pieces. Two nested open_memstream buffers, each growing by doubling
// realloc, raised the host heap top by about 2.4x the blob at the first save (heap_probe.mjs); the heap top never
// comes back down and the web host region is fixed. Pieces are freed after the write and reused by the next save.
#define HB_PIECE (1u << 20)
typedef struct { uint8_t **p; size_t np, cap, pos, size; int bad; } HostBlob;
static int hb_room(HostBlob *m, size_t end) {
    while (m->np * (size_t)HB_PIECE < end) {
        if (m->np == m->cap) {
            size_t cap = m->cap ? 2 * m->cap : 64;
            uint8_t **p = realloc(m->p, cap * sizeof *p);
            if (!p) return 0;
            m->p = p; m->cap = cap;
        }
        if (!(m->p[m->np] = malloc(HB_PIECE))) return 0;
        m->np++;
    }
    return 1;
}
// Copies n bytes at offset `at` (src NULL: zeroes).
static void hb_poke(HostBlob *m, size_t at, const void *src, size_t n) {
    for (size_t k = 0; k < n;) {
        size_t o = (at + k) % HB_PIECE, w = HB_PIECE - o < n - k ? HB_PIECE - o : n - k;
        if (src) memcpy(m->p[(at + k) / HB_PIECE] + o, (const char *)src + k, w); else memset(m->p[(at + k) / HB_PIECE] + o, 0, w);
        k += w;
    }
}
static long hb_put(HostBlob *m, const char *b, size_t n) {
    if (m->bad || !hb_room(m, m->pos + n)) { m->bad = 1; return -1; }
    if (m->pos > m->size) hb_poke(m, m->size, NULL, m->pos - m->size);     // a write after a seek past the end
    hb_poke(m, m->pos, b, n);
    m->pos += n;
    if (m->pos > m->size) m->size = m->pos;
    return (long)n;
}
static long long hb_seekto(HostBlob *m, long long off, int whence) {
    long long to = whence == SEEK_SET ? off : whence == SEEK_CUR ? (long long)m->pos + off : (long long)m->size + off;
    if (to < 0) return -1;
    m->pos = (size_t)to;
    return to;
}
static void hb_reset(HostBlob *m) { m->pos = m->size = 0; m->bad = 0; }
static void hb_free(HostBlob *m) { for (size_t k = 0; k < m->np; k++) free(m->p[k]); free(m->p); memset(m, 0, sizeof *m); }
#ifdef __APPLE__
static int hb_w(void *c, const char *b, int n) { return (int)hb_put(c, b, (size_t)n); }
static fpos_t hb_s(void *c, fpos_t off, int whence) { return (fpos_t)hb_seekto(c, off, whence); }
static FILE *hb_open(HostBlob *m) { return funopen(m, NULL, hb_w, hb_s, NULL); }
#else
static ssize_t hb_w(void *c, const char *b, size_t n) { return (ssize_t)hb_put(c, b, n); }
static int hb_s(void *c, off_t *off, int whence) { long long to = hb_seekto(c, *off, whence); if (to < 0) return -1; *off = (off_t)to; return 0; }
static FILE *hb_open(HostBlob *m) { return fopencookie(m, "w", (cookie_io_functions_t){NULL, hb_w, hb_s, NULL}); }
#endif

// The same bytes as before: each section {name[8], u32 length, bytes}, the length patched in once the section is written.
static int host_blob(HostBlob *m, char *why, size_t nwhy) {
    hb_reset(m);
    FILE *f = hb_open(m);
    if (!f) { snprintf(why, nwhy, "host blob stream"); return 0; }
    static char vbuf[65536];
    setvbuf(f, vbuf, _IOFBF, sizeof vbuf);
    for (int k = 0; k < NSEC; k++) {
        char name[8] = {0};
        uint32_t n = 0;
        strncpy(name, sections[k].name, 8);
        fwrite(name, 8, 1, f); fwrite(&n, 4, 1, f);
        int ok = !fflush(f) && !m->bad;
        size_t at = m->size;                    // the section's first byte
        ok = ok && sections[k].save(f) && !fflush(f) && !m->bad && !fseek(f, 0, SEEK_END) && m->pos == m->size;
        if (!ok) { snprintf(why, nwhy, "section %s refused", sections[k].name); fclose(f); hb_free(m); return 0; }
        n = (uint32_t)(m->size - at);
        hb_poke(m, at - 4, &n, 4);
        if (!epoching) rn_log("snap: section %s %u bytes", sections[k].name, n);
    }
    if (fclose(f) || m->bad) { hb_free(m); snprintf(why, nwhy, "host blob"); return 0; }
    return 1;
}

// ---- return addresses ------------------------------------------------------------------------------------------------
// The words of a thread's guest stack [esp, TEB+4) that follow a call instruction in an image (rn_backtrace's test):
// a superset of its return addresses. A restore resumes at each one, so each must be a lifted function or a resume site.
static int quiet;                             // a page save's retries: the first refusal logged the chain already
static uint32_t logged[512], nlogged;         // return addresses this save request has logged (a retry logs only new ones)
// 1 when a call ends exactly at p: E8 rel32, or FF /2 whose ModRM (and SIB) decode to exactly that length. Testing the
// opcode byte at a fixed distance took `ff d0` (call eax, 2 bytes) 7 bytes back for a call [disp32+sib] and refused saves
// for stack words inside other instructions (0x4eb90b in a jne, 0x13c2eec after an fstp); it also missed the 4-byte
// call [reg+sib+disp8] (ff 54 24 xx), whose returns went unchecked.
static int follows_ff_call(const uint8_t *p) {
    static const int lens[] = {2, 3, 4, 6, 7};
    for (int k = 0; k < 5; k++) {
        const uint8_t *q = p - lens[k];
        if (q[0] != 0xff || (q[1] & 0x38) != 0x10) continue;
        int mod = q[1] >> 6, rm = q[1] & 7, len = 2;
        if (mod != 3) {
            if (rm == 4) len += 1 + (mod == 0 && (q[2] & 7) == 5 ? 4 : 0);
            else if (mod == 0 && rm == 5) len += 4;
            len += mod == 1 ? 1 : mod == 2 ? 4 : 0;
        }
        if (len == lens[k]) return 1;
    }
    return 0;
}
// `call rel32` lands in an image, or those five bytes are no call: 0xb6592a (dis.py: inside `mov ecx, ebx`, the e8 is in
// `shr eax, 0x1f`, "target" 0x8c785c49) was plain data on a stack and refused every save at the wheel of free.1.
static int follows_call(const uint8_t *p, uint32_t v) {
    int32_t rel; memcpy(&rel, p - 4, 4);
    return (p[-5] == 0xe8 && image_of(v + (uint32_t)rel) >= 0) || follows_ff_call(p);
}
// A word after `call rel32` to a function that never reaches a host API (tools/snap/leaf_calls.py: no indirect call or
// jump in its whole static call tree) is stale: every quiesced thread is inside a host API, so none is inside that callee.
// maintainer 2026-12-15: 0x69a4fa, after `call 0xe73200` (CRT memmove), refused every Quick Resume save while driving.
// Only when no FF call ends at the same place, so the bytes of a real indirect call are never read as an E8 one.
#include "snap_leaf_gog.inc"
static int stale_leaf_call(const uint8_t *p, uint32_t v) {
    int im = image_of(v);                       // the table is the exe's (never relocated: IMAGE_BASE)
    if (p[-5] != 0xe8 || follows_ff_call(p) || im < 0 || rn_images[im].base != IMAGE_BASE) return 0;
    int32_t rel; memcpy(&rel, p - 4, 4);
    uint32_t t = v + (uint32_t)rel;
    size_t lo = 0, hi = sizeof snap_leaf / sizeof snap_leaf[0];
    while (lo < hi) { size_t m = (lo + hi) / 2; if (snap_leaf[m] < t) lo = m + 1; else hi = m; }
    return lo < sizeof snap_leaf / sizeof snap_leaf[0] && snap_leaf[lo] == t;
}
int snap_check_stack(Ctx *c, uint32_t tid) {
    uint32_t hi = ld(c, c->fs + 4, 4), missing = 0, stale = 0;
    char list[480] = "", slist[64] = "";
    for (uint32_t a = c->r[ESP]; a >= LOW && a + 4 <= hi && a + 4 <= c->memsz; a += 4) {
        uint32_t v = ld(c, a, 4);
        if (image_of(v) < 0 || v < IMAGE_BASE + 0x1006) continue;
        const uint8_t *p = c->mem + v;
        if (!follows_call(p, v)) continue;
        if (dispatch_has_entry(v) || dispatch_has_resume(v)) continue;
        if (stale_leaf_call(p, v)) { if (stale++ < 4) snprintf(slist + strlen(slist), sizeof slist - strlen(slist), " %08x", v); continue; }
        missing++;
        int seen = 0;
        for (uint32_t k = 0; k < nlogged && !seen; k++) seen = logged[k] == v;
        if (seen) continue;
        if (nlogged < 512) logged[nlogged++] = v;
        snprintf(list + strlen(list), sizeof list - strlen(list), " %08x", v);
    }
    if (stale && !quiet && !epoching) rn_log("snap: thread %x: %u stale stack words after calls to functions that never reach an API:%s", tid, stale, slist);
    if (list[0]) rn_log("snap: thread %x: %u return addresses have no resumable variant, new:%s", tid, missing, list);
    return !missing;
}

// host/park.inc: could this thread, blocked in a wait, run on from its guest stack alone? 0, or the first return address
// without a resumable variant.
uint32_t snap_first_gap(Ctx *c) {
    uint32_t hi = ld(c, c->fs + 4, 4);
    for (uint32_t a = c->r[ESP]; a >= LOW && a + 4 <= hi && a + 4 <= c->memsz; a += 4) {
        uint32_t v = ld(c, a, 4);
        if (image_of(v) < 0 || v < IMAGE_BASE + 0x1006) continue;
        const uint8_t *p = c->mem + v;
        if (follows_call(p, v) && !dispatch_has_entry(v) && !dispatch_has_resume(v) && !stale_leaf_call(p, v)) return v;
    }
    return 0;
}

// The caller runs on at c->ret, the return address Present popped: it must resume like the ones on the stack.
static int check_ret(Ctx *c, uint32_t tid) {
    if (dispatch_has_entry(c->ret) || dispatch_has_resume(c->ret)) return 1;
    rn_log("snap: thread %x: Present returns to %08x, which has no resumable variant", tid, c->ret);
    return 0;
}

// ---- save ------------------------------------------------------------------------------------------------------------
// c: the caller (the thread back from Present). The header holds the main thread's Ctx; a guest thread caller's Ctx is in
// its Thread record (threads section, resume kind 4).
static int save(Ctx *c, uint32_t tid, const char *path, char *why, size_t nwhy) {
    uint64_t t0 = mono_us();
    int ok = snap_check_stack(g_ctx, 0xc) & threads_check_stacks() & check_ret(c, tid);
    if (!ok) { snprintf(why, nwhy, "return addresses with no resumable variant"); return -1; }
    c = g_ctx;
    if (!heaps_whole(c, why, nwhy)) return -1;
    HostBlob hb = {0};
    if (!host_blob(&hb, why, nwhy)) return 0;
    size_t hlen = hb.size;
    uint64_t t_host = mono_us();
    SnapRun *runs = NULL;
    uint32_t nruns = 0, cap = 0, npages = 0;
    if (getenv("RN_SNAPCENSUS")) win32_mem_census(c);
    int ndead = win32_dead_ranges(dead, 16386), d = 0;
    for (uint32_t a = 0; a + 4096u <= c->memsz; a += 4096u) {
        while (d < ndead && dead[d][1] <= a) d++;
        if (d < ndead && a >= dead[d][0]) { a = dead[d][1] - 4096u; continue; }
        if (!page_nonzero(c->mem + a)) continue;
        npages++;
        if (nruns && runs[nruns - 1].addr + runs[nruns - 1].pages * 4096u == a) { runs[nruns - 1].pages++; continue; }
        if (nruns == cap) { cap = cap ? 2 * cap : 1024; runs = realloc(runs, cap * sizeof *runs); }
        runs[nruns++] = (SnapRun){a, 1};
    }
    uint64_t t_scan = mono_us();
    SnapHdr hdr = {MAGIC, FORMAT, c->memsz, (uint32_t)sizeof(Ctx), build_tag(), nruns, npages, (uint32_t)hlen, 0, now_us()};
    uint64_t total = sizeof hdr + sizeof *c + (uint64_t)nruns * sizeof *runs + (uint64_t)npages * 4096u + hlen;
    Sink s = {NULL, 0, 1, 14695981039346656037ull, 0};
    int defer_hash = 0;
#ifdef __EMSCRIPTEN__
    s.js = MAIN_THREAD_EM_ASM_INT({ return typeof Module.rnSnapBegin === 'function' ? 1 : 0; });
    if (s.js) {
        int r = MAIN_THREAD_EM_ASM_INT({ return Module.rnSnapBegin(UTF8ToString($0), $1) | 0; }, path, (double)total);
        if (!r) s.ok = 0;
        defer_hash = (r == 2);   // web worker computes exact Format 1 FNV-1a 64 hash after game resumes
    }
#endif
    if (!s.js && !(s.f = fopen(path, "wb"))) s.ok = 0;
    sink_put(&s, &hdr, sizeof hdr, 0);          // the hash is patched in at the end
    sink_put(&s, c, sizeof *c, !defer_hash);
    sink_put(&s, runs, (size_t)nruns * sizeof *runs, !defer_hash);
#ifdef __EMSCRIPTEN__
    if (s.js && s.ok && MAIN_THREAD_EM_ASM_INT({ return typeof Module.rnSnapRuns === 'function' ? 1 : 0; })) {
        if (!defer_hash) for (uint32_t r = 0; r < nruns; r++) s.hash = fnv64(s.hash, c->mem + runs[r].addr, (size_t)runs[r].pages * 4096u);
        s.ok = MAIN_THREAD_EM_ASM_INT({ return Module.rnSnapRuns($0 >>> 0, $1 >>> 0, $2 >>> 0) ? 1 : 0; }, (uintptr_t)c->mem, (uintptr_t)runs, nruns);
        s.n += (uint64_t)npages * 4096u;
    } else
#endif
    for (uint32_t r = 0; r < nruns; r++) sink_put(&s, c->mem + runs[r].addr, (size_t)runs[r].pages * 4096u, !defer_hash);
    for (size_t k = 0, left = hlen; left; k++) { size_t w = left < HB_PIECE ? left : HB_PIECE; sink_put(&s, hb.p[k], w, !defer_hash); left -= w; }
    hdr.hash = defer_hash ? 0 : s.hash;
#ifdef __EMSCRIPTEN__
    if (s.js) {
        uint32_t hw[2] = {(uint32_t)hdr.hash, (uint32_t)(hdr.hash >> 32)};
        s.ok = MAIN_THREAD_EM_ASM_INT({ return Module.rnSnapEnd($0, $1 >>> 0, $2 >>> 0) ? 1 : 0; }, s.ok, hw[0], hw[1]) && s.ok;
    }
#endif
    if (s.f) {
        if (s.ok && (fseek(s.f, 0, SEEK_SET) || fwrite(&hdr, sizeof hdr, 1, s.f) != 1)) s.ok = 0;
        if (fclose(s.f)) s.ok = 0;
    }
    free(runs); hb_free(&hb);
    if (!s.ok) { snprintf(why, nwhy, "cannot write %s", path); return -1; }
    last_snap_bytes = total;
    rn_log("snap: saved %s: %llu bytes (%u non-zero pages = %.1f MB in %u runs, host %zu bytes), hash %016llx; "
           "host %.1f ms, page scan %.1f ms, write %.1f ms, total %.1f ms",
           path, (unsigned long long)total, npages, npages / 256.0, nruns, hlen, (unsigned long long)hdr.hash,
           (double)(t_host - t0) / 1000, (double)(t_scan - t_host) / 1000, ms_since(t_scan), ms_since(t0));
    return 1;
}

// ---- epoch: the same state as a save, but the page's workers (web/epoch.js) take only the pages that changed --------------
// The box: 0 seq, C raises it when the game stands still | 1 workers finished | 2 pages listed | 3 list of page addresses in wasm
// memory | 4 guest memory base | 5 result of this seq: 0 open, 1 good, 2 bad | 6 host blob pieces (1 MiB each) | 7 host blob bytes |
// 8 SnapHdr, the main Ctx behind it | 9 workers (the page sets it) | 10 Present | 11 stop us | 12 quiesce us | 13 host blob us |
// 14 wait for the workers us | 15 requests given up |
// 17 the host heap's start, 18 where its end is kept (web/heap_walk.js looks at both heaps before a commit is written) |
// 16 the mark of the GPU store's index that goes with this epoch, 0 = every copy is in guest memory (d3d9_own_mark). The pieces stay valid until the next epoch starts (save uses its own HostBlob).
static _Atomic uint32_t ep_box[20];
static uint32_t *ep_list;
static HostBlob ep_blob;
static struct { SnapHdr h; Ctx c; } ep_head;
static uint64_t ep_t0;                     // when the stop began (the wait for the threads included)
#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE uint32_t *rn_epoch_box(void) { return (uint32_t *)(uintptr_t)ep_box; }
#endif
static int epoch(Ctx *c, uint32_t tid, uint32_t present, char *why, size_t nwhy) {
#ifdef __EMSCRIPTEN__
    uint64_t t0 = mono_us();
    if (!(snap_check_stack(g_ctx, 0xc) & threads_check_stacks() & check_ret(c, tid))) { snprintf(why, nwhy, "return addresses with no resumable variant"); return -1; }
    c = g_ctx;
    if (!ep_list && !(ep_list = malloc((c->memsz >> 12) * 4u))) { snprintf(why, nwhy, "no memory for the page list"); return -1; }
    hb_reset(&ep_blob);
    int ndead = win32_dead_ranges(dead, 16386), d = 0;
    uint32_t n = 0, base = (uint32_t)(uintptr_t)c->mem;
    for (uint32_t a = 0; a + 4096u <= c->memsz; a += 4096u) {
        while (d < ndead && dead[d][1] <= a) d++;
        if (d < ndead && a >= dead[d][0]) { a = dead[d][1] - 4096u; continue; }
        ep_list[n++] = base + a;
    }
    uint32_t mark = d3d9_own_mark();
    if (mark == OWN_NOMARK) { snprintf(why, nwhy, "a dropped copy is on the GPU only"); return -1; }
    ep_box[16] = mark;
    uint32_t lo; ep_box[18] = (uint32_t)(uintptr_t)win32_heap(&lo); ep_box[17] = lo;
    ep_head.c = *c;
    ep_box[1] = 0; ep_box[5] = 0; ep_box[2] = n; ep_box[3] = (uint32_t)(uintptr_t)ep_list; ep_box[4] = base; ep_box[8] = (uint32_t)(uintptr_t)&ep_head;
    ep_box[10] = present;
    ep_box[0]++;
    emscripten_futex_wake((void *)&ep_box[0], 64);        // the workers read guest memory while this thread writes the host's state
    int ok = host_blob(&ep_blob, why, nwhy);
    uint64_t t1 = mono_us();
    for (uint32_t k; (k = ep_box[1]) < ep_box[9];) {
        if (mono_us() - t1 > 100000) { snprintf(why, nwhy, "%u of %u epoch workers answered", k, ep_box[9]); ok = 0; break; }
        emscripten_futex_wait((void *)&ep_box[1], k, 50);
    }
    uint64_t t2 = mono_us();
    ep_head.h = (SnapHdr){MAGIC, FORMAT, c->memsz, (uint32_t)sizeof(Ctx), build_tag_once(), 0, n, (uint32_t)ep_blob.size, 0, now_us()};
    ep_box[6] = (uint32_t)(uintptr_t)ep_blob.p; ep_box[7] = (uint32_t)ep_blob.size;
    ep_box[11] = (uint32_t)(mono_us() - ep_t0); ep_box[12] = (uint32_t)(t0 - ep_t0); ep_box[13] = (uint32_t)(t1 - t0); ep_box[14] = (uint32_t)(t2 - t1);
    ep_box[5] = ok ? 1 : 2;
    emscripten_futex_wake((void *)&ep_box[5], 64);
    return ok ? 1 : -1;
#else
    (void)c; (void)tid; (void)present; snprintf(why, nwhy, "epochs need the page's workers"); return -1;
#endif
}

// rn_par: threads entering an API while a save quiesces wait here, before the host lock, as "queued" (busy in = 2).
static pthread_mutex_t park_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t park_cv = PTHREAD_COND_INITIALIZER;
// A thread stops only where it blocks: its stack is then the chain above a wait (x2w_rs module.rs resume_roots).
int snap_park_api(const char *api) {
    static const char *const ok[] = {"WaitForSingleObject", "WaitForSingleObjectEx", "WaitForMultipleObjects",
        "WaitForMultipleObjectsEx", "MsgWaitForMultipleObjects", "MsgWaitForMultipleObjectsEx", "Sleep", "SleepEx",
        "SwitchToThread", "GetQueuedCompletionStatus", NULL};
    for (int k = 0; ok[k]; k++) if (!strcmp(api, ok[k])) return 1;
    return 0;
}
void snap_park(uint32_t api, uint32_t *in, uint32_t *busy_api) {
    if (!snap_park_api(dispatch_api_name(api))) return;
    pthread_mutex_lock(&park_mu);
    *busy_api = api;
    *in = 2;
    while (rn_snap_stop) pthread_cond_wait(&park_cv, &park_mu);
    pthread_mutex_unlock(&park_mu);
}

static _Atomic uint32_t held;              // threads snap_hold stopped during this save (logged when it ends)
void snap_hold(void) {
    held++;
    pthread_mutex_lock(&park_mu);
    while (rn_snap_stop) pthread_cond_wait(&park_cv, &park_mu);
    pthread_mutex_unlock(&park_mu);
}

static uint32_t present_api;
__attribute__((constructor)) static void snap_init(void) { rn_snap_armed = getenv("RN_SNAP_SAVE") && *getenv("RN_SNAP_SAVE"); }
// A save the page asks for (web/snap.js Quick Resume): <file> at the next Present, as RN_SNAP_SAVE does at RN_SNAP_AT.
static char req_path[96];
static volatile int req_pending;
static uint64_t req_t0;
#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE
#endif
int rn_snap_request(const char *file) {
    if (rn_snap_armed || !file || strlen(file) >= sizeof req_path || (g_ctx && g_ctx->halt)) return 0;   // never from a stopped game
    strcpy(req_path, file);
    req_t0 = mono_us();
    req_pending = 1;
    rn_snap_armed = 1;
    return 1;
}
#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE uint32_t rn_guest_base(void) { return g_ctx ? (uint32_t)(uintptr_t)g_ctx->mem : 0; }
EMSCRIPTEN_KEEPALIVE uint32_t rn_guest_pages(void) { return g_ctx ? g_ctx->memsz >> 12 : 0; }
EMSCRIPTEN_KEEPALIVE uint32_t rn_ctx_size(void) { return (uint32_t)sizeof(Ctx); }
EMSCRIPTEN_KEEPALIVE double rn_snap_estimate(void) {
    if (last_snap_bytes) return (double)last_snap_bytes;
    return 0;
}
EMSCRIPTEN_KEEPALIVE int rn_epoch_request(void) { return ep_box[9] && !rn_snap_armed ? rn_snap_request("@epoch") : 0; }
#endif
__attribute__((weak)) void rn_alloc_mag_reset(void) {}
__attribute__((weak)) void rn_cubemap_reset(void) {}
void snap_after_api(Ctx *c, uint32_t api) {
    if (!present_api) present_api = (host_addr_of("d3d9.dll", "IDirect3DDevice9::Present") - HOST_BASE) >> 4;
    if (api != present_api) return;
    static uint32_t presents, at, tries;
    if (req_pending) { req_pending = 0; at = presents + 1; tries = 0; quiet = 0; nlogged = 0; }
    if (!at) { const char *e = getenv("RN_SNAP_AT"); at = e && atoi(e) > 0 ? (uint32_t)atoi(e) : 1; }
    if (++presents < at) return;
    const char *path = req_path[0] ? req_path : getenv("RN_SNAP_SAVE");
    char why[256] = "";
    uint64_t t0 = mono_us();
    int ok;
    epoching = !strcmp(path, "@epoch");
    ep_t0 = t0;
    if (physx_snap_starting()) { snprintf(why, sizeof why, "PhysX kernels still compiling"); ok = 0; }   // a try, without holding the frame
    // An epoch never calls the GPU's copies back (160 MB and up to a second each time): they stay on disk, see d3d9_own_mark.
    else if (!epoching && !d3d9_own_all()) { snprintf(why, sizeof why, "no memory for the copies the GPU holds"); ok = 0; }
    else if (rn_par) {                                   // caller holds the host lock; guest code may run on other threads
        uint64_t until = t0 + 1000000;
        // cudaThreadSynchronize releases the host lock to wait for the worker, then
        // needs it back to return to guest code. Let it reach an ordinary resumable
        // wait BEFORE setting rn_snap_stop (which holds threads on API return).
        while (!epoching && !physx_snap_ready() && mono_us() < until) {
            struct timespec ts = {0, 200000};
            gil_release();
            nanosleep(&ts, NULL);
            gil_acquire();
        }
        // A thread that came back from an API it cannot restart (CreateVertexShader, while the game loads) is held by snap_hold until
        // this ends, so this would never end: a page's save asked for on the loading screen froze the game for good. Quiescing
        // takes under 1 ms when it can happen at all; else everyone goes on and the next Present tries again.
        until = mono_us() + (epoching ? 4000 : req_path[0] ? 100000 : 1000000);     // an epoch would rather skip this frame than stop it
        rn_snap_stop = 1;
        while (!(ok = threads_quiesced(why, sizeof why)) && mono_us() < until) {
            struct timespec ts = {0, 200000};
            nanosleep(&ts, NULL);
        }
    } else ok = threads_quiesced(why, sizeof why);  // the GIL: every other thread is already inside an API
    if (ok && !epoching && d3d9_own_gone()) { snprintf(why, sizeof why, "a texture went to the GPU meanwhile"); ok = 0; }
    if (ok && !physx_snap_ready()) { snprintf(why, sizeof why, "PhysX worker still draining"); ok = 0; }
    double q_ms = ms_since(t0);
    if (ok) {
        if (!epoching) rn_log("snap: quiesced at Present %u in %.2f ms (try %u); saving", presents, q_ms, tries + 1);
        ok = epoching ? epoch(c, ld(c, c->fs + 0x24, 4), presents, why, sizeof why) : save(c, ld(c, c->fs + 0x24, 4), path, why, sizeof why);
    }
    if (rn_par) {
        pthread_mutex_lock(&park_mu);
        rn_snap_stop = 0;
        pthread_cond_broadcast(&park_cv);
        pthread_mutex_unlock(&park_mu);
        if (held && !epoching) { rn_log("snap: %u thread(s) came back from a host API during the save and waited for its end", (unsigned)held); held = 0; }
    }
    if (ok > 0) {
        rn_snap_armed = 0;
        quiet = 0;
        if (getenv("RN_SNAP_EXIT") && atoi(getenv("RN_SNAP_EXIT"))) { rn_log("snap: RN_SNAP_EXIT"); fflush(stdout); _exit(0); }
        return;
    }
    // A page's save retries at each next Present for both reasons (the threads are elsewhere a frame later); an agent's
    // RN_SNAP_SAVE stops at return addresses with no resumable variant (a lifter gap to fix).
    uint32_t max_tries = req_path[0] ? 30 : 600;
    int give_up = (ok < 0 && !req_path[0]) || ++tries >= max_tries || (req_path[0] && mono_us() - req_t0 > 2000000);     // the page gives up at 2.5 s
    if (!quiet || give_up) rn_log("snap: not at Present %u (%s)%s", presents, why, give_up ? "; giving up" : ", retrying at the next one");
    if (epoching && give_up) ep_box[15]++;
    quiet = req_path[0] && !give_up;
    if (give_up) { rn_snap_armed = 0; quiet = 0; }
}

// ---- load ------------------------------------------------------------------------------------------------------------
static int fail(Src *s, const char *path, const char *what) {
    rn_log("snap: %s: %s", path, what);
    if (s->f) fclose(s->f);
    return 0;
}
// Zeroes what the host's own init wrote in [a, end). No guest code has run in this process, so nothing was ever written in the
// dead ranges, and reading them would commit a page each: about 1 GB that stays for the rest of the session.
static uint32_t clear_init(Ctx *c, uint32_t a, uint32_t end, int ndead, int *d) {
    uint32_t cleared = 0;
    for (; a + 4096u <= end; a += 4096u) {
        while (*d < ndead && dead[*d][1] <= a) ++*d;
        if (*d < ndead && a >= dead[*d][0]) { a = dead[*d][1] - 4096u; continue; }
        if (page_nonzero(c->mem + a)) { memset(c->mem + a, 0, 4096); cleared++; }
    }
    return cleared;
}
int snap_load(Ctx *c, const char *path) {
    uint64_t t0 = mono_us();
    Src s = {NULL, 0, 0};
#ifdef __EMSCRIPTEN__
    s.js = MAIN_THREAD_EM_ASM_INT({ return typeof Module.rnSnapRead === 'function' ? 1 : 0; });
#endif
    if (!s.js && !(s.f = fopen(path, "rb"))) return fail(&s, path, "cannot open");
    SnapHdr h;
    if (!src_get(&s, &h, sizeof h) || h.magic != MAGIC || h.format != FORMAT) return fail(&s, path, "not a snapshot (format 1)");
    if (h.memsz != c->memsz) { rn_log("snap: saved with RN_GUEST_MB=%u", h.memsz >> 20); return fail(&s, path, "guest memory size differs"); }
    if (h.ctxsz != sizeof *c || h.build != build_tag()) return fail(&s, path, "saved by another build (lift or host structs)");
    if (h.nruns > (c->memsz >> 12) || h.npages > (c->memsz >> 12) || h.host_len > (256u << 20)) return fail(&s, path, "header out of range");
    uint64_t hash = 14695981039346656037ull;
    Ctx saved;
    SnapRun *runs = malloc((h.nruns ? h.nruns : 1) * sizeof *runs);
    if (!src_get(&s, &saved, sizeof saved) || !src_get(&s, runs, h.nruns * sizeof *runs)) { free(runs); return fail(&s, path, "truncated"); }
    hash = fnv64(fnv64(hash, &saved, sizeof saved), runs, h.nruns * sizeof *runs);
    // Guest memory: the runs, then zero every other page the host's own init wrote (win32_init, threads_init).
    uint32_t next = 0, cleared = 0, pages = 0;
    int ndead = win32_dead_ranges(dead, 16386), d = 0;
    for (uint32_t r = 0; r < h.nruns; r++) {
        uint32_t a = runs[r].addr, n = runs[r].pages;
        if ((a & 0xfff) || a < next || !n || n > ((c->memsz - a) >> 12)) { free(runs); return fail(&s, path, "bad page run"); }
        cleared += clear_init(c, next, a, ndead, &d);
        if (!src_get(&s, c->mem + a, (size_t)n * 4096u)) { free(runs); return fail(&s, path, "truncated in guest memory"); }
        hash = fnv64(hash, c->mem + a, (size_t)n * 4096u);
        next = a + n * 4096u;
        pages += n;
    }
    cleared += clear_init(c, next, c->memsz, ndead, &d);
    free(runs);
    uint64_t t_mem = mono_us();
    char *hb = malloc(h.host_len ? h.host_len : 1);
    if (!src_get(&s, hb, h.host_len)) { free(hb); return fail(&s, path, "truncated in host sections"); }
    hash = fnv64(hash, hb, h.host_len);
    if (s.f) fclose(s.f);
#ifdef __EMSCRIPTEN__
    if (s.js) MAIN_THREAD_EM_ASM({ if (Module.rnSnapDone) Module.rnSnapDone(); });
#endif
    if ((h.hash && hash != h.hash) || pages != h.npages) {      // 0: put together from epochs, every page checked by web/epoch_worker.js
        free(hb);
        rn_log("snap: %s: hash %016llx, header says %016llx (%u of %u pages)", path, (unsigned long long)hash, (unsigned long long)h.hash, pages, h.npages);
        return 0;
    }
    saved.mem = c->mem; saved.memsz = c->memsz;
    *c = saved;
    FILE *f = fmemopen(hb, h.host_len ? h.host_len : 1, "rb");
    loading = 1;
    for (int k = 0; k < NSEC; k++) {
        char name[9] = {0};
        uint32_t n;
        long at = ftell(f);
        if (fread(name, 8, 1, f) != 1 || fread(&n, 4, 1, f) != 1 || strncmp(name, sections[k].name, 8)) { rn_log("snap: section %d is not %s", k, sections[k].name); fclose(f); free(hb); return 0; }
        if (!sections[k].load(f, c) || ftell(f) != at + 12 + (long)n) { rn_log("snap: section %s did not load", sections[k].name); fclose(f); free(hb); return 0; }
    }
    loading = 0;
    fclose(f);
    free(hb);
    char sick[160];
    if (!heaps_whole(c, sick, sizeof sick)) { rn_log("snap: %s: %s", path, sick); return 0; }
    rn_log("snap: restored %s: %u pages (%.1f MB) + host %u bytes, %u init pages cleared, hash ok; memory %.1f ms, host %.1f ms, total %.1f ms",
           path, pages, pages / 256.0, h.host_len, cleared, (double)(t_mem - t0) / 1000, ms_since(t_mem), ms_since(t0));
    rn_alloc_mag_reset();
    rn_cubemap_reset();
    threads_snap_start();
    // The main thread returned from Present, or (a guest thread presented) waits in an API it now issues again; then it
    // runs on through the continuation at each return address of its guest stack.
    uint32_t base = host_addr_of("rn", "entry_returned"), api;
    if (threads_snap_main_api(&api)) rn_host_call(c, HOST_BASE + 16u * api);
    while (!c->halt && c->ret != base) rn_resume(c, c->ret);
    if (!c->halt) rn_halt(c, "entry point returned eax=%08x", c->r[EAX]);
    rn_stop(c);
    return 1;
}
