// Direct3D 9 Shader Model 1.0 - 3.0 bytecode: decoder, disassembler, WGSL translator, CPU interpreter.
#pragma once
#include <stdint.h>

enum {
    R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR = 3, R_TEXTURE = 3,
    R_RASTOUT = 4, R_ATTROUT = 5, R_TEXCRDOUT = 6, R_OUTPUT = 6,
    R_CONSTINT = 7, R_COLOROUT = 8, R_DEPTHOUT = 9, R_SAMPLER = 10,
    R_CONSTBOOL = 14, R_LOOP = 15, R_MISCTYPE = 17, R_PREDICATE = 19,
};

enum {
    OP_NOP = 0, OP_MOV, OP_ADD, OP_SUB, OP_MAD, OP_MUL, OP_RCP, OP_RSQ,
    OP_DP3, OP_DP4, OP_MIN, OP_MAX, OP_SLT, OP_SGE, OP_EXP, OP_LOG,
    OP_LIT, OP_DST, OP_LRP, OP_FRC, OP_M4x4, OP_M4x3, OP_M3x4, OP_M3x3, OP_M3x2,
    OP_CALL = 25, OP_CALLNZ, OP_LOOP, OP_RET, OP_ENDLOOP, OP_LABEL,
    OP_DCL = 31, OP_POW, OP_CRS, OP_SGN, OP_ABS, OP_NRM, OP_SINCOS,
    OP_REP, OP_ENDREP, OP_IF, OP_IFC, OP_ELSE, OP_ENDIF, OP_BREAK, OP_BREAKC,
    OP_MOVA = 46, OP_DEFB, OP_DEFI,
    OP_TEXCOORD = 64, OP_TEXKILL, OP_TEX,
    OP_TEXM3x2PAD = 71, OP_TEXM3x2TEX,
    OP_EXPP = 78, OP_LOGP, OP_CND, OP_DEF,
    OP_CMP = 88, OP_BEM, OP_DP2ADD, OP_DSX, OP_DSY, OP_TEXLDD, OP_SETP, OP_TEXLDL,
    OP_PHASE = 0xfffd,
};

typedef struct {
    uint8_t type, mod, swz[4], rel, rel_comp;
    uint16_t num;
} Sm3Src;

typedef struct {
    uint8_t type, mask, sat, shift, rel;
    uint16_t num;
} Sm3Dst;

typedef struct {
    uint16_t op;
    uint8_t nsrc, has_dst, coissue, ctl, usage, uidx, stype;
    Sm3Dst d;
    Sm3Src s[4];
    float def[4];
    int32_t defi[4];
} Sm3Ins;

typedef struct {
    int ps, major, minor;
    Sm3Ins *ins;
    int n;
    // Declared inputs (v0..v15): D3DDECLUSAGE and usage index
    uint8_t in_usage[16], in_index[16];
    uint16_t inputs;
    // VS declared outputs (o0..o15 in SM3; SM1 uses R_RASTOUT/R_ATTROUT/R_TEXCRDOUT)
    uint8_t out_usage[16], out_index[16];
    uint16_t out_mask;
    uint32_t outputs;           // SM1 output bits
    int max_r;
    int max_const;              // highest c register read (for VS: capped at 255)
    int max_pc;                 // highest c register read (for PS: capped at 223)
    uint16_t const_groups;      // bit g = shader reads non-def constant in [16*g, 16*g+15] (all bits if rel)
    uint16_t tex_used;          // stages s0..s15 sampled
    uint16_t cube_used;         // stages s0..s15 declared/sampled as cube
    uint8_t samp_type[16];      // 2 = 2d, 3 = cube, 4 = volume
    int uses_vpos, uses_vface;
    uint16_t cmp_mask;          // translation only: stages bound to a depth texture (sm3_wgsl_cmp)
    uint16_t bord_u, bord_v;    // translation only: 2D stages whose U / V address is D3DTADDRESS_BORDER (sm3_wgsl_var)
    uint16_t bord_lin;          // translation only: border stages sampled bilinear (else point)
    uint16_t swz_r1, swz_rg1;   // translation only: stages bound to native R-only / RG-only float textures -> (r,1,1,1) / (r,g,1,1)
    uint32_t bord_col[16];      // translation only: D3DSAMP_BORDERCOLOR (D3DCOLOR, ARGB) per stage
    int uses_flow;              // ifc / rep present -> emit diagnostic(off, derivative_uniformity)
    uint8_t defd[256];
    float defs[256][4];
    uint8_t defid[16];
    int32_t defis[16][4];
} Sm3;

int sm3_decode(Sm3 *s, const uint32_t *tok, uint32_t n, char *err, int errn);
void sm3_free(Sm3 *s);
void sm3_disasm(const Sm3 *s, void (*out)(const char *line));
char *sm3_wgsl(const Sm3 *s);
// PS variant whose stages in cmp_mask sample a depth texture: NVIDIA hardware PCF (compare, result in all channels).
char *sm3_wgsl_cmp(const Sm3 *s, uint16_t cmp_mask);
// D3DTADDRESS_BORDER on 2D stages of a pixel shader (SM2/SM3): the sampler clamps to the edge and the shader blends to
// the border color by the share of the filter footprint that lies outside the texture. No border stage: same WGSL as
// sm3_wgsl_cmp.
typedef struct { uint16_t u, v, lin, r1, rg1; uint32_t col[16]; } Sm3Border;
// clip: the pixel shader variant that discards on the user clip planes (D3DRS_CLIPPLANEENABLE).
char *sm3_wgsl_var(const Sm3 *s, uint16_t cmp_mask, const Sm3Border *bd, int clip);  // clip: bit 0 clip planes, bit 1 alpha test
char *sm3_wgsl_memo(const uint32_t *tok, uint32_t n, uint16_t cmp, const Sm3Border *bd, int clip, const Sm3 *s);

// CPU interpreter output struct matching canonical semantic linkage.
typedef struct {
    float pos[4];
    float t[10][4];
    float c[2][4];
    float fog;
} Sm3VsOut;

typedef void (*Sm3Sample)(void *ctx, int stage, const float uvw[3], float lod, int is_cube, float out[4]);
void sm3_run_vs(const Sm3 *s, const float (*c)[4], const float in[16][4], Sm3VsOut *o);
int sm3_run_ps(const Sm3 *s, const float (*c)[4], const Sm3VsOut *in, const float vpos[2],
               Sm3Sample sample, void *ctx, float out[4]);   // 0 = discard/texkill
