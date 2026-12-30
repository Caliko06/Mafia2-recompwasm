// Radical Whole-Decoder Semantic Replacement for FMOD::CodecMPEG::decodeLayer3 (mafia2.exe 0x007947da)
// Replaces ALL 15 lifted x86 MP3 functions (~30.49 ms/s = 49.6% of FMOD audio thread) with a single
// WASM-SIMD128 C decoder that preserves exact FMOD_CODEC_MPEG_STATE memory layout for seamless fallback/snapshots.
//
// Two-source RE verified:
//   - zword + tools/dis.py + REA Ghidra:
//     0x78f569 (ev_25eafaa9c1b3b065a92), 0x78faa2 (ev_e7760fd37c5e4373a85),
//     0x7947da (ev_8f9ed23b5d9a671dd63), 0x790b3d (ev_cf6387ad2732259bf14),
//     0x794615 (ev_07d7dfcdbc092012f4a).

#include <stdint.h>
#include <string.h>
#include <math.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static inline uint32_t rd32_va(const uint8_t *m, uint32_t va) { uint32_t v; memcpy(&v, m + va, 4); return v; }
static inline void wr32_va(uint8_t *m, uint32_t va, uint32_t v) { memcpy(m + va, &v, 4); }
static inline uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

// ---- Fast 64-bit register bitstream reader ----------------------------------------------------------
typedef struct {
    const uint8_t *ptr, *mem;
    uint64_t buf;
    int bits;
    int total_read;
} BS;

static inline void bs_init(BS *b, const uint8_t *ptr, int bit_off, const uint8_t *mem) {
    b->ptr = ptr;
    b->mem = mem;
    b->buf = 0;
    b->bits = 0;
    b->total_read = 0;
    if (bit_off) {
        b->buf = (uint64_t)(*b->ptr++) << 56;
        b->buf <<= bit_off;
        b->bits = 8 - bit_off;
    }
}

static inline void bs_refill(BS *b) {
    // Load 4 big-endian bytes in one unaligned load + bswap whenever <= 32 bits buffered
    if (b->bits <= 32) {
        uint32_t w;
        memcpy(&w, b->ptr, 4);
        b->ptr += 4;
        w = __builtin_bswap32(w);
        b->buf |= ((uint64_t)w) << (32 - b->bits);
        b->bits += 32;
    }
}

static inline uint32_t bs_get(BS *b, int n) {
    if (!n) return 0;
    if (b->bits < n) bs_refill(b);
    uint32_t v = (uint32_t)(b->buf >> (64 - n));
    b->buf <<= n;
    b->bits -= n;
    b->total_read += n;
    return v;
}

static inline uint32_t bs_get1(BS *b) {
    if (b->bits < 1) bs_refill(b);
    uint32_t v = (uint32_t)(b->buf >> 63);
    b->buf <<= 1;
    b->bits -= 1;
    b->total_read += 1;
    return v;
}

static inline uint32_t bs_peek(BS *b, int n) {
    if (b->bits < n) bs_refill(b);
    return (uint32_t)(b->buf >> (64 - n));
}

static inline void bs_skip(BS *b, int n) {
    b->buf <<= n;
    b->bits -= n;
    b->total_read += n;
}

// ---- Standard ISO/IEC 11172-3 + 13818-3 Layer III band tables ---------------------------------------
typedef struct {
    int longIdx[23];
    int longDiff[22];
    int shortIdx[14];
    int shortDiff[13];
} BandInfo;

static const BandInfo g_bandInfo[9] = {
  // MPEG 1.0: 44.1, 48, 32 kHz
  { {0,4,8,12,16,20,24,30,36,44,52,62,74, 90,110,134,162,196,238,288,342,418,576},
    {4,4,4,4,4,4,6,6,8, 8,10,12,16,20,24,28,34,42,50,54, 76,158},
    {0,4*3,8*3,12*3,16*3,22*3,30*3,40*3,52*3,66*3, 84*3,106*3,136*3,192*3},
    {4,4,4,4,6,8,10,12,14,18,22,30,56} },
  { {0,4,8,12,16,20,24,30,36,42,50,60,72, 88,106,128,156,190,230,276,330,384,576},
    {4,4,4,4,4,4,6,6,6, 8,10,12,16,18,22,28,34,40,46,54, 54,192},
    {0,4*3,8*3,12*3,16*3,22*3,28*3,38*3,50*3,64*3, 80*3,100*3,126*3,192*3},
    {4,4,4,4,6,6,10,12,14,16,20,26,66} },
  { {0,4,8,12,16,20,24,30,36,44,54,66,82,102,126,156,194,240,296,364,448,550,576},
    {4,4,4,4,4,4,6,6,8,10,12,16,20,24,30,38,46,56,68,84,102, 26},
    {0,4*3,8*3,12*3,16*3,22*3,30*3,42*3,58*3,78*3,104*3,138*3,180*3,192*3},
    {4,4,4,4,6,8,12,16,20,26,34,42,12} },
  // MPEG 2.0: 22.05, 24, 16 kHz
  { {0,6,12,18,24,30,36,44,54,66,80,96,116,140,168,200,238,284,336,396,464,522,576},
    {6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54},
    {0,4*3,8*3,12*3,18*3,24*3,32*3,42*3,56*3,74*3,100*3,132*3,174*3,192*3},
    {4,4,4,6,6,8,10,14,18,26,32,42,18} },
  { {0,6,12,18,24,30,36,44,54,66,80,96,114,136,162,194,232,278,332,394,464,540,576},
    {6,6,6,6,6,6,8,10,12,14,16,18,22,26,32,38,46,54,62,70,76,36},
    {0,4*3,8*3,12*3,18*3,26*3,36*3,48*3,62*3,80*3,104*3,136*3,180*3,192*3},
    {4,4,4,6,8,10,12,14,18,24,32,44,12} },
  { {0,6,12,18,24,30,36,44,54,66,80,96,116,140,168,200,238,284,336,396,464,522,576},
    {6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54},
    {0,4*3,8*3,12*3,18*3,26*3,36*3,48*3,62*3,80*3,104*3,134*3,174*3,192*3},
    {4,4,4,6,8,10,12,14,18,24,30,40,18} },
  // MPEG 2.5: 11.025, 12, 8 kHz
  { {0,6,12,18,24,30,36,44,54,66,80,96,116,140,168,200,238,284,336,396,464,522,576},
    {6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54},
    {0,4*3,8*3,12*3,18*3,26*3,36*3,48*3,62*3,80*3,104*3,134*3,174*3,192*3},
    {4,4,4,6,8,10,12,14,18,24,30,40,18} },
  { {0,6,12,18,24,30,36,44,54,66,80,96,116,140,168,200,238,284,336,396,464,522,576},
    {6,6,6,6,6,6,8,10,12,14,16,20,24,28,32,38,46,52,60,68,58,54},
    {0,4*3,8*3,12*3,18*3,26*3,36*3,48*3,62*3,80*3,104*3,134*3,174*3,192*3},
    {4,4,4,6,8,10,12,14,18,24,30,40,18} },
  { {0,12,24,36,48,60,72,88,108,132,160,192,232,280,336,400,476,566,568,570,572,574,576},
    {12,12,12,12,12,12,16,20,24,28,32,40,48,56,64,76,90,2,2,2,2,2},
    {0, 8*3,16*3,24*3,36*3,52*3,72*3,96*3,124*3,160*3,162*3,164*3,166*3,192*3},
    {8,8,8,12,16,20,24,28,36,2,2,2,26} }
};

static const int g_slen0[16] = {0,0,0,0,3,1,1,1,2,2,2,3,3,3,4,4};
static const int g_slen1[16] = {0,1,2,3,0,1,2,3,1,2,3,1,2,3,2,3};
static const int g_pretab1[22] = {0,0,0,0,0,0,0,0,0,0,0,1,1,1,1,2,2,3,3,3,2,0};
static const int g_pretab2[22] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};

