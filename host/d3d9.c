// Direct3D 9 for Mafia II (PC demo): Direct3DCreate9 and the whole IDirect3D9 COM object graph over the GPU mailbox
// (host/gpu.h) and the SM3 translator (host/sm3.h). Every method of every interface d3d9.h declares is implemented;
// the ones the game's binary calls are listed by tools/gpu/d3d9_census.py (static) and logged on first use ("d3d9:
// first <method>", runtime). Base: RE-NFSU host/d3d9.c (COM graph) and payne2-RE (mailbox). Semantics follow the
// D3D9 documentation and Wine's d3d9/wined3d where the documentation is silent.
#include <stdatomic.h>
#include <time.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif
#include <strings.h>
#ifdef __EMSCRIPTEN__
#include <emscripten/threading.h>
#else
#include <sched.h>
#endif
#include <stddef.h>
#include "host.h"
#include "gpu.h"
#include "sm3.h"

// Dedicated D3D9 mutex (lock order strictly gm -> d3d9_mu): hot IDirect3DDevice9 state-setters and draws take only
// d3d9_mu in call_host_par (bypassing global GIL gm contention with Main/PhysX/Audio threads).
_Atomic uint32_t d3d9_mu;
__thread int d3d9_depth;
void d3d9_wake_waiter(void) {
#ifdef __EMSCRIPTEN__
    emscripten_futex_wake((void *)&d3d9_mu, 1);
#endif
}
_Atomic int d3d9_recording_flag;
_Atomic int d3d9_has_ps;
void d3d9_lock(void) {
    if (!rn_par) return;
    if (d3d9_depth++) return;
    uint32_t expected = 0;
    if (__builtin_expect(__c11_atomic_compare_exchange_strong(&d3d9_mu, &expected, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED), 1)) return;
    for (int sp = 0; sp < 64; sp++) {
        expected = 0;
        if (__c11_atomic_compare_exchange_weak(&d3d9_mu, &expected, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    }
    for (;;) {
        if (__c11_atomic_exchange(&d3d9_mu, 2, __ATOMIC_ACQUIRE) == 0) return;
#ifdef __EMSCRIPTEN__
        emscripten_futex_wait((void *)&d3d9_mu, 2, 100.0);
#else
        sched_yield();
#endif
    }
}
void d3d9_unlock(void) {
    if (!rn_par) return;
    if (--d3d9_depth > 0) return;
    if (__builtin_expect(__c11_atomic_exchange(&d3d9_mu, 0, __ATOMIC_RELEASE) == 2, 0)) {
#ifdef __EMSCRIPTEN__
        emscripten_futex_wake((void *)&d3d9_mu, 1);
#endif
    }
}
static int d3d9_release_all(void) {
    int d = d3d9_depth;
    if (d > 0) { d3d9_depth = 1; d3d9_unlock(); }
    return d;
}
static void d3d9_reacquire(int d) {
    if (d > 0) { d3d9_lock(); d3d9_depth = d; }
}

#define D3D_OK 0u
#define S_FALSE 1u
#define E_NOINTERFACE 0x80004002u
#define D3DERR_NOTFOUND 0x88760866u
#define D3DERR_MOREDATA 0x88760867u
#define D3DERR_NOTAVAILABLE 0x8876086au
#define D3DERR_INVALIDCALL 0x8876086cu
#define D3DERR_OUTOFVIDEOMEMORY 0x8876017cu

#define TR(...) do { if (rn_trace()) rn_log("d3d9 " __VA_ARGS__); } while (0)
#define FIRST() do { static int once_; if (!once_) { once_ = 1; rn_log("d3d9: first %s", __func__); } } while (0)

// ---- interfaces and their vtables (d3d9.h order) --------------------------------------------------
enum {
    I_D3D9, I_DEVICE, I_SURFACE, I_VOLUME, I_TEXTURE, I_VOLTEX, I_CUBE, I_VB, I_IB,
    I_SWAPCHAIN, I_DECL, I_VS, I_PS, I_SB, I_QUERY, I_N
};
#define UNK "QueryInterface", "AddRef", "Release"
#define RES UNK, "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData", "SetPriority", "GetPriority", "PreLoad", "GetType"
#define BASETEX RES, "SetLOD", "GetLOD", "GetLevelCount", "SetAutoGenFilterType", "GetAutoGenFilterType", "GenerateMipSubLevels"
static const char *const m_d3d9[] = {
    UNK, "RegisterSoftwareDevice", "GetAdapterCount", "GetAdapterIdentifier",
    "GetAdapterModeCount", "EnumAdapterModes", "GetAdapterDisplayMode", "CheckDeviceType", "CheckDeviceFormat",
    "CheckDeviceMultiSampleType", "CheckDepthStencilMatch", "CheckDeviceFormatConversion", "GetDeviceCaps",
    "GetAdapterMonitor", "CreateDevice", 0
};
static const char *const m_device[] = {
    UNK, "TestCooperativeLevel", "GetAvailableTextureMem",
    "EvictManagedResources", "GetDirect3D", "GetDeviceCaps", "GetDisplayMode", "GetCreationParameters",
    "SetCursorProperties", "SetCursorPosition", "ShowCursor", "CreateAdditionalSwapChain", "GetSwapChain",
    "GetNumberOfSwapChains", "Reset", "Present", "GetBackBuffer", "GetRasterStatus", "SetDialogBoxMode",
    "SetGammaRamp", "GetGammaRamp", "CreateTexture", "CreateVolumeTexture", "CreateCubeTexture",
    "CreateVertexBuffer", "CreateIndexBuffer", "CreateRenderTarget", "CreateDepthStencilSurface", "UpdateSurface",
    "UpdateTexture", "GetRenderTargetData", "GetFrontBufferData", "StretchRect", "ColorFill",
    "CreateOffscreenPlainSurface", "SetRenderTarget", "GetRenderTarget", "SetDepthStencilSurface",
    "GetDepthStencilSurface", "BeginScene", "EndScene", "Clear", "SetTransform", "GetTransform",
    "MultiplyTransform", "SetViewport", "GetViewport", "SetMaterial", "GetMaterial", "SetLight", "GetLight",
    "LightEnable", "GetLightEnable", "SetClipPlane", "GetClipPlane", "SetRenderState", "GetRenderState",
    "CreateStateBlock", "BeginStateBlock", "EndStateBlock", "SetClipStatus", "GetClipStatus", "GetTexture",
    "SetTexture", "GetTextureStageState", "SetTextureStageState", "GetSamplerState", "SetSamplerState",
    "ValidateDevice", "SetPaletteEntries", "GetPaletteEntries", "SetCurrentTexturePalette",
    "GetCurrentTexturePalette", "SetScissorRect", "GetScissorRect", "SetSoftwareVertexProcessing",
    "GetSoftwareVertexProcessing", "SetNPatchMode", "GetNPatchMode", "DrawPrimitive", "DrawIndexedPrimitive",
    "DrawPrimitiveUP", "DrawIndexedPrimitiveUP", "ProcessVertices", "CreateVertexDeclaration",
    "SetVertexDeclaration", "GetVertexDeclaration", "SetFVF", "GetFVF", "CreateVertexShader", "SetVertexShader",
    "GetVertexShader", "SetVertexShaderConstantF", "GetVertexShaderConstantF", "SetVertexShaderConstantI",
    "GetVertexShaderConstantI", "SetVertexShaderConstantB", "GetVertexShaderConstantB", "SetStreamSource",
    "GetStreamSource", "SetStreamSourceFreq", "GetStreamSourceFreq", "SetIndices", "GetIndices",
    "CreatePixelShader", "SetPixelShader", "GetPixelShader", "SetPixelShaderConstantF", "GetPixelShaderConstantF",
    "SetPixelShaderConstantI", "GetPixelShaderConstantI", "SetPixelShaderConstantB", "GetPixelShaderConstantB",
    "DrawRectPatch", "DrawTriPatch", "DeletePatch", "CreateQuery", 0
};
static const char *const m_surface[] = {RES, "GetContainer", "GetDesc", "LockRect", "UnlockRect", "GetDC", "ReleaseDC", 0};
static const char *const m_volume[] = {UNK, "GetDevice", "SetPrivateData", "GetPrivateData", "FreePrivateData",
                                       "GetContainer", "GetDesc", "LockBox", "UnlockBox", 0};
static const char *const m_texture[] = {BASETEX, "GetLevelDesc", "GetSurfaceLevel", "LockRect", "UnlockRect", "AddDirtyRect", 0};
static const char *const m_voltex[] = {BASETEX, "GetLevelDesc", "GetVolumeLevel", "LockBox", "UnlockBox", "AddDirtyBox", 0};
static const char *const m_cube[] = {BASETEX, "GetLevelDesc", "GetCubeMapSurface", "LockRect", "UnlockRect", "AddDirtyRect", 0};
static const char *const m_vb[] = {RES, "Lock", "Unlock", "GetDesc", 0};
static const char *const m_swapchain[] = {UNK, "Present", "GetFrontBufferData", "GetBackBuffer", "GetRasterStatus", "GetDisplayMode", "GetDevice", "GetPresentParameters", 0};
static const char *const m_decl[] = {UNK, "GetDevice", "GetDeclaration", 0};
static const char *const m_shader[] = {UNK, "GetDevice", "GetFunction", 0};
static const char *const m_sb[] = {UNK, "GetDevice", "Capture", "Apply", 0};
static const char *const m_query[] = {UNK, "GetDevice", "GetType", "GetDataSize", "Issue", "GetData", 0};
static const char *const iface_name[I_N] = {
    "IDirect3D9", "IDirect3DDevice9", "IDirect3DSurface9", "IDirect3DVolume9",
    "IDirect3DTexture9", "IDirect3DVolumeTexture9", "IDirect3DCubeTexture9", "IDirect3DVertexBuffer9", "IDirect3DIndexBuffer9",
    "IDirect3DSwapChain9", "IDirect3DVertexDeclaration9", "IDirect3DVertexShader9", "IDirect3DPixelShader9",
    "IDirect3DStateBlock9", "IDirect3DQuery9"
};
static const char *const *const iface_methods[I_N] = {
    m_d3d9, m_device, m_surface, m_volume, m_texture, m_voltex, m_cube, m_vb, m_vb,
    m_swapchain, m_decl, m_shader, m_shader, m_sb, m_query
};
// First dword of each interface's IID (d3d9.h; tools/gpu/api_check.py compares them with a d3d9.h)
static const uint32_t iid1[I_N] = {0x81bdcbca, 0xd0223b96, 0x0cfbaf3a, 0x24f416e6, 0x85c31227, 0x2518526c,
                                   0xfff32f81, 0xb64bb1b5, 0x7c9dd65e, 0x794950f2, 0xdd13c59c, 0xefc5557e,
                                   0x6d3bdbdc, 0xb07c4fe5, 0xd9771460};
static const uint32_t iid_res = 0x05eec05d, iid_base = 0x580ca87e;   // IDirect3DResource9, IDirect3DBaseTexture9
static const uint8_t iid_unknown[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0x46};
static uint32_t vtables[I_N];

static uint32_t vtable(int i) {
    if (vtables[i]) return vtables[i];
    int n = 0;
    while (iface_methods[i][n]) n++;
    uint32_t v = guest_alloc(4u * (uint32_t)n);
    for (int k = 0; k < n; k++) {
        char name[96];
        snprintf(name, sizeof name, "%s::%s", iface_name[i], iface_methods[i][k]);
        st(g_ctx, v + 4u * (uint32_t)k, host_addr_of("d3d9.dll", name), 4);
    }
    return vtables[i] = v;
}

// ---- objects ----------------------------------------------------------------------------------------
// A COM object in guest memory is 8 bytes: vtable, object index + 1. The index + 1 is also the object's GPU id.
enum { POOL_DEFAULT, POOL_MANAGED, POOL_SYSTEMMEM, POOL_SCRATCH };
typedef struct Rec { HostFn fn; uint32_t n, a[6]; int pidx; uint32_t bytes; } Rec;
typedef struct Priv { uint8_t guid[16]; uint32_t n, flags; uint8_t *data; struct Priv *next; } Priv;
typedef struct {
    uint16_t tex_used, cube_used, const_groups, inputs;
    uint8_t samp_type[16];
    uint8_t in_usage[16], in_index[16];
    int16_t max_const, max_pc;
    uint8_t major;                      // 0: not decoded yet, SM_BAD: refused (shader_use)
    uint8_t sent;                       // the page has the base WGSL (shader_send)
} Sm3Meta;
typedef struct {
    int iface;
    uint32_t refs, guest;
    uint32_t w, h, d, fmt, usage, pool, type;
    uint32_t mem, pitch, slice, size;   // CPU copy (guest memory): surfaces, volumes, buffers
    uint32_t vram_size;                 // exact bytes charged to vram_used (0 if CPU-only)
    uint32_t container;                 // surfaces/volumes of a texture: the texture's index + 1
    uint32_t level, layer;              // their level and cube face
    uint32_t levels, level0;            // textures: level (and face) objects start at index level0
    uint32_t gpu;                       // GPU image id (targets, textures) or buffer id; 0 = CPU only
    int locked, lockable, lock_flags;
    uint32_t lock_lo, lock_hi;          // buffers: union of the ranges locked since the last Unlock
    uint8_t *shadow;                    // buffers: host copy of the bytes the GPU buffer holds in [sh_lo, sh_hi)
    uint32_t sh_lo, sh_hi;
    uint32_t wr_frame;                  // buffers: dev.frames + 1 at the last writing Unlock (0 = never written)
    uint32_t sh_miss, sh_off_until;     // buffers: diffs in a row that saved < 1/4, and the present before which no shadow
    uint32_t lock_ra;                   // return address of the last Lock (diagnostics)
    uint32_t lod, autogen, priority, fvf;
    uint32_t *blob, nblob;              // shader tokens / declaration elements
    uint16_t decl_streams;              // declarations: bitmask of streams present in elements
    Sm3Meta sm;                         // compact decoded metadata (avoids retaining ~75 KB Sm3 AST per shader)
    uint32_t var_id[8];                 // pixel shader variants (PCF, BORDER), keys in var_keys
    Rec *rec; uint32_t nrec;            // state blocks
    void *snap;                         // CreateStateBlock snapshot
    uint32_t qstate, qwant, qres;       // queries: 0 idle, 1 building, 2 issued; box.queries value that delivers qres
    Priv *priv;
    uint8_t destroyed, in_free1, in_dead_q, is_multi;
} Obj;

#define MAXOBJ (GPU_MAXID - 4096)
#define VARIANT_BASE (GPU_MAXID - 4096)
#define MAX_VARIANTS (GPU_MAXID - VARIANT_BASE)
static Obj *objs;                      // MAXOBJ entries, allocated with the first object (no 12 MB in the image)
static int nobjs, top, run_at, run_n, cursor;
static int *free1_ring;
static uint32_t free1_head, free1_tail, multi_free_runs;
static uint32_t *dead_q, ndead_q, capdead_q;
static uint32_t d3d9_reused_cnt, d3d9_destroyed_cnt;

static int slot_free(int k);
static void destroy(Obj *o);
static void drop_mem(Obj *o);
static void own_reset(Obj *o);
static int own_on(void);
static int own_can(Obj *o);
static uint8_t *own_backed;

static void free1_push(int k) {
    if (!free1_ring) free1_ring = malloc(sizeof(int) * MAXOBJ);
    if (!free1_ring || objs[k].in_free1) return;
    if (free1_tail - free1_head < (uint32_t)MAXOBJ) {
        objs[k].in_free1 = 1;
        free1_ring[free1_tail++ % MAXOBJ] = k;
    }
}
static void dead_q_push(int k) {
    if (objs[k].in_dead_q) return;
    if (ndead_q == capdead_q) {
        uint32_t nc = capdead_q ? capdead_q * 2 : 256;
        uint32_t *p = realloc(dead_q, sizeof(uint32_t) * nc);
        if (!p) return;
        dead_q = p; capdead_q = nc;
    }
    objs[k].in_dead_q = 1;
    dead_q[ndead_q++] = (uint32_t)k;
}

static int find_run(int n) {
    // O(1) FIFO-quarantined slot reuse for single-slot objects (prevents nobjs bloat and avoids fragmenting texture runs).
    if (n == 1 && free1_ring) {
        while (free1_tail - free1_head > 512u) {
            int k = free1_ring[free1_head++ % MAXOBJ];
            objs[k].in_free1 = 0;
            if (k < nobjs && slot_free(k)) { d3d9_reused_cnt++; return k; }
        }
    }
    // Reuse freed contiguous multi-slot runs (textures/cubemaps/volumes) before growing nobjs past 4096.
    if (n > 1 && multi_free_runs > 0 && nobjs >= 4096) {
        for (int tried = 0, at = cursor % nobjs; tried < nobjs; ) {
            int len = 0;
            while (len < n && at + len < nobjs && slot_free(at + len)) len++;
            if (len == n) {
                cursor = (at + n) % nobjs;
                if (multi_free_runs > 0) multi_free_runs--;
                d3d9_reused_cnt++;
                return at;
            }
            at = (at + len + 1) % nobjs;
            tried += len + 1;
        }
        multi_free_runs = 0;
    }
    if (nobjs + n <= MAXOBJ) return nobjs;
    // Near capacity: drain quarantine ring first for n == 1, then full scan.
    if (n == 1 && free1_ring) {
        while (free1_tail > free1_head) {
            int k = free1_ring[free1_head++ % MAXOBJ];
            objs[k].in_free1 = 0;
            if (k < nobjs && slot_free(k)) { d3d9_reused_cnt++; return k; }
        }
    }
    if (!nobjs) return -1;
    for (int tried = 0, at = cursor % nobjs; tried < nobjs; ) {
        int len = 0;
        while (len < n && at + len < nobjs && slot_free(at + len)) len++;
        if (len == n) { cursor = (at + n) % nobjs; d3d9_reused_cnt++; return at; }
        at = (at + len + 1) % nobjs;
        tried += len + 1;
    }
    return -1;
}
static int reserve(int n) {
    if (run_n) { rn_halt(g_ctx, "d3d9: reserve nested"); return 0; }
    int at = find_run(n);
    if (at < 0) return 0;
    run_at = at; run_n = n;
    return 1;
}

static void free_rec(Obj *o) {
    if (!o->rec) return;
    for (uint32_t i = 0; i < o->nrec; i++)
        if (o->rec[i].pidx >= 0 && o->rec[i].a[o->rec[i].pidx]) guest_free(o->rec[i].a[o->rec[i].pidx]);
    free(o->rec);
    o->rec = NULL;
    o->nrec = 0;
}
static void free_priv(Obj *o) {
    for (Priv *p = o->priv, *nx; p; p = nx) {
        nx = p->next;
        if ((p->flags & 1) && p->data && p->n >= 4) {
            uint32_t u; memcpy(&u, p->data, 4);
            uint32_t k = (g_ctx && u >= LOW && u + 8 <= g_ctx->memsz) ? ld(g_ctx, u + 4, 4) : 0;
            if (k && k <= (uint32_t)nobjs && objs[k - 1].guest == u) {
                Obj *uo = &objs[k - 1];
                if (uo->container) uo = &objs[uo->container - 1];
                if (uo->refs) uo->refs--;
            }
        }
        free(p->data);
        free(p);
    }
    o->priv = NULL;
}
// Host shadows of relocked buffers (see buf_unlock).
enum { SHADOW_FRAMES = 8, SHADOW_GAP = 256, SHADOW_RUNS = 32 };
#define SHADOW_CAP ((size_t)64 << 20)
static size_t shadow_bytes;
static void cmap_free(Obj *o);
static void obj_clear(Obj *o) {
    own_reset(o);
    if (!o->destroyed && (o->gpu || o->mem || o->levels || o->blob || o->rec || o->snap || o->priv)) destroy(o);
    drop_mem(o);
    free(o->blob); o->blob = NULL; o->nblob = 0;
    cmap_free(o);
    if (o->shadow) shadow_bytes -= o->size;
    free(o->shadow); o->shadow = NULL; o->sh_lo = o->sh_hi = 0; o->wr_frame = o->sh_miss = o->sh_off_until = 0;
    free_rec(o);
    free(o->snap); o->snap = NULL;
    memset(&o->sm, 0, sizeof o->sm);
    free_priv(o);
}
// Lifetime ring: the last 64K object creations, final Releases, slot reuses and freed CPU copies, read when a guest
// pointer is refused: a stale or overwritten pointer then names who let the object go, what took its slot, or whose
// freed buffer memory it lies in (the COM objects and the buffers' CPU copies share the guest heap).
#define LIFE_N 65536u
enum { LIFE_RELEASE = 1, LIFE_REUSE, LIFE_MEMFREE, LIFE_NEW };
static struct { uint32_t guest, ra, tid, ms, size; int iface, ev; } life[LIFE_N];
static uint32_t nlife;
static int bound(int k);
static void life_note(Ctx *c, uint32_t guest, int iface, int ev, uint32_t ra) {
    unsigned k = nlife++ & (LIFE_N - 1);
    life[k].guest = guest; life[k].iface = iface; life[k].ev = ev; life[k].ra = ra; life[k].size = 8;
    life[k].tid = c && c->fs ? ld(c, c->fs + 0x24, 4) : 0; life[k].ms = (uint32_t)(now_us() / 1000);
}
static void drop_mem(Obj *o) {
    if (!o->mem) return;
    uint32_t size = o->size ? o->size : 16;
    life_note(g_ctx, o->mem, o->iface, LIFE_MEMFREE, (uint32_t)(o - objs) + 1);
    life[(nlife - 1) & (LIFE_N - 1)].size = size;
    guest_free(o->mem); o->mem = 0;
}
static void life_dump(Ctx *c, uint32_t p) {
    uint32_t k1 = (p >= LOW && p + 8 <= c->memsz) ? ld(c, p + 4, 4) : 0;
    rn_log("d3d9: %08x holds vtable %08x index %u (nobjs %d)", p, (p >= LOW && p + 8 <= c->memsz) ? ld(c, p, 4) : 0, k1, nobjs);
    if (k1 && k1 <= (uint32_t)nobjs) {
        Obj *o = &objs[k1 - 1];
        rn_log("d3d9: slot %u now: %s guest %08x refs %u bound %d", k1, iface_name[o->iface], o->guest, o->refs, bound((int)k1 - 1));
    }
    uint32_t from = nlife > LIFE_N ? nlife - LIFE_N : 0, shown = 0;
    for (uint32_t n = from; n < nlife; n++) {
        unsigned k = n & (LIFE_N - 1);
        if (life[k].ev == LIFE_MEMFREE) {
            if (p + 8 > life[k].guest && p < life[k].guest + life[k].size && shown++ < 16)
                rn_log("d3d9: %08x lies in the freed CPU copy [%08x, +%u) of %s slot %u, t=%u ms", p, life[k].guest, life[k].size,
                       iface_name[life[k].iface], life[k].ra, life[k].ms);
            continue;
        }
        if (life[k].guest != p) continue;
        if (life[k].ev == LIFE_NEW) rn_log("d3d9: %08x created as %s, tid %x t=%u ms", p, iface_name[life[k].iface], life[k].tid, life[k].ms);
        else if (life[k].ev == LIFE_RELEASE) rn_log("d3d9: %08x last Release of %s at ra %08x tid %x t=%u ms", p, iface_name[life[k].iface], life[k].ra, life[k].tid, life[k].ms);
        else rn_log("d3d9: %08x slot reused, %s -> %s, tid %x t=%u ms", p, iface_name[life[k].iface], iface_name[life[k].ra], life[k].tid, life[k].ms);
    }
}
static uint32_t new_obj(Ctx *c, int iface) {
    if (!objs) objs = calloc(MAXOBJ, sizeof *objs);
    int k = run_n ? run_at : find_run(1);
    if (k < 0) return 0;
    if (run_n) { run_at++; run_n--; }
    if (k == nobjs) nobjs++;
    Obj *o = &objs[k];
    uint32_t g = o->guest;
    if (g && o->iface != iface) life_note(c, g, o->iface, LIFE_REUSE, iface);
    obj_clear(o);
    memset(o, 0, sizeof *o);
    if (!g) g = guest_alloc(8);
    life_note(c, g, iface, LIFE_NEW, 0);
    o->iface = iface; o->refs = 1; o->guest = g;
    top = k;
    st(c, g, vtable(iface), 4);
    st(c, g + 4, (uint32_t)k + 1, 4);
    return g;
}
static uint32_t idx(const Obj *o) { return (uint32_t)(o - objs); }
static uint32_t id_of(const Obj *o) { return idx(o) + 1; }
static Obj *obj_k(uint32_t k1) { return (k1 && k1 <= (uint32_t)nobjs) ? &objs[k1 - 1] : NULL; }
static Obj *obj_of(Ctx *c, uint32_t p, int want) {
    uint32_t k = (p >= LOW && p + 8 <= c->memsz) ? ld(c, p + 4, 4) : 0;
    if (!k || k > (uint32_t)nobjs || objs[k - 1].guest != p || (want >= 0 && objs[k - 1].iface != want)) {
        life_dump(c, p);
        rn_halt(c, "d3d9: bad %s %08x", want >= 0 ? iface_name[want] : "object", p);
        return NULL;
    }
    return &objs[k - 1];
}
// Surfaces and volumes of a texture share its reference count (D3D9: AddRef on a level is AddRef on the container).
static Obj *owner(Obj *o) { return o->container ? &objs[o->container - 1] : o; }
#define SELF(iface) FIRST(); Obj *o = obj_of(c, ARG(0), iface); if (!o) return D3DERR_INVALIDCALL

// ---- formats ----------------------------------------------------------------------------------------
enum {
    F_UNKNOWN = 0,
    F_R8G8B8 = 20, F_A8R8G8B8 = 21, F_X8R8G8B8 = 22, F_R5G6B5 = 23, F_X1R5G5B5 = 24, F_A1R5G5B5 = 25,
    F_A4R4G4B4 = 26, F_R3G3B2 = 27, F_A8 = 28, F_A8R3G3B2 = 29, F_X4R4G4B4 = 30, F_A2B10G10R10 = 31,
    F_A8B8G8R8 = 32, F_X8B8G8R8 = 33, F_G16R16 = 34, F_A2R10G10B10 = 35, F_A16B16G16R16 = 36,
    F_L8 = 50, F_A8L8 = 51, F_A4L4 = 52, F_V8U8 = 60, F_L6V5U5 = 61, F_X8L8V8U8 = 62, F_Q8W8V8U8 = 63, F_V16U16 = 64,
    F_D16_LOCKABLE = 70, F_D32 = 71, F_D15S1 = 73, F_D24S8 = 75, F_D24X8 = 77, F_D24X4S4 = 79, F_D16 = 80,
    F_D32F_LOCKABLE = 82, F_D24FS8 = 83, F_L16 = 81,
    F_INDEX16 = 101, F_INDEX32 = 102,
    F_R16F = 111, F_G16R16F = 112, F_A16B16G16R16F = 113,
    F_R32F = 114, F_G32R32F = 115, F_A32B32G32R32F = 116,
    F_DXT1 = 0x31545844, F_DXT2 = 0x32545844, F_DXT3 = 0x33545844, F_DXT4 = 0x34545844, F_DXT5 = 0x35545844,
    F_DF16 = 0x36314644, F_DF24 = 0x34324644, F_INTZ = 0x5a544e49, F_NULL = 0x4c4c554e,
};
enum { U_RENDERTARGET = 1, U_DEPTHSTENCIL = 2, U_DYNAMIC = 0x200, U_AUTOGENMIPMAP = 0x400, U_QUERY_MASK = 0xf0000 };

static int is_dxt(uint32_t f) { return f == F_DXT1 || f == F_DXT2 || f == F_DXT3 || f == F_DXT4 || f == F_DXT5; }
static int ds_fmt(uint32_t f) {
    return f == F_D24S8 || f == F_D24X8 || f == F_D16 || f == F_D16_LOCKABLE || f == F_D32 || f == F_D15S1 ||
           f == F_D24X4S4 || f == F_D24FS8 || f == F_D32F_LOCKABLE || f == F_DF16 || f == F_DF24 || f == F_INTZ;
}
static int rt_fmt(uint32_t f) {
    return f == F_A8R8G8B8 || f == F_X8R8G8B8 || f == F_R5G6B5 || f == F_X1R5G5B5 || f == F_A1R5G5B5 ||
           f == F_A16B16G16R16F || f == F_G16R16F || f == F_R16F || f == F_R32F || f == F_G32R32F ||
           f == F_A32B32G32R32F || f == F_A2R10G10B10 || f == F_A2B10G10R10 || f == F_G16R16 || f == F_A8B8G8R8 ||
           f == F_X8B8G8R8 || f == F_NULL;
}
static int tex_fmt(uint32_t f) {
    return is_dxt(f) || f == F_A8R8G8B8 || f == F_X8R8G8B8 || f == F_R5G6B5 || f == F_A1R5G5B5 || f == F_X1R5G5B5 ||
           f == F_A4R4G4B4 || f == F_X4R4G4B4 || f == F_A8 || f == F_L8 || f == F_A8L8 || f == F_L16 || f == F_V8U8 ||
           f == F_A8B8G8R8 || f == F_X8B8G8R8 || f == F_G16R16 || f == F_A2R10G10B10 || f == F_A2B10G10R10 ||
           f == F_A16B16G16R16F || f == F_G16R16F || f == F_R16F || f == F_R32F || f == F_G32R32F || f == F_A32B32G32R32F;
}
// GF layout the GPU keeps a D3D format in; *direct = 1 when the D3D bytes are already that layout.
static uint32_t gf_of(uint32_t f, int *direct) {
    int dir = 0; uint32_t g = GF_BGRA8;
    switch (f) {
    case F_A8R8G8B8: dir = 1; break;
    case F_DXT1: g = GF_BC1; dir = 1; break;
    case F_DXT2: case F_DXT3: g = GF_BC2; dir = 1; break;
    case F_DXT4: case F_DXT5: g = GF_BC3; dir = 1; break;
    case F_A16B16G16R16F: g = GF_RGBA16F; dir = 1; break;
    case F_A32B32G32R32F: g = GF_RGBA32F; dir = 1; break;
    case F_A2B10G10R10: g = GF_RGB10A2; dir = 1; break;
    case F_A2R10G10B10: g = GF_RGB10A2; break;
    case F_G16R16: g = GF_RGBA16F; break;               // D3D9 samples G16R16 as (r, g, 1, 1): undefined channels are 1
    case F_L16: g = GF_RGBA16F; break;                  // l/65535 in (l, l, l, 1); a plain 8-bit fill loses the low byte
    case F_A16B16G16R16: g = GF_RGBA16F; break;         // unorm16 -> fp16 (WebGPU has no filterable 16-bit unorm format)
    case F_V8U8: g = GF_RGBA8S; break;                  // signed b/127 (Vulkan R8G8_SNORM semantics); a UNORM fill is wrong
    case F_R16F: g = GF_R16F; dir = 1; break;           // native narrow float; PS variant swizzles (r, 1, 1, 1)
    case F_G16R16F: g = GF_RG16F; dir = 1; break;       // native narrow float; PS variant swizzles (r, g, 1, 1)
    case F_R32F: g = GF_R32F; dir = 1; break;           // native narrow float (4x less VRAM/BW); PS swizzles (r, 1, 1, 1)
    case F_G32R32F: g = GF_RG32F; dir = 1; break;       // native narrow float (2x less VRAM/BW); PS swizzles (r, g, 1, 1)
    case F_NULL: g = GF_NONE; break;
    default: if (ds_fmt(f)) g = GF_DEPTH; break;
    }
    if (direct) *direct = dir;
    return g;
}
static uint32_t fmt_bits(uint32_t f) {
    switch (f) {
    case F_A8: case F_L8: case F_A4L4: case F_R3G3B2: return 8;
    case F_R5G6B5: case F_X1R5G5B5: case F_A1R5G5B5: case F_A4R4G4B4: case F_X4R4G4B4: case F_A8L8: case F_V8U8:
    case F_A8R3G3B2: case F_L16: case F_L6V5U5:
    case F_D16: case F_D16_LOCKABLE: case F_D15S1: case F_R16F: case F_DF16: return 16;
    case F_R8G8B8: return 24;
    case F_A16B16G16R16F: case F_G32R32F: case F_A16B16G16R16: return 64;
    case F_A32B32G32R32F: return 128;
    default: return 32;
    }
}
static uint32_t pitch_of(uint32_t f, uint32_t w) {
    if (is_dxt(f)) return ((w + 3) / 4) * (f == F_DXT1 ? 8u : 16u);
    return (w * (fmt_bits(f) / 8) + 3u) & ~3u;
}
static uint32_t rows_of(uint32_t f, uint32_t h) { return is_dxt(f) ? (h + 3) / 4 : (h ? h : 1); }
static uint32_t mip_count(uint32_t w, uint32_t h, uint32_t d) {
    uint32_t n = 1;
    while (w > 1 || h > 1 || d > 1) { w = w > 1 ? w >> 1 : 1; h = h > 1 ? h >> 1 : 1; d = d > 1 ? d >> 1 : 1; n++; }
    return n;
}

static uint32_t vram_used;
#define VRAM (1024u << 20)            // a GeForce GTX 280's 1 GB (GetAdapterIdentifier below)
#define MAXTEX 8192u
#define MAX_SCREEN_W 1920u
#define MAX_SCREEN_H 1080u
#define DESK_W (rn_screen_w ? ((uint32_t)rn_screen_w > MAX_SCREEN_W ? MAX_SCREEN_W : (uint32_t)rn_screen_w) : 1280u)
#define DESK_H (rn_screen_h ? ((uint32_t)rn_screen_h > MAX_SCREEN_H ? MAX_SCREEN_H : (uint32_t)rn_screen_h) : 720u)

// 960x540 and 1024x576: 16:9 modes below 720p for weak integrated GPUs, picked in the game's own Options (2026-12-18).
static const uint16_t std_modes[][2] = {
    {640, 480}, {800, 600}, {960, 540}, {1024, 576}, {1024, 768}, {1152, 864}, {1280, 720}, {1280, 768},
    {1280, 800}, {1280, 960}, {1280, 1024}, {1366, 768}, {1440, 900}, {1600, 900},
    {1680, 1050}, {1920, 1080}
};
static int mode_count(void) {
    int n = (int)(sizeof std_modes / sizeof std_modes[0]);
    for (int k = 0; k < n; k++) if (std_modes[k][0] == DESK_W && std_modes[k][1] == DESK_H) return n;
    return n + 1;
}
static void mode_at(int k, uint32_t *w, uint32_t *h) {
    int n = (int)(sizeof std_modes / sizeof std_modes[0]);
    if (k < n) { *w = std_modes[k][0]; *h = std_modes[k][1]; }
    else { *w = DESK_W; *h = DESK_H; }
}
static int display_fmt(uint32_t f) { return f == F_X8R8G8B8 || f == F_R5G6B5 || f == F_X1R5G5B5 || f == F_A2R10G10B10; }

// ---- device state -------------------------------------------------------------------------------
#define F1 0x3f800000u
static const uint32_t rs_default[][2] = {
    {7, 1}, {8, 3}, {9, 2}, {14, 1}, {15, 0}, {16, 1}, {19, 2}, {20, 1}, {22, 3}, {23, 4}, {24, 0}, {25, 8},
    {26, 0}, {27, 0}, {28, 0}, {29, 0}, {34, 0}, {35, 0}, {36, 0}, {37, F1}, {38, F1}, {48, 0}, {52, 0}, {53, 1},
    {54, 1}, {55, 1}, {56, 8}, {57, 0}, {58, 0xffffffffu}, {59, 0xffffffffu}, {60, 0xffffffffu}, {136, 1},
    {137, 1}, {139, 0}, {140, 0}, {141, 1}, {142, 1}, {143, 0}, {145, 1}, {146, 2}, {147, 0}, {148, 0}, {151, 0},
    {152, 0}, {154, F1}, {155, F1}, {156, 0}, {157, 0}, {158, F1}, {159, 0}, {160, 0}, {161, 1},
    {162, 0xffffffffu}, {163, 0}, {165, 0}, {166, 0x42800000}, {167, 0}, {168, 0xf}, {170, 0}, {171, 1},
    {172, 3}, {173, 1}, {174, 0}, {175, 0}, {176, 0}, {178, F1}, {179, F1}, {180, 0}, {181, 0}, {182, F1},
    {183, 0}, {184, 0}, {185, 0}, {186, 1}, {187, 1}, {188, 1}, {189, 8}, {190, 0xf}, {191, 0xf}, {192, 0xf},
    {193, 0xffffffffu}, {194, 0}, {195, 0}, {206, 0}, {207, 2}, {208, 1}, {209, 1},
};

typedef struct { uint32_t x, y, w, h; float zmin, zmax; } Viewport;
// (struct Rec moved above Obj)

typedef struct {
    uint32_t rs[256], tss[8][33], ss[16][14];
    float xf[512][16];
    Viewport vp;
    uint32_t scissor[4];
    uint32_t decl, fvf, vs, ps, ib, tex[16];
    struct { uint32_t vb, off, stride, freq; } stream[16];
    float vsf[256][4], psf[224][4];
    int32_t vsi[16][4], psi[16][4];
    uint32_t vsb[16], psb[16];
    uint32_t material[17], light[64][26], light_on[64], light_set[64];
    float clip[6][4];
    uint32_t npatch, palette;
} State;

static struct {
    uint32_t guest, flags, window;
    uint32_t pp[14];
    uint32_t backbuf, depth, swapchain;
    uint32_t rt[4], ds;
    State s;
    int in_scene;
    uint32_t frames;
    uint16_t gamma[3][256];
    uint32_t clip_status[2];
    uint32_t sw_vp;
    int recording;
    Rec *rec;
    uint32_t nrec, caprec;
    uint32_t palettes[256][256];
} dev;

static uint32_t d3d9_obj;

// ---- interned GPU state (host/gpu.h ABI 8) ----------------------------------------------------------------
// Pipelines and bind groups get dense ids from GpuTab; the renderer receives each definition once (GPU_PIPE /
// GPU_BINDS). Freeing an object drops the ids that named it (GPU_UNPIPE / GPU_UNBINDS) before its GPU_FREE.
static GpuTab *pipes, *binds;
// Dirty tracking + compact pipeline key: avoids 1.5 KiB memset/memcpy/memcmp per draw and shrinks GpuTab khash 7x.
enum { DIRTY_PIPE = 1, DIRTY_BIND = 2, DIRTY_UM = 4, DIRTY_ALL = 7 };
static uint32_t dev_dirty = DIRTY_ALL;
#define PKEY_MAX (15 + 2 * GPU_STREAMS)                   // compact pipeline key: 15 header words + 2 per used stream
static uint32_t memo_pk[PKEY_MAX], memo_npk, memo_pipe;
static uint32_t memo_pipe_psid, memo_pipe_f32, memo_pipe_topo, memo_pipe_ifmt, memo_pipe_up, memo_pipe_used;
static uint8_t memo_instanced, memo_srgbw, memo_sten, memo_blend;
static uint32_t memo_bk[5 + GPU_STAGES * D_TEXN], memo_nbk, memo_bind, memo_psid, memo_f32;
static Obj *memo_bind_ps;
static uint8_t memo_bind_valid;
static uint32_t vsu_vs_id, vsu_dl_id, vsu_mask;           // 1-entry (vs, decl) -> used stream bitmask cache
static void drop_pipe(uint32_t id) { gpu_cmd(GPU_UNPIPE, 1, &id); memo_pipe = 0; dev_dirty |= DIRTY_PIPE; }
static void drop_binds(uint32_t id) { gpu_cmd(GPU_UNBINDS, 1, &id); memo_bind = 0; memo_bind_valid = 0; dev_dirty |= DIRTY_BIND; }
static void free_id(uint32_t id) {
    if (pipes) { gpu_tab_kill(pipes, id, drop_pipe); gpu_tab_kill(binds, id, drop_binds); }
    memo_bind_valid = 0; vsu_vs_id = 0; dev_dirty |= DIRTY_PIPE | DIRTY_BIND;
    gpu_cmd(GPU_FREE, 1, &id);
}
// Shader constant blocks: a block is re-sent when a register the draw's shader reads changed since it was uploaded, when
// the shader reads more registers than that block holds, or in a new packet. Register groups of 16 (one GPU_VC/gpu_uni
// step); a wholesale change (Reset, a state block) dirties all of them.
static struct { uint32_t serial, off, regs, mask; Obj *sh; } cblk[2] = {{~0u, 0, 0, ~0u, NULL}, {~0u, 0, 0, ~0u, NULL}};
typedef struct {
    uint8_t ready, rel;
    uint16_t count;
    uint8_t regs[256];
} Sm3CMap;
static Sm3CMap *c_maps[MAXOBJ];
static void cmap_free(Obj *o) {
    size_t k = (size_t)(o - objs);
    if (k < MAXOBJ && c_maps[k]) { free(c_maps[k]); c_maps[k] = NULL; }
    if (cblk[0].sh == o) cblk[0].sh = NULL;
    if (cblk[1].sh == o) cblk[1].sh = NULL;
}
static int is_ident_c(unsigned char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_';
}
static void sm3_parse_cmap(Obj *o, const char *wgsl, int is_ps) {
    if (!o || !wgsl) return;
    size_t k = (size_t)(o - objs);
    if (k >= MAXOBJ) return;
    Sm3CMap *cm = c_maps[k];
    if (!cm) cm = c_maps[k] = calloc(1, sizeof *cm);
    if (!cm || cm->ready) return;
    const char *pat = is_ps ? "up.pc[" : "uc.c[";
    size_t plen = is_ps ? 6 : 5;
    uint8_t used[256] = {0};
    int rel = 0;
    const char *p = wgsl;
    while ((p = strstr(p, pat)) != NULL) {
        if (p > wgsl && is_ident_c((unsigned char)p[-1])) { p += plen; continue; }
        p += plen;
        const char *q = p;
        uint32_t v = 0;
        while (*q >= '0' && *q <= '9') { v = v * 10u + (uint32_t)(*q - '0'); q++; }
        uint32_t lim = is_ps ? 224u : 256u;
        if (q == p || *q != ']' || v >= lim) { rel = 1; break; }
        used[v] = 1;
        p = q + 1;
    }
    cm->rel = (uint8_t)rel;
    cm->count = 0;
    if (!rel) {
        for (uint32_t i = 0; i < 256u; i++) if (used[i]) cm->regs[cm->count++] = (uint8_t)i;
    }
    cm->ready = 1;
}
static struct {
    uint32_t g_off[16];
    uint32_t tab_ser, tab_off, dirty;
    uint16_t valid_mask, tab_mask;
} gblk[2] = {
    {.tab_ser = ~0u, .dirty = ~0u},
    {.tab_ser = ~0u, .dirty = ~0u},
};
static void consts_dirty(int mask) {
    if (mask & 1) { cblk[0].mask = ~0u; gblk[0].dirty = ~0u; }
    if (mask & 2) { cblk[1].mask = ~0u; gblk[1].dirty = ~0u; }
}
static void consts_dirty_regs(int k, uint32_t reg, uint32_t n) {
    uint32_t lo = reg / 16, hi = (reg + n + 15) / 16;
    uint32_t bits = hi >= 32 ? ~0u : ((1u << hi) - 1) & ~((1u << lo) - 1);
    cblk[k].mask |= bits;
    gblk[k].dirty |= bits;
}

static int bound(int k) {
    uint32_t k1 = (uint32_t)k + 1;
    if (k1 == dev.backbuf || k1 == dev.depth || k1 == dev.ds) return 1;
    for (int i = 0; i < 4; i++) if (dev.rt[i] == k1) return 1;
    for (int i = 0; i < 16; i++) if (dev.s.tex[i] == k1 || dev.s.stream[i].vb == k1) return 1;
    return k1 == dev.s.ib || k1 == dev.s.vs || k1 == dev.s.ps || k1 == dev.s.decl;
}
static int bound_obj(const Obj *o) {
    if (bound((int)idx(o))) return 1;
    if (o->levels && (o->iface == I_TEXTURE || o->iface == I_CUBE || o->iface == I_VOLTEX)) {
        uint32_t n = o->levels * (o->iface == I_CUBE ? 6u : 1u);
        for (uint32_t l = 0; l < n; l++) if (bound((int)(o->level0 + l))) return 1;
    }
    return 0;
}
static int slot_free(int k) {
    const Obj *o = &objs[k];
    if (o->iface == I_SURFACE || o->iface == I_VOLUME) {
        if (bound(k)) return 0;
        if (!o->container) return !o->refs;
        const Obj *t = &objs[o->container - 1];
        return !t->refs && !bound_obj(t);
    }
    if (o->refs || bound_obj(o)) return 0;
    return o->iface != I_DEVICE && o->iface != I_D3D9;
}

// ---- IUnknown -----------------------------------------------------------------------------------------
static uint32_t unk_QueryInterface(Ctx *c) {
    FIRST();
    Obj *o = obj_of(c, ARG(0), -1);
    if (!o || !ARG(2)) return D3DERR_INVALIDCALL;
    // D3D9 objects answer IUnknown and their own interface (and their base interfaces); the IID check is by the
    // first dword of the interface IIDs in d3d9.h.
    uint8_t g[16];
    memcpy(g, G(ARG(1)), 16);
    uint32_t d0; memcpy(&d0, g, 4);
    int ok = !memcmp(g, iid_unknown, 16) || d0 == iid1[o->iface] ||
             (d0 == iid_res && (o->iface == I_SURFACE || o->iface == I_TEXTURE || o->iface == I_CUBE || o->iface == I_VOLTEX ||
                                o->iface == I_VB || o->iface == I_IB)) ||
             (d0 == iid_base && (o->iface == I_TEXTURE || o->iface == I_CUBE || o->iface == I_VOLTEX));
    if (!ok) { st(c, ARG(2), 0, 4); return E_NOINTERFACE; }
    owner(o)->refs++;
    st(c, ARG(2), o->guest, 4);
    return D3D_OK;
}
static uint32_t unk_AddRef(Ctx *c) { FIRST(); Obj *o = obj_of(c, ARG(0), -1); return o ? ++owner(o)->refs : 0; }
static void free_id(uint32_t id);
static void free_var_id(uint32_t id);
static void release_gpu(Obj *o) {
    if (o->gpu) { free_id(o->gpu); o->gpu = 0; }
    for (int k = 0; k < 8; k++) if (o->var_id[k]) { free_var_id(o->var_id[k]); o->var_id[k] = 0; }
}
static void destroy(Obj *o) {
    own_reset(o);
    if (o->vram_size) {
        vram_used = vram_used >= o->vram_size ? vram_used - o->vram_size : 0;
        o->vram_size = 0;
    }
    if (o->iface == I_QUERY && (o->qstate || !o->destroyed)) {
        uint32_t qid = id_of(o);
        gpu_cmd(GPU_FREE, 1, &qid);
        o->qstate = 0;
    }
    release_gpu(o);
    int was_multi = 0;
    if (o->levels && (o->iface == I_TEXTURE || o->iface == I_CUBE || o->iface == I_VOLTEX)) {
        uint32_t n = o->levels * (o->iface == I_CUBE ? 6u : 1u);
        for (uint32_t l = 0; l < n; l++) {
            Obj *lv = &objs[o->level0 + l];
            own_reset(lv); drop_mem(lv);
            lv->container = 0;
            lv->refs = 0;
            lv->destroyed = 1;
        }
        o->levels = 0;
        was_multi = 1;
    }
    drop_mem(o);
    free(o->blob); o->blob = NULL; o->nblob = 0;
    cmap_free(o);
    memset(&o->sm, 0, sizeof o->sm);
    free_rec(o);
    free(o->snap); o->snap = NULL;
    free_priv(o);
    if (!o->destroyed) {
        o->destroyed = 1;
        d3d9_destroyed_cnt++;
        if (was_multi || o->is_multi) multi_free_runs++;
        else if (!o->container && o->iface != I_DEVICE && o->iface != I_D3D9 && o->iface != I_SWAPCHAIN)
            free1_push((int)idx(o));
    }
}
static uint32_t unk_Release(Ctx *c) {
    FIRST();
    Obj *o = obj_of(c, ARG(0), -1);
    if (!o) return 0;
    o = owner(o);
    uint32_t r = o->refs ? --o->refs : 0;
    if (r == 0) life_note(c, o->guest, o->iface, LIFE_RELEASE, ld(c, c->r[ESP], 4));
    if (r == 0 && o->iface != I_DEVICE && o->iface != I_D3D9) {
        if (!bound_obj(o)) destroy(o);
        else dead_q_push((int)idx(o));
    }
    return r;
}

// ---- resource and base texture methods shared by every resource interface ---------------------------
static uint32_t res_GetDevice(Ctx *c) {
    FIRST();
    if (!ARG(1)) return D3DERR_INVALIDCALL;
    if (!dev.guest) { st(c, ARG(1), 0, 4); return D3DERR_INVALIDCALL; }
    objs[ld(c, dev.guest + 4, 4) - 1].refs++;
    st(c, ARG(1), dev.guest, 4);
    return D3D_OK;
}
static uint32_t res_SetPrivateData(Ctx *c) {
    FIRST();
    Obj *o = obj_of(c, ARG(0), -1); if (!o || !ARG(1)) return D3DERR_INVALIDCALL;
    uint32_t data = ARG(2), n = ARG(3), flags = ARG(4);
    Priv **pp = &o->priv;
    for (; *pp; pp = &(*pp)->next) if (!memcmp((*pp)->guid, G(ARG(1)), 16)) break;
    Priv *p = *pp;
    if (!p) { p = calloc(1, sizeof *p); memcpy(p->guid, G(ARG(1)), 16); *pp = p; }
    free(p->data);
    if (flags & 1) n = 4;               // D3DSPD_IUNKNOWN: the pointer, AddRef'ed
    p->data = malloc(n ? n : 1); p->n = n; p->flags = flags;
    if (n && data) memcpy(p->data, flags & 1 ? (void *)&data : (void *)G(data), n);
    if (flags & 1 && data) { Obj *u = obj_of(c, data, -1); if (u) owner(u)->refs++; }
    return D3D_OK;
}
static uint32_t res_GetPrivateData(Ctx *c) {
    FIRST();
    Obj *o = obj_of(c, ARG(0), -1); if (!o || !ARG(1) || !ARG(3)) return D3DERR_INVALIDCALL;
    for (Priv *p = o->priv; p; p = p->next) if (!memcmp(p->guid, G(ARG(1)), 16)) {
        uint32_t have = ld(c, ARG(3), 4);
        st(c, ARG(3), p->n, 4);
        if (!ARG(2)) return D3D_OK;
        if (have < p->n) return D3DERR_MOREDATA;
        memcpy(G(ARG(2)), p->data, p->n);
        if (p->flags & 1) { uint32_t u; memcpy(&u, p->data, 4); Obj *uo = u ? obj_of(c, u, -1) : NULL; if (uo) owner(uo)->refs++; }
        return D3D_OK;
    }
    return D3DERR_NOTFOUND;
}
static uint32_t res_FreePrivateData(Ctx *c) {
    FIRST();
    Obj *o = obj_of(c, ARG(0), -1); if (!o || !ARG(1)) return D3DERR_INVALIDCALL;
    for (Priv **pp = &o->priv; *pp; pp = &(*pp)->next) if (!memcmp((*pp)->guid, G(ARG(1)), 16)) {
        Priv *p = *pp; *pp = p->next;
        if (p->flags & 1) { uint32_t u; memcpy(&u, p->data, 4); Obj *uo = u ? obj_of(c, u, -1) : NULL; if (uo && owner(uo)->refs) owner(uo)->refs--; }
        free(p->data); free(p);
        return D3D_OK;
    }
    return D3DERR_NOTFOUND;
}
static uint32_t res_SetPriority(Ctx *c) { FIRST(); Obj *o = obj_of(c, ARG(0), -1); if (!o) return 0; uint32_t old = o->priority; if (o->pool == POOL_MANAGED) o->priority = ARG(1); return old; }
static uint32_t res_GetPriority(Ctx *c) { FIRST(); Obj *o = obj_of(c, ARG(0), -1); return o ? o->priority : 0; }
static uint32_t res_PreLoad(Ctx *c) { FIRST(); (void)c; return 0; }
static uint32_t res_GetType(Ctx *c) { FIRST(); Obj *o = obj_of(c, ARG(0), -1); return o ? o->type : 0; }
static uint32_t tex_SetLOD(Ctx *c) {
    FIRST(); Obj *o = obj_of(c, ARG(0), -1); if (!o) return 0;
    uint32_t old = o->lod;
    if (o->pool == POOL_MANAGED) {
        uint32_t nl = ARG(1) < o->levels ? ARG(1) : o->levels - 1;
        if (nl != old) { o->lod = nl; dev_dirty |= DIRTY_BIND; }
    }
    return old;
}
static uint32_t tex_GetLOD(Ctx *c) { FIRST(); Obj *o = obj_of(c, ARG(0), -1); return o ? o->lod : 0; }
static uint32_t tex_GetLevelCount(Ctx *c) { FIRST(); Obj *o = obj_of(c, ARG(0), -1); return !o ? 0 : (o->usage & U_AUTOGENMIPMAP) ? 1 : o->levels; }
static uint32_t tex_SetAutoGenFilterType(Ctx *c) {
    FIRST(); Obj *o = obj_of(c, ARG(0), -1); if (!o) return D3DERR_INVALIDCALL;
    if (!ARG(1)) return D3DERR_INVALIDCALL;
    o->autogen = ARG(1); return D3D_OK;
}
static uint32_t tex_GetAutoGenFilterType(Ctx *c) { FIRST(); Obj *o = obj_of(c, ARG(0), -1); return o ? (o->autogen ? o->autogen : 2) : 0; }
static void gen_mips(Obj *t);
static uint32_t tex_GenerateMipSubLevels(Ctx *c) { FIRST(); Obj *o = obj_of(c, ARG(0), -1); if (o) gen_mips(o); return 0; }

// ---- IDirect3D9 -------------------------------------------------------------------------------------
static uint32_t Direct3DCreate9_(Ctx *c) {
    FIRST();
    rn_log("d3d9: Direct3DCreate9(SDK=%#x)", ARG(0));
    if (!d3d9_obj) d3d9_obj = new_obj(c, I_D3D9);
    else objs[ld(c, d3d9_obj + 4, 4) - 1].refs++;
    return d3d9_obj;
}
static uint32_t Direct3DShaderValidatorCreate9_(Ctx *c) { FIRST(); (void)c; return 0; }
static uint32_t DebugSetMute_(Ctx *c) { FIRST(); (void)c; return 0; }

static uint32_t IDirect3D9_RegisterSoftwareDevice(Ctx *c) { FIRST(); (void)c; return D3D_OK; }
static uint32_t IDirect3D9_GetAdapterCount(Ctx *c) { FIRST(); (void)c; return 1; }
static uint32_t IDirect3D9_GetAdapterIdentifier(Ctx *c) {
    FIRST();
    uint32_t ad = ARG(1), p = ARG(3);
    if (ad != 0 || !p) return D3DERR_INVALIDCALL;
    // D3DADAPTER_IDENTIFIER9 (1100 bytes): an NVIDIA GeForce GTX 280 (vendor 0x10de: the game's NV__ shader cache).
    memset(G(p), 0, 1100);
    snprintf(G(p), 512, "nvd3dum.dll");
    snprintf(G(p + 512), 512, "NVIDIA GeForce GTX 280");
    snprintf(G(p + 1024), 32, "\\\\.\\DISPLAY1");
    st(c, p + 1056, 0x00080012u, 4); st(c, p + 1060, 0x000b1a2fu, 4);   // DriverVersion 8.18.11.6703 (2010)
    st(c, p + 1064, 0x10deu, 4); st(c, p + 1068, 0x05e1u, 4);
    st(c, p + 1072, 0u, 4); st(c, p + 1076, 0xa1u, 4);
    static const uint8_t guid[16] = {0xd7, 0xb7, 0x1e, 0x3e, 0x46, 0xa1, 0x11, 0xcf, 0x3d, 0x65, 0x3a, 0x00, 0xe1, 0x1c, 0xc2, 0x35};
    memcpy(G(p + 1080), guid, 16);
    st(c, p + 1096, 1u, 4);                                              // WHQLLevel
    return D3D_OK;
}
static uint32_t IDirect3D9_GetAdapterModeCount(Ctx *c) {
    FIRST();
    if (ARG(1) != 0 || !display_fmt(ARG(2))) return 0;
    return (uint32_t)mode_count();
}
static void put_mode(Ctx *c, uint32_t p, uint32_t w, uint32_t h, uint32_t f) {
    st(c, p, w, 4); st(c, p + 4, h, 4); st(c, p + 8, 60, 4); st(c, p + 12, f, 4);
}
static uint32_t IDirect3D9_EnumAdapterModes(Ctx *c) {
    FIRST();
    uint32_t ad = ARG(1), f = ARG(2), k = ARG(3), out = ARG(4);
    if (ad != 0 || !out) return D3DERR_INVALIDCALL;
    if (!display_fmt(f) || (int)k >= mode_count()) return D3DERR_INVALIDCALL;
    uint32_t w, h;
    mode_at((int)k, &w, &h);
    put_mode(c, out, w, h, f);
    return D3D_OK;
}
static uint32_t IDirect3D9_GetAdapterDisplayMode(Ctx *c) {
    FIRST();
    if (ARG(1) != 0 || !ARG(2)) return D3DERR_INVALIDCALL;
    put_mode(c, ARG(2), DESK_W, DESK_H, F_X8R8G8B8);
    return D3D_OK;
}
static uint32_t IDirect3D9_CheckDeviceType(Ctx *c) {
    FIRST();
    if (ARG(1) != 0) return D3DERR_INVALIDCALL;
    if (ARG(2) != 1) return D3DERR_NOTAVAILABLE;
    uint32_t a = ARG(3), b = ARG(4), win = ARG(5);
    if (!display_fmt(a)) return D3DERR_NOTAVAILABLE;
    if (b == F_UNKNOWN) return win ? D3D_OK : D3DERR_INVALIDCALL;
    if (a == F_X8R8G8B8) return (b == F_X8R8G8B8 || b == F_A8R8G8B8) ? D3D_OK : D3DERR_NOTAVAILABLE;
    if (a == F_X1R5G5B5) return (b == F_X1R5G5B5 || b == F_A1R5G5B5) ? D3D_OK : D3DERR_NOTAVAILABLE;
    return b == a ? D3D_OK : D3DERR_NOTAVAILABLE;
}
static uint32_t check_format(uint32_t adfmt, uint32_t usage, uint32_t rtype, uint32_t f) {
    if (!display_fmt(adfmt)) return D3DERR_NOTAVAILABLE;
    // NVIDIA (2010 drivers): no DF16/DF24/INTZ-as-ATI formats; depth textures are D16/D24S8/D24X8 (hardware PCF).
    if (f == F_DF16 || f == F_DF24) return D3DERR_NOTAVAILABLE;
    if (usage & U_DEPTHSTENCIL) {
        if (!ds_fmt(f)) return D3DERR_NOTAVAILABLE;
        if (rtype == 3) return (f == F_D16 || f == F_D24S8 || f == F_D24X8 || f == F_D32 || f == F_INTZ) ? D3D_OK : D3DERR_NOTAVAILABLE;
        return rtype == 1 ? D3D_OK : D3DERR_NOTAVAILABLE;
    }
    if (usage & U_RENDERTARGET) {
        if (!rt_fmt(f)) return D3DERR_NOTAVAILABLE;
        return (rtype == 1 || rtype == 3 || rtype == 5) ? D3D_OK : D3DERR_NOTAVAILABLE;
    }
    if (usage & 0x80000) /* D3DUSAGE_QUERY_FILTER */ { if (f == F_R32F || f == F_G32R32F || f == F_A32B32G32R32F) return D3DERR_NOTAVAILABLE; }
    if (usage & 0x100000) /* QUERY_VERTEXTEXTURE */ { if (!(f == F_R32F || f == F_A32B32G32R32F)) return D3DERR_NOTAVAILABLE; }
    if (rtype == 3 || rtype == 5) return tex_fmt(f) ? D3D_OK : D3DERR_NOTAVAILABLE;
    if (rtype == 4) return (tex_fmt(f) && !is_dxt(f)) || is_dxt(f) ? D3D_OK : D3DERR_NOTAVAILABLE;
    if (rtype == 1) return (rt_fmt(f) || tex_fmt(f) || ds_fmt(f)) ? D3D_OK : D3DERR_NOTAVAILABLE;
    if (rtype == 6) return D3D_OK;
    if (rtype == 7) return (f == F_INDEX16 || f == F_INDEX32) ? D3D_OK : D3DERR_NOTAVAILABLE;
    return D3DERR_NOTAVAILABLE;
}
static uint32_t IDirect3D9_CheckDeviceFormat(Ctx *c) {
    FIRST();
    if (ARG(1) != 0) return D3DERR_INVALIDCALL;
    if (ARG(2) != 1) return D3DERR_NOTAVAILABLE;
    uint32_t r = check_format(ARG(3), ARG(4) & ~U_QUERY_MASK & ~0x80000u & ~0x100000u, ARG(5), ARG(6));
    if (r == D3D_OK && (ARG(4) & (0x80000u | 0x100000u))) r = check_format(ARG(3), ARG(4), ARG(5), ARG(6));
    TR("CheckDeviceFormat usage %#x rtype %u fmt %#x -> %#x", ARG(4), ARG(5), ARG(6), r);
    return r;
}
static uint32_t IDirect3D9_CheckDeviceMultiSampleType(Ctx *c) {
    FIRST();
    uint32_t ms = ARG(5), q = ARG(6);
    if (ARG(1) != 0) return D3DERR_INVALIDCALL;
    if (ARG(2) != 1 || ms > 1) return D3DERR_NOTAVAILABLE;   // MSAA: the WebGPU path keeps single-sample targets
    if (q) st(c, q, 1, 4);
    return D3D_OK;
}
static uint32_t IDirect3D9_CheckDepthStencilMatch(Ctx *c) {
    FIRST();
    if (ARG(1) != 0) return D3DERR_INVALIDCALL;
    if (ARG(2) != 1) return D3DERR_NOTAVAILABLE;
    return (ds_fmt(ARG(5)) && rt_fmt(ARG(4))) ? D3D_OK : D3DERR_NOTAVAILABLE;
}
static uint32_t IDirect3D9_CheckDeviceFormatConversion(Ctx *c) {
    FIRST();
    if (ARG(1) != 0) return D3DERR_INVALIDCALL;
    return (ARG(2) == 1 && rt_fmt(ARG(3)) && rt_fmt(ARG(4))) ? D3D_OK : D3DERR_NOTAVAILABLE;
}

static void put_caps(Ctx *c, uint32_t p) {
    // D3DCAPS9 (304 bytes): an SM3.0 NVIDIA part (GT200 class, as reported by its 2010 driver).
    static const struct { uint16_t off; uint32_t v; } caps[] = {
        {0, 1}, {4, 0}, {8, 0x00020000}, {12, 0x00018e50}, {16, 0x00137e00}, {20, 0x001ff000},
        {24, 0x00000200}, {28, 0x0000007f}, {32, 0x00037f9f}, {36, 0x000000ff}, {40, 0x00000f3f},
        {44, 0x00003fff}, {48, 0x00003fff}, {52, 0x00021f7f}, {56, 0x00021f7f}, {60, 0x0300010f},
        {64, 0x0000001f}, {68, 0x0000001f}, {72, 0x0000001f}, {76, 0x0000000f},
        {80, MAXTEX}, {84, MAXTEX}, {88, 2048}, {92, 8192}, {96, 8192}, {100, 16}, {104, 1}, {108, 0},
        {136, 0x1ff}, {140, 0x00100008}, {144, 0x03feffff}, {148, 8}, {152, 8}, {156, 0x17b},
        {160, 16}, {164, 6}, {168, 8}, {172, 37}, {180, 0xfffff}, {184, 0xffffff}, {188, 16}, {192, 508},
        {196, 0xfffe0300u}, {200, 256}, {204, 0xffff0300u}, {212, 0x51},
        {224, 0}, {228, 0}, {232, 1}, {236, 0x33e}, {240, 1}, {244, 0x03000300},
        {248, 1}, {252, 24}, {256, 32}, {260, 4},            // VS20Caps
        {264, 31}, {268, 24}, {272, 32}, {276, 4}, {280, 512}, // PS20Caps
        {284, 0}, {288, 65535}, {292, 512}, {296, 512}, {300, 65535},
    };
    static const struct { uint16_t off; float v; } fcaps[] = {
        {112, 1e10f}, {116, -65536.f}, {120, -65536.f}, {124, 65536.f}, {128, 65536.f}, {132, 0.f},
        {176, 8192.f}, {208, 8.f}, {216, 0.f},
    };
    memset(G(p), 0, 304);
    for (unsigned k = 0; k < sizeof caps / sizeof caps[0]; k++) st(c, p + caps[k].off, caps[k].v, 4);
    for (unsigned k = 0; k < sizeof fcaps / sizeof fcaps[0]; k++) stf(c, p + fcaps[k].off, fcaps[k].v);
}
static uint32_t IDirect3D9_GetDeviceCaps(Ctx *c) {
    FIRST();
    if (ARG(1) != 0 || !ARG(3)) return D3DERR_INVALIDCALL;
    if (ARG(2) != 1) return D3DERR_NOTAVAILABLE;
    put_caps(c, ARG(3));
    return D3D_OK;
}
static uint32_t IDirect3D9_GetAdapterMonitor(Ctx *c) { FIRST(); return ARG(1) == 0 ? 0x10005u : 0u; }

// ---- surfaces, textures, GPU images -----------------------------------------------------------------
// The GPU image of a surface: a standalone surface's own id (level 0), or its texture's id with level | face << 8.
// The guest always sees the original chain. Only a trimmed texture has a smaller
// GPU charge than its logical size. Both sizes travel with the object across F9.
static uint32_t gpu_base(const Obj *t) { return t->vram_size && t->vram_size < t->size; }
static uint32_t img_id(const Obj *s) {
    if (!s->container) return s->gpu;
    const Obj *t = &objs[s->container - 1];
    return s->level < gpu_base(t) ? 0 : t->gpu;
}
static uint32_t img_lvl(const Obj *s) {
    if (!s->container) return 0;
    uint32_t base = gpu_base(&objs[s->container - 1]);
    return (s->level >= base ? s->level - base : 0) | s->layer << 8;
}
static void gpu_texture(const Obj *t, uint32_t gf, uint32_t flags) {
    uint32_t base = gpu_base(t);
    uint32_t w[6] = {t->gpu, t->w >> base, t->h >> base, t->levels - base, gf, flags};
    gpu_cmd(GPU_TEXTURE, 6, w);
}

// Every packet d3d9 sends goes through submit(): it records which query ends the page has been given.
static uint32_t queries_sent, queries_submitted;
static void wait_slot(void) {
    int had_gil = rn_hl_held, dd = d3d9_release_all();
    if (had_gil) gil_release();
    double gw = gpu_wait_slot();
    if (had_gil) gil_acquire();
    d3d9_reacquire(dd);
    rn_telem.gpu_wait_ms += gw;
}
// A slot may be rewritten only once the page is done with the packet published there (GPU_SLOTS, host/gpu.h). The wait
// belongs on both sides of the publish: before it, so the descriptor the page is reading now is not overwritten; after
// it, so the arena the next packet is built in is not the one the page is still parsing. Without the second wait a
// packet built after Present lands in the slot under the page: it swaps the descriptor (the page runs a newer frame
// under an older `end`) and resets the arena mid-parse (web/gpu.js:1114 "unknown command 0"). tools/gpu/ring_test.c.
static void submit(int present) {
    wait_slot();
    gpu_submit(present);
    queries_submitted = queries_sent;
    wait_slot();
}
static void flush_big(void) {
    if (!gpu_full()) return;
    submit(0);
}
// A synchronous readback of a target/texture level into host memory (LockRect of a target, GetRenderTargetData).
static void read_now(uint32_t id, uint32_t lvl, uint32_t w, uint32_t h, uint32_t pitch, void *dst) {
    wait_slot();
    gpu_read(id, lvl & 255, lvl >> 8, w, h, pitch, dst);   // submits the packet built so far
    queries_submitted = queries_sent;
    int dd = d3d9_release_all();
    gil_release(); gpu_wait_read(); gpu_wait_slot(); gil_acquire();
    d3d9_reacquire(dd);
}

static uint32_t new_surface(Ctx *c, uint32_t w, uint32_t h, uint32_t f, uint32_t usage, uint32_t pool, int lockable) {
    uint32_t g = new_obj(c, I_SURFACE);
    if (!g) return 0;
    Obj *o = &objs[top];
    o->w = w; o->h = h; o->d = 1; o->fmt = f; o->usage = usage; o->pool = pool; o->type = 1; o->lockable = lockable;
    o->pitch = pitch_of(f, w);
    o->size = o->pitch * rows_of(f, h);
    return g;
}
// Standalone GPU surface: render target, depth/stencil, or a DEFAULT-pool offscreen plain surface.
static void surface_gpu(Obj *o) {
    o->gpu = id_of(o);
    uint32_t t[4] = {o->gpu, o->w, o->h, gf_of(o->fmt, NULL)};
    gpu_cmd(GPU_TARGET, 4, t);
    o->vram_size = o->size;
    vram_used += o->vram_size;
}

// Round-to-nearest-even f32 -> IEEE f16 bits (d3d9.c needs fp16 uploads for the 16-bit unorm formats WebGPU has no
// native 2D-sampled form for: G16R16, L16, A16B16G16R16).
static uint16_t f16(float x) {
    uint32_t u; memcpy(&u, &x, 4);
    uint32_t s = (u >> 16) & 0x8000u, e = (u >> 23) & 255u, m = u & 0x7fffffu;
    if (e == 255) return (uint16_t)(s | 0x7c00u | (m ? 0x0200u : 0));       // inf / NaN
    int32_t ex = (int32_t)e - 112;                                          // exponent bias 127 -> 15
    if (ex >= 31) return (uint16_t)(s | 0x7c00u);                           // overflow: inf
    if (ex <= 0) {                                                          // subnormal, round to nearest
        if (ex < -25) return (uint16_t)s;
        m |= 0x800000u;
        uint32_t sh = (uint32_t)(14 - ex), h = m >> sh, r = m & ((1u << sh) - 1), half = 1u << (sh - 1);
        if (r > half || (r == half && (h & 1))) h++;
        return (uint16_t)(s | h);
    }
    uint32_t h = (ex << 10) | (m >> 13), r = m & 0x1fffu;
    if (r > 0x1000u || (r == 0x1000u && (h & 1))) h++;                      // ties and above round up (carry into exp)
    return (uint16_t)(s | (uint16_t)h);
}
// D3D bytes -> the GF layout, rows of w texels (or blocks). Formats the GPU keeps as is are not converted.
static uint32_t bgra(uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return b | (g << 8) | (r << 16) | (a << 24); }
static uint32_t x5(uint32_t v) { return (v << 3) | (v >> 2); }
static uint32_t x6(uint32_t v) { return (v << 2) | (v >> 4); }
static uint32_t x4(uint32_t v) { return (v << 4) | v; }
static void convert_row(uint32_t f, const uint8_t *r, uint32_t w, uint8_t *out) {
    uint32_t *d = (uint32_t *)out;
    if (f == F_A2R10G10B10) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t p; memcpy(&p, r + 4 * x, 4);
            d[x] = ((p >> 20) & 0x3ff) | (p & 0xffc00u) | ((p & 0x3ffu) << 20) | (p & 0xc0000000u);
        }
        return;
    }
    if (f == F_G16R16) {
        uint16_t *o = (uint16_t *)out;                       // GF_RGBA16F: (r, g, 1, 1), undefined channels are 1
        for (uint32_t x = 0; x < w; x++) {
            uint16_t v[2]; memcpy(v, r + 4 * x, 4);
            o[4 * x] = f16(v[0] / 65535.f); o[4 * x + 1] = f16(v[1] / 65535.f);
            o[4 * x + 2] = 0x3c00u; o[4 * x + 3] = 0x3c00u;
        }
        return;
    }
    if (f == F_L16) {                                        // GF_RGBA16F: (l, l, l, 1) at 16-bit source precision
        uint16_t *o = (uint16_t *)out;
        for (uint32_t x = 0; x < w; x++) {
            uint16_t l = (uint16_t)(r[2 * x] | r[2 * x + 1] << 8), h = f16(l / 65535.f);
            o[4 * x] = o[4 * x + 1] = o[4 * x + 2] = h; o[4 * x + 3] = 0x3c00u;
        }
        return;
    }
    if (f == F_A16B16G16R16) {
        uint16_t *o = (uint16_t *)out;                       // GF_RGBA16F: all four channels / 65535
        for (uint32_t x = 0; x < w; x++) for (int k = 0; k < 4; k++) {
            uint16_t v; memcpy(&v, r + 8 * x + 2 * k, 2);
            o[4 * x + k] = f16(v / 65535.f);
        }
        return;
    }
    for (uint32_t x = 0; x < w; x++) {
        uint32_t p = 0;
        switch (f) {
        case F_X8R8G8B8: d[x] = bgra(r[4*x+2], r[4*x+1], r[4*x], 255); break;
        case F_A8B8G8R8: d[x] = bgra(r[4*x], r[4*x+1], r[4*x+2], r[4*x+3]); break;
        case F_X8B8G8R8: d[x] = bgra(r[4*x], r[4*x+1], r[4*x+2], 255); break;
        case F_R8G8B8: d[x] = bgra(r[3*x+2], r[3*x+1], r[3*x], 255); break;
        case F_R5G6B5: p = r[2*x] | (r[2*x+1] << 8); d[x] = bgra(x5(p >> 11), x6((p >> 5) & 63), x5(p & 31), 255); break;
        case F_X1R5G5B5: case F_A1R5G5B5:
            p = r[2*x] | (r[2*x+1] << 8);
            d[x] = bgra(x5((p >> 10) & 31), x5((p >> 5) & 31), x5(p & 31), f == F_X1R5G5B5 || (p >> 15) ? 255 : 0); break;
        case F_A4R4G4B4: case F_X4R4G4B4:
            p = r[2*x] | (r[2*x+1] << 8);
            d[x] = bgra(x4((p >> 8) & 15), x4((p >> 4) & 15), x4(p & 15), f == F_X4R4G4B4 ? 255 : x4(p >> 12)); break;
        case F_L8: d[x] = bgra(r[x], r[x], r[x], 255); break;
        case F_L16: d[x] = bgra(r[2*x+1], r[2*x+1], r[2*x+1], 255); break;
        case F_A8: d[x] = bgra(0, 0, 0, r[x]); break;                      // D3D9 (and Wine): A8 samples as (0, 0, 0, a)
        case F_A8L8: d[x] = bgra(r[2*x], r[2*x], r[2*x], r[2*x+1]); break;
        case F_A4L4: d[x] = bgra(x4(r[x] & 15), x4(r[x] & 15), x4(r[x] & 15), x4(r[x] >> 4)); break;
        case F_V8U8: d[x] = (uint32_t)r[2 * x] | (uint32_t)r[2 * x + 1] << 8 | 0x7f7f0000u; break;
                                     // GF_RGBA8S rows [u, v, 127, 127]: D3D9 samples signed b/127, z = w = 1
        default: d[x] = 0xffff00ffu; break;
        }
    }
}
static uint32_t gf_bytes(uint32_t g) {
    switch (g) {
    case GF_RGBA16F: case GF_RG32F: return 8;
    case GF_RGBA32F: return 16;
    case GF_R16F: return 2;
    default: return 4;
    }
}
// Send a box of a surface/volume's CPU copy to its GPU image: rows y0..y1 (texels), slices z0..z1.
static void upload(Obj *s, uint32_t y0, uint32_t y1, uint32_t z0, uint32_t z1) {
    Ctx *c = g_ctx;
    uint32_t id = img_id(s);
    if (!id || !s->mem) return;
    int direct;
    uint32_t g = gf_of(s->fmt, &direct);
    if (g == GF_DEPTH || g == GF_NONE) return;
    if (is_dxt(s->fmt)) { y0 &= ~3u; y1 = (y1 + 3) & ~3u; }
    if (y1 > s->h) y1 = s->h;
    if (y0 >= y1 || z0 >= z1) return;
    uint32_t brows = is_dxt(s->fmt) ? (y1 - y0 + 3) / 4 : y1 - y0;
    uint32_t r0 = is_dxt(s->fmt) ? y0 / 4 : y0;
    uint32_t bpr = direct ? pitch_of(s->fmt, s->w) : ((s->w * gf_bytes(g) + 3u) & ~3u);
    uint32_t slice = s->d > 1 ? s->slice : s->pitch * rows_of(s->fmt, s->h);
    uint32_t n = bpr * brows * (z1 - z0), off;
    uint8_t *dst = gpu_blob(n ? n : 4, &off);
    const uint8_t *src = (const uint8_t *)G(s->mem);
    for (uint32_t z = z0; z < z1; z++) for (uint32_t r = 0; r < brows; r++) {
        const uint8_t *row = src + (size_t)z * slice + (size_t)(r0 + r) * s->pitch;
        uint8_t *o = dst + ((size_t)(z - z0) * brows + r) * bpr;
        if (direct) memcpy(o, row, bpr);
        else convert_row(s->fmt, row, s->w, o);
    }
    uint32_t layer = s->container ? (s->d > 1 ? z0 : s->layer) : 0;
    if (own_on() && own_can(s) && y0 == 0 && y1 == s->h && z0 == 0 && z1 == 1) {
        layer |= 0x10000u;                                  // tell web/gpu.js to store this full level in OPFS ownStore
        if (own_backed) own_backed[s - objs] = 1;
    } else if (own_backed && s->iface == I_SURFACE) {
        own_backed[s - objs] = 0;
    }
    uint32_t w10[10] = {id, img_lvl(s) & 255u, layer, 0, y0, s->w, y1 - y0,
                        z1 - z0, bpr, off};
    gpu_cmd(GPU_TEXDATA, 10, w10);
    flush_big();
}

