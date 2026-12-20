// Host PhysX 2.8.3 (NxPhysicsSDK / NxScene / NxActor / NxShape / NxCookingInterface / NxUtilLib)
// COM/C++ vtable bridge for statically recompiled Mafia II PC Demo (mafia2.exe).
#pragma once

#include <stdint.h>
#include "rt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Synthetic guest call address window reserved for host PhysX dispatch (never overlaps 0xe0000000..0xe000ffff Win32 imports).
#define PHYSX_HOST_ADDR_BASE       0xe2000000u
#define PHYSX_HOST_ADDR_END        0xe2010000u
#define PHYSX_HOST_IMPORT_BASE     0xe2000000u
#define PHYSX_HOST_VTABLE_FN_BASE  0xe2000100u

typedef struct PhysxHostStats {
    uint32_t initialized;
    uint32_t sdk_calls;
    uint32_t scene_count;
    uint32_t active_scenes;
    uint32_t actor_count;
    uint32_t shape_count;
    uint32_t material_count;
    uint32_t sim_steps;
    uint32_t raycasts;
    uint32_t raycast_hits;
    uint32_t overlap_queries;
    uint32_t cook_calls;
    uint32_t arena_base;
    uint32_t arena_used;
    uint32_t arena_size;
} PhysxHostStats;

static inline int physx_host_is_addr(uint32_t target) {
    return target >= PHYSX_HOST_ADDR_BASE && target < PHYSX_HOST_ADDR_END;
}

// Initialize or re-initialize guest PhysX vtables and singleton objects inside guest memory.
// If arena_guest_va == 0, reserves a safe 512 KiB region below 0x0ef80000 (within c->memsz).
void physx_host_init(Ctx *c, uint32_t arena_guest_va, uint32_t arena_size);

// Clear runtime physics objects and telemetry counters (keeps or clears singleton objects cleanly).
void physx_host_reset(void);

// Lookup synthetic host address for a PhysXLoader.dll C export (__cdecl). Returns 0 if unknown.
uint32_t physx_host_import_addr(const char *export_name);

// Dispatch a call to any synthetic address in [PHYSX_HOST_ADDR_BASE, PHYSX_HOST_ADDR_END).
// Returns 1 if handled (c->r[EAX], c->r[ESP], c->ret updated), 0 if unknown address.
int physx_host_dispatch(Ctx *c, uint32_t target);

// Configure fallback flat ground plane height (default 0.0f) used when static world meshes are absent.
void physx_host_set_ground_y(float y);

// Inspect current simulation counts and arena usage.
void physx_host_get_stats(PhysxHostStats *out);

#ifdef __cplusplus
}
#endif
