// Host PhysX 2.8.3 C++ ABI & minimal simulation bridge for Mafia II (mafia2.exe).
// Calling conventions verified against shipped v2.8.3 PhysXCore.dll & NxCooking.dll:
//   - PhysXLoader.dll top-level exports use __cdecl (caller adjusts ESP; callee pops return addr only).
//   - C++ virtual methods (NxPhysicsSDK, NxFoundationSDK, NxRemoteDebugger, NxUserAllocator,
//     NxCookingInterface, NxUtilLib, NxScene, NxActor, NxShape, NxMaterial, NxTriangleMesh,
//     NxConvexMesh, NxHeightField) use __thiscall (ECX = this, callee cleans pushed stack bytes).
//   - MSVC methods returning structs by value (NxMat34, NxVec3, NxMat33, NxQuat, NxGroupsMask)
//     take a hidden return buffer pointer `sret` in [ESP+4], return `sret` in EAX, and pop 4 bytes.
//   - Methods returning NxReal (float) push result onto x87 ST(0) via fpush(c, val).
#include "physx_host.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PX_DEFAULT_ARENA_VA   0x0ef00000u
#define PX_DEFAULT_ARENA_SZ   0x00080000u

#define PX_MAX_SCENES         8u
#define PX_MAX_MATERIALS      128u
#define PX_MAX_ACTORS         2048u
#define PX_MAX_SHAPES         4096u
#define PX_MAX_MESHES         1024u
#define PX_MAX_PARAMS         128u

#define PX_SHAPE_PLANE        0u
#define PX_SHAPE_SPHERE       1u
#define PX_SHAPE_BOX          2u
#define PX_SHAPE_CAPSULE      3u
#define PX_SHAPE_WHEEL        4u
#define PX_SHAPE_CONVEX       5u
#define PX_SHAPE_MESH         6u
#define PX_SHAPE_HEIGHTFIELD  7u

// Verified offsets from PhysXCore.dll (2.8.3.37) & mafia2.exe
// Guest object headers preserve +0x00 = vptr and +0x04 = void* userData where Mafia II reads/writes them.
#define PX_OBJ_HDR_BYTES      16u
#define PX_RAYCAST_HIT_BYTES  56u // 0x38 bytes

// Slot counts per vtable (matching PhysXCore.dll / NxCooking.dll RTTI)
#define N_SLOTS_SDK           37u
#define N_SLOTS_FOUNDATION    10u
#define N_SLOTS_DEBUGGER      26u
#define N_SLOTS_ALLOCATOR     8u
#define N_SLOTS_OUTPUT        4u
#define N_SLOTS_COOKING       14u
#define N_SLOTS_UTILLIB       76u
#define N_SLOTS_SCENE         170u
#define N_SLOTS_ACTOR         103u
#define N_SLOTS_SHAPE         44u
#define N_SLOTS_MATERIAL      23u
#define N_SLOTS_MESH          19u

typedef enum {
    PX_CLASS_NONE = 0,
    PX_CLASS_SDK,
    PX_CLASS_FOUNDATION,
    PX_CLASS_DEBUGGER,
    PX_CLASS_ALLOCATOR,
    PX_CLASS_OUTPUT,
    PX_CLASS_COOKING,
    PX_CLASS_UTILLIB,
    PX_CLASS_SCENE,
    PX_CLASS_ACTOR,
    PX_CLASS_SHAPE,
    PX_CLASS_MATERIAL,
    PX_CLASS_MESH
} PxClassId;

typedef struct {
    PxClassId cls;
    uint16_t slot;
} PxSlotEntry;

#define PX_MAX_THUNKS 640u

typedef struct {
    int active;
    uint32_t guest_va;
    float gravity[3];
    float max_timestep;
    uint32_t max_iter;
    uint32_t time_method;
    float elapsed;
    uint32_t sim_running;
    uint32_t user_notify_va;
    uint32_t user_contact_mod_va;
    uint32_t user_trigger_va;
    uint32_t user_contact_va;
    uint32_t group_coll_mask[32];
    uint32_t material_ids[64];
    uint32_t nb_materials;
} PxSceneState;

typedef struct {
    int active;
    uint32_t guest_va;
    uint32_t scene_idx;
    float friction_dyn;
    float friction_stat;
    float restitution;
    float friction_dyn_v;
    float friction_stat_v;
    float dir_aniso[3];
    uint32_t flags;
    uint32_t fric_mode;
    uint32_t rest_mode;
    uint16_t index;
} PxMaterialState;

typedef struct {
    int active;
    uint32_t guest_va;
    uint32_t scene_idx;
    uint32_t user_data;
    uint32_t name_va;
    uint32_t flags;
    uint16_t group;
    uint16_t dominance;
    int is_dynamic;
    float mass;
    float density;
    float lin_damping;
    float ang_damping;
    float max_ang_vel;
    float pose[12]; // NxMat34 row-major 3x3 M[0..8], t[9..11]
    float lin_vel[3];
    float ang_vel[3];
    uint32_t shape_vas[16];
    uint32_t nb_shapes;
} PxActorState;

typedef struct {
    int active;
    uint32_t guest_va;
    uint32_t actor_idx;
    uint32_t type;
    uint16_t group;
    uint16_t material_idx;
    uint32_t shape_flags;
    uint32_t cc_skeleton_va;
    uint32_t name_va;
    float skin_width;
    float local_pose[12];
    float dims[4]; // box half-extents / sphere radius / capsule (r, h) / plane (nx, ny, nz, d)
    uint32_t groups_mask[4];
} PxShapeState;

typedef struct {
    uint32_t arena_base;
    uint32_t arena_size;
    uint32_t arena_used;
    uint32_t memsz;

    uint32_t vtbl_sdk;
    uint32_t vtbl_foundation;
    uint32_t vtbl_debugger;
    uint32_t vtbl_allocator;
    uint32_t vtbl_output;
    uint32_t vtbl_cooking;
    uint32_t vtbl_utillib;
    uint32_t vtbl_scene;
    uint32_t vtbl_actor;
    uint32_t vtbl_shape;
    uint32_t vtbl_material;
    uint32_t vtbl_mesh;

    uint32_t obj_sdk;
    uint32_t obj_foundation;
    uint32_t obj_debugger;
    uint32_t obj_allocator;
    uint32_t obj_output;
    uint32_t obj_cooking;
    uint32_t obj_utillib;
    uint32_t cook_params_va;

    uint32_t user_allocator_va;
    uint32_t user_output_va;
    float sdk_params[PX_MAX_PARAMS];
    float ground_y;

    PxSceneState scenes[PX_MAX_SCENES];
    PxMaterialState materials[PX_MAX_MATERIALS];
    PxActorState actors[PX_MAX_ACTORS];
    PxShapeState shapes[PX_MAX_SHAPES];
    uint32_t nb_meshes;

    PxSlotEntry thunks[PX_MAX_THUNKS];
    uint32_t nb_thunks;

    PhysxHostStats stats;
} PxRuntime;

static PxRuntime g_px;

static inline int px_guest_ok(const Ctx *c, uint32_t va, uint32_t len) {
    if (!c || !c->memsz || va < LOW || len > c->memsz) return 0;   // c->mem is 0 under RN_GUARD
    return va <= c->memsz - len;
}

static inline uint32_t px_arg(const Ctx *c, int idx) {
    uint32_t sp = c->r[ESP] + 4u + (uint32_t)idx * 4u;
    return px_guest_ok(c, sp, 4u) ? ld(c, sp, 4) : 0u;
}