// RN_TEX_TELEMETRY=1: read-only D3DPOOL_MANAGED texture mutation / READONLY lock counters, one [TEX-TEL] line per 10 s.
// Side arrays indexed by object slot (Obj and the snapshot format are untouched); off = one predicted branch per hook.
#define TEL_SEEN 1u      // texture: counted as created
#define TEL_LATE 2u      // texture: write lock > 2 s after creation
#define TEL_REMUT 4u     // texture: late write to a level that had already been written
#define TEL_WRITTEN 8u   // level: has had a write lock
static int tel_on = -1;
static uint8_t *tel_fl;
static uint32_t *tel_born;          // texture slot: creation time, ms since tel_t0
static uint32_t *tel_last;          // texture slot: last_write_ms (creation or non-READONLY lock), same clock
static uint32_t *tel_writes;        // texture slot: write locks > 2 s after creation
static uint64_t tel_t0, tel_next, tel_prev;
static int tel_drop_mip0;            // RN_DROP_MIP0=1 at init (printed as preset=)
static uint32_t cpu_size(const Obj *o);
static struct {
    uint32_t created, late, remut, late_w, ro_man, ro_all;    // late_w, ro_*: current window
    uint64_t bytes, ro_man_after, ro_all_after;               // *_after: READONLY locks past t = 10 s
} tel;
static int tel_init(void) {
    const char *e = getenv("RN_TEX_TELEMETRY");
    if (e && !strcmp(e, "1")) {
        tel_fl = calloc(MAXOBJ, 1); tel_born = calloc(MAXOBJ, sizeof *tel_born);
        tel_last = calloc(MAXOBJ, sizeof *tel_last); tel_writes = calloc(MAXOBJ, sizeof *tel_writes);
        tel_t0 = tel_prev = now_us(); tel_next = tel_t0 + 10000000u;
        const char *d = getenv("RN_DROP_MIP0");
        tel_drop_mip0 = d && !strcmp(d, "1");
    }
    return tel_on = tel_fl && tel_born && tel_last && tel_writes;
}
#define TEL_ON() __builtin_expect(tel_on != 0, 0) && (tel_on > 0 || tel_init())
static void tel_create(const Obj *t, uint32_t nlevels) {
    uint32_t k = id_of(t) - 1;
    memset(tel_fl + t->level0, 0, nlevels);
    tel_fl[k] = TEL_SEEN; tel_born[k] = (uint32_t)((now_us() - tel_t0) / 1000u);
    tel_last[k] = tel_born[k]; tel_writes[k] = 0;
    tel.created++; tel.bytes += t->size;
}
static void tel_lock(const Obj *s, uint32_t flags) {
    uint32_t ms = (uint32_t)((now_us() - tel_t0) / 1000u), ro = flags & 0x10u;
    int managed = s->container && s->pool == POOL_MANAGED;
    if (ro) {
        tel.ro_all++; tel.ro_man += managed;
        if (ms > 10000u) { tel.ro_all_after++; tel.ro_man_after += managed; }
        return;
    }
    if (!managed) return;
    uint32_t k = s->container - 1, lv = id_of(s) - 1;
    if (!(tel_fl[k] & TEL_SEEN)) { tel_fl[k] = TEL_SEEN; tel_born[k] = 0; tel.created++; tel.bytes += objs[k].size; }  // restored
    tel_last[k] = ms;
    if (ms - tel_born[k] > 2000u) {
        tel.late_w++; tel_writes[k]++;
        if (!(tel_fl[k] & TEL_LATE)) { tel_fl[k] |= TEL_LATE; tel.late++; }
        if ((tel_fl[lv] & TEL_WRITTEN) && !(tel_fl[k] & TEL_REMUT)) { tel_fl[k] |= TEL_REMUT; tel.remut++; }
    }
    tel_fl[lv] |= TEL_WRITTEN;
}
static void tel_tick(void) {
    uint64_t now = now_us();
    if (now < tel_next) return;
    double win = (double)(now - tel_prev) / 1e6, t = (double)(now - tel_t0) / 1e6, after = t > 10.5 ? t - 10.0 : 0.0;
    uint32_t live = 0, kind[3] = {0, 0, 0};
    uint64_t live_bytes = 0, q30_bytes = 0, q10_bytes = 0;
    uint32_t q30 = 0, q10 = 0, ms = (uint32_t)((now - tel_t0) / 1000u);
    uint64_t alloc_bytes = 0, q30_alloc_bytes = 0;   // CPU mirrors actually held (level mem), not logical size
    uint32_t q30_alloc = 0;
    int best[3] = {-1, -1, -1};          // live managed slots with the most late write locks
    for (int k = 0; k < nobjs; k++) {
        const Obj *o = &objs[k];
        if (o->pool != POOL_MANAGED || !o->levels || (o->iface != I_TEXTURE && o->iface != I_CUBE && o->iface != I_VOLTEX)) continue;
        live++; live_bytes += o->size; kind[o->iface == I_TEXTURE ? 0 : o->iface == I_CUBE ? 1 : 2]++;
        uint32_t idle = ms >= tel_last[k] ? ms - tel_last[k] : 0;   // clock rewound by a snapshot: not quiet
        uint64_t held = 0;
        for (uint32_t l = 0, n = o->levels * (o->iface == I_CUBE ? 6u : 1u); l < n; l++) {
            const Obj *lv = &objs[o->level0 + l];
            if (lv->mem) held += cpu_size(lv);
        }
        alloc_bytes += held;
        if (idle >= 30000u) { q30++; q30_bytes += o->size; q30_alloc += held != 0; q30_alloc_bytes += held; }
        if (idle >= 10000u) { q10++; q10_bytes += o->size; }
        for (int i = 0, cur = k; tel_writes[k] && i < 3; i++)
            if (best[i] < 0 || tel_writes[cur] > tel_writes[best[i]]) { int tmp = best[i]; best[i] = cur; cur = tmp; if (cur < 0) break; }
    }
    char mut[192] = "none";          // slot:writes(WxHxD,levels,format as D3DFORMAT hex)
    for (int i = 0, len = 0; i < 3 && best[i] >= 0; i++) {
        const Obj *o = &objs[best[i]];
        len += snprintf(mut + len, sizeof mut - (size_t)len, "%s%d:%u(%ux%ux%u,L%u,f=0x%x)", i ? "," : "", best[i], tel_writes[best[i]],
                        (unsigned)o->w, (unsigned)o->h, (unsigned)o->d, (unsigned)o->levels, (unsigned)o->fmt);
    }
    double n = tel.created ? (double)tel.created : 1.0;
    rn_log("[TEX-TEL] t=%.0fs created=%u/%.1fMiB live=%u/%.1fMiB(2d=%u cube=%u vol=%u) late_write=%u(%.1f%%) rewrite=%u(%.1f%%) "
           "late_wlocks=%.1f/s ro_managed=%.2f/s ro_all=%.2f/s(%.0f/min) ro_after10s_avg=%.2f/%.2f/s "
           "quiet30=%u/%.1fMiB quiet10=%u/%.1fMiB alloc=%.1fMiB quiet30_alloc=%u/%.1fMiB preset=%s top3=%s",
           t, tel.created, (double)tel.bytes / 1048576.0, live, (double)live_bytes / 1048576.0, kind[0], kind[1], kind[2],
           tel.late, 100.0 * tel.late / n, tel.remut, 100.0 * tel.remut / n, tel.late_w / win, tel.ro_man / win,
           tel.ro_all / win, 60.0 * tel.ro_all / win, after ? tel.ro_man_after / after : 0.0, after ? tel.ro_all_after / after : 0.0,
           q30, (double)q30_bytes / 1048576.0, q10, (double)q10_bytes / 1048576.0, (double)alloc_bytes / 1048576.0,
           q30_alloc, (double)q30_alloc_bytes / 1048576.0, tel_drop_mip0 ? "drop_mip0" : "full", mut);
    tel.late_w = tel.ro_man = tel.ro_all = 0;
    tel_prev = now; tel_next = now + 10000000u;
}