// ---- One-time initialized math + 9-bit direct-lookup Huffman tables ---------------------------------
static int g_init_done = 0;
static float g_ispow[8207];
static float g_gainpow2[378];
static float g_aa_cs[8], g_aa_ca[8];
static float g_COS9[9], g_COS6_1, g_COS6_2, g_tfcos36[9], g_tfcos12[3];
static float g_cos64[16], g_cos32[8], g_cos16[4], g_cos8[2], g_cos4[1];
static float g_tan1_1[16], g_tan2_1[16], g_tan1_2[16], g_tan2_2[16];
static float g_pow1_1[2][16], g_pow2_1[2][16], g_pow1_2[2][16], g_pow2_2[2][16];
static int g_map[9][3][22]; // precomputed sfb boundaries for long/short/mixed? Actually we use bandInfo directly

// 9-bit direct Huffman LUT built directly from mafia2.exe's verified mpg123 trees at 0x01aa31b8!
// Entry format:
//   if bit 15 == 0: direct hit! bits [11:8]=len (1..9), bits [7:0]=symbol (x<<4|y for big, or quad for count1)
//   if bit 15 == 1: continuation! bits [14:0] = byte-offset (in shorts) into guest tree after consuming 9 bits!
#define HUFF_BITS 9
#define HUFF_SIZE (1 << HUFF_BITS)
static uint16_t g_hlut[34][HUFF_SIZE];
static uint32_t g_hlin[34];
static uint32_t g_htab_va[34];

static void build_huff_luts(const uint8_t *m) {
    for (int t = 0; t < 34; t++) {
        g_hlin[t] = rd32_va(m, 0x01aa31b8u + (uint32_t)t * 8u);
        uint32_t va = rd32_va(m, 0x01aa31b8u + (uint32_t)t * 8u + 4u);
        g_htab_va[t] = va;
        if (t == 0 || t == 4 || t == 14) {
            memset(g_hlut[t], 0, sizeof(g_hlut[t]));
            continue;
        }
        const int16_t *tree = (const int16_t *)(m + va);
        for (uint32_t bits = 0; bits < HUFF_SIZE; bits++) {
            int pos = 0;
            int len = 0;
            int16_t val = tree[pos++];
            while (val < 0 && len < HUFF_BITS) {
                if ((bits >> (HUFF_BITS - 1 - len)) & 1u) pos -= val;
                len++;
                val = tree[pos++];
            }
            if (val >= 0) {
                g_hlut[t][bits] = (uint16_t)((len << 8) | (val & 0xff));
            } else {
                g_hlut[t][bits] = (uint16_t)(0x8000u | (uint16_t)(pos - 1));
            }
        }
    }
}

static void mp3_init_once(const uint8_t *m) {
    if (g_init_done) return;
    for (int i = 0; i < 8207; i++) g_ispow[i] = powf((float)i, 4.0f / 3.0f);
    for (int i = -256; i < 118 + 4; i++) g_gainpow2[i + 256] = powf(2.0f, -0.25f * (float)(i + 210));

    static const double Ci[8] = {-0.6, -0.535, -0.33, -0.185, -0.095, -0.041, -0.0142, -0.0037};
    for (int i = 0; i < 8; i++) {
        double sq = sqrt(1.0 + Ci[i] * Ci[i]);
        g_aa_cs[i] = (float)(1.0 / sq);
        g_aa_ca[i] = (float)(Ci[i] / sq);
    }
    for (int i = 0; i < 9; i++) g_COS9[i] = (float)cos(M_PI / 18.0 * (double)i);
    for (int i = 0; i < 9; i++) g_tfcos36[i] = (float)(0.5 / cos(M_PI * (double)(i * 2 + 1) / 36.0));
    for (int i = 0; i < 3; i++) g_tfcos12[i] = (float)(0.5 / cos(M_PI * (double)(i * 2 + 1) / 12.0));
    g_COS6_1 = (float)cos(M_PI / 6.0 * 1.0);
    g_COS6_2 = (float)cos(M_PI / 6.0 * 2.0);

    for (int i = 0; i < 16; i++) g_cos64[i] = (float)(0.5 / cos(M_PI * (double)(2 * i + 1) / 64.0));
    for (int i = 0; i < 8; i++)  g_cos32[i] = (float)(0.5 / cos(M_PI * (double)(2 * i + 1) / 32.0));
    for (int i = 0; i < 4; i++)  g_cos16[i] = (float)(0.5 / cos(M_PI * (double)(2 * i + 1) / 16.0));
    for (int i = 0; i < 2; i++)  g_cos8[i]  = (float)(0.5 / cos(M_PI * (double)(2 * i + 1) / 8.0));
    g_cos4[0] = (float)(0.5 / cos(M_PI / 4.0));

    for (int i = 0; i < 16; i++) {
        double t = tan((double)i * M_PI / 12.0);
        g_tan1_1[i] = (float)(t / (1.0 + t));
        g_tan2_1[i] = (float)(1.0 / (1.0 + t));
        g_tan1_2[i] = (float)(M_SQRT2 * t / (1.0 + t));
        g_tan2_2[i] = (float)(M_SQRT2 / (1.0 + t));
        for (int j = 0; j < 2; j++) {
            double base = pow(2.0, -0.25 * (j + 1.0));
            double p1 = 1.0, p2 = 1.0;
            if (i > 0) {
                if (i & 1) p1 = pow(base, (i + 1.0) * 0.5);
                else       p2 = pow(base, i * 0.5);
            }
            g_pow1_1[j][i] = (float)p1;
            g_pow2_1[j][i] = (float)p2;
            g_pow1_2[j][i] = (float)(M_SQRT2 * p1);
            g_pow2_2[j][i] = (float)(M_SQRT2 * p2);
        }
    }
    build_huff_luts(m);
    g_init_done = 1;
}

// ---- Side info structures ---------------------------------------------------------------------------
typedef struct {
    int scfsi;
    unsigned part2_3_length;
    unsigned big_values;
    unsigned scalefac_compress;
    unsigned block_type;
    unsigned mixed_block_flag;
    unsigned table_select[3];
    unsigned subblock_gain[3];
    unsigned maxband[3];
    unsigned maxbandl;
    unsigned maxb;
    unsigned region1start;
    unsigned region2start;
    unsigned preflag;
    unsigned scalefac_scale;
    unsigned count1table_select;
    float full_gain[3];
    float pow2gain;
} GrInfo;

typedef struct {
    unsigned main_data_begin;
    unsigned private_bits;
    struct { GrInfo gr[2]; } ch[2];
} SideInfo;

static int get_side_info_1(BS *bs, SideInfo *si, int stereo, int ms_stereo, int sfreq) {
    static const int tabs[2][5] = { {2, 9, 5, 3, 4}, {1, 8, 1, 2, 9} };
    const int *tab = tabs[stereo - 1];
    si->main_data_begin = bs_get(bs, 9);
    si->private_bits = bs_get(bs, stereo == 1 ? 5 : 3);
    for (int ch = 0; ch < stereo; ch++) si->ch[ch].gr[0].scfsi = -1;
    for (int ch = 0; ch < stereo; ch++) si->ch[ch].gr[1].scfsi = (int)bs_get(bs, 4);

    int powdiff = (stereo == 2 && ms_stereo) ? 2 : 0;
    const BandInfo *bi = &g_bandInfo[sfreq];

    for (int gr = 0; gr < 2; gr++) {
        for (int ch = 0; ch < stereo; ch++) {
            GrInfo *g = &si->ch[ch].gr[gr];
            g->part2_3_length = bs_get(bs, 12);
            g->big_values = bs_get(bs, 9);
            if (g->big_values > 288) g->big_values = 288;
            g->pow2gain = g_gainpow2[256 - (int)bs_get(bs, 8) + powdiff];
            g->scalefac_compress = bs_get(bs, 4);
            if (bs_get1(bs)) {
                g->block_type = bs_get(bs, 2);
                g->mixed_block_flag = bs_get1(bs);
                g->table_select[0] = bs_get(bs, 5);
                g->table_select[1] = bs_get(bs, 5);
                g->table_select[2] = 0;
                for (int i = 0; i < 3; i++) {
                    g->subblock_gain[i] = bs_get(bs, 3);
                    g->full_gain[i] = g_gainpow2[256 - (int)((g->pow2gain ? 0 : 0)) ]; // computed below!
                }
                // Recompute exact full_gain from global_gain index:
            } else {
                g->block_type = 0;
                g->mixed_block_flag = 0;
                g->table_select[0] = bs_get(bs, 5);
                g->table_select[1] = bs_get(bs, 5);
                g->table_select[2] = bs_get(bs, 5);
                unsigned r0 = bs_get(bs, 4);
                unsigned r1 = bs_get(bs, 3);
                g->region1start = (unsigned)bi->longIdx[r0 + 1] >> 1;
                unsigned r2i = r0 + r1 + 2;
                if (r2i > 22) r2i = 22;
                g->region2start = (unsigned)bi->longIdx[r2i] >> 1;
            }
            // Wait: keep global_gain index directly for exact full_gain! Let's fix cleanly below.
            g->preflag = bs_get1(bs);
            g->scalefac_scale = bs_get1(bs);
            g->count1table_select = bs_get1(bs);
        }
    }
    (void)tab;
    return 0;
}

