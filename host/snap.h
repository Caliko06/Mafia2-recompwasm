// Live snapshot of a running game (host/snap.c, census/snapshot.md): save at a Present, restore in a fresh process.
#pragma once
#include <stdio.h>
#include "host.h"

extern int rn_snap_armed;               // RN_SNAP_SAVE set: call_host checks each API return for the save point
extern volatile int rn_snap_stop;       // rn_par: a save is quiescing; threads park at their next API entry
int snap_is_epoch(void);               // this save is a commit of the session log, made in play
void snap_after_api(Ctx *c, uint32_t api);          // host/dispatch.c call_host, after an API returned (c->ret set)
void snap_park(uint32_t api, uint32_t *in, uint32_t *busy_api);   // host/dispatch.c call_host_par, before the host lock
void snap_hold(void);                // host/dispatch.c call_host_par: back from a host API during a save, wait for its end
int snap_load(Ctx *c, const char *path);            // host/main.c on RN_SNAP_LOAD; runs the main thread on, never returns
int snap_loading(void);                             // 1 while snap_load restores host tables (sections skip side effects)

// host/dispatch.c
int dispatch_thread_state(uint32_t tid, uint32_t *api, uint32_t *in, uint32_t *cb);
const char *dispatch_api_name(uint32_t k);
int snap_park_api(const char *api);
void dispatch_callback_depth(Ctx *c, int d);
int dispatch_has_entry(uint32_t a);
int dispatch_has_resume(uint32_t a);                // a resumable variant resumes at return site a
uint32_t dispatch_resume_tag(void);                 // hash of the resume sites (host/snap.c build tag)
void rn_resume(Ctx *c, uint32_t a);                 // a restored thread returns to a (function or resumable variant)
// Every return address candidate on c's guest stack can be resumed (a function or a resumable variant starts there).
int snap_check_stack(Ctx *c, uint32_t tid);
uint32_t snap_first_gap(Ctx *c);
int dispatch_slot_get(void);
void dispatch_slot_set(int s);
void dispatch_snap_save(FILE *f);
int dispatch_snap_load(FILE *f);

// Sections, saved and loaded in this order (host/snap.c). save returns 0 to refuse (the state cannot be resumed yet).
int win32_dead_ranges(uint32_t (*out)[2], int max);
uint32_t *win32_heap(uint32_t *lo);
void win32_mem_census(Ctx *c);
int win32_snap_save(FILE *f);   int win32_snap_load(FILE *f, Ctx *c);
int images_snap_save(FILE *f);  int images_snap_load(FILE *f, Ctx *c);
int files_snap_save(FILE *f);   int files_snap_load(FILE *f, Ctx *c);
int threads_snap_save(FILE *f); int threads_snap_load(FILE *f, Ctx *c);
int d3d9_snap_save(FILE *f);    int d3d9_snap_load(FILE *f, Ctx *c);
int d3d9_own_all(void);         uint32_t d3d9_own_gone(void);
void d3d9_own_drain_start(void); void d3d9_own_drain_cancel(void);
enum { OWN_NOMARK = 0xffffffffu };
uint32_t d3d9_own_mark(void);  // an epoch: the dropped copies stay on disk, see host/d3d9.c
// host/threads.c: 1 when every guest thread but the caller can be resumed from its guest stack (why says which cannot)
int physx_snap_ready(void);                         // host/mafia.c: no outstanding worker writes or sync waiters
int physx_snap_starting(void);                      // host/mafia.c: a guest thread waits for the PhysX kernels to compile
int threads_quiesced(char *why, size_t n);
int threads_check_stacks(void);                     // snap_check_stack on every thread a restore resumes
void threads_snap_start(void);                     // after every section: the restored threads start running
int threads_snap_main_api(uint32_t *api);           // a guest thread saved: the API the main thread re-issues on restore
int user32_snap_save(FILE *f);  int user32_snap_load(FILE *f, Ctx *c);
int dsound_snap_save(FILE *f);  int dsound_snap_load(FILE *f, Ctx *c);
int dinput8_snap_save(FILE *f); int dinput8_snap_load(FILE *f, Ctx *c);
int nt6_snap_save(FILE *f);     int nt6_snap_load(FILE *f, Ctx *c);
int chapter_snap_save(FILE *f); int chapter_snap_load(FILE *f, Ctx *c);   // host/chapter.inc (host/mafia.c)

// Raw section helpers: write/read a value or an array.
#define SNAP_W(f, v) fwrite(&(v), sizeof(v), 1, (f))
#define SNAP_R(f, v) (fread(&(v), sizeof(v), 1, (f)) == 1)