static uint32_t new_texture(Ctx *c, int iface, uint32_t w, uint32_t h, uint32_t d, uint32_t levels, uint32_t usage,
                            uint32_t f, uint32_t pool, uint32_t out) {
    if (!w || !h || !d || !out) return D3DERR_INVALIDCALL;
    st(c, out, 0, 4);
    if (w > MAXTEX || h > MAXTEX || d > 2048) return D3DERR_INVALIDCALL;
    if (pool == POOL_MANAGED && (usage & (U_RENDERTARGET | U_DEPTHSTENCIL | U_DYNAMIC))) return D3DERR_INVALIDCALL;
    if ((usage & U_DEPTHSTENCIL) ? !ds_fmt(f) : (usage & U_RENDERTARGET) ? !rt_fmt(f) : !tex_fmt(f) && !ds_fmt(f)) return D3DERR_INVALIDCALL;
    if (iface == I_VOLTEX && (usage & (U_RENDERTARGET | U_DEPTHSTENCIL))) return D3DERR_INVALIDCALL;
    if (f == F_DF16 || f == F_DF24) return D3DERR_INVALIDCALL;
    uint32_t full = mip_count(w, h, d);
    if (usage & U_AUTOGENMIPMAP) { if (pool == POOL_SYSTEMMEM) return D3DERR_INVALIDCALL; if (levels > 1) return D3DERR_INVALIDCALL; levels = full; }
    if (!levels || levels > full) levels = full;
    uint32_t faces = iface == I_CUBE ? 6 : 1;
    if (!reserve(1 + (int)(levels * faces))) return D3DERR_OUTOFVIDEOMEMORY;
    uint32_t g = new_obj(c, iface);
    if (!g) return D3DERR_OUTOFVIDEOMEMORY;
    Obj *t = &objs[top];
    t->w = w; t->h = h; t->d = d; t->fmt = f; t->usage = usage; t->pool = pool; t->levels = levels; t->is_multi = 1;
    t->type = iface == I_TEXTURE ? 3 : iface == I_VOLTEX ? 4 : 5;
    t->level0 = (uint32_t)top + 1;
    uint32_t tk = id_of(t);
    int lockable = !(usage & (U_RENDERTARGET | U_DEPTHSTENCIL)) && (pool != POOL_DEFAULT || (usage & U_DYNAMIC));
    for (uint32_t face = 0; face < faces; face++) for (uint32_t l = 0; l < levels; l++) {
        uint32_t lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1, ld_ = d >> l ? d >> l : 1;
        if (iface == I_VOLTEX) {
            new_obj(c, I_VOLUME);
            Obj *v = &objs[top];
            v->w = lw; v->h = lh; v->d = ld_; v->fmt = f; v->usage = usage; v->pool = pool; v->type = 2; v->lockable = lockable;
            v->pitch = pitch_of(f, lw); v->slice = v->pitch * rows_of(f, lh); v->size = v->slice * ld_;
        } else {
            new_surface(c, lw, lh, f, usage, pool, lockable);
        }
        Obj *s = &objs[top];
        s->container = tk; s->refs = 0; s->level = l; s->layer = face;
        t->size += s->size;
    }
    if (TEL_ON() && pool == POOL_MANAGED) tel_create(t, levels * faces);
    if (pool != POOL_SYSTEMMEM && pool != POOL_SCRATCH) {
        t->gpu = tk;
        uint32_t gf = gf_of(f, NULL), flags = (usage & (U_RENDERTARGET | U_DEPTHSTENCIL)) ? 1u : 0u;
        t->vram_size = t->size;
        if (iface == I_TEXTURE) {
            // Only the managed, explicitly supplied BC chains. WebGPU requires a
            // block-aligned base. texData rounds the smaller tail mips to whole blocks.
            static int trim = -1;
            if (trim < 0) trim = getenv("RN_DROP_MIP0") && !strcmp(getenv("RN_DROP_MIP0"), "1");
            if (trim && pool == POOL_MANAGED && !usage && levels > 1 && w >= 16 && h >= 16 && !((w | h) & 7) &&
                (f == F_DXT1 || f == F_DXT3 || f == F_DXT5))
                t->vram_size -= objs[t->level0].size;
            gpu_texture(t, gf, flags);
        } else if (iface == I_CUBE) { uint32_t w5[5] = {tk, w, levels, gf, flags}; gpu_cmd(GPU_CUBE, 5, w5); }
        else { uint32_t w6[6] = {tk, w, h, d, levels, gf}; gpu_cmd(GPU_VOLUME, 6, w6); }
        vram_used += t->vram_size;
    }
    st(c, out, g, 4);
    return D3D_OK;
}

static Obj *level_of(Obj *t, uint32_t face, uint32_t l) { return &objs[t->level0 + face * t->levels + l]; }

static uint32_t lock_mem(Obj *o);
// D3DUSAGE_AUTOGENMIPMAP / GenerateMipSubLevels: box-filter the CPU copy of level 0 down the chain (8-bit formats).
static void gen_mips(Obj *t) {
    Ctx *c = g_ctx;
    if (!(t->usage & U_AUTOGENMIPMAP) || t->iface == I_VOLTEX) return;
    uint32_t faces = t->iface == I_CUBE ? 6 : 1;
    for (uint32_t f = 0; f < faces; f++) for (uint32_t l = 1; l < t->levels; l++) {
        Obj *a = level_of(t, f, l - 1), *b = level_of(t, f, l);
        if (!a->mem || fmt_bits(a->fmt) != 32 || is_dxt(a->fmt)) continue;
        lock_mem(b);
        const uint8_t *s = (const uint8_t *)G(a->mem); uint8_t *d = (uint8_t *)G(b->mem);
        for (uint32_t y = 0; y < b->h; y++) for (uint32_t x = 0; x < b->w; x++) for (int ch = 0; ch < 4; ch++) {
            uint32_t sx = 2 * x < a->w ? 2 * x : a->w - 1, sy = 2 * y < a->h ? 2 * y : a->h - 1;
            uint32_t sx1 = sx + 1 < a->w ? sx + 1 : sx, sy1 = sy + 1 < a->h ? sy + 1 : sy;
            uint32_t v = s[sy * a->pitch + 4 * sx + ch] + s[sy * a->pitch + 4 * sx1 + ch] +
                         s[sy1 * a->pitch + 4 * sx + ch] + s[sy1 * a->pitch + 4 * sx1 + ch];
            d[y * b->pitch + 4 * x + ch] = (uint8_t)((v + 2) / 4);
        }
        upload(b, 0, b->h, 0, 1);
    }
}

// A surface or texture level's CPU copy ends with one spare row (of blocks). GOG Chapter 15 fills a 128x128 G16R16
// SYSTEMMEM texture through its LockRect wrapper 0x0179fe90 (ra 0x0179feb2) with 129 rows: 512 bytes past the level, which
// on Windows land in the runtime's storage after it (the next mip level, INFERENCE) and here landed in the next guest heap
// block, often a d3d9 COM object (8 bytes: vtable, index), so the render thread later called through a clobbered vtable
// (bad IDirect3DVertexDeclaration9 / IDirect3DVertexShader9, a null Lock) at 202 s.
static uint32_t slack(const Obj *o) { return o->iface == I_SURFACE || o->iface == I_VOLUME ? o->pitch : 0; }
static uint32_t cpu_size(const Obj *o) { return (o->size ? o->size : 16) + slack(o); }

static uint32_t lock_mem(Obj *o) {
    if (o->mem) return o->mem;
    o->mem = guest_alloc(cpu_size(o));
    return o->mem;
}

// Single-owner D3DPOOL_MANAGED with OPFS cold backing store.
// Default ON whenever web/gpu.js reports OPFS SyncAccessHandle ready (box.own_ready == 1); RN_GPU_OWNS=0 disables,
// RN_GPU_OWNS=1 forces even without OPFS (VRAM readback fallback).
// Textures drop their guest CPU copy at UnlockRect (GPU_TEXDATA bit 16 already stored the bytes in OPFS); static VBs/IBs
// drop after OWN_QUIET presents without a Lock (GPU_OWN_STORE writes to OPFS, budgeted at 2 MiB/frame). Lock() and
// Quick Save read back directly from OPFS without stalling the GPU pipeline; GPU_RESTORE reloads from OPFS on device lost.
enum { OWN_QUIET = 120, OWN_SCAN = 1024, OWN_SITES = 24, OWN_SWEEP_BUDGET = 2u << 20 };
static uint32_t *own_last, *own_sum;
static uint8_t *own_backed;
static uint8_t *own_pin;                       // a buffer that was read back once is written in parts by the game: its copy stays
static struct { uint32_t gone, relock, whole, skip; uint64_t bytes, dropped; double ms;
    struct { uint32_t n; uint64_t bytes; double ms; } k[3];
    struct { uint32_t ra, flags, kind, n; uint64_t bytes; } at[OWN_SITES]; } own_n;
static uint32_t own_quiet;
static int own_opfs, own_dead;                 // started on the page's disk store | that store broke: no copy is dropped any more
static int own_draining;                       // 0 normal, 1 disk-full drain -> own_dead, 2 save-prep drain, 3 save-prep paused
static int own_drain_k;
static uint32_t own_drain_n, own_drain_no;
static uint64_t own_drain_bytes, own_drain_t0;
static int own_on(void) {
    static int on = -1;
    if (own_dead) return 0;
    if (on >= 0) return on;
    const char *e = getenv("RN_GPU_OWNS");
    int want = -1;
    if (e && !strcmp(e, "0")) want = 0;
    else if (e && !strcmp(e, "1")) want = 1;
    else {
        int rdy = gpu_own_ready();
        if (rdy == 0) return 0;                             // wait for web/gpu.js startup probe
        want = own_opfs = (rdy == 1);
    }
    if (want) {
        own_last = calloc(MAXOBJ, 4);
        own_backed = calloc(MAXOBJ, 1);
        own_pin = calloc(MAXOBJ, 1);
        want = own_last && own_backed && own_pin;
        if ((e = getenv("RN_OWN_QUIET"))) own_quiet = (uint32_t)atoi(e);
        if (want) rn_log("d3d9: single-owner MANAGED resources ON (opfs=%d, quiet=%u)", gpu_own_ready() == 1, own_quiet);
    }
    return on = want;
}
static int own_gone(const Obj *o) { return own_last && (own_last[o - objs] >> 31); }
static void own_reset(Obj *o) {
    if (own_gone(o)) { own_n.gone--; own_n.bytes -= cpu_size(o); }
    if (own_last) own_last[o - objs] = 0;
    if (own_backed) own_backed[o - objs] = 0;
    if (own_pin) own_pin[o - objs] = 0;
    if (own_sum) own_sum[o - objs] = 0;
}
static void own_touch(Obj *o) { if (own_on() && !own_gone(o)) own_last[o - objs] = (dev.frames + 1u) & 0x7fffffffu; }
static int own_can(Obj *o) {
    if (!o->mem || o->locked || o->destroyed || o->size < 4096) return 0;
    if (o->iface == I_VB || o->iface == I_IB) return o->pool == POOL_MANAGED && o->gpu && !(own_pin && own_pin[o - objs]);
    if (o->iface != I_SURFACE || !o->container) return 0;
    const Obj *t = owner(o); int direct;
    if (t->pool != POOL_MANAGED || t->iface == I_VOLTEX || (t->usage & U_AUTOGENMIPMAP) || !img_id(o)) return 0;
    uint32_t g = gf_of(o->fmt, &direct);
    if (!direct || g == GF_DEPTH || g == GF_NONE) return 0;
    return !is_dxt(o->fmt) || !((o->w | o->h) & 3);
}
static uint32_t own_same, own_diff;
static uint32_t own_hash(Obj *o) {
    Ctx *c = g_ctx;
    uint32_t h = 2166136261u, row = o->size, n = 1, step = 0;
    if (o->iface == I_SURFACE && !is_dxt(o->fmt)) { row = o->w * fmt_bits(o->fmt) / 8; n = o->h; step = o->pitch; }
    for (uint32_t y = 0; y < n; y++) { const uint8_t *p = (const uint8_t *)G(o->mem + y * step); for (uint32_t i = 0; i < row; i++) h = (h ^ p[i]) * 16777619u; }
    return h | 1u;
}
static void own_check(Obj *o) {
    uint32_t k = (uint32_t)(o - objs);
    if (!own_sum || !own_sum[k] || !o->mem) return;
    if (own_hash(o) == own_sum[k]) own_same++;
    else if (own_diff++ < 40) rn_log("own: CHECK slot %u %s fmt %u %ux%u size %u: readback mismatch", k + 1, iface_name[o->iface], o->fmt, o->w, o->h, o->size);
    own_sum[k] = 0;
}
static uint32_t own_drop(Obj *o) {
    static int chk = -1;
    if (chk < 0) { const char *e = getenv("RN_OWN_CHECK"); chk = e && !strcmp(e, "1") && (own_sum || (own_sum = calloc(MAXOBJ, 4))); }
    if (chk) own_sum[o - objs] = own_hash(o);
    uint32_t stored = 0;
    if (!own_backed[o - objs]) {
        if (o->iface == I_SURFACE) {
            upload(o, 0, o->h, 0, 1);
            stored = o->size;
        } else if (o->iface == I_VB || o->iface == I_IB) {
            Ctx *c = g_ctx;
            uint32_t n = (o->size + 3u) & ~3u, boff;
            uint8_t *p = gpu_blob(n, &boff);
            memcpy(p, G(o->mem), o->size);
            if (n > o->size) memset(p + o->size, 0, n - o->size);
            uint32_t w3[3] = {o->gpu, o->size, boff};
            gpu_cmd(GPU_OWN_STORE, 3, w3);
            own_backed[o - objs] = 1;
            flush_big();
            stored = o->size;
        }
    }
    own_n.gone++; own_n.bytes += cpu_size(o); own_n.dropped += cpu_size(o);
    drop_mem(o);
    own_last[o - objs] = 1u << 31;
    return stored;
}
static int own_mem(Obj *o) {
    if (!lock_mem(o)) return 0;
    own_n.gone--; own_n.bytes -= cpu_size(o);
    own_last[o - objs] = (dev.frames + 1u) & 0x7fffffffu;
    return 1;
}
static int own_ask(Obj *o) {
    Ctx *c = g_ctx;
    if (!own_mem(o)) return 0;
    if (o->iface != I_SURFACE) gpu_read_q(o->gpu, 0, 0, 0, (o->size + 3u) & ~3u, 0, G(o->mem));
    else gpu_read_q(img_id(o), img_lvl(o) & 255, img_lvl(o) >> 8, o->w, o->h, o->pitch, G(o->mem));
    return 1;
}
static void own_wait(void) {
    submit(0);
    int had = rn_hl_held, dd = d3d9_release_all();
    if (had) gil_release();
    gpu_wait_read();
    if (had) gil_acquire();
    d3d9_reacquire(dd);
}
static int own_gm(void) { if (!rn_par || rn_hl_held) return 0; int dd = d3d9_release_all(); gil_acquire(); d3d9_reacquire(dd); return 1; }
static void own_ungm(int took) { if (took) { int dd = d3d9_release_all(); gil_release(); d3d9_reacquire(dd); } }
// The game's texture copy (mafia2.exe 0x017ad538..0x017ad5c4) locks each level whole with no flag and memcpys every row into it: it
// never reads. A mark put in place of the old bytes survived in 0 of 6,977 of its locks (113 MB) over a city lap, and reading those
// bytes back cost 1.5 s of short waits, with frames of 519 ms. Its caller address stands for D3DLOCK_DISCARD.
enum { LOCK_WRAPPER_RA = 0x0179feb2, TEXCOPY_RA = 0x017ad56d };
static int own_back(Obj *o, int whole, uint32_t flags, uint32_t ra) {
    if (!own_gone(o)) return 1;
    int took = own_gm(), ok = 1;
    if (own_gone(o)) {
        if (whole && ((flags & 0x2000u) || ra == TEXCOPY_RA)) { if ((ok = own_mem(o))) { own_n.skip++; if (own_sum) own_sum[o - objs] = 0; } }
        else {
            double t = (double)now_us();
            wait_slot();
            if ((ok = own_ask(o))) {
                own_wait(); own_check(o);
                int k = o->iface == I_VB ? 1 : o->iface == I_IB ? 2 : 0, i = 0;
                t = ((double)now_us() - t) / 1000;
                if (k) own_pin[o - objs] = 1;          // paid the readback once: keep this CPU copy instead of dropping it again
                own_n.relock++; own_n.whole += (uint32_t)whole; own_n.ms += t;
                own_n.k[k].n++; own_n.k[k].bytes += o->size; own_n.k[k].ms += t;
                flags = flags << 1 | (uint32_t)whole;
                while (i < OWN_SITES - 1 && own_n.at[i].n && (own_n.at[i].ra != ra || own_n.at[i].flags != flags || own_n.at[i].kind != (uint32_t)k)) i++;
                own_n.at[i].ra = ra; own_n.at[i].flags = flags; own_n.at[i].kind = (uint32_t)k; own_n.at[i].n++; own_n.at[i].bytes += o->size;
            }
        }
    }
    own_ungm(took);
    return ok;
}
static int d3d9_own_step(uint32_t budget_us, uint32_t max_bytes) {
    if (!own_last || !own_n.gone) { own_drain_k = nobjs; return 1; }
    uint64_t t0 = now_us(), bytes = 0;
    uint32_t batch = 0;
    while (own_drain_k < nobjs) {
        int k = own_drain_k++;
        if (!own_gone(&objs[k])) continue;
        if (!own_ask(&objs[k])) { own_drain_no++; continue; }
        uint32_t sz = objs[k].size;
        bytes += sz; own_drain_bytes += sz; own_drain_n++;
        if (++batch >= 16 || bytes >= max_bytes) {
            own_wait();
            batch = 0;
            if (bytes >= max_bytes || now_us() - t0 >= budget_us) break;
        }
    }
    if (batch) own_wait();
    return own_drain_k >= nobjs || !own_n.gone;
}
void d3d9_own_drain_start(void) {
    if (!own_last || !own_n.gone || own_draining == 1) return;
    if (own_draining == 2 || own_draining == 3) { own_drain_t0 = now_us(); return; }
    own_draining = 2; own_drain_k = 0; own_drain_n = own_drain_no = 0;
    own_drain_bytes = 0; own_drain_t0 = now_us();
}
void d3d9_own_drain_cancel(void) {
    if (own_draining == 2 || own_draining == 3) own_draining = 0;
}
int d3d9_own_all(void) {
    if (own_draining == 2 || own_draining == 3) own_draining = 0;
    if (!own_last || !own_n.gone) return 1;
    uint32_t n = 0, no = 0; uint64_t t = now_us(), bytes = 0;
    for (int k = 0; k < nobjs; k++) if (own_gone(&objs[k])) {
        if (!own_ask(&objs[k])) { no++; continue; }
        bytes += objs[k].size;
        if (!(++n & 63)) own_wait();
    }
    own_wait();
    if (own_sum) { for (int k = 0; k < nobjs; k++) if (!own_gone(&objs[k])) own_check(&objs[k]); rn_log("own: CHECK %u same, %u different", own_same, own_diff); }
    // Every copy is back in WASM memory: truncate OPFS backing file to free ~170 MB of OPFS quota before quick.rnsnap writes.
    if (!no && own_backed) {
        memset(own_backed, 0, MAXOBJ);
        uint32_t w4[4] = {0, 0, 0, 2};
        gpu_cmd(GPU_OWN_RESTORE, 4, w4);
        submit(0);
    }
    rn_log("d3d9: %u copies (%.1f MB) restored before save in %.0f ms, %u without memory", n, (double)bytes / 1048576, (double)(now_us() - t) / 1000, no);
    return !no;
}
uint32_t d3d9_own_gone(void) { return own_n.gone; }
static void own_sweep(void) {
    static int at;
    if (!own_on() || !nobjs) return;
    int took = own_gm();
    // The player's disk filled up: restore all dropped copies incrementally (<=3 ms / 4 MiB per Present) instead of stalling one frame 378-636 ms.
    if (own_opfs && gpu_own_ready() == 2 && own_draining != 1) {
        own_draining = 1; own_drain_k = 0; own_drain_n = own_drain_no = 0;
        own_drain_bytes = 0; own_drain_t0 = now_us();
    }
    if (own_draining == 3) {
        if (now_us() - own_drain_t0 > 30000000ull) own_draining = 0;   // safety release if save never came
        own_ungm(took);
        return;
    }
    if (own_draining) {
        wait_slot();
        if (d3d9_own_step(3000, 4u << 20)) {
            if (!own_drain_no && own_backed) {
                memset(own_backed, 0, MAXOBJ);
                uint32_t w4[4] = {0, 0, 0, 2};
                gpu_cmd(GPU_OWN_RESTORE, 4, w4);
                submit(0);
            }
            if (own_draining == 1) {
                own_dead = 1;
                own_draining = 0;
                rn_log("d3d9: disk store broken, single-owner resources OFF (%u copies, %.1f MB restored over %.0f ms, %s)",
                       own_drain_n, (double)own_drain_bytes / 1048576, (double)(now_us() - own_drain_t0) / 1000,
                       !own_drain_no ? "every copy is back" : "some copies stay on the GPU: no memory");
            } else {
                rn_log("d3d9: %u copies (%.1f MB) drained before save over %.0f ms, %u without memory",
                       own_drain_n, (double)own_drain_bytes / 1048576, (double)(now_us() - own_drain_t0) / 1000, own_drain_no);
                own_drain_t0 = now_us();
                own_draining = 3;   // stay paused until save completes or cancels so nothing re-drops before stop
            }
        }
        own_ungm(took);
        return;
    }
    uint32_t budget = OWN_SWEEP_BUDGET;
    for (int i = 0; i < OWN_SCAN && i < nobjs; i++) {
        if (++at >= nobjs) at = 0;
        Obj *o = &objs[at];
        if ((own_last[at] >> 31) || !own_can(o)) continue;
        if (!own_last[at]) own_touch(o);
        else if (dev.frames + 1u - own_last[at] > (o->iface == I_SURFACE ? own_quiet : OWN_QUIET)) {
            uint32_t s = own_drop(o);
            if (s >= budget) break;
            budget -= s;
        }
    }
    own_ungm(took);
    if (dev.frames % 600) return;
    rn_log("own: %u copies gone (%.1f MB), %.1f MB dropped so far, %u locks read back (%u whole) in %.0f ms, %u discards not read; "
           "tex %u %.1f MB %.0f ms, vb %u %.1f MB %.0f ms, ib %u %.1f MB %.0f ms", own_n.gone, (double)own_n.bytes / 1048576,
           (double)own_n.dropped / 1048576, own_n.relock, own_n.whole, own_n.ms, own_n.skip,
           own_n.k[0].n, (double)own_n.k[0].bytes / 1048576, own_n.k[0].ms, own_n.k[1].n, (double)own_n.k[1].bytes / 1048576, own_n.k[1].ms,
           own_n.k[2].n, (double)own_n.k[2].bytes / 1048576, own_n.k[2].ms);
    for (int i = 0; i < OWN_SITES && own_n.at[i].n; i++)
        rn_log("own:   Lock from %08x flags %#x %s %s: %u, %.1f MB", own_n.at[i].ra, own_n.at[i].flags >> 1, own_n.at[i].flags & 1 ? "whole" : "part",
               own_n.at[i].kind == 1 ? "vb" : own_n.at[i].kind ? "ib" : "tex", own_n.at[i].n, (double)own_n.at[i].bytes / 1048576);
}