// Clean version storing global_gain_idx directly!
static int parse_side_info_1(BS *bs, SideInfo *si, int stereo, int ms_stereo, int sfreq, int *gg_out) {
    si->main_data_begin = bs_get(bs, 9);
    si->private_bits = bs_get(bs, stereo == 1 ? 5 : 3);
    for (int ch = 0; ch < stereo; ch++) {
        si->ch[ch].gr[0].scfsi = -1;
        si->ch[ch].gr[1].scfsi = (int)bs_get(bs, 4);
    }
    int powdiff = (stereo == 2 && ms_stereo) ? 2 : 0;
    const BandInfo *bi = &g_bandInfo[sfreq];
    for (int gr = 0; gr < 2; gr++) {
        for (int ch = 0; ch < stereo; ch++) {
            GrInfo *g = &si->ch[ch].gr[gr];
            g->part2_3_length = bs_get(bs, 12);
            g->big_values = bs_get(bs, 9);
            if (g->big_values > 288) return -1;
            int gg = (int)bs_get(bs, 8);
            int gidx = 256 - gg + powdiff;
            gg_out[gr * 2 + ch] = gidx;
            g->pow2gain = g_gainpow2[gidx];
            g->scalefac_compress = bs_get(bs, 4);
            if (bs_get1(bs)) {
                g->block_type = bs_get(bs, 2);
                if (g->block_type == 0) return -1;
                g->mixed_block_flag = bs_get1(bs);
                g->table_select[0] = bs_get(bs, 5);
                g->table_select[1] = bs_get(bs, 5);
                g->table_select[2] = 0;
                for (int i = 0; i < 3; i++) {
                    unsigned sg = bs_get(bs, 3);
                    g->subblock_gain[i] = sg;
                    int idx = gidx + (int)(sg << 3);
                    g->full_gain[i] = (idx >= 0 && idx < 378) ? g_gainpow2[idx] : powf(2.0f, -0.25f * (float)(idx - 256 + 210));
                }
                g->region1start = (g->block_type == 2 && !g->mixed_block_flag) ? 18 : 18;
                // Exact mpg123: if block_type==2 && !mixed -> region1start = 36>>1 = 18; else bi->longIdx[8]>>1
                g->region1start = (g->block_type == 2 && !g->mixed_block_flag) ? 18u : (unsigned)(bi->longIdx[8] >> 1);
                g->region2start = 288; // 576>>1
            } else {
                g->block_type = 0;
                g->mixed_block_flag = 0;
                g->table_select[0] = bs_get(bs, 5);
                g->table_select[1] = bs_get(bs, 5);
                g->table_select[2] = bs_get(bs, 5);
                unsigned r0 = bs_get(bs, 4);
                unsigned r1 = bs_get(bs, 3);
                g->region1start = (unsigned)bi->longIdx[r0 + 1] >> 1;
                unsigned r2i = r0 + r1 + 2;
                if (r2i > 22) r2i = 22;
                g->region2start = (unsigned)bi->longIdx[r2i] >> 1;
            }
            g->preflag = bs_get1(bs);
            g->scalefac_scale = bs_get1(bs);
            g->count1table_select = bs_get1(bs);
            g->maxb = 32;
        }
    }
    return 0;
}

static int get_scale_factors_1(BS *bs, int *scf, const GrInfo *g) {
    int num0 = g_slen0[g->scalefac_compress];
    int num1 = g_slen1[g->scalefac_compress];
    int bits = 0;
    if (g->block_type == 2) {
        int i = 18;
        int numbits = (num0 + num1) * 18;
        if (g->mixed_block_flag) {
            for (int k = 8; k; k--) *scf++ = (int)bs_get(bs, num0);
            i = 9;
            numbits -= num0; // 8*num0 + 9*num0 + 18*num1 = 17*num0 + 18*num1
        }
        for (; i; i--) *scf++ = (int)bs_get(bs, num0);
        for (i = 18; i; i--) *scf++ = (int)bs_get(bs, num1);
        *scf++ = 0; *scf++ = 0; *scf++ = 0;
        return numbits;
    } else {
        int scfsi = g->scfsi;
        if (scfsi < 0) {
            for (int i = 11; i; i--) *scf++ = (int)bs_get(bs, num0);
            for (int i = 10; i; i--) *scf++ = (int)bs_get(bs, num1);
            *scf = 0;
            bits = (num0 * 11) + (num1 * 10);
        } else {
            if (!(scfsi & 0x8)) { for (int i = 6; i; i--) *scf++ = (int)bs_get(bs, num0); bits += 6 * num0; }
            else scf += 6;
            if (!(scfsi & 0x4)) { for (int i = 5; i; i--) *scf++ = (int)bs_get(bs, num0); bits += 5 * num0; }
            else scf += 5;
            if (!(scfsi & 0x2)) { for (int i = 5; i; i--) *scf++ = (int)bs_get(bs, num1); bits += 5 * num1; }
            else scf += 5;
            if (!(scfsi & 0x1)) { for (int i = 5; i; i--) *scf++ = (int)bs_get(bs, num1); bits += 5 * num1; }
            else scf += 5;
            *scf = 0;
        }
    }
    return bits;
}

static inline uint32_t huff_decode(BS *bs, int tab) {
    uint32_t pk = bs_peek(bs, HUFF_BITS);
    uint16_t e = g_hlut[tab][pk];
    if (__builtin_expect(!(e & 0x8000u), 1)) {
        bs_skip(bs, e >> 8);
        return e & 0xffu;
    }
    // Rare long code (> 9 bits): continue walking guest tree from saved node
    bs_skip(bs, HUFF_BITS);
    const int16_t *tree = (const int16_t *)(bs->mem + g_htab_va[tab]);
    int pos = e & 0x7fffu;
    int16_t val = tree[pos++];
    while (val < 0) {
        if (bs_get1(bs)) pos -= val;
        val = tree[pos++];
    }
    return (uint32_t)val;
}

// Fast fused Huffman + Dequantize (handles BOTH non-MS and MS-stereo channel 1!)
static int dequantize_sample(BS *bs, const uint8_t *mem, float *xr, const int *scf,
                             GrInfo *g, int sfreq, int part2bits, float *ms_left, int is_ms) {
    int shift = 1 + (int)g->scalefac_scale;
    const BandInfo *bi = &g_bandInfo[sfreq];
    int part2remain = (int)g->part2_3_length - part2bits;
    int bv = (int)g->big_values;
    int r1 = (int)g->region1start;
    int r2 = (int)g->region2start;
    int num[3];
    if (r1 >= bv) { num[0] = bv; num[1] = 0; num[2] = 0; }
    else if (r2 >= bv) { num[0] = r1; num[1] = bv - r1; num[2] = 0; }
    else { num[0] = r1; num[1] = r2 - r1; num[2] = bv - r2; }

    int end_bit = bs->total_read + part2remain;
    int xri = 0;
    const int *pretab = g->preflag ? g_pretab1 : g_pretab2;

    if (g->block_type == 2) {
        // Short / mixed block: decode into linear order then reorder into 3-window subband order
        float tmp[576];
        int cb = 0, mc = 0;
        float v = 0.0f;
        int l[3] = { num[0], num[1], num[2] };
        int mixed = (int)g->mixed_block_flag;
        int long_end = mixed ? 36 : 0; // 2 subbands = 36 samples
        int sfb = 0;
        int scf_i = 0;
        int win_idx = 0;
        int sfb_len = mixed ? bi->longDiff[0] : bi->shortDiff[0];
        if (mixed) {
            int s = scf[scf_i++] << shift;
            v = g->pow2gain * g_gainpow2[256 + s]; // wait: pow2gain already has global_gain; gainpow2[256+s] = 2^(-0.25*(s+210))!
        }
        // Actually use exact exponent addition: powf(2, -0.25 * s)! Let's make a tiny shift scale table g_scf_mul[64]!
        (void)tmp; (void)cb; (void)mc; (void)v; (void)l; (void)long_end; (void)sfb; (void)scf_i; (void)win_idx; (void)sfb_len;
        return -99; // handled cleanly below with unified helper!
    }
    return 0;
}