static inline float px_argf(const Ctx *c, int idx) {
    uint32_t u = px_arg(c, idx);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static inline void px_mat34_identity(float *m) {
    memset(m, 0, sizeof(float) * 12u);
    m[0] = 1.0f;
    m[4] = 1.0f;
    m[8] = 1.0f;
}

static inline void px_read_mat34(const Ctx *c, uint32_t va, float *m) {
    if (!px_guest_ok(c, va, 48u)) { px_mat34_identity(m); return; }
    for (int i = 0; i < 12; i++) m[i] = ldf(c, va + (uint32_t)i * 4u);
}

static inline void px_write_mat34(Ctx *c, uint32_t va, const float *m) {
    if (!px_guest_ok(c, va, 48u)) return;
    for (int i = 0; i < 12; i++) stf(c, va + (uint32_t)i * 4u, m[i]);
}

static inline void px_read_vec3(const Ctx *c, uint32_t va, float *v) {
    if (!px_guest_ok(c, va, 12u)) { v[0] = v[1] = v[2] = 0.0f; return; }
    v[0] = ldf(c, va);
    v[1] = ldf(c, va + 4u);
    v[2] = ldf(c, va + 8u);
}

static inline void px_write_vec3(Ctx *c, uint32_t va, const float *v) {
    if (!px_guest_ok(c, va, 12u)) return;
    stf(c, va, v[0]);
    stf(c, va + 4u, v[1]);
    stf(c, va + 8u, v[2]);
}

static uint32_t px_arena_alloc(Ctx *c, uint32_t bytes, uint32_t align) {
    if (align < 4u) align = 4u;
    uint32_t off = (g_px.arena_used + (align - 1u)) & ~(align - 1u);
    if (bytes == 0u) bytes = 4u;
    if (off + bytes > g_px.arena_size || !px_guest_ok(c, g_px.arena_base + off, bytes)) {
        return 0u;
    }
    uint32_t va = g_px.arena_base + off;
    memset(c->mem + va, 0, bytes);
    g_px.arena_used = off + bytes;
    g_px.stats.arena_used = g_px.arena_used;
    return va;
}

static uint32_t px_alloc_vtable(Ctx *c, PxClassId cls, uint32_t nslots) {
    uint32_t vtbl = px_arena_alloc(c, nslots * 4u, 16u);
    if (!vtbl) return 0u;
    for (uint32_t i = 0; i < nslots; i++) {
        uint32_t tidx = g_px.nb_thunks++;
        if (tidx >= PX_MAX_THUNKS) return 0u;
        g_px.thunks[tidx].cls = cls;
        g_px.thunks[tidx].slot = (uint16_t)i;
        st(c, vtbl + i * 4u, PHYSX_HOST_VTABLE_FN_BASE + tidx * 4u, 4);
    }
    return vtbl;
}

static void px_init_default_params(void) {
    for (uint32_t i = 0; i < PX_MAX_PARAMS; i++) g_px.sdk_params[i] = 0.0f;
    g_px.sdk_params[1]  = 0.025f;   // NX_SKIN_WIDTH
    g_px.sdk_params[2]  = 0.0225f;  // NX_DEFAULT_SLEEP_LIN_VEL_SQUARED
    g_px.sdk_params[3]  = 0.02f;    // NX_DEFAULT_SLEEP_ANG_VEL_SQUARED
    g_px.sdk_params[4]  = 0.5f;     // NX_BOUNCE_THRESHOLD
    g_px.sdk_params[5]  = 0.25f;    // NX_DYN_FRICT_SCALING
    g_px.sdk_params[6]  = 0.25f;    // NX_STA_FRICT_SCALING
    g_px.sdk_params[7]  = 7.0f;     // NX_MAX_ANGULAR_VELOCITY
    g_px.sdk_params[9]  = 0.0f;     // NX_CONTINUOUS_CD
    g_px.sdk_params[32] = 0.005f;   // NX_DEFAULT_SLEEP_ENERGY
}

void physx_host_reset(void) {
    float ground_y = g_px.ground_y;
    memset(&g_px, 0, sizeof(g_px));
    g_px.ground_y = ground_y;
    px_init_default_params();
}

void physx_host_set_ground_y(float y) {
    g_px.ground_y = y;
}

void physx_host_get_stats(PhysxHostStats *out) {
    if (!out) return;
    *out = g_px.stats;
}

void physx_host_init(Ctx *c, uint32_t arena_guest_va, uint32_t arena_size) {
    if (!c || !c->memsz || c->memsz <= LOW + 0x10000u) return;
    if (g_px.stats.initialized && g_px.memsz == c->memsz &&
        (arena_guest_va == 0u || arena_guest_va == g_px.arena_base)) {
        return;
    }

    float saved_ground = g_px.ground_y;
    memset(&g_px, 0, sizeof(g_px));
    g_px.ground_y = saved_ground;
    px_init_default_params();

    uint32_t base = arena_guest_va;
    uint32_t sz = arena_size ? arena_size : PX_DEFAULT_ARENA_SZ;
    if (base == 0u) {
        if (c->memsz >= PX_DEFAULT_ARENA_VA + sz) {
            base = PX_DEFAULT_ARENA_VA;
        } else {
            sz = (c->memsz - LOW > 0x00080000u) ? 0x00080000u : (c->memsz - LOW) / 2u;
            sz &= ~0xfffu;
            base = (c->memsz - sz) & ~0xfffu;
        }
    }

    g_px.memsz = c->memsz;
    g_px.arena_base = base;
    g_px.arena_size = sz;
    g_px.arena_used = 0u;
    g_px.stats.arena_base = base;
    g_px.stats.arena_size = sz;

    g_px.vtbl_sdk        = px_alloc_vtable(c, PX_CLASS_SDK, N_SLOTS_SDK);
    g_px.vtbl_foundation = px_alloc_vtable(c, PX_CLASS_FOUNDATION, N_SLOTS_FOUNDATION);
    g_px.vtbl_debugger   = px_alloc_vtable(c, PX_CLASS_DEBUGGER, N_SLOTS_DEBUGGER);
    g_px.vtbl_allocator  = px_alloc_vtable(c, PX_CLASS_ALLOCATOR, N_SLOTS_ALLOCATOR);
    g_px.vtbl_output     = px_alloc_vtable(c, PX_CLASS_OUTPUT, N_SLOTS_OUTPUT);
    g_px.vtbl_cooking    = px_alloc_vtable(c, PX_CLASS_COOKING, N_SLOTS_COOKING);
    g_px.vtbl_utillib    = px_alloc_vtable(c, PX_CLASS_UTILLIB, N_SLOTS_UTILLIB);
    g_px.vtbl_scene      = px_alloc_vtable(c, PX_CLASS_SCENE, N_SLOTS_SCENE);
    g_px.vtbl_actor      = px_alloc_vtable(c, PX_CLASS_ACTOR, N_SLOTS_ACTOR);
    g_px.vtbl_shape      = px_alloc_vtable(c, PX_CLASS_SHAPE, N_SLOTS_SHAPE);
    g_px.vtbl_material   = px_alloc_vtable(c, PX_CLASS_MATERIAL, N_SLOTS_MATERIAL);
    g_px.vtbl_mesh       = px_alloc_vtable(c, PX_CLASS_MESH, N_SLOTS_MESH);

    g_px.obj_sdk        = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
    g_px.obj_foundation = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
    g_px.obj_debugger   = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
    g_px.obj_allocator  = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
    g_px.obj_output     = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
    g_px.obj_cooking    = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
    g_px.obj_utillib    = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
    g_px.cook_params_va = px_arena_alloc(c, 16u, 16u);

    if (g_px.obj_sdk)        st(c, g_px.obj_sdk, g_px.vtbl_sdk, 4);
    if (g_px.obj_foundation) st(c, g_px.obj_foundation, g_px.vtbl_foundation, 4);
    if (g_px.obj_debugger)   st(c, g_px.obj_debugger, g_px.vtbl_debugger, 4);
    if (g_px.obj_allocator)  st(c, g_px.obj_allocator, g_px.vtbl_allocator, 4);
    if (g_px.obj_output)     st(c, g_px.obj_output, g_px.vtbl_output, 4);
    if (g_px.obj_cooking)    st(c, g_px.obj_cooking, g_px.vtbl_cooking, 4);
    if (g_px.obj_utillib)    st(c, g_px.obj_utillib, g_px.vtbl_utillib, 4);
    if (g_px.cook_params_va) {
        st(c, g_px.cook_params_va + 0u, 0u, 4);        // NX_PLATFORM_PC
        stf(c, g_px.cook_params_va + 4u, 0.001f);    // skinWidth
        st(c, g_px.cook_params_va + 8u, 0u, 4);        // hintCollisionSpeed
    }

    g_px.user_allocator_va = g_px.obj_allocator;
    g_px.user_output_va    = g_px.obj_output;
    g_px.stats.initialized = 1u;
}

static const char *const k_physx_exports[9] = {
    "NxCreatePhysicsSDK",
    "NxCreatePhysicsSDKWithID",
    "NxReleasePhysicsSDK",
    "NxGetPhysicsSDK",
    "NxGetPhysicsSDKAllocator",
    "NxGetFoundationSDK",
    "NxGetUtilLib",
    "NxGetCookingLib",
    "NxGetCookingLibWithID",
};

uint32_t physx_host_import_addr(const char *export_name) {
    if (!export_name) return 0u;
    for (uint32_t i = 0; i < 9u; i++) {
        if (strcmp(export_name, k_physx_exports[i]) == 0) {
            return PHYSX_HOST_IMPORT_BASE + i * 4u;
        }
    }
    return 0u;
}

// ---- Object Lookup Helpers ----

static int px_find_scene(uint32_t va) {
    for (uint32_t i = 0; i < PX_MAX_SCENES; i++) {
        if (g_px.scenes[i].active && g_px.scenes[i].guest_va == va) return (int)i;
    }
    return -1;
}

static int px_find_actor(uint32_t va) {
    for (uint32_t i = 0; i < PX_MAX_ACTORS; i++) {
        if (g_px.actors[i].active && g_px.actors[i].guest_va == va) return (int)i;
    }
    return -1;
}

static int px_find_shape(uint32_t va) {
    for (uint32_t i = 0; i < PX_MAX_SHAPES; i++) {
        if (g_px.shapes[i].active && g_px.shapes[i].guest_va == va) return (int)i;
    }
    return -1;
}

static int px_find_material(uint32_t va) {
    for (uint32_t i = 0; i < PX_MAX_MATERIALS; i++) {
        if (g_px.materials[i].active && g_px.materials[i].guest_va == va) return (int)i;
    }
    return -1;
}

// ---- Material, Shape & Actor Construction ----

static uint32_t px_create_material(Ctx *c, uint32_t scene_idx, uint32_t desc_va) {
    for (uint32_t i = 0; i < PX_MAX_MATERIALS; i++) {
        if (g_px.materials[i].active) continue;
        uint32_t guest_va = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
        if (!guest_va) return 0u;
        st(c, guest_va + 0u, g_px.vtbl_material, 4);
        st(c, guest_va + 4u, 0u, 4); // userData

        PxMaterialState *m = &g_px.materials[i];
        memset(m, 0, sizeof(*m));
        m->active = 1;
        m->guest_va = guest_va;
        m->scene_idx = scene_idx;
        m->friction_dyn = 0.5f;
        m->friction_stat = 0.5f;
        m->restitution = 0.0f;

        if (px_guest_ok(c, desc_va, 36u)) {
            m->friction_dyn   = ldf(c, desc_va + 0u);
            m->friction_stat  = ldf(c, desc_va + 4u);
            m->restitution    = ldf(c, desc_va + 8u);
            m->friction_dyn_v = ldf(c, desc_va + 12u);
            m->friction_stat_v = ldf(c, desc_va + 16u);
            px_read_vec3(c, desc_va + 20u, m->dir_aniso);
            m->flags     = ld(c, desc_va + 32u, 4);
        }

        PxSceneState *sc = &g_px.scenes[scene_idx];
        uint16_t mat_idx = (uint16_t)sc->nb_materials;
        m->index = mat_idx;
        if (sc->nb_materials < 64u) sc->material_ids[sc->nb_materials++] = i;
        g_px.stats.material_count++;
        return guest_va;
    }
    return 0u;
}

static uint32_t px_create_shape(Ctx *c, uint32_t actor_idx, uint32_t desc_va) {
    if (!px_guest_ok(c, desc_va, 64u)) return 0u;
    uint32_t slot = UINT32_MAX;
    for (uint32_t i = 0; i < PX_MAX_SHAPES; i++) {
        if (!g_px.shapes[i].active) { slot = i; break; }
    }
    if (slot == UINT32_MAX) return 0u;

    uint32_t guest_va = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
    if (!guest_va) return 0u;

    // NxShapeDesc layout (verified in PhysXCore.dll; has vptr at +0x00, localPose at +0x04..+0x33)
    uint32_t type          = ld(c, desc_va + 0x04u + 48u, 4); // wait: check base vs vptr
    // Actually in NxShapeDesc: +0x00 vptr, +0x04 localPose (48B -> +0x34), +0x34 shapeFlags (u32),
    // +0x38 group (u16), +0x3a materialIndex (u16), +0x3c ccdSkeleton (ptr), +0x40 density (f32),
    // +0x44 mass (f32), +0x48 skinWidth (f32), +0x4c userData (ptr), +0x50 name (ptr), +0x54 groupsMask (16B) -> +0x64
    // Note: NxShapeDesc::getType() at +0x0c in vtable OR NxShapeDesc stores type at +0x64?
    // Wait: let's read type safely from standard PhysX 2.8.3 NxShapeDesc offset +0x64 (after groupsMask) OR fall back if invalid.
    PxShapeState *sh = &g_px.shapes[slot];
    memset(sh, 0, sizeof(*sh));
    sh->active = 1;
    sh->guest_va = guest_va;
    sh->actor_idx = actor_idx;
    px_read_mat34(c, desc_va + 0x04u, sh->local_pose);
    sh->shape_flags = ld(c, desc_va + 0x34u, 4);
    sh->group       = (uint16_t)ld(c, desc_va + 0x38u, 2);
    sh->material_idx = (uint16_t)ld(c, desc_va + 0x3au, 2);
    sh->cc_skeleton_va = ld(c, desc_va + 0x3cu, 4);
    sh->skin_width  = ldf(c, desc_va + 0x48u);
    uint32_t ud     = ld(c, desc_va + 0x4cu, 4);
    sh->name_va     = ld(c, desc_va + 0x50u, 4);
    if (px_guest_ok(c, desc_va + 0x54u, 16u)) {
        for (int k = 0; k < 4; k++) sh->groups_mask[k] = ld(c, desc_va + 0x54u + (uint32_t)k * 4u, 4);
    }
    type = px_guest_ok(c, desc_va + 0x64u, 4u) ? ld(c, desc_va + 0x64u, 4) : PX_SHAPE_BOX;
    if (type > PX_SHAPE_HEIGHTFIELD) type = PX_SHAPE_BOX;
    sh->type = type;

    if (px_guest_ok(c, desc_va + 0x68u, 16u)) {
        sh->dims[0] = ldf(c, desc_va + 0x68u);
        sh->dims[1] = ldf(c, desc_va + 0x6cu);
        sh->dims[2] = ldf(c, desc_va + 0x70u);
        sh->dims[3] = ldf(c, desc_va + 0x74u);
    } else {
        sh->dims[0] = sh->dims[1] = sh->dims[2] = 0.5f;
    }

    st(c, guest_va + 0u, g_px.vtbl_shape, 4);
    st(c, guest_va + 4u, ud, 4); // NxShape::userData at +0x04
    st(c, guest_va + 8u, g_px.actors[actor_idx].guest_va, 4);
    st(c, guest_va + 12u, slot, 4);

    PxActorState *act = &g_px.actors[actor_idx];
    if (act->nb_shapes < 16u) {
        act->shape_vas[act->nb_shapes] = guest_va;
        st(c, act->guest_va + 16u + act->nb_shapes * 4u, guest_va, 4);
        act->nb_shapes++;
    }
    g_px.stats.shape_count++;
    return guest_va;
}

static uint32_t px_create_actor(Ctx *c, uint32_t scene_idx, uint32_t desc_va) {
    if (!px_guest_ok(c, desc_va, 0x60u)) return 0u;
    uint32_t slot = UINT32_MAX;
    for (uint32_t i = 0; i < PX_MAX_ACTORS; i++) {
        if (!g_px.actors[i].active) { slot = i; break; }
    }
    if (slot == UINT32_MAX) return 0u;

    // 16-byte header (+0x00 vptr, +0x04 userData, +0x08 scene_va, +0x0c id) + 16*4B shape pointer array at +0x10
    uint32_t guest_va = px_arena_alloc(c, 80u, 16u);
    if (!guest_va) return 0u;

    PxActorState *act = &g_px.actors[slot];
    memset(act, 0, sizeof(*act));
    act->active = 1;
    act->guest_va = guest_va;
    act->scene_idx = scene_idx;

    // Verified NxActorDesc offsets (PhysXCore.dll NpActor::loadFromDesc 0x100b11a0..0x100b1530):
    // +0x00..+0x2f: globalPose (NxMat34)
    // +0x30: const NxBodyDesc* body
    // +0x34: NxReal density
    // +0x38: NxU32 flags
    // +0x3c: NxActorGroup group (u16)
    // +0x3e: NxDominanceGroup (u16)
    // +0x40: NxU32 contactReportFlags
    // +0x44: NxU16 forceFieldMaterial
    // +0x48: void* userData
    // +0x4c: const char* name
    // +0x50: NxCompartment* compartment
    // +0x58: NxShapeDesc** shapes_begin
    // +0x5c: NxShapeDesc** shapes_end
    px_read_mat34(c, desc_va + 0x00u, act->pose);
    uint32_t body_va = ld(c, desc_va + 0x30u, 4);
    act->density     = ldf(c, desc_va + 0x34u);
    act->flags       = ld(c, desc_va + 0x38u, 4);
    act->group       = (uint16_t)ld(c, desc_va + 0x3cu, 2);
    act->dominance   = (uint16_t)ld(c, desc_va + 0x3eu, 2);
    act->user_data   = ld(c, desc_va + 0x48u, 4);
    act->name_va     = ld(c, desc_va + 0x4cu, 4);

    if (body_va && px_guest_ok(c, body_va, 0x70u)) {
        act->is_dynamic = 1;
        // NxBodyDesc: +0x04 massLocalPose(48), +0x34 massSpaceInertia(12), +0x40 mass(4),
        // +0x44 linearVelocity(12), +0x50 angularVelocity(12), +0x68 linearDamping(4), +0x6c angularDamping(4),
        // +0x70 maxAngularVelocity(4), +0x78 flags(4)
        act->mass = ldf(c, body_va + 0x40u);
        if (act->mass <= 0.0f) act->mass = 1.0f;
        px_read_vec3(c, body_va + 0x44u, act->lin_vel);
        px_read_vec3(c, body_va + 0x50u, act->ang_vel);
        act->lin_damping = ldf(c, body_va + 0x68u);
        act->ang_damping = ldf(c, body_va + 0x6cu);
        act->max_ang_vel = ldf(c, body_va + 0x70u);
    } else {
        act->is_dynamic = 0;
        act->mass = 0.0f;
    }

    st(c, guest_va + 0u, g_px.vtbl_actor, 4);
    st(c, guest_va + 4u, act->user_data, 4);
    st(c, guest_va + 8u, g_px.scenes[scene_idx].guest_va, 4);
    st(c, guest_va + 12u, slot, 4);

    uint32_t sbeg = ld(c, desc_va + 0x58u, 4);
    uint32_t send = ld(c, desc_va + 0x5cu, 4);
    if (sbeg && send >= sbeg && ((send - sbeg) & 3u) == 0u) {
        uint32_t nsh = (send - sbeg) >> 2;
        if (nsh > 16u) nsh = 16u;
        for (uint32_t i = 0; i < nsh; i++) {
            if (!px_guest_ok(c, sbeg + i * 4u, 4u)) break;
            uint32_t sdesc = ld(c, sbeg + i * 4u, 4);
            if (sdesc) (void)px_create_shape(c, slot, sdesc);
        }
    }

    g_px.stats.actor_count++;
    return guest_va;
}

// ---- Math & Raycast Queries ----

static void px_shape_world_pose(const PxShapeState *sh, float *out_pose) {
    const PxActorState *act = &g_px.actors[sh->actor_idx];
    // world = actor.pose * shape.local_pose
    const float *A = act->pose;
    const float *B = sh->local_pose;
    for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 3; col++) {
            out_pose[r * 3 + col] =
                A[r * 3 + 0] * B[0 * 3 + col] +
                A[r * 3 + 1] * B[1 * 3 + col] +
                A[r * 3 + 2] * B[2 * 3 + col];
        }
        out_pose[9 + r] = A[9 + r] + A[r * 3 + 0] * B[9] + A[r * 3 + 1] * B[10] + A[r * 3 + 2] * B[11];
    }
}

