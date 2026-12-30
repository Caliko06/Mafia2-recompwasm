// The GPU mailbox contract between host/d3d9.c (game thread) and its renderers: web/gpu.js (WebGPU, page thread)
// and the CPU backend in gpu.c (native shots). Derived from Max Payne 2's (payne2-RE host/gpu.h, ABI 5), widened for
// what Mafia II's D3D9 renderer does (tools/gpu/d3d9_census.py): 16 sampler stages, vertex streams with instancing,
// stencil, depth bias, float/depth render targets sampled as textures (NVIDIA PCF), volume and cube textures,
// resident vertex/index buffers, StretchRect blits and occlusion queries.
// A packet is one frame or a part of one; web/gpu.js mirrors every number here (GPU_ABI catches a mismatch).
// ABI 8 (Dawn-wire-like split, measured in tools/gpu/bench.c): d3d9.c interns pipeline state and texture bindings into
// dense ids (GPU_PIPE / GPU_BINDS, sent once), so a draw is a ~30-word GPU_DRAW record the renderer executes with array
// lookups; shader constants travel as separate VS / PS / misc blocks, re-sent only when they changed.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define GPU_ABI 10u
#define GPU_MAXID 131072    // ids: d3d9 object index + 1 (targets, textures, buffers, shaders share the space)
// Packet slots, each with its own arena set. A slot is written again only after the page finished the packet that was
// published there, so while the game builds a packet at most GPU_SLOTS-1 may be published but unread (d3d9.c submit /
// read_now wait on both sides of a submit). Three slots keep the two-deep pipeline the renderer was designed around: one
// packet the page runs, two the game may have published ahead, while the arena under construction is a third.
#define GPU_SLOTS 3
#define GPU_STAGES 16       // ps_3_0 samplers s0..s15
#define GPU_STREAMS 16      // D3D9 vertex streams
#define GPU_QUEUED 2        // Presents the game may run ahead of the screen

// Texel formats of GPU_TARGET / GPU_TEXTURE / GPU_CUBE / GPU_VOLUME (WebGPU names; data words in that layout).
enum {
    GF_BGRA8 = 0,       // bgra8unorm: A8R8G8B8 / X8R8G8B8 and every format host/d3d9.c converts on the CPU
    GF_BC1, GF_BC2, GF_BC3,                     // DXT1, DXT2/3, DXT4/5 blocks as stored
    GF_RGBA16F, GF_RG16F, GF_R16F,              // A16B16G16R16F, G16R16F, R16F
    GF_RGBA32F, GF_RG32F, GF_R32F,              // A32B32G32R32F, G32R32F, R32F
    GF_RGB10A2,         // A2B10G10R10 layout (D3D A2R10G10B10 is swizzled by d3d9.c)
    GF_RG16,            // G16R16 unorm
    GF_DEPTH,           // depth24plus-stencil8: D24S8/D24X8/D16/D32/INTZ/DF24 (sampled: depth aspect)
    GF_NONE,            // D3DFMT_NULL render target: no color attachment
    GF_RGBA8S,          // rgba8snorm: V8U8 (D3D9 samples signed b/127, undefined channels 1)
    GF_N
};