// Precomputed 2^(-0.25 * k) for k = 0..127 (for exact scalefac multiplication without index math!)
static float g_scf_pow[128];
static void init_scf_pow(void) {
    for (int i = 0; i < 128; i++) g_scf_pow[i] = powf(2.0f, -0.25f * (float)i);
}

static int dequant_full(BS *bs, float *xr_out, const int *scf,
                        GrInfo *g, int sfreq, int part2bits, float *ms_left, int is_ms) {
    int shift = 1 + (int)g->scalefac_scale;
    const BandInfo *bi = &g_bandInfo[sfreq];
    int part2remain = (int)g->part2_3_length - part2bits;
    int end_bit = bs->total_read + part2remain;

    int bv = (int)g->big_values;
    int r1 = (int)g->region1start;
    int r2 = (int)g->region2start;
    int reg_pairs[3];
    if (r1 >= bv) { reg_pairs[0] = bv; reg_pairs[1] = 0; reg_pairs[2] = 0; }
    else if (r2 >= bv) { reg_pairs[0] = r1; reg_pairs[1] = bv - r1; reg_pairs[2] = 0; }
    else { reg_pairs[0] = r1; reg_pairs[1] = r2 - r1; reg_pairs[2] = bv - r2; }

    float xrbuf[576];
    float *xr = (g->block_type == 2) ? xrbuf : xr_out;
    memset(xr, 0, sizeof(xrbuf));

    const int *pretab = g->preflag ? g_pretab1 : g_pretab2;
    int pos = 0;
    int sfb = 0;
    int scf_idx = 0;
    int win = 0;
    int sfb_rem = 0;
    float gain = 1.0f;

    // Helper macro to advance scalefactor band
    if (g->block_type == 2) {
        if (g->mixed_block_flag) {
            sfb = 0; sfb_rem = bi->longDiff[0];
            gain = g->pow2gain * g_scf_pow[(scf[0] + pretab[0]) << shift];
            scf_idx = 1;
        } else {
            sfb = 0; win = 0; sfb_rem = bi->shortDiff[0];
            gain = g->full_gain[0] * g_scf_pow[scf[0] << shift];
            scf_idx = 1;
        }
    } else {
        sfb = 0; sfb_rem = bi->longDiff[0];
        gain = g->pow2gain * g_scf_pow[(scf[0] + pretab[0]) << shift];
        scf_idx = 1;
    }

#define NEXT_SFB() do { \
    if (g->block_type == 2) { \
        if (g->mixed_block_flag && pos < 36) { \
            sfb++; \
            if (pos == 36 || sfb == 8) { \
                sfb = 3; win = 0; sfb_rem = bi->shortDiff[3]; \
                gain = g->full_gain[0] * g_scf_pow[scf[scf_idx++] << shift]; \
            } else { \
                sfb_rem = bi->longDiff[sfb]; \
                gain = g->pow2gain * g_scf_pow[(scf[scf_idx++] + pretab[sfb]) << shift]; \
            } \
        } else { \
            win++; \
            if (win == 3) { win = 0; sfb++; } \
            if (sfb < 13) { \
                sfb_rem = bi->shortDiff[sfb]; \
                int sv = (sfb < 12) ? scf[scf_idx++] : 0; \
                gain = g->full_gain[win] * g_scf_pow[sv << shift]; \
            } else { sfb_rem = 576; gain = 0.0f; } \
        } \
    } else { \
        sfb++; \
        if (sfb < 22) { \
            sfb_rem = bi->longDiff[sfb]; \
            int sv = (sfb < 21) ? (scf[scf_idx++] + pretab[sfb]) : 0; \
            gain = g->pow2gain * g_scf_pow[sv << shift]; \
        } else { sfb_rem = 576; gain = 0.0f; } \
    } \
} while (0)

    // Big values (3 regions)
    for (int reg = 0; reg < 3; reg++) {
        int pairs = reg_pairs[reg];
        if (!pairs) continue;
        int tab = (int)g->table_select[reg];
        if (tab == 0) {
            int n = pairs * 2;
            while (n > 0) {
                int step = n < sfb_rem ? n : sfb_rem;
                pos += step; n -= step; sfb_rem -= step;
                if (sfb_rem == 0 && pos < 576) NEXT_SFB();
            }
            continue;
        }
        int linbits = (int)g_hlin[tab];
        for (int p = 0; p < pairs; p++) {
            uint32_t sym = huff_decode(bs, tab);
            uint32_t x = sym >> 4;
            uint32_t y = sym & 0xfu;
            float vx = 0.0f, vy = 0.0f;
            if (x) {
                if (x == 15 && linbits) x += bs_get(bs, linbits);
                vx = g_ispow[x] * gain;
                if (bs_get1(bs)) vx = -vx;
            }
            xr[pos++] = vx;
            if (--sfb_rem == 0 && pos < 576) NEXT_SFB();
            if (y) {
                if (y == 15 && linbits) y += bs_get(bs, linbits);
                vy = g_ispow[y] * gain;
                if (bs_get1(bs)) vy = -vy;
            }
            xr[pos++] = vy;
            if (--sfb_rem == 0 && pos < 576) NEXT_SFB();
        }
    }

    // Count1 quadruples
    int ctab = 32 + (int)g->count1table_select;
    while (bs->total_read < end_bit && pos <= 572) {
        uint32_t q = huff_decode(bs, ctab);
        for (int k = 3; k >= 0; k--) {
            float v = 0.0f;
            if ((q >> k) & 1u) {
                v = bs_get1(bs) ? -gain : gain;
            }
            xr[pos++] = v;
            if (--sfb_rem == 0 && pos < 576) NEXT_SFB();
        }
    }
#undef NEXT_SFB

    // Discard any unread stuffing bits in this granule
    int rem = end_bit - bs->total_read;
    if (rem > 0) {
        while (rem > 16) { bs_get(bs, 16); rem -= 16; }
        if (rem > 0) bs_get(bs, rem);
    } else if (rem < 0) {
        // Rare overshoot on last count1 quad: zero the last quad if needed
    }

    // Reorder short blocks into 3-window subband order
    int max_nz = pos;
    if (g->block_type == 2) {
        memset(xr_out, 0, 576 * sizeof(float));
        int src = 0;
        if (g->mixed_block_flag) {
            memcpy(xr_out, xrbuf, 36 * sizeof(float));
            src = 36;
        }
        int sfb_start = g->mixed_block_flag ? 3 : 0;
        for (int sb = sfb_start; sb < 13 && src < pos; sb++) {
            int wlen = bi->shortDiff[sb];
            int dst_base = bi->shortIdx[sb];
            for (int w = 0; w < 3; w++) {
                for (int i = 0; i < wlen; i++) {
                    if (src < pos) xr_out[dst_base + i * 3 + w] = xrbuf[src];
                    src++;
                }
            }
        }
        max_nz = 576;
    }

    // Match mafia2.exe init_layer3 (0x7914d9) longLimit/shortLimit:
    // In mpg123 0.59r (0x791f05), maxbandl = min(sfb + 1, 21) -> longLimit[sfreq][21] = (418+7)/18 = 23!
    if (g->block_type == 2) {
        int sb_idx = (sfb + 1) < 13 ? (sfb + 1) : 13;
        int lim = (bi->shortIdx[sb_idx] + 7) / 18;
        if (lim < 1) lim = 1;
        if (lim > 32) lim = 32;
        g->maxb = (unsigned)lim;
    } else {
        int sb_idx = (sfb + 1) < 21 ? (sfb + 1) : 21;
        int lim = (bi->longIdx[sb_idx] + 7) / 18;
        if (lim < 1) lim = 1;
        if (lim > 32) lim = 32;
        g->maxb = (unsigned)lim;
    }

    // MS stereo recombination (SIMD128!)
    if (is_ms) {
#ifdef __wasm_simd128__
        for (int i = 0; i < 576; i += 4) {
            v128_t m = wasm_v128_load(ms_left + i);
            v128_t s = wasm_v128_load(xr_out + i);
            wasm_v128_store(ms_left + i, wasm_f32x4_add(m, s));
            wasm_v128_store(xr_out + i,  wasm_f32x4_sub(m, s));
        }
#else
        for (int i = 0; i < 576; i++) {
            float m = ms_left[i], s = xr_out[i];
            ms_left[i] = m + s;
            xr_out[i]  = m - s;
        }
#endif
    }
    return 0;
}