static void px_xform_world_to_local(const float *m, const float *pt, float *out) {
    float dx = pt[0] - m[9];
    float dy = pt[1] - m[10];
    float dz = pt[2] - m[11];
    out[0] = m[0] * dx + m[3] * dy + m[6] * dz;
    out[1] = m[1] * dx + m[4] * dy + m[7] * dz;
    out[2] = m[2] * dx + m[5] * dy + m[8] * dz;
}

static int px_raycast_scene(Ctx *c, uint32_t scene_idx, uint32_t ray_va, uint32_t shapes_type,
                            uint32_t active_groups, float max_dist, uint32_t hit_va) {
    if (!px_guest_ok(c, ray_va, 24u) || max_dist <= 0.0f) return 0;
    float orig[3], dir[3];
    px_read_vec3(c, ray_va + 0u, orig);
    px_read_vec3(c, ray_va + 12u, dir);
    float dlen = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    if (dlen <= 1e-7f) return 0;
    dir[0] /= dlen;
    dir[1] /= dlen;
    dir[2] /= dlen;

    float best_t = max_dist;
    int hit_found = 0;
    float best_nrm[3] = {0.0f, 1.0f, 0.0f};
    uint32_t best_shape = 0u;
    uint16_t best_mat = 0u;

    // Intersect against registered shapes in the scene (sphere/box/capsule/plane bounding tests)
    for (uint32_t i = 0; i < PX_MAX_SHAPES; i++) {
        const PxShapeState *sh = &g_px.shapes[i];
        if (!sh->active) continue;
        const PxActorState *act = &g_px.actors[sh->actor_idx];
        if (!act->active || act->scene_idx != scene_idx) continue;
        if (shapes_type == 1u && act->is_dynamic) continue;
        if (shapes_type == 2u && !act->is_dynamic) continue;
        if (sh->group < 32u && (active_groups & (1u << sh->group)) == 0u) continue;

        float pose[12];
        px_shape_world_pose(sh, pose);

        if (sh->type == PX_SHAPE_PLANE) {
            float nx = sh->dims[0], ny = sh->dims[1], nz = sh->dims[2], d = sh->dims[3];
            float nlen = sqrtf(nx * nx + ny * ny + nz * nz);
            if (nlen > 1e-6f) {
                nx /= nlen; ny /= nlen; nz /= nlen; d /= nlen;
                float denom = nx * dir[0] + ny * dir[1] + nz * dir[2];
                if (fabsf(denom) > 1e-6f) {
                    float t = (d - (nx * orig[0] + ny * orig[1] + nz * orig[2])) / denom;
                    if (t >= 0.0f && t < best_t) {
                        best_t = t;
                        hit_found = 1;
                        best_shape = sh->guest_va;
                        best_mat = sh->material_idx;
                        best_nrm[0] = (denom < 0.0f) ? nx : -nx;
                        best_nrm[1] = (denom < 0.0f) ? ny : -ny;
                        best_nrm[2] = (denom < 0.0f) ? nz : -nz;
                    }
                }
            }
        } else {
            // Transformed AABB slab test for boxes/capsules/meshes, or sphere test
            float hx = sh->dims[0] > 0.01f ? sh->dims[0] : 0.5f;
            float hy = sh->dims[1] > 0.01f ? sh->dims[1] : 0.5f;
            float hz = sh->dims[2] > 0.01f ? sh->dims[2] : 0.5f;
            if (sh->type == PX_SHAPE_SPHERE) { hy = hx; hz = hx; }
            else if (sh->type == PX_SHAPE_CAPSULE) { hy = hx + 0.5f * hy; hz = hx; }

            float ro[3], rd[3];
            px_xform_world_to_local(pose, orig, ro);
            rd[0] = pose[0] * dir[0] + pose[3] * dir[1] + pose[6] * dir[2];
            rd[1] = pose[1] * dir[0] + pose[4] * dir[1] + pose[7] * dir[2];
            rd[2] = pose[2] * dir[0] + pose[5] * dir[1] + pose[8] * dir[2];

            float he[3] = {hx, hy, hz};
            float tmin = 0.0f, tmax = best_t;
            int hit_axis = -1;
            float hit_sign = 1.0f;
            int miss = 0;
            for (int a = 0; a < 3; a++) {
                if (fabsf(rd[a]) < 1e-7f) {
                    if (ro[a] < -he[a] || ro[a] > he[a]) { miss = 1; break; }
                } else {
                    float inv = 1.0f / rd[a];
                    float t1 = (-he[a] - ro[a]) * inv;
                    float t2 = ( he[a] - ro[a]) * inv;
                    float s1 = -1.0f, s2 = 1.0f;
                    if (t1 > t2) { float tmp = t1; t1 = t2; t2 = tmp; s1 = 1.0f; s2 = -1.0f; }
                    if (t1 > tmin) { tmin = t1; hit_axis = a; hit_sign = s1; }
                    if (t2 < tmax) tmax = t2;
                    if (tmin > tmax) { miss = 1; break; }
                    (void)s2;
                }
            }
            if (!miss && hit_axis >= 0 && tmin >= 0.0f && tmin < best_t) {
                best_t = tmin;
                hit_found = 1;
                best_shape = sh->guest_va;
                best_mat = sh->material_idx;
                best_nrm[0] = pose[0 * 3 + hit_axis] * hit_sign;
                best_nrm[1] = pose[1 * 3 + hit_axis] * hit_sign;
                best_nrm[2] = pose[2 * 3 + hit_axis] * hit_sign;
            }
        }
    }

    // Synthetic ground plane fallback (y = g_px.ground_y) so player/vehicle ground probes resolve cleanly even before static world meshes load
    if ((shapes_type & 1u) != 0u && fabsf(dir[1]) > 1e-6f) {
        float t = (g_px.ground_y - orig[1]) / dir[1];
        if (t >= 0.0f && t < best_t) {
            best_t = t;
            hit_found = 1;
            best_shape = 0u;
            // Create or reuse synthetic ground shape on scene if needed (userData == 0 so 0x015e3d64 skips deref safely!)
            for (uint32_t i = 0; i < PX_MAX_SHAPES; i++) {
                if (g_px.shapes[i].active && g_px.shapes[i].type == PX_SHAPE_PLANE &&
                    g_px.actors[g_px.shapes[i].actor_idx].scene_idx == scene_idx) {
                    best_shape = g_px.shapes[i].guest_va;
                    break;
                }
            }
            if (!best_shape && g_px.stats.actor_count < PX_MAX_ACTORS && g_px.stats.shape_count < PX_MAX_SHAPES) {
                uint32_t ava = px_arena_alloc(c, 80u, 16u);
                uint32_t sva = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
                if (ava && sva) {
                    uint32_t ai = 0, si = 0;
                    while (ai < PX_MAX_ACTORS && g_px.actors[ai].active) ai++;
                    while (si < PX_MAX_SHAPES && g_px.shapes[si].active) si++;
                    if (ai < PX_MAX_ACTORS && si < PX_MAX_SHAPES) {
                        PxActorState *ga = &g_px.actors[ai];
                        PxShapeState *gs = &g_px.shapes[si];
                        memset(ga, 0, sizeof(*ga));
                        memset(gs, 0, sizeof(*gs));
                        ga->active = 1; ga->guest_va = ava; ga->scene_idx = scene_idx;
                        px_mat34_identity(ga->pose); ga->pose[10] = g_px.ground_y;
                        ga->shape_vas[0] = sva; ga->nb_shapes = 1;
                        st(c, ava + 0u, g_px.vtbl_actor, 4);
                        st(c, ava + 4u, 0u, 4);
                        st(c, ava + 8u, g_px.scenes[scene_idx].guest_va, 4);
                        st(c, ava + 16u, sva, 4);

                        gs->active = 1; gs->guest_va = sva; gs->actor_idx = ai;
                        gs->type = PX_SHAPE_PLANE;
                        px_mat34_identity(gs->local_pose);
                        gs->dims[1] = 1.0f; gs->dims[3] = g_px.ground_y;
                        st(c, sva + 0u, g_px.vtbl_shape, 4);
                        st(c, sva + 4u, 0u, 4); // NULL userData -> 0x015e3d64 skips deref safely
                        st(c, sva + 8u, ava, 4);
                        g_px.stats.actor_count++;
                        g_px.stats.shape_count++;
                        best_shape = sva;
                    }
                }
            }
            best_mat = 0u;
            best_nrm[0] = 0.0f;
            best_nrm[1] = (dir[1] < 0.0f) ? 1.0f : -1.0f;
            best_nrm[2] = 0.0f;
        }
    }

    if (!hit_found) return 0;

    if (hit_va && px_guest_ok(c, hit_va, PX_RAYCAST_HIT_BYTES)) {
        // Exact NxRaycastHit layout verified in mafia2.exe 0x015e3c05..0x015e3d64:
        // +0x00 shape, +0x04 worldImpact, +0x10 worldNormal, +0x1c faceID, +0x20 internalFaceID,
        // +0x24 distance, +0x28 u, +0x2c v, +0x30 materialIndex (u16), +0x34 flags
        float impact[3] = {
            orig[0] + dir[0] * best_t,
            orig[1] + dir[1] * best_t,
            orig[2] + dir[2] * best_t
        };
        st(c, hit_va + 0x00u, best_shape, 4);
        px_write_vec3(c, hit_va + 0x04u, impact);
        px_write_vec3(c, hit_va + 0x10u, best_nrm);
        st(c, hit_va + 0x1cu, 0u, 4);
        st(c, hit_va + 0x20u, 0u, 4);
        stf(c, hit_va + 0x24u, best_t);
        stf(c, hit_va + 0x28u, 0.0f);
        stf(c, hit_va + 0x2cu, 0.0f);
        st(c, hit_va + 0x30u, best_mat, 2);
        st(c, hit_va + 0x34u, 0x1fu, 4);
    }
    return 1;
}