// Command: [op | nwords << 8], followed by nwords uint32 words.
enum {
    GPU_TARGET = 1,     // id, width, height, GF_*: a render target or depth/stencil surface (texture ids are reused when
                        // a texture level is a target: the texture's own id, level)
    GPU_CLEAR = 2,      // color_id, depth_id, D3DCLEAR flags, ARGB, z (float bits), stencil, x0, y0, x1, y1, color level
    GPU_PRESENT = 3,    // color_id, width, height
    GPU_DRAW = 4,       // X_* words: one draw with interned pipeline and bindings
    GPU_SHADER = 5,     // id, 0 vs / 1 ps, n_tokens, wgsl_bytes, 16 inputs, texMask | cubeMask << 16,
                        // cmpMask | volMask << 16, tokens[n], wgsl text (zero padded). Input k: 0 = v<k> not read, else
                        // 1 << 31 | usage << 8 | usage index.
    GPU_DECL = 6,       // id, element count n, n D3DVERTEXELEMENT9 (2 words each)
    GPU_TEXTURE = 7,    // id, width, height, levels, GF_*, flags (1 = also a render target)
    GPU_TEXDATA = 8,    // id, level, layer (cube face / volume slice z0), x, y, width, height, depth, bytes per row,
                        // blob_off: a box of a level in that texture's GF layout (x, y multiples of 4 for BC formats)
    GPU_FREE = 9,       // id: release a target, texture or buffer the game freed
    GPU_GAMMA = 10,     // blob_off of 3 x 256 u16 (D3DGAMMARAMP)
    GPU_READ = 11,      // id, level, layer, w, h, bytes per row, ptr_lo, ptr_hi: copy a target/texture level as stored
    GPU_CUBE = 12,      // id, edge, levels, GF_*, flags
    GPU_VOLUME = 13,    // id, width, height, depth, levels, GF_*
    GPU_BUF = 14,       // id, kind (0 vb, 1 ib u16, 2 ib u32), size_bytes: a resident buffer (contents undefined)
    GPU_BUFDATA = 15,   // id, byte offset, byte count, blob_off, D3DLOCK flags: the bytes of an Unlock. DISCARD (0x2000):
                        // earlier draws keep the old contents. NOOVERWRITE (0x1000): the game promises no draw already
                        // recorded reads the range.
    GPU_BLIT = 16,      // src id, src level, sx0, sy0, sx1, sy1, dst id, dst level, dx0, dy0, dx1, dy1, D3DTEXF filter:
                        // StretchRect (color: scaled draw; depth: same-size copy)
    GPU_QUERY = 17,     // query id, op, result ptr_lo, ptr_hi. op 0 begin / 1 end: an occlusion query over the draws
                        // between them; at end the page writes the passed-sample count (u32) and bumps box.queries.
                        // op 2: an event; the page bumps box.queries once everything before it has run.
    GPU_PIPE = 18,      // id, color GF_* of the target, depth GF_* (GPU_NODS: none), f32 stage mask, D_N words: a render
                        // pipeline. Meaningful words: D_TOPO D_VS D_PS D_DECL, D_ZEN..D_SBIAS but D_SREF/D_BFACTOR,
                        // D_SRGBW, D_IFMT (strips: the index format), stream S_STRIDE / S_STEP; the rest is zero.
    GPU_BINDS = 19,     // id, tex mask, cube mask, vol mask, cmp mask, f32 mask, GPU_STAGES x D_TEXN stage words: the
                        // textures and samplers of the stages in tex mask (a bind group)
    GPU_UNPIPE = 20,    // id: a pipeline id d3d9.c dropped (an object it named was freed); the id may come back
    GPU_UNBINDS = 21,   // id: same for a bind group id
    GPU_RESTORE = 22,   // device_gen: first command of the packet that rebuilds every live object on the page's new device
                        // (d3d9.c device_restore); the page drains the packets before it
    GPU_OWN_STORE = 23, // id, size, blob_off: store a quiet VB/IB in the worker's OPFS cold backing store before dropping CPU copy
    GPU_OWN_RESTORE = 24, // id, level, layer, kind (0 tex level, 1 buf): restore a dropped resource from OPFS on GPU_RESTORE.
                        // kind 2: drop the store. 3: mark, 0, u32 address: take the store's index as of that mark, answer 1 or 2 there.
                        // 4: mark: keep the index as of now for a commit of the epoch log (web/epoch_worker.js)
};
#define GPU_NODS 0xffffffffu

// GPU_DRAW words (ABI 8). Dynamic state rides in every record; the renderer compares it with what it last set.
enum {
    X_PIPE = 0, X_BINDS,    // GPU_PIPE / GPU_BINDS ids (binds 0: the pixel shader samples nothing)
    X_UV, X_UP, X_UM,       // byte offsets in the uni arena: VS constants, PS constants, GpuMisc
    X_RT, X_RTL, X_DS,      // color target id, its level | face << 8, depth/stencil id (0 none)
    X_SRGB,                 // SRGBWRITEENABLE on a target that has an sRGB view
    X_VP,                   // x, y, w, h, zmin, zmax (floats for z)
    X_SC = X_VP + 6,        // scissor x0, y0, x1, y1
    X_SREF = X_SC + 4, X_BF,// stencil reference, blend factor (ARGB)
    X_COUNT, X_FIRST, X_BASEV, X_NINST,
    X_IB, X_IFMT, X_IOFF,   // index buffer id (0 = idx arena), 0 none / 1 u16 / 2 u32, byte offset of index 0
    X_SMASK,                // streams the declaration reads; then popcount(mask) x (buffer id (0 = vtx arena), offset)
    X_STREAM,
};

