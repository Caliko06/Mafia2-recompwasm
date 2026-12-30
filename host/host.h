// Host layer: the Windows APIs the Mafia II (PC demo) images import, written against the documented API.
// Ported from Max Payne 2 (payne2-RE host/host.h); the guest Ctx and lifted-code contract is host/rt.h.
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include "rt.h"

// Guest memory layout: mafia2.exe at 0x400000 (no relocations), the target's DLLs (PhysX/APEX; GOG's common/Galaxy are
// host-answered, RN_GOG_WRAPPER=keep maps them) in
// slots from 0x10000000 (tools/recomp/target.py, images.py), the heap above the last image (rn_heap_lo, image_tables.c).
#define TEB_ADDR    0x00010000u
#define PEB_ADDR    0x00011000u
#define STR_ADDR    0x00012000u     // command line, environment, module name
#define STACK_LO    0x00300000u     // 1 MB main stack (SizeOfStackReserve)
#define STACK_HI    0x00400000u
#define IMAGE_BASE  0x00400000u
extern const uint32_t rn_heap_lo;
#define HEAP_LO     rn_heap_lo      // above the last guest image (<census>/images.json heap_lo)
#define HOST_BASE   0xe0000000u     // fake code addresses of host functions: HOST_BASE + 16*index
// Flat guest space below the fake host addresses (native). Web: RN_GUEST_MB sizes the block (rn_guest_mem).
#ifdef __EMSCRIPTEN__
extern uint32_t rn_guest_mem;
#define GUEST_MEM   rn_guest_mem
#else
#define GUEST_MEM   HOST_BASE
#endif

#include <dirent.h>

typedef uint32_t (*HostFn)(Ctx *c);
typedef struct { const char *dll, *name; int nargs; HostFn fn; } Api;   // nargs < 0: cdecl

extern Ctx *g_ctx;
extern const Api win32_apis[], user32_apis[], thread_apis[], gdi32_apis[], d3d9_apis[], dinput8_apis[], bink_apis[], dsound_apis[];
extern const Api mafia_apis[], galaxy_apis[], net_apis[], nt6_apis[];   // nt6: host/nt6.c, NT 6 kernel32 (GOG)
// host/nt6.c: GetProcAddress visibility of NT 6 names on the target OS profile; FLS destructors at thread end
int nt6_hidden(const char *name);
int nt6_declared(const char *name);
void nt6_thread_exit(Ctx *c);
extern const uint32_t rn_winver;                                // tools/recomp/target.py WINVER: the OS profile
extern const int rn_sse2;                                       // tools/recomp/target.py SSE2: GOG's Pentium 4 HT
uint32_t rn_cpu_count(void);                                    // host/cpu.c: logical CPUs (GetSystemInfo, cpuid)
uint32_t rn_cpu_mask(void);                                     // their affinity mask
// net: host/net.c, Winsock (ws2_32, wsock32)  // galaxy: host/galaxy.c, the OS surface of common.dll + Galaxy.dll
  // host/mafia.c: the DLLs Max Payne 2 never imported (steam_api, wtsapi32, version, ...)
extern const int win32_api_count, user32_api_count, thread_api_count, gdi32_api_count, d3d9_api_count, dinput8_api_count,
                 bink_api_count, dsound_api_count, mafia_api_count, galaxy_api_count, net_api_count, nt6_api_count;

enum { H_FREE, H_FILE, H_EVENT, H_MUTEX, H_FIND, H_HEAP, H_THREAD, H_SNAPSHOT, H_KEY, H_MAPPING, H_SEMAPHORE, H_IOCP, H_TIMER };   // semaphore: count = current, owner = maximum
struct Thread;
typedef struct {
    int kind;
    int gf;                         // files: host/files.c id and the file pointer
    uint32_t pos;
    int signaled, manual;           // events; snapshot position
    uint32_t owner, count;          // mutexes
    struct Thread *thread;
    char path[512];
    DIR *dir;
    char pattern[256];
    // DuplicateHandle: a duplicate's slot names its object by `same` (get_handle follows it); the object counts its
    // duplicates in `dups` and, closed while some are open, stays alive with `closed` set until the last one closes.
    uint32_t same, dups;
    int closed;
    // Per-handle lock-free sync state (H_EVENT / H_SEMAPHORE under rn_par):
    // sync_state: H_EVENT -> 0 or 1; H_SEMAPHORE -> current count (0..owner); 0xffffffffu while closing.
    // sync_waiters: active single-handle futex waiters (counted for PulseEvent and drained on CloseHandle).
    // gm_waiters: active gm-path waiters (WaitForMultipleObjects / park_wanted / RN_THREADLOG).
    // sync_gen / sync_closing: dead-waiter wake and ABA prevention on CloseHandle.
    _Atomic uint32_t sync_state;
    _Atomic uint32_t sync_waiters;
    _Atomic uint32_t gm_waiters;
    _Atomic uint32_t sync_gen;
    _Atomic uint32_t sync_closing;
} Handle;
uint32_t new_handle(int kind);
uint32_t dup_handle(uint32_t h);                                // a new handle value for h's object (host/win32.c)
Handle *get_handle(uint32_t h);

