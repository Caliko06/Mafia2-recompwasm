// Direct3D 9 Shader Model 1.0 - 3.0 bytecode: decoder, disassembler, WGSL translator, CPU interpreter.
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu.h"
#include "sm3.h"

static int fail(char *err, int errn, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    if (err && errn > 0) vsnprintf(err, (size_t)errn, fmt, ap);
    va_end(ap);
    return -1;
}

static int sm1_nsrc(int op, int ps, int mm) {
    switch (op) {
    case OP_NOP: case OP_PHASE: return -1;
    case OP_MOV: case OP_RCP: case OP_RSQ: case OP_EXP: case OP_LOG: case OP_LIT: case OP_FRC: case OP_EXPP:
    case OP_LOGP: case OP_ABS: case OP_NRM: case OP_SINCOS: case OP_DSX: case OP_DSY: return 1;
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DP3: case OP_DP4: case OP_MIN: case OP_MAX: case OP_SLT:
    case OP_SGE: case OP_DST: case OP_M4x4: case OP_M4x3: case OP_M3x4: case OP_M3x3: case OP_M3x2:
    case OP_POW: case OP_CRS: case OP_TEXLDL: return 2;
    case OP_MAD: case OP_LRP: case OP_CND: case OP_CMP: case OP_DP2ADD: return 3;
    case OP_TEXCOORD: case OP_TEX: return ps && mm == 0x104 ? 1 : 0;
    case OP_TEXKILL: return 0;
    case OP_TEXM3x2PAD: case OP_TEXM3x2TEX: return ps && mm < 0x104 ? 1 : -2;
    }
    return -2;
}

static int has_dst_op(int op) {
    switch (op) {
    case OP_NOP: case OP_CALL: case OP_CALLNZ: case OP_LOOP: case OP_RET: case OP_ENDLOOP: case OP_LABEL:
    case OP_REP: case OP_ENDREP: case OP_IF: case OP_IFC: case OP_ELSE: case OP_ENDIF: case OP_BREAK:
    case OP_BREAKC: case OP_TEXKILL: case OP_PHASE: return 0;
    }
    return 1;
}

static Sm3Dst dst_of(uint32_t t) {
    return (Sm3Dst){
        (uint8_t)(((t >> 28) & 7) | ((t >> 8) & 0x18)),
        (uint8_t)((t >> 16) & 0xf),
        (uint8_t)((t >> 20) & 1),
        (uint8_t)((t >> 24) & 0xf),
        (uint8_t)((t >> 13) & 1),
        (uint16_t)(t & 0x7ff),
    };
}

static Sm3Src src_of(uint32_t t) {
    Sm3Src s = {
        (uint8_t)(((t >> 28) & 7) | ((t >> 8) & 0x18)),
        (uint8_t)((t >> 24) & 0xf),
        {0},
        (uint8_t)((t >> 13) & 1),
        0,
        (uint16_t)(t & 0x7ff),
    };
    for (int k = 0; k < 4; k++) s.swz[k] = (t >> (16 + 2 * k)) & 3;
    return s;
}

static void track_src(Sm3 *s, const Sm3Src *r) {
    if (r->type == R_TEMP && r->num > s->max_r) s->max_r = r->num;
    if (r->type == R_CONST) {
        int top = r->rel ? (s->ps ? GPU_NPC - 1 : GPU_NVC - 1) : r->num;
        if (s->ps) { if (top > s->max_pc) s->max_pc = top; }
        else { if (top > s->max_const) s->max_const = top; }
    }
}

static int sm3_check(const Sm3 *s, char *err, int errn);

int sm3_decode(Sm3 *s, const uint32_t *tok, uint32_t n, char *err, int errn) {
    memset(s, 0, sizeof *s);
    if (!tok || n < 2) return fail(err, errn, "empty shader");
    uint32_t hdr = tok[0];
    if ((hdr >> 16) != 0xfffeu && (hdr >> 16) != 0xffffu)
        return fail(err, errn, "invalid shader version token %08x", hdr);
    s->ps = (hdr >> 16) == 0xffffu;
    s->major = (hdr >> 8) & 0xff;
    s->minor = hdr & 0xff;
    s->max_r = -1;
    s->max_const = -1;
    s->max_pc = -1;
    int mm = (s->major << 8) | s->minor;
    if (s->major < 1 || s->major > 3)
        return fail(err, errn, "%s_%d_%d unsupported shader model", s->ps ? "ps" : "vs", s->major, s->minor);

    s->ins = calloc(n, sizeof(Sm3Ins));
    if (!s->ins) return fail(err, errn, "oom");

    for (uint32_t i = 1; i < n;) {
        uint32_t t = tok[i++];
        int op = t & 0xffff;
        if (op == 0xffff) break;
        if (op == 0xfffe) { i += (t >> 16) & 0x7fff; continue; }
        uint32_t ilen = (t >> 24) & 0xf;
        uint32_t end_i = i + ilen;

        Sm3Ins *in = &s->ins[s->n];
        memset(in, 0, sizeof *in);
        in->op = (uint16_t)op;
        in->coissue = (uint8_t)((t >> 30) & 1);
        in->ctl = (uint8_t)((t >> 16) & 0xff);

        if (op == OP_DCL) {
            if (i + 2 > n) return fail(err, errn, "dcl past the end");
            uint32_t u = tok[i++];
            in->usage = u & 0x1f;
            in->uidx = (u >> 16) & 0xf;
            in->stype = (u >> 27) & 0xf;
            in->d = dst_of(tok[i++]);
            if (in->d.type == R_SAMPLER && in->d.num < 16) {
                s->samp_type[in->d.num] = in->stype ? in->stype : 2;
                s->tex_used |= (uint16_t)(1u << in->d.num);
                if (in->stype == 3) s->cube_used |= (uint16_t)(1u << in->d.num);
            } else if (in->d.type == R_MISCTYPE && in->d.num == 0) {
                s->uses_vpos = 1;
            } else if (in->d.type == R_MISCTYPE && in->d.num == 1) {
                s->uses_vface = 1;
            } else if (in->d.type == R_INPUT && in->d.num < 16) {
                s->in_usage[in->d.num] = in->usage;
                s->in_index[in->d.num] = in->uidx;
                s->inputs |= (uint16_t)(1u << in->d.num);
            } else if (!s->ps && in->d.type == R_OUTPUT && in->d.num < 16) {
                s->out_usage[in->d.num] = in->usage;
                s->out_index[in->d.num] = in->uidx;
                s->out_mask |= (uint16_t)(1u << in->d.num);
            }
            if (s->major >= 2) i = end_i;
            s->n++;
            continue;
        }
        if (op == OP_DEF) {
            if (i + 5 > n) return fail(err, errn, "def past the end");
            in->d = dst_of(tok[i++]);
            memcpy(in->def, &tok[i], 16);
            i += 4;
            if (in->d.num < 256) { s->defd[in->d.num] = 1; memcpy(s->defs[in->d.num], in->def, 16); }
            if (s->major >= 2) i = end_i;
            s->n++;
            continue;
        }
        if (op == OP_DEFI) {
            if (i + 5 > n) return fail(err, errn, "defi past the end");
            in->d = dst_of(tok[i++]);
            memcpy(in->defi, &tok[i], 16);
            i += 4;
            if (in->d.num < 16) { s->defid[in->d.num] = 1; memcpy(s->defis[in->d.num], in->defi, 16); }
            if (s->major >= 2) i = end_i;
            s->n++;
            continue;
        }

        if (s->major >= 2) {
            if (end_i > n) return fail(err, errn, "opcode %d past the end", op);
            uint32_t j = i;
            if (has_dst_op(op) && j < end_i) {
                in->has_dst = 1;
                in->d = dst_of(tok[j++]);
                if (in->d.rel && j < end_i) j++;
                if (in->d.type == R_TEMP && in->d.num > s->max_r) s->max_r = in->d.num;
            }
            while (j < end_i && in->nsrc < 4) {
                Sm3Src rs = src_of(tok[j++]);
                if (rs.rel && j < end_i) rs.rel_comp = (uint8_t)((tok[j++] >> 16) & 3);
                in->s[in->nsrc++] = rs;
                track_src(s, &rs);
            }
            i = end_i;
        } else {
            int ns = sm1_nsrc(op, s->ps, mm);
            if (ns == -2) return fail(err, errn, "%s_%d_%d: opcode %d not known", s->ps ? "ps" : "vs", s->major, s->minor, op);
            if (ns >= 0) {
                if (i + 1 + (uint32_t)ns > n) return fail(err, errn, "instruction past the end");
                in->has_dst = 1;
                in->d = dst_of(tok[i++]);
                if (in->d.type == R_TEMP && in->d.num > s->max_r) s->max_r = in->d.num;
                in->nsrc = (uint8_t)ns;
                for (int k = 0; k < ns; k++) {
                    in->s[k] = src_of(tok[i++]);
                    track_src(s, &in->s[k]);
                }
            }
        }

        if (op == OP_IFC || op == OP_REP || op == OP_LOOP || op == OP_IF) s->uses_flow = 1;
        if (op == OP_TEX || op == OP_TEXLDD || op == OP_TEXLDL) {
            int sidx = (s->major >= 2 || (s->ps && mm == 0x104)) ? in->s[in->nsrc - 1].num : in->d.num;
            if (sidx >= 0 && sidx < 16) {
                s->tex_used |= (uint16_t)(1u << sidx);
                if (s->major == 1 && (in->ctl & 2)) s->cube_used |= (uint16_t)(1u << sidx);
                if (s->samp_type[sidx] == 3) s->cube_used |= (uint16_t)(1u << sidx);
            }
        } else if (op == OP_TEXM3x2TEX && in->d.num < 16) {
            s->tex_used |= (uint16_t)(1u << in->d.num);
        }
        if (!s->ps) {
            if (in->d.type == R_RASTOUT) s->outputs |= 1u << in->d.num;
            if (in->d.type == R_ATTROUT) s->outputs |= 8u << in->d.num;
            if (in->d.type == R_TEXCRDOUT) s->outputs |= 32u << in->d.num;
        }
        s->n++;
    }
    // Compute exact 16-register constant group mask (skipping OP_DEF literal constants, setting full mask on relative reads).
    {
        int clim = s->ps ? GPU_NPC - 1 : GPU_NVC - 1;
        uint16_t all_g = (uint16_t)((1u << ((clim + 16) / 16)) - 1u);
        uint16_t cg = 0;
        for (int i = 0; i < s->n; i++) {
            const Sm3Ins *in = &s->ins[i];
            if (in->op == OP_DCL || in->op == OP_DEF || in->op == OP_DEFI || in->op == OP_NOP || in->op == OP_PHASE) continue;
            int rows = (in->op == OP_M4x4 || in->op == OP_M3x4) ? 4 : (in->op == OP_M4x3 || in->op == OP_M3x3) ? 3 : in->op == OP_M3x2 ? 2 : 0;
            for (int k = 0; k < in->nsrc; k++) {
                const Sm3Src *a = &in->s[k];
                if (a->type != R_CONST) continue;
                if (a->rel) { cg = all_g; break; }
                int nrep = (rows && k == 1) ? rows : 1;
                for (int r = 0; r < nrep; r++) {
                    int num = a->num + r;
                    if (num < 256 && s->defd[num]) continue;
                    int idx = num <= clim ? num : clim;
                    cg |= (uint16_t)(1u << (idx >> 4));
                }
            }
            if (cg == all_g) break;
        }
        s->const_groups = cg;
    }
    return sm3_check(s, err, errn);
}

void sm3_free(Sm3 *s) { free(s->ins); s->ins = NULL; s->n = 0; }

// ---- disassembler -------------------------------------------------------------------------------
static const char *opname(int op, int ctl) {
    if (op == OP_TEX) return ctl == 1 ? "texldp" : ctl == 2 ? "texldb" : "texld";
    switch (op) {
    case OP_NOP: return "nop"; case OP_MOV: return "mov"; case OP_ADD: return "add";
    case OP_SUB: return "sub"; case OP_MAD: return "mad"; case OP_MUL: return "mul";
    case OP_RCP: return "rcp"; case OP_RSQ: return "rsq"; case OP_DP3: return "dp3";
    case OP_DP4: return "dp4"; case OP_MIN: return "min"; case OP_MAX: return "max";
    case OP_SLT: return "slt"; case OP_SGE: return "sge"; case OP_EXP: return "exp";
    case OP_LOG: return "log"; case OP_LIT: return "lit"; case OP_DST: return "dst";
    case OP_LRP: return "lrp"; case OP_FRC: return "frc"; case OP_M4x4: return "m4x4";
    case OP_M4x3: return "m4x3"; case OP_M3x4: return "m3x4"; case OP_M3x3: return "m3x3";
    case OP_M3x2: return "m3x2"; case OP_DCL: return "dcl"; case OP_POW: return "pow";
    case OP_CRS: return "crs"; case OP_SGN: return "sgn"; case OP_ABS: return "abs";
    case OP_NRM: return "nrm"; case OP_SINCOS: return "sincos"; case OP_REP: return "rep";
    case OP_ENDREP: return "endrep"; case OP_IFC: return "ifc"; case OP_ELSE: return "else";
    case OP_ENDIF: return "endif"; case OP_BREAKC: return "breakc"; case OP_MOVA: return "mova";
    case OP_DEFI: return "defi"; case OP_TEXCOORD: return "texcoord"; case OP_TEXKILL: return "texkill";
    case OP_TEXM3x2PAD: return "texm3x2pad"; case OP_TEXM3x2TEX: return "texm3x2tex";
    case OP_EXPP: return "expp"; case OP_LOGP: return "logp"; case OP_CND: return "cnd";
    case OP_DEF: return "def"; case OP_CMP: return "cmp"; case OP_DP2ADD: return "dp2add";
    case OP_DSX: return "dsx"; case OP_DSY: return "dsy"; case OP_TEXLDL: return "texldl";
    case OP_PHASE: return "phase";
    }
    return "?";
}