// GPU_DRAW words.
enum {
    D_TOPO = 0,         // D3DPRIMITIVETYPE (fans arrive as lists)
    D_COUNT,            // vertices (non-indexed) or indices to draw
    D_FIRST,            // first vertex (non-indexed) or first index
    D_BASEV,            // base vertex (signed) added to every index
    D_NINST,            // instances (1 unless stream 0 has D3DSTREAMSOURCE_INDEXEDDATA)
    D_VS, D_PS, D_DECL, // shader ids (GPU_SHADER) and declaration id (GPU_DECL)
    D_RT, D_RTL, D_DS,  // color target id (0 none), its level/face (texture targets), depth/stencil id (0 none)
    D_VP,               // x, y, w, h, zmin, zmax (floats for z)
    D_SC = D_VP + 6,    // scissor x0, y0, x1, y1 (the target when the test is off)
    D_ZEN = D_SC + 4, D_ZWRITE, D_ZFUNC, D_CULL,
    D_BLEND, D_SRCB, D_DSTB, D_BOP, D_SEPA, D_SRCBA, D_DSTBA, D_BOPA, D_BFACTOR, D_CWRITE,
    D_STEN, D_SFAIL, D_SZFAIL, D_SPASS, D_SFUNC, D_SREF, D_SMASK, D_SWMASK,
    D_TWOSIDED, D_CSFAIL, D_CSZFAIL, D_CSPASS, D_CSFUNC,
    D_RSVD, D_SBIAS,    // zero; SLOPESCALEDEPTHBIAS (float bits). DEPTHBIAS is per draw: GpuMisc.hp[2]
    D_SRGBW,            // SRGBWRITEENABLE
    D_UOFF,             // uniform block offset in the uni arena
    D_IB, D_IFMT, D_IOFF,   // index buffer id (0 = idx arena), 0 none / 1 u16 / 2 u32, byte offset of index 0
    D_STREAM,           // GPU_STREAMS x D_STRN
    D_TEX = D_STREAM + GPU_STREAMS * 4,
    D_N = D_TEX + GPU_STAGES * 12,
};
enum { S_BUF = 0, S_OFF, S_STRIDE, S_STEP };            // stream: buffer id (0 = vtx arena), byte offset, stride, 1 = per instance
enum { T_ID = 0, T_AU, T_AV, T_AW, T_MAG, T_MIN, T_MIP, T_ANISO, T_LODBIAS, T_MAXLEVEL, T_BORDER, T_SRGB, D_TEXN };
_Static_assert(D_TEX + GPU_STAGES * D_TEXN == D_N, "stage block");

// Uniforms: three blocks per draw in the uni arena, each 256-byte aligned (dynamic offsets), bound as windows of
// GPU_VC_BYTES / GPU_PC_BYTES / sizeof(GpuMisc). A VS or PS block holds only the registers its shader reads (rounded up
// to 16), so a window may run into the next blocks: those registers are never read. The arena's buffer keeps
// GPU_VC_BYTES of slack past the last block.
#define GPU_NVC 256
#define GPU_NPC 224
#define GPU_VC_BYTES (GPU_NVC * 16)     // vs c0..c255
#define GPU_PC_BYTES (GPU_NPC * 16)     // ps c0..c223
typedef struct {
    float hp[4];            // x = 1/vp_w, y = 1/vp_h: D3D9 pixel centers (+0.5 px); z = DEPTHBIAS / (MaxZ - MinZ)
    float fogc[4];          // FOGCOLOR rgb (SM1 only)
    uint32_t af[4];         // x = alpha func (0 off), y = fog on (SM1), z = 0, w = clip plane mask
    float ar[4];            // x = alpha ref
    float cp[6][4];         // clip planes 0..5
    float pad[6][4];        // 256 B
} GpuMisc;
_Static_assert(sizeof(GpuMisc) == 256, "misc block");

typedef struct {
    uint32_t cmd, ncmd;
    uint32_t vtx, nvtx;
    uint32_t idx, nidx;
    uint32_t uni, nuni;
    uint32_t blob, nblob;
} GpuPacket;
_Static_assert(sizeof(GpuPacket) == 40, "packet");