// LockRect of a surface: pitch and the pointer to (x, y). A GPU-only surface (render target) is read back first.
static uint32_t lock_rect(Ctx *c, Obj *s, uint32_t out, uint32_t rect, uint32_t flags) {
    if (!out || s->locked) return D3DERR_INVALIDCALL;
    if (!s->lockable && s->pool == POOL_DEFAULT) return D3DERR_INVALIDCALL;
    if ((flags & 0x10) && s->container && !s->level && gpu_base(owner(s))) {
        static int warned;
        if (!warned++) rn_log("d3d9: RN_DROP_MIP0 cannot read back a discarded level 0");
        if (TEL_ON()) tel_lock(s, flags);   // count the refused READONLY attempt too
        return D3DERR_INVALIDCALL;
    }
    uint32_t off = 0, y0 = 0, y1 = s->h;
    if (rect) {
        int32_t r[4]; memcpy(r, G(rect), 16);
        if (r[0] < 0 || r[1] < 0 || r[2] > (int32_t)s->w || r[3] > (int32_t)s->h || r[0] >= r[2] || r[1] >= r[3]) return D3DERR_INVALIDCALL;
        uint32_t x = (uint32_t)r[0], y = (uint32_t)r[1];
        off = is_dxt(s->fmt) ? (y / 4) * s->pitch + (x / 4) * (s->fmt == F_DXT1 ? 8u : 16u) : y * s->pitch + x * (fmt_bits(s->fmt) / 8);
        y0 = (uint32_t)r[1]; y1 = (uint32_t)r[3];
    }
    uint32_t ra = ld(c, c->r[ESP], 4);
    if (ra == LOCK_WRAPPER_RA) ra = ld(c, c->r[ESP] + 0x20, 4);     // the game's LockRect wrapper 0x0179fe90 (8 bytes of locals): its caller
    if (!own_back(s, !rect, flags, ra)) return D3DERR_OUTOFVIDEOMEMORY;
    int fresh = !s->mem;
    if (!lock_mem(s)) return D3DERR_OUTOFVIDEOMEMORY;
    if (fresh && img_id(s) && (s->usage & (U_RENDERTARGET | U_DEPTHSTENCIL)) && !(flags & 0x2000u)) {
        // Lockable render target: its current contents (D3DLOCK_DISCARD skips the read).
        read_now(img_id(s), img_lvl(s), s->w, s->h, s->pitch, G(s->mem));
    }
    s->locked = 1; s->lock_flags = (int)flags; s->lock_lo = y0; s->lock_hi = y1; s->lock_ra = ld(c, c->r[ESP], 4);
    if (TEL_ON()) tel_lock(s, flags);
    st(c, out, s->pitch, 4); st(c, out + 4, s->mem + off, 4);
    return D3D_OK;
}
static uint32_t unlock_rect(Obj *s) {
    if (!s->locked) return D3DERR_INVALIDCALL;
    s->locked = 0;
    if (s->container && !s->level && gpu_base(owner(s))) {
        // A full-sized scratch allocation per outstanding lock, also for GetSurfaceLevel.
        // Its bytes are deliberately discarded: this mode assumes write-only mip 0.
        drop_mem(s);
        return D3D_OK;
    }
    if (!(s->lock_flags & 0x10)) {                          // D3DLOCK_READONLY: nothing changed
        int full = own_on() && own_can(s) && !own_quiet;
        upload(s, full ? 0 : s->lock_lo, full ? s->h : s->lock_hi, 0, 1);
        if (s->container && s->level == 0 && !(s->lock_flags & 0x8000)) gen_mips(&objs[s->container - 1]);
    }
    if (own_on() && own_can(s)) { if (own_quiet) own_touch(s); else own_drop(s); }
    return D3D_OK;
}
static uint32_t lock_box(Ctx *c, Obj *v, uint32_t out, uint32_t box, uint32_t flags) {
    if (!out || v->locked) return D3DERR_INVALIDCALL;
    uint32_t off = 0, z0 = 0, z1 = v->d;
    if (box) {
        uint32_t b[6]; memcpy(b, G(box), 24);   // Left, Top, Right, Bottom, Front, Back
        if (b[0] >= b[2] || b[1] >= b[3] || b[4] >= b[5] || b[2] > v->w || b[3] > v->h || b[5] > v->d) return D3DERR_INVALIDCALL;
        off = b[4] * v->slice + (is_dxt(v->fmt) ? (b[1] / 4) * v->pitch + (b[0] / 4) * (v->fmt == F_DXT1 ? 8u : 16u)
                                                 : b[1] * v->pitch + b[0] * (fmt_bits(v->fmt) / 8));
        z0 = b[4]; z1 = b[5];
    }
    lock_mem(v);
    v->locked = 1; v->lock_flags = (int)flags; v->lock_lo = z0; v->lock_hi = z1; v->lock_ra = ld(c, c->r[ESP], 4);
    if (TEL_ON()) tel_lock(v, flags);
    st(c, out, v->pitch, 4); st(c, out + 4, v->slice, 4); st(c, out + 8, v->mem + off, 4);
    return D3D_OK;
}
static uint32_t unlock_box(Obj *v) {
    if (!v->locked) return D3DERR_INVALIDCALL;
    v->locked = 0;
    if (!(v->lock_flags & 0x10)) upload(v, 0, v->h, v->lock_lo, v->lock_hi);
    return D3D_OK;
}
static void surface_desc(Ctx *c, Obj *o, uint32_t p) {
    uint32_t d[8] = {o->fmt, 1, o->usage, o->pool, 0, 0, o->w, o->h};
    memcpy(G(p), d, 32);
}
static void volume_desc(Ctx *c, Obj *o, uint32_t p) {
    uint32_t d[7] = {o->fmt, 2, o->usage, o->pool, o->w, o->h, o->d};
    memcpy(G(p), d, 28);
}

static uint32_t ref_out(Ctx *c, uint32_t out, uint32_t k1) {
    Obj *o = obj_k(k1);
    if (!out) return D3DERR_INVALIDCALL;
    if (!o) { st(c, out, 0, 4); return D3DERR_NOTFOUND; }
    owner(o)->refs++;
    st(c, out, o->guest, 4);
    return D3D_OK;
}

static uint32_t IDirect3DSurface9_GetContainer(Ctx *c) {
    SELF(I_SURFACE);
    if (!ARG(2)) return D3DERR_INVALIDCALL;
    // A level's container is its texture; a standalone surface's is the device (or the swap chain: back buffers).
    if (o->container) return unk_QueryInterface((st(c, c->r[ESP] + 4, objs[o->container - 1].guest, 4), c));
    if (id_of(o) == dev.backbuf && dev.swapchain) return ref_out(c, ARG(2), dev.swapchain);
    return unk_QueryInterface((st(c, c->r[ESP] + 4, dev.guest, 4), c));
}
static uint32_t IDirect3DSurface9_GetDesc(Ctx *c) { SELF(I_SURFACE); if (!ARG(1)) return D3DERR_INVALIDCALL; surface_desc(c, o, ARG(1)); return D3D_OK; }
static uint32_t IDirect3DSurface9_LockRect(Ctx *c) { SELF(I_SURFACE); return lock_rect(c, o, ARG(1), ARG(2), ARG(3)); }
static uint32_t IDirect3DSurface9_UnlockRect(Ctx *c) { SELF(I_SURFACE); return unlock_rect(o); }
// GetDC: D3D9 allows it on X8R8G8B8/R5G6B5/... surfaces; the game imports no GDI drawing into surfaces (census), so a
// DC handle the GDI host does not know is returned and ReleaseDC re-uploads the surface.
static uint32_t IDirect3DSurface9_GetDC(Ctx *c) {
    SELF(I_SURFACE);
    if (!ARG(1) || o->locked) return D3DERR_INVALIDCALL;
    if (!(o->fmt == F_X8R8G8B8 || o->fmt == F_A8R8G8B8 || o->fmt == F_R5G6B5 || o->fmt == F_X1R5G5B5 || o->fmt == F_A1R5G5B5 || o->fmt == F_R8G8B8))
        return D3DERR_INVALIDCALL;
    lock_mem(o); o->locked = 2;
    if (TEL_ON()) tel_lock(o, 0);
    st(c, ARG(1), 0xd3d90000u | id_of(o), 4);
    return D3D_OK;
}
static uint32_t IDirect3DSurface9_ReleaseDC(Ctx *c) {
    SELF(I_SURFACE);
    if (o->locked != 2 || ARG(1) != (0xd3d90000u | id_of(o))) return D3DERR_INVALIDCALL;
    o->locked = 0; upload(o, 0, o->h, 0, 1);
    return D3D_OK;
}
static uint32_t IDirect3DVolume9_GetContainer(Ctx *c) {
    SELF(I_VOLUME);
    if (!ARG(2)) return D3DERR_INVALIDCALL;
    return unk_QueryInterface((st(c, c->r[ESP] + 4, objs[o->container - 1].guest, 4), c));
}
static uint32_t IDirect3DVolume9_GetDesc(Ctx *c) { SELF(I_VOLUME); if (!ARG(1)) return D3DERR_INVALIDCALL; volume_desc(c, o, ARG(1)); return D3D_OK; }
static uint32_t IDirect3DVolume9_LockBox(Ctx *c) { SELF(I_VOLUME); return lock_box(c, o, ARG(1), ARG(2), ARG(3)); }
static uint32_t IDirect3DVolume9_UnlockBox(Ctx *c) { SELF(I_VOLUME); return unlock_box(o); }

static uint32_t IDirect3DTexture9_GetLevelDesc(Ctx *c) { SELF(I_TEXTURE); if (ARG(1) >= o->levels || !ARG(2)) return D3DERR_INVALIDCALL; surface_desc(c, level_of(o, 0, ARG(1)), ARG(2)); return D3D_OK; }
static uint32_t IDirect3DTexture9_GetSurfaceLevel(Ctx *c) { SELF(I_TEXTURE); if (ARG(1) >= o->levels || !ARG(2)) return D3DERR_INVALIDCALL; return ref_out(c, ARG(2), id_of(level_of(o, 0, ARG(1)))); }
static uint32_t IDirect3DTexture9_LockRect(Ctx *c) { SELF(I_TEXTURE); if (ARG(1) >= o->levels) return D3DERR_INVALIDCALL; return lock_rect(c, level_of(o, 0, ARG(1)), ARG(2), ARG(3), ARG(4)); }
static uint32_t IDirect3DTexture9_UnlockRect(Ctx *c) { SELF(I_TEXTURE); if (ARG(1) >= o->levels) return D3DERR_INVALIDCALL; return unlock_rect(level_of(o, 0, ARG(1))); }
static uint32_t IDirect3DTexture9_AddDirtyRect(Ctx *c) { SELF(I_TEXTURE); return D3D_OK; }
static uint32_t IDirect3DVolumeTexture9_GetLevelDesc(Ctx *c) { SELF(I_VOLTEX); if (ARG(1) >= o->levels || !ARG(2)) return D3DERR_INVALIDCALL; volume_desc(c, level_of(o, 0, ARG(1)), ARG(2)); return D3D_OK; }
static uint32_t IDirect3DVolumeTexture9_GetVolumeLevel(Ctx *c) { SELF(I_VOLTEX); if (ARG(1) >= o->levels || !ARG(2)) return D3DERR_INVALIDCALL; return ref_out(c, ARG(2), id_of(level_of(o, 0, ARG(1)))); }
static uint32_t IDirect3DVolumeTexture9_LockBox(Ctx *c) { SELF(I_VOLTEX); if (ARG(1) >= o->levels) return D3DERR_INVALIDCALL; return lock_box(c, level_of(o, 0, ARG(1)), ARG(2), ARG(3), ARG(4)); }
static uint32_t IDirect3DVolumeTexture9_UnlockBox(Ctx *c) { SELF(I_VOLTEX); if (ARG(1) >= o->levels) return D3DERR_INVALIDCALL; return unlock_box(level_of(o, 0, ARG(1))); }
static uint32_t IDirect3DVolumeTexture9_AddDirtyBox(Ctx *c) { SELF(I_VOLTEX); return D3D_OK; }
static uint32_t IDirect3DCubeTexture9_GetLevelDesc(Ctx *c) { SELF(I_CUBE); if (ARG(1) >= o->levels || !ARG(2)) return D3DERR_INVALIDCALL; surface_desc(c, level_of(o, 0, ARG(1)), ARG(2)); return D3D_OK; }
static uint32_t IDirect3DCubeTexture9_GetCubeMapSurface(Ctx *c) { SELF(I_CUBE); if (ARG(1) >= 6 || ARG(2) >= o->levels || !ARG(3)) return D3DERR_INVALIDCALL; return ref_out(c, ARG(3), id_of(level_of(o, ARG(1), ARG(2)))); }
static uint32_t IDirect3DCubeTexture9_LockRect(Ctx *c) { SELF(I_CUBE); if (ARG(1) >= 6 || ARG(2) >= o->levels) return D3DERR_INVALIDCALL; return lock_rect(c, level_of(o, ARG(1), ARG(2)), ARG(3), ARG(4), ARG(5)); }
static uint32_t IDirect3DCubeTexture9_UnlockRect(Ctx *c) { SELF(I_CUBE); if (ARG(1) >= 6 || ARG(2) >= o->levels) return D3DERR_INVALIDCALL; return unlock_rect(level_of(o, ARG(1), ARG(2))); }
static uint32_t IDirect3DCubeTexture9_AddDirtyRect(Ctx *c) { SELF(I_CUBE); return D3D_OK; }

// ---- device creation, swap chain, Reset ----------------------------------------------------------------
static void target_dims(const Obj *rt, uint32_t *w, uint32_t *h) {
    // D3DFMT_NULL (NVIDIA NULL render target): no color surface; viewport and scissor follow the bound depth buffer.
    const Obj *ds = obj_k(dev.ds);
    const Obj *s = (rt && rt->fmt != F_NULL) ? rt : (ds ? ds : rt);
    *w = s ? s->w : 0; *h = s ? s->h : 0;
}
static void reset_viewport(Obj *rt) {
    uint32_t w, h;
    target_dims(rt, &w, &h);
    dev.s.vp = (Viewport){0, 0, w, h, 0.f, 1.f};
    dev.s.scissor[0] = 0; dev.s.scissor[1] = 0; dev.s.scissor[2] = w; dev.s.scissor[3] = h;
    dev_dirty |= DIRTY_UM;
}
static void default_state(void) {
    consts_dirty(3);
    dev_dirty = DIRTY_ALL;
    memo_bind_valid = 0; memo_pipe = 0;
    atomic_store_explicit(&d3d9_has_ps, 0, memory_order_relaxed);
    atomic_store_explicit(&d3d9_recording_flag, 0, memory_order_relaxed);
    State *s = &dev.s;
    memset(s, 0, sizeof *s);
    for (unsigned k = 0; k < sizeof rs_default / sizeof rs_default[0]; k++) s->rs[rs_default[k][0]] = rs_default[k][1];
    s->rs[7] = dev.pp[9] ? 1 : 0;                     // ZENABLE: D3DZB_TRUE with an auto depth stencil
    for (int k = 0; k < 8; k++) {
        uint32_t *t = s->tss[k];
        t[1] = k ? 1 : 4; t[2] = 2; t[3] = 1; t[4] = k ? 1 : 2; t[5] = 2; t[6] = 1; t[11] = (uint32_t)k;
        t[26] = 1; t[27] = 1; t[28] = 1;
    }
    for (int k = 0; k < 16; k++) {
        uint32_t *t = s->ss[k];
        t[1] = t[2] = t[3] = 1; t[5] = t[6] = 1; t[10] = 1;
    }
    for (int m = 0; m < 512; m++) s->xf[m][0] = s->xf[m][5] = s->xf[m][10] = s->xf[m][15] = 1.f;
    for (int k = 0; k < 16; k++) s->stream[k].freq = 1;
    for (int k = 0; k < 4; k++) s->material[k] = 0x3f800000u;   // diffuse (1,1,1,1)
}
static uint32_t take_pp(Ctx *c, uint32_t pp) {
    uint32_t *p = dev.pp;
    if (p[8] && (!p[0] || !p[1])) { p[0] = DESK_W; p[1] = DESK_H; }   // windowed, 0x0: the window's client size
    if (!p[0] || !p[1]) return D3DERR_INVALIDCALL;
    if (p[0] > MAX_SCREEN_W || p[1] > MAX_SCREEN_H) { p[0] = MAX_SCREEN_W; p[1] = MAX_SCREEN_H; }
    if (p[2] == F_UNKNOWN) { if (!p[8]) return D3DERR_INVALIDCALL; p[2] = F_X8R8G8B8; }
    if (p[3] == 0) p[3] = 1;
    // Mafia II's video option gameParams.Options.VideoSettings.MSAA (setter 0xb50000 clamps it to 0/1, applies via 0x14c5bf0,
    // mode kept at renderer+0x48, < 5): report any multisampled request so a run with the option ON shows what it asks for.
    if (p[4] > 1 || p[5]) { static int once; if (once++ < 4) rn_log("d3d9: present params ask MultiSampleType %u quality %u (refused)", p[4], p[5]); }
    if (p[3] > 3 || (p[4] > 1)) return D3DERR_INVALIDCALL;   // back buffer count, multisample (none offered)
    if (p[9] && !ds_fmt(p[10])) return D3DERR_INVALIDCALL;
    for (int k = 0; k < 14; k++) st(c, pp + 4 * (uint32_t)k, p[k], 4);
    return D3D_OK;
}
static void swap_chain(Ctx *c) {
    uint32_t *p = dev.pp;
    Obj *b = obj_of(c, new_surface(c, p[0], p[1], p[2], U_RENDERTARGET, POOL_DEFAULT, (p[11] & 1) != 0), I_SURFACE);
    surface_gpu(b);
    memset(dev.rt, 0, sizeof dev.rt);
    dev.backbuf = dev.rt[0] = id_of(b);
    dev.depth = dev.ds = 0;
    if (p[9]) {
        Obj *d = obj_of(c, new_surface(c, p[0], p[1], p[10], U_DEPTHSTENCIL, POOL_DEFAULT, p[10] == F_D16_LOCKABLE), I_SURFACE);
        surface_gpu(d);
        dev.depth = dev.ds = id_of(d);
    }
    if (!dev.swapchain) { new_obj(c, I_SWAPCHAIN); dev.swapchain = (uint32_t)top + 1; }
    default_state();
    reset_viewport(b);
}

static uint32_t IDirect3D9_CreateDevice(Ctx *c) {
    FIRST();
    uint32_t ad = ARG(1), type = ARG(2), focus = ARG(3), flags = ARG(4), pp = ARG(5), out = ARG(6);
    if (ad != 0 || !out || !pp) return D3DERR_INVALIDCALL;
    st(c, out, 0, 4);
    for (int k = 0; k < 14; k++) dev.pp[k] = ld(c, pp + 4 * (uint32_t)k, 4);
    uint32_t *p = dev.pp;
    rn_log("d3d9: CreateDevice %ux%u fmt %u bb %u windowed %u autodepth %u dfmt %u flags %#x interval %#x behavior %#x",
           p[0], p[1], p[2], p[3], p[8], p[9], p[10], p[11], p[13], flags);
    if (type != 1) return D3DERR_NOTAVAILABLE;
    if (dev.guest) return D3DERR_NOTAVAILABLE;          // one device per adapter here
    if (take_pp(c, pp) != D3D_OK) return D3DERR_INVALIDCALL;
    // Without D3DCREATE_FPU_PRESERVE D3D9 sets the x87 control word to single precision, round to nearest, all
    // exceptions masked, on the calling thread; the lifted code honors precision control (rt.h fround).
    if (!(flags & 2)) c->fcw = (c->fcw & ~0xf3fu) | 0x3f;
    dev.flags = flags; dev.window = p[7] ? p[7] : focus;
    dev.sw_vp = (flags & 0x20) ? 1 : 0;                  // D3DCREATE_SOFTWARE_VERTEXPROCESSING
    dev.guest = new_obj(c, I_DEVICE);
    objs[ld(c, d3d9_obj + 4, 4) - 1].refs++;
    swap_chain(c);
    for (int k = 0; k < 256; k++) for (int ch = 0; ch < 3; ch++) dev.gamma[ch][k] = (uint16_t)(k * 257);
    st(c, out, dev.guest, 4);
    return D3D_OK;
}

#define DEV() FIRST(); do { if (ARG(0) != dev.guest) { rn_halt(c, "d3d9: bad device %08x", ARG(0)); return D3DERR_INVALIDCALL; } } while (0)