static const char *regname(int ps, int major, int type, int num, char *b) {
    switch (type) {
    case R_TEMP: sprintf(b, "r%d", num); break;
    case R_INPUT: sprintf(b, "v%d", num); break;
    case R_CONST: sprintf(b, "c%d", num); break;
    case 3: sprintf(b, ps ? "t%d" : "a%d", num); break;
    case R_RASTOUT: sprintf(b, "%s", num == 0 ? "oPos" : num == 1 ? "oFog" : "oPts"); break;
    case R_ATTROUT: sprintf(b, "oD%d", num); break;
    case R_TEXCRDOUT: sprintf(b, major >= 3 && !ps ? "o%d" : "oT%d", num); break;
    case R_CONSTINT: sprintf(b, "i%d", num); break;
    case R_COLOROUT: sprintf(b, "oC%d", num); break;
    case R_SAMPLER: sprintf(b, "s%d", num); break;
    case R_MISCTYPE: sprintf(b, "%s", num == 0 ? "vPos" : "vFace"); break;
    default: sprintf(b, "reg%d_%d", type, num); break;
    }
    return b;
}

void sm3_disasm(const Sm3 *s, void (*out)(const char *line)) {
    char line[320], r[32];
    snprintf(line, sizeof line, "%s_%d_%d", s->ps ? "ps" : "vs", s->major, s->minor);
    out(line);
    for (int i = 0; i < s->n; i++) {
        const Sm3Ins *in = &s->ins[i];
        int n = 0;
        n += snprintf(line + n, sizeof line - n, "%s%s", in->coissue ? "+" : "", opname(in->op, in->ctl));
        if (in->op == OP_DCL) n += snprintf(line + n, sizeof line - n, "_u%d_%d", in->usage, in->uidx);
        if (in->has_dst && in->d.sat) n += snprintf(line + n, sizeof line - n, "_sat");
        if (in->op == OP_NOP || in->op == OP_PHASE || in->op == OP_ELSE || in->op == OP_ENDIF || in->op == OP_ENDREP) {
            out(line);
            continue;
        }
        int first = 1;
        if (in->has_dst || in->op == OP_DCL || in->op == OP_DEF || in->op == OP_DEFI) {
            n += snprintf(line + n, sizeof line - n, " %s", regname(s->ps, s->major, in->d.type, in->d.num, r));
            if (in->d.mask != 0xf && in->op != OP_DEF && in->op != OP_DEFI) {
                n += snprintf(line + n, sizeof line - n, ".");
                for (int k = 0; k < 4; k++) if (in->d.mask >> k & 1) n += snprintf(line + n, sizeof line - n, "%c", "xyzw"[k]);
            }
            first = 0;
        }
        if (in->op == OP_DEF) {
            snprintf(line + n, sizeof line - n, ", %g, %g, %g, %g", in->def[0], in->def[1], in->def[2], in->def[3]);
            out(line);
            continue;
        }
        if (in->op == OP_DEFI) {
            snprintf(line + n, sizeof line - n, ", %d, %d, %d, %d", in->defi[0], in->defi[1], in->defi[2], in->defi[3]);
            out(line);
            continue;
        }
        for (int k = 0; k < in->nsrc; k++) {
            const Sm3Src *a = &in->s[k];
            static const char *const pre[14] = {"", "-", "", "-", "", "-", "1-", "", "-", "", "", "", "-", "!"};
            static const char *const post[14] = {"", "", "_bias", "_bias", "_bx2", "_bx2", "", "_x2", "_x2", "_dz", "_dw", "_abs", "_abs", ""};
            n += snprintf(line + n, sizeof line - n, "%s %s%s", first ? "" : ",", a->mod < 14 ? pre[a->mod] : "?", regname(s->ps, s->major, a->type, a->num, r));
            first = 0;
            if (a->rel) n += snprintf(line + n, sizeof line - n, "[a0.%c]", "xyzw"[a->rel_comp]);
            n += snprintf(line + n, sizeof line - n, "%s", a->mod < 14 ? post[a->mod] : "?");
            if (a->swz[0] != 0 || a->swz[1] != 1 || a->swz[2] != 2 || a->swz[3] != 3) {
                n += snprintf(line + n, sizeof line - n, ".");
                for (int k2 = 0; k2 < 4; k2++) n += snprintf(line + n, sizeof line - n, "%c", "xyzw"[a->swz[k2]]);
            }
        }
        out(line);
    }
}

// ---- shared WGSL translation --------------------------------------------------------------------
typedef struct { char *p; size_t n, cap; } Buf;
// The translator's own formatter. It prints only %s, %d, %c and %.9g, and vsnprintf was nearly all of a translation: musl
// formats %g through 128-bit software long doubles on wasm. Same bytes as vsnprintf (tools/gpu/sm3_fmt_check.c).
static size_t fmt_int(char *o, uint32_t v) {
    char t[10];
    size_t n = 0, k = 0;
    do t[n++] = (char)('0' + v % 10); while (v /= 10);
    while (n) o[k++] = t[--n];
    return k;
}
// %.9g of a value that is exactly a float in [1e-4, 1e9), or an integer below 1e9: exact digits in 64-bit fixed point,
// rounded half to even. 0: not handled (exponent form, inf, NaN, a double).
static size_t fmt_g9(char *o, double v) {
    float f = (float)v;
    uint32_t u;
    memcpy(&u, &f, 4);
    if ((double)f != v) return 0;                              // NaN too
    size_t n = 0;
    if (u >> 31) o[n++] = '-';
    u &= 0x7fffffffu;
    if (!u) { o[n++] = '0'; return n; }
    float af = f < 0 ? -f : f;
    if (!(af >= 1e-4f && af < 1e9f)) return 0;
    uint64_t m = (u & 0x7fffffu) | 0x800000u;                  // af = m * 2^e, e >= -37
    int e = (int)(u >> 23) - 150;
    if (e >= 0) return n + fmt_int(o + n, (uint32_t)(m << e));
    int k = -e;
    uint64_t ip = k < 24 ? m >> k : 0, mask = ((uint64_t)1 << k) - 1, fr = m & mask;
    if (!fr) return n + fmt_int(o + n, (uint32_t)ip);
    uint64_t dig = ip;                                         // the significant digits printed so far, as one integer
    int nd = 0, dec = 0;                                       // how many, and how many of them are decimals
    for (uint64_t x = ip; x; x /= 10) nd++;
    while (nd < 9) {                                           // exact: fr < 2^k, k <= 37, so 10 * fr fits
        fr *= 10;
        dig = dig * 10 + (fr >> k);
        fr &= mask;
        dec++;
        if (dig) nd++;
    }
    uint64_t half = (uint64_t)1 << (k - 1);
    if (fr > half || (fr == half && (dig & 1))) dig++;
    while (dec && dig % 10 == 0) { dig /= 10; dec--; }         // %g drops trailing zeros
    uint64_t p = 1;
    for (int i = 0; i < dec; i++) p *= 10;
    n += fmt_int(o + n, (uint32_t)(dig / p));
    if (dec) {
        o[n++] = '.';
        uint64_t r = dig % p;
        for (int i = dec; i--;) { o[n + (size_t)i] = (char)('0' + r % 10); r /= 10; }
        n += (size_t)dec;
    }
    return n;
}
static size_t vfmt(char *o, size_t cap, const char *f, va_list ap) {
    size_t n = 0;                                              // length of the whole text; only cap - 1 bytes are stored
    for (;;) {
        const char *q = f;
        while (*f && *f != '%') f++;
        const char *s = q;
        size_t m = (size_t)(f - q);
        char t[64];
        if (!m) {
            if (!*f) break;
            s = t;
            switch (f[1]) {
            case 's': s = va_arg(ap, const char *); m = strlen(s); f += 2; break;
            case 'c': t[0] = (char)va_arg(ap, int); m = 1; f += 2; break;
            case 'd': {
                int v = va_arg(ap, int);
                if (v < 0) t[0] = '-';
                m = (size_t)(v < 0) + fmt_int(t + (v < 0), v < 0 ? 0u - (uint32_t)v : (uint32_t)v);
                f += 2;
                break;
            }
            default: {                                         // %.9g
                double v = va_arg(ap, double);
                if (!(m = fmt_g9(t, v))) m = (size_t)snprintf(t, sizeof t, "%.9g", v);
                f += 4;
            }
            }
        }
        if (n < cap) memcpy(o + n, s, m < cap - n ? m : cap - n);
        n += m;
    }
    if (cap) o[n < cap ? n : cap - 1] = 0;
    return n;
}
__attribute__((format(printf, 3, 4))) static int fmt(char *o, size_t cap, const char *f, ...) {
    va_list ap;
    va_start(ap, f);
    size_t n = vfmt(o, cap, f, ap);
    va_end(ap);
    return (int)n;
}
__attribute__((format(printf, 2, 3))) static void emit(Buf *b, const char *f, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, f);
        size_t k = vfmt(b->p + b->n, b->cap - b->n, f, ap);
        va_end(ap);
        if (b->n + k < b->cap) { b->n += k; return; }
        b->cap = b->cap * 2 + k + 256;
        b->p = realloc(b->p, b->cap);
    }
}
// A 2D sample on a D3DTADDRESS_BORDER stage: the sampler clamps to the edge, so the clamped result equals the in-texture
// taps and d3d_bw<k> (the in-texture share of the footprint) blends it to the border color. A depth compare sees the
// border's red channel as the stored depth (NVIDIA PCF, LESS_EQUAL like the sampler). Other stages: the sample as is.
static int is_bord(const Sm3 *s, int k) { return (s->bord_u | s->bord_v) >> k & 1; }
static void emit_tex(const Sm3 *s, Buf *b, int k, const char *smp, const char *uv, const char *ref) {
    char sw[2200];
    if (!ref && (s->swz_r1 >> k & 1)) { fmt(sw, sizeof sw, "vec4f((%s).x, 1.0, 1.0, 1.0)", smp); smp = sw; }
    else if (!ref && (s->swz_rg1 >> k & 1)) { fmt(sw, sizeof sw, "vec4f((%s).xy, 1.0, 1.0)", smp); smp = sw; }
    if (!is_bord(s, k)) emit(b, "%s", smp);
    else if (ref) emit(b, "mix(select(0.0, 1.0, (%s) <= d3d_bc%d.x), %s, d3d_bw%d(%s))", ref, k, smp, k, uv);
    else emit(b, "mix(d3d_bc%d, %s, d3d_bw%d(%s))", k, smp, k, uv);
}


static const char *const SW = "xyzw";
static int mat_rows(int op, int *dot) {
    *dot = (op == OP_M4x4 || op == OP_M4x3) ? 4 : 3;
    return (op == OP_M4x4 || op == OP_M3x4) ? 4 : (op == OP_M4x3 || op == OP_M3x3) ? 3 : op == OP_M3x2 ? 2 : 0;
}

static const char *semantic_vo_field(uint8_t usage, uint8_t uidx, int *is_scalar) {
    if (is_scalar) *is_scalar = 0;
    if (usage == 0 && uidx == 0) return "pos";
    if (usage == 5 && uidx < 10) {
        static const char *const tnames[10] = {"t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7", "t8", "t9"};
        return tnames[uidx];
    }
    if (usage == 10 && uidx < 2) return uidx == 0 ? "c0" : "c1";
    if (usage == 11 && uidx == 0) { if (is_scalar) *is_scalar = 1; return "fog"; }
    return NULL;
}

static int has_defs(const Sm3 *s) {
    for (int k = 0; k < 256; k++) if (s->defd[k]) return 1;
    return 0;
}
static int src_base(const Sm3 *s, const int16_t *def_map, const Sm3Src *a, int row, char *o, size_t on) {
    int n = a->num + row;
    switch (a->type) {
    case R_TEMP: fmt(o, on, "r%d", n); return 1;
    case R_INPUT:
        if (!s->ps) { fmt(o, on, "i.v%d", n); return 1; }
        if (s->major == 1) {
            if (n < 2) { fmt(o, on, "i.c%d", n); return 1; }
            fmt(o, on, "vec4f(0.0)"); return 1;
        }
        if (n < 16 && (s->inputs >> n & 1)) {
            int scal = 0;
            const char *fld = semantic_vo_field(s->in_usage[n], s->in_index[n], &scal);
            if (fld && !scal) { fmt(o, on, "i.%s", fld); return 1; }
            if (fld) { fmt(o, on, "vec4f(i.%s, 0.0, 0.0, 0.0)", fld); return 1; }
        }
        fmt(o, on, "vec4f(0.0)"); return 1;
    case R_CONST:
        if (a->rel) {
            if (!s->ps && has_defs(s))             // d3d_rc: the shader's own def values win over the register file
                fmt(o, on, "d3d_rc(clamp(a0.%c + %d, 0, %d))", SW[a->rel_comp], n, GPU_NVC - 1);
            else
                fmt(o, on, "%s[clamp(a0.%c + %d, 0, %d)]",
                         s->ps ? "up.pc" : "uc.c", SW[a->rel_comp], n, s->ps ? GPU_NPC - 1 : GPU_NVC - 1);
            return 1;
        } else if (n < 256 && s->defd[n]) {
            fmt(o, on, "k%d", def_map ? def_map[n] : n);
            return 1;
        } else {
            int lim = s->ps ? GPU_NPC - 1 : GPU_NVC - 1;
            fmt(o, on, "%s[%d]", s->ps ? "up.pc" : "uc.c", n <= lim ? n : lim);
            return 1;
        }
    case 3:
        if (s->ps) { fmt(o, on, s->major == 1 ? "t%d" : "i.t%d", n); return 1; }
        fmt(o, on, "vec4f(f32(a0.%c))", SW[a->rel_comp]); return 1;
    case R_MISCTYPE:
        if (n == 0) { fmt(o, on, "vec4f(floor(i.pos.xy), 0.0, 0.0)"); return 1; }
        fmt(o, on, "select(vec4f(-1.0), vec4f(1.0), front_facing)"); return 1;
    case R_CONSTINT:
        if (n < 16 && s->defid[n]) {
            fmt(o, on, "vec4f(%.9g, %.9g, %.9g, %.9g)", (float)s->defis[n][0], (float)s->defis[n][1], (float)s->defis[n][2], (float)s->defis[n][3]);
        } else fmt(o, on, "vec4f(0.0)");
        return 1;
    default: fmt(o, on, "vec4f(0.0)"); return 1;
    }
}

