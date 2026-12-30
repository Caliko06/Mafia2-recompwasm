// Are the game's two heaps whole? Only while no guest thread runs (an epoch's stop, or a saved file: tools/heap/check.c). Reads only.
// dlmalloc 2.8.3 inside mafia2.exe (bytes of 0x62d4b0 malloc and 0x62d740 free; live words in three saves): malloc_state at 0x1ad1b48:
// +0 smallmap, +4 treemap, +8 dvsize, +0xc topsize, +0x10 least_addr, +0x14 dv, +0x18 top, +0x24 its magic, 0x58585858, +0x28 smallbins; 0x1ad1d04 the first segment
// {base, size, next, flags}. A chunk is {size of the previous if free, size | 1 previous in use | 2 in use}, its memory at +8; a segment ends in a head of 7.
// Host heap (HeapAlloc, host/win32.c): {size | 1 in use, size of the previous}, memory at +16. Every boundary tag must agree with its
// neighbour, so any write that runs over the end of a block is seen, wherever it came from.
#define DL_STATE 0x1ad1b48u
#define DL_SEG 0x1ad1d04u
typedef struct { uint32_t at, prev, chunks[2]; const char *why; } HeapFault;      // at: the first header that is wrong; prev: the block before it
static int heap_whole(const uint8_t *m, uint32_t memsz, uint32_t host_lo, uint32_t host_hi, HeapFault *f) {
#define W(a) (*(const uint32_t *)(m + (a)))
#define BAD(reason) return f->at = p, f->prev = prev, f->why = reason, 0
    *f = (HeapFault){0};
    uint32_t top = W(DL_STATE + 0x24) == 0x58585858u ? W(DL_STATE + 0x18) : 0, seg = DL_SEG, p = 0, prev = 0;
    for (int k = 0; seg && top && k < 4096; k++, seg = W(seg + 8)) {
        if (seg & 3 || seg > memsz - 16) { p = seg; BAD("dlmalloc: segment list"); }
        uint32_t b = W(seg), n = W(seg + 4), end = b + n;
        if (b & 7 || end < b || end > memsz) { p = seg; BAD("dlmalloc: segment"); }
        prev = 0;
        for (p = b, prev = 0; p + 8 <= end && p != top;) {
            uint32_t h = W(p + 4), sz = h & ~7u, next = p + sz;
            if (h == 7) break;                                 // fencepost
            if (sz < 16 || next < p || next + 8 > end) BAD("dlmalloc: size");
            uint32_t nh = W(next + 4);
            if (((h >> 1) & 1) != (nh & 1)) BAD("dlmalloc: the next block disagrees");
            if (!(h & 2) && W(next) != sz) BAD("dlmalloc: free size");
            prev = p; p = next; f->chunks[0]++;
        }
    }
    prev = 0;
    for (p = host_lo; p < host_hi;) {
        uint32_t h = W(p), sz = h & ~1u;
        if (sz < 32 || sz & 15 || sz > host_hi - p) BAD("HeapAlloc: size");
        if (prev && W(p + 4) != p - prev) BAD("HeapAlloc: size of the block before");
        prev = p; p += sz; f->chunks[1]++;
    }
    return 1;
#undef W
#undef BAD
}