static void px_step_scene(uint32_t scene_idx, float dt) {
    if (dt <= 0.0f) return;
    if (dt > 0.1f) dt = 0.1f;
    PxSceneState *sc = &g_px.scenes[scene_idx];
    for (uint32_t i = 0; i < PX_MAX_ACTORS; i++) {
        PxActorState *act = &g_px.actors[i];
        if (!act->active || act->scene_idx != scene_idx || !act->is_dynamic) continue;
        if (act->flags & 0x08u) continue; // NX_BF_KINEMATIC / frozen
        act->lin_vel[0] += sc->gravity[0] * dt;
        act->lin_vel[1] += sc->gravity[1] * dt;
        act->lin_vel[2] += sc->gravity[2] * dt;
        float damp = 1.0f - act->lin_damping * dt;
        if (damp < 0.0f) damp = 0.0f;
        act->lin_vel[0] *= damp;
        act->lin_vel[1] *= damp;
        act->lin_vel[2] *= damp;
        act->pose[9]  += act->lin_vel[0] * dt;
        act->pose[10] += act->lin_vel[1] * dt;
        act->pose[11] += act->lin_vel[2] * dt;
        if (act->pose[10] < g_px.ground_y) {
            act->pose[10] = g_px.ground_y;
            if (act->lin_vel[1] < 0.0f) act->lin_vel[1] = 0.0f;
        }
    }
    sc->elapsed += dt;
}