static void apply_mod(int mod, const char *w, char *o, size_t on) {
    switch (mod) {
    case 0: fmt(o, on, "%s", w); break;
    case 1: fmt(o, on, "(-%s)", w); break;
    case 2: fmt(o, on, "(%s - 0.5)", w); break;
    case 3: fmt(o, on, "(0.5 - %s)", w); break;
    case 4: fmt(o, on, "(2.0 * %s - 1.0)", w); break;
    case 5: fmt(o, on, "(1.0 - 2.0 * %s)", w); break;
    case 6: fmt(o, on, "(1.0 - %s)", w); break;
    case 7: fmt(o, on, "(2.0 * %s)", w); break;
    case 8: fmt(o, on, "(-2.0 * %s)", w); break;
    case 11: fmt(o, on, "abs(%s)", w); break;
    case 12: fmt(o, on, "(-abs(%s))", w); break;
    default: fmt(o, on, "%s", w); break;
    }
}

static void src_expr(const Sm3 *s, const int16_t *dm, const Sm3Src *a, int row, char *o, size_t on) {
    char b[160], w[192];
    src_base(s, dm, a, row, b, sizeof b);
    if (a->swz[0] != 0 || a->swz[1] != 1 || a->swz[2] != 2 || a->swz[3] != 3)
        fmt(w, sizeof w, "%s.%c%c%c%c", b, SW[a->swz[0]], SW[a->swz[1]], SW[a->swz[2]], SW[a->swz[3]]);
    else
        fmt(w, sizeof w, "%s", b);
    apply_mod(a->mod, w, o, on);
}

static void src_comp(const Sm3 *s, const int16_t *dm, const Sm3Src *a, int comp, char *o, size_t on) {
    char b[160], w[192];
    int sc = a->swz[comp & 3];
    if (a->type == R_MISCTYPE && a->num == 0) {
        if (sc == 0) fmt(w, sizeof w, "floor(i.pos.x)");
        else if (sc == 1) fmt(w, sizeof w, "floor(i.pos.y)");
        else fmt(w, sizeof w, "0.0");
    } else if (a->type == R_MISCTYPE && a->num == 1) {
        fmt(w, sizeof w, "select(-1.0, 1.0, front_facing)");
    } else {
        src_base(s, dm, a, 0, b, sizeof b);
        if (strcmp(b, "vec4f(0.0)") == 0) fmt(w, sizeof w, "0.0");
        else fmt(w, sizeof w, "%s.%c", b, SW[sc]);
    }
    apply_mod(a->mod, w, o, on);
}

static void src_sub(const Sm3 *s, const int16_t *dm, const Sm3Src *a, int ncomp, char *o, size_t on) {
    char b[160], w[192];
    if (a->type == R_MISCTYPE && a->num == 0 && ncomp == 2 && a->swz[0] == 0 && a->swz[1] == 1 && a->mod == 0) {
        fmt(o, on, "floor(i.pos.xy)");
        return;
    }
    if (a->type == R_MISCTYPE && a->num == 1) {
        fmt(w, sizeof w, "select(vec%df(-1.0), vec%df(1.0), front_facing)", ncomp, ncomp);
        apply_mod(a->mod, w, o, on);
        return;
    }
    src_base(s, dm, a, 0, b, sizeof b);
    if (strcmp(b, "vec4f(0.0)") == 0) fmt(w, sizeof w, "vec%df(0.0)", ncomp);
    else if (ncomp == 2) fmt(w, sizeof w, "%s.%c%c", b, SW[a->swz[0]], SW[a->swz[1]]);
    else fmt(w, sizeof w, "%s.%c%c%c", b, SW[a->swz[0]], SW[a->swz[1]], SW[a->swz[2]]);
    apply_mod(a->mod, w, o, on);
}

static void dst_name(const Sm3 *s, const Sm3Dst *d, char *o, size_t on, int *is_scalar) {
    if (is_scalar) *is_scalar = 0;
    switch (d->type) {
    case R_TEMP: fmt(o, on, "r%d", d->num); break;
    case 3: fmt(o, on, s->ps ? "t%d" : "a0", d->num); break;
    case R_RASTOUT:
        if (d->num == 0) fmt(o, on, "o.pos");
        else { if (is_scalar) *is_scalar = 1; fmt(o, on, d->num == 1 ? "fogv" : "ptsv"); }
        break;
    case R_ATTROUT: fmt(o, on, "o.c%d", d->num & 1); break;
    case R_OUTPUT:
        if (!s->ps && s->major >= 3 && d->num < 16 && (s->out_mask >> d->num & 1)) {
            int scal = 0;
            const char *fld = semantic_vo_field(s->out_usage[d->num], s->out_index[d->num], &scal);
            if (is_scalar) *is_scalar = scal;
            if (fld) { fmt(o, on, "o.%s", fld); break; }
        }
        fmt(o, on, "o.t%d", d->num < 10 ? d->num : 9);
        break;
    case R_COLOROUT: fmt(o, on, "oC%d", d->num); break;
    default: fmt(o, on, "r0"); break;
    }
}

static void op_expr(const Sm3 *s, const int16_t *dm, const Sm3Ins *in, const char *proj_var, Buf *b) {
    char x[4][420];
    int dot, rows = mat_rows(in->op, &dot);
    if (rows) {
        if (dot == 4) src_expr(s, dm, &in->s[0], 0, x[0], sizeof x[0]);
        else src_sub(s, dm, &in->s[0], 3, x[0], sizeof x[0]);
        emit(b, "vec4f(");
        for (int r = 0; r < 4; r++) {
            if (r >= rows) { emit(b, ", 0.0"); continue; }
            char row[420];
            if (dot == 4) { src_expr(s, dm, &in->s[1], r, row, sizeof row); emit(b, "%sdot(%s, %s)", r ? ", " : "", x[0], row); }
            else {
                Sm3Src rs = in->s[1]; rs.num = (uint16_t)(rs.num + r);
                src_sub(s, dm, &rs, 3, row, sizeof row);
                emit(b, "%sdot(%s, %s)", r ? ", " : "", x[0], row);
            }
        }
        emit(b, ")");
        return;
    }
    int sc = s->major == 1 ? 3 : 0;
    switch (in->op) {
    case OP_DP3:
        src_sub(s, dm, &in->s[0], 3, x[0], sizeof x[0]);
        src_sub(s, dm, &in->s[1], 3, x[1], sizeof x[1]);
        emit(b, "vec4f(dot(%s, %s))", x[0], x[1]);
        return;
    case OP_DP2ADD:
        src_sub(s, dm, &in->s[0], 2, x[0], sizeof x[0]);
        src_sub(s, dm, &in->s[1], 2, x[1], sizeof x[1]);
        src_comp(s, dm, &in->s[2], 0, x[2], sizeof x[2]);
        emit(b, "vec4f(dot(%s, %s) + %s)", x[0], x[1], x[2]);
        return;
    case OP_RCP: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "vec4f(d3d_rcp(%s))", x[0]); return;
    case OP_RSQ: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "vec4f(d3d_rsq(%s))", x[0]); return;
    case OP_EXP: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "vec4f(exp2(%s))", x[0]); return;
    case OP_LOG: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "vec4f(d3d_log(%s))", x[0]); return;
    case OP_POW:
        src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]);
        src_comp(s, dm, &in->s[1], sc, x[1], sizeof x[1]);
        emit(b, "vec4f(d3d_pow(%s, %s))", x[0], x[1]);
        return;
    case OP_CRS:
        src_sub(s, dm, &in->s[0], 3, x[0], sizeof x[0]);
        src_sub(s, dm, &in->s[1], 3, x[1], sizeof x[1]);
        emit(b, "vec4f(cross(%s, %s), 0.0)", x[0], x[1]);
        return;
    case OP_NRM:
        src_sub(s, dm, &in->s[0], 3, x[0], sizeof x[0]);
        emit(b, "vec4f(%s * d3d_rsq(dot(%s, %s)), 0.0)", x[0], x[0], x[0]);
        return;
    case OP_SINCOS:
        src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]);
        emit(b, "vec4f(cos(%s), sin(%s), 0.0, 0.0)", x[0], x[0]);
        return;
    case OP_EXPP: src_comp(s, dm, &in->s[0], 3, x[0], sizeof x[0]); emit(b, "d3d_expp(%s)", x[0]); return;
    case OP_LOGP: src_comp(s, dm, &in->s[0], 3, x[0], sizeof x[0]); emit(b, "d3d_logp(%s)", x[0]); return;
    case OP_DST:
        src_comp(s, dm, &in->s[0], 1, x[0], sizeof x[0]);
        src_comp(s, dm, &in->s[1], 1, x[1], sizeof x[1]);
        src_comp(s, dm, &in->s[0], 2, x[2], sizeof x[2]);
        src_comp(s, dm, &in->s[1], 3, x[3], sizeof x[3]);
        emit(b, "vec4f(1.0, %s * %s, %s, %s)", x[0], x[1], x[2], x[3]);
        return;
    case OP_TEX: case OP_TEXLDL: {
        int sidx = in->s[1].num & 0xf;
        int st = s->samp_type[sidx] == 3 || (s->cube_used >> sidx & 1) ? 3 : s->samp_type[sidx] == 4 ? 4 : 2;
        int nc = st == 2 ? 2 : 3;
        char smp[2048], uv[640], ref[640];
        if (s->cmp_mask >> sidx & 1) {
            if (in->op == OP_TEXLDL) {
                src_sub(s, dm, &in->s[0], 2, x[0], sizeof x[0]);
                src_comp(s, dm, &in->s[0], 2, x[1], sizeof x[1]);
                fmt(smp, sizeof smp, "textureSampleCompareLevel(x%d, s%d, %s, %s)", sidx, sidx, x[0], x[1]);
                fmt(uv, sizeof uv, "%s", x[0]); fmt(ref, sizeof ref, "%s", x[1]);
            } else if (in->ctl == 1) {
                if (proj_var) {
                    fmt(smp, sizeof smp, "textureSampleCompare(x%d, s%d, %s.xy, %s.z)", sidx, sidx, proj_var, proj_var);
                    fmt(uv, sizeof uv, "%s.xy", proj_var); fmt(ref, sizeof ref, "%s.z", proj_var);
                } else {
                    src_expr(s, dm, &in->s[0], 0, x[0], sizeof x[0]);
                    fmt(smp, sizeof smp, "textureSampleCompare(x%d, s%d, d3d_proj(%s), d3d_projz(%s))", sidx, sidx, x[0], x[0]);
                    fmt(uv, sizeof uv, "d3d_proj(%s)", x[0]); fmt(ref, sizeof ref, "d3d_projz(%s)", x[0]);
                }
            } else {
                src_sub(s, dm, &in->s[0], 2, x[0], sizeof x[0]);
                src_comp(s, dm, &in->s[0], 2, x[1], sizeof x[1]);
                fmt(smp, sizeof smp, "textureSampleCompare(x%d, s%d, %s, %s)", sidx, sidx, x[0], x[1]);
                fmt(uv, sizeof uv, "%s", x[0]); fmt(ref, sizeof ref, "%s", x[1]);
            }
            emit(b, "vec4f("); emit_tex(s, b, sidx, smp, uv, ref); emit(b, ")");
            return;
        }
        if (in->op == OP_TEXLDL) {
            src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]);
            src_comp(s, dm, &in->s[0], 3, x[1], sizeof x[1]);
            fmt(smp, sizeof smp, "textureSampleLevel(x%d, s%d, %s, %s)", sidx, sidx, x[0], x[1]);
            fmt(uv, sizeof uv, "%s", x[0]);
        } else if (in->ctl == 1 && st == 2) {
            src_expr(s, dm, &in->s[0], 0, x[0], sizeof x[0]);
            fmt(smp, sizeof smp, "textureSample(x%d, s%d, d3d_proj(%s))", sidx, sidx, x[0]);
            fmt(uv, sizeof uv, "d3d_proj(%s)", x[0]);
        } else if (in->ctl == 1) {
            src_sub(s, dm, &in->s[0], 3, x[0], sizeof x[0]);
            src_comp(s, dm, &in->s[0], 3, x[1], sizeof x[1]);
            fmt(smp, sizeof smp, "textureSample(x%d, s%d, %s / %s)", sidx, sidx, x[0], x[1]);
            uv[0] = 0;
        } else if (in->ctl == 2) {
            src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]);
            src_comp(s, dm, &in->s[0], 3, x[1], sizeof x[1]);
            fmt(smp, sizeof smp, "textureSampleBias(x%d, s%d, %s, %s)", sidx, sidx, x[0], x[1]);
            fmt(uv, sizeof uv, "%s", x[0]);
        } else {
            src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]);
            fmt(smp, sizeof smp, "textureSample(x%d, s%d, %s)", sidx, sidx, x[0]);
            fmt(uv, sizeof uv, "%s", x[0]);
        }
        emit_tex(s, b, sidx, smp, uv, NULL);           // border stages are 2D only (sm3_wgsl_var), so uv is set
        return;
    }
    }
    for (int k = 0; k < in->nsrc; k++) src_expr(s, dm, &in->s[k], 0, x[k], sizeof x[k]);
    switch (in->op) {
    case OP_MOV: emit(b, "%s", x[0]); break;
    case OP_MOVA: emit(b, "vec4i(floor(%s + vec4f(0.5)))", x[0]); break;
    case OP_ADD: emit(b, "(%s + %s)", x[0], x[1]); break;
    case OP_SUB: emit(b, "(%s - %s)", x[0], x[1]); break;
    case OP_MUL: emit(b, "(%s * %s)", x[0], x[1]); break;
    case OP_MAD: emit(b, "(%s * %s + %s)", x[0], x[1], x[2]); break;
    case OP_DP4: emit(b, "vec4f(dot(%s, %s))", x[0], x[1]); break;
    case OP_MIN: emit(b, "min(%s, %s)", x[0], x[1]); break;
    case OP_MAX: emit(b, "max(%s, %s)", x[0], x[1]); break;
    case OP_SLT: emit(b, "select(vec4f(0.0), vec4f(1.0), %s < %s)", x[0], x[1]); break;
    case OP_SGE: emit(b, "select(vec4f(0.0), vec4f(1.0), %s >= %s)", x[0], x[1]); break;
    case OP_SGN: emit(b, "sign(%s)", x[0]); break;
    case OP_ABS: emit(b, "abs(%s)", x[0]); break;
    case OP_LIT: emit(b, "d3d_lit(%s)", x[0]); break;
    case OP_LRP: emit(b, "mix(%s, %s, %s)", x[2], x[1], x[0]); break;
    case OP_FRC: emit(b, "fract(%s)", x[0]); break;
    case OP_CND: emit(b, "select(%s, %s, %s > vec4f(0.5))", x[2], x[1], x[0]); break;
    case OP_CMP: emit(b, "select(%s, %s, %s >= vec4f(0.0))", x[2], x[1], x[0]); break;
    case OP_DSX: emit(b, "dpdx(%s)", x[0]); break;
    case OP_DSY: emit(b, "dpdy(%s)", x[0]); break;
    default: emit(b, "vec4f(0.0)"); break;
    }
}