// The mailbox. One 128-byte line per writer (Apple silicon's line size), so publishing and consuming do not bounce one
// line between cores. w_wait counts game threads parked on a page word and r_wait is set while the page is parked on
// seq: a side calls notify only then. web/gpu.js B_* mirrors these offsets in u32 words.
typedef struct {
    // written by the game's threads
    _Alignas(128) uint32_t abi;
    uint32_t seq, presents, w_wait;
    // written by the page
    _Alignas(128) uint32_t done;
    uint32_t shown, reads, queries, r_wait, device_gen, own_ready, period_us;   // period_us: the refresh period it measured, 0 = unknown; device_gen: +1 on lost device; own_ready: 1=OPFS ready, 2=unavail
    _Alignas(128) GpuPacket slot[GPU_SLOTS];
} GpuBox;
_Static_assert(offsetof(GpuBox, abi) == 0 && offsetof(GpuBox, seq) == 4 && offsetof(GpuBox, presents) == 8 &&
               offsetof(GpuBox, w_wait) == 12 && offsetof(GpuBox, done) == 128 && offsetof(GpuBox, shown) == 132 &&
               offsetof(GpuBox, reads) == 136 && offsetof(GpuBox, queries) == 140 && offsetof(GpuBox, r_wait) == 144 && offsetof(GpuBox, device_gen) == 148 &&
               offsetof(GpuBox, own_ready) == 152 &&
               offsetof(GpuBox, slot) == 256 && sizeof(GpuBox) == 384, "mailbox");

void gpu_cmd(int op, int n, const uint32_t *w);
uint32_t *gpu_draw(uint32_t nwords);   // a GPU_DRAW record of nwords X_* words
uint8_t *gpu_vtx(uint32_t n, uint32_t *off);
uint32_t *gpu_idx(uint32_t n, uint32_t *off);
void *gpu_uni(uint32_t bytes, uint32_t *off);
const uint8_t *gpu_uni_at(uint32_t off, uint32_t bytes);
void *gpu_uni16(uint32_t bytes, uint32_t *off);   // a 256-aligned block in the uni arena (contents undefined)
uint32_t gpu_serial(void);             // packets submitted so far: uni offsets are valid within one packet
// Interning: a key of words -> a dense id (1..), stable until gpu_tab_kill drops the entries naming an object.
typedef struct GpuTab GpuTab;
GpuTab *gpu_tab_new(void);
uint32_t gpu_tab_get(GpuTab *t, const uint32_t *key, uint32_t n, const uint32_t *refs, uint32_t nrefs, int *fresh);
// Entries whose refs include obj are dropped; each dropped id goes to drop(id).
void gpu_tab_kill(GpuTab *t, uint32_t obj, void (*drop)(uint32_t id));
// Once per frame: looks at the next `look` entries and drops those no draw touched (gpu_tab_touch) for more than `idle` frames.
void gpu_tab_touch(GpuTab *t, uint32_t id);
void gpu_tab_sweep(GpuTab *t, uint32_t idle, uint32_t look, void (*drop)(uint32_t id));
uint32_t gpu_tab_live(const GpuTab *t);
void gpu_tab_free(GpuTab *t);
uint8_t *gpu_blob(uint32_t n, uint32_t *off);
int gpu_full(void);
int gpu_packet_empty(void);              // the packet being built has no command yet
uint32_t gpu_device_gen(void);          // box.device_gen
int gpu_own_ready(void);                // box.own_ready: 0=init, 1=OPFS ready, 2=unavailable
void gpu_submit(int present);
int gpu_queued(void);
uint32_t gpu_display_us(void);   // the screen's refresh period, 0 while the page has not measured it
int gpu_screen_free(void);
double gpu_wait_slot(void);
double gpu_wait(void);
void gpu_read_q(uint32_t id, uint32_t level, uint32_t layer, uint32_t w, uint32_t h, uint32_t pitch, void *dst);
void gpu_read(uint32_t id, uint32_t level, uint32_t layer, uint32_t w, uint32_t h, uint32_t pitch, void *dst);
void gpu_wait_read(void);
uint32_t gpu_queries_done(void);       // box.queries: occlusion results the page has written
// Block until box.queries reaches `want` or `us` microseconds pass (the page bumps and notifies it); returns the value.
uint32_t gpu_wait_queries(uint32_t want, uint32_t us);
void gpu_set_shot(const char *path);
void gpu_set_dump(const char *path);   // native: append every submitted packet to this file (tools/gpu replay)
void gpu_set_oracle(int on);           // native: 0 = dump only, skip the CPU rasterizer (tools/gpu/bench.c)