// Arguments of a stdcall/cdecl host function: [esp] = return address, [esp+4] = first argument.
#define ARG(n) ld(c, c->r[ESP] + 4 + 4 * (n), 4)
void rn_ice_probe(Ctx *c, uint32_t p, uint32_t old);   // host/threads.c: PhysX write-lock contention log
#define G(p) ((char *)c->mem + (uint32_t)(p))

const Api *find_api(const char *dll, const char *name);
uint32_t call_guest(Ctx *c, uint32_t fn, int n, const uint32_t *args);
uint32_t call_guest_cdecl(Ctx *c, uint32_t fn, int n, const uint32_t *args);
uint32_t call_guest_thread(Ctx *c, uint32_t fn, int n, const uint32_t *args);   // thread procs: stdcall or cdecl return
void rn_card_install(Ctx *c);                                  // host/lua_host.inc: title card over the load, after the images are mapped
void rn_chapter_install(Ctx *c);                               // host/chapter.inc: RN_CHAPTER, after the images are mapped
void rn_chapter_tick(Ctx *c);                                  // host/chapter.inc: zero-click auto-start & in-game jump (main thread)
void rn_lua_tick(Ctx *c);                                      // host/lua_host.inc: live Lua chunks in the engine VM (main thread)
void rn_scene_tick(Ctx *c);                                    // host/scene.inc: the page's "Skip" button
void reg_flush(void);                                         // host/win32.c: the registry file, if a value changed
uint32_t host_addr_of(const char *dll, const char *name);     // HOST_BASE address, registering if needed
void rn_halt(Ctx *c, const char *fmt, ...);
extern int rn_screen_w, rn_screen_h;   // the desktop the game sees: RN_SCREEN=WxH (the page passes its window size)
void rn_log(const char *fmt, ...);
int rn_trace(void);
void win32_init(Ctx *c, uint32_t image_size);
uint32_t guest_alloc(uint32_t size);                           // zeroed, for host-owned guest data
void guest_free(uint32_t p);
uint64_t now_us(void);
uint64_t now_ns(void);
void win32_clock_sync(void);
int rn_ffwd_on(void);           // host/win32.c: RN_FFWD_UNTIL_S fast-forward still running (host/ffwd.inc)
void rn_ffwd_present(void);     // host/d3d9.c Present: the frame's least guest time
// FindResource on a mapped image: guest address of its IMAGE_RESOURCE_DATA_ENTRY, or 0 with the Win32 error set.
uint32_t find_resource(Ctx *c, uint32_t module, uint32_t name, uint32_t type, int wide);
extern uint64_t rn_level_read_us;
uint32_t virtual_reserve(Ctx *c, uint32_t size);
void virtual_free(uint32_t base);
void dispatch_thread_exit(uint32_t tid);
void dispatch_set_in(uint32_t in_val);
void rn_alloc_mag_thread_exit(void);
void rn_alloc_mag_drain_all(Ctx *c, uint32_t (*guest_cdecl)(Ctx *, uint32_t, int, const uint32_t *));
void files_stats(uint32_t *live, uint32_t *peak);
void threads_stats(uint32_t *slots, uint32_t *live, uint32_t *reused, uint32_t *peak);
void d3d9_stats(uint32_t *nobjs_out, uint32_t *live_out, uint32_t *reused_out, uint32_t *destroyed_out,
                uint32_t *vram_out, uint32_t *var_live_out, uint32_t *dead_q_out, uint32_t *pipes_out, uint32_t *binds_out);