// Emit scalar f32 expression for a single output channel `comp` (returns 1 if emitted, 0 if caller should use vec4f path).
static int op_scalar_expr(const Sm3 *s, const int16_t *dm, const Sm3Ins *in, int comp, const char *proj_var, Buf *b) {
    char x[3][420];
    int sc = s->major == 1 ? 3 : 0;
    switch (in->op) {
    case OP_MOV: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); emit(b, "%s", x[0]); return 1;
    case OP_ADD: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); emit(b, "(%s + %s)", x[0], x[1]); return 1;
    case OP_SUB: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); emit(b, "(%s - %s)", x[0], x[1]); return 1;
    case OP_MUL: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); emit(b, "(%s * %s)", x[0], x[1]); return 1;
    case OP_MAD: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); src_comp(s, dm, &in->s[2], comp, x[2], sizeof x[2]); emit(b, "(%s * %s + %s)", x[0], x[1], x[2]); return 1;
    case OP_DP3: src_sub(s, dm, &in->s[0], 3, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], 3, x[1], sizeof x[1]); emit(b, "dot(%s, %s)", x[0], x[1]); return 1;
    case OP_DP4: src_expr(s, dm, &in->s[0], 0, x[0], sizeof x[0]); src_expr(s, dm, &in->s[1], 0, x[1], sizeof x[1]); emit(b, "dot(%s, %s)", x[0], x[1]); return 1;
    case OP_DP2ADD: src_sub(s, dm, &in->s[0], 2, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], 2, x[1], sizeof x[1]); src_comp(s, dm, &in->s[2], 0, x[2], sizeof x[2]); emit(b, "(dot(%s, %s) + %s)", x[0], x[1], x[2]); return 1;
    case OP_MIN: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); emit(b, "min(%s, %s)", x[0], x[1]); return 1;
    case OP_MAX: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); emit(b, "max(%s, %s)", x[0], x[1]); return 1;
    case OP_SLT: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); emit(b, "select(0.0, 1.0, %s < %s)", x[0], x[1]); return 1;
    case OP_SGE: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); emit(b, "select(0.0, 1.0, %s >= %s)", x[0], x[1]); return 1;
    case OP_RCP: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "d3d_rcp(%s)", x[0]); return 1;
    case OP_RSQ: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "d3d_rsq(%s)", x[0]); return 1;
    case OP_EXP: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "exp2(%s)", x[0]); return 1;
    case OP_LOG: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "d3d_log(%s)", x[0]); return 1;
    case OP_POW: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], sc, x[1], sizeof x[1]); emit(b, "d3d_pow(%s, %s)", x[0], x[1]); return 1;
    case OP_SGN: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); emit(b, "sign(%s)", x[0]); return 1;
    case OP_ABS: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); emit(b, "abs(%s)", x[0]); return 1;
    case OP_LRP: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); src_comp(s, dm, &in->s[2], comp, x[2], sizeof x[2]); emit(b, "mix(%s, %s, %s)", x[2], x[1], x[0]); return 1;
    case OP_FRC: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); emit(b, "fract(%s)", x[0]); return 1;
    case OP_CND: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); src_comp(s, dm, &in->s[2], comp, x[2], sizeof x[2]); emit(b, "select(%s, %s, %s > 0.5)", x[2], x[1], x[0]); return 1;
    case OP_CMP: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], comp, x[1], sizeof x[1]); src_comp(s, dm, &in->s[2], comp, x[2], sizeof x[2]); emit(b, "select(%s, %s, %s >= 0.0)", x[2], x[1], x[0]); return 1;
    case OP_DSX: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); emit(b, "dpdx(%s)", x[0]); return 1;
    case OP_DSY: src_comp(s, dm, &in->s[0], comp, x[0], sizeof x[0]); emit(b, "dpdy(%s)", x[0]); return 1;
    case OP_TEX: case OP_TEXLDL: {
        int sidx = in->s[1].num & 0xf;
        if (!(s->cmp_mask >> sidx & 1)) return 0;
        char smp[2048], uv[640], ref[640];
        if (in->op == OP_TEXLDL) {
            src_sub(s, dm, &in->s[0], 2, x[0], sizeof x[0]);
            src_comp(s, dm, &in->s[0], 2, x[1], sizeof x[1]);
            fmt(smp, sizeof smp, "textureSampleCompareLevel(x%d, s%d, %s, %s)", sidx, sidx, x[0], x[1]);
            fmt(uv, sizeof uv, "%s", x[0]); fmt(ref, sizeof ref, "%s", x[1]);
        } else if (in->ctl == 1) {
            if (proj_var) {
                fmt(smp, sizeof smp, "textureSampleCompare(x%d, s%d, %s.xy, %s.z)", sidx, sidx, proj_var, proj_var);
                fmt(uv, sizeof uv, "%s.xy", proj_var); fmt(ref, sizeof ref, "%s.z", proj_var);
            } else {
                src_expr(s, dm, &in->s[0], 0, x[0], sizeof x[0]);
                fmt(smp, sizeof smp, "textureSampleCompare(x%d, s%d, d3d_proj(%s), d3d_projz(%s))", sidx, sidx, x[0], x[0]);
                fmt(uv, sizeof uv, "d3d_proj(%s)", x[0]); fmt(ref, sizeof ref, "d3d_projz(%s)", x[0]);
            }
        } else {
            src_sub(s, dm, &in->s[0], 2, x[0], sizeof x[0]);
            src_comp(s, dm, &in->s[0], 2, x[1], sizeof x[1]);
            fmt(smp, sizeof smp, "textureSampleCompare(x%d, s%d, %s, %s)", sidx, sidx, x[0], x[1]);
            fmt(uv, sizeof uv, "%s", x[0]); fmt(ref, sizeof ref, "%s", x[1]);
        }
        emit_tex(s, b, sidx, smp, uv, ref);
        return 1;
    }
    default: return 0;
    }
}

// Emit narrow vec2f/vec3f expression for masks 0x3 (.xy) and 0x7 (.xyz): avoids computing discarded 4th/3rd channels.
static int op_narrow_expr(const Sm3 *s, const int16_t *dm, const Sm3Ins *in, int nc, Buf *b) {
    char x[3][420];
    int sc = s->major == 1 ? 3 : 0;
    const char *vt = nc == 2 ? "vec2f" : "vec3f";
    switch (in->op) {
    case OP_MOV: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); emit(b, "%s", x[0]); return 1;
    case OP_ADD: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); emit(b, "(%s + %s)", x[0], x[1]); return 1;
    case OP_SUB: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); emit(b, "(%s - %s)", x[0], x[1]); return 1;
    case OP_MUL: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); emit(b, "(%s * %s)", x[0], x[1]); return 1;
    case OP_MAD: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); src_sub(s, dm, &in->s[2], nc, x[2], sizeof x[2]); emit(b, "(%s * %s + %s)", x[0], x[1], x[2]); return 1;
    case OP_MIN: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); emit(b, "min(%s, %s)", x[0], x[1]); return 1;
    case OP_MAX: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); emit(b, "max(%s, %s)", x[0], x[1]); return 1;
    case OP_SLT: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); emit(b, "select(%s(0.0), %s(1.0), %s < %s)", vt, vt, x[0], x[1]); return 1;
    case OP_SGE: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); emit(b, "select(%s(0.0), %s(1.0), %s >= %s)", vt, vt, x[0], x[1]); return 1;
    case OP_SGN: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); emit(b, "sign(%s)", x[0]); return 1;
    case OP_ABS: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); emit(b, "abs(%s)", x[0]); return 1;
    case OP_LRP: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); src_sub(s, dm, &in->s[2], nc, x[2], sizeof x[2]); emit(b, "mix(%s, %s, %s)", x[2], x[1], x[0]); return 1;
    case OP_FRC: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); emit(b, "fract(%s)", x[0]); return 1;
    case OP_CND: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); src_sub(s, dm, &in->s[2], nc, x[2], sizeof x[2]); emit(b, "select(%s, %s, %s > %s(0.5))", x[2], x[1], x[0], vt); return 1;
    case OP_CMP: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], nc, x[1], sizeof x[1]); src_sub(s, dm, &in->s[2], nc, x[2], sizeof x[2]); emit(b, "select(%s, %s, %s >= %s(0.0))", x[2], x[1], x[0], vt); return 1;
    case OP_DSX: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); emit(b, "dpdx(%s)", x[0]); return 1;
    case OP_DSY: src_sub(s, dm, &in->s[0], nc, x[0], sizeof x[0]); emit(b, "dpdy(%s)", x[0]); return 1;
    case OP_DP3: src_sub(s, dm, &in->s[0], 3, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], 3, x[1], sizeof x[1]); emit(b, "%s(dot(%s, %s))", vt, x[0], x[1]); return 1;
    case OP_DP4: src_expr(s, dm, &in->s[0], 0, x[0], sizeof x[0]); src_expr(s, dm, &in->s[1], 0, x[1], sizeof x[1]); emit(b, "%s(dot(%s, %s))", vt, x[0], x[1]); return 1;
    case OP_DP2ADD: src_sub(s, dm, &in->s[0], 2, x[0], sizeof x[0]); src_sub(s, dm, &in->s[1], 2, x[1], sizeof x[1]); src_comp(s, dm, &in->s[2], 0, x[2], sizeof x[2]); emit(b, "%s(dot(%s, %s) + %s)", vt, x[0], x[1], x[2]); return 1;
    case OP_RCP: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "%s(d3d_rcp(%s))", vt, x[0]); return 1;
    case OP_RSQ: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "%s(d3d_rsq(%s))", vt, x[0]); return 1;
    case OP_EXP: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "%s(exp2(%s))", vt, x[0]); return 1;
    case OP_LOG: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); emit(b, "%s(d3d_log(%s))", vt, x[0]); return 1;
    case OP_POW: src_comp(s, dm, &in->s[0], sc, x[0], sizeof x[0]); src_comp(s, dm, &in->s[1], sc, x[1], sizeof x[1]); emit(b, "%s(d3d_pow(%s, %s))", vt, x[0], x[1]); return 1;
    case OP_NRM:
        if (nc != 3) return 0;
        src_sub(s, dm, &in->s[0], 3, x[0], sizeof x[0]);
        emit(b, "(%s * d3d_rsq(dot(%s, %s)))", x[0], x[0], x[0]);
        return 1;
    case OP_CRS:
        if (nc != 3) return 0;
        src_sub(s, dm, &in->s[0], 3, x[0], sizeof x[0]);
        src_sub(s, dm, &in->s[1], 3, x[1], sizeof x[1]);
        emit(b, "cross(%s, %s)", x[0], x[1]);
        return 1;
    default: return 0;
    }
}

enum {
    H_RCP = 1 << 0, H_RSQ = 1 << 1, H_LOG = 1 << 2, H_POW = 1 << 3,
    H_PROJ = 1 << 4, H_PROJZ = 1 << 5, H_EXPP = 1 << 6, H_LOGP = 1 << 7,
    H_LIT = 1 << 8, H_CMP = 1 << 9, H_PROJ3 = 1 << 10,
};

static void emit_helpers(Buf *b, uint32_t hm) {
    if (hm & H_RCP) emit(b, "fn d3d_rcp(x: f32) -> f32 { return select(select(1.0 / x, 3.4028234e38, x == 0.0), 1.0, x == 1.0); }\n");
    if (hm & H_RSQ) emit(b, "fn d3d_rsq(x0: f32) -> f32 { let x = abs(x0); return select(select(inverseSqrt(x), 3.4028234e38, x == 0.0), 1.0, x == 1.0); }\n");
    if (hm & H_LOG) emit(b, "fn d3d_log(x: f32) -> f32 { let a = abs(x); return select(log2(select(a, 1.0, a == 0.0)), -3.4028234e38, a == 0.0); }\n");
    if (hm & H_POW) emit(b, "fn d3d_pow(x: f32, y: f32) -> f32 { let a = abs(x); return select(pow(select(a, 1.0, a == 0.0), y), select(0.0, 1.0, y == 0.0), a == 0.0); }\n");
    if (hm & H_PROJ) emit(b, "fn d3d_proj(p: vec4f) -> vec2f { let d = select(1.0, p.w, abs(p.w) > 1e-20); return p.xy / d; }\n");
    if (hm & H_PROJZ) emit(b, "fn d3d_projz(p: vec4f) -> f32 { let d = select(1.0, p.w, abs(p.w) > 1e-20); return p.z / d; }\n");
    if (hm & H_PROJ3) emit(b, "fn d3d_proj3(p: vec4f) -> vec3f { let d = select(1.0, p.w, abs(p.w) > 1e-20); return p.xyz / d; }\n");
    if (hm & H_EXPP) emit(b, "fn d3d_expp(w: f32) -> vec4f { let v = floor(w); return vec4f(exp2(v), w - v, bitcast<f32>(bitcast<u32>(exp2(w)) & 0xffffff00u), 1.0); }\n");
    if (hm & H_LOGP) emit(b, "fn d3d_logp(w: f32) -> vec4f { let v = abs(w); if (v == 0.0) { return vec4f(-3.4028234e38, 1.0, -3.4028234e38, 1.0); }"
                             " let b = bitcast<u32>(v); return vec4f(f32(i32(b >> 23u) - 127), bitcast<f32>((b & 0x7fffffu) | 0x3f800000u),"
                             " bitcast<f32>(bitcast<u32>(log2(v)) & 0xffffff00u), 1.0); }\n");
    if (hm & H_LIT) emit(b, "fn d3d_lit(s: vec4f) -> vec4f { var d = vec4f(1.0, 0.0, 0.0, 1.0); let p = clamp(s.w, -127.9961, 127.9961);"
                            " if (s.x > 0.0) { d.y = s.x; if (s.y > 0.0) { d.z = pow(s.y, p); } } return d; }\n");
    if (hm & H_CMP) emit(b, "fn d3d_cmp(f: u32, a: f32, r: f32) -> bool { switch f { case 1u: { return false; } case 2u: { return a < r; }"
                            " case 3u: { return a == r; } case 4u: { return a <= r; } case 5u: { return a > r; } case 6u: { return a != r; }"
                            " case 7u: { return a >= r; } default: { return true; } } }\n");
}

