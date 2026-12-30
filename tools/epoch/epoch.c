// Page scanner of the epoch log. It runs over the GAME's shared memory, so it owns no stack and no static data there:
// every value lives in a wasm local (tools/epoch/build.sh refuses a binary with a stack pointer or a data segment).
#include <stdint.h>
#include <wasm_simd128.h>
typedef uint32_t u32; typedef uint64_t u64; typedef uint8_t u8;
#define EXPORT(n) __attribute__((export_name(n)))
// In the isolated writer only these reads address the game. build.sh lowers the two
// intrinsics to loads from memory 1. The normal scanner uses memory 0 throughout.
#ifdef ISOLATED
__attribute__((import_module("game"), import_name("word"))) extern u32 game_word(const u32 *);
__attribute__((import_module("game"), import_name("vector"))) extern v128_t game_vector(const u8 *);
#else
#define game_word(p) (*(p))
#define game_vector(p) wasm_v128_load(p)
#endif
// 64 bits over 4 KB. Per 64-byte stripe: xxh3's accumulate (lo32*hi32 of data^key, plus the data itself in the other lane),
// with a key that changes per stripe, so moving two stripes changes the sum.
static inline __attribute__((always_inline)) u64 page_hash(const u8 *p, int game) {
    v128_t k = wasm_u64x2_const(0x9e3779b185ebca87ull, 0xc2b2ae3d27d4eb4full), dk = wasm_u64x2_const(0x165667b19e3779f9ull, 0x27d4eb2f165667c5ull);
    v128_t a0 = k, a1 = dk, a2 = k, a3 = dk;
#define LANE(a, o) { v128_t d = game ? game_vector(p + (o)) : wasm_v128_load(p + (o)), x = wasm_v128_xor(d, k); \
        a = wasm_i64x2_add(a, wasm_i64x2_add(wasm_u64x2_extmul_low_u32x4(wasm_i32x4_shuffle(x, x, 0, 2, 0, 2), wasm_i32x4_shuffle(x, x, 1, 3, 1, 3)), wasm_i64x2_shuffle(d, d, 1, 0))); k = wasm_i64x2_add(k, dk); }
    for (const uint8_t *e = p + 4096; p != e; p += 64) { LANE(a0, 0) LANE(a1, 16) LANE(a2, 32) LANE(a3, 48) }
#undef LANE
    u64 h = 0x9fb21c651e98df25ull;
#define MIX(w) h = (h ^ (u64)(w)) * 0x9e3779b97f4a7c15ull, h ^= h >> 32;
    MIX(wasm_i64x2_extract_lane(a0, 0)) MIX(wasm_i64x2_extract_lane(a0, 1)) MIX(wasm_i64x2_extract_lane(a1, 0)) MIX(wasm_i64x2_extract_lane(a1, 1))
    MIX(wasm_i64x2_extract_lane(a2, 0)) MIX(wasm_i64x2_extract_lane(a2, 1)) MIX(wasm_i64x2_extract_lane(a3, 0)) MIX(wasm_i64x2_extract_lane(a3, 1))
    return h;
}
// list[from, to): page addresses. table: one hash per page of the guest (index = (addr - mem) >> 12). Writes the addresses
// whose hash differs to out and stores the new hash. Returns how many.
EXPORT("scan") u32 scan(const u32 *list, u32 from, u32 to, u32 mem, u64 *table, u32 *out) {
    u32 n = 0;
    for (u32 i = from; i < to; i++) {
        u32 a = list[i];
        u64 h = page_hash((const uint8_t *)a, 0), *t = &table[(a - mem) >> 12];
        if (*t != h) { *t = h; out[n++] = a; }
    }
    return n;
}
// The pages of list[from, to) whose hash differs, copied to stage (at most cap): out[k] = the index in list, table = the hash of
// the COPY, so a page the game writes meanwhile is found again next time. seq: 0 = the table index is the page number from mem,
// else seq-1+i (the host blob's pages, which lie anywhere). Returns how many; stop[0] = where to go on (to = finished).
EXPORT("take") u32 take(const u32 *list, u32 from, u32 to, u32 mem, u64 *table, u32 *out, u8 *stage, u32 cap, u32 seq, u32 *stop) {
    u32 n = 0, i = from;
    for (; i < to && n < cap; i++) {
        const u8 *p = (const u8 *)game_word(list + i);
        u64 *t = &table[seq ? seq - 1 + i : ((u32)p - mem) >> 12];
        if (*t == page_hash(p, 1)) continue;
        u8 *q = stage + 4096u * n;
        for (u32 o = 0; o < 4096; o += 64) {
            wasm_v128_store(q + o, game_vector(p + o)); wasm_v128_store(q + o + 16, game_vector(p + o + 16));
            wasm_v128_store(q + o + 32, game_vector(p + o + 32)); wasm_v128_store(q + o + 48, game_vector(p + o + 48));
        }
        *t = page_hash(q, 0);
        out[n++] = i;
    }
    *stop = i;
    return n;
}
// A restore: the first of n pages at p whose hash is not want[k], or n.
EXPORT("verify") u32 verify(const u8 *p, u32 n, const u64 *want) {
    for (u32 k = 0; k < n; k++) if (page_hash(p + 4096u * k, 0) != want[k]) return k;
    return n;
}