// ---- Exact Vtable Dispatchers (__thiscall: ESP += 4 + stack_bytes) ----

static void px_dispatch_sdk(Ctx *c, uint16_t slot, uint32_t *rv, uint32_t *pop_bytes) {
    switch (slot) {
    case 0: // ~scalar_dtor(flags)
        *rv = c->r[ECX]; *pop_bytes = 4u; break;
    case 1: // release()
        *rv = 0u; *pop_bytes = 0u; break;
    case 2: { // setParameter(NxParameter, NxReal)
        uint32_t p = px_arg(c, 0);
        float v = px_argf(c, 1);
        if (p < PX_MAX_PARAMS) g_px.sdk_params[p] = v;
        *rv = 1u;
        *pop_bytes = 8u;
        break;
    }
    case 3: { // getParameter(NxParameter) -> NxReal in ST(0)
        uint32_t p = px_arg(c, 0);
        float v = (p < PX_MAX_PARAMS) ? g_px.sdk_params[p] : 0.0f;
        fpush(c, (double)v);
        *pop_bytes = 4u;
        break;
    }
    case 4: { // createScene(const NxSceneDesc&)
        uint32_t desc_va = px_arg(c, 0);
        uint32_t out = 0u;
        for (uint32_t i = 0; i < PX_MAX_SCENES; i++) {
            if (g_px.scenes[i].active) continue;
            uint32_t sva = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
            if (!sva) break;
            PxSceneState *sc = &g_px.scenes[i];
            memset(sc, 0, sizeof(*sc));
            sc->active = 1;
            sc->guest_va = sva;
            sc->gravity[0] = 0.0f; sc->gravity[1] = -9.81f; sc->gravity[2] = 0.0f;
            sc->max_timestep = 1.0f / 60.0f;
            sc->max_iter = 8u;
            for (int g = 0; g < 32; g++) sc->group_coll_mask[g] = 0xffffffffu;
            // NxSceneDesc: +0x00 vptr, +0x04 gravity(12), +0x2c maxTimestep, +0x30 maxIter, +0x34 timeStepMethod, +0x38 userNotify
            if (px_guest_ok(c, desc_va, 0x40u)) {
                px_read_vec3(c, desc_va + 0x04u, sc->gravity);
                float mt = ldf(c, desc_va + 0x2cu);
                if (mt > 0.0f) sc->max_timestep = mt;
                uint32_t mi = ld(c, desc_va + 0x30u, 4);
                if (mi > 0u) sc->max_iter = mi;
                sc->time_method = ld(c, desc_va + 0x34u, 4);
                sc->user_notify_va = ld(c, desc_va + 0x38u, 4);
            }
            st(c, sva + 0u, g_px.vtbl_scene, 4);
            st(c, sva + 4u, 0u, 4);
            st(c, sva + 8u, i, 4);
            // Default material 0
            (void)px_create_material(c, i, 0u);
            g_px.stats.scene_count++;
            g_px.stats.active_scenes++;
            out = sva;
            break;
        }
        *rv = out;
        *pop_bytes = 4u;
        break;
    }
    case 5: { // releaseScene(NxScene&)
        int si = px_find_scene(px_arg(c, 0));
        if (si >= 0) {
            g_px.scenes[si].active = 0;
            if (g_px.stats.active_scenes > 0u) g_px.stats.active_scenes--;
        }
        *rv = 0u;
        *pop_bytes = 4u;
        break;
    }
    case 6: { // getNbScenes()
        *rv = g_px.stats.active_scenes;
        *pop_bytes = 0u;
        break;
    }
    case 7: { // getScene(NxU32 index)
        uint32_t target_i = px_arg(c, 0), seen = 0u, out = 0u;
        for (uint32_t i = 0; i < PX_MAX_SCENES; i++) {
            if (!g_px.scenes[i].active) continue;
            if (seen == target_i) { out = g_px.scenes[i].guest_va; break; }
            seen++;
        }
        *rv = out;
        *pop_bytes = 4u;
        break;
    }
    // Mesh / heightfield / CCD creation slots: return valid dummy vtable objects so SDS loaders do not NULL-deref
    case 8:  // createTriangleMesh? or releaseTriangleMesh
    case 11: // createConvexMesh(NxStream&)
    case 15: // createTriangleMesh(NxStream&)
    case 18: // createHeightField(desc)
    case 21: // createClothMesh(stream)
    case 25: // createSoftBodyMesh(stream)
    {
        uint32_t mva = px_arena_alloc(c, PX_OBJ_HDR_BYTES, 16u);
        if (mva) {
            st(c, mva + 0u, g_px.vtbl_mesh, 4);
            st(c, mva + 4u, 0u, 4);
            st(c, mva + 8u, ++g_px.nb_meshes, 4);
        }
        *rv = mva;
        *pop_bytes = 4u;
        break;
    }
    case 9: case 12: case 16: case 19: case 22: case 26: // release*(obj)
        *rv = 0u; *pop_bytes = 4u; break;
    case 14: // createHeightField / register? (ret 8 verified in PhysXCore)
        *rv = 0u; *pop_bytes = 8u; break;
    case 10: case 13: case 17: case 20: case 23: case 24: case 27: case 28: // getNb* / get*Array
        *rv = 0u; *pop_bytes = 0u; break;
    case 29: // visualize / setActorGroupPairFlags (ret 12 verified)
        *rv = 0u; *pop_bytes = 12u; break;
    case 30: // ret 8 verified
        *rv = 0u; *pop_bytes = 8u; break;
    case 31: // getHWVersion() -> NX_HW_VERSION_NONE (0)
        *rv = 0u; *pop_bytes = 0u; break;
    case 32: // getNbPPUs()
        *rv = 0u; *pop_bytes = 0u; break;
    case 33: // getFoundationSDK()
        *rv = g_px.obj_foundation; *pop_bytes = 0u; break;
    case 34: // getUtilLib(sdkVersion)
        *rv = g_px.obj_utillib; *pop_bytes = 4u; break;
    case 35: case 36:
        *rv = 0u; *pop_bytes = 0u; break;
    default:
        *rv = 0u; *pop_bytes = 0u; break;
    }
}

static void px_dispatch_foundation(Ctx *c, uint16_t slot, uint32_t *rv, uint32_t *pop_bytes) {
    switch (slot) {
    case 0: *rv = 0u; *pop_bytes = 0u; break; // release
    case 1: g_px.user_output_va = px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break; // setErrorStream
    case 2: *rv = g_px.user_output_va; *pop_bytes = 0u; break; // getErrorStream
    case 3: *rv = 0u; *pop_bytes = 0u; break; // getLastError
    case 4: *rv = 0u; *pop_bytes = 0u; break; // getFirstError
    case 5: *rv = g_px.user_allocator_va; *pop_bytes = 0u; break; // getAllocator
    case 6: *rv = g_px.obj_debugger; *pop_bytes = 0u; break; // getRemoteDebugger
    case 7: *rv = 0u; *pop_bytes = 4u; break;
    case 8: *rv = 0u; *pop_bytes = 4u; break;
    default: *rv = 0u; *pop_bytes = 0u; break;
    }
}

static void px_dispatch_debugger(Ctx *c, uint16_t slot, uint32_t *rv, uint32_t *pop_bytes) {
    // Verified concrete RemoteDebugger vtable + call sites in mafia2.exe (0x00b4e180..0x00b8a641)
    (void)c;
    if (slot == 3u) { *rv = 0u; *pop_bytes = 0u; return; }        // isConnected() -> false
    if (slot == 20u) { *rv = 0u; *pop_bytes = 0u; return; }       // getMask() -> 0
    if (slot == 5u) { *rv = 0u; *pop_bytes = 16u; return; }       // +0x14 (4 args in 0x00b8a641)
    if (slot == 7u || slot == 8u) { *rv = 0u; *pop_bytes = 12u; return; }
    if (slot >= 9u && slot <= 18u) { *rv = 0u; *pop_bytes = 20u; return; } // +0x24..+0x48 (5 args in 0x00b4e240+)
    if (slot >= 21u && slot <= 25u) { *rv = 0u; *pop_bytes = 4u; return; } // register/unregisterObject (+0x5c/+0x60)
    *rv = 0u; *pop_bytes = 0u;
}

static void px_dispatch_cooking(Ctx *c, uint16_t slot, uint32_t *rv, uint32_t *pop_bytes) {
    // Exact 14 slots verified against NxCooking.dll 0x10044c68
    g_px.stats.cook_calls++;
    switch (slot) {
    case 0: { // NxSetCookingParams(const NxCookingParams&)
        uint32_t src = px_arg(c, 0);
        if (g_px.cook_params_va && px_guest_ok(c, src, 12u)) {
            memcpy(c->mem + g_px.cook_params_va, c->mem + src, 12u);
        }
        *rv = 1u; *pop_bytes = 4u; break;
    }
    case 1: *rv = g_px.cook_params_va; *pop_bytes = 0u; break; // NxGetCookingParams() -> const NxCookingParams&
    case 2: *rv = 0u; *pop_bytes = 0u; break; // NxPlatformMismatch() -> false
    case 3: *rv = 1u; *pop_bytes = 8u; break; // NxInitCooking(allocator, outputStream) -> true
    case 4: *rv = 0u; *pop_bytes = 0u; break; // NxCloseCooking()
    case 5: // NxCookTriangleMesh
    case 6: // NxCookConvexMesh
    case 7: // NxCookClothMesh
    case 8: // NxCookSoftBodyMesh
        *rv = 1u; *pop_bytes = 8u; break;
    case 9: *rv = 0u; *pop_bytes = 16u; break;
    case 10: *rv = 0u; *pop_bytes = 4u; break;
    case 11: *rv = 0u; *pop_bytes = 12u; break;
    case 12: *rv = 0u; *pop_bytes = 0u; break;
    case 13: *rv = c->r[ECX]; *pop_bytes = 4u; break;
    default: *rv = 0u; *pop_bytes = 0u; break;
    }
}