static void write_result(const Sm3 *s, const Sm3Ins *in, const char *val, const char *ind, Buf *b) {
    char d[64];
    int scal = 0;
    dst_name(s, &in->d, d, sizeof d, &scal);
    if (in->d.type == 3 && !s->ps) {
        if (in->op == OP_MOVA) {
            if (in->d.mask == 0xf) emit(b, "%sa0 = %s;\n", ind, val);
            else for (int k = 0; k < 4; k++) if (in->d.mask >> k & 1) emit(b, "%sa0.%c = (%s).%c;\n", ind, SW[k], val, SW[k]);
        } else {
            emit(b, "%sa0 = vec4i(i32(floor((%s).x + 0.5)));\n", ind, val);
        }
        return;
    }
    if (scal) { emit(b, "%s%s = (%s).x;\n", ind, d, val); return; }
    if (in->d.mask == 0xf) { emit(b, "%s%s = %s;\n", ind, d, val); return; }
    if (!in->d.mask) return;
    // WGSL has no multi-component swizzle assignment: a write mask becomes a whole-vector merge.
    int nm = 0, one = 0;
    for (int k = 0; k < 4; k++) if (in->d.mask >> k & 1) { nm++; one = k; }
    if (nm == 1) { emit(b, "%s%s.%c = (%s).%c;\n", ind, d, SW[one], val, SW[one]); return; }
    emit(b, "%s%s = vec4f(", ind, d);
    int first = 1;
    for (int k = 0; k < 4;) {
        int m = (in->d.mask >> k) & 1;
        int k2 = k + 1;
        while (k2 < 4 && (((in->d.mask >> k2) & 1) == m)) k2++;
        emit(b, "%s%s%s%s.", first ? "" : ", ", m ? "(" : "", m ? val : d, m ? ")" : "");
        for (int j = k; j < k2; j++) emit(b, "%c", SW[j]);
        first = 0;
        k = k2;
    }
    emit(b, ");\n");
}

static int mask_is_contiguous(int mask) {
    return mask == 0x3 || mask == 0x6 || mask == 0x7 || mask == 0xc || mask == 0xe || mask == 0xf;
}

char *sm3_wgsl(const Sm3 *s) { return sm3_wgsl_var(s, 0, NULL, 0); }
char *sm3_wgsl_cmp(const Sm3 *s, uint16_t cmp_mask) { return sm3_wgsl_var(s, cmp_mask, NULL, 0); }