void dsound_stats(uint32_t *live_out, uint32_t *nobjs_out);
void bink_stats(uint32_t *active_out, uint32_t *opens_out, uint32_t *closes_out);
int bink_boot_ready(void);                                     // host/bink.c: 0=logos pending, 1=logos closed, 2=MenuBackground opened
void gil_acquire(void);
void gil_release(void);
void d3d9_lock(void);
void d3d9_unlock(void);
void d3d9_wake_waiter(void);
extern _Atomic uint32_t d3d9_mu;
extern __thread int d3d9_depth;
extern _Atomic int d3d9_recording_flag;
extern _Atomic int d3d9_has_ps;
void host_park_us(uint32_t us);                          // timeout-only park (futex on wasm workers, nanosleep native)
int host_nap(uint32_t us);                               // the same to save power: skipped while the system timer is coarse (0)
void gil_poll_yield(void);
void gil_slice(void);                                          // preempt at an API call after a quantum
// host/threads.c: WaitForMultipleObjects on the n handles at guest arr, any or all of them; msg (or NULL) is
// MsgWaitForMultipleObjects' input event, the extra object at index n.
uint32_t threads_wait(Ctx *c, uint32_t n, uint32_t arr, int all, uint32_t ms, int (*msg)(void));
uint16_t to_wide(uint8_t b);                                   // host/win32.c: cp1252
void narrow_z(Ctx *c, uint32_t w, char *s, size_t cap);        // the guest's UTF-16 string at w (0: empty) in cp1252
// Telemetry: running totals that web/telemetry.js reads at every frame (layout mirrored there). Each field has
// one writer: the game threads under the GIL, or the mixer under its lock. The maxima are cleared by the page.
typedef struct {
    double gpu_wait_ms;         // Present waiting for the page (d3d9 hand_off)
    double gil_main_ms;         // the main thread waiting for its GIL turn (another guest thread runs)
    double gil_other_ms;        // every other guest thread waiting for its turn
    double read_ms;             // game file reads from the server (sync XHR, GIL held)
    double idle_main_ms;        // the main thread in Sleep or a wait (GIL given up on purpose)
    double hold_main_max_ms;    // longest time the main thread kept the GIL in one go (a maximum the page clears)
    double hold_other_max_ms;   // the same for every other guest thread
    double vsync_ms;            // Present waiting for the screen to take a frame (host/gpu.c; game ahead of 60 Hz)
    double gpu_read_ms;         // color/texture reads through the page (host/d3d8.c read_gpu)
    double save_ms;             // save files written to the server (host/files.c, sync XHR, GIL held)
    uint32_t presents, reads, read_kb;
    uint32_t stream_pm;         // worst looping buffer: frames mixed since its last Unlock, per mille of its length
    uint32_t starves;           // times a looping buffer played a whole lap with no Unlock (stale audio repeats)
    uint32_t starve_buf;        // dsound object index of the last one
    _Atomic uint32_t clock_calls;       // GetTickCount, timeGetTime, QueryPerformanceCounter: many per frame = a busy wait
    uint32_t gpu_reads;         // host/d3d8.c read_gpu calls
    uint32_t saves, save_kb;    // host/files.c: files written to the server, KB written
    uint32_t guest_mem;         // wasm address of guest 0: the page reads game state with it
} Telem;
extern Telem rn_telem;
void dispatch_threads_report(void);                             // log what every guest thread is doing now
// Opt-in Guest VA hotspot profiler (host/prof_va.c, RN_PROF_VA=1 or N frames): zero cost when disabled.
extern int rn_prof_va_on;
void rn_prof_va_init(Ctx *main_ctx);
void rn_prof_va_stop(void);
void rn_prof_va_dump(void);
void rn_prof_va_present(void);
uint64_t rn_prof_va_call(Ctx *c, uint32_t target);  // returns the thread's previous (va, ra) pair for rn_prof_va_leave
uint64_t rn_prof_va_note_ra(uint32_t ra);
void rn_prof_va_leave(uint64_t prev);
void rn_prof_va_thread_label(uint32_t start_va, int tidx);   // GEN-0: names a profiled thread (entry VA, threads index)
int threads_self_index(void);                              // 0 = main thread, else 1 + its index in threads[]
void rn_prof_va_thread_begin(Ctx *c);
void rn_prof_va_thread_end(void);
void rn_prof_va_idle(int idle);
void threads_init(Ctx *main_ctx);
void threads_close_handle(uint32_t h);
void rn_stop(Ctx *c);
void rn_backtrace(Ctx *c);
void rn_host_call(Ctx *c, uint32_t target);                    // run one host API for code outside the lifted code
extern int rn_gil_off;                                          // forked debug children: one thread, no GIL
// RN_PAR builds: 1 = guest threads run in parallel and the GIL only guards host code (host/threads.c); RN_GIL=1 at run
// time keeps the GIL. Always 0 in other builds.
extern int rn_par;
extern __thread int rn_hl_held;                                 // rn_par: this thread holds the host lock
extern const Api par_apis[];                                    // rn_par: lock-free Interlocked* (host/threads.c)
extern const int par_api_count;
extern const Api parbench_apis[];                               // host/parbench.c
extern const int parbench_api_count;
void rn_parbench(Ctx *c);                                       // RN_PARBENCH=<blocks file>: benchmark, then exit
void files_set_root(const char *dir);
int gf_stat(const char *gpath);                                // 0 file, 1 directory, -1 missing, -2 outside
int gf_open(const char *gpath);                                // id, or -1 missing, -2 outside, -3 directory
uint64_t gf_size(int id);
int64_t gf_read(int id, uint64_t off, uint8_t *dst, uint32_t n);
void gf_retain(int id);
void gf_close(int id);
// Save folder only: create/open for writing (disp = CreateFileA dwCreationDisposition). id, or -1 missing,
// -2 outside, -3 a directory, -4 exists (CREATE_NEW), -5 read-only (game folder), -6 the folder is missing.
int gf_create(const char *gpath, int disp, int *existed);
int gf_is_save(int id);
int64_t gf_write(int id, uint64_t off, const uint8_t *src, uint32_t n);
int gf_truncate(int id, uint64_t size);
int gf_flush(int id);
int gf_mkdir(const char *gpath);                                // 0 made, 1 exists, -1 no parent, -2 outside
int gf_rmdir(const char *gpath);                                // 0 removed, -1 missing/not empty, -2 outside
int gf_delete(const char *gpath);                               // 0, -1 missing, -2 outside the save folder
int gf_find(const char *gpath, int k, char *name, size_t n, int *is_dir, uint64_t *size);   // entry k of dir\\pattern
int gf_set_cwd(const char *gpath);                              // 0, -1 not a directory, -2 outside
void gf_get_cwd(char *out, size_t n);
int layer_load(const char *name, uint8_t *dst, int n);         // save/<name>: length, -1 missing
int layer_store(const char *name, const uint8_t *src, int n);
void set_error(Ctx *c, uint32_t e);
// Keyboard and mouse (host/input.c): input_poll hands new events to dinput8_* and user32_key.
void input_poll(void);
uint32_t input_vk_state(uint32_t vk);                          // GetKeyState bits (bit 15 down, bit 0 toggle)
uint32_t input_vk_async_state(uint32_t vk);                    // GetAsyncKeyState bits (bit 15 down, bit 0 pressed since last call)
int input_key_down(uint8_t dik);
int input_mouse_button_down(int b);
int input_cursor_get(int32_t *x, int32_t *y, int32_t max_w, int32_t max_h);
void input_cursor_set(int32_t x, int32_t y);
void input_inject_key(uint8_t dik, int down);
void input_inject_button(int b, int down);
void input_inject_motion(int32_t dx, int32_t dy, int32_t dz);
void input_reset(void);
int input_menu_abs(float *x, float *y);   // web: the page's pointer in the menu's 640x480 units, once per move
void input_mouse_frame(Ctx *c);           // the mouse's GetDeviceState: the page's mode word, the menu's arrow
int dinput8_button_down(int b);
int input_shift(void);
int input_alt(void);
char input_char_of(uint8_t vk, int shift);
void input_key_name(uint8_t dik, char *out, int n);                 // GetKeyNameText, US layout
void dinput8_key(uint8_t dik, int down);
void dinput8_button(int b, int down);
void dinput8_motion(int32_t dx, int32_t dy, int32_t dz);
void user32_key(uint8_t dik, uint8_t vk, int down);
// Gamepad (host/input.c -> host/mafia.c xinput1_3.dll): 4 XInput slots in the shared input ring.
int input_gamepad_connected(uint32_t idx);
int input_gamepad_get(uint32_t idx, uint32_t *packet, uint16_t *buttons, uint8_t *lt, uint8_t *rt,
                      int16_t *lx, int16_t *ly, int16_t *rx, int16_t *ry);
int input_gamepad_set_rumble(uint32_t idx, uint16_t left, uint16_t right);
void input_gamepad_get_rumble(uint32_t idx, uint16_t *left, uint16_t *right);
void input_gamepad_inject(uint32_t idx, int connected, uint16_t buttons, uint8_t lt, uint8_t rt,
                          int16_t lx, int16_t ly, int16_t rx, int16_t ry);

static inline void d3d9_lock_fast(void) {
    if (!rn_par) return;
    if (__builtin_expect(d3d9_depth != 0, 0)) { d3d9_depth++; return; }
    uint32_t expected = 0;
    if (__builtin_expect(__c11_atomic_compare_exchange_strong(&d3d9_mu, &expected, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED), 1)) {
        d3d9_depth = 1;
        return;
    }
    d3d9_lock();
}
static inline void d3d9_unlock_fast(void) {
    if (!rn_par) return;
    if (__builtin_expect(--d3d9_depth > 0, 0)) return;
    if (__builtin_expect(__c11_atomic_exchange(&d3d9_mu, 0, __ATOMIC_RELEASE) == 2, 0)) {
        d3d9_wake_waiter();
    }
}