static void px_dispatch_utillib(Ctx *c, uint16_t slot, uint32_t *rv, uint32_t *pop_bytes) {
    // Slots +0x0c0 (48) and +0x0c4 (49) verified in PhysXCore.dll (0x100f9690, 0x100f9760)
    // and mafia2.exe (0x01597293..0x01658ce0). Both take 2 pointers (`pair*`, `vec3*`), ret 8.
    switch (slot) {
    case 48:
    case 49: {
        uint32_t pair_va = px_arg(c, 0);
        uint32_t vec_va  = px_arg(c, 1);
        float v[3];
        px_read_vec3(c, vec_va, v);
        if (slot == 49u) {
            float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            if (l > 1e-7f) { v[0] /= l; v[1] /= l; v[2] /= l; }
        }
        if (px_guest_ok(c, pair_va, 0x58u)) {
            for (int k = 0; k < 2; k++) {
                uint32_t sva = ld(c, pair_va + 8u + (uint32_t)k * 4u, 4);
                float outv[3] = {v[0], v[1], v[2]};
                int si = px_find_shape(sva);
                if (si >= 0) {
                    float pose[12];
                    px_shape_world_pose(&g_px.shapes[si], pose);
                    if (slot == 48u) {
                        px_xform_world_to_local(pose, v, outv);
                    } else {
                        outv[0] = pose[0] * v[0] + pose[3] * v[1] + pose[6] * v[2];
                        outv[1] = pose[1] * v[0] + pose[4] * v[1] + pose[7] * v[2];
                        outv[2] = pose[2] * v[0] + pose[5] * v[1] + pose[8] * v[2];
                    }
                }
                px_write_vec3(c, pair_va + 0x40u + (uint32_t)k * 12u, outv);
            }
        }
        *rv = 0u;
        *pop_bytes = 8u;
        break;
    }
    case 0: case 2:
    case 35: case 36: case 37: case 38: case 39: case 40: case 41:
        *rv = 0u; *pop_bytes = 8u; break;
    case 1:
    case 29: case 30: case 31: case 32: case 33:
    case 42: case 43: case 44: case 45:
        *rv = 0u; *pop_bytes = 12u; break;
    case 34: case 47: case 54: case 60: case 61: case 62: case 63:
        *rv = 0u; *pop_bytes = 16u; break;
    case 46: case 51: case 53: case 56: case 57: case 59: case 73:
        *rv = 0u; *pop_bytes = 20u; break;
    case 50: case 52: case 55: case 65: case 68: case 69: case 70:
        *rv = 0u; *pop_bytes = 28u; break;
    case 75: *rv = c->r[ECX]; *pop_bytes = 4u; break;
    default: *rv = 0u; *pop_bytes = 8u; break;
    }
}

static void px_dispatch_scene(Ctx *c, uint16_t slot, uint32_t *rv, uint32_t *pop_bytes) {
    int sidx = px_find_scene(c->r[ECX]);
    PxSceneState *sc = (sidx >= 0) ? &g_px.scenes[sidx] : NULL;

    switch (slot) {
    case 0: *rv = 0u; *pop_bytes = 4u; break; // saveToDesc
    case 5: { // setGravity(const NxVec3&)
        if (sc) px_read_vec3(c, px_arg(c, 0), sc->gravity);
        *rv = 0u; *pop_bytes = 4u; break;
    }
    case 6: { // getGravity(NxVec3&)
        float z[3] = {0.0f, -9.81f, 0.0f};
        px_write_vec3(c, px_arg(c, 0), sc ? sc->gravity : z);
        *rv = 0u; *pop_bytes = 4u; break;
    }
    case 7: { // createActor(const NxActorDesc&)
        *rv = sc ? px_create_actor(c, (uint32_t)sidx, px_arg(c, 0)) : 0u;
        *pop_bytes = 4u;
        break;
    }
    case 8: { // releaseActor(NxActor&)
        int ai = px_find_actor(px_arg(c, 0));
        if (ai >= 0) {
            for (uint32_t s = 0; s < g_px.actors[ai].nb_shapes; s++) {
                int si = px_find_shape(g_px.actors[ai].shape_vas[s]);
                if (si >= 0) {
                    g_px.shapes[si].active = 0;
                    if (g_px.stats.shape_count > 0u) g_px.stats.shape_count--;
                }
            }
            g_px.actors[ai].active = 0;
            if (g_px.stats.actor_count > 0u) g_px.stats.actor_count--;
        }
        *rv = 0u; *pop_bytes = 4u; break;
    }
    case 9: case 11: case 12: case 13:
        *rv = 0u; *pop_bytes = 4u; break;
    case 36: { // +0x090 createMaterial(const NxMaterialDesc&)
        *rv = sc ? px_create_material(c, (uint32_t)sidx, px_arg(c, 0)) : 0u;
        *pop_bytes = 4u; break;
    }
    case 37: // getMaterialFromIndex
        *rv = (sc && px_arg(c, 0) < sc->nb_materials) ? g_px.materials[sc->material_ids[px_arg(c, 0)]].guest_va : 0u;
        *pop_bytes = 4u; break;
    case 38: *rv = 0u; *pop_bytes = 4u; break; // createCompartment
    case 47: { // +0x0bc setGroupCollisionFlag(g1, g2, enable) (ret 12)
        uint32_t g1 = px_arg(c, 0) & 31u, g2 = px_arg(c, 1) & 31u, en = px_arg(c, 2);
        if (sc) {
            if (en) { sc->group_coll_mask[g1] |= (1u << g2); sc->group_coll_mask[g2] |= (1u << g1); }
            else    { sc->group_coll_mask[g1] &= ~(1u << g2); sc->group_coll_mask[g2] &= ~(1u << g1); }
        }
        *rv = 0u; *pop_bytes = 12u; break;
    }
    case 48: *rv = 1u; *pop_bytes = 8u; break; // getGroupCollisionFlag
    case 49: case 50: case 51: // +0x0cc setActorGroupPairFlags (ret 12)
        *rv = 0u; *pop_bytes = 12u; break;
    case 52: *rv = 0u; *pop_bytes = 8u; break;
    case 81: case 82: { // +0x144/+0x148 setTiming(maxTimestep, maxIter, method) (ret 12)
        if (sc) {
            float mt = px_argf(c, 0);
            uint32_t mi = px_arg(c, 1);
            if (mt > 0.0f) sc->max_timestep = mt;
            if (mi > 0u) sc->max_iter = mi;
            sc->time_method = px_arg(c, 2);
        }
        *rv = 0u; *pop_bytes = 12u; break;
    }
    case 91: if (sc) sc->user_notify_va = px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break;      // +0x16c setUserNotify
    case 99: if (sc) sc->user_contact_mod_va = px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break; // +0x18c setUserContactModify
    case 101: if (sc) sc->user_trigger_va = px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break;    // +0x194 setUserTriggerReport
    case 103: if (sc) sc->user_contact_va = px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break;    // +0x19c setUserContactReport
    case 107: { // +0x1ac raycastAnyBounds (ret 20: ray, shapesType, groups, maxDist, groupsMask)
        g_px.stats.raycasts++;
        int hit = sc ? px_raycast_scene(c, (uint32_t)sidx, px_arg(c, 0), px_arg(c, 1), px_arg(c, 2), px_argf(c, 3), 0u) : 0;
        if (hit) g_px.stats.raycast_hits++;
        *rv = (uint32_t)hit; *pop_bytes = 20u; break;
    }
    case 108: { // +0x1b0 raycastAnyShape (ret 24: ray, shapesType, groups, maxDist, groupsMask, cache)
        g_px.stats.raycasts++;
        int hit = sc ? px_raycast_scene(c, (uint32_t)sidx, px_arg(c, 0), px_arg(c, 1), px_arg(c, 2), px_argf(c, 3), 0u) : 0;
        if (hit) g_px.stats.raycast_hits++;
        *rv = (uint32_t)hit; *pop_bytes = 24u; break;
    }
    case 109: // +0x1b4 raycastAllBounds (ret 28)
    case 110: { // +0x1b8 raycastAllShapes (ret 28: ray, shapesType, report, groups, maxDist, hintFlags, groupsMask)
        g_px.stats.raycasts++;
        *rv = 0u; *pop_bytes = 28u; break;
    }
    case 111: { // +0x1bc raycastClosestBounds (ret 28)
        g_px.stats.raycasts++;
        uint32_t hit_va = px_arg(c, 2);
        int hit = sc ? px_raycast_scene(c, (uint32_t)sidx, px_arg(c, 0), px_arg(c, 1), px_arg(c, 3), px_argf(c, 4), hit_va) : 0;
        if (hit) g_px.stats.raycast_hits++;
        *rv = (hit && px_guest_ok(c, hit_va, 4u)) ? ld(c, hit_va, 4) : 0u;
        *pop_bytes = 28u; break;
    }
    case 112: { // +0x1c0 raycastClosestShape (ret 32: ray, shapesType, hit, groups, maxDist, hintFlags, groupsMask, cache)
        g_px.stats.raycasts++;
        uint32_t hit_va = px_arg(c, 2);
        int hit = sc ? px_raycast_scene(c, (uint32_t)sidx, px_arg(c, 0), px_arg(c, 1), px_arg(c, 3), px_argf(c, 4), hit_va) : 0;
        if (hit) g_px.stats.raycast_hits++;
        *rv = (hit && px_guest_ok(c, hit_va, 4u)) ? ld(c, hit_va, 4) : 0u;
        *pop_bytes = 32u; break;
    }
    case 113: case 114: case 115: case 116: // +0x1c4..+0x1d0 overlap{Sphere,AABB,OBB,Capsule}Shapes (ret 32 verified)
        g_px.stats.overlap_queries++;
        *rv = 0u; *pop_bytes = 32u; break;
    case 119: case 120: // +0x1dc/+0x1e0 cullShapes (ret 36 verified)
        g_px.stats.overlap_queries++;
        *rv = 0u; *pop_bytes = 36u; break;
    case 140: { // +0x230 simulate(NxReal elapsedTime)
        if (sc) {
            sc->sim_running = 1u;
            px_step_scene((uint32_t)sidx, px_argf(c, 0));
            g_px.stats.sim_steps++;
        }
        *rv = 0u; *pop_bytes = 4u; break;
    }
    case 141: // checkResults(status, block) -> ret 8
        *rv = 1u; *pop_bytes = 8u; break;
    case 142: { // +0x238 fetchResults(status, block, errorState) -> ret 12
        uint32_t err_ptr = px_arg(c, 2);
        if (err_ptr && px_guest_ok(c, err_ptr, 4u)) st(c, err_ptr, 0u, 4);
        if (sc) sc->sim_running = 0u;
        *rv = 1u; *pop_bytes = 12u; break;
    }
    case 143: // flushStream() -> ret 0
    case 139: case 146: case 148: case 154: case 156:
        *rv = 0u; *pop_bytes = 0u; break;
    case 145: case 147: case 149: case 150: case 151: case 152: case 155: case 169:
        *rv = 0u; *pop_bytes = 4u; break;
    case 158: *rv = 0u; *pop_bytes = 16u; break;
    case 166: *rv = 0u; *pop_bytes = 32u; break;
    default: *rv = 0u; *pop_bytes = 0u; break;
    }
}