char *sm3_wgsl_var(const Sm3 *s0, uint16_t cmp_mask, const Sm3Border *bd, int clip) {
    Sm3 sv = *s0;
    sv.cmp_mask = s0->ps ? cmp_mask & s0->tex_used : 0;
    sv.bord_u = sv.bord_v = sv.bord_lin = sv.swz_r1 = sv.swz_rg1 = 0;
    if (bd && s0->ps) {
        sv.swz_r1 = bd->r1 & s0->tex_used;
        sv.swz_rg1 = bd->rg1 & s0->tex_used;
        if (s0->major >= 2) {
            uint16_t m2 = 0;                                   // 2D stages (cube and volume keep the clamp)
            for (int k = 0; k < 16; k++)
                if ((s0->tex_used >> k & 1) && !(s0->cube_used >> k & 1) && s0->samp_type[k] != 3 && s0->samp_type[k] != 4) m2 |= (uint16_t)(1u << k);
            sv.bord_u = bd->u & m2; sv.bord_v = bd->v & m2; sv.bord_lin = bd->lin & (sv.bord_u | sv.bord_v);
            memcpy(sv.bord_col, bd->col, sizeof sv.bord_col);
        }
    }
    const Sm3 *s = &sv;

    // Pre-pass: exact usage of helpers, uniform constants, canonicalized def literals, temp registers, and special regs.
    uint32_t hmask = s->ps && (clip & 2) ? H_CMP : 0;  // alpha test lives only in the variant that needs it
    uint32_t r_used = (s->ps && s->major == 1) ? 1u : 0u;
    uint32_t t_used = 0;
    int16_t def_map[256];
    for (int k = 0; k < 256; k++) def_map[k] = -1;
    float def_vals[256][4];
    int n_defs = 0, rel_const = 0;
    int const_max = -1, uses_a0 = 0, uses_fogv = 0, uses_ptsv = 0;
    int clim = s->ps ? GPU_NPC - 1 : GPU_NVC - 1;
    for (int i = 0; i < s->n; i++) {
        const Sm3Ins *in = &s->ins[i];
        if (in->op == OP_DCL || in->op == OP_DEF || in->op == OP_DEFI || in->op == OP_NOP || in->op == OP_PHASE) continue;
        if (in->has_dst) {
            if (in->d.type == R_TEMP && in->d.num < 32) r_used |= 1u << in->d.num;
            if (in->d.type == 3 && !s->ps) uses_a0 = 1;
            if (in->d.type == 3 && s->ps && s->major == 1 && in->d.num < 4) t_used |= 1u << in->d.num;
            if (in->d.type == R_RASTOUT && in->d.num == 1) uses_fogv = 1;
            if (in->d.type == R_RASTOUT && in->d.num == 2) uses_ptsv = 1;
        }
        if (in->op == OP_TEXKILL && s->major >= 2 && in->d.type == R_TEMP && in->d.num < 32) r_used |= 1u << in->d.num;
        if (s->major == 1 && (in->op == OP_TEX || in->op == OP_TEXCOORD || in->op == OP_TEXM3x2TEX) && in->d.num < 4) t_used |= 1u << in->d.num;
        int dot, rows = mat_rows(in->op, &dot);
        for (int k = 0; k < in->nsrc; k++) {
            const Sm3Src *a = &in->s[k];
            int nrep = (rows && k == 1) ? rows : 1;
            if (a->rel) uses_a0 = 1;
            if (a->type == 3 && !s->ps) uses_a0 = 1;
            for (int r = 0; r < nrep; r++) {
                int num = a->num + r;
                if (a->type == R_TEMP && num < 32) r_used |= 1u << num;
                else if (a->type == 3 && s->ps && s->major == 1 && num < 4) t_used |= 1u << num;
                else if (a->type == R_CONST) {
                    if (a->rel) const_max = clim, rel_const = 1;
                    else if (num < 256 && s->defd[num]) {
                        if (def_map[num] < 0) {
                            int found = -1;
                            for (int j = 0; j < n_defs; j++)
                                if (memcmp(def_vals[j], s->defs[num], 16) == 0) { found = j; break; }
                            if (found >= 0) def_map[num] = (int16_t)found;
                            else { memcpy(def_vals[n_defs], s->defs[num], 16); def_map[num] = (int16_t)n_defs++; }
                        }
                    } else { int idx = num <= clim ? num : clim; if (idx > const_max) const_max = idx; }
                }
            }
        }
        switch (in->op) {
        case OP_RCP: hmask |= H_RCP; break;
        case OP_RSQ: case OP_NRM: hmask |= H_RSQ; break;
        case OP_LOG: hmask |= H_LOG; break;
        case OP_POW: hmask |= H_POW; break;
        case OP_EXPP: hmask |= H_EXPP; break;
        case OP_LOGP: hmask |= H_LOGP; break;
        case OP_LIT: hmask |= H_LIT; break;
        case OP_TEX:
            if (s->major == 1) {
                if (s->minor != 4 && (in->ctl & 1)) hmask |= H_PROJ;
            } else if (in->ctl == 1) {
                int sidx = in->s[1].num & 0xf;
                int st = s->samp_type[sidx] == 3 || (s->cube_used >> sidx & 1) ? 3 : s->samp_type[sidx] == 4 ? 4 : 2;
                if (s->cmp_mask >> sidx & 1) hmask |= H_PROJ3;
                else if (st == 2) hmask |= H_PROJ;
            }
            break;
        }
    }

    Buf b = {malloc(8192), 0, 8192};
    b.p[0] = 0;
    if (s->ps && s->uses_flow) emit(&b, "diagnostic(off, derivative_uniformity);\n");
    // host/gpu.h ABI 8/9: VS constants, PS constants and GpuMisc are three dynamic-offset windows of group 0
    if (!s->ps && const_max >= 0)
        emit(&b, "struct UC { c: array<vec4f, %d> };\n@group(0) @binding(0) var<uniform> uc: UC;\n", const_max + 1);
    if (s->ps && const_max >= 0)
        emit(&b, "struct UP { pc: array<vec4f, %d> };\n@group(0) @binding(1) var<uniform> up: UP;\n", const_max + 1);
    emit(&b, "struct UM { hp: vec4f, fogc: vec4f, af: vec4u, ar: vec4f, cp: array<vec4f, 6> };\n"
             "@group(0) @binding(2) var<uniform> um: UM;\n");
    for (int k = 0; k < n_defs; k++)
        emit(&b, "const k%d = vec4f(%.9g, %.9g, %.9g, %.9g);\n", k, def_vals[k][0], def_vals[k][1], def_vals[k][2], def_vals[k][3]);
    emit_helpers(&b, hmask);
    // D3D9: a def'd register keeps the shader's value whatever SetVertexShaderConstantF wrote there, relative reads
    // included (Mafia II's head shaders def c41..c44 as channel masks, read c[41 + a0] while the game uploads junk over them).
    if (!s->ps && rel_const && has_defs(s)) {
        emit(&b, "fn d3d_rc(i: i32) -> vec4f {\n  switch i {\n");
        for (int k = 0; k < 256; k++)
            if (s->defd[k])
                emit(&b, "    case %d: { return vec4f(%.9g, %.9g, %.9g, %.9g); }\n",
                     k, s->defs[k][0], s->defs[k][1], s->defs[k][2], s->defs[k][3]);
        emit(&b, "    default: { return uc.c[i]; }\n  }\n}\n");
    }
    // The game draws its colour passes with D3DCMP_EQUAL against depth written by a different vertex shader that runs
    // the same position math; without @invariant Metal compiles the two differently and whole triangles fail the test.
    emit(&b, "struct VO { @invariant @builtin(position) pos: vec4f");
    for (int k = 0; k < 10; k++) emit(&b, ", @location(%d) t%d: vec4f", k, k);
    emit(&b, ", @location(10) c0: vec4f, @location(11) c1: vec4f, @location(12) cp0: vec4f, @location(13) cp1: vec2f, @location(14) fog: f32 };\n");

    if (!s->ps) {
        emit(&b, "struct VI { @builtin(vertex_index) vid: u32");
        for (int k = 0; k < 16; k++) if (s->inputs >> k & 1) emit(&b, ", @location(%d) v%d: vec4f", k, k);
        emit(&b, " };\n@vertex fn main(i: VI) -> VO {\n  var o: VO;\n  o.fog = 1.0;\n");
        if (uses_a0) emit(&b, "  var a0 = vec4i(0);\n");
        if (uses_fogv) emit(&b, "  var fogv: f32 = 1.0;\n");
        if (uses_ptsv) emit(&b, "  var ptsv: f32 = 0.0;\n");
        for (int k = 0; k < 32; k++) if (r_used >> k & 1) emit(&b, "  var r%d = vec4f(0.0);\n", k);
    } else {
        for (int k = 0; k < GPU_STAGES; k++) {
            if (!(s->tex_used >> k & 1)) continue;
            int st = s->samp_type[k] == 3 || (s->cube_used >> k & 1) ? 3 : s->samp_type[k] == 4 ? 4 : 2;
            int cmp = s->cmp_mask >> k & 1;
            emit(&b, "@group(1) @binding(%d) var s%d: %s;\n@group(1) @binding(%d) var x%d: %s;\n",
                 2 * k, k, cmp ? "sampler_comparison" : "sampler", 2 * k + 1, k,
                 cmp ? "texture_depth_2d" : st == 3 ? "texture_cube<f32>" : st == 4 ? "texture_3d<f32>" : "texture_2d<f32>");
        }
        if (s->bord_u | s->bord_v)                         // in-texture weight of one axis: bilinear taps, point tap
            emit(&b, "fn d3d_bl(u: f32, n: f32) -> f32 { let x = u * n - 0.5; let i = floor(x); let f = x - i;"
                     " return select(0.0, 1.0 - f, i >= 0.0 && i < n) + select(0.0, f, i >= -1.0 && i < n - 1.0); }\n"
                     "fn d3d_bp(u: f32, n: f32) -> f32 { let i = floor(u * n); return select(0.0, 1.0, i >= 0.0 && i < n); }\n");
        for (int k = 0; k < GPU_STAGES; k++) {
            if (!is_bord(s, k)) continue;
            uint32_t c = s->bord_col[k];
            const char *f = s->bord_lin >> k & 1 ? "d3d_bl" : "d3d_bp";
            char wu[48] = "1.0", wv[48] = "1.0";
            if (s->bord_u >> k & 1) fmt(wu, sizeof wu, "%s(c.x, n.x)", f);
            if (s->bord_v >> k & 1) fmt(wv, sizeof wv, "%s(c.y, n.y)", f);
            emit(&b, "const d3d_bc%d = vec4f(%.9g, %.9g, %.9g, %.9g);\n", k,
                 (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0, (c >> 24) / 255.0);
            emit(&b, "fn d3d_bw%d(c: vec2f) -> f32 { let n = vec2f(textureDimensions(x%d, 0)); return %s * %s; }\n", k, k, wu, wv);
        }
        emit(&b, "@fragment fn main(i: VO%s) -> @location(0) vec4f {\n",
             s->uses_vface ? ", @builtin(front_facing) front_facing: bool" : "");
        if (s->major >= 2) emit(&b, "  var oC0 = vec4f(0.0);\n");
        if (s->major == 1) {
            for (int k = 0; k < 4; k++) if (t_used >> k & 1) emit(&b, "  var t%d = vec4f(0.0);\n", k);
        }
        for (int k = 0; k < 32; k++) if (r_used >> k & 1) emit(&b, "  var r%d = vec4f(0.0);\n", k);
    }

    int depth = 1, rep_n = 0;
    char ind[64];
    const Sm3Ins *pend = NULL;
    char pend_val[64] = "";
    Buf eb = {malloc(1024), 0, 1024};

    for (int i = 0; i < s->n; i++) {
        int nd = depth < 24 ? depth : 24;
        memset(ind, ' ', (size_t)(2 * nd));
        ind[2 * nd] = 0;
        const Sm3Ins *in = &s->ins[i];
        if (in->op == OP_DCL || in->op == OP_DEF || in->op == OP_DEFI || in->op == OP_NOP || in->op == OP_PHASE) continue;

        if (in->op == OP_IFC || in->op == OP_BREAKC) {
            static const char *const cmp_str[7] = {NULL, ">", "==", ">=", "<", "!=", "<="};
            const char *cs = (in->ctl >= 1 && in->ctl <= 6) ? cmp_str[in->ctl] : "==";
            char a[420], b2[420];
            src_comp(s, def_map, &in->s[0], 0, a, sizeof a);
            src_comp(s, def_map, &in->s[1], 0, b2, sizeof b2);
            if (in->op == OP_IFC) {
                emit(&b, "%sif (%s %s %s) {\n", ind, a, cs, b2);
                depth++;
            } else {
                emit(&b, "%sif (%s %s %s) { break; }\n", ind, a, cs, b2);
            }
            continue;
        }
        if (in->op == OP_ELSE) {
            if (depth > 1) depth--;
            memset(ind, ' ', (size_t)(2 * depth)); ind[2 * depth] = 0;
            emit(&b, "%s} else {\n", ind);
            depth++;
            continue;
        }
        if (in->op == OP_ENDIF || in->op == OP_ENDREP) {
            if (depth > 1) depth--;
            memset(ind, ' ', (size_t)(2 * depth)); ind[2 * depth] = 0;
            emit(&b, "%s}\n", ind);
            continue;
        }
        if (in->op == OP_REP) {
            int inum = in->s[0].num & 0xf;
            int cnt = s->defid[inum] ? s->defis[inum][0] : 0;
            emit(&b, "%sfor (var rep_%d: i32 = 0; rep_%d < %d; rep_%d++) {\n", ind, rep_n, rep_n, cnt, rep_n);
            rep_n++;
            depth++;
            continue;
        }
        if (in->op == OP_TEXKILL) {
            if (s->major == 1) emit(&b, "%sif (any(i.t%d.xyz < vec3f(0.0))) { discard; }\n", ind, in->d.num);
            else {
                char a[420];
                Sm3Src ks = {in->d.type, 0, {0, 1, 2, 3}, 0, 0, in->d.num};
                src_sub(s, def_map, &ks, 3, a, sizeof a);
                emit(&b, "%sif (any(%s < vec3f(0.0))) { discard; }\n", ind, a);
            }
            continue;
        }
        if (s->major == 1 && in->op == OP_TEX) {
            int k = in->d.num;
            if (s->minor == 4) {
                char srcb[64], srcw[128];
                fmt(srcb, sizeof srcb, in->s[0].type == R_TEXTURE ? "i.t%d" : "r%d", in->s[0].num);
                fmt(srcw, sizeof srcw, "%s.%c%c%c%c", srcb, SW[in->s[0].swz[0]], SW[in->s[0].swz[1]], SW[in->s[0].swz[2]], SW[in->s[0].swz[3]]);
                if (in->ctl & 2) emit(&b, "%slet q%d = textureSample(x%d, s%d, (%s).xyz);\n", ind, i, k, k, srcw);
                else if (in->s[0].mod == 9) emit(&b, "%slet q%d = textureSample(x%d, s%d, (%s).xy / (%s).z);\n", ind, i, k, k, srcw, srcw);
                else if (in->s[0].mod == 10) emit(&b, "%slet q%d = textureSample(x%d, s%d, (%s).xy / (%s).w);\n", ind, i, k, k, srcw, srcw);
                else emit(&b, "%slet q%d = textureSample(x%d, s%d, (%s).xy);\n", ind, i, k, k, srcw);
                char val[32]; fmt(val, sizeof val, "q%d", i);
                write_result(s, in, val, ind, &b);
            } else {
                if (in->ctl & 2) emit(&b, "%st%d = textureSample(x%d, s%d, i.t%d.xyz);\n", ind, k, k, k, k);
                else if (in->ctl & 1) emit(&b, "%st%d = textureSample(x%d, s%d, d3d_proj(i.t%d));\n", ind, k, k, k, k);
                else emit(&b, "%st%d = textureSample(x%d, s%d, i.t%d.xy);\n", ind, k, k, k, k);
            }
            continue;
        }
        if (s->major == 1 && in->op == OP_TEXCOORD) {
            emit(&b, "%st%d = vec4f(clamp(i.t%d.xyz, vec3f(0.0), vec3f(1.0)), 1.0);\n", ind, in->d.num, in->d.num);
            continue;
        }
        if (s->major == 1 && (in->op == OP_TEXM3x2PAD || in->op == OP_TEXM3x2TEX)) {
            char m[420];
            src_sub(s, def_map, &in->s[0], 3, m, sizeof m);
            int k = in->d.num;
            if (in->op == OP_TEXM3x2PAD) emit(&b, "%slet pu%d = dot(i.t%d.xyz, %s);\n", ind, k + 1, k, m);
            else emit(&b, "%st%d = textureSample(x%d, s%d, vec2f(pu%d, dot(i.t%d.xyz, %s)));\n", ind, k, k, k, k, k, m);
            continue;
        }

        int co_next = (i + 1 < s->n && s->ins[i + 1].coissue);
        int co_now = (in->coissue && pend != NULL);
        char dname[64];
        int scal = 0;
        dst_name(s, &in->d, dname, sizeof dname, &scal);
        int nm = 0, one = 0;
        for (int k = 0; k < 4; k++) if (in->d.mask >> k & 1) { nm++; one = k; }

        char pvar_buf[32];
        const char *proj_var = NULL;
        if (in->op == OP_TEX && s->major >= 2 && in->ctl == 1) {
            int sidx = in->s[1].num & 0xf;
            if (s->cmp_mask >> sidx & 1) {
                char px[420];
                src_expr(s, def_map, &in->s[0], 0, px, sizeof px);
                fmt(pvar_buf, sizeof pvar_buf, "pr%d", i);
                emit(&b, "%slet %s = d3d_proj3(%s);\n", ind, pvar_buf, px);
                proj_var = pvar_buf;
            }
        }

        // Direct scalar path: single-component write (or scalar dest) without coissue and not a0.
        if (!co_next && !co_now && !(in->d.type == 3 && !s->ps) && (scal || nm == 1)) {
            eb.n = 0; eb.p[0] = 0;
            if (op_scalar_expr(s, def_map, in, scal ? 0 : one, proj_var, &eb)) {
                char pre[64] = "", post[64] = "";
                if (in->op != OP_MOVA) {
                    if (s->ps && s->major == 1) { strcat(pre, "clamp("); }
                    if (in->d.sat) { strcat(pre, "clamp("); }
                    if (in->d.shift) { strcat(pre, "("); }
                    if (in->d.shift) {
                        static const char *const sf[16] = {"1.0", "2.0", "4.0", "8.0", "", "", "", "", "", "", "", "", "", "0.125", "0.25", "0.5"};
                        strcat(post, " * "); strcat(post, sf[in->d.shift]); strcat(post, ")");
                    }
                    if (in->d.sat) { strcat(post, ", 0.0, 1.0)"); }
                    if (s->ps && s->major == 1) { strcat(post, ", -8.0, 8.0)"); }
                }
                if (scal) emit(&b, "%s%s = %s%s%s;\n", ind, dname, pre, eb.p, post);
                else emit(&b, "%s%s.%c = %s%s%s;\n", ind, dname, SW[one], pre, eb.p, post);
                continue;
            }
        }

        // Narrow vector path: .xy (0x3) or .xyz (0x7) writes compute vec2f/vec3f directly instead of 4-wide vec4f.
        if (!co_next && !co_now && !scal && !(in->d.type == 3 && !s->ps) && (in->d.mask == 0x7 || in->d.mask == 0x3)) {
            int nc = in->d.mask == 0x7 ? 3 : 2;
            const char *vt = nc == 3 ? "vec3f" : "vec2f";
            eb.n = 0; eb.p[0] = 0;
            if (op_narrow_expr(s, def_map, in, nc, &eb)) {
                emit(&b, "%s%s = vec4f(", ind, dname);
                if (in->op != OP_MOVA) {
                    if (s->ps && s->major == 1) emit(&b, "clamp(");
                    if (in->d.sat) emit(&b, "clamp(");
                    if (in->d.shift) emit(&b, "(");
                }
                emit(&b, "%s", eb.p);
                if (in->op != OP_MOVA) {
                    if (in->d.shift) {
                        static const char *const sf[16] = {"1.0", "2.0", "4.0", "8.0", "", "", "", "", "", "", "", "", "", "0.125", "0.25", "0.5"};
                        emit(&b, " * %s)", sf[in->d.shift]);
                    }
                    if (in->d.sat) emit(&b, ", %s(0.0), %s(1.0))", vt, vt);
                    if (s->ps && s->major == 1) emit(&b, ", %s(-8.0), %s(8.0))", vt, vt);
                }
                emit(&b, ", %s.%s);\n", dname, nc == 3 ? "w" : "zw");
                continue;
            }
        }

        // Direct vector path: no coissue, not a0 partial/non-mova, and either full mask, 1-comp, scalar, or contiguous mask.
        if (!co_next && !co_now && !(in->d.type == 3 && !s->ps && (in->op != OP_MOVA || in->d.mask != 0xf))
            && (scal || nm == 1 || mask_is_contiguous(in->d.mask))) {
            eb.n = 0; eb.p[0] = 0;
            if (in->op != OP_MOVA) {
                if (s->ps && s->major == 1) emit(&eb, "clamp(");
                if (in->d.sat) emit(&eb, "clamp(");
                if (in->d.shift) emit(&eb, "(");
            }
            op_expr(s, def_map, in, proj_var, &eb);
            if (in->op != OP_MOVA) {
                if (in->d.shift) {
                    static const char *const sf[16] = {"1.0", "2.0", "4.0", "8.0", "", "", "", "", "", "", "", "", "", "0.125", "0.25", "0.5"};
                    emit(&eb, " * %s)", sf[in->d.shift]);
                }
                if (in->d.sat) emit(&eb, ", vec4f(0.0), vec4f(1.0))");
                if (s->ps && s->major == 1) emit(&eb, ", vec4f(-8.0), vec4f(8.0))");
            }
            write_result(s, in, eb.p, ind, &b);
            continue;
        }

        emit(&b, "%slet q%d = ", ind, i);
        op_expr(s, def_map, in, proj_var, &b);
        emit(&b, ";\n");
        char val[64];
        fmt(val, sizeof val, "q%d", i);
        if (in->op != OP_MOVA) {
            if (in->d.shift) {
                static const char *const f[16] = {"1.0", "2.0", "4.0", "8.0", "", "", "", "", "", "", "", "", "", "0.125", "0.25", "0.5"};
                emit(&b, "%slet m%d = %s * %s;\n", ind, i, val, f[in->d.shift]);
                fmt(val, sizeof val, "m%d", i);
            }
            if (in->d.sat) {
                emit(&b, "%slet n%d = clamp(%s, vec4f(0.0), vec4f(1.0));\n", ind, i, val);
                fmt(val, sizeof val, "n%d", i);
            }
            if (s->ps && s->major == 1) {
                emit(&b, "%slet p%d = clamp(%s, vec4f(-8.0), vec4f(8.0));\n", ind, i, val);
                fmt(val, sizeof val, "p%d", i);
            }
        }
        if (co_next) { pend = in; fmt(pend_val, sizeof pend_val, "%s", val); continue; }
        if (co_now) { write_result(s, pend, pend_val, ind, &b); pend = NULL; }
        write_result(s, in, val, ind, &b);
    }
    free(eb.p);

    if (!s->ps) {
        if (s->major == 1) {
            emit(&b, "  o.c0 = clamp(o.c0, vec4f(0.0), vec4f(1.0));\n  o.c1 = clamp(o.c1, vec4f(0.0), vec4f(1.0));\n");
            if (uses_fogv) emit(&b, "  o.fog = clamp(fogv, 0.0, 1.0);\n");
        }
        emit(&b, "  if (um.af.w != 0u) {\n"
                 "    o.cp0 = vec4f(dot(o.pos, um.cp[0]), dot(o.pos, um.cp[1]), dot(o.pos, um.cp[2]), dot(o.pos, um.cp[3]));\n"
                 "    o.cp1 = vec2f(dot(o.pos, um.cp[4]), dot(o.pos, um.cp[5]));\n"
                 "  } else {\n    o.cp0 = vec4f(0.0);\n    o.cp1 = vec2f(0.0);\n  }\n"
                 "  o.pos.x = o.pos.x + um.hp.x * o.pos.w;\n  o.pos.y = o.pos.y - um.hp.y * o.pos.w;\n"
                 "  o.pos.z = o.pos.z + um.hp.z * o.pos.w;\n  return o;\n}\n");       // D3DRS_DEPTHBIAS
    } else {
        emit(&b, s->major == 1 ? "  var c = clamp(r0, vec4f(0.0), vec4f(1.0));\n" : "  var c = oC0;\n");
        // An input the body names is carried per vertex even when a uniform keeps the branch dead (unnamed ones cost
        // nothing: the backend drops them at link), so fog and the clip distances are named only where they can act:
        // fixed-function fog below ps_3_0, clip planes in the variant d3d9.c asks for when they are enabled.
        if (s->major == 1) emit(&b, "  if (um.af.y != 0u) { c = vec4f(mix(um.fogc.xyz, c.xyz, clamp(i.fog, 0.0, 1.0)), c.w); }\n");
        if (clip & 1) emit(&b,
                 "  if (um.af.w != 0u && (((um.af.w & 1u) != 0u && i.cp0.x < 0.0) || ((um.af.w & 2u) != 0u && i.cp0.y < 0.0) ||"
                 " ((um.af.w & 4u) != 0u && i.cp0.z < 0.0) || ((um.af.w & 8u) != 0u && i.cp0.w < 0.0) ||"
                 " ((um.af.w & 16u) != 0u && i.cp1.x < 0.0) || ((um.af.w & 32u) != 0u && i.cp1.y < 0.0))) { discard; }\n");
        // D3DRS_ALPHATESTENABLE only in the variant d3d9.c asks for (clip bit 1): a discard anywhere in a fragment shader
        // makes Metal/Apple TBDR and most desktop drivers drop early depth / hidden-surface removal for the whole
        // pipeline, even when a uniform keeps it dead, so opaque draws must compile without it.
        if (clip & 2) emit(&b, "  if (um.af.x != 0u && !d3d_cmp(um.af.x, c.w, um.ar.x)) { discard; }\n");
        emit(&b, "  return c;\n}\n");
    }
    return b.p;
}

// ---- CPU interpreter (for gpu.c native offscreen shots) ---------------------------------------
typedef struct {
    const Sm3 *s;
    const float (*c)[4];
    float r[32][4], v[16][4], t[8][4], oc[4];
    int a0[4];
    Sm3VsOut *o;
    const Sm3VsOut *pin;
    const float *vpos;
    int killed;
} St;

static void read_src(St *e, const Sm3Src *a, int row, float out[4]) {
    static const float zero[4] = {0, 0, 0, 0};
    const float *p = zero;
    float tmp[4];
    int n = a->num + row, nconst = e->s->ps ? GPU_NPC : GPU_NVC;
    switch (a->type) {
    case R_TEMP: p = n < 32 ? e->r[n] : zero; break;
    case R_INPUT:
        if (!e->s->ps) { p = n < 16 ? e->v[n] : zero; break; }
        if (e->s->major == 1) { p = n < 2 ? e->pin->c[n] : zero; break; }
        if (n < 16 && (e->s->inputs >> n & 1)) {
            uint8_t u = e->s->in_usage[n], idx = e->s->in_index[n];
            if (u == 5 && idx < 10) p = e->pin->t[idx];
            else if (u == 10 && idx < 2) p = e->pin->c[idx];
        }
        break;
    case R_CONST:
        if (a->rel) {
            int k = e->a0[a->rel_comp] + n;
            k = k < 0 ? 0 : k >= nconst ? nconst - 1 : k;
            p = k < 256 && e->s->defd[k] ? e->s->defs[k] : e->c[k];
        } else if (n < 256 && e->s->defd[n]) p = e->s->defs[n];
        else if (n < nconst) p = e->c[n];
        break;
    case 3:
        if (e->s->ps) p = e->s->major == 1 ? e->t[n & 7] : e->pin->t[n < 10 ? n : 9];
        else { tmp[0] = tmp[1] = tmp[2] = tmp[3] = (float)e->a0[a->rel_comp]; p = tmp; }
        break;
    case R_MISCTYPE:
        if (n == 0 && e->vpos) { tmp[0] = floorf(e->vpos[0]); tmp[1] = floorf(e->vpos[1]); tmp[2] = tmp[3] = 0; p = tmp; }
        break;
    case R_CONSTINT:
        if (n < 16 && e->s->defid[n]) {
            for (int k = 0; k < 4; k++) tmp[k] = (float)e->s->defis[n][k];
            p = tmp;
        }
        break;
    }
    float w[4];
    for (int k = 0; k < 4; k++) w[k] = p[a->swz[k]];
    for (int k = 0; k < 4; k++) {
        float x = w[k];
        switch (a->mod) {
        case 1: x = -x; break;
        case 2: x = x - 0.5f; break;
        case 3: x = 0.5f - x; break;
        case 4: x = 2.f * x - 1.f; break;
        case 5: x = 1.f - 2.f * x; break;
        case 6: x = 1.f - x; break;
        case 7: x = 2.f * x; break;
        case 8: x = -2.f * x; break;
        case 11: x = fabsf(x); break;
        case 12: x = -fabsf(x); break;
        }
        out[k] = x;
    }
}

static float bits_and(float f, uint32_t m) { uint32_t u; memcpy(&u, &f, 4); u &= m; memcpy(&f, &u, 4); return f; }
static float d3d_log_f(float x) { return x == 0.f ? -3.4028234e38f : log2f(fabsf(x)); }

static void write_dst(St *e, const Sm3Ins *in, const float r[4]) {
    float *d = NULL;
    const Sm3Dst *t = &in->d;
    switch (t->type) {
    case R_TEMP: d = t->num < 32 ? e->r[t->num] : NULL; break;
    case 3:
        if (!e->s->ps) {
            if (in->op == OP_MOVA) { for (int k = 0; k < 4; k++) if (t->mask >> k & 1) e->a0[k] = (int)floorf(r[k] + 0.5f); }
            else e->a0[0] = (int)floorf(r[0] + 0.5f);
            return;
        }
        d = e->t[t->num & 7];
        break;
    case R_RASTOUT:
        if (t->num == 0) d = e->o->pos;
        else if (t->num == 1) { e->o->fog = r[0]; return; }
        break;
    case R_ATTROUT: d = e->o->c[t->num & 1]; break;
    case R_OUTPUT:
        if (!e->s->ps && e->s->major >= 3 && t->num < 16 && (e->s->out_mask >> t->num & 1)) {
            uint8_t u = e->s->out_usage[t->num], idx = e->s->out_index[t->num];
            if (u == 0 && idx == 0) d = e->o->pos;
            else if (u == 5 && idx < 10) d = e->o->t[idx];
            else if (u == 10 && idx < 2) d = e->o->c[idx];
            else if (u == 11 && idx == 0) { e->o->fog = r[0]; return; }
        } else {
            d = e->o->t[t->num < 10 ? t->num : 9];
        }
        break;
    case R_COLOROUT:
        if (t->num == 0) d = e->oc;
        break;
    }
    if (!d) return;
    for (int k = 0; k < 4; k++) if (t->mask >> k & 1) d[k] = r[k];
}

static int cmp_eval(int ctl, float a, float b) {
    switch (ctl) {
    case 1: return a > b; case 2: return a == b; case 3: return a >= b;
    case 4: return a < b; case 5: return a != b; case 6: return a <= b;
    }
    return 0;
}

static int exec_range(St *e, int start, int end, Sm3Sample sample, void *ctx, int *jumped_to);

static void exec_arith(St *e, const Sm3Ins *in, Sm3Sample sample, void *ctx, float r[4]) {
    float x[4][4];
    for (int k = 0; k < in->nsrc; k++) read_src(e, &in->s[k], 0, x[k]);
    int dot, rows = mat_rows(in->op, &dot);
    if (rows) {
        for (int i = 0; i < 4; i++) {
            r[i] = 0;
            if (i >= rows) continue;
            float m[4];
            read_src(e, &in->s[1], i, m);
            for (int k = 0; k < dot; k++) r[i] += x[0][k] * m[k];
        }
        return;
    }
    float sc = e->s->major == 1 ? x[0][3] : x[0][0], d = 0;
    switch (in->op) {
    case OP_MOV: case OP_MOVA: memcpy(r, x[0], 16); return;
    case OP_ADD: for (int k = 0; k < 4; k++) r[k] = x[0][k] + x[1][k]; return;
    case OP_SUB: for (int k = 0; k < 4; k++) r[k] = x[0][k] - x[1][k]; return;
    case OP_MUL: for (int k = 0; k < 4; k++) r[k] = x[0][k] * x[1][k]; return;
    case OP_MAD: for (int k = 0; k < 4; k++) r[k] = x[0][k] * x[1][k] + x[2][k]; return;
    case OP_DP3: d = x[0][0] * x[1][0] + x[0][1] * x[1][1] + x[0][2] * x[1][2]; break;
    case OP_DP4: d = x[0][0] * x[1][0] + x[0][1] * x[1][1] + x[0][2] * x[1][2] + x[0][3] * x[1][3]; break;
    case OP_DP2ADD: d = x[0][0] * x[1][0] + x[0][1] * x[1][1] + x[2][0]; break;
    case OP_MIN: for (int k = 0; k < 4; k++) r[k] = x[0][k] < x[1][k] ? x[0][k] : x[1][k]; return;
    case OP_MAX: for (int k = 0; k < 4; k++) r[k] = x[0][k] > x[1][k] ? x[0][k] : x[1][k]; return;
    case OP_SLT: for (int k = 0; k < 4; k++) r[k] = x[0][k] < x[1][k] ? 1.f : 0.f; return;
    case OP_SGE: for (int k = 0; k < 4; k++) r[k] = x[0][k] >= x[1][k] ? 1.f : 0.f; return;
    case OP_RCP: d = sc == 1.f ? 1.f : sc == 0.f ? 3.4028234e38f : 1.f / sc; break;
    case OP_RSQ: { float a = fabsf(sc); d = a == 1.f ? 1.f : a == 0.f ? 3.4028234e38f : 1.f / sqrtf(a); break; }
    case OP_EXP: d = exp2f(sc); break;
    case OP_LOG: d = d3d_log_f(sc); break;
    case OP_POW: { float a = fabsf(sc), b = e->s->major == 1 ? x[1][3] : x[1][0]; d = a == 0.f ? (b == 0.f ? 1.f : 0.f) : powf(a, b); break; }
    case OP_CRS:
        r[0] = x[0][1] * x[1][2] - x[0][2] * x[1][1];
        r[1] = x[0][2] * x[1][0] - x[0][0] * x[1][2];
        r[2] = x[0][0] * x[1][1] - x[0][1] * x[1][0];
        r[3] = 0; return;
    case OP_SGN: for (int k = 0; k < 4; k++) r[k] = x[0][k] > 0 ? 1.f : x[0][k] < 0 ? -1.f : 0.f; return;
    case OP_ABS: for (int k = 0; k < 4; k++) r[k] = fabsf(x[0][k]); return;
    case OP_NRM: {
        float l = x[0][0]*x[0][0] + x[0][1]*x[0][1] + x[0][2]*x[0][2];
        float inv = l == 0.f ? 3.4028234e38f : 1.f / sqrtf(l);
        r[0] = x[0][0]*inv; r[1] = x[0][1]*inv; r[2] = x[0][2]*inv; r[3] = 0; return;
    }
    case OP_SINCOS: r[0] = cosf(sc); r[1] = sinf(sc); r[2] = r[3] = 0; return;
    case OP_EXPP: { float v = floorf(x[0][3]); r[0] = exp2f(v); r[1] = x[0][3] - v; r[2] = bits_and(exp2f(x[0][3]), 0xffffff00u); r[3] = 1; return; }
    case OP_LOGP: {
        float v = fabsf(x[0][3]);
        if (v == 0.f) { r[0] = r[2] = -3.4028234e38f; r[1] = r[3] = 1; return; }
        uint32_t u; memcpy(&u, &v, 4);
        r[0] = (float)((int)(u >> 23) - 127);
        u = (u & 0x7fffffu) | 0x3f800000u; memcpy(&r[1], &u, 4);
        r[2] = bits_and(log2f(v), 0xffffff00u); r[3] = 1;
        return;
    }
    case OP_LIT: {
        float p = x[0][3] < -127.9961f ? -127.9961f : x[0][3] > 127.9961f ? 127.9961f : x[0][3];
        r[0] = 1; r[1] = r[2] = 0; r[3] = 1;
        if (x[0][0] > 0) { r[1] = x[0][0]; if (x[0][1] > 0) r[2] = powf(x[0][1], p); }
        return;
    }
    case OP_DST: r[0] = 1; r[1] = x[0][1] * x[1][1]; r[2] = x[0][2]; r[3] = x[1][3]; return;
    case OP_LRP: for (int k = 0; k < 4; k++) r[k] = x[2][k] + x[0][k] * (x[1][k] - x[2][k]); return;
    case OP_FRC: for (int k = 0; k < 4; k++) r[k] = x[0][k] - floorf(x[0][k]); return;
    case OP_CND: for (int k = 0; k < 4; k++) r[k] = x[0][k] > 0.5f ? x[1][k] : x[2][k]; return;
    case OP_CMP: for (int k = 0; k < 4; k++) r[k] = x[0][k] >= 0.f ? x[1][k] : x[2][k]; return;
    case OP_DSX: case OP_DSY: memset(r, 0, 16); return;
    case OP_TEX: case OP_TEXLDL: {
        int sidx = in->s[1].num & 0xf;
        float uvw[3] = {x[0][0], x[0][1], x[0][2]};
        int is_cube = (e->s->cube_used >> sidx) & 1;
        if (in->op == OP_TEX && in->ctl == 1) {
            float q = fabsf(x[0][3]) > 1e-20f ? 1.f / x[0][3] : 1.f;
            uvw[0] *= q; uvw[1] *= q;
        }
        float lod = (in->op == OP_TEXLDL) ? x[0][3] : 0.f;
        if (sample) sample(ctx, sidx, uvw, lod, is_cube, r);
        else memset(r, 0, 16);
        return;
    }
    }
    r[0] = r[1] = r[2] = r[3] = d;
}

static int find_matching(const Sm3 *s, int i, int *else_idx, int *end_idx) {
    int depth = 1, op = s->ins[i].op;
    if (else_idx) *else_idx = -1;
    for (int j = i + 1; j < s->n; j++) {
        int o = s->ins[j].op;
        if (op == OP_IFC) {
            if (o == OP_IFC || o == OP_IF) depth++;
            else if (o == OP_ELSE && depth == 1 && else_idx) *else_idx = j;
            else if (o == OP_ENDIF && --depth == 0) { *end_idx = j; return 0; }
        } else if (op == OP_REP) {
            if (o == OP_REP) depth++;
            else if (o == OP_ENDREP && --depth == 0) { *end_idx = j; return 0; }
        }
    }
    return -1;
}

static int exec_range(St *e, int start, int end, Sm3Sample sample, void *ctx, int *broke) {
    float pr[4], pad_u = 0;
    const Sm3Ins *pin_ins = NULL;
    for (int i = start; i < end; i++) {
        const Sm3Ins *in = &e->s->ins[i];
        if (in->op == OP_DCL || in->op == OP_DEF || in->op == OP_DEFI || in->op == OP_NOP || in->op == OP_PHASE) continue;
        if (in->op == OP_IFC) {
            int el = -1, en = end;
            find_matching(e->s, i, &el, &en);
            float a[4], b[4];
            read_src(e, &in->s[0], 0, a);
            read_src(e, &in->s[1], 0, b);
            int brk = 0;
            if (cmp_eval(in->ctl, a[0], b[0])) {
                if (!exec_range(e, i + 1, el >= 0 ? el : en, sample, ctx, &brk)) return 0;
            } else if (el >= 0) {
                if (!exec_range(e, el + 1, en, sample, ctx, &brk)) return 0;
            }
            if (brk) { if (broke) *broke = 1; return 1; }
            i = en;
            continue;
        }
        if (in->op == OP_REP) {
            int en = end;
            find_matching(e->s, i, NULL, &en);
            int inum = in->s[0].num & 0xf;
            int cnt = e->s->defid[inum] ? e->s->defis[inum][0] : 0;
            for (int r = 0; r < cnt; r++) {
                int brk = 0;
                if (!exec_range(e, i + 1, en, sample, ctx, &brk)) return 0;
                if (brk) break;
            }
            i = en;
            continue;
        }
        if (in->op == OP_BREAKC) {
            float a[4], b[4];
            read_src(e, &in->s[0], 0, a);
            read_src(e, &in->s[1], 0, b);
            if (cmp_eval(in->ctl, a[0], b[0])) { if (broke) *broke = 1; return 1; }
            continue;
        }
        if (in->op == OP_TEXKILL) {
            if (e->s->major == 1) {
                const float *t = e->pin->t[in->d.num];
                if (t[0] < 0 || t[1] < 0 || t[2] < 0) return 0;
            } else {
                float a[4];
                Sm3Src ks = {in->d.type, 0, {0, 1, 2, 3}, 0, 0, in->d.num};
                read_src(e, &ks, 0, a);
                if (a[0] < 0 || a[1] < 0 || a[2] < 0) return 0;
            }
            continue;
        }
        if (e->s->major == 1 && in->op == OP_TEX) {
            int k = in->d.num;
            if (e->s->minor == 4) {
                const float *p = in->s[0].type == R_TEXTURE ? e->pin->t[in->s[0].num] : e->r[in->s[0].num];
                float w[4];
                for (int j = 0; j < 4; j++) w[j] = p[in->s[0].swz[j]];
                float q = !(in->ctl & 2) ? ((in->s[0].mod == 9 && w[2] != 0) ? 1.f / w[2] : (in->s[0].mod == 10 && w[3] != 0) ? 1.f / w[3] : 1.f) : 1.f;
                float uvw[3] = {w[0] * q, w[1] * q, w[2]};
                float res[4] = {0};
                if (sample) sample(ctx, k, uvw, 0.f, (in->ctl & 2) != 0, res);
                write_dst(e, in, res);
            } else {
                const float *t = e->pin->t[k];
                float q = !(in->ctl & 2) && (in->ctl & 1) && t[3] != 0 ? 1.f / t[3] : 1.f;
                float uvw[3] = {t[0] * q, t[1] * q, t[2]};
                if (sample) sample(ctx, k, uvw, 0.f, (in->ctl & 2) != 0, e->t[k]);
            }
            continue;
        }
        if (e->s->major == 1 && in->op == OP_TEXCOORD) {
            for (int k = 0; k < 3; k++) { float v = e->pin->t[in->d.num][k]; e->t[in->d.num][k] = v < 0 ? 0 : v > 1 ? 1 : v; }
            e->t[in->d.num][3] = 1;
            continue;
        }
        if (e->s->major == 1 && (in->op == OP_TEXM3x2PAD || in->op == OP_TEXM3x2TEX)) {
            float m[4];
            read_src(e, &in->s[0], 0, m);
            const float *t = e->pin->t[in->d.num];
            float d = t[0] * m[0] + t[1] * m[1] + t[2] * m[2];
            if (in->op == OP_TEXM3x2PAD) { pad_u = d; continue; }
            float uvw[3] = {pad_u, d, 0};
            if (sample) sample(ctx, in->d.num, uvw, 0.f, 0, e->t[in->d.num]);
            continue;
        }

        float r[4];
        exec_arith(e, in, sample, ctx, r);
        if (in->op != OP_MOVA) {
            static const float f[16] = {1, 2, 4, 8, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0.125f, 0.25f, 0.5f};
            for (int k = 0; k < 4; k++) {
                float x = r[k] * f[in->d.shift];
                if (in->d.sat) x = !(x > 0.f) ? 0.f : x > 1.f ? 1.f : x;
                if (e->s->ps && e->s->major == 1) x = !(x > -8.f) ? -8.f : x > 8.f ? 8.f : x;
                r[k] = x;
            }
        }
        if (i + 1 < end && e->s->ins[i + 1].coissue) { memcpy(pr, r, 16); pin_ins = in; continue; }
        if (in->coissue && pin_ins) { write_dst(e, pin_ins, pr); pin_ins = NULL; }
        write_dst(e, in, r);
    }
    return 1;
}

void sm3_run_vs(const Sm3 *s, const float (*c)[4], const float in[16][4], Sm3VsOut *o) {
    St e;
    memset(&e, 0, sizeof e);
    memset(o, 0, sizeof *o);
    o->fog = 1.f;
    e.s = s; e.c = c; e.o = o;
    memcpy(e.v, in, sizeof e.v);
    exec_range(&e, 0, s->n, NULL, NULL, NULL);
    if (s->major == 1) {
        for (int j = 0; j < 2; j++) for (int k = 0; k < 4; k++) {
            float x = o->c[j][k];
            o->c[j][k] = !(x > 0.f) ? 0.f : x > 1.f ? 1.f : x;
        }
        o->fog = !(o->fog > 0.f) ? 0.f : o->fog > 1.f ? 1.f : o->fog;
    }
}

int sm3_run_ps(const Sm3 *s, const float (*c)[4], const Sm3VsOut *in, const float vpos[2],
               Sm3Sample sample, void *ctx, float out[4]) {
    St e;
    memset(&e, 0, sizeof e);
    e.s = s; e.c = c; e.pin = in; e.vpos = vpos;
    if (!exec_range(&e, 0, s->n, sample, ctx, NULL)) return 0;
    memcpy(out, s->major == 1 ? e.r[0] : e.oc, 16);
    return 1;
}

static int implemented(int op) {
    switch (op) {
    case OP_NOP: case OP_MOV: case OP_ADD: case OP_SUB: case OP_MAD: case OP_MUL: case OP_RCP: case OP_RSQ:
    case OP_DP3: case OP_DP4: case OP_MIN: case OP_MAX: case OP_SLT: case OP_SGE: case OP_EXP: case OP_LOG:
    case OP_LIT: case OP_DST: case OP_LRP: case OP_FRC: case OP_M4x4: case OP_M4x3: case OP_M3x4: case OP_M3x3:
    case OP_M3x2: case OP_DCL: case OP_POW: case OP_CRS: case OP_SGN: case OP_ABS: case OP_NRM: case OP_SINCOS:
    case OP_REP: case OP_ENDREP: case OP_IFC: case OP_ELSE: case OP_ENDIF: case OP_BREAKC: case OP_MOVA:
    case OP_DEFI: case OP_EXPP: case OP_LOGP: case OP_CND: case OP_DEF: case OP_CMP: case OP_DP2ADD:
    case OP_DSX: case OP_DSY: case OP_TEXLDL:
        return 1;
    }
    return 0;
}

static int sm3_check(const Sm3 *s, char *err, int errn) {
    int if_d = 0, rep_d = 0;
    for (int i = 0; i < s->n; i++) {
        const Sm3Ins *in = &s->ins[i];
        if (in->op == OP_PHASE) {
            if (!s->ps || s->major != 1 || s->minor != 4) return fail(err, errn, "phase in %s_%d_%d", s->ps ? "ps" : "vs", s->major, s->minor);
            continue;
        }
        if (in->op == OP_TEX || in->op == OP_TEXCOORD) {
            if (!s->ps) return fail(err, errn, "%s in vs", opname(in->op, in->ctl));
            // texcoord is ps_1_1..ps_1_3 only (ps_1_4 spells it texcrd, SM2+ has no texcoord): SM2+ declares no t#
            // register in the WGSL below, so accepting it emits a write to an undeclared variable instead of failing
            // the way CreatePixelShader does.
            if (in->op == OP_TEXCOORD && s->major >= 2) return fail(err, errn, "texcoord in ps_%d_%d", s->major, s->minor);
            continue;
        }
        if (in->op == OP_TEXKILL) { if (!s->ps) return fail(err, errn, "texkill in vs"); continue; }
        // Stage-specific in D3D9, and the WGSL below cannot express them: a vertex shader declares no sampler/texture
        // bindings (group 1), WGSL has no vertex-stage derivatives, and a pixel shader has no address register.
        if (!s->ps && (in->op == OP_TEXLDL || in->op == OP_DSX || in->op == OP_DSY))
            return fail(err, errn, "%s in vs", opname(in->op, in->ctl));
        if (s->ps && in->op == OP_MOVA) return fail(err, errn, "mova in ps");
        if (in->op == OP_TEXM3x2PAD || in->op == OP_TEXM3x2TEX) {
            if (!s->ps || s->major != 1 || s->minor == 4) return fail(err, errn, "%s unsupported", opname(in->op, in->ctl));
            continue;
        }
        if (in->op == OP_IFC) if_d++;
        else if (in->op == OP_ENDIF) { if (--if_d < 0) return fail(err, errn, "unmatched endif"); }
        else if (in->op == OP_REP) rep_d++;
        else if (in->op == OP_ENDREP) { if (--rep_d < 0) return fail(err, errn, "unmatched endrep"); }
        if (!implemented(in->op)) return fail(err, errn, "%s_%d_%d: opcode %d not implemented", s->ps ? "ps" : "vs", s->major, s->minor, in->op);
        for (int k = 0; k < in->nsrc; k++) {
            uint8_t m = in->s[k].mod;
            if (m > 8 && m != 11 && m != 12 && !(s->major == 1 && s->minor == 4 && (m == 9 || m == 10)))
                return fail(err, errn, "source modifier %d", m);
        }
    }
    if (if_d || rep_d) return fail(err, errn, "unclosed control block (if=%d rep=%d)", if_d, rep_d);
    return 0;
}

// Content-addressed SM3 -> WGSL translation memo (exact key: tokens, cmp, border/swizzle, clip; 16 MB heap cap).
// d3d9.c translates a shader at its first draw; the ~400 a session draws with fit (the whole library, 55 MB, never did).
typedef struct MemoE { uint64_t h; uint32_t nkey; uint32_t *key; char *wgsl; } MemoE;
static MemoE *memo_t;
static uint32_t memo_cap, memo_n;
static size_t memo_bytes;
static const size_t MEMO_MAX_BYTES = 16u << 20;
static uint64_t memo_hash(const uint32_t *k, uint32_t n) {
    uint64_t h = 0x9e3779b97f4a7c15ull ^ n;
    for (uint32_t i = 0; i < n; i++) { h ^= k[i]; h *= 0xff51afd7ed558ccdull; h ^= h >> 32; }
    return h ? h : 1;
}
static void memo_clear(void) {
    for (uint32_t j = 0; j < memo_cap; j++) if (memo_t[j].h) { free(memo_t[j].key); free(memo_t[j].wgsl); }
    memset(memo_t, 0, memo_cap * sizeof *memo_t);
    memo_n = 0; memo_bytes = 0;
}
char *sm3_wgsl_memo(const uint32_t *tok, uint32_t n, uint16_t cmp, const Sm3Border *bd, int clip, const Sm3 *s) {
    uint32_t nk = n + 3 + (bd ? (uint32_t)(sizeof *bd + 3) / 4 : 0);
    uint32_t *key = calloc(nk, 4);
    if (!key) return sm3_wgsl_var(s, cmp, bd, clip);
    memcpy(key, tok, 4u * n);
    key[n] = cmp; key[n + 1] = (uint32_t)clip; key[n + 2] = bd ? 1u : 0u;
    if (bd) memcpy(key + n + 3, bd, sizeof *bd);
    uint64_t h = memo_hash(key, nk);
    if (memo_cap) for (uint32_t i = (uint32_t)h & (memo_cap - 1);; i = (i + 1) & (memo_cap - 1)) {
        MemoE *e = &memo_t[i];
        if (!e->h) break;
        if (e->h == h && e->nkey == nk && !memcmp(e->key, key, 4u * nk)) {
            free(key);
            size_t m = strlen(e->wgsl) + 1;
            char *out = malloc(m);
            return out ? memcpy(out, e->wgsl, m) : NULL;
        }
    }
    char *w = sm3_wgsl_var(s, cmp, bd, clip);
    if (!w) { free(key); return NULL; }
    size_t m = strlen(w) + 1, entry_bytes = 4u * nk + m;
    if (memo_bytes + entry_bytes > MEMO_MAX_BYTES && memo_cap) memo_clear();
    if ((memo_n + 1) * 2 > memo_cap) {
        uint32_t nc = memo_cap ? memo_cap * 2 : 4096;
        MemoE *nt = calloc(nc, sizeof *nt);
        if (!nt) { free(key); return w; }
        for (uint32_t j = 0; j < memo_cap; j++) if (memo_t[j].h)
            for (uint32_t i = (uint32_t)memo_t[j].h & (nc - 1);; i = (i + 1) & (nc - 1)) if (!nt[i].h) { nt[i] = memo_t[j]; break; }
        free(memo_t); memo_t = nt; memo_cap = nc;
    }
    char *keep = malloc(m);
    if (!keep) { free(key); return w; }
    memcpy(keep, w, m);
    for (uint32_t i = (uint32_t)h & (memo_cap - 1);; i = (i + 1) & (memo_cap - 1))
        if (!memo_t[i].h) { memo_t[i] = (MemoE){h, nk, key, keep}; memo_n++; memo_bytes += entry_bytes; break; }
    return w;
}
