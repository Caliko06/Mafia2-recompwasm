// Harness for host/fast.c rn_fast_inflate; driven by test_fast_inflate.py (native ctypes, wasm, ASan).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rt.h"

extern int rn_fast_inflate(Ctx *c);
_Thread_local uint32_t rn_mxcsr = 0x1f80;

// cdecl call of the hook with [esp] = return address, [esp+4] = strm, [esp+8] = flush, already in mem.
int t_call(uint8_t *mem, uint32_t memsz, uint32_t esp, uint32_t *eax, uint32_t *esp_out) {
    static Ctx c;
    memset(&c, 0, sizeof c);
    c.mem = mem;
    c.memsz = memsz;
    c.r[ESP] = esp;
    int hit = rn_fast_inflate(&c);
    *eax = c.r[EAX];
    *esp_out = c.r[ESP];
    return hit;
}

#ifndef T_LIB
#define MEMSZ 0x400000u
#define STRM 0x20000u
#define STATE 0x40000u
#define SP 0x3f0000u
#define IN 0x100000u
#define OUT 0x200000u

static uint8_t mem[MEMSZ], tmpl[0x38 + 0x2530];
static uint32_t n_blocks, clen[256], rlen[256];
static uint8_t *cdata[256];

static uint32_t r32(uint32_t a) { uint32_t v; memcpy(&v, mem + a, 4); return v; }
static void w32(uint32_t a, uint32_t v) { memcpy(mem + a, &v, 4); }

static void load(const char *blocks, const char *init) {
    FILE *f = fopen(blocks, "rb");
    if (!f || fread(&n_blocks, 4, 1, f) != 1 || n_blocks > 256) exit(2);
    for (uint32_t i = 0; i < n_blocks; i++) {
        if (fread(&clen[i], 4, 1, f) != 1 || fread(&rlen[i], 4, 1, f) != 1) exit(2);
        cdata[i] = malloc(clen[i]);
        if (fread(cdata[i], 1, clen[i], f) != clen[i]) exit(2);
    }
    fclose(f);
    // z_stream + inflate_state exactly as the original inflateInit2_ left them in Unicorn
    f = fopen(init, "rb");
    if (!f || fread(tmpl, 1, sizeof tmpl, f) != sizeof tmpl) exit(2);
    fclose(f);
}

static int call(const uint8_t *in, uint32_t avail_in, uint32_t avail_out, uint32_t flush) {
    memcpy(mem + STRM, tmpl, 0x38);
    memcpy(mem + STATE, tmpl + 0x38, 0x2530);
    memmove(mem + IN, in, avail_in);
    w32(STRM, IN); w32(STRM + 4, avail_in); w32(STRM + 0xc, OUT); w32(STRM + 0x10, avail_out);
    w32(STRM + 0x1c, STATE);
    w32(SP + 4, STRM); w32(SP + 8, flush);
    uint32_t eax, esp;
    int hit = t_call(mem, MEMSZ, SP, &eax, &esp);
    if (hit && (eax != 1 || esp != SP + 4)) { puts("FAIL: eax/esp"); exit(1); }
    return hit;
}

static double secs(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

int main(int argc, char **argv) {
    load(argv[1], argv[2]);
    int fuzz = argc > 3 ? atoi(argv[3]) : 0;
    uint64_t fnv = 0;
    for (uint32_t i = 0; i < n_blocks; i++) {
        const uint8_t *in = cdata[i];
        uint32_t n = clen[i], r = rlen[i];
        uint32_t adler = ((uint32_t)in[n - 4] << 24) | (in[n - 3] << 16) | (in[n - 2] << 8) | in[n - 1];
        memset(mem + OUT, 0xee, r + 64);
        if (!call(in, n, r, 4) || r32(STRM) != IN + n || r32(STRM + 4) || r32(STRM + 8) != n ||
            r32(STRM + 0xc) != OUT + r || r32(STRM + 0x10) || r32(STRM + 0x14) != r || r32(STRM + 0x2c) != 64 ||
            r32(STRM + 0x30) != adler || r32(STATE) != 0x1a || mem[OUT + r] != 0xee) {
            printf("FAIL: block %u\n", i);
            return 1;
        }
        for (uint32_t k = 0; k < r; k++) fnv = (fnv ^ mem[OUT + k]) * 0x100000001b3ull;
        // partial and truncated input, and short output, must decline and write nothing
        memset(mem + OUT, 0xee, r + 64);
        if (call(in, n / 2, r, 2) || call(in, n - 1, r, 4) || call(in, n - 5, r, 4) || call(in, n, r - 1, 4) ||
            r32(STRM) != IN || r32(STATE) || mem[OUT] != 0xee) {
            printf("FAIL: fallback on block %u\n", i);
            return 1;
        }
    }
    printf("blocks %u fnv %016llx PASS (fields, Z_STREAM_END, partial/truncated/short-output fallback)\n", n_blocks,
           (unsigned long long)fnv);
    if (fuzz) {     // memory safety of the decoder on corrupt streams (run under ASan/UBSan)
        uint32_t x = 12345, hits = 0;
        static uint8_t m[0x10000];
        for (int it = 0; it < fuzz; it++) {
            uint32_t i = it % n_blocks, n = clen[i];
            memcpy(m, cdata[i], n);
            int flips = 1 + it % 6;
            for (int f = 0; f < flips; f++) {
                x ^= x << 13; x ^= x >> 17; x ^= x << 5;
                uint32_t at = it % 3 ? 2 + x % (n > 200 ? 200 : n - 2) : 2 + x % (n - 2);   // favour block headers
                m[at] ^= 1u << ((x >> 24) & 7);
            }
            uint32_t cut = it % 7 == 0 ? 8 + x % (n - 8) : n;
            hits += call(m, cut, rlen[i], 4);
        }
        printf("fuzz %d mutants: %u accepted, rest declined, no sanitizer report\n", fuzz, hits);
        return 0;
    }
    const int reps = 200;
    uint64_t bytes = 0;
    double t = secs();
    for (int k = 0; k < reps; k++)
        for (uint32_t i = 0; i < n_blocks; i++) {
            if (!call(cdata[i], clen[i], rlen[i], 4)) return 1;
            bytes += rlen[i];
        }
    t = secs() - t;
    printf("throughput %.1f MB/s out (%d x %u blocks, %.3f s)\n", bytes / t / 1048576.0, reps, n_blocks, t);
    return 0;
}
#endif