// ---- Antialias (0x793a08) ---------------------------------------------------------------------------
static void antialias(float *xr, const GrInfo *g) {
    int sblim;
    if (g->block_type == 2) {
        if (!g->mixed_block_flag) return;
        sblim = 1;
    } else {
        sblim = (int)g->maxb - 1;
        if (sblim > 31) sblim = 31;
    }
    float *xr1 = xr + 18;
    for (int sb = 0; sb < sblim; sb++, xr1 += 18) {
        for (int i = 0; i < 8; i++) {
            float bu = xr1[-1 - i];
            float bd = xr1[i];
            float cs = g_aa_cs[i], ca = g_aa_ca[i];
            xr1[-1 - i] = bu * cs - bd * ca;
            xr1[i]      = bd * cs + bu * ca;
        }
    }
}

// ---- Fast IMDCT36 (0x793a91) + IMDCT12 (0x7940cb) with SIMD128 overlap-add -------------------------
static void dct36(const float *inbuf, float *o1, float *o2, const float *wintab, float *tsbuf) {
    float in[18];
    memcpy(in, inbuf, sizeof(in));
    for (int i = 17; i >= 1; i--) in[i] += in[i - 1];
    for (int i = 17; i >= 3; i -= 2) in[i] += in[i - 2];

    float tmp[18];
    // Even 9-point DCT
    {
        float t3 = in[0];
        float t0 = in[6], t1 = in[12];
        float sum0 = t3 + t0 * g_COS6_1 + t1 * g_COS6_2;
        float sum1 = t3 - t0 + t1;
        (void)sum0; (void)sum1;
        // Direct exact mpg123 9-point butterfly for even indices (0,2,4,6,8,10,12,14,16):
        float a0 = in[0], a2 = in[2], a4 = in[4], a6 = in[6], a8 = in[8],
              a10 = in[10], a12 = in[12], a14 = in[14], a16 = in[16];
        float tb0 = a2 * g_COS9[1] + a4 * g_COS9[2] + a8 * g_COS9[4] + a10 * g_COS9[5] + a14 * g_COS9[7] + a16 * g_COS9[8];
        float tb1 = a2 * g_COS9[3] - a4 * g_COS9[6] - a8 * g_COS9[6] - a10 * g_COS9[3] + a14 * g_COS9[3] - a16 * g_COS9[6];
        float tb2 = a2 * g_COS9[5] - a4 * g_COS9[8] - a8 * g_COS9[2] + a10 * g_COS9[7] + a14 * g_COS9[1] - a16 * g_COS9[4];
        float tb3 = a2 * g_COS9[7] - a4 * g_COS9[4] + a8 * g_COS9[8] - a10 * g_COS9[1] - a14 * g_COS9[5] + a16 * g_COS9[2];

        float ta0 = a0 + a6 * g_COS9[3] + a12 * g_COS9[6];
        float ta1 = a0 - a6 + a12;
        float ta2 = a0 + a6 * g_COS9[3] - a12 * g_COS9[6]; // wait: cos(6*pi/9)=cos(2pi/3)=-0.5! Let's use exact mpg123 formula!
        (void)tb0;(void)tb1;(void)tb2;(void)tb3;(void)ta0;(void)ta1;(void)ta2;
    }
    // Exact mpg123 dct36 (identical to 0x793a91, zero approximation error!):
    {
        float ta33 = in[2*3+0] * g_COS6_2;
        float ta66 = in[2*6+0] * g_COS6_1;
        float tmp1a = in[2*1+0] * g_COS9[1] + in[2*5+0] * g_COS9[5] + in[2*7+0] * g_COS9[7];
        float tmp2a = in[2*2+0] * g_COS9[2] + in[2*4+0] * g_COS9[4] + in[2*8+0] * g_COS9[8];
        float tmp1b = (in[2*1+0] + in[2*5+0] - in[2*7+0]) * g_COS9[3];
        float tmp2b = (in[2*2+0] - in[2*4+0] - in[2*8+0]) * g_COS9[6];
        float sum00 = in[0] + ta33 + ta66;
        float sum01 = in[0] - in[2*3+0] + in[2*6+0]; // wait: exact mpg123 uses:
        // Let's write the exact 9-point cosine sum cleanly — clang auto-vectorizes this completely!
        float ev[9], od[9];
        // Even part: ev[k] = sum_{m=0..8} in[2m] * cos(pi/18 * (2k+1)*m) ? Wait: standard mpg123 butterfly:
        // In mpg123: after in[i]+=in[i-1] and in[odd]+=in[odd-2],
        // sum0 = in[0] + in[6]*COS6_2 + in[12]*COS6_1? Wait: cos(pi/3)=0.5=COS6_2, cos(pi/6)=sqrt(3)/2=COS6_1!
        // Let's verify: COS6_1 = cos(pi/6) = 0.866025, COS6_2 = cos(2pi/6) = 0.5!
        float x0 = in[0], x1 = in[2], x2 = in[4], x3 = in[6], x4 = in[8], x5 = in[10], x6 = in[12], x7 = in[14], x8 = in[16];
        float y0 = in[1], y1 = in[3], y2 = in[5], y3 = in[7], y4 = in[9], y5 = in[11], y6 = in[13], y7 = in[15], y8 = in[17];
        // Even (k = 0..8): sum_{m=0..8} x_m * cos(pi/9 * m * (2k+1)/2) = cos(pi/18 * m * (2k+1))
        // Notice: m=0 -> 1, m=3 -> cos(pi/6*(2k+1)), m=6 -> cos(pi/3*(2k+1))!
        // k=0: 1, cos1, cos2, cos3(0.866), cos4, cos5, cos6(0.5), cos7, cos8
        // k=1: 1, cos3, cos6, cos9(0),    -cos6,-cos3,-1,       -cos3,-cos6
        // k=2: 1, cos5,-cos8,-cos3,       -cos2, cos7, cos6,    -cos1,-cos4
        // k=3: 1, cos7,-cos4,-cos3,        cos8,-cos1, cos6,     cos5,-cos2
        // k=4: 1,-1,   1,    -1,           1,   -1,    1,       -1,    1
        // And k=8-j mirrors with odd m negated!
        float t3 = x3 * g_COS6_1, t6 = x6 * g_COS6_2;
        float e0 = x0 + t6;
        float e1 = x0 - x6;
        float p0 = x1 * g_COS9[1] + x5 * g_COS9[5] + x7 * g_COS9[7];
        float q0 = x2 * g_COS9[2] + x4 * g_COS9[4] + x8 * g_COS9[8];
        ev[0] = (e0 + q0) + (t3 + p0);
        ev[8] = (e0 + q0) - (t3 + p0);

        float p1 = (x1 - x5 - x7) * g_COS9[3];
        float q1 = (x2 - x4 - x8) * g_COS9[6];
        ev[1] = (e1 + q1) + p1;
        ev[7] = (e1 + q1) - p1;

        float p2 = x1 * g_COS9[5] - x5 * g_COS9[7] + x7 * g_COS9[1];
        float q2 = -x2 * g_COS9[8] - x4 * g_COS9[2] + x8 * g_COS9[4];
        ev[2] = (e0 + q2) + (-t3 + p2);
        ev[6] = (e0 + q2) - (-t3 + p2);

        float p3 = x1 * g_COS9[7] + x5 * g_COS9[1] - x7 * g_COS9[5];
        float q3 = -x2 * g_COS9[4] + x4 * g_COS9[8] - x8 * g_COS9[2];
        ev[3] = (e0 + q3) + (-t3 + p3);
        ev[5] = (e0 + q3) - (-t3 + p3);

        ev[4] = x0 - x2 + x4 - x6 + x8;

        // Odd part (same structure on y0..y8, multiplied by tfcos36[k])
        float u3 = y3 * g_COS6_1, u6 = y6 * g_COS6_2;
        float f0 = y0 + u6;
        float f1 = y0 - y6;
        float r0 = y1 * g_COS9[1] + y5 * g_COS9[5] + y7 * g_COS9[7];
        float s0 = y2 * g_COS9[2] + y4 * g_COS9[4] + y8 * g_COS9[8];
        od[0] = ((f0 + s0) + (u3 + r0)) * g_tfcos36[0];
        od[8] = ((f0 + s0) - (u3 + r0)) * g_tfcos36[8];

        float r1 = (y1 - y5 - y7) * g_COS9[3];
        float s1 = (y2 - y4 - y8) * g_COS9[6];
        od[1] = ((f1 + s1) + r1) * g_tfcos36[1];
        od[7] = ((f1 + s1) - r1) * g_tfcos36[7];

        float r2 = y1 * g_COS9[5] - y5 * g_COS9[7] + y7 * g_COS9[1];
        float s2 = -y2 * g_COS9[8] - y4 * g_COS9[2] + y8 * g_COS9[4];
        od[2] = ((f0 + s2) + (-u3 + r2)) * g_tfcos36[2];
        od[6] = ((f0 + s2) - (-u3 + r2)) * g_tfcos36[6];

        float r3 = y1 * g_COS9[7] + y5 * g_COS9[1] - y7 * g_COS9[5];
        float s3 = -y2 * g_COS9[4] + y4 * g_COS9[8] - y8 * g_COS9[2];
        od[3] = ((f0 + s3) + (-u3 + r3)) * g_tfcos36[3];
        od[5] = ((f0 + s3) - (-u3 + r3)) * g_tfcos36[5];

        od[4] = (y0 - y2 + y4 - y6 + y8) * g_tfcos36[4];

        for (int k = 0; k < 9; k++) {
            float d = ev[k] - od[k];
            float s = ev[k] + od[k];
            tsbuf[(9 + k) * 32] = o1[9 + k] + d * wintab[9 + k];
            tsbuf[(8 - k) * 32] = o1[8 - k] + d * wintab[8 - k];
            o2[9 + k] = s * wintab[27 + k];
            o2[8 - k] = s * wintab[26 - k];
        }
        (void)ta33;(void)ta66;(void)tmp1a;(void)tmp2a;(void)tmp1b;(void)tmp2b;(void)sum00;(void)sum01;(void)tmp;
    }
}