static uint32_t IDirect3DDevice9_TestCooperativeLevel(Ctx *c) { DEV(); return D3D_OK; }
static uint32_t IDirect3DDevice9_Reset(Ctx *c) {
    DEV();
    uint32_t pp = ARG(1);
    if (!pp) return D3DERR_INVALIDCALL;
    for (int k = 0; k < 14; k++) dev.pp[k] = ld(c, pp + 4 * (uint32_t)k, 4);
    if (take_pp(c, pp) != D3D_OK) return D3DERR_INVALIDCALL;
    rn_log("d3d9: Reset %ux%u fmt %u windowed %u", dev.pp[0], dev.pp[1], dev.pp[2], dev.pp[8]);
    for (uint32_t k1 = dev.backbuf, j = 0; j < 2; k1 = dev.depth, j++) {
        Obj *o = obj_k(k1);
        if (o) { o->refs = 0; destroy(o); }
    }
    dev.backbuf = dev.depth = 0;
    memset(&dev.s, 0, sizeof dev.s);
    consts_dirty(3);
    swap_chain(c);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetAvailableTextureMem(Ctx *c) { DEV(); return (VRAM > vram_used ? VRAM - vram_used : 0) & ~0xfffffu; }
static uint32_t IDirect3DDevice9_EvictManagedResources(Ctx *c) { DEV(); return D3D_OK; }
static uint32_t IDirect3DDevice9_GetDirect3D(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; objs[ld(c, d3d9_obj + 4, 4) - 1].refs++; st(c, ARG(1), d3d9_obj, 4); return D3D_OK; }
static uint32_t IDirect3DDevice9_GetDeviceCaps(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; put_caps(c, ARG(1)); return D3D_OK; }
static uint32_t IDirect3DDevice9_GetDisplayMode(Ctx *c) {
    DEV();
    if (ARG(1) != 0 || !ARG(2)) return D3DERR_INVALIDCALL;
    put_mode(c, ARG(2), dev.pp[8] ? DESK_W : dev.pp[0], dev.pp[8] ? DESK_H : dev.pp[1], dev.pp[8] ? F_X8R8G8B8 : dev.pp[2] == F_A8R8G8B8 ? F_X8R8G8B8 : dev.pp[2]);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetCreationParameters(Ctx *c) {
    DEV();
    if (!ARG(1)) return D3DERR_INVALIDCALL;
    uint32_t v[4] = {0, 1, dev.window, dev.flags};
    memcpy(G(ARG(1)), v, 16);
    return D3D_OK;
}
// Hardware cursor: the page draws the system cursor; the game's own cursor surface is not shown by the host.
static uint32_t IDirect3DDevice9_SetCursorProperties(Ctx *c) { DEV(); if (!ARG(3)) return D3DERR_INVALIDCALL; return D3D_OK; }
static uint32_t IDirect3DDevice9_SetCursorPosition(Ctx *c) { DEV(); return D3D_OK; }
static uint32_t cursor_shown;          // file scope: the snapshot keeps it
static uint32_t IDirect3DDevice9_ShowCursor(Ctx *c) { DEV(); uint32_t shown = cursor_shown; uint32_t old = shown; cursor_shown = ARG(1) != 0; return old; }
static uint32_t IDirect3DDevice9_CreateAdditionalSwapChain(Ctx *c) { DEV(); if (ARG(2)) st(c, ARG(2), 0, 4); return D3DERR_NOTAVAILABLE; }
static uint32_t IDirect3DDevice9_GetSwapChain(Ctx *c) { DEV(); if (ARG(1) != 0 || !ARG(2)) return D3DERR_INVALIDCALL; return ref_out(c, ARG(2), dev.swapchain); }
static uint32_t IDirect3DDevice9_GetNumberOfSwapChains(Ctx *c) { DEV(); return 1; }
static uint32_t raster_status(Ctx *c, uint32_t out) {
    if (!out) return D3DERR_INVALIDCALL;
    uint64_t t = now_us() % 16667u;                     // a 60 Hz scan: in vblank the last ~5% of the frame
    uint32_t line = (uint32_t)(t * (dev.pp[1] + 45) / 16667u);
    st(c, out, line >= dev.pp[1], 4); st(c, out + 4, line >= dev.pp[1] ? 0 : line, 4);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetRasterStatus(Ctx *c) { DEV(); if (ARG(1) != 0) return D3DERR_INVALIDCALL; return raster_status(c, ARG(2)); }
static uint32_t IDirect3DDevice9_SetDialogBoxMode(Ctx *c) { DEV(); return D3D_OK; }
static uint32_t IDirect3DDevice9_SetGammaRamp(Ctx *c) {
    DEV();
    if (!ARG(3)) return D3D_OK;
    memcpy(dev.gamma, G(ARG(3)), sizeof dev.gamma);
    uint32_t off;
    memcpy(gpu_blob(sizeof dev.gamma, &off), dev.gamma, sizeof dev.gamma);
    gpu_cmd(GPU_GAMMA, 1, &off);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetGammaRamp(Ctx *c) { DEV(); if (ARG(2)) memcpy(G(ARG(2)), dev.gamma, sizeof dev.gamma); return D3D_OK; }

static uint32_t IDirect3DDevice9_CreateTexture(Ctx *c) { DEV(); return new_texture(c, I_TEXTURE, ARG(1), ARG(2), 1, ARG(3), ARG(4), ARG(5), ARG(6), ARG(7)); }
static uint32_t IDirect3DDevice9_CreateVolumeTexture(Ctx *c) { DEV(); return new_texture(c, I_VOLTEX, ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7), ARG(8)); }
static uint32_t IDirect3DDevice9_CreateCubeTexture(Ctx *c) { DEV(); return new_texture(c, I_CUBE, ARG(1), ARG(1), 1, ARG(2), ARG(3), ARG(4), ARG(5), ARG(6)); }

static uint32_t IDirect3DDevice9_CreateRenderTarget(Ctx *c) {
    DEV();
    uint32_t w = ARG(1), h = ARG(2), f = ARG(3), ms = ARG(4), out = ARG(7);
    if (!w || !h || !out || !rt_fmt(f) || ms > 1) { if (out) st(c, out, 0, 4); return D3DERR_INVALIDCALL; }
    uint32_t g = new_surface(c, w, h, f, U_RENDERTARGET, POOL_DEFAULT, ARG(6) != 0);
    if (!g) return D3DERR_OUTOFVIDEOMEMORY;
    surface_gpu(&objs[top]);
    st(c, out, g, 4);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_CreateDepthStencilSurface(Ctx *c) {
    DEV();
    uint32_t w = ARG(1), h = ARG(2), f = ARG(3), ms = ARG(4), out = ARG(7);
    if (ms > 1) { static int once; if (once++ < 4) rn_log("d3d9: CreateDepthStencilSurface %ux%u MultiSampleType %u (refused)", w, h, ms); }
    if (!w || !h || !out || !ds_fmt(f) || f == F_DF16 || f == F_DF24 || ms > 1) { if (out) st(c, out, 0, 4); return D3DERR_INVALIDCALL; }
    uint32_t g = new_surface(c, w, h, f, U_DEPTHSTENCIL, POOL_DEFAULT, f == F_D16_LOCKABLE || f == F_D32F_LOCKABLE);
    if (!g) return D3DERR_OUTOFVIDEOMEMORY;
    surface_gpu(&objs[top]);
    st(c, out, g, 4);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_CreateOffscreenPlainSurface(Ctx *c) {
    DEV();
    uint32_t w = ARG(1), h = ARG(2), f = ARG(3), pool = ARG(4), out = ARG(5);
    if (!out) return D3DERR_INVALIDCALL;
    st(c, out, 0, 4);
    if (!w || !h || pool == POOL_MANAGED || ds_fmt(f)) return D3DERR_INVALIDCALL;
    uint32_t g = new_surface(c, w, h, f, 0, pool, 1);
    if (!g) return D3DERR_OUTOFVIDEOMEMORY;
    if (pool == POOL_DEFAULT) surface_gpu(&objs[top]);
    st(c, out, g, 4);
    return D3D_OK;
}

// UpdateSurface: SYSTEMMEM surface rect -> DEFAULT surface at a point (same format), through the CPU copy.
static uint32_t copy_rect(Obj *s, const int32_t *sr, Obj *d, int32_t dx, int32_t dy) {
    Ctx *c = g_ctx;
    int32_t x0 = sr ? sr[0] : 0, y0 = sr ? sr[1] : 0, x1 = sr ? sr[2] : (int32_t)s->w, y1 = sr ? sr[3] : (int32_t)s->h;
    if (x0 < 0 || y0 < 0 || x1 > (int32_t)s->w || y1 > (int32_t)s->h || x0 >= x1 || y0 >= y1) return D3DERR_INVALIDCALL;
    if (dx < 0 || dy < 0 || dx + (x1 - x0) > (int32_t)d->w || dy + (y1 - y0) > (int32_t)d->h) return D3DERR_INVALIDCALL;
    if (!s->mem) return D3D_OK;                          // never written: undefined contents
    lock_mem(d);
    uint32_t bx = is_dxt(s->fmt) ? 4 : 1, bb = is_dxt(s->fmt) ? (s->fmt == F_DXT1 ? 8 : 16) : fmt_bits(s->fmt) / 8;
    for (int32_t y = y0 / (int32_t)bx; y < (y1 + (int32_t)bx - 1) / (int32_t)bx; y++)
        memcpy(G(d->mem + (uint32_t)(dy / (int32_t)bx + y - y0 / (int32_t)bx) * d->pitch + (uint32_t)(dx / (int32_t)bx) * bb),
               G(s->mem + (uint32_t)y * s->pitch + (uint32_t)(x0 / (int32_t)bx) * bb), (uint32_t)((x1 - x0 + (int32_t)bx - 1) / (int32_t)bx) * bb);
    upload(d, (uint32_t)dy, (uint32_t)(dy + y1 - y0), 0, 1);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_UpdateSurface(Ctx *c) {
    DEV();
    Obj *s = ARG(1) ? obj_of(c, ARG(1), I_SURFACE) : NULL, *d = ARG(3) ? obj_of(c, ARG(3), I_SURFACE) : NULL;
    if (!s || !d || s->pool != POOL_SYSTEMMEM || d->pool != POOL_DEFAULT || s->fmt != d->fmt) return D3DERR_INVALIDCALL;
    int32_t sr[4], pt[2] = {0, 0};
    if (ARG(2)) memcpy(sr, G(ARG(2)), 16);
    if (ARG(4)) memcpy(pt, G(ARG(4)), 8);
    return copy_rect(s, ARG(2) ? sr : NULL, d, pt[0], pt[1]);
}
static uint32_t IDirect3DDevice9_UpdateTexture(Ctx *c) {
    DEV();
    Obj *s = ARG(1) ? obj_of(c, ARG(1), -1) : NULL, *d = ARG(2) ? obj_of(c, ARG(2), -1) : NULL;
    if (!s || !d || s->iface != d->iface || (s->iface != I_TEXTURE && s->iface != I_CUBE && s->iface != I_VOLTEX)) return D3DERR_INVALIDCALL;
    if (s->pool != POOL_SYSTEMMEM || d->pool != POOL_DEFAULT || s->fmt != d->fmt || s->levels < d->levels) return D3DERR_INVALIDCALL;
    // Levels match from the top when the sizes differ (the source may have more levels).
    uint32_t skip = 0;
    while (skip < s->levels && (s->w >> skip) > d->w) skip++;
    uint32_t faces = s->iface == I_CUBE ? 6 : 1;
    for (uint32_t f = 0; f < faces; f++) for (uint32_t l = 0; l < d->levels && l + skip < s->levels; l++) {
        Obj *a = level_of(s, f, l + skip), *b = level_of(d, f, l);
        if (!a->mem || a->size != b->size) continue;
        lock_mem(b);
        memcpy(G(b->mem), G(a->mem), a->size);
        if (s->iface == I_VOLTEX) upload(b, 0, b->h, 0, b->d); else upload(b, 0, b->h, 0, 1);
    }
    return D3D_OK;
}
// GetRenderTargetData: a render target (or its texture level) -> a SYSTEMMEM surface of the same size and format.
static uint32_t IDirect3DDevice9_GetRenderTargetData(Ctx *c) {
    DEV();
    Obj *s = ARG(1) ? obj_of(c, ARG(1), I_SURFACE) : NULL, *d = ARG(2) ? obj_of(c, ARG(2), I_SURFACE) : NULL;
    if (!s || !d || d->pool != POOL_SYSTEMMEM || s->w != d->w || s->h != d->h || s->fmt != d->fmt || !img_id(s)) return D3DERR_INVALIDCALL;
    lock_mem(d);
    read_now(img_id(s), img_lvl(s), s->w, s->h, d->pitch, G(d->mem));
    return D3D_OK;
}
static uint32_t front_buffer_data(Ctx *c, uint32_t dst) {
    Obj *d = dst ? obj_of(c, dst, I_SURFACE) : NULL, *bb = obj_k(dev.backbuf);
    if (!d || !bb || d->fmt != F_A8R8G8B8 || d->w < bb->w || d->h < bb->h) return D3DERR_INVALIDCALL;
    lock_mem(d);
    read_now(bb->gpu, 0, bb->w, bb->h, d->pitch, G(d->mem));
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetFrontBufferData(Ctx *c) { DEV(); if (ARG(1) != 0) return D3DERR_INVALIDCALL; return front_buffer_data(c, ARG(2)); }
static uint32_t IDirect3DDevice9_StretchRect(Ctx *c) {
    DEV();
    Obj *s = ARG(1) ? obj_of(c, ARG(1), I_SURFACE) : NULL, *d = ARG(3) ? obj_of(c, ARG(3), I_SURFACE) : NULL;
    if (!s || !d || (dev.in_scene && ds_fmt(s->fmt))) return D3DERR_INVALIDCALL;
    if (s->pool != POOL_DEFAULT || d->pool != POOL_DEFAULT || (!(d->usage & (U_RENDERTARGET | U_DEPTHSTENCIL)) && d->container)) return D3DERR_INVALIDCALL;
    int32_t sr[4] = {0, 0, (int32_t)s->w, (int32_t)s->h}, dr[4] = {0, 0, (int32_t)d->w, (int32_t)d->h};
    if (ARG(2)) memcpy(sr, G(ARG(2)), 16);
    if (ARG(4)) memcpy(dr, G(ARG(4)), 16);
    if (sr[0] < 0 || sr[1] < 0 || sr[2] > (int32_t)s->w || sr[3] > (int32_t)s->h || sr[0] >= sr[2] || sr[1] >= sr[3]) return D3DERR_INVALIDCALL;
    if (dr[0] < 0 || dr[1] < 0 || dr[2] > (int32_t)d->w || dr[3] > (int32_t)d->h || dr[0] >= dr[2] || dr[1] >= dr[3]) return D3DERR_INVALIDCALL;
    if (ds_fmt(s->fmt) != ds_fmt(d->fmt)) return D3DERR_INVALIDCALL;
    if (ds_fmt(s->fmt) && (ARG(2) || ARG(4) || s->w != d->w || s->h != d->h)) return D3DERR_INVALIDCALL;
    if (!img_id(s) || !img_id(d)) return D3DERR_INVALIDCALL;
    uint32_t w13[13] = {img_id(s), img_lvl(s), (uint32_t)sr[0], (uint32_t)sr[1], (uint32_t)sr[2], (uint32_t)sr[3],
                        img_id(d), img_lvl(d), (uint32_t)dr[0], (uint32_t)dr[1], (uint32_t)dr[2], (uint32_t)dr[3], ARG(5)};
    gpu_cmd(GPU_BLIT, 13, w13);
    if (d->container) gen_mips(&objs[d->container - 1]);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_ColorFill(Ctx *c) {
    DEV();
    Obj *s = ARG(1) ? obj_of(c, ARG(1), I_SURFACE) : NULL;
    if (!s || s->pool != POOL_DEFAULT || ds_fmt(s->fmt) || (s->container && !(s->usage & U_RENDERTARGET))) return D3DERR_INVALIDCALL;
    int32_t r[4] = {0, 0, (int32_t)s->w, (int32_t)s->h};
    if (ARG(2)) memcpy(r, G(ARG(2)), 16);
    if (r[0] < 0 || r[1] < 0 || r[2] > (int32_t)s->w || r[3] > (int32_t)s->h || r[0] >= r[2] || r[1] >= r[3]) return D3DERR_INVALIDCALL;
    uint32_t w11[11] = {img_id(s), 0, 1, ARG(3), 0, 0, (uint32_t)r[0], (uint32_t)r[1], (uint32_t)r[2], (uint32_t)r[3], img_lvl(s)};
    gpu_cmd(GPU_CLEAR, 11, w11);
    return D3D_OK;
}

static uint32_t IDirect3DDevice9_SetRenderTarget(Ctx *c) {
    DEV();
    uint32_t i = ARG(1), p = ARG(2);
    if (i >= 4) return D3DERR_INVALIDCALL;
    if (!p) { if (i == 0) return D3DERR_INVALIDCALL; dev.rt[i] = 0; return D3D_OK; }
    Obj *rt = obj_of(c, p, I_SURFACE);
    if (!rt || !(rt->usage & U_RENDERTARGET)) return D3DERR_INVALIDCALL;
    dev.rt[i] = id_of(rt);
    if (i == 0) { dev_dirty |= DIRTY_PIPE | DIRTY_UM; reset_viewport(rt); } // D3D9: setting RT0 resets the viewport and scissor to it
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetRenderTarget(Ctx *c) { DEV(); if (ARG(1) >= 4 || !ARG(2)) return D3DERR_INVALIDCALL; return ref_out(c, ARG(2), dev.rt[ARG(1)]); }
static uint32_t IDirect3DDevice9_SetDepthStencilSurface(Ctx *c) {
    DEV();
    uint32_t p = ARG(1);
    if (!p) { if (dev.ds) { dev.ds = 0; dev_dirty |= DIRTY_PIPE | DIRTY_UM; } return D3D_OK; }
    Obj *ds = obj_of(c, p, I_SURFACE);
    if (!ds || !(ds->usage & U_DEPTHSTENCIL)) return D3DERR_INVALIDCALL;
    uint32_t nid = id_of(ds);
    if (dev.ds != nid) { dev.ds = nid; dev_dirty |= DIRTY_PIPE | DIRTY_UM; }
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetDepthStencilSurface(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; return ref_out(c, ARG(1), dev.ds); }
static uint32_t IDirect3DDevice9_BeginScene(Ctx *c) { DEV(); if (dev.in_scene) return D3DERR_INVALIDCALL; dev.in_scene = 1; return D3D_OK; }
static uint32_t IDirect3DDevice9_EndScene(Ctx *c) { DEV(); if (!dev.in_scene) return D3DERR_INVALIDCALL; dev.in_scene = 0; return D3D_OK; }
static uint32_t IDirect3DDevice9_GetBackBuffer(Ctx *c) { DEV(); if (ARG(1) != 0 || ARG(2) >= dev.pp[3] || !ARG(4)) return D3DERR_INVALIDCALL; return ref_out(c, ARG(4), dev.backbuf); }

static uint32_t IDirect3DDevice9_Clear(Ctx *c) {
    DEV();
    uint32_t n = ARG(1), rects = ARG(2), flags = ARG(3), color = ARG(4), z = ARG(5), stencil = ARG(6);
    Obj *rt = obj_k(dev.rt[0]), *ds = obj_k(dev.ds);
    if ((n && !rects) || !(flags & 7u)) return D3DERR_INVALIDCALL;
    if ((flags & 6u) && !ds) return D3DERR_INVALIDCALL;
    if ((flags & 4u) && ds && !(ds->fmt == F_D24S8 || ds->fmt == F_D15S1 || ds->fmt == F_D24X4S4 || ds->fmt == F_D24FS8 || ds->fmt == F_INTZ)) return D3DERR_INVALIDCALL;
    int x0 = (int)dev.s.vp.x, y0 = (int)dev.s.vp.y, x1 = x0 + (int)dev.s.vp.w, y1 = y0 + (int)dev.s.vp.h;
    if (dev.s.rs[174]) {                                  // D3D9 clears honor the scissor rect when the test is on
        if ((int)dev.s.scissor[0] > x0) x0 = (int)dev.s.scissor[0];
        if ((int)dev.s.scissor[1] > y0) y0 = (int)dev.s.scissor[1];
        if ((int)dev.s.scissor[2] < x1) x1 = (int)dev.s.scissor[2];
        if ((int)dev.s.scissor[3] < y1) y1 = (int)dev.s.scissor[3];
    }
    for (uint32_t k = 0; k < (n ? n : 1); k++) {
        int a0 = x0, b0 = y0, a1 = x1, b1 = y1;
        if (n) {
            int32_t r[4];
            memcpy(r, G(rects + 16 * k), 16);
            if (r[0] > a0) a0 = r[0];
            if (r[1] > b0) b0 = r[1];
            if (r[2] < a1) a1 = r[2];
            if (r[3] < b1) b1 = r[3];
        }
        if (a0 >= a1 || b0 >= b1) continue;
        uint32_t w11[11] = {(flags & 1) && rt ? img_id(rt) : 0, (flags & 6) && ds ? img_id(ds) : 0, flags, color, z, stencil,
                            (uint32_t)a0, (uint32_t)b0, (uint32_t)a1, (uint32_t)b1, rt ? img_lvl(rt) : 0};
        gpu_cmd(GPU_CLEAR, 11, w11);
    }
    return D3D_OK;
}

static void free_dead(void);
extern int rn_feel_gm_init_on(void);
extern uint64_t rn_feel_now_ns(void);
extern void rn_feel_gm_reacq(uint32_t k, uint64_t *wait_ns_out, uint32_t *blk_k_out);
extern void rn_feel_gm_add_exclude(uint64_t sleep_ns, uint64_t gm_wait_ns);
extern void rn_feel_gm_record_cur(int stage, uint64_t wait_ns, uint64_t work_ns, uint64_t sleep_ns, uint64_t wake_ns, uint32_t blk_k, double t_end_ms);
extern void rn_io_sync_world_present(int in_gameplay);
static double present_screen_wait(void) {
    int dd = d3d9_release_all();
    static int fg_on = -1;
    if (__builtin_expect(fg_on < 0, 0)) fg_on = rn_feel_gm_init_on();
    uint64_t s0 = fg_on ? rn_feel_now_ns() : 0;
    gil_release();
    if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_idle(1);
    double vw = rn_ffwd_on() ? 0.0 : gpu_wait();            // RN_FFWD_UNTIL_S: no screen wait; web/gpu.js drops the extra frames
#ifdef __EMSCRIPTEN__
    rn_io_sync_world_present(queries_sent > 0);
#endif
    if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_idle(0);
    if (fg_on) {
        uint64_t s1 = rn_feel_now_ns();
        uint64_t wns = 0; uint32_t blk = 0;
        rn_feel_gm_reacq(0, &wns, &blk);
        uint64_t slp = s1 > s0 ? (s1 - s0) : 0;
        rn_feel_gm_add_exclude(slp, wns);
        rn_feel_gm_record_cur(11, wns, 0, slp, 0, blk, (double)(s1 + wns) / 1000000.0);
    } else {
        gil_acquire();
    }
    d3d9_reacquire(dd);
    return vw;
}
static void device_restore(void);
extern void rn_voice_arrive(Ctx *);      // host/language.inc
static uint32_t IDirect3DDevice9_Present(Ctx *c) {
    DEV();
    Obj *bb = obj_k(dev.backbuf);
    if (!bb || dev.in_scene) return D3DERR_INVALIDCALL;
    uint32_t p[3] = {bb->gpu, bb->w, bb->h};
    gpu_cmd(GPU_PRESENT, 3, p);
    // Publish the completed packet before sleeping on the screen wait, so GPU execution overlaps the wait.
    submit(1);
    device_restore();
    rn_ffwd_present();
    rn_telem.presents++;
    rn_voice_arrive(c);
    if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_present();
    dev.frames++;
    if (TEL_ON()) tel_tick();
    free_dead();
    own_sweep();
    // The engine streams textures through a fixed pool of objects that never die, so every street pairs them anew and texture
    // death alone never drops a bind group: +5,700 per lap of the same 12 places, 45,000 and climbing (2026-12-23), in this heap
    // and in the GPU worker. After 28 min or more players' games stopped with Aborted(OOM). One not drawn for 1,800 frames goes.
    if (binds) gpu_tab_sweep(binds, 1800, 256, drop_binds);
    if (!rn_ffwd_on()) rn_telem.vsync_ms += present_screen_wait();
    return D3D_OK;
}
// Objects whose last reference went while bound were kept; once unbound their memory and GPU side go (O(dead_q), not O(nobjs)).
static void free_dead(void) {
    uint32_t keep = 0;
    for (uint32_t i = 0; i < ndead_q; i++) {
        int k = (int)dead_q[i];
        if (k < 0 || k >= nobjs) continue;
        Obj *o = &objs[k];
        if (o->refs || o->destroyed || o->container) { o->in_dead_q = 0; continue; }
        if (slot_free(k)) { o->in_dead_q = 0; destroy(o); continue; }
        dead_q[keep++] = (uint32_t)k;
    }
    ndead_q = keep;
}

// ---- fixed-function state (stored for Get*, state blocks and the SM1-era uniforms) -----------------------
static uint32_t record(Ctx *c, HostFn fn, uint32_t n, int pidx, uint32_t bytes) {
    if (dev.nrec == dev.caprec) {
        dev.caprec = dev.caprec ? 2 * dev.caprec : 64;
        dev.rec = realloc(dev.rec, sizeof(Rec) * dev.caprec);
    }
    Rec *r = &dev.rec[dev.nrec++];
    r->fn = fn; r->n = n; r->pidx = pidx; r->bytes = bytes;
    for (uint32_t k = 0; k < n; k++) r->a[k] = ARG(k);
    if (pidx >= 0) {
        if (!r->a[pidx]) { dev.nrec--; return D3DERR_INVALIDCALL; }
        uint32_t d = guest_alloc(bytes ? bytes : 4);
        memcpy(G(d), G(r->a[pidx]), bytes);
        r->a[pidx] = d;
    }
    return D3D_OK;
}
#define REC(fn, n, pidx, bytes) do { if (dev.recording) return record(c, fn, n, pidx, bytes); } while (0)

static uint32_t rs_dirty_bits(uint32_t k) {
    switch (k) {
    case 7: case 14: case 19: case 20: case 22: case 23: case 27:
    case 52: case 53: case 54: case 55: case 56: case 58: case 59:
    case 168: case 171: case 175: case 185: case 186: case 187: case 188: case 189:
    case 194: case 206: case 207: case 208: case 209:
        return DIRTY_PIPE;
    case 15: case 25: case 152:
        return DIRTY_BIND | DIRTY_UM;
    case 24: case 28: case 34: case 195:
        return DIRTY_UM;
    default: return 0;
    }
}
static uint32_t IDirect3DDevice9_SetRenderState(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetRenderState, 3, -1, 0);
    uint32_t k = ARG(1), v = ARG(2);
    if (k < 256 && dev.s.rs[k] != v) { dev.s.rs[k] = v; dev_dirty |= rs_dirty_bits(k); }
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetRenderState(Ctx *c) {
    DEV();
    if (ARG(1) >= 256 || !ARG(2)) return D3DERR_INVALIDCALL;
    st(c, ARG(2), dev.s.rs[ARG(1)], 4);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_SetTextureStageState(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetTextureStageState, 4, -1, 0);
    if (ARG(1) < 8 && ARG(2) < 33) dev.s.tss[ARG(1)][ARG(2)] = ARG(3);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetTextureStageState(Ctx *c) {
    DEV();
    if (ARG(1) >= 8 || ARG(2) >= 33 || !ARG(3)) return D3DERR_INVALIDCALL;
    st(c, ARG(3), dev.s.tss[ARG(1)][ARG(2)], 4);
    return D3D_OK;
}
// Sampler index: 0..15 pixel samplers, D3DDMAPSAMPLER (256) and D3DVERTEXTEXTURESAMPLER0..3 (257..260) are accepted
// and kept apart (vs_3_0 vertex texture fetch: the cache has none, census/pc-demo/shader_cache_analysis.md).
static uint32_t vtx_ss[5][14];
static uint32_t *ss_of(uint32_t s) { return s < 16 ? dev.s.ss[s] : (s >= 256 && s <= 260) ? vtx_ss[s - 256] : NULL; }
static uint32_t IDirect3DDevice9_SetSamplerState(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetSamplerState, 4, -1, 0);
    uint32_t s = ARG(1), k = ARG(2), v = ARG(3);
    uint32_t *t = ss_of(s);
    if (t && k < 14 && t[k] != v) { t[k] = v; if (s < 16) dev_dirty |= DIRTY_BIND; }
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetSamplerState(Ctx *c) {
    DEV();
    uint32_t *t = ss_of(ARG(1));
    if (!t || ARG(2) >= 14 || !ARG(3)) return D3DERR_INVALIDCALL;
    st(c, ARG(3), t[ARG(2)], 4);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_SetTransform(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetTransform, 3, 2, 64);
    if (ARG(1) < 512 && ARG(2)) memcpy(dev.s.xf[ARG(1)], G(ARG(2)), 64);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetTransform(Ctx *c) {
    DEV();
    if (ARG(1) >= 512 || !ARG(2)) return D3DERR_INVALIDCALL;
    memcpy(G(ARG(2)), dev.s.xf[ARG(1)], 64);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_MultiplyTransform(Ctx *c) {
    DEV();
    if (ARG(1) >= 512 || !ARG(2)) return D3DERR_INVALIDCALL;
    float a[16], b[16], r[16];
    memcpy(b, G(ARG(2)), 64);
    memcpy(a, dev.s.xf[ARG(1)], 64);
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) {
        float v = 0.f;
        for (int k = 0; k < 4; k++) v += b[4 * i + k] * a[4 * k + j];   // D3D: new = pMatrix * current
        r[4 * i + j] = v;
    }
    memcpy(dev.s.xf[ARG(1)], r, 64);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_SetViewport(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetViewport, 2, 1, 24);
    if (!ARG(1)) return D3DERR_INVALIDCALL;
    Viewport v; memcpy(&v, G(ARG(1)), 24);
    uint32_t tw, th;
    target_dims(obj_k(dev.rt[0]), &tw, &th);
    if (tw && th && ((uint64_t)v.x + v.w > tw || (uint64_t)v.y + v.h > th)) return D3DERR_INVALIDCALL;
    if (memcmp(&dev.s.vp, &v, sizeof v)) { dev.s.vp = v; dev_dirty |= DIRTY_UM; }
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetViewport(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; memcpy(G(ARG(1)), &dev.s.vp, 24); return D3D_OK; }
static uint32_t IDirect3DDevice9_SetScissorRect(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetScissorRect, 2, 1, 16);
    if (!ARG(1)) return D3DERR_INVALIDCALL;
    memcpy(dev.s.scissor, G(ARG(1)), 16);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetScissorRect(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; memcpy(G(ARG(1)), dev.s.scissor, 16); return D3D_OK; }
static uint32_t IDirect3DDevice9_SetMaterial(Ctx *c) { DEV(); REC(IDirect3DDevice9_SetMaterial, 2, 1, 68); if (!ARG(1)) return D3DERR_INVALIDCALL; memcpy(dev.s.material, G(ARG(1)), 68); return D3D_OK; }
static uint32_t IDirect3DDevice9_GetMaterial(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; memcpy(G(ARG(1)), dev.s.material, 68); return D3D_OK; }
static uint32_t IDirect3DDevice9_SetLight(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetLight, 3, 2, 104);
    if (ARG(1) >= 64 || !ARG(2)) return D3DERR_INVALIDCALL;
    memcpy(dev.s.light[ARG(1)], G(ARG(2)), 104); dev.s.light_set[ARG(1)] = 1;
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetLight(Ctx *c) {
    DEV();
    if (ARG(1) >= 64 || !ARG(2) || !dev.s.light_set[ARG(1)]) return D3DERR_INVALIDCALL;
    memcpy(G(ARG(2)), dev.s.light[ARG(1)], 104);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_LightEnable(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_LightEnable, 3, -1, 0);
    if (ARG(1) >= 64) return D3DERR_INVALIDCALL;
    if (!dev.s.light_set[ARG(1)]) {              // D3D9: enabling an unset light sets the default directional light
        memset(dev.s.light[ARG(1)], 0, 104);
        dev.s.light[ARG(1)][0] = 3;
        float one = 1.f; memcpy(&dev.s.light[ARG(1)][1], &one, 4); memcpy(&dev.s.light[ARG(1)][2], &one, 4); memcpy(&dev.s.light[ARG(1)][3], &one, 4);
        memcpy(&dev.s.light[ARG(1)][18], &one, 4);
        dev.s.light_set[ARG(1)] = 1;
    }
    dev.s.light_on[ARG(1)] = ARG(2) != 0;
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetLightEnable(Ctx *c) {
    DEV();
    if (ARG(1) >= 64 || !ARG(2) || !dev.s.light_set[ARG(1)]) return D3DERR_INVALIDCALL;
    st(c, ARG(2), dev.s.light_on[ARG(1)] ? 128 : 0, 4);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_SetClipPlane(Ctx *c) { DEV(); REC(IDirect3DDevice9_SetClipPlane, 3, 2, 16); if (ARG(1) >= 6 || !ARG(2)) return D3DERR_INVALIDCALL; memcpy(dev.s.clip[ARG(1)], G(ARG(2)), 16); dev_dirty |= DIRTY_UM; return D3D_OK; }
static uint32_t IDirect3DDevice9_GetClipPlane(Ctx *c) { DEV(); if (ARG(1) >= 6 || !ARG(2)) return D3DERR_INVALIDCALL; memcpy(G(ARG(2)), dev.s.clip[ARG(1)], 16); return D3D_OK; }
static uint32_t IDirect3DDevice9_SetClipStatus(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; memcpy(dev.clip_status, G(ARG(1)), 8); return D3D_OK; }
static uint32_t IDirect3DDevice9_GetClipStatus(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; memcpy(G(ARG(1)), dev.clip_status, 8); return D3D_OK; }
static uint32_t IDirect3DDevice9_ValidateDevice(Ctx *c) { DEV(); if (ARG(1)) st(c, ARG(1), 1, 4); return D3D_OK; }
static uint32_t IDirect3DDevice9_SetPaletteEntries(Ctx *c) { DEV(); if (ARG(1) > 0xffff || !ARG(2)) return D3DERR_INVALIDCALL; memcpy(dev.palettes[ARG(1) & 255], G(ARG(2)), 1024); return D3D_OK; }
static uint32_t IDirect3DDevice9_GetPaletteEntries(Ctx *c) { DEV(); if (ARG(1) > 0xffff || !ARG(2)) return D3DERR_INVALIDCALL; memcpy(G(ARG(2)), dev.palettes[ARG(1) & 255], 1024); return D3D_OK; }
static uint32_t IDirect3DDevice9_SetCurrentTexturePalette(Ctx *c) { DEV(); dev.s.palette = ARG(1); return D3D_OK; }
static uint32_t IDirect3DDevice9_GetCurrentTexturePalette(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; st(c, ARG(1), dev.s.palette, 4); return D3D_OK; }
static uint32_t IDirect3DDevice9_SetSoftwareVertexProcessing(Ctx *c) { DEV(); if (!(dev.flags & 0x80)) return D3DERR_INVALIDCALL; dev.sw_vp = ARG(1) != 0; return D3D_OK; }
static uint32_t IDirect3DDevice9_GetSoftwareVertexProcessing(Ctx *c) { DEV(); return dev.sw_vp; }
static uint32_t IDirect3DDevice9_SetNPatchMode(Ctx *c) { DEV(); memcpy(&dev.s.npatch, &(float){0.f}, 4); { uint32_t v = ARG(1); memcpy(&dev.s.npatch, &v, 4); } return D3D_OK; }
static uint32_t IDirect3DDevice9_GetNPatchMode(Ctx *c) { DEV(); return dev.s.npatch; }   // a float in eax (x87 return is not used by the game: census)
// Patches: D3DDEVCAPS_RTPATCHES is not reported (put_caps), so D3D9 fails these the same way.
static uint32_t IDirect3DDevice9_DrawRectPatch(Ctx *c) { DEV(); return D3DERR_INVALIDCALL; }
static uint32_t IDirect3DDevice9_DrawTriPatch(Ctx *c) { DEV(); return D3DERR_INVALIDCALL; }
static uint32_t IDirect3DDevice9_DeletePatch(Ctx *c) { DEV(); return D3DERR_INVALIDCALL; }

// ---- shader constants ---------------------------------------------------------------------------
// A constant write whose bytes equal what the register file already holds is not a change. Mafia II's engine re-sets
// static constants before most draws (census/oracle/gog/r4_d3d9_gameplay_2frames.tsv: 2,506 of 3,613 draws write no
// register that differs, and 98% of the 6,065 SetVertexShaderConstantF calls per two frames repeat one of 135
// (register, source, count) triples; the engine's own SetShaderConstantF wrapper has no cache, census d3d9_calls.json).
// Without the check every one of those draws re-sent the shader's whole constant block (up to 4 KB for a skinned VS) and
// moved the block, which also defeated the renderer's setBindGroup/offset-dedupe. D3D9 has no such side effect, so
// skipping the copy is exact: identical bytes, identical GPU state.
static uint32_t set_const(Ctx *c, void *dst, uint32_t lim, uint32_t esz, int stage, HostFn fn, uint32_t start, uint32_t p, uint32_t n) {
    if (__builtin_expect(dev.recording, 0)) return record(c, fn, 4, 2, esz * n);
    if (__builtin_expect(!p || start + n > lim || start + n < start, 0)) return D3DERR_INVALIDCALL;
    uint8_t *d = (uint8_t *)dst + esz * start;
    const uint8_t *s = (const uint8_t *)G(p);
    if (esz == 16 && n == 1) {
        uint64_t a0, a1, b0, b1;
        memcpy(&a0, d, 8); memcpy(&a1, d + 8, 8);
        memcpy(&b0, s, 8); memcpy(&b1, s + 8, 8);
        if (((a0 ^ b0) | (a1 ^ b1)) == 0) return D3D_OK;
        memcpy(d, s, 16);
        if (stage >= 0) {
            uint32_t bit = 1u << (start >> 4);
            cblk[stage].mask |= bit;
            gblk[stage].dirty |= bit;
        }
        return D3D_OK;
    }
    size_t nb = (size_t)esz * n;
    if (stage >= 0 && esz == 16 && n > 16) {
        // Multi-group upload (e.g. bone palette): diff per 16-reg group so unchanged groups are not marked dirty.
        uint32_t g_lo = start >> 4, g_hi = (start + n - 1u) >> 4, changed = 0;
        for (uint32_t g = g_lo; g <= g_hi; g++) {
            uint32_t r0 = g << 4, r1 = r0 + 16u;
            if (r0 < start) r0 = start;
            if (r1 > start + n) r1 = start + n;
            size_t off = (size_t)(r0 - start) * 16u, len = (size_t)(r1 - r0) * 16u;
            if (memcmp(d + off, s + off, len)) {
                memcpy(d + off, s + off, len);
                changed |= 1u << g;
            }
        }
        if (changed) {
            cblk[stage].mask |= changed;
            gblk[stage].dirty |= changed;
        }
        return D3D_OK;
    }
    if (!memcmp(d, s, nb)) return D3D_OK;
    if (stage >= 0) consts_dirty_regs(stage, start, n);
    memcpy(d, s, nb);
    return D3D_OK;
}
static uint32_t get_const(Ctx *c, const void *src, uint32_t lim, uint32_t esz, uint32_t start, uint32_t p, uint32_t n) {
    if (!p || start + n > lim || start + n < start) return D3DERR_INVALIDCALL;
    memcpy(G(p), (const uint8_t *)src + esz * start, esz * n);
    return D3D_OK;
}
#define CONST_FNS(Stage, arr, lim, esz, stg) \
    static uint32_t IDirect3DDevice9_Set##Stage(Ctx *c) { DEV(); return set_const(c, arr, lim, esz, stg, IDirect3DDevice9_Set##Stage, ARG(1), ARG(2), ARG(3)); } \
    static uint32_t IDirect3DDevice9_Get##Stage(Ctx *c) { DEV(); return get_const(c, arr, lim, esz, ARG(1), ARG(2), ARG(3)); }
CONST_FNS(VertexShaderConstantF, dev.s.vsf, 256, 16, 0)
CONST_FNS(PixelShaderConstantF, dev.s.psf, 224, 16, 1)
CONST_FNS(VertexShaderConstantI, dev.s.vsi, 16, 16, -1)
CONST_FNS(PixelShaderConstantI, dev.s.psi, 16, 16, -1)
CONST_FNS(VertexShaderConstantB, dev.s.vsb, 16, 4, -1)
CONST_FNS(PixelShaderConstantB, dev.s.psb, 16, 4, -1)

// ---- shaders, vertex declarations, FVF ----------------------------------------------------------
static uint32_t new_decl(Ctx *c, const uint32_t *el, uint32_t nel) {
    uint32_t g = new_obj(c, I_DECL);
    if (!g) return 0;
    Obj *o = &objs[top];
    o->blob = malloc(8u * nel);
    memcpy(o->blob, el, 8u * nel);
    o->nblob = 2u * nel;
    uint16_t ds = 0;
    for (uint32_t e = 0; e < nel; e++) { uint32_t s = el[2 * e] & 0xffffu; if (s < 16) ds |= (uint16_t)(1u << s); }
    o->decl_streams = ds;
    uint32_t w[2 + 2 * 65];
    w[0] = id_of(o); w[1] = nel;
    memcpy(w + 2, el, 8u * nel);
    gpu_cmd(GPU_DECL, (int)(2 + 2 * nel), w);
    o->gpu = id_of(o);
    return g;
}
static uint32_t IDirect3DDevice9_CreateVertexDeclaration(Ctx *c) {
    DEV();
    uint32_t p = ARG(1), out = ARG(2);
    if (!p || !out) return D3DERR_INVALIDCALL;
    uint32_t el[130]; uint32_t nel = 0;
    for (;;) {
        if (nel == 65) return D3DERR_INVALIDCALL;
        uint32_t w0 = ld(c, p + 8 * nel, 4), w1 = ld(c, p + 8 * nel + 4, 4);
        el[2 * nel] = w0; el[2 * nel + 1] = w1;
        nel++;
        if ((w0 & 0xffffu) == 0xffu) break;               // D3DDECL_END
        if ((w0 & 0xffffu) >= 16 || (w1 & 255) > 17) return D3DERR_INVALIDCALL;
    }
    uint32_t g = new_decl(c, el, nel);
    if (!g) return D3DERR_OUTOFVIDEOMEMORY;
    st(c, out, g, 4);
    return D3D_OK;
}
static uint32_t IDirect3DVertexDeclaration9_GetDeclaration(Ctx *c) {
    SELF(I_DECL);
    uint32_t n = o->nblob / 2;
    if (!ARG(2)) return D3DERR_INVALIDCALL;
    if (ARG(1)) { if (ld(c, ARG(2), 4) < n) return D3DERR_INVALIDCALL; memcpy(G(ARG(1)), o->blob, 4u * o->nblob); }
    st(c, ARG(2), n, 4);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_SetVertexDeclaration(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetVertexDeclaration, 2, -1, 0);
    if (!ARG(1)) { if (dev.s.decl) { dev.s.decl = 0; dev_dirty |= DIRTY_PIPE; } return D3D_OK; }
    Obj *d = obj_of(c, ARG(1), I_DECL);
    if (!d) return D3DERR_INVALIDCALL;
    uint32_t nid = id_of(d);
    if (dev.s.decl != nid) { dev.s.decl = nid; dev_dirty |= DIRTY_PIPE; }
    dev.s.fvf = 0;
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetVertexDeclaration(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; return ref_out(c, ARG(1), dev.s.decl) == D3DERR_NOTFOUND ? D3D_OK : D3D_OK; }

static uint32_t fvf_decl_cache[64], fvf_code[64];
static int nfvf;
static uint32_t fvf_to_decl(Ctx *c, uint32_t fvf) {
    for (int k = 0; k < nfvf; k++) if (fvf_code[k] == fvf) return fvf_decl_cache[k];
    uint32_t el[40]; int nel = 0; uint16_t off = 0;
    #define ADD_E(type, usage, uidx, sz) do { el[2*nel] = (uint32_t)off << 16; el[2*nel+1] = (uint32_t)(type) | ((uint32_t)(usage) << 16) | ((uint32_t)(uidx) << 24); nel++; off += (sz); } while (0)
    uint32_t pos = fvf & 0x400e;
    if (pos == 0x2) ADD_E(2, 0, 0, 12);                       // XYZ
    else if (pos == 0x4) ADD_E(3, 9, 0, 16);                  // XYZRHW -> POSITIONT
    else if (pos == 0x4002) ADD_E(3, 0, 0, 16);               // XYZW
    else if (pos >= 0x6 && pos <= 0xe) {                      // XYZB1..5
        ADD_E(2, 0, 0, 12);
        int nb = (int)((pos - 0x4) / 2), last = fvf & 0x1000 ? 1 : 0;   // LASTBETA_UBYTE4 / D3DCOLOR
        int nw = nb - (fvf & 0x5000 ? 1 : 0);
        if (nw > 0) ADD_E(nw - 1, 1, 0, (uint16_t)(4 * nw));
        if (fvf & 0x1000) ADD_E(5, 2, 0, 4); else if (fvf & 0x8000) ADD_E(4, 2, 0, 4);
        (void)last;
    }
    if (fvf & 0x10) ADD_E(2, 3, 0, 12);                       // NORMAL
    if (fvf & 0x20) ADD_E(0, 4, 0, 4);                        // PSIZE
    if (fvf & 0x40) ADD_E(4, 10, 0, 4);                       // DIFFUSE
    if (fvf & 0x80) ADD_E(4, 10, 1, 4);                       // SPECULAR
    uint32_t nt = (fvf >> 8) & 0xf;
    for (uint32_t t = 0; t < nt && t < 8; t++) {
        uint32_t code = (fvf >> (16 + 2 * t)) & 3;
        uint32_t cnt = code == 0 ? 2 : code == 1 ? 3 : code == 2 ? 4 : 1;
        ADD_E(cnt - 1, 5, t, (uint16_t)(4 * cnt));
    }
    el[2 * nel] = 0xffu; el[2 * nel + 1] = 17u; nel++;
    #undef ADD_E
    uint32_t g = new_decl(c, el, (uint32_t)nel);
    if (!g) return 0;
    uint32_t id = (uint32_t)top + 1;
    objs[top].refs = 1;                                        // kept for the device's life
    if (nfvf < 64) { fvf_code[nfvf] = fvf; fvf_decl_cache[nfvf++] = id; }
    return id;
}
static uint32_t IDirect3DDevice9_SetFVF(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetFVF, 2, -1, 0);
    dev.s.fvf = ARG(1);
    if (dev.s.fvf) {
        uint32_t nid = fvf_to_decl(c, dev.s.fvf);
        if (dev.s.decl != nid) { dev.s.decl = nid; dev_dirty |= DIRTY_PIPE; }
    }
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetFVF(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; st(c, ARG(1), dev.s.fvf, 4); return D3D_OK; }

// Token count of a shader function: up to and including D3DSIO_END, walking instruction lengths (SM2+) and comments.
static uint32_t shader_len(Ctx *c, uint32_t p) {
    uint32_t hdr = ld(c, p, 4), major = (hdr >> 8) & 0xff, n = 1;
    while (n < 65536) {
        uint32_t t = ld(c, p + 4 * n, 4);
        if (t == 0x0000ffffu) return n + 1;
        if ((t & 0xffff) == 0xfffe) { n += 1 + ((t >> 16) & 0x7fff); continue; }
        if (major >= 2) { n += 1 + ((t >> 24) & 0xf); continue; }
        n++;                                                  // SM1: operand tokens have bit 31 set
        while (n < 65536 && (ld(c, p + 4 * n, 4) & 0x80000000u)) n++;
    }
    return 0;
}
static void send_shader(Obj *o, uint32_t id, int ps, const Sm3 *sm, const uint32_t *tok, uint32_t n, uint16_t cmp, const Sm3Border *bd, int clip) {
    char *wgsl = sm3_wgsl_memo(tok, n, cmp, bd, clip, sm);
    if (o && wgsl) sm3_parse_cmap(o, wgsl, ps);
    uint32_t m = wgsl ? (uint32_t)strlen(wgsl) : 0, m4 = (m + 3u) & ~3u;
    uint32_t total = 22 + n + m4 / 4;
    uint32_t *w = calloc(total, 4);
    w[0] = id; w[1] = (uint32_t)ps; w[2] = n; w[3] = m;
    for (int k = 0; k < 16; k++) if (sm->inputs >> k & 1) w[4 + k] = 0x80000000u | ((uint32_t)sm->in_usage[k] << 8) | sm->in_index[k];
    uint16_t vol = 0;
    for (int k = 0; k < 16; k++) if (sm->samp_type[k] == 4) vol |= (uint16_t)(1u << k);
    w[20] = (uint32_t)sm->tex_used | ((uint32_t)sm->cube_used << 16);
    w[21] = (uint32_t)(cmp & sm->tex_used) | ((uint32_t)vol << 16);
    memcpy(w + 22, tok, 4u * n);
    if (wgsl) memcpy(w + 22 + n, wgsl, m);
    gpu_cmd(GPU_SHADER, (int)total, w);
    free(w); free(wgsl);                                   // no flush_big: a DrawPrimitiveUP already has its vertices in this packet
}
static void sm3_capture_meta(Sm3Meta *dst, const Sm3 *src) {
    dst->tex_used = src->tex_used;
    dst->cube_used = src->cube_used;
    dst->const_groups = src->const_groups;
    dst->inputs = src->inputs;
    memcpy(dst->samp_type, src->samp_type, sizeof dst->samp_type);
    memcpy(dst->in_usage, src->in_usage, sizeof dst->in_usage);
    memcpy(dst->in_index, src->in_index, sizeof dst->in_index);
    dst->max_const = (int16_t)src->max_const;
    dst->max_pc = (int16_t)src->max_pc;
    dst->major = (uint8_t)src->major;
}
// Create*Shader only keeps the tokens. The game creates its whole shader library, a few every frame for minutes (7,063 in a
// Chapter 2 session, 54 MB of packets), and draws with 401 of them, so decoding and translating wait for the first draw
// that needs them (node tools/gpu/shader_use.mjs <dump.gpk>).
// shader_use decodes the metadata once and, when id is set, sends the WGSL (variant `key`, NULL = base) under that GPU id.
// 0 = the translator refuses the shader (none in the game's four caches: tools/gpu/sm3_fmt_check.c); its draws are skipped.
typedef struct { uint16_t cmp, clip; Sm3Border b; } PsKey;
enum { SM_BAD = 0xff };
static int shader_use(Obj *o, uint32_t id, const PsKey *key) {
    if (o->sm.major == SM_BAD) return 0;
    if (o->sm.major && !id) return 1;
    Sm3 *sm = calloc(1, sizeof *sm);
    char err[256] = "out of memory";
    int ok = sm && sm3_decode(sm, o->blob, o->nblob, err, sizeof err) == 0, ps = o->iface == I_PS;
    if (ok) {
        if (!o->sm.major) sm3_capture_meta(&o->sm, sm);
        if (id) send_shader(o, id, ps, sm, o->blob, o->nblob, key ? key->cmp : 0, key ? &key->b : NULL, key ? key->clip : 0);
    } else {
        rn_log("d3d9: %s shader %u: %s: its draws are skipped", ps ? "pixel" : "vertex", o->gpu, err);
        o->sm.major = SM_BAD;
    }
    if (sm) { sm3_free(sm); free(sm); }
    return ok;
}
static int shader_send(Obj *o) {
    if (!o->sm.sent && shader_use(o, o->gpu, NULL)) o->sm.sent = 1;
    return o->sm.sent;
}
static uint32_t new_shader(Ctx *c, int ps, uint32_t p, uint32_t out) {
    if (!p || !out) return D3DERR_INVALIDCALL;
    uint32_t hdr = ld(c, p, 4);
    if ((hdr >> 16) != (ps ? 0xffffu : 0xfffeu) || (hdr & 0xffffu) > 0x300u) return D3DERR_INVALIDCALL;
    uint32_t n = shader_len(c, p);
    if (!n) return D3DERR_INVALIDCALL;
    uint32_t *tok = malloc(4u * n);
    memcpy(tok, G(p), 4u * n);
    uint32_t g = new_obj(c, ps ? I_PS : I_VS);
    if (!g) { free(tok); return D3DERR_OUTOFVIDEOMEMORY; }
    Obj *o = &objs[top];
    o->blob = tok; o->nblob = n; o->gpu = id_of(o);
    st(c, out, g, 4);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_CreateVertexShader(Ctx *c) { DEV(); return new_shader(c, 0, ARG(1), ARG(2)); }
static uint32_t IDirect3DDevice9_CreatePixelShader(Ctx *c) { DEV(); return new_shader(c, 1, ARG(1), ARG(2)); }
static uint32_t IDirect3DDevice9_SetVertexShader(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetVertexShader, 2, -1, 0);
    if (!ARG(1)) { if (dev.s.vs) { dev.s.vs = 0; dev_dirty |= DIRTY_PIPE; } return D3D_OK; }
    Obj *v = obj_of(c, ARG(1), I_VS); if (!v) return D3DERR_INVALIDCALL;
    uint32_t nid = id_of(v);
    if (dev.s.vs != nid) { dev.s.vs = nid; dev_dirty |= DIRTY_PIPE; }
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetVertexShader(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; ref_out(c, ARG(1), dev.s.vs); return D3D_OK; }
static uint32_t IDirect3DDevice9_SetPixelShader(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetPixelShader, 2, -1, 0);
    if (!ARG(1)) { if (dev.s.ps) { dev.s.ps = 0; atomic_store_explicit(&d3d9_has_ps, 0, memory_order_relaxed); dev_dirty |= DIRTY_PIPE | DIRTY_BIND | DIRTY_UM; } return D3D_OK; }
    Obj *p = obj_of(c, ARG(1), I_PS); if (!p) return D3DERR_INVALIDCALL;
    uint32_t nid = id_of(p);
    if (dev.s.ps != nid) { dev.s.ps = nid; atomic_store_explicit(&d3d9_has_ps, 1, memory_order_relaxed); dev_dirty |= DIRTY_PIPE | DIRTY_BIND | DIRTY_UM; }
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetPixelShader(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; ref_out(c, ARG(1), dev.s.ps); return D3D_OK; }
static uint32_t shader_GetFunction(Ctx *c) {
    FIRST();
    Obj *o = obj_of(c, ARG(0), -1); if (!o || !ARG(2)) return D3DERR_INVALIDCALL;
    if (ARG(1)) { if (ld(c, ARG(2), 4) < 4 * o->nblob) return D3DERR_INVALIDCALL; memcpy(G(ARG(1)), o->blob, 4u * o->nblob); }
    st(c, ARG(2), 4 * o->nblob, 4);
    return D3D_OK;
}

// ---- vertex & index buffers: resident on the GPU, every Unlock sends its bytes ----------------------------
static uint32_t new_buffer(Ctx *c, int iface, uint32_t sz, uint32_t usage, uint32_t fmt, uint32_t fvf, uint32_t pool, uint32_t out) {
    if (!out) return D3DERR_INVALIDCALL;
    st(c, out, 0, 4);
    if (!sz || pool == POOL_SCRATCH || (iface == I_IB && fmt != F_INDEX16 && fmt != F_INDEX32)) return D3DERR_INVALIDCALL;
    if (iface == I_VB && fvf && sz < 4) return D3DERR_INVALIDCALL;
    uint32_t g = new_obj(c, iface);
    if (!g) return D3DERR_OUTOFVIDEOMEMORY;
    Obj *o = &objs[top];
    o->size = sz; o->usage = usage; o->fmt = iface == I_VB ? F_UNKNOWN : fmt; o->fvf = fvf; o->pool = pool;
    o->type = iface == I_VB ? 6 : 7;
    lock_mem(o);
    if (pool != POOL_SYSTEMMEM) {
        o->gpu = id_of(o);
        uint32_t w3[3] = {o->gpu, iface == I_IB ? (fmt == F_INDEX32 ? 2u : 1u) : 0u, (sz + 3u) & ~3u};
        gpu_cmd(GPU_BUF, 3, w3);
        o->sh_lo = o->sh_hi = 0;
        o->vram_size = sz;
        vram_used += o->vram_size;
    }
    st(c, out, g, 4);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_CreateVertexBuffer(Ctx *c) { DEV(); return new_buffer(c, I_VB, ARG(1), ARG(2), 0, ARG(3), ARG(4), ARG(5)); }
static uint32_t IDirect3DDevice9_CreateIndexBuffer(Ctx *c) { DEV(); return new_buffer(c, I_IB, ARG(1), ARG(2), ARG(3), 0, ARG(4), ARG(5)); }
// match == 0: first index in [a, b) where x and y differ (b if none). match == 1: first index in [a, b) that starts
// SHADOW_GAP equal bytes, or b. SIMD128 compares 64 bytes per step (one any_true over four xors).
#ifdef __wasm_simd128__
static inline int blk64_eq(const uint8_t *x, const uint8_t *y) {
    v128_t d = wasm_v128_or(wasm_v128_or(wasm_v128_xor(wasm_v128_load(x), wasm_v128_load(y)),
                                         wasm_v128_xor(wasm_v128_load(x + 16), wasm_v128_load(y + 16))),
                            wasm_v128_or(wasm_v128_xor(wasm_v128_load(x + 32), wasm_v128_load(y + 32)),
                                         wasm_v128_xor(wasm_v128_load(x + 48), wasm_v128_load(y + 48))));
    return !wasm_v128_any_true(d);
}
#endif
static uint32_t diff_next(const uint8_t *x, const uint8_t *y, uint32_t a, uint32_t b, int match) {
    if (!match) {
#ifdef __wasm_simd128__
        while (a + 64 <= b && blk64_eq(x + a, y + a)) a += 64;
#endif
        while (a < b && x[a] == y[a]) a++;
        return a;
    }
    uint32_t eq = 0;                                               // equal bytes seen in a row
    while (a < b) {
#ifdef __wasm_simd128__
        if (a + 64 <= b) {
            if (blk64_eq(x + a, y + a)) { if ((eq += 64) >= SHADOW_GAP) return a + 64 - eq; }
            else eq = 0;
            a += 64;
            continue;
        }
#endif
        if (x[a] == y[a]) { if (++eq >= SHADOW_GAP) return a + 1 - eq; } else eq = 0;
        a++;
    }
    return b;
}
static uint32_t buf_lock(Ctx *c, Obj *o) {
    uint32_t off = ARG(1), sz = ARG(2), out = ARG(3), flags = ARG(4);
    if (!out) return D3DERR_INVALIDCALL;
    if (!own_back(o, !off && (!sz || sz >= o->size), flags, ld(c, c->r[ESP], 4))) return D3DERR_OUTOFVIDEOMEMORY;
    own_touch(o);
    if (off > o->size) off = o->size;                         // D3D9 clamps; a 0 size locks to the end
    if (!sz || off + sz > o->size) sz = o->size - off;
    if (!o->locked) { o->lock_lo = off; o->lock_hi = off + sz; o->lock_flags = (int)flags; }
    else { if (off < o->lock_lo) o->lock_lo = off; if (off + sz > o->lock_hi) o->lock_hi = off + sz; o->lock_flags &= (int)flags; }
    o->locked++;
    o->lock_ra = ld(c, c->r[ESP], 4);
    st(c, out, o->mem + off, 4);
    return D3D_OK;
}
static uint32_t buf_unlock(Ctx *c, Obj *o) {
    if (!o->locked) return D3D_OK;
    if (--o->locked) return D3D_OK;
    own_touch(o);
    if (!o->gpu || (o->lock_flags & 0x10) || o->lock_hi <= o->lock_lo) return D3D_OK;
    if (own_backed) own_backed[o - objs] = 0;
    uint32_t lo = o->lock_lo & ~3u, hi = (o->lock_hi + 3u) & ~3u;
    if (hi > ((o->size + 3u) & ~3u)) hi = (o->size + 3u) & ~3u;
    // Relocked buffers rewrite a few KB of a large range: upload only the byte runs that differ from what the GPU buffer
    // already holds (host shadow). Mafia II never locks with DISCARD/NOOVERWRITE and creates every VB/IB MANAGED with
    // usage 0 (census/oracle/gog/r4_d3d9_gameplay_2frames.tsv: VB 04940A80 relocks alternating 921,600-byte halves and
    // IB 04940AB0 256,000-byte halves every frame, flags 0), so the shadow is keyed on "written again within
    // SHADOW_FRAMES presents", not on U_DYNAMIC: write-once static meshes (one Unlock) never get a host copy.
    // Exact: DISCARD (which renames in web/gpu.js) always uploads its full range; other locks write the GPU buffer in place.
    uint32_t prev_wr = o->wr_frame;
    o->wr_frame = dev.frames + 1u;
    if (!o->shadow && hi <= o->size && hi - lo >= 4096 && dev.frames >= o->sh_off_until
        && ((o->usage & U_DYNAMIC) || (prev_wr && dev.frames + 1u - prev_wr <= SHADOW_FRAMES))
        && shadow_bytes + o->size <= SHADOW_CAP && (o->shadow = malloc(o->size))) { o->sh_lo = o->sh_hi = 0; shadow_bytes += o->size; }
    if (o->shadow && hi > o->size) o->sh_lo = o->sh_hi = 0;      // tail past the CPU copy: stop trusting the shadow
    else if (o->shadow) {
        const uint8_t *src = (const uint8_t *)G(o->mem);
        if (hi - lo >= 4096 && !(o->lock_flags & 0x2000) && lo >= o->sh_lo && hi <= o->sh_hi) {
            // Changed runs, merged across unchanged gaps up to SHADOW_GAP (one GPU_BUFDATA each, at most SHADOW_RUNS).
            uint32_t rl[SHADOW_RUNS], rh[SHADOW_RUNS], nr = 0, x = lo;
            for (;;) {
                x = diff_next(src, o->shadow, x, hi, 0);           // first differing byte at or after x
                if (x >= hi) break;
                uint32_t y = diff_next(src, o->shadow, x, hi, 1);  // start of the next SHADOW_GAP equal bytes, or hi
                uint32_t ra = x & ~3u, rb = (y + 3u) & ~3u;
                if (rb > hi) rb = hi;
                if (nr && ra <= rh[nr - 1] + SHADOW_GAP) rh[nr - 1] = rb;
                else if (nr < SHADOW_RUNS) { rl[nr] = ra; rh[nr] = rb; nr++; }
                else rh[nr - 1] = rb;                              // out of runs: the last run absorbs the rest
                x = y;
            }
            uint32_t sent = 0;
            for (uint32_t k = 0; k < nr; k++) sent += rh[k] - rl[k];
            if (sent * 4u > (hi - lo) * 3u) {                      // the data really changes: stop paying for the scan
                if (++o->sh_miss >= 4 && !(o->usage & U_DYNAMIC)) {
                    free(o->shadow); o->shadow = NULL; o->sh_lo = o->sh_hi = 0; shadow_bytes -= o->size;
                    o->sh_miss = 0; o->sh_off_until = dev.frames + 600u;   // retry in ~10 s
                    nr = 1; rl[0] = lo; rh[0] = hi;
                }
            } else o->sh_miss = 0;
            for (uint32_t k = 0; k < nr; k++) {
                uint32_t n = rh[k] - rl[k], boff;
                if (o->shadow) memcpy(o->shadow + rl[k], src + rl[k], n);
                memcpy(gpu_blob(n, &boff), src + rl[k], n);
                uint32_t w5[5] = {o->gpu, rl[k], n, boff, (uint32_t)o->lock_flags};
                gpu_cmd(GPU_BUFDATA, 5, w5);
                flush_big();
            }
            return D3D_OK;                                         // nr == 0: no byte changed
        }
        memcpy(o->shadow + lo, src + lo, hi - lo);
        if (o->lock_flags & 0x2000 || hi < o->sh_lo || lo > o->sh_hi || o->sh_hi <= o->sh_lo) { o->sh_lo = lo; o->sh_hi = hi; }
        else { if (lo < o->sh_lo) o->sh_lo = lo; if (hi > o->sh_hi) o->sh_hi = hi; }
    }
    uint32_t boff;
    uint8_t *dst = gpu_blob(hi - lo, &boff);
    uint32_t have = o->size > lo ? o->size - lo : 0;
    memcpy(dst, G(o->mem + lo), have < hi - lo ? have : hi - lo);
    if (have < hi - lo) memset(dst + have, 0, hi - lo - have);
    uint32_t w5[5] = {o->gpu, lo, hi - lo, boff, (uint32_t)o->lock_flags};
    gpu_cmd(GPU_BUFDATA, 5, w5);
    flush_big();
    return D3D_OK;
}
static uint32_t IDirect3DVertexBuffer9_Lock(Ctx *c) { SELF(I_VB); return buf_lock(c, o); }
static uint32_t IDirect3DIndexBuffer9_Lock(Ctx *c) { SELF(I_IB); return buf_lock(c, o); }
static uint32_t IDirect3DVertexBuffer9_Unlock(Ctx *c) { SELF(I_VB); return buf_unlock(c, o); }
static uint32_t IDirect3DIndexBuffer9_Unlock(Ctx *c) { SELF(I_IB); return buf_unlock(c, o); }
static uint32_t IDirect3DVertexBuffer9_GetDesc(Ctx *c) {
    SELF(I_VB); if (!ARG(1)) return D3DERR_INVALIDCALL;
    uint32_t d[6] = {F_UNKNOWN + 100, 6, o->usage, o->pool, o->size, o->fvf};   // Format: D3DFMT_VERTEXDATA (100)
    memcpy(G(ARG(1)), d, 24); return D3D_OK;
}
static uint32_t IDirect3DIndexBuffer9_GetDesc(Ctx *c) {
    SELF(I_IB); if (!ARG(1)) return D3DERR_INVALIDCALL;
    uint32_t d[5] = {o->fmt, 7, o->usage, o->pool, o->size};
    memcpy(G(ARG(1)), d, 20); return D3D_OK;
}
static uint32_t IDirect3DDevice9_SetStreamSource(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetStreamSource, 5, -1, 0);
    uint32_t s = ARG(1), vb = ARG(2);
    if (s >= 16) return D3DERR_INVALIDCALL;
    Obj *o = vb ? obj_of(c, vb, I_VB) : NULL;
    if (vb && !o) return D3DERR_INVALIDCALL;
    dev.s.stream[s].vb = o ? id_of(o) : 0;
    dev.s.stream[s].off = ARG(3);
    if (dev.s.stream[s].stride != ARG(4)) { dev.s.stream[s].stride = ARG(4); dev_dirty |= DIRTY_PIPE; }
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetStreamSource(Ctx *c) {
    DEV(); uint32_t s = ARG(1);
    if (s >= 16 || !ARG(2) || !ARG(3) || !ARG(4)) return D3DERR_INVALIDCALL;
    ref_out(c, ARG(2), dev.s.stream[s].vb);
    st(c, ARG(3), dev.s.stream[s].off, 4);
    st(c, ARG(4), dev.s.stream[s].stride, 4);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_SetStreamSourceFreq(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetStreamSourceFreq, 3, -1, 0);
    uint32_t s = ARG(1), v = ARG(2);
    if (s >= 16 || ((v & 0xc0000000u) == 0xc0000000u) || (s == 0 && (v & 0x80000000u)) || !(v & 0x3fffffffu)) return D3DERR_INVALIDCALL;
    if (dev.s.stream[s].freq != v) { dev.s.stream[s].freq = v; dev_dirty |= DIRTY_PIPE; }
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetStreamSourceFreq(Ctx *c) { DEV(); if (ARG(1) >= 16 || !ARG(2)) return D3DERR_INVALIDCALL; st(c, ARG(2), dev.s.stream[ARG(1)].freq, 4); return D3D_OK; }
static uint32_t IDirect3DDevice9_SetIndices(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetIndices, 2, -1, 0);
    if (!ARG(1)) { dev.s.ib = 0; return D3D_OK; }
    Obj *ib = obj_of(c, ARG(1), I_IB); if (!ib) return D3DERR_INVALIDCALL;
    dev.s.ib = id_of(ib); return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetIndices(Ctx *c) { DEV(); if (!ARG(1)) return D3DERR_INVALIDCALL; ref_out(c, ARG(1), dev.s.ib); return D3D_OK; }

// ---- textures bound to stages -------------------------------------------------------------------
static uint32_t IDirect3DDevice9_SetTexture(Ctx *c) {
    DEV(); REC(IDirect3DDevice9_SetTexture, 3, -1, 0);
    uint32_t s = ARG(1), p = ARG(2);
    uint32_t k = s < 16 ? s : (s >= 256 && s <= 260) ? 16 + (s - 256) : 99;
    if (k == 99) return D3DERR_INVALIDCALL;
    if (k >= 16) return D3D_OK;                                 // displacement / vertex texture samplers: no vs_3_0 fetch
    if (!p) { if (dev.s.tex[k]) { dev.s.tex[k] = 0; dev_dirty |= DIRTY_BIND; } return D3D_OK; }
    Obj *t = obj_of(c, p, -1);
    if (!t || (t->iface != I_TEXTURE && t->iface != I_CUBE && t->iface != I_VOLTEX)) return D3DERR_INVALIDCALL;
    uint32_t nid = id_of(t);
    if (dev.s.tex[k] != nid) { dev.s.tex[k] = nid; dev_dirty |= DIRTY_BIND; }
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_GetTexture(Ctx *c) {
    DEV();
    if (!ARG(2)) return D3DERR_INVALIDCALL;
    if (ARG(1) >= 16) { st(c, ARG(2), 0, 4); return (ARG(1) >= 256 && ARG(1) <= 260) ? D3D_OK : D3DERR_INVALIDCALL; }
    ref_out(c, ARG(2), dev.s.tex[ARG(1)]);
    return D3D_OK;
}

// ---- draws --------------------------------------------------------------------------------------
// Pixel shader variant for the depth textures bound to its stages (NVIDIA PCF) and the 2D stages addressed
// D3DTADDRESS_BORDER (border color and filter), compiled once per key.
static PsKey var_keys[MAX_VARIANTS];
static uint32_t var_owner[MAX_VARIANTS];   // 0 = free, else 1-based Obj index owning this variant id
static uint32_t variant_next;              // clock hand in [0, MAX_VARIANTS)
static uint32_t var_live_cnt;
static void free_var_id(uint32_t id) {
    if (id >= VARIANT_BASE && id < GPU_MAXID) {
        uint32_t v = id - VARIANT_BASE;
        if (var_owner[v]) { var_owner[v] = 0; if (var_live_cnt) var_live_cnt--; }
    }
    free_id(id);
}
static uint32_t ps_variant(Obj *ps, const PsKey *key) {
    if (!key->cmp && !key->clip && !(key->b.u | key->b.v | key->b.r1 | key->b.rg1)) { shader_send(ps); return ps->gpu; }
    for (int k = 0; k < 8; k++) if (ps->var_id[k] && !memcmp(&var_keys[ps->var_id[k] - VARIANT_BASE], key, sizeof *key)) return ps->var_id[k];
    int slot = 0;
    for (int k = 0; k < 8; k++) if (!ps->var_id[k]) { slot = k; break; }
    if (ps->var_id[slot]) { free_var_id(ps->var_id[slot]); ps->var_id[slot] = 0; }
    // Prefer a genuinely free variant slot; only if all MAX_VARIANTS are simultaneously live, cleanly evict an old owner.
    uint32_t v = variant_next, found = MAX_VARIANTS;
    for (uint32_t tries = 0; tries < MAX_VARIANTS; tries++) {
        uint32_t cand = (variant_next + tries) % MAX_VARIANTS;
        if (!var_owner[cand]) { found = cand; break; }
    }
    if (found < MAX_VARIANTS) {
        v = found;
        var_live_cnt++;
    } else {
        v = variant_next;
        uint32_t old_k1 = var_owner[v];
        uint32_t old_id = VARIANT_BASE + v;
        if (old_k1 && old_k1 <= (uint32_t)nobjs) {
            Obj *old_ps = &objs[old_k1 - 1];
            for (int k = 0; k < 8; k++) if (old_ps->var_id[k] == old_id) old_ps->var_id[k] = 0;
        }
        var_owner[v] = 0;
        free_id(old_id);
    }
    variant_next = (v + 1) % MAX_VARIANTS;
    uint32_t id = VARIANT_BASE + v;
    var_owner[v] = id_of(ps);
    shader_use(ps, id, key);
    ps->var_id[slot] = id; var_keys[v] = *key;
    return id;
}
// The fixed-function pixel stage, for draws with no pixel shader (depth-only passes): stage 0 texture modulated by
// the diffuse color when a texture is bound, else the diffuse color (D3D9 defaults: COLOROP MODULATE / SELECTARG1).
static Obj *ffp_ps[2];
static Obj *ffp_pixel(Ctx *c, int textured) {
    if (ffp_ps[textured]) return ffp_ps[textured];
    static const uint32_t tok_tex[] = {0xffff0300u, 0x0200001fu, 0x80000005u, 0x900f0000u, 0x0200001fu, 0x8000000au, 0x900f0001u,
                                       0x0200001fu, 0x90000000u, 0xa00f0800u, 0x03000042u, 0x800f0000u, 0x90e40000u, 0xa0e40800u,
                                       0x03000005u, 0x800f0800u, 0x80e40000u, 0x90e40001u, 0x0000ffffu};
    static const uint32_t tok_col[] = {0xffff0300u, 0x0200001fu, 0x8000000au, 0x900f0001u, 0x02000001u, 0x800f0800u, 0x90e40001u, 0x0000ffffu};
    const uint32_t *t = textured ? tok_tex : tok_col;
    uint32_t n = textured ? sizeof tok_tex / 4 : sizeof tok_col / 4;
    uint32_t gp = guest_alloc(4 * n), out = guest_alloc(4);
    memcpy(G(gp), t, 4 * n);
    if (new_shader(c, 1, gp, out) != D3D_OK) { rn_halt(c, "d3d9: fixed-function pixel shader"); return NULL; }
    ffp_ps[textured] = obj_of(c, ld(c, out, 4), I_PS);
    guest_free(gp); guest_free(out);
    return ffp_ps[textured];
}

static uint32_t prim_count_to_n(uint32_t type, uint32_t count) {
    switch (type) {
    case 1: return count;                 // POINTLIST
    case 2: return 2 * count;             // LINELIST
    case 3: return count + 1;             // LINESTRIP
    case 4: return 3 * count;             // TRIANGLELIST
    case 5: case 6: return count + 2;     // TRIANGLESTRIP, TRIANGLEFAN
    default: return 0;
    }
}

// Streams actually read by vs->sm.inputs in vertex declaration dl (1-entry cache hits >95% of draws).
static uint32_t vs_used_streams(const Obj *vs, const Obj *dl) {
    if (vsu_vs_id == vs->gpu && vsu_dl_id == dl->gpu) return vsu_mask;
    uint32_t used = 0, im = vs->sm.inputs;
    uint32_t nel = dl->nblob >> 1;
    const uint32_t *el = dl->blob;
    while (im) {
        int k = __builtin_ctz(im);
        im &= im - 1u;
        uint32_t u = vs->sm.in_usage[k], idx = vs->sm.in_index[k];
        for (uint32_t e = 0; e < nel; e++) {
            uint32_t w0 = el[2 * e], w1 = el[2 * e + 1];
            uint32_t s = w0 & 0xffffu;
            if (s >= 16) continue;
            if (((w1 >> 16) & 255u) == u && (w1 >> 24) == idx) { used |= 1u << s; break; }
        }
    }
    vsu_vs_id = vs->gpu; vsu_dl_id = dl->gpu; vsu_mask = used;
    return used;
}

// One draw: the D_* words from the device state. Vertex data: stream buffers (resident) or the vtx arena (UP draws).
// Index data: the bound index buffer (resident) or the idx arena (UP draws and converted fans).
typedef struct { uint32_t ib, ifmt, ioff, first; int32_t basev; uint32_t count; } DrawIdx;
static void draw(Ctx *c, uint32_t type, const DrawIdx *ix, uint32_t up_off, uint32_t up_stride) {
    if (!dev.in_scene) { static int once; if (!once++) rn_log("d3d9: draw outside BeginScene/EndScene (D3D9 fails it)"); return; }
    Obj *rt = obj_k(dev.rt[0]), *ds = obj_k(dev.ds);
    Obj *vs = obj_k(dev.s.vs), *ps = obj_k(dev.s.ps), *dl = obj_k(dev.s.decl);
    if (!rt || !dl) return;
    // Only RT 0 is drawn: no pixel shader of the game writes oC1..oC3 and the gameplay trace binds index 0 only
    // (census/gog-render-device.md). Say so if that ever changes.
    if (dev.rt[1] | dev.rt[2] | dev.rt[3]) { static int once; if (!once++) rn_log("d3d9: a draw with render target 1..3 bound: drawn to RT 0 only"); }
    if (!vs) { static int once; if (!once++) rn_log("d3d9: draw without a vertex shader (fixed-function T&L): skipped"); return; }
    if (!ps) ps = ffp_pixel(c, dev.s.tex[0] && obj_k(dev.s.tex[0])->iface == I_TEXTURE);
    if (!ps || !shader_send(vs) || !shader_use(ps, 0, NULL)) return;
    const uint32_t *rs = dev.s.rs;
    if (!pipes) { pipes = gpu_tab_new(); binds = gpu_tab_new(); }
    // Samplers the pixel shader reads: fast-path when no texture/sampler/ps/clip-RS changed since the last draw.
    uint32_t psid, bind;
    uint16_t f32;
    if (!(dev_dirty & DIRTY_BIND) && memo_bind_valid && memo_bind_ps == ps) {
        psid = memo_psid; bind = memo_bind; f32 = (uint16_t)memo_f32;
    } else {
        uint32_t bw[5 + GPU_STAGES * D_TEXN], nbw = 5, trefs[GPU_STAGES], ntref = 0;
        uint16_t cmp = 0, vol = 0;
        f32 = 0;
        PsKey key; memset(&key, 0, sizeof key);
        uint32_t tm = ps->sm.tex_used;
        while (tm) {
            int k = __builtin_ctz(tm);
            tm &= tm - 1u;
            uint32_t *t = &bw[nbw];
            Obj *tx = obj_k(dev.s.tex[k]);
            const uint32_t *ss = dev.s.ss[k];
            t[T_ID] = tx ? tx->gpu : 0;
            t[T_AU] = ss[1]; t[T_AV] = ss[2]; t[T_AW] = ss[3]; t[T_MAG] = ss[5]; t[T_MIN] = ss[6];
            uint32_t base = tx ? gpu_base(tx) : 0;
            t[T_MIP] = tx && tx->levels > base + 1 ? ss[7] : 0; t[T_ANISO] = ss[10]; t[T_LODBIAS] = ss[8];
            t[T_MAXLEVEL] = ss[9] > (tx ? tx->lod : 0) ? ss[9] : (tx ? tx->lod : 0); t[T_BORDER] = ss[4]; t[T_SRGB] = ss[11];
            if (base && t[T_MAXLEVEL]) t[T_MAXLEVEL]--;
            nbw += D_TEXN;
            if (tx && tx->gpu) trefs[ntref++] = tx->gpu;
            if (tx && ds_fmt(tx->fmt) && tx->fmt != F_INTZ && tx->iface == I_TEXTURE &&
                !(ps->sm.cube_used >> k & 1) && ps->sm.samp_type[k] != 4) cmp |= (uint16_t)(1u << k);
            if (ps->sm.samp_type[k] == 4) vol |= (uint16_t)(1u << k);
            uint32_t g = tx ? gf_of(tx->fmt, NULL) : GF_BGRA8;
            if (!(cmp >> k & 1) && (g == GF_RGBA32F || g == GF_RG32F || g == GF_R32F || g == GF_RG16)) f32 |= (uint16_t)(1u << k);
            if (!(cmp >> k & 1) && (g == GF_R16F || g == GF_R32F)) key.b.r1 |= (uint16_t)(1u << k);
            else if (!(cmp >> k & 1) && (g == GF_RG16F || g == GF_RG32F)) key.b.rg1 |= (uint16_t)(1u << k);
            if (ss[1] == 4 || ss[2] == 4) {                // D3DTADDRESS_BORDER: blended in the shader (sm3_wgsl_var)
                const Sm3Meta *sm = &ps->sm;
                if ((sm->cube_used >> k & 1) || sm->samp_type[k] == 3 || sm->samp_type[k] == 4 || sm->major < 2) {
                    static int once; if (!once++) rn_log("d3d9: D3DTADDRESS_BORDER on a cube, volume or ps_1_x stage: drawn as clamp");
                } else {
                    uint16_t bit = (uint16_t)(1u << k);
                    if (ss[1] == 4) key.b.u |= bit;
                    if (ss[2] == 4) key.b.v |= bit;
                    if ((cmp & bit) || ss[5] >= 2) key.b.lin |= bit;
                    key.b.col[k] = ss[4];
                    if (tx && tx->levels > 1 && ss[7]) { static int once; if (!once++) rn_log("d3d9: D3DTADDRESS_BORDER on a mipmapped texture: edge band sized by level 0"); }
                }
            }
        }
        key.cmp = cmp;
        key.clip = (uint16_t)(((rs[152] & 0x3fu) != 0) | ((rs[15] && rs[25] != 8u) << 1));
        psid = ps_variant(ps, &key);
        bind = 0;
        if (ps->sm.tex_used) {
            bw[0] = ps->sm.tex_used; bw[1] = ps->sm.cube_used; bw[2] = vol; bw[3] = cmp & ps->sm.tex_used; bw[4] = f32;
            int fresh = 0;
            if (memo_bind && memo_nbk == nbw && !memcmp(memo_bk, bw, 4 * nbw)) bind = memo_bind;
            else { bind = memo_bind = gpu_tab_get(binds, bw, nbw, trefs, ntref, &fresh); memcpy(memo_bk, bw, 4 * nbw); memo_nbk = nbw; }
            if (fresh) {                                   // the definition: id, masks, all 16 stage blocks
                uint32_t d[1 + 5 + GPU_STAGES * D_TEXN] = {bind, bw[0], bw[1], bw[2], bw[3], bw[4]};
                for (int k = 0, j = 5; k < GPU_STAGES; k++) if (ps->sm.tex_used >> k & 1) { memcpy(&d[6 + D_TEXN * k], &bw[j], 4 * D_TEXN); j += D_TEXN; }
                gpu_cmd(GPU_BINDS, (int)(sizeof d / 4), d);
            }
        }
        memo_psid = psid; memo_f32 = f32; memo_bind = bind; memo_bind_ps = ps; memo_bind_valid = 1;
        dev_dirty &= ~DIRTY_BIND;
    }
    // Pipeline state: dirty-tracked fast path + compact ~17-word PKEY (vs 122-word sparse key -> 7x faster khash/memcmp).
    uint32_t topo = type == 6 ? 4 : type;
    uint32_t strip_ifmt = (topo == 3 || topo == 5) ? ix->ifmt : 0;
    uint32_t ninst = (dev.s.stream[0].freq & 0x40000000u) ? dev.s.stream[0].freq & 0x3fffffffu : 1;   // INDEXEDDATA
    uint32_t pipe, used, srgbw, sten_on, blend_on;
    int instanced;
    if (!(dev_dirty & DIRTY_PIPE) && memo_pipe && memo_pipe_psid == psid && memo_pipe_f32 == f32 &&
        memo_pipe_topo == topo && memo_pipe_ifmt == strip_ifmt && memo_pipe_up == up_stride) {
        pipe = memo_pipe; used = memo_pipe_used; instanced = memo_instanced;
        srgbw = memo_srgbw; sten_on = memo_sten; blend_on = memo_blend;
    } else {
        used = vs_used_streams(vs, dl);
        uint32_t rtgf = gf_of(rt->fmt, NULL), dsgf = ds ? gf_of(ds->fmt, NULL) : GPU_NODS;
        uint32_t has_c = rtgf != GF_NONE;
        uint32_t cwrite = has_c ? (rs[168] & 15u) : 0u;
        srgbw = (has_c && rs[194] && rtgf <= GF_BC3) ? 1u : 0u;
        uint32_t cull = topo <= 3 ? 1u : (rs[22] == 3u ? 3u : rs[22] == 2u ? 2u : 1u);
        uint32_t zen = (ds && rs[7]) ? 1u : 0u, zwrite = (zen && rs[14]) ? 1u : 0u, zfunc = zen ? rs[23] : 0u;
        uint32_t sbias = (ds && topo > 3) ? rs[175] : 0u;
        if (sbias == 0x80000000u) sbias = 0u;
        sten_on = (ds && rs[52]) ? 1u : 0u;
        uint32_t twosided = (sten_on && rs[185]) ? 1u : 0u;
        blend_on = (has_c && cwrite && rs[27]) ? 1u : 0u;
        uint32_t sepa = (blend_on && rs[206]) ? 1u : 0u;
        uint32_t pk[PKEY_MAX], npk = 15;
        pk[0] = rtgf; pk[1] = dsgf; pk[2] = f32; pk[3] = topo;
        pk[4] = vs->gpu; pk[5] = psid; pk[6] = dl->gpu;
        pk[7] = strip_ifmt | (cull << 4) | (cwrite << 8) | (srgbw << 12) | (zen << 13) | (zwrite << 14) |
                (zfunc << 16) | (blend_on << 20) | (sepa << 21) | (sten_on << 22) | (twosided << 23);
        pk[8] = sbias;
        pk[9] = blend_on ? ((rs[19] & 255u) | ((rs[20] & 255u) << 8) | ((rs[171] & 255u) << 16)) : 0u;
        pk[10] = sepa ? ((rs[207] & 255u) | ((rs[208] & 255u) << 8) | ((rs[209] & 255u) << 16)) : 0u;
        pk[11] = sten_on ? ((rs[53] & 255u) | ((rs[54] & 255u) << 8) | ((rs[55] & 255u) << 16) | ((rs[56] & 255u) << 24)) : 0u;
        pk[12] = sten_on ? ((rs[58] & 255u) | ((rs[59] & 255u) << 8)) : 0u;
        pk[13] = twosided ? ((rs[186] & 255u) | ((rs[187] & 255u) << 8) | ((rs[188] & 255u) << 16) | ((rs[189] & 255u) << 24)) : 0u;
        pk[14] = used;
        instanced = 0;
        uint32_t um_s = used;
        while (um_s) {
            uint32_t s = (uint32_t)__builtin_ctz(um_s);
            um_s &= um_s - 1u;
            uint32_t stride = up_stride ? up_stride : dev.s.stream[s].stride;
            // INSTANCEDATA steps per instance even for a single instance (INDEXEDDATA|1): stepping per vertex would read
            // instance k's data for vertex k and stretch e.g. APEX debris across other chunks' world matrices.
            uint32_t step = (!up_stride && (dev.s.stream[s].freq & 0x80000000u)) ? 1u : 0u;
            pk[npk++] = stride; pk[npk++] = step;
            if (step) {
                instanced = 1;
                if ((dev.s.stream[s].freq & 0x3fffffffu) != 1) { static int once; if (!once++) rn_log("d3d9: instance divisor %u (WebGPU steps by 1)", dev.s.stream[s].freq & 0x3fffffffu); }
            }
        }
        uint32_t prefs[3] = {vs->gpu, psid, dl->gpu};
        int fresh = 0;
        if (memo_pipe && memo_npk == npk && !memcmp(memo_pk, pk, 4u * npk)) pipe = memo_pipe;
        else { pipe = memo_pipe = gpu_tab_get(pipes, pk, npk, prefs, 3, &fresh); memcpy(memo_pk, pk, 4u * npk); memo_npk = npk; }
        if (fresh) {                                       // expand to ABI-10 GPU_PIPE only on new pipeline creation
            uint32_t d[4 + D_N];
            memset(d, 0, sizeof d);
            d[0] = pipe; d[1] = rtgf; d[2] = dsgf; d[3] = f32;
            uint32_t *pw = d + 4;
            pw[D_TOPO] = topo; pw[D_VS] = vs->gpu; pw[D_PS] = psid; pw[D_DECL] = dl->gpu;
            pw[D_IFMT] = strip_ifmt;
            if (ds) {
                pw[D_ZEN] = zen; pw[D_ZWRITE] = zwrite; pw[D_ZFUNC] = zfunc;
                pw[D_SBIAS] = sbias;
                if ((pw[D_STEN] = sten_on)) {
                    pw[D_SFAIL] = rs[53]; pw[D_SZFAIL] = rs[54]; pw[D_SPASS] = rs[55]; pw[D_SFUNC] = rs[56];
                    pw[D_SMASK] = rs[58] & 255u; pw[D_SWMASK] = rs[59] & 255u;
                    if ((pw[D_TWOSIDED] = twosided)) { pw[D_CSFAIL] = rs[186]; pw[D_CSZFAIL] = rs[187]; pw[D_CSPASS] = rs[188]; pw[D_CSFUNC] = rs[189]; }
                }
            }
            pw[D_CULL] = cull;
            if ((pw[D_BLEND] = blend_on)) {
                pw[D_SRCB] = rs[19]; pw[D_DSTB] = rs[20]; pw[D_BOP] = rs[171];
                if ((pw[D_SEPA] = sepa)) { pw[D_SRCBA] = rs[207]; pw[D_DSTBA] = rs[208]; pw[D_BOPA] = rs[209]; }
            }
            pw[D_CWRITE] = cwrite;
            pw[D_SRGBW] = srgbw;
            for (uint32_t s = 0, k = 15; s < 16; s++) if (used >> s & 1) {
                pw[D_STREAM + 4 * s + S_STRIDE] = pk[k++];
                pw[D_STREAM + 4 * s + S_STEP] = pk[k++];
            }
            gpu_cmd(GPU_PIPE, 4 + D_N, d);
        }
        memo_pipe_psid = psid; memo_pipe_f32 = f32; memo_pipe_topo = topo; memo_pipe_ifmt = strip_ifmt;
        memo_pipe_up = up_stride;
        memo_pipe_used = used; memo_instanced = (uint8_t)instanced;
        memo_srgbw = (uint8_t)srgbw; memo_sten = (uint8_t)sten_on; memo_blend = (uint8_t)blend_on;
        dev_dirty &= ~DIRTY_PIPE;
    }
    // Uniform blocks: on WebGPU Draw-Table pipelines (useDt = !nobundle && !instanced), upload ONLY dirty 16-register
    // groups actually read by the shader (const_groups mask skips ~30% sparse groups!) via ctz bit-scan + compact table.
    uint32_t ser = gpu_serial();
    int nreg[2] = {vs->sm.max_const + 1, ps->sm.max_pc + 1};
    if (nreg[0] > GPU_NVC) nreg[0] = GPU_NVC;            // relative addressing: sm3 reports 255
    if (nreg[1] > GPU_NPC) nreg[1] = GPU_NPC;
    uint32_t uoff[2];
#ifdef __EMSCRIPTEN__
    static int nobundle = -1;
    if (nobundle < 0) nobundle = getenv("RN_NOBUNDLE") && !strcmp(getenv("RN_NOBUNDLE"), "1");
    int use_dt_grp = !nobundle && !instanced;
#else
    int nobundle = 0;
    int use_dt_grp = 0;
#endif
    if (use_dt_grp) {
        for (int k = 0; k < 2; k++) {
            uint32_t cg = k ? ps->sm.const_groups : vs->sm.const_groups;
            if (!cg) { uoff[k] = 0; continue; }
            if (gblk[k].tab_ser != ser) { gblk[k].valid_mask = 0; gblk[k].tab_mask = 0; }
            uint32_t need = cg & ((uint32_t)(uint16_t)~gblk[k].valid_mask | gblk[k].dirty);
            if (!need && !(cg & (uint32_t)(uint16_t)~gblk[k].tab_mask)) {
                uoff[k] = gblk[k].tab_off;
                continue;
            }
            const uint8_t *base = k ? (const uint8_t *)dev.s.psf : (const uint8_t *)dev.s.vsf;
            while (need) {
                uint32_t g = (uint32_t)__builtin_ctz(need);
                need &= need - 1u;
                // Content dedup: a 256 B group equal to one already in this packet's arena reuses its offset (the shader reads
                // groups through g_off). free.1, M4, 2026-12-18: 35% of the dirty-group bytes repeat within a packet.
                static uint64_t uh[4096]; static uint32_t us[4096], uo[4096];
                const uint8_t *q = base + 256u * g;
                uint64_t hh = 1469598103934665603ull;
                for (int b2 = 0; b2 < 256; b2 += 8) { uint64_t w; memcpy(&w, q + b2, 8); hh = (hh ^ w) * 1099511628211ull; }
                uint32_t slot = (uint32_t)(hh >> 52), goff;
                const uint8_t *prev = us[slot] == ser + 1u && uh[slot] == hh ? gpu_uni_at(uo[slot], 256) : NULL;
                int dup = prev && !memcmp(prev, q, 256);
                if (dup) goff = uo[slot];
                else { memcpy(gpu_uni16(256, &goff), q, 256); us[slot] = ser + 1u; uh[slot] = hh; uo[slot] = goff; }
                gblk[k].g_off[g] = goff >> 4;
                gblk[k].valid_mask |= (uint16_t)(1u << g);
                gblk[k].dirty &= ~(1u << g);
            }
            uint32_t top_g = 32u - (uint32_t)__builtin_clz(cg);
            uint32_t tbytes = ((top_g + 3u) >> 2) * 16u;
            memcpy(gpu_uni16(tbytes, &gblk[k].tab_off), gblk[k].g_off, tbytes);
            gblk[k].tab_ser = ser;
            gblk[k].tab_mask = (uint16_t)(gblk[k].valid_mask & (top_g >= 16u ? 0xffffu : ((1u << top_g) - 1u)));
            uoff[k] = gblk[k].tab_off;
        }
    } else {
        static uint64_t cuh[2][4096];
        static uint32_t cus[2][4096], cuo[2][4096], cul[2][4096];
        uint8_t ctmp[4096];
        for (int k = 0; k < 2; k++) {
            Obj *sh = k ? ps : vs;
            const Sm3CMap *cm = nobundle ? c_maps[sh - objs] : NULL;
            if (cm && cm->ready && !cm->rel) {
                if (cm->count == 0) { uoff[k] = 0; continue; }
                uint32_t cg = sh->sm.const_groups;
                if (cblk[k].serial == ser && cblk[k].sh == sh && !(cblk[k].mask & cg)) {
                    uoff[k] = cblk[k].off;
                    continue;
                }
                const uint8_t *base = k ? (const uint8_t *)dev.s.psf : (const uint8_t *)dev.s.vsf;
                uint32_t cnt = cm->count, used_b = cnt * 16u;
                for (uint32_t j = 0; j < cnt; j++) memcpy(ctmp + j * 16u, base + (uint32_t)cm->regs[j] * 16u, 16u);
                uint64_t hh = 1469598103934665603ull ^ ((uint64_t)used_b << 32);
                for (uint32_t b2 = 0; b2 < used_b; b2 += 8u) { uint64_t w; memcpy(&w, ctmp + b2, 8); hh = (hh ^ w) * 1099511628211ull; }
                uint32_t slot = (uint32_t)(hh >> 52), off;
                const uint8_t *prev = (cus[k][slot] == ser + 1u && cuh[k][slot] == hh && cul[k][slot] == used_b)
                    ? gpu_uni_at(cuo[k][slot], used_b) : NULL;
                int dup = prev && !memcmp(prev, ctmp, used_b);
                if (dup) {
                    off = cuo[k][slot];
                } else {
                    uint32_t pbytes = (used_b + 255u) & ~255u;
                    uint8_t *dst = gpu_uni(pbytes, &off);
                    memcpy(dst, ctmp, used_b);
                    if (pbytes > used_b) memset(dst + used_b, 0, pbytes - used_b);
                    cus[k][slot] = ser + 1u; cuh[k][slot] = hh; cuo[k][slot] = off; cul[k][slot] = used_b;
                }
                cblk[k].serial = ser; cblk[k].off = off; cblk[k].regs = 0; cblk[k].sh = sh;
                cblk[k].mask &= ~cg;
                uoff[k] = off;
                continue;
            }
            uint32_t want = (uint32_t)(nreg[k] + 15) & ~15u;
            if (!want) want = 16;
            uint32_t read = want / 16, mask = cblk[k].mask;
            if (cblk[k].serial != ser || cblk[k].sh != NULL || cblk[k].regs < want || (mask & (read >= 32 ? ~0u : (1u << read) - 1))) {
                const uint8_t *src = k ? (const uint8_t *)dev.s.psf : (const uint8_t *)dev.s.vsf;
                uint32_t bytes = 16u * want;
                uint64_t hh = 1469598103934665603ull ^ ((uint64_t)bytes << 32);
                for (uint32_t b2 = 0; b2 < bytes; b2 += 8u) { uint64_t w; memcpy(&w, src + b2, 8); hh = (hh ^ w) * 1099511628211ull; }
                uint32_t slot = (uint32_t)(hh >> 52), off;
                const uint8_t *prev = (cus[k][slot] == ser + 1u && cuh[k][slot] == hh && cul[k][slot] == bytes)
                    ? gpu_uni_at(cuo[k][slot], bytes) : NULL;
                int dup = prev && !memcmp(prev, src, bytes);
                if (dup) {
                    off = cuo[k][slot];
                } else {
                    memcpy(gpu_uni(bytes, &off), src, bytes);
                    cus[k][slot] = ser + 1u; cuh[k][slot] = hh; cuo[k][slot] = off; cul[k][slot] = bytes;
                }
                cblk[k].serial = ser; cblk[k].off = off; cblk[k].regs = want; cblk[k].sh = NULL; cblk[k].mask = 0;
            }
            uoff[k] = cblk[k].off;
        }
    }
    static GpuMisc um, um_last;
    static uint32_t um_serial = ~0u, um_off;
    static uint8_t um_last_ds, um_last_tri, um_last_ps1, um_last_full256;
    uint8_t cur_ds = ds != NULL, cur_tri = topo > 3, cur_ps1 = ps->sm.major == 1;
    // RN_SRGB_UM (web/boot.js on a WebGPU compatibility-mode device, which has no sRGB views): um.af.z carries the
    // D3DSAMP_SRGBTEXTURE mask of the pixel samplers and, in bit 16, D3DRS_SRGBWRITEENABLE; the shaders decode/encode.
    static int srgb_um = -1;
    if (__builtin_expect(srgb_um < 0, 0)) { const char *e = getenv("RN_SRGB_UM"); srgb_um = e && *e == '1'; }
    uint32_t srgbm = 0;
    if (__builtin_expect(srgb_um, 0)) {
        for (uint32_t s = 0; s < 16; s++) if (dev.s.ss[s][11]) srgbm |= 1u << s;
        if (srgbw) srgbm |= 0x10000u;
    }
    if ((dev_dirty & DIRTY_UM) || um_serial != ser || um_last_ds != cur_ds || um_last_tri != cur_tri || um_last.af[2] != srgbm ||
        um_last_ps1 != cur_ps1 || (!use_dt_grp && !um_last_full256)) {
        memset(&um, 0, sizeof um);
        um.hp[0] = dev.s.vp.w ? 1.f / (float)dev.s.vp.w : 0.f;
        um.hp[1] = dev.s.vp.h ? 1.f / (float)dev.s.vp.h : 0.f;
        // D3D9 adds DEPTHBIAS to the window depth, whatever the depth format. WebGPU's depthBias counts steps of the
        // format instead, and depth24plus is float32 on Apple GPUs, where a step shrinks with z: the vertex shader adds it.
        if (cur_ds && cur_tri && dev.s.vp.zmax > dev.s.vp.zmin) {
            float bias;
            memcpy(&bias, &rs[195], 4);
            um.hp[2] = bias / (dev.s.vp.zmax - dev.s.vp.zmin);
        }
        uint32_t fc = rs[34];
        um.fogc[0] = ((fc >> 16) & 255) / 255.f; um.fogc[1] = ((fc >> 8) & 255) / 255.f; um.fogc[2] = (fc & 255) / 255.f;
        um.af[0] = rs[15] ? rs[25] : 0;
        um.af[1] = cur_ps1 ? rs[28] : 0;          // ps_3_0: no fixed-function fog
        um.af[2] = srgbm;
        um.af[3] = rs[152] & 0x3fu;
        um.ar[0] = (rs[24] & 0xffu) / 255.f;
        if (um.af[3]) memcpy(um.cp, dev.s.clip, sizeof um.cp);
        if (um_serial != ser || (!use_dt_grp && !um_last_full256) || memcmp(&um, &um_last, sizeof um)) {
            if (use_dt_grp) {
                uint32_t ubytes = um.af[3] ? 160u : 64u;
                memcpy(gpu_uni16(ubytes, &um_off), &um, ubytes);
                um_last_full256 = 0;
            } else {
                memcpy(gpu_uni(sizeof um, &um_off), &um, sizeof um);
                um_last_full256 = 1;
            }
            um_last = um; um_serial = ser;
        }
        um_last_ds = cur_ds; um_last_tri = cur_tri; um_last_ps1 = cur_ps1;
        dev_dirty &= ~DIRTY_UM;
    }
    // The record.
    uint32_t ns = (uint32_t)__builtin_popcount(used);
    uint32_t *w = gpu_draw(X_STREAM + 2 * ns);
    if (bind) gpu_tab_touch(binds, bind);
    w[X_PIPE] = pipe; w[X_BINDS] = bind;
    w[X_UV] = uoff[0]; w[X_UP] = uoff[1]; w[X_UM] = um_off;
    w[X_RT] = img_id(rt); w[X_RTL] = img_lvl(rt); w[X_DS] = ds ? img_id(ds) : 0; w[X_SRGB] = srgbw;
    w[X_VP] = dev.s.vp.x; w[X_VP + 1] = dev.s.vp.y; w[X_VP + 2] = dev.s.vp.w; w[X_VP + 3] = dev.s.vp.h;
    memcpy(&w[X_VP + 4], &dev.s.vp.zmin, 4); memcpy(&w[X_VP + 5], &dev.s.vp.zmax, 4);
    uint32_t tw, th;
    target_dims(rt, &tw, &th);
    uint32_t sc[4] = {0, 0, tw, th};
    if (rs[174]) {
        for (int k = 0; k < 2; k++) if (dev.s.scissor[k] > sc[k]) sc[k] = dev.s.scissor[k];
        for (int k = 2; k < 4; k++) if (dev.s.scissor[k] < sc[k]) sc[k] = dev.s.scissor[k];
        if (sc[2] < sc[0]) sc[2] = sc[0];
        if (sc[3] < sc[1]) sc[3] = sc[1];
    }
    memcpy(&w[X_SC], sc, 16);
    w[X_SREF] = sten_on ? rs[57] : 0; w[X_BF] = blend_on ? rs[193] : 0;
    w[X_COUNT] = ix->count; w[X_FIRST] = ix->first; memcpy(&w[X_BASEV], &ix->basev, 4); w[X_NINST] = ninst;
    w[X_IB] = ix->ib; w[X_IFMT] = ix->ifmt; w[X_IOFF] = ix->ioff;
    w[X_SMASK] = used;
    for (uint32_t m = used, k = 0; m; k++) {
        uint32_t s = (uint32_t)__builtin_ctz(m);
        m &= m - 1u;
        Obj *vb = up_stride ? NULL : obj_k(dev.s.stream[s].vb);
        w[X_STREAM + 2 * k] = vb ? vb->gpu : 0;
        w[X_STREAM + 2 * k + 1] = up_stride ? up_off : dev.s.stream[s].off;
    }
    flush_big();
}

static uint32_t IDirect3DDevice9_DrawPrimitive(Ctx *c) {
    DEV();
    uint32_t type = ARG(1), start = ARG(2), count = ARG(3), n = prim_count_to_n(type, count);
    if (!n) return D3DERR_INVALIDCALL;
    DrawIdx ix = {0};
    if (type == 6) {                                      // fan -> list, indices in the arena
        uint32_t ioff, *ip = gpu_idx(3 * count, &ioff);
        for (uint32_t k = 0; k < count; k++) { ip[3 * k] = 0; ip[3 * k + 1] = k + 1; ip[3 * k + 2] = k + 2; }
        ix = (DrawIdx){0, 2, ioff, 0, (int32_t)start, 3 * count};
    } else ix = (DrawIdx){0, 0, 0, start, 0, n};
    draw(c, type, &ix, 0, 0);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_DrawIndexedPrimitive(Ctx *c) {
    DEV();
    uint32_t type = ARG(1), startidx = ARG(5), count = ARG(6), n = prim_count_to_n(type, count);
    int32_t base = (int32_t)ARG(2);
    Obj *ib = obj_k(dev.s.ib);
    if (!n || !ib) return D3DERR_INVALIDCALL;
    int i32 = ib->fmt == F_INDEX32;
    DrawIdx ix;
    if (type == 6 || !ib->gpu) {                          // fans, or a SYSTEMMEM index buffer: indices through the arena
        if (!own_back(ib, 1, 0, ld(c, c->r[ESP], 4))) return D3DERR_OUTOFVIDEOMEMORY;
        own_touch(ib);
        uint32_t m = type == 6 ? 3 * count : n, ioff, *ip = gpu_idx(m, &ioff);
        const uint8_t *src = (const uint8_t *)G(ib->mem) + startidx * (i32 ? 4u : 2u);
        for (uint32_t k = 0; k < m; k++) {
            uint32_t j = type == 6 ? (k % 3 == 0 ? 0 : k / 3 + k % 3) : k, v = 0;
            memcpy(&v, src + j * (i32 ? 4u : 2u), i32 ? 4 : 2);
            ip[k] = v;
        }
        ix = (DrawIdx){0, 2, ioff, 0, base, m};
    } else ix = (DrawIdx){ib->gpu, i32 ? 2u : 1u, 0, startidx, base, n};
    draw(c, type, &ix, 0, 0);
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_DrawPrimitiveUP(Ctx *c) {
    DEV();
    uint32_t type = ARG(1), count = ARG(2), data = ARG(3), stride = ARG(4), n = prim_count_to_n(type, count);
    if (!n || !data || !stride) return D3DERR_INVALIDCALL;
    uint32_t voff;
    memcpy(gpu_vtx(n * stride, &voff), G(data), n * stride);
    DrawIdx ix = {0, 0, 0, 0, 0, n};
    if (type == 6) {
        uint32_t ioff, *ip = gpu_idx(3 * count, &ioff);
        for (uint32_t k = 0; k < count; k++) { ip[3 * k] = 0; ip[3 * k + 1] = k + 1; ip[3 * k + 2] = k + 2; }
        ix = (DrawIdx){0, 2, ioff, 0, 0, 3 * count};
    }
    draw(c, type, &ix, voff, stride);
    // D3D9: the UP draws leave stream 0 and the indices unset.
    if (dev.s.stream[0].stride) dev_dirty |= DIRTY_PIPE;
    dev.s.stream[0].vb = 0; dev.s.stream[0].off = 0; dev.s.stream[0].stride = 0;
    return D3D_OK;
}
static uint32_t IDirect3DDevice9_DrawIndexedPrimitiveUP(Ctx *c) {
    DEV();
    uint32_t type = ARG(1), vmin = ARG(2), nv = ARG(3), count = ARG(4), idata = ARG(5), ifmt = ARG(6), vdata = ARG(7), stride = ARG(8);
    uint32_t n = prim_count_to_n(type, count);
    if (!n || !idata || !vdata || !stride || (ifmt != F_INDEX16 && ifmt != F_INDEX32)) return D3DERR_INVALIDCALL;
    int i32 = ifmt == F_INDEX32;
    // Vertices vmin..vmin+nv-1 are the ones the indices reach; copy from 0 so the indices stay as they are.
    uint32_t voff, vbytes = (vmin + nv) * stride;
    memcpy(gpu_vtx(vbytes, &voff), G(vdata), vbytes);
    uint32_t m = type == 6 ? 3 * count : n, ioff, *ip = gpu_idx(m, &ioff);
    for (uint32_t k = 0; k < m; k++) {
        uint32_t j = type == 6 ? (k % 3 == 0 ? 0 : k / 3 + k % 3) : k, v = 0;
        memcpy(&v, G(idata + j * (i32 ? 4u : 2u)), i32 ? 4 : 2);
        ip[k] = v;
    }
    DrawIdx ix = {0, 2, ioff, 0, 0, m};
    draw(c, type, &ix, voff, stride);
    if (dev.s.stream[0].stride) dev_dirty |= DIRTY_PIPE;
    dev.s.stream[0].vb = 0; dev.s.stream[0].off = 0; dev.s.stream[0].stride = 0; dev.s.ib = 0;
    return D3D_OK;
}
// ProcessVertices: fixed-function vertex processing into a buffer. The game never calls it (census); D3D9 needs a
// software-vertex-processing device for it, which CreateDevice records.
static uint32_t IDirect3DDevice9_ProcessVertices(Ctx *c) { DEV(); return D3DERR_INVALIDCALL; }

// ---- state blocks ---------------------------------------------------------------------------------
static uint32_t guest_of(uint32_t k1) { Obj *o = obj_k(k1); return o ? o->guest : 0; }
static uint32_t IDirect3DDevice9_BeginStateBlock(Ctx *c) { DEV(); if (dev.recording) return D3DERR_INVALIDCALL; dev.recording = 1; atomic_store_explicit(&d3d9_recording_flag, 1, memory_order_release); dev.nrec = 0; return D3D_OK; }
static uint32_t IDirect3DDevice9_EndStateBlock(Ctx *c) {
    DEV(); if (!dev.recording || !ARG(1)) return D3DERR_INVALIDCALL;
    dev.recording = 0;
    atomic_store_explicit(&d3d9_recording_flag, 0, memory_order_release);
    uint32_t g = new_obj(c, I_SB);
    if (!g) {
        for (uint32_t i = 0; i < dev.nrec; i++)
            if (dev.rec[i].pidx >= 0 && dev.rec[i].a[dev.rec[i].pidx]) guest_free(dev.rec[i].a[dev.rec[i].pidx]);
        dev.nrec = 0;
        return D3DERR_OUTOFVIDEOMEMORY;
    }
    Obj *o = &objs[top];
    o->rec = malloc(sizeof(Rec) * (dev.nrec ? dev.nrec : 1));
    memcpy(o->rec, dev.rec, sizeof(Rec) * dev.nrec);
    o->nrec = dev.nrec;
    dev.nrec = 0;
    st(c, ARG(1), g, 4);
    return D3D_OK;
}
// CreateStateBlock(D3DSBT_ALL / PIXELSTATE / VERTEXSTATE): a snapshot; Apply restores the type's part (Wine lists).
static const uint8_t pixel_rs[] = {7, 8, 9, 14, 15, 16, 19, 20, 23, 24, 25, 26, 27, 36, 37, 38, 52, 53, 54, 55, 56, 57,
    58, 59, 60, 128, 129, 130, 131, 132, 133, 134, 135, 168, 171, 174, 175, 176, 185, 186, 187, 188, 189, 190, 191,
    192, 193, 194, 195, 198, 199, 200, 201, 202, 203, 204, 205, 206, 207, 208, 209};
static const uint8_t vertex_rs[] = {9, 22, 28, 29, 34, 35, 36, 37, 38, 48, 136, 137, 139, 140, 141, 142, 143, 145, 146,
    147, 148, 151, 152, 154, 155, 156, 157, 158, 159, 160, 161, 162, 163, 165, 166, 167, 170, 172, 173, 178, 179, 180,
    181, 182, 183, 184};
typedef struct { uint32_t type; State s; } Snap;
static uint32_t IDirect3DDevice9_CreateStateBlock(Ctx *c) {
    DEV();
    uint32_t type = ARG(1);
    if (!ARG(2) || type < 1 || type > 3) return D3DERR_INVALIDCALL;
    uint32_t g = new_obj(c, I_SB);
    if (!g) return D3DERR_OUTOFVIDEOMEMORY;
    Snap *sn = malloc(sizeof *sn);
    sn->type = type; sn->s = dev.s;
    objs[top].snap = sn;
    st(c, ARG(2), g, 4);
    return D3D_OK;
}
static void snap_apply(Snap *sn, int capture) {
    if (!capture) { consts_dirty(3); dev_dirty = DIRTY_ALL; memo_bind_valid = 0; memo_pipe = 0; }
    State *a = capture ? &sn->s : &dev.s;
    const State *b = capture ? &dev.s : &sn->s;
    if (sn->type == 1) { *a = *b; if (!capture) atomic_store_explicit(&d3d9_has_ps, dev.s.ps != 0, memory_order_relaxed); return; }
    if (sn->type == 2) {                                   // pixel state
        for (unsigned k = 0; k < sizeof pixel_rs; k++) a->rs[pixel_rs[k]] = b->rs[pixel_rs[k]];
        memcpy(a->tss, b->tss, sizeof a->tss);
        for (int s = 0; s < 16; s++) for (int t = 1; t < 14; t++) if (t != 1 || 1) a->ss[s][t] = b->ss[s][t];
        a->ps = b->ps; memcpy(a->psf, b->psf, sizeof a->psf); memcpy(a->psi, b->psi, sizeof a->psi); memcpy(a->psb, b->psb, sizeof a->psb);
        if (!capture) atomic_store_explicit(&d3d9_has_ps, dev.s.ps != 0, memory_order_relaxed);
    } else {                                               // vertex state
        for (unsigned k = 0; k < sizeof vertex_rs; k++) a->rs[vertex_rs[k]] = b->rs[vertex_rs[k]];
        for (int s = 0; s < 8; s++) { a->tss[s][11] = b->tss[s][11]; a->tss[s][24] = b->tss[s][24]; }
        a->decl = b->decl; a->fvf = b->fvf; a->vs = b->vs;
        memcpy(a->vsf, b->vsf, sizeof a->vsf); memcpy(a->vsi, b->vsi, sizeof a->vsi); memcpy(a->vsb, b->vsb, sizeof a->vsb);
        for (int s = 0; s < 16; s++) a->stream[s].freq = b->stream[s].freq;
        memcpy(a->light, b->light, sizeof a->light); memcpy(a->light_on, b->light_on, sizeof a->light_on);
        memcpy(a->light_set, b->light_set, sizeof a->light_set);
        a->npatch = b->npatch;
    }
}
static uint32_t IDirect3DStateBlock9_Apply(Ctx *c) {
    SELF(I_SB); if (dev.recording) return D3DERR_INVALIDCALL;
    if (o->snap) { snap_apply(o->snap, 0); return D3D_OK; }
    uint32_t sp = c->r[ESP];
    for (uint32_t k = 0; k < o->nrec && !c->halt; k++) {
        Rec *r = &o->rec[k]; c->r[ESP] = sp - 64;
        for (uint32_t i = 0; i < r->n; i++) st(c, c->r[ESP] + 4 + 4 * i, r->a[i], 4);
        st(c, c->r[ESP] + 4, dev.guest, 4);
        r->fn(c);
    }
    c->r[ESP] = sp;
    return D3D_OK;
}
static uint32_t IDirect3DStateBlock9_Capture(Ctx *c) {
    SELF(I_SB); if (dev.recording) return D3DERR_INVALIDCALL;
    if (o->snap) { snap_apply(o->snap, 1); return D3D_OK; }
    for (uint32_t k = 0; k < o->nrec; k++) {
        Rec *r = &o->rec[k]; uint32_t *a = r->a, d = r->pidx >= 0 ? a[r->pidx] : 0;
        if (r->fn == IDirect3DDevice9_SetRenderState) a[2] = dev.s.rs[a[1] & 255];
        else if (r->fn == IDirect3DDevice9_SetTextureStageState) a[3] = dev.s.tss[a[1] & 7][a[2] < 33 ? a[2] : 0];
        else if (r->fn == IDirect3DDevice9_SetSamplerState) { uint32_t *t = ss_of(a[1]); if (t && a[2] < 14) a[3] = t[a[2]]; }
        else if (r->fn == IDirect3DDevice9_SetTransform) memcpy(G(d), dev.s.xf[a[1] & 511], 64);
        else if (r->fn == IDirect3DDevice9_SetViewport) memcpy(G(d), &dev.s.vp, 24);
        else if (r->fn == IDirect3DDevice9_SetScissorRect) memcpy(G(d), dev.s.scissor, 16);
        else if (r->fn == IDirect3DDevice9_SetMaterial) memcpy(G(d), dev.s.material, 68);
        else if (r->fn == IDirect3DDevice9_SetLight) memcpy(G(d), dev.s.light[a[1] & 63], 104);
        else if (r->fn == IDirect3DDevice9_LightEnable) a[2] = dev.s.light_on[a[1] & 63];
        else if (r->fn == IDirect3DDevice9_SetClipPlane) memcpy(G(d), dev.s.clip[a[1] % 6], 16);
        else if (r->fn == IDirect3DDevice9_SetVertexDeclaration) a[1] = guest_of(dev.s.decl);
        else if (r->fn == IDirect3DDevice9_SetFVF) a[1] = dev.s.fvf;
        else if (r->fn == IDirect3DDevice9_SetVertexShader) a[1] = guest_of(dev.s.vs);
        else if (r->fn == IDirect3DDevice9_SetPixelShader) a[1] = guest_of(dev.s.ps);
        else if (r->fn == IDirect3DDevice9_SetIndices) a[1] = guest_of(dev.s.ib);
        else if (r->fn == IDirect3DDevice9_SetTexture && a[1] < 16) a[2] = guest_of(dev.s.tex[a[1]]);
        else if (r->fn == IDirect3DDevice9_SetStreamSource) { a[2] = guest_of(dev.s.stream[a[1] & 15].vb); a[3] = dev.s.stream[a[1] & 15].off; a[4] = dev.s.stream[a[1] & 15].stride; }
        else if (r->fn == IDirect3DDevice9_SetStreamSourceFreq) a[2] = dev.s.stream[a[1] & 15].freq;
        else if (r->fn == IDirect3DDevice9_SetVertexShaderConstantF) memcpy(G(d), dev.s.vsf[a[1] & 255], r->bytes);
        else if (r->fn == IDirect3DDevice9_SetPixelShaderConstantF) memcpy(G(d), dev.s.psf[a[1] % 224], r->bytes);
        else if (r->fn == IDirect3DDevice9_SetVertexShaderConstantI) memcpy(G(d), dev.s.vsi[a[1] & 15], r->bytes);
        else if (r->fn == IDirect3DDevice9_SetPixelShaderConstantI) memcpy(G(d), dev.s.psi[a[1] & 15], r->bytes);
        else if (r->fn == IDirect3DDevice9_SetVertexShaderConstantB) memcpy(G(d), &dev.s.vsb[a[1] & 15], r->bytes);
        else if (r->fn == IDirect3DDevice9_SetPixelShaderConstantB) memcpy(G(d), &dev.s.psb[a[1] & 15], r->bytes);
    }
    return D3D_OK;
}

// ---- queries ---------------------------------------------------------------------------------------
// OCCLUSION (9): the page counts the samples that pass between Issue(BEGIN) and Issue(END) with a WebGPU occlusion
// query and writes the count to the query's result word. By default, D3DQUERYTYPE_OCCLUSION is 1-frame pipelined
// asynchronously (DXVK/WebGPU pattern) so GetData(D3DGETDATA_FLUSH) returns the last completed GPU result without
// splitting the command encoder or stalling the render thread on mapAsync(READ) (~10 ms/frame). Set RN_SYNC_QUERY=1
// (?syncquery=1) to force synchronous mid-frame flush + wait. EVENT (8) and non-occlusion queries stay exact.
#define Q_UNSET 0xffffffffu
static uint32_t *q_res;                // occlusion results the page writes, one word per object (Q_UNSET = never completed)
static int q_sync_mode = -1;
static void q_res_init(void) {
    if (q_res) return;
    q_res = malloc((size_t)MAXOBJ * 4u);
    if (q_res) memset(q_res, 0xff, (size_t)MAXOBJ * 4u);
}
static uint32_t IDirect3DDevice9_CreateQuery(Ctx *c) {
    DEV(); uint32_t type = ARG(1), out = ARG(2);
    int ok = type == 8 || type == 9 || type == 10 || type == 11 || type == 12;   // EVENT OCCLUSION TIMESTAMP(DISJOINT, FREQ)
    if (!out) return ok ? D3D_OK : D3DERR_NOTAVAILABLE;        // D3D9: a NULL ppQuery asks whether the type exists
    st(c, out, 0, 4);
    if (!ok) return D3DERR_NOTAVAILABLE;
    uint32_t g = new_obj(c, I_QUERY);
    if (!g) return D3DERR_OUTOFVIDEOMEMORY;
    objs[top].type = type;
    if (type == 9) {
        q_res_init();
        if (q_res) __atomic_store_n(&q_res[top], Q_UNSET, __ATOMIC_RELEASE);
    }
    st(c, out, g, 4);
    return D3D_OK;
}
static uint32_t IDirect3DQuery9_GetType(Ctx *c) { SELF(I_QUERY); return o->type; }
static uint32_t q_size(uint32_t type) { return type == 10 || type == 12 ? 8 : 4; }
static uint32_t IDirect3DQuery9_GetDataSize(Ctx *c) { SELF(I_QUERY); return q_size(o->type); }
static uint32_t IDirect3DQuery9_Issue(Ctx *c) {
    SELF(I_QUERY);
    uint32_t flags = ARG(1);
    q_res_init();
    uintptr_t p = (uintptr_t)&q_res[idx(o)];
    if (o->type == 9) {
        if (flags & 2) {                                       // D3DISSUE_BEGIN
            if (o->qstate == 1) { uint32_t w4[4] = {id_of(o), 1, 0, 0}; gpu_cmd(GPU_QUERY, 4, w4); ++queries_sent; }   // a BEGIN restarts it
            uint32_t w4[4] = {id_of(o), 0, 0, 0}; gpu_cmd(GPU_QUERY, 4, w4);
            o->qstate = 1;
        } else if (flags & 1) {                                // D3DISSUE_END
            if (o->qstate != 1) { uint32_t w4[4] = {id_of(o), 0, 0, 0}; gpu_cmd(GPU_QUERY, 4, w4); }
            uint32_t w4[4] = {id_of(o), 1, (uint32_t)p, (uint32_t)((uint64_t)p >> 32)}; gpu_cmd(GPU_QUERY, 4, w4);
            o->qstate = 2; o->qwant = ++queries_sent;
        }
    } else if (flags & 1) {
        if (o->type == 8) { uint32_t w4[4] = {id_of(o), 2, (uint32_t)p, (uint32_t)((uint64_t)p >> 32)}; gpu_cmd(GPU_QUERY, 4, w4); o->qstate = 2; o->qwant = ++queries_sent; }
        else { o->qstate = 3; o->qres = (uint32_t)now_us(); }
    }
    return D3D_OK;
}
static uint32_t IDirect3DQuery9_GetData(Ctx *c) {
    SELF(I_QUERY);
    uint32_t out = ARG(1), size = ARG(2), flags = ARG(3);
    if (out && size < q_size(o->type) && size) return D3DERR_INVALIDCALL;
    if (o->qstate == 1) return D3DERR_INVALIDCALL;
    if (o->qstate == 3 || o->type == 10 || o->type == 11 || o->type == 12) {
        uint64_t v = o->type == 10 ? now_ns() : o->type == 12 ? 1000000000ull : 0;
        if (out && size) memcpy(G(out), &v, size < 8 ? size : 8);
        return D3D_OK;
    }
    if (o->qstate != 2) { if (out && size) memset(G(out), 0, size); return D3D_OK; }
    if (__builtin_expect(q_sync_mode < 0, 0)) {
        const char *e = getenv("RN_SYNC_QUERY");
        q_sync_mode = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    // Occlusion query readiness: wait for already-submitted queries; never fake 1024.
    int ready = (int32_t)(gpu_queries_done() - o->qwant) >= 0;
    if (o->type == 9 && !q_sync_mode) {
        int submitted = (int32_t)(queries_submitted - o->qwant) >= 0;
        // Pipelined async D3DQUERYTYPE_OCCLUSION: Mafia II polls frame N-1's queries in frame N (0x1733770 -> 0x17ab360).
        // Returning S_FALSE on flags=0 causes 0x17337f7 to write 0 pixels (snapping visible halos off and resetting the
        // smooth fade at 0x174d832), while returning a fake 1024 on FLUSH flashes occluded halos full-bright. When the
        // query was already submitted in an earlier Present, waiting once via futex lands the whole previous-frame batch
        // without splitting the current command encoder or busy-spinning 0x17ab3d0.
        if (!ready && submitted) {
            int dd = d3d9_release_all();
            gil_release();
            uint32_t q = gpu_wait_queries(o->qwant, 30000);
            gil_acquire();
            d3d9_reacquire(dd);
            ready = (int32_t)(q - o->qwant) >= 0;
        }
        if (!ready) {
            if ((flags & 1) && !submitted) submit(0);
            return S_FALSE;
        }
        uint32_t r = q_res ? __atomic_load_n(&q_res[idx(o)], __ATOMIC_ACQUIRE) : Q_UNSET;
        uint32_t v = (r != Q_UNSET) ? r : 0u;
        if (out && size) memcpy(G(out), &v, 4);
        return D3D_OK;
    }
    // Exact synchronous path for D3DQUERYTYPE_EVENT (type 8) and ?syncquery=1 opt-out.
    if ((flags & 1) && (int32_t)(queries_submitted - o->qwant) < 0) submit(0);
    if (!ready) {
        if (!(flags & 1)) return S_FALSE;
        int dd = d3d9_release_all();
        gil_release();
        uint32_t q = gpu_wait_queries(o->qwant, 1000);
        gil_acquire();
        d3d9_reacquire(dd);
        if ((int32_t)(q - o->qwant) < 0) return S_FALSE;
    }
    uint32_t r = q_res ? __atomic_load_n(&q_res[idx(o)], __ATOMIC_ACQUIRE) : 0u;
    uint32_t v = o->type == 8 ? 1u : (r == Q_UNSET ? 0u : r);
    if (out && size) memcpy(G(out), &v, 4);
    return D3D_OK;
}

// ---- swap chain ----------------------------------------------------------------------------------
static uint32_t IDirect3DSwapChain9_Present(Ctx *c) {
    SELF(I_SWAPCHAIN);
    st(c, c->r[ESP] + 4, dev.guest, 4);                       // same arguments after `this`, minus dwFlags
    return IDirect3DDevice9_Present(c);
}
static uint32_t IDirect3DSwapChain9_GetFrontBufferData(Ctx *c) { SELF(I_SWAPCHAIN); return front_buffer_data(c, ARG(1)); }
static uint32_t IDirect3DSwapChain9_GetBackBuffer(Ctx *c) { SELF(I_SWAPCHAIN); if (ARG(1) >= dev.pp[3] || !ARG(3)) return D3DERR_INVALIDCALL; return ref_out(c, ARG(3), dev.backbuf); }
static uint32_t IDirect3DSwapChain9_GetRasterStatus(Ctx *c) { SELF(I_SWAPCHAIN); return raster_status(c, ARG(1)); }
static uint32_t IDirect3DSwapChain9_GetDisplayMode(Ctx *c) { SELF(I_SWAPCHAIN); if (!ARG(1)) return D3DERR_INVALIDCALL; put_mode(c, ARG(1), dev.pp[8] ? DESK_W : dev.pp[0], dev.pp[8] ? DESK_H : dev.pp[1], F_X8R8G8B8); return D3D_OK; }
static uint32_t IDirect3DSwapChain9_GetPresentParameters(Ctx *c) { SELF(I_SWAPCHAIN); if (!ARG(1)) return D3DERR_INVALIDCALL; memcpy(G(ARG(1)), dev.pp, 56); return D3D_OK; }

// ---- the API table (host/dispatch.c find_api) ------------------------------------------------------
#define E(iface, name, n, fn) {"d3d9.dll", iface "::" name, n, fn}
#define DEVE(name, n) E("IDirect3DDevice9", #name, n, IDirect3DDevice9_##name)
#define D3DE(name, n) E("IDirect3D9", #name, n, IDirect3D9_##name)
#define UNKE(iface) E(iface, "QueryInterface", 3, unk_QueryInterface), E(iface, "AddRef", 1, unk_AddRef), E(iface, "Release", 1, unk_Release)
#define RESE(iface) UNKE(iface), E(iface, "GetDevice", 2, res_GetDevice), E(iface, "SetPrivateData", 5, res_SetPrivateData), \
    E(iface, "GetPrivateData", 4, res_GetPrivateData), E(iface, "FreePrivateData", 2, res_FreePrivateData), \
    E(iface, "SetPriority", 2, res_SetPriority), E(iface, "GetPriority", 1, res_GetPriority), E(iface, "PreLoad", 1, res_PreLoad), \
    E(iface, "GetType", 1, res_GetType)
#define TEXE(iface) RESE(iface), E(iface, "SetLOD", 2, tex_SetLOD), E(iface, "GetLOD", 1, tex_GetLOD), \
    E(iface, "GetLevelCount", 1, tex_GetLevelCount), E(iface, "SetAutoGenFilterType", 2, tex_SetAutoGenFilterType), \
    E(iface, "GetAutoGenFilterType", 1, tex_GetAutoGenFilterType), E(iface, "GenerateMipSubLevels", 1, tex_GenerateMipSubLevels)

const Api d3d9_apis[] = {
    {"d3d9.dll", "Direct3DCreate9", 1, Direct3DCreate9_},
    {"d3d9.dll", "Direct3DShaderValidatorCreate9", 0, Direct3DShaderValidatorCreate9_},
    {"d3d9.dll", "DebugSetMute", 0, DebugSetMute_},
    UNKE("IDirect3D9"), UNKE("IDirect3DDevice9"), UNKE("IDirect3DSwapChain9"), UNKE("IDirect3DVertexDeclaration9"),
    UNKE("IDirect3DVertexShader9"), UNKE("IDirect3DPixelShader9"), UNKE("IDirect3DStateBlock9"), UNKE("IDirect3DQuery9"),
    UNKE("IDirect3DVolume9"),
    RESE("IDirect3DSurface9"), RESE("IDirect3DVertexBuffer9"), RESE("IDirect3DIndexBuffer9"),
    TEXE("IDirect3DTexture9"), TEXE("IDirect3DCubeTexture9"), TEXE("IDirect3DVolumeTexture9"),
    D3DE(RegisterSoftwareDevice, 2), D3DE(GetAdapterCount, 1), D3DE(GetAdapterIdentifier, 4), D3DE(GetAdapterModeCount, 3),
    D3DE(EnumAdapterModes, 5), D3DE(GetAdapterDisplayMode, 3), D3DE(CheckDeviceType, 6),
    D3DE(CheckDeviceFormat, 7), D3DE(CheckDeviceMultiSampleType, 7), D3DE(CheckDepthStencilMatch, 6),
    D3DE(CheckDeviceFormatConversion, 5), D3DE(GetDeviceCaps, 4), D3DE(GetAdapterMonitor, 2), D3DE(CreateDevice, 7),
    DEVE(TestCooperativeLevel, 1), DEVE(GetAvailableTextureMem, 1), DEVE(EvictManagedResources, 1), DEVE(GetDirect3D, 2),
    DEVE(GetDeviceCaps, 2), DEVE(GetDisplayMode, 3), DEVE(GetCreationParameters, 2), DEVE(SetCursorProperties, 4),
    DEVE(SetCursorPosition, 4), DEVE(ShowCursor, 2), DEVE(CreateAdditionalSwapChain, 3), DEVE(GetSwapChain, 3),
    DEVE(GetNumberOfSwapChains, 1), DEVE(Reset, 2), DEVE(Present, 5), DEVE(GetBackBuffer, 5), DEVE(GetRasterStatus, 3),
    DEVE(SetDialogBoxMode, 2), DEVE(SetGammaRamp, 4), DEVE(GetGammaRamp, 3), DEVE(CreateTexture, 9),
    DEVE(CreateVolumeTexture, 10), DEVE(CreateCubeTexture, 8), DEVE(CreateVertexBuffer, 7), DEVE(CreateIndexBuffer, 7),
    DEVE(CreateRenderTarget, 9), DEVE(CreateDepthStencilSurface, 9), DEVE(UpdateSurface, 5), DEVE(UpdateTexture, 3),
    DEVE(GetRenderTargetData, 3), DEVE(GetFrontBufferData, 3), DEVE(StretchRect, 6), DEVE(ColorFill, 4),
    DEVE(CreateOffscreenPlainSurface, 7), DEVE(SetRenderTarget, 3), DEVE(GetRenderTarget, 3),
    DEVE(SetDepthStencilSurface, 2), DEVE(GetDepthStencilSurface, 2), DEVE(BeginScene, 1), DEVE(EndScene, 1),
    DEVE(Clear, 7), DEVE(SetTransform, 3), DEVE(GetTransform, 3), DEVE(MultiplyTransform, 3), DEVE(SetViewport, 2),
    DEVE(GetViewport, 2), DEVE(SetMaterial, 2), DEVE(GetMaterial, 2), DEVE(SetLight, 3), DEVE(GetLight, 3),
    DEVE(LightEnable, 3), DEVE(GetLightEnable, 3), DEVE(SetClipPlane, 3), DEVE(GetClipPlane, 3),
    DEVE(SetRenderState, 3), DEVE(GetRenderState, 3), DEVE(CreateStateBlock, 3), DEVE(BeginStateBlock, 1),
    DEVE(EndStateBlock, 2), DEVE(SetClipStatus, 2), DEVE(GetClipStatus, 2), DEVE(GetTexture, 3), DEVE(SetTexture, 3),
    DEVE(GetTextureStageState, 4), DEVE(SetTextureStageState, 4), DEVE(GetSamplerState, 4), DEVE(SetSamplerState, 4),
    DEVE(ValidateDevice, 2), DEVE(SetPaletteEntries, 3), DEVE(GetPaletteEntries, 3), DEVE(SetCurrentTexturePalette, 2),
    DEVE(GetCurrentTexturePalette, 2), DEVE(SetScissorRect, 2), DEVE(GetScissorRect, 2),
    DEVE(SetSoftwareVertexProcessing, 2), DEVE(GetSoftwareVertexProcessing, 1), DEVE(SetNPatchMode, 2),
    DEVE(GetNPatchMode, 1), DEVE(DrawPrimitive, 4), DEVE(DrawIndexedPrimitive, 7), DEVE(DrawPrimitiveUP, 5),
    DEVE(DrawIndexedPrimitiveUP, 9), DEVE(ProcessVertices, 7), DEVE(CreateVertexDeclaration, 3),
    DEVE(SetVertexDeclaration, 2), DEVE(GetVertexDeclaration, 2), DEVE(SetFVF, 2), DEVE(GetFVF, 2),
    DEVE(CreateVertexShader, 3), DEVE(SetVertexShader, 2), DEVE(GetVertexShader, 2),
    DEVE(SetVertexShaderConstantF, 4), DEVE(GetVertexShaderConstantF, 4), DEVE(SetVertexShaderConstantI, 4),
    DEVE(GetVertexShaderConstantI, 4), DEVE(SetVertexShaderConstantB, 4), DEVE(GetVertexShaderConstantB, 4),
    DEVE(SetStreamSource, 5), DEVE(GetStreamSource, 5), DEVE(SetStreamSourceFreq, 3), DEVE(GetStreamSourceFreq, 3),
    DEVE(SetIndices, 2), DEVE(GetIndices, 2), DEVE(CreatePixelShader, 3), DEVE(SetPixelShader, 2), DEVE(GetPixelShader, 2),
    DEVE(SetPixelShaderConstantF, 4), DEVE(GetPixelShaderConstantF, 4), DEVE(SetPixelShaderConstantI, 4),
    DEVE(GetPixelShaderConstantI, 4), DEVE(SetPixelShaderConstantB, 4), DEVE(GetPixelShaderConstantB, 4),
    DEVE(DrawRectPatch, 4), DEVE(DrawTriPatch, 4), DEVE(DeletePatch, 2), DEVE(CreateQuery, 3),
    E("IDirect3DSurface9", "GetContainer", 3, IDirect3DSurface9_GetContainer),
    E("IDirect3DSurface9", "GetDesc", 2, IDirect3DSurface9_GetDesc),
    E("IDirect3DSurface9", "LockRect", 4, IDirect3DSurface9_LockRect),
    E("IDirect3DSurface9", "UnlockRect", 1, IDirect3DSurface9_UnlockRect),
    E("IDirect3DSurface9", "GetDC", 2, IDirect3DSurface9_GetDC),
    E("IDirect3DSurface9", "ReleaseDC", 2, IDirect3DSurface9_ReleaseDC),
    E("IDirect3DVolume9", "GetDevice", 2, res_GetDevice),
    E("IDirect3DVolume9", "SetPrivateData", 5, res_SetPrivateData),
    E("IDirect3DVolume9", "GetPrivateData", 4, res_GetPrivateData),
    E("IDirect3DVolume9", "FreePrivateData", 2, res_FreePrivateData),
    E("IDirect3DVolume9", "GetContainer", 3, IDirect3DVolume9_GetContainer),
    E("IDirect3DVolume9", "GetDesc", 2, IDirect3DVolume9_GetDesc),
    E("IDirect3DVolume9", "LockBox", 4, IDirect3DVolume9_LockBox),
    E("IDirect3DVolume9", "UnlockBox", 1, IDirect3DVolume9_UnlockBox),
    E("IDirect3DTexture9", "GetLevelDesc", 3, IDirect3DTexture9_GetLevelDesc),
    E("IDirect3DTexture9", "GetSurfaceLevel", 3, IDirect3DTexture9_GetSurfaceLevel),
    E("IDirect3DTexture9", "LockRect", 5, IDirect3DTexture9_LockRect),
    E("IDirect3DTexture9", "UnlockRect", 2, IDirect3DTexture9_UnlockRect),
    E("IDirect3DTexture9", "AddDirtyRect", 2, IDirect3DTexture9_AddDirtyRect),
    E("IDirect3DVolumeTexture9", "GetLevelDesc", 3, IDirect3DVolumeTexture9_GetLevelDesc),
    E("IDirect3DVolumeTexture9", "GetVolumeLevel", 3, IDirect3DVolumeTexture9_GetVolumeLevel),
    E("IDirect3DVolumeTexture9", "LockBox", 5, IDirect3DVolumeTexture9_LockBox),
    E("IDirect3DVolumeTexture9", "UnlockBox", 2, IDirect3DVolumeTexture9_UnlockBox),
    E("IDirect3DVolumeTexture9", "AddDirtyBox", 2, IDirect3DVolumeTexture9_AddDirtyBox),
    E("IDirect3DCubeTexture9", "GetLevelDesc", 3, IDirect3DCubeTexture9_GetLevelDesc),
    E("IDirect3DCubeTexture9", "GetCubeMapSurface", 4, IDirect3DCubeTexture9_GetCubeMapSurface),
    E("IDirect3DCubeTexture9", "LockRect", 6, IDirect3DCubeTexture9_LockRect),
    E("IDirect3DCubeTexture9", "UnlockRect", 3, IDirect3DCubeTexture9_UnlockRect),
    E("IDirect3DCubeTexture9", "AddDirtyRect", 3, IDirect3DCubeTexture9_AddDirtyRect),
    E("IDirect3DVertexBuffer9", "Lock", 5, IDirect3DVertexBuffer9_Lock),
    E("IDirect3DVertexBuffer9", "Unlock", 1, IDirect3DVertexBuffer9_Unlock),
    E("IDirect3DVertexBuffer9", "GetDesc", 2, IDirect3DVertexBuffer9_GetDesc),
    E("IDirect3DIndexBuffer9", "Lock", 5, IDirect3DIndexBuffer9_Lock),
    E("IDirect3DIndexBuffer9", "Unlock", 1, IDirect3DIndexBuffer9_Unlock),
    E("IDirect3DIndexBuffer9", "GetDesc", 2, IDirect3DIndexBuffer9_GetDesc),
    E("IDirect3DSwapChain9", "Present", 6, IDirect3DSwapChain9_Present),
    E("IDirect3DSwapChain9", "GetFrontBufferData", 2, IDirect3DSwapChain9_GetFrontBufferData),
    E("IDirect3DSwapChain9", "GetBackBuffer", 4, IDirect3DSwapChain9_GetBackBuffer),
    E("IDirect3DSwapChain9", "GetRasterStatus", 2, IDirect3DSwapChain9_GetRasterStatus),
    E("IDirect3DSwapChain9", "GetDisplayMode", 2, IDirect3DSwapChain9_GetDisplayMode),
    E("IDirect3DSwapChain9", "GetDevice", 2, res_GetDevice),
    E("IDirect3DSwapChain9", "GetPresentParameters", 2, IDirect3DSwapChain9_GetPresentParameters),
    E("IDirect3DVertexDeclaration9", "GetDevice", 2, res_GetDevice),
    E("IDirect3DVertexDeclaration9", "GetDeclaration", 3, IDirect3DVertexDeclaration9_GetDeclaration),
    E("IDirect3DVertexShader9", "GetDevice", 2, res_GetDevice),
    E("IDirect3DVertexShader9", "GetFunction", 3, shader_GetFunction),
    E("IDirect3DPixelShader9", "GetDevice", 2, res_GetDevice),
    E("IDirect3DPixelShader9", "GetFunction", 3, shader_GetFunction),
    E("IDirect3DStateBlock9", "GetDevice", 2, res_GetDevice),
    E("IDirect3DStateBlock9", "Capture", 1, IDirect3DStateBlock9_Capture),
    E("IDirect3DStateBlock9", "Apply", 1, IDirect3DStateBlock9_Apply),
    E("IDirect3DQuery9", "GetDevice", 2, res_GetDevice),
    E("IDirect3DQuery9", "GetType", 1, IDirect3DQuery9_GetType),
    E("IDirect3DQuery9", "GetDataSize", 1, IDirect3DQuery9_GetDataSize),
    E("IDirect3DQuery9", "Issue", 2, IDirect3DQuery9_Issue),
    E("IDirect3DQuery9", "GetData", 4, IDirect3DQuery9_GetData),
};
const int d3d9_api_count = sizeof d3d9_apis / sizeof d3d9_apis[0];

// ---- snapshot (host/snap.c) ---------------------------------------------------------------------------------------------
// Saved: the device record, every object slot with its shader tokens / declaration elements / state block records /
// private data, the FVF declarations, vtables, query results. Every CPU copy (buffers, texture levels, lockable and
// system-memory surfaces) is guest memory, which the snapshot holds. Load replays each live GPU object in slot order
// (its id is its slot) and uploads those copies: render target contents are not saved (they come back undefined; a game
// that clears or redraws them every frame does not see it). Transient caches (pipelines, bind groups, constant blocks,
// pixel shader variants) start empty in the fresh process, as on both sides of the mailbox.
#include "snap.h"
// Sends every live GPU object to a page that has none of them (a restored snapshot, a replaced GPU device): all the
// definitions first, in slot order and in one packet, then the CPU copies into them. flush_big gives d3d9_mu up while it
// waits, so another game thread may lock, create or free objects during the copies: their ids already exist by then.
static void replay_objects(const char *why) {
    Ctx *c = g_ctx;
    uint32_t nt = 0, nx = 0, nl = 0, nb = 0, nd = 0;
    for (int k = 0; k < nobjs; k++) {
        Obj *o = &objs[k];
        if (!o->gpu) continue;
        uint32_t gf = gf_of(o->fmt, NULL), flags = (o->usage & (U_RENDERTARGET | U_DEPTHSTENCIL)) ? 1u : 0u;
        switch (o->iface) {
        case I_SURFACE: if (!o->container) { uint32_t t[4] = {o->gpu, o->w, o->h, gf}; gpu_cmd(GPU_TARGET, 4, t); nt++; } break;
        case I_TEXTURE: gpu_texture(o, gf, flags); nx++; break;
        case I_CUBE: { uint32_t w[5] = {o->gpu, o->w, o->levels, gf, flags}; gpu_cmd(GPU_CUBE, 5, w); nx++; break; }
        case I_VOLTEX: { uint32_t w[6] = {o->gpu, o->w, o->h, o->d, o->levels, gf}; gpu_cmd(GPU_VOLUME, 6, w); nx++; break; }
        case I_VB: case I_IB: {
            uint32_t w[3] = {o->gpu, o->iface == I_IB ? (o->fmt == F_INDEX32 ? 2u : 1u) : 0u, (o->size + 3u) & ~3u};
            gpu_cmd(GPU_BUF, 3, w); nb++;
            break;
        }
        case I_VS: case I_PS: break;                       // sent by the first draw that uses it (shader_use)
        case I_DECL: {
            uint32_t nel = o->nblob / 2, w[2 + 2 * 65];
            w[0] = o->gpu; w[1] = nel;
            memcpy(w + 2, o->blob, 8u * nel);
            gpu_cmd(GPU_DECL, (int)(2 + 2 * nel), w); nd++;
            break;
        }
        }
    }
    uint32_t off;
    memcpy(gpu_blob(sizeof dev.gamma, &off), dev.gamma, sizeof dev.gamma);
    gpu_cmd(GPU_GAMMA, 1, &off);
    consts_dirty(3);
    for (int k = 0; k < nobjs; k++) {
        Obj *o = &objs[k];
        if (o->iface == I_TEXTURE || o->iface == I_CUBE || o->iface == I_VOLTEX) {
            for (uint32_t l = 0; o->gpu && l < o->levels * (o->iface == I_CUBE ? 6u : 1u); l++) {
                Obj *lv = &objs[o->level0 + l];
                if (lv->mem) { upload(lv, 0, lv->h, 0, lv->d ? lv->d : 1); nl++; }
                else if (own_gone(lv)) {
                    uint32_t w4[4] = {img_id(lv), img_lvl(lv) & 255u, lv->layer, 0};
                    gpu_cmd(GPU_OWN_RESTORE, 4, w4);
                    nl++;
                }
            }
        } else if ((o->iface == I_VB || o->iface == I_IB) && o->gpu) {
            if (o->mem) {
                uint32_t n = (o->size + 3u) & ~3u, boff;
                uint8_t *p = gpu_blob(n, &boff);
                memcpy(p, G(o->mem), o->size);
                memset(p + o->size, 0, n - o->size);
                uint32_t w[5] = {o->gpu, 0, n, boff, 0};
                gpu_cmd(GPU_BUFDATA, 5, w);
                o->sh_lo = o->sh_hi = 0;                       // the next Unlock uploads its whole range
                flush_big();
            } else if (own_gone(o)) {
                uint32_t w4[4] = {o->gpu, 0, 0, 1};
                gpu_cmd(GPU_OWN_RESTORE, 4, w4);
            }
        }
    }
    rn_log("%s: d3d9 replayed %u targets, %u textures (%u levels uploaded), %u buffers, %u declarations (own_gone=%u)", why, nt, nx, nl, nb, nd, own_n.gone);
}
// The page lost its GPU device (driver reset, sleep, GPU process crash) and opened a new one: forget every id the old one was
// given and send the live objects again. Runs on the presenting thread, between two frames. Contents that only the GPU had
// (render targets) come back as the game draws them, as after a Quick Resume.
static void device_restore(void) {
    static uint32_t gen;
    uint32_t g = gpu_device_gen();
    if (g == gen) return;
    gen = g;
    uint64_t t0 = now_us();
    while (!gpu_packet_empty()) submit(0);                 // another thread's commands for the old device
    gpu_cmd(GPU_RESTORE, 1, &g);
    gpu_tab_free(pipes); gpu_tab_free(binds); pipes = binds = NULL;
    memo_pipe = memo_bind = 0; memo_bind_valid = 0; memo_bind_ps = NULL; vsu_vs_id = 0; dev_dirty = DIRTY_ALL;
    memset(var_owner, 0, sizeof var_owner); variant_next = var_live_cnt = 0;
    for (int k = 0; k < nobjs; k++) { objs[k].sm.sent = 0; memset(objs[k].var_id, 0, sizeof objs[k].var_id); }
    replay_objects("gpu device restored");
    rn_log("gpu device restored in %.0f ms", (double)(now_us() - t0) / 1000);
}
// An epoch (host/snap.c) leaves the dropped copies where they are. They sit in the disk store already and do not change while they are gone, so
// the epoch only needs the store's index as of this point of the command stream: GPU_OWN_RESTORE kind 4 has web/gpu.js keep it, and
// d3d9_snap_save adds which objects were gone. Returns the mark's number, 0 = nothing is gone, OWN_NOMARK = a copy lives on the GPU only.
static uint32_t own_marked;
uint32_t d3d9_own_mark(void) {
    static uint32_t last;
    own_marked = 0;
    if (!own_n.gone) return 0;
    if (!own_opfs || own_dead || gpu_own_ready() != 1) return OWN_NOMARK;
    struct timespec ts;                                    // the real clock: now_us goes back with a restore, and would repeat a kept mark
    clock_gettime(CLOCK_REALTIME, &ts);
    uint32_t m = (uint32_t)((uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000);
    if (m <= last) m = last + 1;
    if (!m || m == OWN_NOMARK) m = 1;
    last = own_marked = m;
    uint32_t w4[4] = {m, 0, 0, 4};
    gpu_cmd(GPU_OWN_RESTORE, 4, w4);                       // goes out with the next packet: nothing waits for it here
    return m;
}
// The end of the d3d9 section, absent when nothing was gone: {mark, n, has sums, n x {slot, sum}}.
static void own_save(FILE *f) {
    if (!own_marked || !own_n.gone) return;
    uint32_t h[3] = {own_marked, 0, own_sum != NULL};
    for (int k = 0; k < nobjs; k++) h[1] += (uint32_t)own_gone(&objs[k]);
    SNAP_W(f, h);
    for (uint32_t k = 0; k < (uint32_t)nobjs; k++) if (own_gone(&objs[k])) { uint32_t e[2] = {k, own_sum ? own_sum[k] : 0}; SNAP_W(f, e); }
    own_marked = 0;
}
static _Atomic uint32_t own_adopted;                       // web/gpu.js answers a kind 3: 1 = the store has that index, 2 = it does not
static int own_load(FILE *f) {
    uint32_t h[3];
    if (!SNAP_R(f, h)) return 1;                           // the section ended: every copy is in guest memory
    for (uint64_t t0 = now_us(); !gpu_own_ready() && now_us() - t0 < 10000000;) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); }
    if (!own_on() || !own_opfs || gpu_own_ready() != 1) { rn_log("snap: %u copies are in the disk store, which does not open here", h[1]); return 0; }
    if (h[2] && !own_sum) own_sum = calloc(MAXOBJ, 4);
    for (uint32_t k = 0; k < h[1]; k++) {
        uint32_t e[2];
        if (!SNAP_R(f, e) || e[0] >= (uint32_t)nobjs || objs[e[0]].mem) return 0;
        own_last[e[0]] = 1u << 31; own_backed[e[0]] = 1;
        if (own_sum) own_sum[e[0]] = e[1];
        own_n.gone++; own_n.bytes += cpu_size(&objs[e[0]]);
    }
    own_adopted = 0;
    uint32_t w4[4] = {h[0], 0, (uint32_t)(uintptr_t)&own_adopted, 3};
    gpu_cmd(GPU_OWN_RESTORE, 4, w4);
    submit(0);
    for (uint64_t t0 = now_us(); !own_adopted && now_us() - t0 < 10000000;) { struct timespec ts = {0, 200000}; nanosleep(&ts, NULL); }
    rn_log("snap: d3d9 %u copies (%.1f MB) stay in the disk store, mark %u: %s", own_n.gone, (double)own_n.bytes / 1048576, h[0],
           own_adopted == 1 ? "found" : own_adopted ? "NOT there" : "no answer");
    return own_adopted == 1;
}
static int rec_fn_index(HostFn fn) { for (int k = 0; k < d3d9_api_count; k++) if (d3d9_apis[k].fn == fn) return k; return -1; }
int d3d9_snap_save(FILE *f) {
    static uint32_t lost_logged = ~0u;                     // an epoch every ten seconds: say it when it changes
    if (dev.recording) { rn_log("snap: d3d9 is recording a state block"); return 0; }
    for (int k = 0; k < nobjs; k++) {
        if (objs[k].locked) { rn_log("snap: d3d9 object %d is locked", k + 1); return 0; }
        if (objs[k].iface == I_QUERY && objs[k].qstate == 1) { rn_log("snap: d3d9 query %d is building", k + 1); return 0; }
    }
    // Issued queries: wait until the GPU answered every one (their results are then final in q_res).
    if ((int32_t)(queries_submitted - queries_sent) < 0) submit(0);
    for (uint64_t t0 = now_us(); (int32_t)(gpu_queries_done() - queries_sent) < 0; ) {
        if (now_us() - t0 > 2000000) { rn_log("snap: d3d9 queries not answered"); return 0; }
        int dd = d3d9_release_all();
        gil_release(); gil_acquire();
        d3d9_reacquire(dd);
    }
    uint32_t osz = (uint32_t)sizeof(Obj) | 0x80000000u, dsz = sizeof dev, lost = 0;
    SNAP_W(f, osz); SNAP_W(f, dsz);
    typeof(dev) d = dev;
    d.rec = NULL; d.nrec = d.caprec = 0;
    SNAP_W(f, d);
    SNAP_W(f, d3d9_obj); SNAP_W(f, vtables); SNAP_W(f, nobjs); SNAP_W(f, top); SNAP_W(f, run_at); SNAP_W(f, run_n); SNAP_W(f, cursor);
    SNAP_W(f, fvf_decl_cache); SNAP_W(f, fvf_code); SNAP_W(f, nfvf); SNAP_W(f, vram_used); SNAP_W(f, vtx_ss); SNAP_W(f, cursor_shown);
    int ffp[2] = {ffp_ps[0] ? (int)idx(ffp_ps[0]) + 1 : 0, ffp_ps[1] ? (int)idx(ffp_ps[1]) + 1 : 0};
    SNAP_W(f, ffp);
    uint8_t has_q = q_res != NULL;
    SNAP_W(f, has_q);
    if (has_q) fwrite(q_res, 4, (size_t)nobjs, f);
    // About 60,000 objects, 21.5 MB: one copy into a block and one fwrite per block. A locked fwrite per field stopped the game 13 to 50 ms
    // at every commit of the session log. The bytes are the same ones.
    enum { BLK = 256 << 10 };
    static uint8_t *blk;
    if (!blk && !(blk = malloc(BLK + sizeof(Obj) + 64))) return 0;
    size_t bn = 0;
#define BLK_FLUSH() do { if (bn) fwrite(blk, 1, bn, f); bn = 0; } while (0)
    for (int k = 0; k < nobjs; k++) {
        const Obj *src = &objs[k];
        if (bn >= BLK) BLK_FLUSH();
        if (src->destroyed && !src->refs && !src->gpu && !src->mem && !src->container && !src->levels &&
            !src->blob && !src->nrec && !src->snap && !src->priv && !bound(k)) {
            blk[bn++] = 0;
            memcpy(blk + bn, &src->guest, sizeof src->guest); bn += sizeof src->guest;
            continue;
        }
        blk[bn++] = 1;
        Obj *o = (Obj *)(blk + bn);                    // unaligned: written through memset and memcpy only
        memcpy(o, src, sizeof *o); bn += sizeof *o;
#define BLK_ZERO(m) memset((uint8_t *)o + offsetof(Obj, m), 0, sizeof o->m)
        BLK_ZERO(sm); BLK_ZERO(blob); BLK_ZERO(rec); BLK_ZERO(snap); BLK_ZERO(priv);
        BLK_ZERO(shadow); BLK_ZERO(sh_lo); BLK_ZERO(sh_hi);      // host copy of a buffer (52555dc): rebuilt by later unlocks
        BLK_ZERO(var_id);
        if (src->qstate == 2) BLK_ZERO(qwant);
#undef BLK_ZERO
        if (!src->nblob && !src->nrec && !src->snap && !src->priv) { memset(blk + bn, 0, 5); bn += 5; }   // has_snap, np
        else {
            BLK_FLUSH();
            if (src->nblob) fwrite(src->blob, 4, src->nblob, f);
            for (uint32_t r = 0; r < src->nrec; r++) {
                Rec rr = src->rec[r];
                int fi = rec_fn_index(rr.fn);
                if (fi < 0) { rn_log("snap: d3d9 state block record without a method"); return 0; }
                rr.fn = (HostFn)(uintptr_t)fi;
                SNAP_W(f, rr);
            }
            uint8_t has_snap = src->snap != NULL;
            SNAP_W(f, has_snap);
            if (has_snap) fwrite(src->snap, sizeof(Snap), 1, f);
            uint32_t np = 0;
            for (Priv *p = src->priv; p; p = p->next) np++;
            SNAP_W(f, np);
            for (Priv *p = src->priv; p; p = p->next) { fwrite(p->guid, 16, 1, f); SNAP_W(f, p->n); SNAP_W(f, p->flags); fwrite(p->data, 1, p->n, f); }
        }
        lost += src->gpu && src->iface == I_SURFACE && !src->container;
        if ((src->iface == I_TEXTURE || src->iface == I_CUBE) && src->gpu && (src->usage & (U_RENDERTARGET | U_DEPTHSTENCIL))) lost++;
    }
    BLK_FLUSH();
#undef BLK_FLUSH
    own_save(f);
    if (lost != lost_logged) rn_log("snap: d3d9 %d object slots, %u render targets/depth surfaces whose contents are not saved", nobjs, lost);
    lost_logged = lost;
    return 1;
}
int d3d9_snap_load(FILE *f, Ctx *c) {
    (void)c;
    uint32_t osz, dsz;
    if (!SNAP_R(f, osz)) return 0;
    int o_sparse = (osz & 0x80000000u) != 0;
    if ((osz & 0x7fffffffu) != sizeof(Obj) || !SNAP_R(f, dsz) || dsz != sizeof dev || !SNAP_R(f, dev)) return 0;
    int ffp[2];
    uint8_t has_q;
    if (!SNAP_R(f, d3d9_obj) || !SNAP_R(f, vtables) || !SNAP_R(f, nobjs) || nobjs < 0 || nobjs > MAXOBJ || !SNAP_R(f, top) ||
        !SNAP_R(f, run_at) || !SNAP_R(f, run_n) || !SNAP_R(f, cursor) || !SNAP_R(f, fvf_decl_cache) || !SNAP_R(f, fvf_code) ||
        !SNAP_R(f, nfvf) || !SNAP_R(f, vram_used) || !SNAP_R(f, vtx_ss) || !SNAP_R(f, cursor_shown) || !SNAP_R(f, ffp) || !SNAP_R(f, has_q)) return 0;
    if (!objs) objs = calloc(MAXOBJ, sizeof *objs);
    if (own_last) memset(own_last, 0, MAXOBJ * 4u);
    if (own_backed) memset(own_backed, 0, MAXOBJ);
    if (own_pin) memset(own_pin, 0, MAXOBJ);
    if (own_sum) memset(own_sum, 0, MAXOBJ * 4u);
    for (int k = 0; k < MAXOBJ; k++) if (c_maps[k]) { free(c_maps[k]); c_maps[k] = NULL; }
    cblk[0].sh = cblk[1].sh = NULL; cblk[0].serial = cblk[1].serial = ~0u;
    memset(&own_n, 0, sizeof own_n);
    own_draining = 0; own_drain_k = 0;
    if (has_q) { if (!q_res) q_res = calloc(MAXOBJ, 4); if (fread(q_res, 4, (size_t)nobjs, f) != (size_t)nobjs) return 0; }
    for (int k = 0; k < nobjs; k++) {
        Obj *o = &objs[k];
        if (o_sparse) {
            uint8_t tag;
            if (!SNAP_R(f, tag)) return 0;
            if (!tag) { memset(o, 0, sizeof *o); o->destroyed = 1; if (!SNAP_R(f, o->guest)) return 0; continue; }
        }
        if (!SNAP_R(f, *o)) return 0;
        o->shadow = NULL;                            // a host pointer of the saving process (a Ch2 restore freed it in buf_unlock)
        if (o->nblob) { o->blob = malloc(4u * o->nblob); if (fread(o->blob, 4, o->nblob, f) != o->nblob) return 0; }
        if (o->nrec) {
            o->rec = malloc(sizeof(Rec) * o->nrec);
            for (uint32_t r = 0; r < o->nrec; r++) {
                if (!SNAP_R(f, o->rec[r])) return 0;
                uintptr_t fi = (uintptr_t)o->rec[r].fn;
                if (fi >= (uintptr_t)d3d9_api_count) return 0;
                o->rec[r].fn = d3d9_apis[fi].fn;
            }
        }
        uint8_t has_snap;
        uint32_t np;
        if (!SNAP_R(f, has_snap)) return 0;
        if (has_snap) { o->snap = malloc(sizeof(Snap)); if (fread(o->snap, sizeof(Snap), 1, f) != 1) return 0; }
        if (!SNAP_R(f, np)) return 0;
        for (Priv **pp = &o->priv; np--; pp = &(*pp)->next) {
            Priv *p = calloc(1, sizeof *p);
            if (fread(p->guid, 16, 1, f) != 1 || !SNAP_R(f, p->n) || !SNAP_R(f, p->flags)) return 0;
            p->data = malloc(p->n ? p->n : 1);
            if (fread(p->data, 1, p->n, f) != p->n) return 0;
            *pp = p;
        }
    }
    ffp_ps[0] = ffp[0] ? &objs[ffp[0] - 1] : NULL;
    ffp_ps[1] = ffp[1] ? &objs[ffp[1] - 1] : NULL;
    queries_sent = queries_submitted = 0;
    if (!own_load(f)) return 0;
    replay_objects("snap");
    return 1;
}

void d3d9_stats(uint32_t *nobjs_out, uint32_t *live_out, uint32_t *reused_out, uint32_t *destroyed_out,
                uint32_t *vram_out, uint32_t *var_live_out, uint32_t *dead_q_out, uint32_t *pipes_out, uint32_t *binds_out) {
    uint32_t live = 0, by_if[I_N] = {0};
    if (objs) {
        for (int k = 0; k < nobjs; k++) {
            const Obj *o = &objs[k];
            if (!o->container && (o->refs || !o->destroyed)) {
                live++;
                if ((unsigned)o->iface < I_N) by_if[o->iface]++;
            }
        }
    }
    rn_log("d3d9_if: surf=%u tex=%u vol=%u cube=%u vb=%u ib=%u decl=%u vs=%u ps=%u sb=%u qry=%u deadq=%u",
           by_if[I_SURFACE], by_if[I_TEXTURE], by_if[I_VOLTEX], by_if[I_CUBE],
           by_if[I_VB], by_if[I_IB], by_if[I_DECL], by_if[I_VS], by_if[I_PS], by_if[I_SB], by_if[I_QUERY], ndead_q);
    if (nobjs_out) *nobjs_out = (uint32_t)nobjs;
    if (live_out) *live_out = live;
    if (reused_out) *reused_out = d3d9_reused_cnt;
    if (destroyed_out) *destroyed_out = d3d9_destroyed_cnt;
    if (vram_out) *vram_out = vram_used;
    if (var_live_out) *var_live_out = var_live_cnt;
    if (dead_q_out) *dead_q_out = ndead_q;
    if (pipes_out) *pipes_out = gpu_tab_live(pipes);
    if (binds_out) *binds_out = gpu_tab_live(binds);
}

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
// CPU copies the d3d9 layer keeps in guest memory, by owner (bytes): [0] texture levels DXT, [1] texture levels other,
// [2] their count, [3] vertex buffers, [4] index buffers, [5] standalone surfaces, [6] host shadows (malloc),
// [7] texture levels of MANAGED textures, [8] SYSTEMMEM, [9] DEFAULT (lockable), [10] VB+IB of MANAGED pool.
static uint32_t d3d9_mem_buf[16];
EMSCRIPTEN_KEEPALIVE uint32_t rn_d3d9_mem(void) {
    memset(d3d9_mem_buf, 0, sizeof d3d9_mem_buf);
    for (int k = 0; k < nobjs; k++) {
        Obj *o = &objs[k];
        if (o->destroyed || !o->mem) continue;
        uint32_t sz = cpu_size(o);
        Obj *w = owner(o);
        if (o->container) { d3d9_mem_buf[is_dxt(o->fmt) ? 0 : 1] += sz; d3d9_mem_buf[2]++; }
        else if (o->iface == I_VB) d3d9_mem_buf[3] += sz;
        else if (o->iface == I_IB) d3d9_mem_buf[4] += sz;
        else d3d9_mem_buf[5] += sz;
        d3d9_mem_buf[w->pool == POOL_MANAGED ? (o->container ? 7 : 10) : w->pool == POOL_SYSTEMMEM ? 8 : 9] += sz;
    }
    d3d9_mem_buf[6] = (uint32_t)shadow_bytes;
    for (int k = 0; k < nobjs; k++) {                  // [11] shader tokens / decl blobs (malloc), [12] private data, [13] live shaders
        Obj *o = &objs[k];
        if (o->destroyed) continue;
        if (o->blob) d3d9_mem_buf[11] += 4u * o->nblob;
        for (Priv *q = o->priv; q; q = q->next) d3d9_mem_buf[12] += q->n;
        if (o->iface == I_VS || o->iface == I_PS) d3d9_mem_buf[13]++;
    }
    return (uint32_t)(uintptr_t)d3d9_mem_buf;
}
EMSCRIPTEN_KEEPALIVE uint32_t rn_own_drain_start(void) { d3d9_own_drain_start(); return own_n.gone; }
EMSCRIPTEN_KEEPALIVE void rn_own_drain_cancel(void) { d3d9_own_drain_cancel(); }
EMSCRIPTEN_KEEPALIVE uint32_t rn_own_gone(void) { return own_n.gone; }
#endif