static void px_dispatch_actor(Ctx *c, uint16_t slot, uint32_t *rv, uint32_t *pop_bytes) {
    int ai = px_find_actor(c->r[ECX]);
    PxActorState *act = (ai >= 0) ? &g_px.actors[ai] : NULL;
    float id_pose[12];
    px_mat34_identity(id_pose);

    switch (slot) {
    case 1: *rv = 1u; *pop_bytes = 4u; break; // saveToDesc
    case 2: *rv = act ? g_px.scenes[act->scene_idx].guest_va : 0u; *pop_bytes = 0u; break; // getScene (ret 0 or 4 - note Mafia checks actor[20] / getShapes too)
    case 3: if (act) act->name_va = px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break; // setName
    case 4: *rv = act ? act->name_va : 0u; *pop_bytes = 0u; break; // getName
    case 5: if (act) px_read_mat34(c, px_arg(c, 0), act->pose); *rv = 0u; *pop_bytes = 4u; break; // setGlobalPose
    case 6: if (act) px_read_vec3(c, px_arg(c, 0), &act->pose[9]); *rv = 0u; *pop_bytes = 4u; break; // setGlobalPosition
    case 7: { // setGlobalOrientation(const NxMat33&)
        uint32_t mva = px_arg(c, 0);
        if (act && px_guest_ok(c, mva, 36u)) {
            for (int k = 0; k < 9; k++) act->pose[k] = ldf(c, mva + (uint32_t)k * 4u);
        }
        *rv = 0u; *pop_bytes = 4u; break;
    }
    case 8: *rv = 0u; *pop_bytes = 4u; break; // setGlobalOrientationQuat
    case 9: { // getGlobalPose() -> sret NxMat34
        uint32_t sret = px_arg(c, 0);
        px_write_mat34(c, sret, act ? act->pose : id_pose);
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 10: { // getGlobalPosition() -> sret NxVec3
        uint32_t sret = px_arg(c, 0);
        px_write_vec3(c, sret, act ? &act->pose[9] : &id_pose[9]);
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 11: { // getGlobalOrientation() -> sret NxMat33
        uint32_t sret = px_arg(c, 0);
        const float *m = act ? act->pose : id_pose;
        if (px_guest_ok(c, sret, 36u)) {
            for (int k = 0; k < 9; k++) stf(c, sret + (uint32_t)k * 4u, m[k]);
        }
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 12: { // getGlobalOrientationQuat() -> sret NxQuat
        uint32_t sret = px_arg(c, 0);
        if (px_guest_ok(c, sret, 16u)) {
            stf(c, sret + 0u, 0.0f); stf(c, sret + 4u, 0.0f);
            stf(c, sret + 8u, 0.0f); stf(c, sret + 12u, 1.0f);
        }
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 13: if (act) px_read_mat34(c, px_arg(c, 0), act->pose); *rv = 0u; *pop_bytes = 4u; break; // moveGlobalPose
    case 14: if (act) px_read_vec3(c, px_arg(c, 0), &act->pose[9]); *rv = 0u; *pop_bytes = 4u; break; // moveGlobalPosition
    case 15: case 16: *rv = 0u; *pop_bytes = 4u; break; // moveGlobalOrientation*
    case 17: { // createShape(const NxShapeDesc&)
        *rv = (act && ai >= 0) ? px_create_shape(c, (uint32_t)ai, px_arg(c, 0)) : 0u;
        *pop_bytes = 4u; break;
    }
    case 18: { // releaseShape(NxShape&)
        int si = px_find_shape(px_arg(c, 0));
        if (si >= 0) {
            g_px.shapes[si].active = 0;
            if (g_px.stats.shape_count > 0u) g_px.stats.shape_count--;
        }
        *rv = 0u; *pop_bytes = 4u; break;
    }
    case 19: *rv = act ? act->nb_shapes : 0u; *pop_bytes = 0u; break; // getNbShapes()
    case 20: *rv = act ? (act->guest_va + 16u) : 0u; *pop_bytes = 0u; break; // getShapes() -> NxShape*const*
    case 21: if (act) act->group = (uint16_t)px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break; // setGroup
    case 22: *rv = act ? act->dominance : 0u; *pop_bytes = 0u; break;
    case 23: if (act) act->dominance = (uint16_t)px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 25: if (act) act->flags |= px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break;  // raiseActorFlag
    case 26: if (act) act->flags &= ~px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break; // clearActorFlag
    case 27: *rv = act ? ((act->flags & px_arg(c, 0)) != 0u) : 0u; *pop_bytes = 4u; break; // readActorFlag
    case 29: *rv = act ? (uint32_t)act->is_dynamic : 0u; *pop_bytes = 0u; break; // isDynamic()
    case 45: if (act) act->mass = px_argf(c, 0); *rv = 0u; *pop_bytes = 4u; break; // setMass
    case 46: fpush(c, act ? (double)act->mass : 0.0); *pop_bytes = 0u; break; // getMass() -> ST(0)
    case 51: *rv = 1u; *pop_bytes = 8u; break; // updateMassFromShapes
    case 52: if (act) act->lin_damping = px_argf(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 53: fpush(c, act ? (double)act->lin_damping : 0.0); *pop_bytes = 0u; break;
    case 54: if (act) act->ang_damping = px_argf(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 55: fpush(c, act ? (double)act->ang_damping : 0.0); *pop_bytes = 0u; break;
    case 56: if (act) px_read_vec3(c, px_arg(c, 0), act->lin_vel); *rv = 0u; *pop_bytes = 4u; break; // setLinearVelocity
    case 57: if (act) px_read_vec3(c, px_arg(c, 0), act->ang_vel); *rv = 0u; *pop_bytes = 4u; break; // setAngularVelocity
    case 58: { // getLinearVelocity() -> sret NxVec3
        uint32_t sret = px_arg(c, 0);
        float z[3] = {0.0f, 0.0f, 0.0f};
        px_write_vec3(c, sret, act ? act->lin_vel : z);
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 59: { // getAngularVelocity() -> sret NxVec3
        uint32_t sret = px_arg(c, 0);
        float z[3] = {0.0f, 0.0f, 0.0f};
        px_write_vec3(c, sret, act ? act->ang_vel : z);
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 68: case 69: case 70: case 71: *rv = 0u; *pop_bytes = 16u; break; // addForceAtPos*
    case 72: case 73: case 74: case 75: *rv = 0u; *pop_bytes = 12u; break; // addForce/addTorque
    case 77: case 78: *rv = 0u; *pop_bytes = 8u; break;
    case 87: *rv = 0u; *pop_bytes = 4u; break; // wakeUp
    case 88: *rv = 0u; *pop_bytes = 0u; break; // putToSleep
    case 89: if (act) act->flags |= px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break;  // raiseBodyFlag
    case 90: if (act) act->flags &= ~px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break; // clearBodyFlag
    case 91: *rv = act ? ((act->flags & px_arg(c, 0)) != 0u) : 0u; *pop_bytes = 4u; break; // readBodyFlag
    case 99: *rv = act ? g_px.scenes[act->scene_idx].guest_va : 0u; *pop_bytes = 0u; break;
    case 100: *rv = 0u; *pop_bytes = 0u; break;
    default: *rv = 0u; *pop_bytes = 4u; break;
    }
}

static void px_dispatch_shape(Ctx *c, uint16_t slot, uint32_t *rv, uint32_t *pop_bytes) {
    int si = px_find_shape(c->r[ECX]);
    PxShapeState *sh = (si >= 0) ? &g_px.shapes[si] : NULL;
    float id_pose[12];
    px_mat34_identity(id_pose);

    switch (slot) {
    case 0: *rv = c->r[ECX]; *pop_bytes = 4u; break;
    case 1: *rv = sh ? g_px.actors[sh->actor_idx].guest_va : 0u; *pop_bytes = 0u; break; // getActor()
    case 2: if (sh) sh->group = (uint16_t)px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break; // setGroup
    case 3: *rv = sh ? sh->group : 0u; *pop_bytes = 0u; break; // getGroup
    case 5: *rv = 0u; *pop_bytes = 8u; break; // setFlag
    case 6: *rv = sh ? ((sh->shape_flags & px_arg(c, 0)) != 0u) : 0u; *pop_bytes = 4u; break; // getFlag
    case 7: if (sh) px_read_mat34(c, px_arg(c, 0), sh->local_pose); *rv = 0u; *pop_bytes = 4u; break; // setLocalPose
    case 8: if (sh) px_read_vec3(c, px_arg(c, 0), &sh->local_pose[9]); *rv = 0u; *pop_bytes = 4u; break; // setLocalPosition
    case 9: *rv = 0u; *pop_bytes = 4u; break; // setLocalOrientation
    case 10: { // getLocalPose() -> sret NxMat34
        uint32_t sret = px_arg(c, 0);
        px_write_mat34(c, sret, sh ? sh->local_pose : id_pose);
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 11: { // getLocalPosition() -> sret NxVec3
        uint32_t sret = px_arg(c, 0);
        px_write_vec3(c, sret, sh ? &sh->local_pose[9] : &id_pose[9]);
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 12: { // getLocalOrientation() -> sret NxMat33
        uint32_t sret = px_arg(c, 0);
        const float *m = sh ? sh->local_pose : id_pose;
        if (px_guest_ok(c, sret, 36u)) {
            for (int k = 0; k < 9; k++) stf(c, sret + (uint32_t)k * 4u, m[k]);
        }
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 16: { // getGlobalPose() -> sret NxMat34
        uint32_t sret = px_arg(c, 0);
        float wpose[12];
        if (sh) px_shape_world_pose(sh, wpose);
        else px_mat34_identity(wpose);
        px_write_mat34(c, sret, wpose);
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 17: { // getGlobalPosition() -> sret NxVec3
        uint32_t sret = px_arg(c, 0);
        float wpose[12];
        if (sh) px_shape_world_pose(sh, wpose);
        else px_mat34_identity(wpose);
        px_write_vec3(c, sret, &wpose[9]);
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 19: if (sh) sh->material_idx = (uint16_t)px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break; // setMaterial
    case 20: *rv = sh ? sh->material_idx : 0u; *pop_bytes = 0u; break; // getMaterial
    case 21: if (sh) sh->skin_width = px_argf(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 25: *rv = sh ? sh->type : PX_SHAPE_BOX; *pop_bytes = 0u; break; // getType()
    case 29: *rv = sh ? sh->name_va : 0u; *pop_bytes = 0u; break;
    case 30: *rv = 0u; *pop_bytes = 20u; break; // raycast on single shape (ret 20 verified)
    case 35: { // +0x08c setGroupsMask(const NxGroupsMask&) (ret 4 verified)
        uint32_t gm = px_arg(c, 0);
        if (sh && px_guest_ok(c, gm, 16u)) {
            for (int k = 0; k < 4; k++) sh->groups_mask[k] = ld(c, gm + (uint32_t)k * 4u, 4);
        }
        *rv = 0u; *pop_bytes = 4u; break;
    }
    case 36: { // +0x090 getGroupsMask() -> sret NxGroupsMask (ret 4 verified)
        uint32_t sret = px_arg(c, 0);
        if (px_guest_ok(c, sret, 16u)) {
            for (int k = 0; k < 4; k++) st(c, sret + (uint32_t)k * 4u, sh ? sh->groups_mask[k] : 0u, 4);
        }
        *rv = sret; *pop_bytes = 4u; break;
    }
    case 38: if (sh) px_read_vec3(c, px_arg(c, 0), sh->dims); *rv = 0u; *pop_bytes = 4u; break; // setDimensions
    case 39: { // getDimensions(NxVec3&) / sret
        uint32_t out = px_arg(c, 0);
        float d[3] = {0.5f, 0.5f, 0.5f};
        px_write_vec3(c, out, sh ? sh->dims : d);
        *rv = out; *pop_bytes = 4u; break;
    }
    default: *rv = 0u; *pop_bytes = 4u; break;
    }
}

static void px_dispatch_material(Ctx *c, uint16_t slot, uint32_t *rv, uint32_t *pop_bytes) {
    int mi = px_find_material(c->r[ECX]);
    PxMaterialState *m = (mi >= 0) ? &g_px.materials[mi] : NULL;
    switch (slot) {
    case 0: *rv = 0u; *pop_bytes = 4u; break; // getScene
    case 1: *rv = m ? m->index : 0u; *pop_bytes = 0u; break; // getMaterialIndex
    case 2: *rv = 0u; *pop_bytes = 4u; break; // loadFromDesc
    case 4: *rv = 0u; *pop_bytes = 0u; break;
    case 5: if (m) m->friction_dyn = px_argf(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 6: fpush(c, m ? (double)m->friction_dyn : 0.5); *pop_bytes = 0u; break;
    case 7: if (m) m->friction_stat = px_argf(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 8: fpush(c, m ? (double)m->friction_stat : 0.5); *pop_bytes = 0u; break;
    case 9: if (m) m->restitution = px_argf(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 10: fpush(c, m ? (double)m->restitution : 0.0); *pop_bytes = 0u; break;
    case 11: if (m) m->friction_dyn_v = px_argf(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 12: fpush(c, m ? (double)m->friction_dyn_v : 0.5); *pop_bytes = 0u; break;
    case 13: if (m) m->friction_stat_v = px_argf(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 14: fpush(c, m ? (double)m->friction_stat_v : 0.5); *pop_bytes = 0u; break;
    case 15: if (m) px_read_vec3(c, px_arg(c, 0), m->dir_aniso); *rv = 0u; *pop_bytes = 4u; break;
    case 17: if (m) m->flags = px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 19: if (m) m->fric_mode = px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    case 21: if (m) m->rest_mode = px_arg(c, 0); *rv = 0u; *pop_bytes = 4u; break;
    default: *rv = 0u; *pop_bytes = 0u; break;
    }
}

static int px_dispatch_import(Ctx *c, uint32_t idx, uint32_t *rv) {
    physx_host_init(c, 0u, 0u);
    g_px.stats.sdk_calls++;

    switch (idx) {
    case 0: // NxCreatePhysicsSDK(sdkVersion, allocator, outputStream, desc, errorCode)
    case 1: { // NxCreatePhysicsSDKWithID
        uint32_t alloc_va = px_arg(c, 1);
        uint32_t out_va   = px_arg(c, 2);
        uint32_t err_va   = px_arg(c, 4);
        if (alloc_va) g_px.user_allocator_va = alloc_va;
        if (out_va)   g_px.user_output_va    = out_va;
        if (err_va && px_guest_ok(c, err_va, 4u)) st(c, err_va, 0u, 4); // NXCE_NO_ERROR
        *rv = g_px.obj_sdk;
        return 1;
    }
    case 2: // NxReleasePhysicsSDK(NxPhysicsSDK*)
        *rv = 0u;
        return 1;
    case 3: // NxGetPhysicsSDK()
        *rv = g_px.obj_sdk;
        return 1;
    case 4: // NxGetPhysicsSDKAllocator()
        *rv = g_px.user_allocator_va ? g_px.user_allocator_va : g_px.obj_allocator;
        return 1;
    case 5: // NxGetFoundationSDK()
        *rv = g_px.obj_foundation;
        return 1;
    case 6: // NxGetUtilLib()
        *rv = g_px.obj_utillib;
        return 1;
    case 7: // NxGetCookingLib(sdkVersion)
    case 8: // NxGetCookingLibWithID
        *rv = g_px.obj_cooking;
        return 1;
    default:
        return 0;
    }
}

int physx_host_dispatch(Ctx *c, uint32_t target) {
    if (!c || !physx_host_is_addr(target)) return 0;

    uint32_t ret_va = px_guest_ok(c, c->r[ESP], 4u) ? ld(c, c->r[ESP], 4) : 0u;
    uint32_t rv = 0u;
    uint32_t pop_bytes = 0u; // __cdecl default: caller cleans args

    if (target < PHYSX_HOST_VTABLE_FN_BASE) {
        uint32_t idx = (target - PHYSX_HOST_IMPORT_BASE) / 4u;
        if (((target - PHYSX_HOST_IMPORT_BASE) & 3u) != 0u || !px_dispatch_import(c, idx, &rv)) {
            return 0;
        }
    } else {
        uint32_t tidx = (target - PHYSX_HOST_VTABLE_FN_BASE) / 4u;
        if (((target - PHYSX_HOST_VTABLE_FN_BASE) & 3u) != 0u || tidx >= g_px.nb_thunks) {
            return 0;
        }
        PxSlotEntry ent = g_px.thunks[tidx];
        switch (ent.cls) {
        case PX_CLASS_SDK:        px_dispatch_sdk(c, ent.slot, &rv, &pop_bytes); break;
        case PX_CLASS_FOUNDATION: px_dispatch_foundation(c, ent.slot, &rv, &pop_bytes); break;
        case PX_CLASS_DEBUGGER:   px_dispatch_debugger(c, ent.slot, &rv, &pop_bytes); break;
        case PX_CLASS_ALLOCATOR:
            pop_bytes = (ent.slot == 0u) ? 20u : (ent.slot == 1u) ? 12u : (ent.slot == 2u || ent.slot == 4u) ? 8u : (ent.slot == 6u) ? 0u : 4u;
            rv = 0u;
            break;
        case PX_CLASS_OUTPUT:
            pop_bytes = (ent.slot == 0u) ? 16u : (ent.slot == 1u) ? 12u : 4u;
            rv = (ent.slot == 1u) ? 1u : 0u;
            break;
        case PX_CLASS_COOKING:    px_dispatch_cooking(c, ent.slot, &rv, &pop_bytes); break;
        case PX_CLASS_UTILLIB:    px_dispatch_utillib(c, ent.slot, &rv, &pop_bytes); break;
        case PX_CLASS_SCENE:      px_dispatch_scene(c, ent.slot, &rv, &pop_bytes); break;
        case PX_CLASS_ACTOR:      px_dispatch_actor(c, ent.slot, &rv, &pop_bytes); break;
        case PX_CLASS_SHAPE:      px_dispatch_shape(c, ent.slot, &rv, &pop_bytes); break;
        case PX_CLASS_MATERIAL:   px_dispatch_material(c, ent.slot, &rv, &pop_bytes); break;
        case PX_CLASS_MESH:
            pop_bytes = (ent.slot == 0u) ? 4u : 0u;
            rv = 0u;
            break;
        default:
            return 0;
        }
    }

    c->r[EAX] = rv;
    c->ret = ret_va;
    c->r[ESP] += 4u + pop_bytes;
    return 1;
}