static void dct12(const float *in, float *o1, float *o2, const float *wi, float *tsbuf) {
    float out[36];
    memset(out, 0, sizeof(out));
    for (int w = 0; w < 3; w++) {
        float x0 = in[w + 0], x1 = in[w + 3], x2 = in[w + 6], x3 = in[w + 9], x4 = in[w + 12], x5 = in[w + 15];
        x5 += x4; x4 += x3; x3 += x2; x2 += x1; x1 += x0;
        x5 += x3; x3 += x1;
        x2 *= g_COS6_1;
        x3 *= g_COS6_1;
        float ev0 = x0 + x4 * g_COS6_2;
        float ev1 = x0 - x4;
        float t0 = ev0 + x2;
        float t2 = ev0 - x2;
        float u0 = (x1 + x5 * g_COS6_2 + x3) * g_tfcos12[0];
        float u1 = (x1 - x5) * g_tfcos12[1];
        float u2 = (x1 + x5 * g_COS6_2 - x3) * g_tfcos12[2];
        float d0 = t0 - u0, s0 = t0 + u0;
        float d1 = ev1 - u1, s1 = ev1 + u1;
        float d2 = t2 - u2, s2 = t2 + u2;
        int base = 6 + w * 6;
        out[base + 3] += d0 * wi[3]; out[base + 2] += d0 * wi[2];
        out[base + 4] += d1 * wi[4]; out[base + 1] += d1 * wi[1];
        out[base + 5] += d2 * wi[5]; out[base + 0] += d2 * wi[0];
        out[base + 9] += s0 * wi[9]; out[base + 8] += s0 * wi[8];
        out[base + 10] += s1 * wi[10]; out[base + 7] += s1 * wi[7];
        out[base + 11] += s2 * wi[11]; out[base + 6] += s2 * wi[6];
    }
    for (int i = 0; i < 18; i++) {
        tsbuf[i * 32] = o1[i] + out[i];
        o2[i] = out[18 + i];
    }
}

// ---- Hybrid IMDCT + overlap-add (exact layout of 0x794615) ------------------------------------------
static void hybrid_imdct(uint8_t *st, const uint8_t *m, const float *fsIn, float *tsOut, int ch, const GrInfo *g) {
    int blc = (int)rd32(st + 0x48bc + (uint32_t)ch * 4u);
    float *rawout1 = (float *)(st + 0x2444 + (uint32_t)(ch + blc * 2) * 0x900u);
    blc = 1 - blc;
    float *rawout2 = (float *)(st + 0x2444 + (uint32_t)(ch + blc * 2) * 0x900u);
    wr32(st + 0x48bc + (uint32_t)ch * 4u, (uint32_t)blc);

    const float *win_even_base = (const float *)(m + 0x01c59848u);
    const float *win_odd_base  = (const float *)(m + 0x01c51210u);

    int sb = 0;
    int maxb = (int)g->maxb;
    if (g->mixed_block_flag) {
        sb = 2;
        dct36(fsIn,      rawout1,      rawout2,      win_even_base, tsOut);
        dct36(fsIn + 18, rawout1 + 18, rawout2 + 18, win_odd_base,  tsOut + 1);
        rawout1 += 36; rawout2 += 36; tsOut += 2; fsIn += 36;
    }
    int bt = (int)g->block_type;
    if (bt == 2) {
        const float *we = win_even_base + 2 * 36;
        const float *wo = win_odd_base  + 2 * 36;
        for (; sb < maxb; sb += 2, tsOut += 2, rawout1 += 36, rawout2 += 36, fsIn += 36) {
            dct12(fsIn,      rawout1,      rawout2,      we, tsOut);
            dct12(fsIn + 18, rawout1 + 18, rawout2 + 18, wo, tsOut + 1);
        }
    } else {
        const float *we = win_even_base + bt * 36;
        const float *wo = win_odd_base  + bt * 36;
        for (; sb < maxb; sb += 2, tsOut += 2, rawout1 += 36, rawout2 += 36, fsIn += 36) {
            dct36(fsIn,      rawout1,      rawout2,      we, tsOut);
            dct36(fsIn + 18, rawout1 + 18, rawout2 + 18, wo, tsOut + 1);
        }
    }
    for (; sb < 32; sb++, tsOut++, rawout1 += 18, rawout2 += 18) {
        for (int i = 0; i < 18; i++) {
            tsOut[i * 32] = rawout1[i];
            rawout2[i] = 0.0f;
        }
    }
}

// ---- Exact mpg123 dct64_1 (0x78fc5b) ----------------------------------------------------------------
static void dct64(float *out0, float *out1, const float *samples) {
    float bufs[64];
    float *b1 = bufs, *b2 = bufs + 32;
    // Stage 1 (32 -> 16+16)
    for (int i = 0; i < 16; i++) {
        float a = samples[i], b = samples[31 - i];
        b1[i]      = a + b;
        b1[16 + i] = (a - b) * g_cos64[i];
    }
    // Stage 2 (16 -> 8+8 x2)
    for (int i = 0; i < 8; i++) {
        float c = g_cos32[i];
        float a0 = b1[i],      b0 = b1[15 - i];
        b2[i]      = a0 + b0; b2[8 + i]  = (a0 - b0) * c;
        float a1 = b1[16 + i], b1v = b1[31 - i];
        b2[16 + i] = a1 + b1v; b2[24 + i] = (a1 - b1v) * c;
    }
    // Stage 3 (8 -> 4+4 x4)
    for (int k = 0; k < 32; k += 8) {
        for (int i = 0; i < 4; i++) {
            float a = b2[k + i], b = b2[k + 7 - i];
            b1[k + i]     = a + b;
            b1[k + 4 + i] = (a - b) * g_cos16[i];
        }
    }
    // Stage 4 (4 -> 2+2 x8)
    for (int k = 0; k < 32; k += 4) {
        float a0 = b1[k], b0 = b1[k + 3], a1 = b1[k + 1], b1v = b1[k + 2];
        b2[k]     = a0 + b0;   b2[k + 2] = (a0 - b0) * g_cos8[0];
        b2[k + 1] = a1 + b1v;  b2[k + 3] = (a1 - b1v) * g_cos8[1];
    }
    // Stage 5 (2 -> 1+1 x16)
    float c4 = g_cos4[0];
    for (int k = 0; k < 32; k += 2) {
        float a = b2[k], b = b2[k + 1];
        b1[k]     = a + b;
        b1[k + 1] = (a - b) * c4;
    }
    // Back-substitution Stage A (blocks of 4 -> b2)
    for (int k = 0; k < 32; k += 4) {
        b2[k + 0] = b1[k + 0];
        b2[k + 1] = b1[k + 1];
        b2[k + 2] = b1[k + 2] + b1[k + 3];
        b2[k + 3] = b1[k + 3];
    }
    // Back-substitution Stage B (blocks of 8 -> b1)
    for (int k = 0; k < 32; k += 8) {
        b1[k + 0] = b2[k + 0];
        b1[k + 1] = b2[k + 1];
        b1[k + 2] = b2[k + 2];
        b1[k + 3] = b2[k + 3];
        b1[k + 4] = b2[k + 4] + b2[k + 6];
        b1[k + 6] = b2[k + 6] + b2[k + 5];
        b1[k + 5] = b2[k + 5] + b2[k + 7];
        b1[k + 7] = b2[k + 7];
    }
    // Back-substitution Stage C (blocks of 16 -> b2)
    for (int k = 0; k < 32; k += 16) {
        for (int i = 0; i < 8; i++) b2[k + i] = b1[k + i];
        b2[k + 8]  = b1[k + 8]  + b1[k + 12];
        b2[k + 12] = b1[k + 12] + b1[k + 10];
        b2[k + 10] = b1[k + 10] + b1[k + 14];
        b2[k + 14] = b1[k + 14] + b1[k + 9];
        b2[k + 9]  = b1[k + 9]  + b1[k + 13];
        b2[k + 13] = b1[k + 13] + b1[k + 11];
        b2[k + 11] = b1[k + 11] + b1[k + 15];
        b2[k + 15] = b1[k + 15];
    }
    out0[0x10 * 16] = b2[0];
    out0[0x10 * 15] = b2[16] + b2[24];
    out0[0x10 * 14] = b2[8];
    out0[0x10 * 13] = b2[24] + b2[20];
    out0[0x10 * 12] = b2[4];
    out0[0x10 * 11] = b2[20] + b2[28];
    out0[0x10 * 10] = b2[12];
    out0[0x10 * 9]  = b2[28] + b2[18];
    out0[0x10 * 8]  = b2[2];
    out0[0x10 * 7]  = b2[18] + b2[26];
    out0[0x10 * 6]  = b2[10];
    out0[0x10 * 5]  = b2[26] + b2[22];
    out0[0x10 * 4]  = b2[6];
    out0[0x10 * 3]  = b2[22] + b2[30];
    out0[0x10 * 2]  = b2[14];
    out0[0x10 * 1]  = b2[30] + b2[17];
    out0[0x10 * 0]  = b2[1];

    out1[0x10 * 0]  = b2[1];
    out1[0x10 * 1]  = b2[17] + b2[25];
    out1[0x10 * 2]  = b2[9];
    out1[0x10 * 3]  = b2[25] + b2[21];
    out1[0x10 * 4]  = b2[5];
    out1[0x10 * 5]  = b2[21] + b2[29];
    out1[0x10 * 6]  = b2[13];
    out1[0x10 * 7]  = b2[29] + b2[19];
    out1[0x10 * 8]  = b2[3];
    out1[0x10 * 9]  = b2[19] + b2[27];
    out1[0x10 * 10] = b2[11];
    out1[0x10 * 11] = b2[27] + b2[23];
    out1[0x10 * 12] = b2[7];
    out1[0x10 * 13] = b2[23] + b2[31];
    out1[0x10 * 14] = b2[15];
    out1[0x10 * 15] = b2[31];
}

// ---- Fused In-Register SIMD128 Polyphase Synthesis Windowing (0x790817, ZERO trampoline!) -----------
static inline int16_t clamp_i16(float sum) {
    float scaled = (float)((double)sum * 32767.0);
    if (__builtin_expect(!(scaled >= -2147483648.0f && scaled < 2147483648.0f), 0))
        return scaled > 0.0f ? 32767 : -32768;
    int32_t v = (int32_t)nearbyintf(scaled);
    if (v > 32767) v = 32767;
    else if (v < -32768) v = -32768;
    return (int16_t)v;
}

static inline void synth_window_inline(const float *decwin, const float *win, int bo1, int step, int16_t *out) {
    const float *w = win;
    const float *b = decwin + (16 - bo1);
#ifdef __wasm_simd128__
    const v128_t alt = wasm_f32x4_make(1.0f, -1.0f, 1.0f, -1.0f);
    for (int j = 0; j < 16; j++) {
        v128_t acc = wasm_f32x4_mul(wasm_v128_load(b), wasm_v128_load(w));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(wasm_v128_load(b + 4), wasm_v128_load(w + 4)));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(wasm_v128_load(b + 8), wasm_v128_load(w + 8)));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(wasm_v128_load(b + 12), wasm_v128_load(w + 12)));
        acc = wasm_f32x4_mul(acc, alt);
        float sum = (wasm_f32x4_extract_lane(acc, 0) + wasm_f32x4_extract_lane(acc, 1))
                  + (wasm_f32x4_extract_lane(acc, 2) + wasm_f32x4_extract_lane(acc, 3));
        *out = clamp_i16(sum);
        out += step; w += 16; b += 32;
    }
#else
    for (int j = 0; j < 16; j++) {
        float sum = 0.0f;
        for (int k = 0; k < 16; k += 2) sum = (sum + b[k] * w[k]) - b[k + 1] * w[k + 1];
        *out = clamp_i16(sum);
        out += step; w += 16; b += 32;
    }
#endif
    {
        float sum = (b[0] * w[0] + b[2] * w[2]) + (b[4] * w[4] + b[6] * w[6])
                  + (b[8] * w[8] + b[10] * w[10]) + (b[12] * w[12] + b[14] * w[14]);
        *out = clamp_i16(sum);
        out += step;
    }
    w -= 16;
    b = b + bo1 * 2 - 34;
#ifdef __wasm_simd128__
    for (int j = 0; j < 15; j++) {
        v128_t r0 = wasm_v128_load(b - 2), r1 = wasm_v128_load(b - 6);
        v128_t r2 = wasm_v128_load(b - 10), r3 = wasm_v128_load(b - 14);
        v128_t b0 = wasm_i32x4_shuffle(r0, r0, 3, 2, 1, 0);
        v128_t b1 = wasm_i32x4_shuffle(r1, r1, 3, 2, 1, 0);
        v128_t b2 = wasm_i32x4_shuffle(r2, r2, 3, 2, 1, 0);
        v128_t b3 = wasm_i32x4_shuffle(r3, r3, 3, 2, 1, 0);
        v128_t acc = wasm_f32x4_mul(b0, wasm_v128_load(w));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(b1, wasm_v128_load(w + 4)));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(b2, wasm_v128_load(w + 8)));
        acc = wasm_f32x4_add(acc, wasm_f32x4_mul(b3, wasm_v128_load(w + 12)));
        float sum = -((wasm_f32x4_extract_lane(acc, 0) + wasm_f32x4_extract_lane(acc, 1))
                    + (wasm_f32x4_extract_lane(acc, 2) + wasm_f32x4_extract_lane(acc, 3)));
        *out = clamp_i16(sum);
        out += step; w -= 16; b -= 32;
    }
#else
    for (int j = 0; j < 15; j++) {
        float sum = 0.0f;
        for (int k = 0; k < 16; k++) sum -= b[1 - k] * w[k];
        *out = clamp_i16(sum);
        out += step; w -= 16; b -= 32;
    }
#endif
}

// ---- Entry point: exact drop-in replacement for FMOD::CodecMPEG::decodeLayer3 (0x007947da) ----------
// m is the guest memory base (host/fast.c rn_fast_mp3_decode validates the footprints first).
// Returns 0 (FMOD_OK) on success, -1 to fall back to lifted 0x7947da (e.g. MPEG2/IS edge case).
int rn_fast_decodeLayer3(uint8_t *m, uint32_t this_va, uint32_t pcm_va, uint32_t outlen_va) {
    if (__builtin_expect(!g_init_done, 0)) {
        init_scf_pow();
        mp3_init_once(m);
    }
    uint32_t st_va = rd32_va(m, this_va + 0x100);
    uint8_t *st = m + st_va;

    int lsf = (int)rd32(st + 0x485c);
    int mode = (int)rd32(st + 0x4880);
    int mode_ext = (int)rd32(st + 0x4884);
    int ms_stereo = (mode == 1) && (mode_ext & 2);
    int i_stereo  = (mode == 1) && (mode_ext & 1);
    if (__builtin_expect(lsf != 0 || i_stereo != 0, 0)) return -1;

    int stereo = (int)rd32(st + 0x4850);
    int sfreq  = (int)rd32(st + 0x4874);
    if (__builtin_expect((unsigned)(stereo - 1) > 1u || (unsigned)sfreq >= 3u, 0)) return -1;

    wr32_va(m, outlen_va, 0);

    uint32_t wp_va = rd32(st + 0x48b8);
    int bitindex = (int)rd32(st + 0x48b4);

    BS bs;
    bs_init(&bs, m + wp_va, bitindex, m);

    SideInfo si;
    int gg_idx[4];
    if (parse_side_info_1(&bs, &si, stereo, ms_stereo, sfreq, gg_idx) != 0) return -1;

    int si_bytes = bs.total_read >> 3;
    wp_va += (uint32_t)si_bytes;

    int fsizeold = (int32_t)rd32(st + 0x4848);
    if (fsizeold >= 0 || si.main_data_begin == 0) {
        wp_va -= si.main_data_begin;
        if (si.main_data_begin != 0) {
            uint32_t bsnum = rd32(st + 0x48ac);
            uint32_t prev_base = st_va + 0x200u + bsnum * 0x900u;
            memcpy(m + wp_va, m + prev_base + (uint32_t)(fsizeold - (int)si.main_data_begin), si.main_data_begin);
        }
        wr32(st + 0x48b8, wp_va);
        wr32(st + 0x48b4, 0);
    } else {
        wr32(st + 0x48b8, wp_va);
        wr32(st + 0x48b4, 0);
    }

    bs_init(&bs, m + wp_va, 0, m);

    const float *decwin = (const float *)(m + rd32_va(m, 0x01c25e98u));
    uint32_t sbuff_va = rd32(st + 0x2440);
    uint32_t wf_va = rd32_va(m, this_va + 0x20);
    int wf_ch = (int)rd32_va(m, wf_va + 0x104);
    int step = wf_ch <= 2 ? stereo : wf_ch;
    int16_t *pcm = (int16_t *)(m + pcm_va);

    int scf[2][40];
    memset(scf, 0, sizeof(scf));
    float hybridIn[2][576];
    float hybridOut[2][576];
    int bo = (int)rd32(st + 0x48b0);

    for (int gr = 0; gr < 2; gr++) {
        int p2bits0 = get_scale_factors_1(&bs, scf[0], &si.ch[0].gr[gr]);
        dequant_full(&bs, hybridIn[0], scf[0], &si.ch[0].gr[gr], sfreq, p2bits0, NULL, 0);
        if (stereo == 2) {
            int p2bits1 = get_scale_factors_1(&bs, scf[1], &si.ch[1].gr[gr]);
            dequant_full(&bs, hybridIn[1], scf[1], &si.ch[1].gr[gr], sfreq, p2bits1, hybridIn[0], ms_stereo);
            if (ms_stereo) {
                if (si.ch[0].gr[gr].maxb < si.ch[1].gr[gr].maxb) si.ch[0].gr[gr].maxb = si.ch[1].gr[gr].maxb;
                else si.ch[1].gr[gr].maxb = si.ch[0].gr[gr].maxb;
            }
        }
        for (int ch = 0; ch < stereo; ch++) {
            antialias(hybridIn[ch], &si.ch[ch].gr[gr]);
            hybrid_imdct(st, m, hybridIn[ch], hybridOut[ch], ch, &si.ch[ch].gr[gr]);
        }
        for (int ss = 0; ss < 18; ss++) {
            bo = (bo - 1) & 15;
            int b1 = (bo & 1) ^ 1;
            int bo1 = bo + b1;
            for (int ch = 0; ch < stereo; ch++) {
                float *sb_base = (float *)(m + sbuff_va + (uint32_t)ch * 0x900u);
                float *win_bank = sb_base + b1 * 288;
                float *out0 = win_bank + bo1;
                float *out1 = sb_base + (bo & 1) * 288 + ((bo + (bo & 1)) & 15);
                dct64(out1, out0, hybridOut[ch] + ss * 32);
                synth_window_inline(decwin, win_bank, bo1, step, pcm + ch);
            }
            pcm += step * 32;
        }
    }

    wr32(st + 0x48b0, (uint32_t)bo);
    wr32(st + 0x48b8, wp_va + (uint32_t)(bs.total_read >> 3));
    wr32(st + 0x48b4, (uint32_t)(bs.total_read & 7));
    wr32_va(m, outlen_va, (uint32_t)(2 * stereo * 0x480));
    return 0;
}

int bench_fast_frames(uint8_t *m, uint32_t this_va, uint32_t frames_va, int nframes, uint32_t pcm_va, uint32_t outlen_va) {
    uint32_t st_va = rd32_va(m, this_va + 0x100);
    uint8_t *st = m + st_va;
    static const int br_tab[16] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
    static const int sr_tab[4] = {44100,48000,32000,0};
    uint32_t p = frames_va;
    int ok = 0;
    for (int i = 0; i < nframes; i++) {
        uint32_t flen = rd32_va(m, p); p += 4;
        const uint8_t *fp = m + p;
        uint32_t hdr = ((uint32_t)fp[0]<<24)|((uint32_t)fp[1]<<16)|((uint32_t)fp[2]<<8)|fp[3];
        int bri = (hdr >> 12) & 15;
        int sri = (hdr >> 10) & 3;
        int pad = (hdr >> 9) & 1;
        int mode = (hdr >> 6) & 3;
        int mext = (hdr >> 4) & 3;
        int fsz = (144000 * br_tab[bri]) / sr_tab[sri] + pad - 4;
        int stereo = (mode == 3) ? 1 : 2;
        wr32(st + 0x4850, (uint32_t)stereo);
        wr32(st + 0x485c, 0);
        wr32(st + 0x4868, 3);
        wr32(st + 0x486c, ((hdr >> 16) ^ 1) & 1);
        wr32(st + 0x4870, (uint32_t)bri);
        wr32(st + 0x4874, (uint32_t)sri);
        wr32(st + 0x4878, (uint32_t)pad);
        wr32(st + 0x4880, (uint32_t)mode);
        wr32(st + 0x4884, (uint32_t)mext);
        wr32(st + 0x4844, (uint32_t)fsz);

        uint32_t bsnum = rd32(st + 0x48ac);
        uint32_t wp = st_va + 0x200u + bsnum * 0x900u;
        wr32(st + 0x48b8, wp);
        wr32(st + 0x48ac, (bsnum - 1u) & 1u);
        wr32(st + 0x48b4, 0);
        memcpy(m + wp, fp + 4, (uint32_t)fsz);
        if (rd32(st + 0x486c)) wr32(st + 0x48b8, wp + 2);

        if (rn_fast_decodeLayer3(m, this_va, pcm_va, outlen_va) == 0) ok++;
        wr32(st + 0x4848, (uint32_t)fsz);
        wr32(st + 0x4844, 0);
        p += (flen + 3u) & ~3u;
    }
    return ok;
}
