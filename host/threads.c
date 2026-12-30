#define _GNU_SOURCE                 // strnlen, strtok_r, strdup, clock_gettime, nanosleep, strcasestr under -std=c11 (emcc/musl)
// Threads and synchronization. Every guest thread is a host thread, but one global lock (the GIL,
// handed out in ticket order) lets only one of them run guest code at a time. A thread gives the
// lock up only inside APIs that block on Windows: Sleep, waits, a critical section owned by another
// thread. So the guest sees real threads; the lifted code needs no atomics.
#include <pthread.h>
#include <stdatomic.h>
#include <sched.h>
#include <time.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>
#include "deadline.h"
#endif
#include "host.h"
#include "images.h"
#include "snap.h"

#define PROCESS_ID 0x8
#define WAIT_TIMEOUT 0x102u
#define INFINITE 0xffffffffu

// A thread is created (suspended or not), runs, and ends; a timer thread parks instead and a new timeSetEvent re-arms it.
enum { T_NEW, T_RUNNING, T_PARKED, T_DONE };
typedef struct Thread {
    Ctx ctx;
    uint32_t id, handle, start, param, exit_code;
    int state, suspended, is_timer, refs;     // state: T_*; suspended: the SuspendThread count; refs: open H_THREAD handles
    pthread_t pt;
    uint32_t timer_ms, timer_flags, timer_user, timer_id, killed;   // winmm timers
    uint32_t stack_base, stack_size, stack_top, teb;
    uint32_t affinity;                  // SetThreadAffinityMask; 0 = the process mask
    int phase, in_cb;                   // host/snap.c: phase 1 = inside its thread proc; in_cb: a timer runs its callback
    int resume_kind;                    // host/snap.c restore: 1 issue resume_api again and run on, 2 restart the timer,
                                        // 3 park the timer, 4 run on from the Present it returned from (the save's caller)
    uint32_t resume_api;
} Thread;
#define MAX_THREADS 256
#define MAX_BLOCKED 256
#define MAX_TIMERS 128
#define MAX_NAMED 128
#define MAX_PORTS 32
#define MAX_ASSOC 1024
static Thread *threads[MAX_THREADS];
static int nthreads;
static uint32_t threads_reused_cnt, threads_peak_cnt;
void threads_stats(uint32_t *slots, uint32_t *live, uint32_t *reused, uint32_t *peak) {
    uint32_t lv = 0;
    for (int k = 0; k < nthreads; k++)
        if (threads[k] && threads[k]->state != T_DONE) lv++;
    if (lv > threads_peak_cnt) threads_peak_cnt = lv;
    if (slots) *slots = (uint32_t)nthreads;
    if (live) *live = lv;
    if (reused) *reused = threads_reused_cnt;
    if (peak) *peak = threads_peak_cnt;
}

static pthread_mutex_t gm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t scv = PTHREAD_COND_INITIALIZER;   // suspended-thread wake only
static int gil_held;
static _Atomic unsigned long gil_waiters;

// Per-thread condvar so every GIL handoff and Win32 wait wake signals ONLY the exact target thread (O(1)),
// eliminating the O(N^2) pthread_cond_broadcast(&scv/&gcv) thundering herd across ~20 idle guest workers.
static __thread pthread_cond_t t_cv;
static __thread int t_cv_ready;
static pthread_cond_t *my_cv(void) {
    if (__builtin_expect(!t_cv_ready, 0)) { pthread_cond_init(&t_cv, NULL); t_cv_ready = 1; }
    return &t_cv;
}

typedef struct GilWaiter {
    struct GilWaiter *next;
    pthread_cond_t *cv;
    int ready;
} GilWaiter;
static GilWaiter *gil_head, *gil_tail;

typedef struct WaitNode {
    struct WaitNode *prev, *next;
    pthread_cond_t *cv;          // GIL waits and native rn_par waits; NULL = futex wait on `woke`
    _Atomic uint32_t woke;       // 0 waiting, 1 woken (the futex word for rn_par on wasm)
    const uint64_t *keys;
    int n_keys;     // 0 = wildcard (woken by notify_all)
    int is_all;     // WaitForMultipleObjects(bWaitAll=TRUE): wake does not consume a 1-waiter budget
    uint64_t woke_ns;
    struct Thread *vt;           // host/park.inc: a parked guest thread (no host thread waits); NULL = a blocked host thread
    int grace;                   // host/park.inc: parkable, still on its host thread
} WaitNode;
static WaitNode *wait_head, *wait_tail;

#define WKEY_H(hp)   ((1ULL << 32) | (uint64_t)(uintptr_t)(hp))
#define WKEY_CS(p)   ((2ULL << 32) | (uint64_t)(uint32_t)(p))
#define WKEY_THR(tp) ((3ULL << 32) | (uint64_t)(uintptr_t)(tp))

static uint64_t slice_start, hold_start;
static __thread int is_main;
int rn_gil_off;
static __thread Thread *self;           // this guest thread (NULL: the main thread)

// ---- rn_par (RN_PAR builds, census/parallel-threads.md) ----------------------------------------------------------------
// Guest code runs on every thread at once, with no lock: the lifted code keeps x86-TSO by itself (host/rt.h tso_*, lk_*).
// gm turns into the host lock: host code (every API but the lock-free ones, host/dispatch.c call_host_par) runs under it,
// the waits below release it through their condition variables, and gil_release/gil_acquire around a blocking call drop
// and retake it. No tickets, no quantum: the host OS schedules the threads. RN_GIL=1 keeps the GIL in an RN_PAR build.
int rn_par;
__thread int rn_hl_held;
#ifdef RN_PAR
__attribute__((constructor)) static void par_init(void) { rn_par = !getenv("RN_GIL"); }
#endif
static void par_lock(void) {
    pthread_mutex_lock(&gm);
    rn_hl_held = 1;
    while (self && self->suspended) pthread_cond_wait(&scv, &gm);     // SuspendThread stops a thread at its next API
}
static void par_unlock(void) { rn_hl_held = 0; pthread_mutex_unlock(&gm); }
// gm for the bookkeeping below: under rn_par the caller already holds it as the host lock.
static void gm_lock(void) { if (!rn_hl_held) pthread_mutex_lock(&gm); }
static void gm_unlock(void) { if (!rn_hl_held) pthread_mutex_unlock(&gm); }
#include "feel_gm.inc"
// Windows runs DllMain(THREAD_ATTACH/DETACH) under the loader lock: one thread at a time. Under the GIL that was implied.
static pthread_mutex_t loader_lock;
static void loader_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&loader_lock, &a);
    pthread_mutexattr_destroy(&a);
}
static void tls_notify(Ctx *c, int reason) {
    if (!rn_par) { image_tls_notify(c, reason); return; }
    gil_release();          // the host lock is never taken while waiting for the loader lock (call_guest drops it anyway)
    pthread_mutex_lock(&loader_lock);
    gil_acquire();
    image_tls_notify(c, reason);
    pthread_mutex_unlock(&loader_lock);
}

// Caller holds gm. Hands GIL ownership directly to the head FIFO waiter (O(1) single wake) or releases it.
static void gil_handoff_locked(void) {
    GilWaiter *w = gil_head;
    if (w) {
        gil_head = w->next;
        if (!gil_head) gil_tail = NULL;
        atomic_fetch_sub_explicit(&gil_waiters, 1, memory_order_relaxed);
        w->ready = 1;
        pthread_cond_signal(w->cv);
    } else {
        gil_held = 0;
    }
}

// A suspended thread (SuspendThread) runs no guest code: when its GIL turn comes it hands the turn on and waits
// until ResumeThread brings its count to 0. Only the GIL holder runs guest code, so it stops between APIs.
void gil_acquire(void) {
    if (rn_gil_off) return;
    if (rn_par) { par_lock(); return; }
    pthread_mutex_lock(&gm);
    uint64_t t0 = 0;
    for (;;) {
        if (gil_held) {
            if (!t0) t0 = now_us();
            GilWaiter w = {NULL, my_cv(), 0};
            if (gil_tail) gil_tail->next = &w;
            else gil_head = &w;
            gil_tail = &w;
            atomic_fetch_add_explicit(&gil_waiters, 1, memory_order_relaxed);
            while (!w.ready) pthread_cond_wait(w.cv, &gm);
        } else {
            gil_held = 1;
        }
        if (!self || !self->suspended) break;
        gil_handoff_locked();
        while (self->suspended) pthread_cond_wait(&scv, &gm);
    }
    pthread_mutex_unlock(&gm);
    if (t0) {
        uint64_t t1 = now_us();
        slice_start = hold_start = t1;
        *(is_main ? &rn_telem.gil_main_ms : &rn_telem.gil_other_ms) += (double)(t1 - t0) / 1000;
    } else if (atomic_load_explicit(&gil_waiters, memory_order_relaxed)) {
        slice_start = hold_start = now_us();
    } else {
        slice_start = hold_start = 0;
    }
}
// Windows preempts a thread when its quantum (about 20 ms on XP) ends. A guest that polls for work
// done by another thread relies on it. The GIL holder gives its turn away at the next API call
// once it has run a quantum (since it got the GIL) while another thread waits for the GIL.
// This runs at every API call (thousands per frame): with no waiter it reads no clock (a clock read
// is a call out to JS on the web), and with one it reads the clock every 256th call.
#define QUANTUM_US 20000
static unsigned slice_calls;
void gil_poll_yield(void) {
    if (atomic_load_explicit(&gil_waiters, memory_order_relaxed) != 0) { gil_release(); gil_acquire(); }
}
void gil_slice(void) {
    if (__builtin_expect(rn_gil_off | rn_par, 0)) return;
    if (__builtin_expect(atomic_load_explicit(&gil_waiters, memory_order_relaxed) == 0, 1)) return;
    // Check clock every 256th API call when another thread waits (still well under 1 ms per check; cuts WASM->JS
    // _emscripten_get_now trampolines 16x; profile showed gil_slice -> now_us was 1.42% active CPU in 03_First_Hospital).
    if (__builtin_expect((++slice_calls & 255) != 0, 1)) return;
    uint64_t now = now_us();
    if (!slice_start) { slice_start = now; return; }
    if (now - slice_start < QUANTUM_US) return;
    gil_release();
    gil_acquire();
}
// ---- adaptive parking for yields and spin-waits ---------------------------------------------------------------
// Emscripten Workers cannot yield: sched_yield() on a worker only checks the crash flag (emscripten_yield.c), so
// Sleep(0), SwitchToThread() and lifted spin loops (rn_spin) used to burn a core at 100% until the awaited flag
// changed. A single yield or a yield after >=2 ms of work returns immediately (fast handoffs keep their latency);
// repeated yields in the same tight window park the thread on a timeout-only futex with exponential backoff.
static struct { uint64_t last_us; uint32_t ra, streak; } t_yield_state;
static struct { uint64_t last_us; uint32_t streak; } t_spin_state;
void host_park_us(uint32_t us) {
    if (!us) return;
#ifdef __EMSCRIPTEN__
    if (!emscripten_is_main_browser_thread()) {
        static _Atomic uint32_t rn_park_zero;
        emscripten_current_thread_process_queued_calls();
        host_wait_change((void *)&rn_park_zero, 0, (double)us / 1000.0);
        emscripten_current_thread_process_queued_calls();
        return;
    }
#endif
    struct timespec ts = {(time_t)(us / 1000000u), (long)(us % 1000000u) * 1000L};
    nanosleep(&ts, NULL);
}
// The system timer decides what a short sleep costs: 100 us take 130 us on macOS, but a timer that ticks every 15.6 ms
// (Windows by default) rounds each one up to the next tick. Measured, not guessed from the browser's name: two sleeps
// in a row over a millisecond late (one is a busy machine) mark the timer coarse for 256 times what the last one cost, so
// testing it again costs 0.4 % of the time.
// rn_nap: sleeps measured, late ones, longest in us, total us; short waits polled instead (host/deadline.h), us polled.
static _Atomic uint32_t rn_nap[6];
static _Atomic uint32_t late_run;                        // late sleeps in a row
static _Atomic uint64_t coarse_until_ns;
#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE uint32_t rn_nap_stats(void) { return (uint32_t)(uintptr_t)rn_nap; }
#endif
static void nap_done(uint32_t us, uint64_t t0, uint64_t t1) {
    uint64_t took = t1 - t0, w = took / 1000;
    uint32_t took_us = w > UINT32_MAX ? UINT32_MAX : (uint32_t)w;
    if (atomic_load_explicit(&rn_nap[0], memory_order_relaxed) < 1000000) {
        atomic_fetch_add_explicit(&rn_nap[0], 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&rn_nap[3], took_us, memory_order_relaxed);
    }
    if (took_us > atomic_load_explicit(&rn_nap[2], memory_order_relaxed)) atomic_store_explicit(&rn_nap[2], took_us, memory_order_relaxed);
    if (took_us <= us + 1000) { atomic_store_explicit(&late_run, 0, memory_order_relaxed); return; }
    atomic_fetch_add_explicit(&rn_nap[1], 1, memory_order_relaxed);
    if (atomic_fetch_add_explicit(&late_run, 1, memory_order_relaxed)) atomic_store_explicit(&coarse_until_ns, t1 + took * 256, memory_order_relaxed);
}
static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
#ifdef __EMSCRIPTEN__
int host_coarse_timer(void) {
    uint64_t until = atomic_load_explicit(&coarse_until_ns, memory_order_relaxed);
    return until && mono_ns() < until;
}
_Thread_local struct HostPoll host_poll = {100, 0};
void host_polled(double ms) {
    atomic_fetch_add_explicit(&rn_nap[4], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&rn_nap[5], (uint32_t)(ms * 1000), memory_order_relaxed);
}
#endif
int host_nap(uint32_t us) {
    uint64_t t0 = mono_ns();
    if (t0 < atomic_load_explicit(&coarse_until_ns, memory_order_relaxed)) { sched_yield(); return 0; }
    host_park_us(us);
    nap_done(us, t0, mono_ns());
    return 1;
}
static uint32_t yield_backoff(uint32_t ra) {
    uint64_t now = now_us();
    if (t_yield_state.ra != ra || now < t_yield_state.last_us || now - t_yield_state.last_us > 2000) t_yield_state.streak = 1;
    else ++t_yield_state.streak;
    t_yield_state.ra = ra;
    t_yield_state.last_us = now;
    uint32_t n = t_yield_state.streak;
    if (n <= 4) return 0;
    uint32_t k = n - 4;
    uint32_t us = 25u << (k > 8 ? 8 : k - 1);
    return us > 500 ? 500 : us;
}
static uint32_t spin_backoff(void) {
    uint64_t now = now_us();
    if (now < t_spin_state.last_us || now - t_spin_state.last_us > 2000) t_spin_state.streak = 0;
    t_spin_state.last_us = now;
    uint32_t n = ++t_spin_state.streak;
    if (n <= 8) return 0;
    uint32_t k = n - 8;
    uint32_t us = 20u << (k > 8 ? 8 : k - 1);
    return us > 500 ? 500 : us;
}
void rn_spin(void) {
    uint32_t park = spin_backoff();
    if (rn_par && !rn_hl_held) {
        if (park) host_nap(park); else sched_yield();
        return;
    }
    gil_release();
    if (park) host_nap(park); else sched_yield();
    gil_acquire();
}
static void count_hold(void) {
    if (!hold_start) return;
    double held = (double)(now_us() - hold_start) / 1000, *m = is_main ? &rn_telem.hold_main_max_ms : &rn_telem.hold_other_max_ms;
    if (held > *m) *m = held;
    // RN_HOLD=<ms>: who ended a long main-thread hold, and how many API calls it spanned with a waiter queued (debug)
    static int hold_log = -1;
    if (hold_log < 0) hold_log = getenv("RN_HOLD") ? atoi(getenv("RN_HOLD")) : 0;
    if (hold_log && is_main && held >= hold_log) {
        static unsigned logged, last_calls;
        if (logged++ < 40) { rn_log("hold %.0f ms, %u API calls with a waiter", held, slice_calls - last_calls); rn_backtrace(g_ctx); }
        last_calls = slice_calls;
    }
}
void gil_release(void) {
    if (rn_gil_off) return;
    if (rn_par) { if (rn_hl_held) par_unlock(); return; }
    count_hold();
    pthread_mutex_lock(&gm);
    gil_handoff_locked();
    pthread_mutex_unlock(&gm);
}
static void park_runnable(Thread *t);    // host/park.inc
static void park_grace(WaitNode *wn, int on);
static void wn_wake(WaitNode *n, uint64_t wns) {
    n->woke_ns = wns;
    if (n->grace) park_grace(n, 0);
    atomic_store_explicit(&n->woke, 1u, memory_order_release);
    if (n->vt) { park_runnable(n->vt); return; }
    if (n->cv) {
        pthread_cond_signal(n->cv);
    } else {
#ifdef __EMSCRIPTEN__
        emscripten_futex_wake((void *)&n->woke, 1);
#endif
    }
}
static void notify_target(uint64_t key, int max_wake) {
    int fg = feel_gm_active();
    int was_held = rn_hl_held;
    gm_lock();
    if (fg && !was_held) feel_gm_tag_enter(FEEL_PSEUDO_WAIT_NOTIFY);
    uint64_t wns = fg ? feel_now_ns() : 0;
    for (WaitNode *n = wait_head; n; n = n->next) {
        if (atomic_load_explicit(&n->woke, memory_order_relaxed)) continue;
        int match = (n->n_keys == 0);
        for (int k = 0; !match && k < n->n_keys; k++)
            if (n->keys[k] == key) match = 1;
        if (!match) continue;
        wn_wake(n, wns);
        if (n->n_keys > 0 && !n->is_all && --max_wake <= 0) break;
    }
    if (fg && !was_held) feel_gm_tag_leave(FEEL_PSEUDO_WAIT_NOTIFY);
    gm_unlock();
}
static void notify(void) {
    int fg = feel_gm_active();
    int was_held = rn_hl_held;
    gm_lock();
    if (fg && !was_held) feel_gm_tag_enter(FEEL_PSEUDO_WAIT_NOTIFY);
    uint64_t wns = fg ? feel_now_ns() : 0;
    for (WaitNode *n = wait_head; n; n = n->next)
        if (!atomic_load_explicit(&n->woke, memory_order_relaxed)) wn_wake(n, wns);
    pthread_cond_broadcast(&scv);
    if (fg && !was_held) feel_gm_tag_leave(FEEL_PSEUDO_WAIT_NOTIFY);
    gm_unlock();
}

// ---- per-Handle atomic futexes (H_EVENT / H_SEMAPHORE under rn_par) ---------------------------------
// Moves single-handle WaitForSingleObject / SetEvent / ResetEvent / ReleaseSemaphore off global gm.
// On wasm32, uses native emscripten_futex_wait/wake directly on &h->sync_state. On POSIX/macOS, uses
// a 64-bucket cache-line-aligned condvar table so Handle stays trivially copyable for snap_save/load.
#define SYNC_CLOSING_VAL 0xffffffffu
#ifdef __EMSCRIPTEN__
static void h_futex_wait(_Atomic uint32_t *addr, uint32_t expected, uint64_t timeout_us, int has_timeout) {
    host_wait_change((void *)addr, expected, has_timeout ? (double)timeout_us / 1000.0 : INFINITY);
}
static void h_futex_wake(_Atomic uint32_t *addr, int count) {
    emscripten_futex_wake((void *)addr, count);
}
#else
#define HFUTEX_BUCKETS 64
typedef struct {
    _Alignas(128) pthread_mutex_t mu;
    pthread_cond_t cv;
} HFutexBucket;
static HFutexBucket hfutex_bkts[HFUTEX_BUCKETS];
static pthread_once_t hfutex_once = PTHREAD_ONCE_INIT;
static void hfutex_init(void) {
    for (int i = 0; i < HFUTEX_BUCKETS; i++) {
        pthread_mutex_init(&hfutex_bkts[i].mu, NULL);
        pthread_cond_init(&hfutex_bkts[i].cv, NULL);
    }
}
static inline HFutexBucket *hfutex_bkt(const _Atomic uint32_t *addr) {
    pthread_once(&hfutex_once, hfutex_init);
    uintptr_t h = (uintptr_t)addr;
    h ^= h >> 12;
    return &hfutex_bkts[(h >> 6) & (HFUTEX_BUCKETS - 1)];
}
static void h_futex_wait(_Atomic uint32_t *addr, uint32_t expected, uint64_t timeout_us, int has_timeout) {
    HFutexBucket *b = hfutex_bkt(addr);
    pthread_mutex_lock(&b->mu);
    if (atomic_load_explicit(addr, memory_order_acquire) == expected) {
        if (has_timeout) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t ns = (uint64_t)ts.tv_nsec + timeout_us * 1000ull;
            ts.tv_sec += (time_t)(ns / 1000000000ull);
            ts.tv_nsec = (long)(ns % 1000000000ull);
            pthread_cond_timedwait(&b->cv, &b->mu, &ts);
        } else {
            pthread_cond_wait(&b->cv, &b->mu);
        }
    }
    pthread_mutex_unlock(&b->mu);
}
static void h_futex_wake(_Atomic uint32_t *addr, int count) {
    (void)count; // broadcast within bucket prevents lost wakeups across colliding handles
    HFutexBucket *b = hfutex_bkt(addr);
    pthread_mutex_lock(&b->mu);
    pthread_cond_broadcast(&b->cv);
    pthread_mutex_unlock(&b->mu);
}
#endif

static int sync_try_take(Handle *h) {
    if (h->kind == H_EVENT) {
        if (h->manual) return atomic_load_explicit(&h->sync_state, memory_order_acquire) == 1u;
        uint32_t expected = 1u;
        return atomic_compare_exchange_strong_explicit(
            &h->sync_state, &expected, 0u, memory_order_acq_rel, memory_order_acquire);
    }
    if (h->kind == H_SEMAPHORE) {
        uint32_t cur = atomic_load_explicit(&h->sync_state, memory_order_acquire);
        while (cur > 0u && cur != SYNC_CLOSING_VAL) {
            if (atomic_compare_exchange_weak_explicit(
                    &h->sync_state, &cur, cur - 1u, memory_order_acq_rel, memory_order_acquire))
                return 1;
        }
        return 0;
    }
    return -1;
}
static int sync_ready(Handle *h) {
    uint32_t cur = atomic_load_explicit(&h->sync_state, memory_order_acquire);
    if (h->kind == H_EVENT) return cur == 1u;
    if (h->kind == H_SEMAPHORE) return cur > 0u && cur != SYNC_CLOSING_VAL;
    return -1;
}
static void sync_event_signal(Handle *h) {
    if (atomic_load_explicit(&h->sync_closing, memory_order_acquire)) return;
    atomic_store_explicit(&h->sync_state, 1u, memory_order_seq_cst);
    if (atomic_load_explicit(&h->sync_waiters, memory_order_seq_cst) > 0u)
        h_futex_wake(&h->sync_state, h->manual ? 0x7fffffff : 1);
    if (atomic_load_explicit(&h->gm_waiters, memory_order_seq_cst) > 0u)
        notify_target(WKEY_H(h), h->manual ? 1024 : 1);
}
static void sync_event_reset(Handle *h) {
    if (atomic_load_explicit(&h->sync_closing, memory_order_acquire)) return;
    uint32_t expected = 1u;
    atomic_compare_exchange_strong_explicit(
        &h->sync_state, &expected, 0u, memory_order_seq_cst, memory_order_relaxed);
}
static int sync_sem_release(Handle *h, uint32_t add, uint32_t *prev_out) {
    if ((int32_t)add <= 0 || atomic_load_explicit(&h->sync_closing, memory_order_acquire)) return 0;
    uint32_t max = h->owner;
    uint32_t cur = atomic_load_explicit(&h->sync_state, memory_order_relaxed);
    for (;;) {
        if (cur == SYNC_CLOSING_VAL || cur > max || add > max - cur) return 0;
        if (atomic_compare_exchange_weak_explicit(
                &h->sync_state, &cur, cur + add, memory_order_seq_cst, memory_order_relaxed))
            break;
    }
    if (prev_out) *prev_out = cur;
    if (atomic_load_explicit(&h->sync_waiters, memory_order_seq_cst) > 0u)
        h_futex_wake(&h->sync_state, (int)add);
    if (atomic_load_explicit(&h->gm_waiters, memory_order_seq_cst) > 0u)
        notify_target(WKEY_H(h), (int)add);
    return 1;
}

static int park_wanted(uint64_t deadline, int n_keys);
static void park_self(WaitNode *wn);
static double park_ms(void);
static void park_stuck(int d);
static int park_queued(void);
// RN_THREADLOG=1: where each guest thread blocks. A thread whose waits are all in its own outermost loop could share a worker; one that
// waits deeper cannot without stack switching. rn_thread_census() returns the table as text.
static int tc_on = -1;
int threads_index(struct Thread *t);
typedef struct { uint32_t ra, n; uint64_t us; } WaitSite;
static WaitSite tc_site[MAX_THREADS][6];
static void tc_wait(uint32_t ra, uint64_t us) {
    WaitSite *w = tc_site[threads_index(self) - 1];
    int k = 0;
    while (k < 5 && w[k].n && w[k].ra != ra) k++;             // the last row gathers the rest
    w[k].ra = k < 5 ? ra : 0xffffffffu; w[k].n++; w[k].us += us;
}
// Give up the GIL until one of keys[0..n_keys-1] (or any object if n_keys==0) is notified or deadline (µs, 0=none) passes.
static void wait_change_keys_(uint64_t deadline, const uint64_t *keys, int n_keys, int is_all);
static void wait_change_keys(uint64_t deadline, const uint64_t *keys, int n_keys, int is_all) {
    if (__builtin_expect(tc_on < 0, 0)) tc_on = getenv("RN_THREADLOG") != NULL;
    if (__builtin_expect(!tc_on || !self, 1)) { wait_change_keys_(deadline, keys, n_keys, is_all); return; }
    uint32_t ra = ld(&self->ctx, self->ctx.r[ESP], 4);         // the wait API's return address, or the caller of EnterCriticalSection
    uint64_t t0 = now_us();
    wait_change_keys_(deadline, keys, n_keys, is_all);
    tc_wait(ra, now_us() - t0);
}
static void wait_change_keys_(uint64_t deadline, const uint64_t *keys, int n_keys, int is_all) {
    uint64_t t0 = is_main ? now_us() : 0;
    int par = rn_par && rn_hl_held;      // rn_par: gm is held (the host lock); the wait below releases it
#ifdef __EMSCRIPTEN__
    int par_futex = par;                 // rn_par: park on the node's own futex word, no per-thread condvar in the path
#else
    int par_futex = 0;
#endif
    if (!par) {
        count_hold();
        pthread_mutex_lock(&gm);
    }
    int fg = par && feel_gm_active();
    uint32_t saved_k = fg ? atomic_load_explicit(&gm_holder_k, memory_order_relaxed) : 0;
    uint64_t t_slp0 = fg ? feel_now_ns() : 0;
    WaitNode wn = { wait_tail, NULL, par_futex ? NULL : my_cv(), 0, keys, n_keys, is_all, 0, NULL };
    if (wait_tail) wait_tail->next = &wn;
    else wait_head = &wn;
    wait_tail = &wn;
    if (!par) gil_handoff_locked();
    // A critical section waits inside its API and does not park. It is short, so it does not count as stuck either: that
    // would start a host thread for it. The watchdog covers an owner that is queued.
    int cs = n_keys && keys[0] >> 32 == 2;
    int parkable = par_futex && !cs && park_wanted(deadline, n_keys), stuck = par && !cs && !parkable;
    if (stuck) park_stuck(1);
    if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_idle(1);
    for (;;) {
        if (atomic_load_explicit(&wn.woke, memory_order_acquire)) break;
        if (par_futex) {
#ifdef __EMSCRIPTEN__
            double wait_ms = INFINITY;
            uint64_t now = 0;
            if (deadline) {
                now = now_us();
                if (now >= deadline) break;
                uint64_t step = deadline - now;
                if (step > 1000 && rn_ffwd_on()) step = 1000;  // fast-forward: Presents move the guest clock, look again each ms
                wait_ms = (double)step / 1000.0;
            } else if (n_keys == 0) {
                wait_ms = 100.0;
            } else if (parkable == 1 && !park_queued()) {
                wait_ms = park_ms();        // a short wait keeps its host thread; a longer one gives it back (park_self)
                parkable = 2;
                park_grace(&wn, 1);
            } else if (parkable) {
                park_grace(&wn, 0);
                park_self(&wn);             // does not return when the thread can be resumed from its guest stack
                parkable = 0;
                if (atomic_load_explicit(&wn.woke, memory_order_acquire)) break;
                park_stuck(stuck = 1);
            }
            if (fg) {
                if (saved_k) atomic_store_explicit(&gm_last_k, saved_k, memory_order_relaxed);
                atomic_store_explicit(&gm_holder_k, 0, memory_order_relaxed);
            }
            rn_hl_held = 0;
            pthread_mutex_unlock(&gm);
            host_wait_change((void *)&wn.woke, 0, wait_ms);
            pthread_mutex_lock(&gm);
            rn_hl_held = 1;
            if (fg) atomic_store_explicit(&gm_holder_k, saved_k, memory_order_relaxed);
#endif
            continue;
        }
        if (fg) {
            if (saved_k) atomic_store_explicit(&gm_last_k, saved_k, memory_order_relaxed);
            atomic_store_explicit(&gm_holder_k, 0, memory_order_relaxed);
        }
        if (deadline || n_keys == 0) {
            uint64_t now = deadline ? now_us() : 0;
            if (deadline && now >= deadline) { if (fg) atomic_store_explicit(&gm_holder_k, saved_k, memory_order_relaxed); break; }
            uint64_t step = deadline ? deadline - now : 100000;
            if (deadline && step > 1000 && rn_ffwd_on()) step = 1000;  // fast-forward: Presents move the guest clock, look again each ms
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t ns = (uint64_t)ts.tv_nsec + step * 1000;
            ts.tv_sec += ns / 1000000000ull;
            ts.tv_nsec = ns % 1000000000ull;
            pthread_cond_timedwait(wn.cv, &gm, &ts);
        } else {
            pthread_cond_wait(wn.cv, &gm);
        }
        if (fg) atomic_store_explicit(&gm_holder_k, saved_k, memory_order_relaxed);
    }
    if (fg) {
        uint64_t t_slp1 = feel_now_ns();
        int woke = atomic_load_explicit(&wn.woke, memory_order_relaxed) != 0;
        uint64_t wake_ns = (woke && wn.woke_ns && t_slp1 > wn.woke_ns) ? (t_slp1 - wn.woke_ns) : 0;
        tls_feel_excl_ns += (t_slp1 > t_slp0 ? (t_slp1 - t_slp0) : 0);
        tls_feel_wake_ns += wake_ns;
    }
    if (wn.grace) park_grace(&wn, 0);
    if (stuck) park_stuck(-1);
    if (wn.prev) wn.prev->next = wn.next;
    else wait_head = wn.next;
    if (wn.next) wn.next->prev = wn.prev;
    else wait_tail = wn.prev;
    if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_idle(0);
    if (par) {
        while (self && self->suspended) pthread_cond_wait(&scv, &gm);
        return;
    }
    pthread_mutex_unlock(&gm);
    if (is_main) rn_telem.idle_main_ms += (double)(now_us() - t0) / 1000;   // before the GIL is back: this thread's field
    gil_acquire();
}
static void wait_change(uint64_t deadline) { wait_change_keys(deadline, NULL, 0, 0); }

// For host/net.c: block this guest thread until some object changes state or the deadline (now_us µs, 0 = none).
void host_wait(uint64_t deadline) { wait_change(deadline); }
void host_notify(void) { notify(); }

static uint32_t tid(Ctx *c) { return ld(c, c->fs + 0x24, 4); }

static void teb_init(Ctx *c, uint32_t teb, uint32_t lo, uint32_t hi, uint32_t id) {
    c->fs = teb;
    st(c, teb + 0x00, 0xffffffffu, 4);     // SEH chain end
    st(c, teb + 0x04, hi, 4);
    st(c, teb + 0x08, lo, 4);
    st(c, teb + 0x18, teb, 4);
    st(c, teb + 0x20, PROCESS_ID, 4);
    st(c, teb + 0x24, id, 4);
    st(c, teb + 0x30, PEB_ADDR, 4);
    if (!image_tls_thread(c, teb)) rn_halt(c, "tls: no guest memory for thread %x", id);   // TEB+0x2c (host/images.c)
}
// Thread end, with the GIL: TLS callbacks THREAD_DETACH, then its TLS blocks.
static void thread_detach(Ctx *c) {
    if (!c->halt) nt6_thread_exit(c);         // FLS destructors first (LdrShutdownThread), on an NT 6 profile only
    if (!c->halt) tls_notify(c, 3);
    image_tls_free(c, c->fs);
}

void threads_init(Ctx *c) {
    teb_init(c, TEB_ADDR, STACK_LO, STACK_HI, 0xc);
    is_main = 1;
    loader_init();
    if (rn_par) rn_log("threads: rn_par, guest threads run in parallel (RN_GIL=1 for the GIL)");
    else gil_acquire();     // rn_par: the main thread runs guest code without the host lock, like any thread
    rn_parbench(c);         // RN_PARBENCH only (host/parbench.c)
}

// ---- threads -------------------------------------------------------------------------------
// RN_THREADLOG=1: every pthread start and end with the live count and its peak (guest threads here; the mixer, the
// async check helper and the level prefetch workers declare this in their .c). PTHREAD_POOL_SIZE (build.py) must
// cover the peak plus the proxied main thread.
void rn_threads_live(int d, const char *who) {
    static atomic_int live, peak;
    static int on = -1;
    if (on < 0) on = getenv("RN_THREADLOG") != NULL;
    int n = atomic_fetch_add(&live, d) + d, p = atomic_load(&peak);
    while (n > p && !atomic_compare_exchange_weak(&peak, &p, n)) {}
    if (on) rn_log("threads: %c%s live %d peak %d", d > 0 ? '+' : '-', who, n, n > p ? n : p);
}
#define PARK_KEYS 8                      // the most objects a parked wait may have
static _Thread_local uint32_t wait_born[PARK_KEYS]; // of the wait this thread is in
static _Thread_local const uint32_t *wait_resume_born; // set by unpark for the wait it calls again, which takes it
static __thread int on_carrier;         // host/park.inc: this host thread serves guest threads one after another
static void *run(void *arg) {
    Thread *t = arg;
    self = t;
    gil_acquire();
    Ctx *c = &t->ctx;
    if (__builtin_expect(rn_prof_va_on, 0)) { rn_prof_va_thread_begin(c); rn_prof_va_thread_label(t->start, threads_self_index()); }
    uint32_t args[1] = {t->param};
    if (rn_trace()) rn_log("thread %x starts at %08x", t->id, t->start);
    tls_notify(c, 2);
    t->phase = 1;
    uint32_t r = c->halt ? 0 : call_guest_thread(c, t->start, 1, args);   // rn_par: without the host lock (guest_call)
    t->phase = 2;
    if (c->skipped) rn_halt(c, "thread %x: a return to %08x reached the thread base", t->id, c->ret);
    if (c->halt) rn_stop(c);
    thread_detach(c);
    if (c->halt) rn_stop(c);
    if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_thread_end();
    t->exit_code = r;
    t->state = T_DONE;
    dispatch_thread_exit(t->id);
    notify();
    gil_release();
    if (!on_carrier) rn_threads_live(-1, "guest");
    return NULL;
}
// Threads blocked in a wait on each waitable handle, for PulseEvent: a pulse releases a waiter, or is lost.
static struct { uint32_t h; int n; } blocked[MAX_BLOCKED];
static void blocked_add(uint32_t h, int d) {
    int k, free_k = -1;
    for (k = 0; k < MAX_BLOCKED && blocked[k].h != h; k++) if (free_k < 0 && !blocked[k].n) free_k = k;
    if (k == MAX_BLOCKED) { if (free_k < 0 || d < 0) return; k = free_k; blocked[k].h = h; }
    blocked[k].n += d;
}
static int blocked_on(uint32_t h) { for (int k = 0; k < MAX_BLOCKED; k++) if (blocked[k].h == h && blocked[k].n > 0) return 1; return 0; }
// winmm timer: TIME_PERIODIC (1) or one shot; TIME_CALLBACK_EVENT_SET (0x10), TIME_CALLBACK_EVENT_PULSE (0x20) or a
// TIMECALLBACK. mafia2.exe's frame limiter (0x0058bbbe..0x0058bc1b, Capstone) pulses an auto-reset event it then waits
// on for up to 100 ms.
// A one-shot or killed timer's thread does not end: it parks until a new timeSetEvent re-arms it
// (reuse_timer). Games re-arm one-shot timers from inside the callback, every few milliseconds, and a
// thread start on the web waits for the page's thread, with the GIL held (measured: 16% of the main
// thread's race time waiting for that GIL).
static void timer_loop(Thread *t);
static void *run_timer(void *arg) {
    Thread *t = arg;
    self = t;
    gil_acquire();
    timer_loop(t);
    return NULL;
}
static void timer_loop(Thread *t) {
    Ctx *c = &t->ctx;
    for (;;) {
        uint64_t next = now_us();
        do {
            next += (uint64_t)t->timer_ms * 1000;
            uint64_t tk = WKEY_THR(t);
            while (!t->killed && now_us() < next) wait_change_keys(next, &tk, 1, 0);
            if (t->killed) break;
            if (t->timer_flags & 0x30) {
                Handle *h = get_handle(t->start);
                if (h && h->kind == H_EVENT && (t->timer_flags & 0x10)) { sync_event_signal(h); }
                else if (h && h->kind == H_EVENT) {
                    // PulseEvent: an auto-reset event lets one blocked waiter go (it takes the signal) and stays reset.
                    if (h->manual) { rn_halt(c, "TIME_CALLBACK_EVENT_PULSE on a manual-reset event"); rn_stop(c); }
                    if (atomic_load_explicit(&h->sync_waiters, memory_order_seq_cst) > 0u || blocked_on(t->start))
                        sync_event_signal(h);
                }
            } else {
                uint32_t args[5] = {t->timer_id, 0, t->timer_user, 0, 0};
                t->in_cb = 1;
                call_guest(c, t->start, 5, args);
                t->in_cb = 0;
                if (c->halt) rn_stop(c);
            }
        } while (!t->killed && (t->timer_flags & 1));
        t->timer_id = 0;
        t->state = T_PARKED;
        uint64_t tk = WKEY_THR(t);
        while (t->state == T_PARKED) wait_change_keys(0, &tk, 1, 0);
    }
}
static void start_fn(Thread *t, void *(*fn)(void *)) {
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, getenv("RN_LOWMEM") ? (2u << 20) : (16u << 20));   // lifted guest calls are host calls; 2 MB on lowmem/compact profile
    t->state = T_RUNNING;
    rn_threads_live(1, t->is_timer ? "timer" : "guest");     // before: a short thread may end before pthread_create returns
    int err = pthread_create(&t->pt, &a, fn, t);
    pthread_attr_destroy(&a);
    if (err) { fprintf(stderr, "pthread_create failed\n"); exit(1); }
    pthread_detach(t->pt);
}
static int park_start(Thread *t, int mode);
enum { PM_ATTACHED, PM_FRESH, PM_SNAP, PM_PARKED };
static void start(Thread *t) { if (!park_start(t, PM_FRESH)) start_fn(t, run); }
static Thread *thread_of(uint32_t h) {
    Handle *x = get_handle(h);
    return x && x->kind == H_THREAD ? x->thread : NULL;
}

static uint32_t next_tid = 0x10;
static uint32_t alloc_tid(void) {
    for (;;) {
        uint32_t id = next_tid;
        next_tid += 4;
        if (next_tid < 0x10) next_tid = 0x10;
        if (id == 0xc) continue;
        int used = 0;
        for (int k = 0; k < nthreads; k++) if (threads[k] && threads[k]->id == id) { used = 1; break; }
        if (!used) return id;
    }
}

static int snap_restored;                 // a snapshot was loaded: log thread creation (stack reuse audit)
static Thread *new_thread(Ctx *c, uint32_t size) {
    uint32_t reserve = size > 0x100000 ? size : 0x100000;
    Thread *t = NULL;
    for (int k = 0; k < nthreads; k++) {
        Thread *cand = threads[k];
        if (!cand->is_timer && cand->state == T_DONE && cand->refs == 0 && cand->stack_size >= reserve) {
            t = cand;
            break;
        }
    }
    if (t) {
        threads_reused_cnt++;
        uint32_t stack_base = t->stack_base, stack_size = t->stack_size, teb = t->teb;
        memset(t, 0, sizeof *t);
        t->stack_base = stack_base; t->stack_size = stack_size; t->teb = teb;
        memset(G(teb), 0, 0x1000);
        memset(G(stack_base), 0, stack_size);
    } else {
        for (int k = 0; k < nthreads; k++) {
            Thread *cand = threads[k];
            if (!cand->is_timer && cand->state == T_DONE && cand->refs == 0) { t = cand; break; }
        }
        if (t) {
            uint32_t stack = virtual_reserve(c, reserve);
            if (!stack) { set_error(c, 8); return NULL; }
            uint32_t old_stack = t->stack_base, teb = t->teb;
            virtual_free(old_stack);
            threads_reused_cnt++;
            memset(t, 0, sizeof *t);
            t->stack_base = stack; t->stack_size = reserve; t->teb = teb;
            memset(G(teb), 0, 0x1000);
        } else {
            if (nthreads == MAX_THREADS) { rn_halt(c, "too many threads"); return NULL; }
            t = calloc(1, sizeof *t);
            if (!t) { set_error(c, 8); return NULL; }
            uint32_t stack = virtual_reserve(c, reserve), teb = guest_alloc(0x1000);
            if (!stack || !teb) {
                if (stack) virtual_free(stack);
                if (teb) guest_free(teb);
                set_error(c, 8); free(t); return NULL;
            }
            t->stack_base = stack; t->stack_size = reserve; t->teb = teb;
            threads[nthreads++] = t;
        }
    }
    t->ctx = *c;                      // same memory; fresh registers below
    memset(t->ctx.r, 0, sizeof t->ctx.r);
    t->ctx.halt = t->ctx.uw = t->ctx.skipped = 0; t->ctx.cf = t->ctx.zf = t->ctx.sf = t->ctx.of = t->ctx.pf = t->ctx.df = t->ctx.af = 0;
    finit(&t->ctx);
    t->ctx.fcw = 0x27f;
    t->id = alloc_tid();
    teb_init(&t->ctx, t->teb, t->stack_base, t->stack_base + t->stack_size, t->id);
    t->stack_top = t->stack_base + t->stack_size - 16;
    t->ctx.r[ESP] = t->stack_top;
    if (snap_restored) rn_log("snap: new thread %x after restore: stack %08x+%x, teb %08x", t->id, t->stack_base, t->stack_size, t->teb);
    return t;
}
// A new timer takes a parked timer thread (its stack and TEB too); timeSetEvent_ wakes it.
static Thread *reuse_timer(void) {
    for (int k = 0; k < nthreads; k++) {
        Thread *t = threads[k];
        if (!t->is_timer || t->state != T_PARKED) continue;
        memset(t->ctx.r, 0, sizeof t->ctx.r);
        t->ctx.halt = t->ctx.uw = t->ctx.skipped = 0; t->ctx.cf = t->ctx.zf = t->ctx.sf = t->ctx.of = t->ctx.pf = t->ctx.df = t->ctx.af = 0;
        finit(&t->ctx);
        t->ctx.fcw = 0x27f;
        t->ctx.r[ESP] = t->stack_top;
        t->state = T_RUNNING; t->killed = 0;
        return t;
    }
    return NULL;
}
static uint32_t CreateThread_(Ctx *c) {
    uint32_t size = ARG(1), entry = ARG(2), param = ARG(3), flags = ARG(4), out = ARG(5);
    Thread *t = new_thread(c, size);
    if (!t) return 0;
    t->start = entry; t->param = param;
    t->handle = new_handle(H_THREAD);
    if (!t->handle) { t->state = T_DONE; set_error(c, 8); return 0; }
    get_handle(t->handle)->thread = t;
    t->refs = 1;
    if (out) st(c, out, t->id, 4);
    rn_log("CreateThread %08x(%08x) -> thread %x%s", entry, param, t->id, (flags & 4) ? " suspended" : "");
    if (flags & 4) t->suspended = 1;
    else start(t);
    return t->handle;
}
static uint32_t ResumeThread_(Ctx *c) {
    Thread *t = thread_of(ARG(0));
    if (!t) { rn_halt(c, "ResumeThread on handle %08x", ARG(0)); return 0xffffffffu; }
    gm_lock();
    uint32_t prev = (uint32_t)t->suspended;
    if (t->suspended) t->suspended--;
    gm_unlock();
    if (prev == 1 && t->state == T_NEW) start(t);
    else if (prev == 1) notify();
    return prev;
}
// The caller holds the GIL, so the target is not running guest code; it parks at its next GIL turn.
static uint32_t SuspendThread_(Ctx *c) {
    Thread *t = thread_of(ARG(0));
    if (!t) { set_error(c, 6); return 0xffffffffu; }
    gm_lock();
    uint32_t prev = (uint32_t)t->suspended++;
    gm_unlock();
    return prev;
}
static uint32_t GetExitCodeThread_(Ctx *c) {
    Thread *t = thread_of(ARG(0));
    if (!t) { set_error(c, 6); return 0; }
    st(c, ARG(1), t->state == T_DONE ? t->exit_code : 259, 4);    // STILL_ACTIVE
    return 1;
}
// msvcrt _endthreadex 0x10803852 (AfxEndThread, the end of the sound thread proc 0x10303360). Lifted frames hold no state.
static void park_exit(void);
static uint32_t ExitThread_(Ctx *c) {
    if (!self || self->is_timer) { rn_halt(c, "ExitThread(%u) on the main or a timer thread", ARG(0)); return 0; }
    self->exit_code = ARG(0);
    thread_detach(c);
    if (c->halt) rn_stop(c);
    self->state = T_DONE;
    dispatch_thread_exit(self->id);
    notify();
    gil_release();
    if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_thread_end();
    park_exit();                            // a carrier takes its next guest thread
    rn_threads_live(-1, "guest");
    pthread_exit(NULL);
}
static uint32_t TerminateThread_(Ctx *c) { rn_halt(c, "TerminateThread(%08x)", ARG(0)); return 0; }
static uint32_t GetCurrentThreadId_(Ctx *c) { return tid(c); }

static uint32_t next_timer_id = 1;
static uint32_t timeSetEvent_(Ctx *c) {
    uint32_t ms = ARG(0), cb = ARG(2), user = ARG(3), flags = ARG(4);
    if ((flags & ~0x131u) || (flags & 0x30) == 0x30) { rn_halt(c, "timeSetEvent flags %08x", flags); return 0; }
    Thread *t = reuse_timer(), *parked = t;
    if (!t) t = new_thread(c, 0);
    if (!t) return 0;
    t->timer_ms = ms ? ms : 1; t->timer_flags = flags; t->timer_user = user; t->start = cb;
    t->is_timer = 1;
    uint32_t id = next_timer_id++;
    if (!id) id = next_timer_id++;
    t->timer_id = id;
    if (rn_trace()) rn_log("timeSetEvent %u ms -> %s %08x", ms, (flags & 0x10) ? "event" : "callback", cb);
    if (parked) notify_target(WKEY_THR(t), 1);
    else start_fn(t, run_timer);
    return t->timer_id;
}
static uint32_t timeKillEvent_(Ctx *c) {
    uint32_t id = ARG(0);
    if (!id) return 97;   // TIMERR_NOCANDO
    for (int k = 0; k < nthreads; k++)
        if (threads[k]->state != T_PARKED && threads[k]->timer_id && threads[k]->timer_id == id) {
            threads[k]->killed = 1; threads[k]->timer_id = 0; notify_target(WKEY_THR(threads[k]), 1); return 0;
        }
    return 97;   // TIMERR_NOCANDO
}

// Pseudo handles of this process/thread duplicate into a real handle.
// DuplicateHandle(srcProcess, src, dstProcess, *out, access, inherit, options) within this process. A real handle gets a
// second value for the same object (Galaxy.dll 0x10e68cf6 duplicates the semaphore it created at 0x10e64ad0, options
// DUPLICATE_SAME_ACCESS; Capstone, tools/recomp/calls_at.py). The thread pseudo-handle becomes a real thread handle.
static uint32_t DuplicateHandle_(Ctx *c) {
    uint32_t src = ARG(1), out = ARG(3);
    if (ARG(0) != 0xffffffffu || ARG(2) != 0xffffffffu) { rn_halt(c, "DuplicateHandle across processes"); return 0; }
    if (src != 0xfffffffeu && src != 0xffffffffu) {
        Handle *s = get_handle(src);
        if (!s) { set_error(c, 6); return 0; }
        if (ARG(6) & 1) { rn_halt(c, "DuplicateHandle(DUPLICATE_CLOSE_SOURCE)"); return 0; }
        if (s->kind != H_EVENT && s->kind != H_MUTEX && s->kind != H_SEMAPHORE && s->kind != H_THREAD && s->kind != H_FILE) {
            rn_halt(c, "DuplicateHandle of handle %08x (kind %d)", src, s->kind);
            return 0;
        }
        uint32_t d = dup_handle(src);
        if (!d) { set_error(c, 8); return 0; }
        if (out) st(c, out, d, 4);
        return 1;
    }
    uint32_t h = new_handle(H_THREAD);
    if (!h) { set_error(c, 8); return 0; }
    if (src == 0xfffffffeu)
        for (int k = 0; k < nthreads; k++)
            if (threads[k]->id == tid(c)) { get_handle(h)->thread = threads[k]; threads[k]->refs++; break; }
    if (out) st(c, out, h, 4);
    return 1;
}

// ---- waitable timers -------------------------------------------------------------------------------
// A timer is signaled once its due time (now_us clock) passes. A synchronization timer (bManualReset FALSE) is reset by
// the wait it satisfies; a periodic one is then due again `period` ms after its previous due time. Galaxy.dll's asio
// uses one auto-reset timer: CreateWaitableTimerA(0, FALSE, 0) and SetWaitableTimer at 0x11166627 (due 1 = an absolute
// time long past, period 1 ms) to wake its timer thread (Capstone, tools/recomp/calls_at.py).
static struct { uint32_t h; uint64_t due; uint32_t period; } timers[MAX_TIMERS];      // due: 0 = not armed
static int timer_slot(uint32_t h) {
    for (int k = 0; k < MAX_TIMERS; k++) if (timers[k].h == h) return k;
    return -1;
}
static int timer_take(uint32_t hv, Handle *h) {
    int k = timer_slot(hv);
    uint64_t now = now_us();
    if (k >= 0 && timers[k].due && now >= timers[k].due) {
        h->signaled = 1;
        if (timers[k].period) { timers[k].due += (uint64_t)timers[k].period * 1000; if (timers[k].due <= now) timers[k].due = now + 1; }
        else timers[k].due = 0;
    }
    if (!h->signaled) return 0;
    if (!h->manual) h->signaled = 0;
    return 1;
}
// The earliest due time among the waited handles caps the wait: nothing else would wake a waiter when a timer fires.
static uint64_t timer_cap(uint64_t dl, uint32_t hv) {
    Handle *h = get_handle(hv);
    int k = h && h->kind == H_TIMER ? timer_slot(hv) : -1;
    if (k < 0 || !timers[k].due) return dl;
    return dl && dl < timers[k].due ? dl : timers[k].due;
}
static uint32_t create_timer(Ctx *c, uint32_t manual, uint32_t name) {
    if (name) { rn_halt(c, "CreateWaitableTimer with a name"); return 0; }
    int k = timer_slot(0);
    if (k < 0) { set_error(c, 8); return 0; }                   // ERROR_NOT_ENOUGH_MEMORY
    uint32_t h = new_handle(H_TIMER);
    if (!h) { set_error(c, 8); return 0; }
    get_handle(h)->manual = manual != 0;
    timers[k].h = h; timers[k].due = 0; timers[k].period = 0;
    set_error(c, 0);
    return h;
}
static uint32_t CreateWaitableTimerA_(Ctx *c) { return create_timer(c, ARG(1), ARG(2)); }
static uint32_t CreateWaitableTimerW_(Ctx *c) { return create_timer(c, ARG(1), ARG(2)); }
// SetWaitableTimer(h, *due, period, completion routine, arg, resume): due < 0 is relative (100 ns units), due >= 0 an
// absolute UTC FILETIME. Setting a timer cancels it and resets its signal.
static uint32_t SetWaitableTimer_(Ctx *c) {
    uint32_t hv = ARG(0);
    Handle *h = get_handle(hv);
    int k = h && h->kind == H_TIMER ? timer_slot(hv) : -1;
    if (k < 0) { set_error(c, 6); return 0; }
    if (ARG(3)) { rn_halt(c, "SetWaitableTimer with a completion routine"); return 0; }
    int64_t due = (int64_t)ld64(c, ARG(1));
    uint64_t now = now_us(), wait_us;
    if (due < 0) wait_us = (uint64_t)(-due) / 10;
    else {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        int64_t ft = (int64_t)ts.tv_sec * 10000000 + ts.tv_nsec / 100 + 116444736000000000ll;
        wait_us = due > ft ? (uint64_t)(due - ft) / 10 : 0;
    }
    h->signaled = 0;
    timers[k].due = now + wait_us + 1;
    timers[k].period = ARG(2);
    notify();
    set_error(c, 0);
    return 1;
}
static uint32_t CancelWaitableTimer_(Ctx *c) {
    int k = timer_slot(ARG(0));
    if (k < 0) { set_error(c, 6); return 0; }
    timers[k].due = 0;
    return 1;
}

// ---- I/O completion ports ---------------------------------------------------------------------------
// A port is a FIFO of packets {bytes, key, OVERLAPPED*, error}. PostQueuedCompletionStatus queues one; I/O on an
// associated handle would queue one per completion (no overlapped I/O completes here yet: every socket call fails
// before it is pending). Galaxy.dll's asio creates its port with CreateIoCompletionPort(INVALID_HANDLE_VALUE, 0, 0, n)
// at 0x1115e352, associates handles at 0x111af78d (port at [ecx+0x14], key 0) and dequeues at 0x11166719.
static uint64_t deadline_of(uint32_t ms);
#define PORT_Q 1024
typedef struct { uint32_t bytes, key, ov, err; } Packet;
static struct { uint32_t h; Packet q[PORT_Q]; unsigned head, tail; } *ports[MAX_PORTS];
static struct { uint32_t file, port, key; } assoc[MAX_ASSOC];
static int port_slot(uint32_t h) {
    Handle *x = get_handle(h);
    if (!x || x->kind != H_IOCP) return -1;
    for (int k = 0; k < MAX_PORTS; k++) if (ports[k] && ports[k]->h == h) return k;
    return -1;
}
static uint32_t CreateIoCompletionPort_(Ctx *c) {
    uint32_t file = ARG(0), existing = ARG(1), key = ARG(2);
    if (file == 0xffffffffu) {
        if (existing) { set_error(c, 87); return 0; }           // ERROR_INVALID_PARAMETER
        int k = 0;
        while (k < MAX_PORTS && ports[k]) k++;
        if (k == MAX_PORTS) { set_error(c, 8); return 0; }
        uint32_t h = new_handle(H_IOCP);
        if (!h) { set_error(c, 8); return 0; }
        ports[k] = calloc(1, sizeof *ports[k]);
        if (!ports[k]) { set_error(c, 8); return 0; }
        ports[k]->h = h;
        set_error(c, 0);
        return h;
    }
    if (port_slot(existing) < 0) { rn_halt(c, "CreateIoCompletionPort(%08x) creating a port for a handle", file); return 0; }
    for (int k = 0; k < MAX_ASSOC; k++)
        if (assoc[k].file == file) { set_error(c, 87); return 0; }   // one port per handle, as Windows
    for (int k = 0; k < MAX_ASSOC; k++)
        if (!assoc[k].file) { assoc[k].file = file; assoc[k].port = existing; assoc[k].key = key; set_error(c, 0); return existing; }
    set_error(c, 8);
    return 0;
}
static uint32_t PostQueuedCompletionStatus_(Ctx *c) {
    int k = port_slot(ARG(0));
    if (k < 0) { set_error(c, 6); return 0; }
    if (ports[k]->tail - ports[k]->head == PORT_Q) { rn_halt(c, "completion port %08x full", ARG(0)); return 0; }
    ports[k]->q[ports[k]->tail++ % PORT_Q] = (Packet){ARG(1), ARG(2), ARG(3), 0};
    notify_target(WKEY_H(get_handle(ARG(0))), 1);
    return 1;
}
// GetQueuedCompletionStatus(port, *bytes, *key, **ov, ms): a dequeued packet with an error returns FALSE with *ov set
// and that error; a timeout returns FALSE, *ov = NULL, WAIT_TIMEOUT.
static uint32_t GetQueuedCompletionStatus_(Ctx *c) {
    uint32_t ms = ARG(4);
    uint64_t dl = deadline_of(ms);
    for (;;) {
        int k = port_slot(ARG(0));
        if (k < 0) { set_error(c, 6); return 0; }
        if (ports[k]->head != ports[k]->tail) {
            Packet p = ports[k]->q[ports[k]->head++ % PORT_Q];
            st(c, ARG(1), p.bytes, 4); st(c, ARG(2), p.key, 4); st(c, ARG(3), p.ov, 4);
            if (p.err) { set_error(c, p.err); return 0; }
            return 1;
        }
        if (ms == 0 || (dl && now_us() >= dl)) { st(c, ARG(3), 0, 4); set_error(c, 258); return 0; }
        if (ms == INFINITE && nthreads == 0) { rn_halt(c, "GetQueuedCompletionStatus(INFINITE) with no other thread"); return 0; }
        uint64_t pk = WKEY_H(get_handle(ARG(0)));
        wait_change_keys(dl, &pk, 1, 0);
    }
}
void threads_close_port(uint32_t h) {
    for (int k = 0; k < MAX_PORTS; k++) if (ports[k] && ports[k]->h == h) { free(ports[k]); ports[k] = NULL; }
    for (int k = 0; k < MAX_ASSOC; k++) if (assoc[k].port == h || assoc[k].file == h) assoc[k].file = assoc[k].port = 0;
    for (int k = 0; k < MAX_TIMERS; k++) if (timers[k].h == h) timers[k].h = 0;
}

// ---- waits ---------------------------------------------------------------------------------
// 1 = signaled (and consumed for auto-reset events and mutexes), 0 = not yet, -1 = not waitable.
static int try_take(Ctx *c, uint32_t hv) {
    Handle *h = get_handle(hv);
    if (!h) return -1;
    switch (h->kind) {
    case H_EVENT:
    case H_SEMAPHORE:
        return sync_try_take(h);
    case H_MUTEX:
        if (h->count && h->owner != tid(c)) return 0;
        h->owner = tid(c);
        h->count++;
        return 1;
    case H_THREAD:
        return h->thread ? h->thread->state == T_DONE : -1;
    case H_TIMER:
        return timer_take(hv, h);
    }
    return -1;
}
static uint64_t deadline_of(uint32_t ms) { return ms == INFINITE ? 0 : now_us() + (uint64_t)ms * 1000 + (ms == 0); }

// A handle closed during a wait on it. Windows keeps the object for whoever waits, so the wait goes on: to its timeout, or until the
// process ends. The achievements thread does this at every Exit Game: it waits for ever (0x1878070) on the event that the module's
// destructor closes (0x187ae2f). Answering WAIT_FAILED instead would send it on through an object that is being destroyed.
uint32_t handle_birth(uint32_t h);
static uint32_t wait_orphan(uint64_t dl) {
    static _Atomic int said;
    if (!atomic_exchange(&said, 1)) rn_log("threads: a handle was closed under a thread that waits on it; it sleeps on, as on Windows");
    for (uint64_t never = 3ULL << 32; !dl || now_us() < dl;) wait_change_keys(dl, &never, 1, 0);
    return WAIT_TIMEOUT;
}
static uint32_t wait_single_gm(Ctx *c, uint32_t h, uint32_t ms) {
    uint64_t dl = deadline_of(ms);
    const uint32_t *was = wait_resume_born;       // a parked thread goes on with this wait (host/park.inc unpark)
    wait_resume_born = NULL;
    uint32_t born = wait_born[0] = was ? was[0] : handle_birth(h);
    if (was && handle_birth(h) != born) return wait_orphan(dl);
    for (;;) {
        int r = born ? try_take(c, h) : -1;
        // No such handle: Windows returns WAIT_FAILED with ERROR_INVALID_HANDLE. MP2 sndmfc's voice setup (loop 0x10605670 ->
        // 0x10607e00) waits on its mutex 0x106178ac before CreateMutexA at 0x1060571a creates it, and goes on.
        if (!born) { static int n; if (n++ < 5) rn_log("WaitForSingleObject on closed handle %08x -> WAIT_FAILED (as Windows)", h); set_error(c, 6); return 0xffffffffu; }
        if (r < 0) { rn_halt(c, "WaitForSingleObject on handle %08x", h); return 0; }       // a kind of object the host cannot wait on
        if (r) return 0;
        if (ms == 0 || (dl && now_us() >= dl)) return WAIT_TIMEOUT;
        uint64_t cap = timer_cap(dl, h);
        if (ms == INFINITE && nthreads == 0 && !cap) { rn_halt(c, "WaitForSingleObject(INFINITE) with no other thread"); return 0; }
        Handle *hp = get_handle(h);
        int is_sync = hp && (hp->kind == H_EVENT || hp->kind == H_SEMAPHORE);
        if (is_sync) {
            atomic_fetch_add_explicit(&hp->gm_waiters, 1u, memory_order_seq_cst);
            if (sync_ready(hp)) {
                atomic_fetch_sub_explicit(&hp->gm_waiters, 1u, memory_order_relaxed);
                continue;
            }
        }
        uint64_t hk = WKEY_H(hp);
        blocked_add(h, 1);
        wait_change_keys(cap, &hk, 1, 0);
        blocked_add(h, -1);
        if (handle_birth(h) != born) return wait_orphan(dl);        // before the counter below: it may be another object's by now
        if (is_sync) atomic_fetch_sub_explicit(&hp->gm_waiters, 1u, memory_order_relaxed);
    }
}

static uint32_t WaitForSingleObject_(Ctx *c) {
    win32_clock_sync();
    uint32_t hv = ARG(0), ms = ARG(1);
    if (rn_par && !rn_hl_held) {
        Handle *h = get_handle(hv);
        int kind = h ? h->kind : H_FREE;
        if (!wait_resume_born && h && (kind == H_EVENT || kind == H_SEMAPHORE) &&
            !atomic_load_explicit(&h->sync_closing, memory_order_acquire)) {
            if (sync_try_take(h)) return 0;
            if (ms == 0) return WAIT_TIMEOUT;
            uint64_t dl = deadline_of(ms);
            if (__builtin_expect(tc_on < 0, 0)) tc_on = getenv("RN_THREADLOG") != NULL;
            if (!park_wanted(dl, 1) && !(tc_on && self) && !feel_gm_active()) {
                if (ms == INFINITE && __atomic_load_n(&nthreads, __ATOMIC_RELAXED) == 0) {
                    dispatch_set_in(1);
                    gil_acquire();
                    rn_halt(c, "WaitForSingleObject(INFINITE) with no other thread");
                    gil_release();
                    dispatch_set_in(0);
                    return 0;
                }
                uint32_t gen = atomic_load_explicit(&h->sync_gen, memory_order_acquire);
                atomic_fetch_add_explicit(&h->sync_waiters, 1u, memory_order_seq_cst);
                if (atomic_load_explicit(&h->sync_closing, memory_order_seq_cst) ||
                    atomic_load_explicit(&h->sync_gen, memory_order_acquire) != gen || h->kind != kind) {
                    atomic_fetch_sub_explicit(&h->sync_waiters, 1u, memory_order_acq_rel);
                    set_error(c, 6);
                    return 0xffffffffu;
                }
                uint64_t t0 = is_main ? now_us() : 0;
                if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_idle(1);
                uint32_t res = 0;
                int closed = 0;
                for (;;) {
                    // Snapshot-quiesce Dekker barrier: clear busy.in=0 (seq_cst) before checking rn_snap_stop
                    // so we never consume sync_state while threads_quiesced() considers this thread restartable.
                    dispatch_set_in(0);
                    if (__builtin_expect(rn_snap_stop, 0)) {
                        dispatch_set_in(1);
                        snap_hold();
                        continue;
                    }
                    if (sync_try_take(h)) { res = 0; break; }
                    if (atomic_load_explicit(&h->sync_closing, memory_order_acquire) ||
                        atomic_load_explicit(&h->sync_gen, memory_order_acquire) != gen || h->kind != kind) { closed = 1; break; }
                    uint64_t now = dl ? now_us() : 0;
                    if (dl && now >= dl) { res = WAIT_TIMEOUT; break; }
                    uint64_t step = dl ? dl - now : 0;
                    if (dl && step > 1000 && rn_ffwd_on()) step = 1000;
                    dispatch_set_in(1);
                    if (__builtin_expect(rn_snap_stop, 0)) { snap_hold(); continue; }
                    h_futex_wait(&h->sync_state, 0u, step, dl != 0);
                }
                atomic_fetch_sub_explicit(&h->sync_waiters, 1u, memory_order_acq_rel);      // the slot may be another object's from here on
                if (closed) {
                    dispatch_set_in(1);
                    gil_acquire();
                    res = wait_orphan(dl);
                    gil_release();
                    dispatch_set_in(0);
                }
                if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_idle(0);
                if (is_main) rn_telem.idle_main_ms += (double)(now_us() - t0) / 1000;
                if (self && __atomic_load_n(&self->suspended, __ATOMIC_ACQUIRE)) { par_lock(); par_unlock(); }
                return res;
            }
        }
        dispatch_set_in(1);
        gil_acquire();
        uint32_t r = wait_single_gm(c, hv, ms);
        gil_release();
        dispatch_set_in(0);
        return r;
    }
    return wait_single_gm(c, hv, ms);
}
// try_take without taking: 1 = a wait would be satisfied now.
static int ready(Ctx *c, uint32_t hv) {
    Handle *h = get_handle(hv);
    if (!h) return -1;
    switch (h->kind) {
    case H_EVENT:
    case H_SEMAPHORE: return sync_ready(h);
    case H_MUTEX: return !h->count || h->owner == tid(c);
    case H_THREAD: return h->thread ? h->thread->state == T_DONE : -1;
    case H_TIMER: { int k = timer_slot(hv); return h->signaled || (k >= 0 && timers[k].due && now_us() >= timers[k].due); }
    }
    return -1;
}
// Roll back a partial WaitForMultipleObjects(bWaitAll=TRUE) take if a lock-free WaitForSingleObject
// consumed one of the remaining event/semaphore handles concurrently.
static void untake(uint32_t hv) {
    Handle *h = get_handle(hv);
    if (!h) return;
    switch (h->kind) {
    case H_EVENT:
        if (!h->manual) sync_event_signal(h);
        break;
    case H_SEMAPHORE:
        sync_sem_release(h, 1u, NULL);
        break;
    case H_MUTEX:
        if (h->count && !--h->count) h->owner = 0;
        break;
    case H_TIMER:
        if (!h->manual) h->signaled = 1;
        break;
    }
}
// Wait-all takes nothing until every object is ready, then takes them all (we hold the GIL or the host lock). Its
// waiters are not counted for PulseEvent: a pulse they could not consume would leave the event signaled.
uint32_t threads_wait(Ctx *c, uint32_t n, uint32_t arr, int all, uint32_t ms, int (*msg)(void)) {
    uint64_t dl = deadline_of(ms);
    if (all) {                                                  // Windows refuses one object twice
        int bad = n > 64 || (!n && !msg);
        for (uint32_t k = 1; k < n && !bad; k++) {
            Handle *h = get_handle(ld(c, arr + 4 * k, 4));
            for (uint32_t j = 0; h && j < k; j++) if (get_handle(ld(c, arr + 4 * j, 4)) == h) bad = 1;
        }
        if (bad) { set_error(c, 87); return 0xffffffffu; }      // ERROR_INVALID_PARAMETER, WAIT_FAILED
    }
    uint32_t born[64];
    const uint32_t *was = wait_resume_born;       // as in wait_single_gm; a parked wait has at most PARK_KEYS objects
    wait_resume_born = NULL;
    if (was) memcpy(born, was, n * sizeof *born);
    else for (uint32_t k = 0; k < n && k < 64; k++)
        if (!(born[k] = handle_birth(ld(c, arr + 4 * k, 4)))) { set_error(c, 6); return 0xffffffffu; }      // no such handle: ERROR_INVALID_HANDLE, WAIT_FAILED
    memcpy(wait_born, born, (n < PARK_KEYS ? n : PARK_KEYS) * sizeof *born);
    for (;;) {
        uint32_t taken = 0;
        // A member closed during the wait never signals (wait_orphan above), and what lives in its slot now is not ours: counting that
        // one as ready spins here with the host lock held.
        uint64_t gone = 0;
        for (uint32_t k = 0; k < n && k < 64; k++) if (handle_birth(ld(c, arr + 4 * k, 4)) != born[k]) gone |= 1ull << k;
        if (gone && all) return wait_orphan(dl);
#define GONE(k) ((k) < 64 && (gone >> (k) & 1))
        for (uint32_t k = 0; k < n; k++) {
            uint32_t h = ld(c, arr + 4 * k, 4);
            if (GONE(k)) continue;
            int r = all ? ready(c, h) : try_take(c, h);
            if (r < 0) { rn_halt(c, "WaitForMultipleObjects on handle %08x", h); return 0; }
            if (r && !all) return k;
            taken += r != 0;
        }
        if (all && taken == n && (!msg || msg())) {
            int ok = 1;
            for (uint32_t k = 0; k < n; k++) {
                if (!try_take(c, ld(c, arr + 4 * k, 4))) {
                    for (uint32_t j = 0; j < k; j++) untake(ld(c, arr + 4 * j, 4));
                    ok = 0;
                    break;
                }
            }
            if (ok) return 0;
            continue;
        }
        if (!all && msg && msg()) return n;
        if (ms == 0 || (dl && now_us() >= dl)) return WAIT_TIMEOUT;
        uint64_t cap = dl;
        for (uint32_t k = 0; k < n; k++)
            if (!GONE(k) && (!all || !ready(c, ld(c, arr + 4 * k, 4)))) cap = timer_cap(cap, ld(c, arr + 4 * k, 4));
        if (msg) { uint64_t slice = now_us() + 1000; if (!cap || slice < cap) cap = slice; }    // input arrives unannounced
        else if (all && ms == INFINITE && nthreads == 0 && !cap) { rn_halt(c, "WaitForMultipleObjects(all, INFINITE) with no other thread"); return 0; }
        uint64_t hks[64];
        Handle *sync_hs[64];
        uint32_t sync_at[64];
        int nk = 0, ns = 0;
        for (uint32_t k = 0; k < n && k < 64; k++) {
            Handle *hp = GONE(k) ? NULL : get_handle(ld(c, arr + 4 * k, 4));
            if (hp) {
                hks[nk++] = WKEY_H(hp);
                if (hp->kind == H_EVENT || hp->kind == H_SEMAPHORE) {
                    atomic_fetch_add_explicit(&hp->gm_waiters, 1u, memory_order_seq_cst);
                    sync_at[ns] = k; sync_hs[ns++] = hp;
                }
            }
        }
        // Re-check after seq_cst gm_waiters++ so lock-free SetEvent/ReleaseSemaphore cannot lose a wakeup.
        int recheck = 0;
        if (ns > 0) {
            if (all) {
                uint32_t rdy = 0;
                for (uint32_t k = 0; k < n; k++) rdy += ready(c, ld(c, arr + 4 * k, 4)) > 0;
                if (rdy == n && (!msg || msg())) recheck = 1;
            } else {
                for (int k = 0; k < ns; k++) if (sync_ready(sync_hs[k])) { recheck = 1; break; }
            }
        }
        if (!recheck) {
            for (uint32_t k = 0; k < n && !all; k++) if (!GONE(k)) blocked_add(ld(c, arr + 4 * k, 4), 1);
            wait_change_keys(cap, hks, nk, all);
            for (uint32_t k = 0; k < n && !all; k++) if (!GONE(k)) blocked_add(ld(c, arr + 4 * k, 4), -1);
        }
        for (int k = 0; k < ns; k++)
            if (handle_birth(ld(c, arr + 4 * sync_at[k], 4)) == born[sync_at[k]]) atomic_fetch_sub_explicit(&sync_hs[k]->gm_waiters, 1u, memory_order_relaxed);
    }
#undef GONE
}
static uint32_t WaitForMultipleObjects_(Ctx *c) { win32_clock_sync(); return threads_wait(c, ARG(0), ARG(1), ARG(2) != 0, ARG(3), NULL); }
static uint32_t Sleep_(Ctx *c) {
    win32_clock_sync();
    uint32_t ms = ARG(0);
    uint64_t t0 = is_main ? now_us() : 0;
    int rn_vclock(void); void rn_vclock_add(uint64_t);
    uint32_t park = 0;
    if (!ms && c && !rn_vclock() && !rn_ffwd_on()) park = yield_backoff(ld(c, c->r[ESP], 4));
    int stuck = rn_hl_held && (ms || park);
    if (stuck) park_stuck(1);
    gil_release();
    if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_idle(1);
    if (rn_vclock()) { rn_vclock_add((uint64_t)ms * 1000); sched_yield(); }   // RN_VCLOCK: virtual time passes, no real sleep
#ifdef __EMSCRIPTEN__
    else if (ms && ms <= 2 && !rn_ffwd_on() && host_coarse_timer()) host_park_us(ms * 1000);
#endif
    else if (ms && rn_ffwd_on())                // RN_FFWD_UNTIL_S: until ms of guest time passed, in slices of 1 ms or less
        for (uint64_t dl = now_us() + (uint64_t)ms * 1000, t; (t = now_us()) < dl;) {
            struct timespec ts = {0, (long)(dl - t < 1000 ? dl - t : 1000) * 1000L};
            nanosleep(&ts, NULL);
        }
    else if (ms) { struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L}; nanosleep(&ts, NULL); }
    else if (park) host_nap(park);
    else sched_yield();
    if (__builtin_expect(rn_prof_va_on, 0)) rn_prof_va_idle(0);
    if (is_main) rn_telem.idle_main_ms += (double)(now_us() - t0) / 1000;
    gil_acquire();
    if (stuck) park_stuck(-1);
    return 0;
}
static uint32_t SleepEx_(Ctx *c) { Sleep_(c); return 0; }

// Named events, mutexes and semaphores live in this process only: the first Create of a name creates it, a later Create
// of the same name returns it with ERROR_ALREADY_EXISTS, Open finds it (or fails with ERROR_FILE_NOT_FOUND).
static struct { char name[128]; uint32_t h; int kind; } named[MAX_NAMED];
static uint32_t named_find(const char *name, int kind) {
    for (int k = 0; k < MAX_NAMED; k++) if (named[k].h && named[k].kind == kind && !strcmp(named[k].name, name)) return named[k].h;
    return 0;
}
static void named_add(const char *name, int kind, uint32_t h) {
    for (int k = 0; k < MAX_NAMED; k++)
        if (!named[k].h) { snprintf(named[k].name, sizeof named[k].name, "%s", name); named[k].h = h; named[k].kind = kind; return; }
    rn_log("threads: named object table full, %s stays local", name);
}
static uint32_t create_event(Ctx *c, const char *name) {
    uint32_t h = name ? named_find(name, H_EVENT) : 0;
    if (h) {
        uint32_t d = dup_handle(h);
        if (!d) { set_error(c, 8); return 0; }
        set_error(c, 183);
        return d;
    }
    h = new_handle(H_EVENT);
    if (!h) { set_error(c, 8); return 0; }
    Handle *eh = get_handle(h);
    eh->manual = ARG(1) != 0;
    atomic_store_explicit(&eh->sync_state, ARG(2) != 0 ? 1u : 0u, memory_order_release);
    if (name) named_add(name, H_EVENT, h);
    set_error(c, 0);
    return h;
}
static uint32_t CreateEventA_(Ctx *c) { return create_event(c, ARG(3) ? G(ARG(3)) : NULL); }
static uint32_t CreateEventW_(Ctx *c) {
    char name[128];
    uint32_t w = ARG(3), k = 0;
    if (w) for (uint16_t ch; (ch = (uint16_t)ld(c, w + 2 * k, 2)) && k < sizeof name - 1; k++) name[k] = ch < 0x80 ? (char)ch : '?';
    name[k] = 0;
    return create_event(c, w ? name : NULL);
}
static uint32_t open_named(Ctx *c, int kind) {
    uint32_t h = named_find(G(ARG(2)), kind);
    if (!h) { set_error(c, 2); return 0; }
    uint32_t d = dup_handle(h);
    if (!d) { set_error(c, 8); return 0; }
    set_error(c, 0);
    return d;
}
static uint32_t OpenEventA_(Ctx *c) { return open_named(c, H_EVENT); }
static uint32_t OpenMutexA_(Ctx *c) { return open_named(c, H_MUTEX); }
static uint32_t CreateSemaphoreA_(Ctx *c) {
    uint32_t init = ARG(1), max = ARG(2), name = ARG(3);
    if ((int32_t)max <= 0 || init > max) { set_error(c, 87); return 0; }
    uint32_t h = name ? named_find(G(name), H_SEMAPHORE) : 0;
    if (h) {
        uint32_t d = dup_handle(h);
        if (!d) { set_error(c, 8); return 0; }
        set_error(c, 183);
        return d;
    }
    h = new_handle(H_SEMAPHORE);
    if (!h) { set_error(c, 8); return 0; }
    Handle *sh = get_handle(h);
    sh->owner = max;
    atomic_store_explicit(&sh->sync_state, init, memory_order_release);
    if (name) named_add(G(name), H_SEMAPHORE, h);
    set_error(c, 0);
    return h;
}
static uint32_t ReleaseSemaphore_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (!h || h->kind != H_SEMAPHORE) { set_error(c, 6); return 0; }
    uint32_t prev = 0;
    if (!sync_sem_release(h, ARG(1), &prev)) { set_error(c, 298); return 0; }   // ERROR_TOO_MANY_POSTS
    if (ARG(2)) st(c, ARG(2), prev, 4);
    return 1;
}
static uint32_t SwitchToThread_(Ctx *c) {
    uint32_t park = c ? yield_backoff(ld(c, c->r[ESP], 4)) : 0;
    if (rn_par && !rn_hl_held) { if (park) host_nap(park); else sched_yield(); return 1; }
    gil_release(); if (park) host_nap(park); else sched_yield(); gil_acquire(); return 1;
}

// rn_par: Interlocked* on guest memory are hardware atomics, so they stay atomic against lifted lock-prefixed code
// (host/rt.h lk_*) and run without the host lock. A misaligned operand takes the misaligned-lock spinlock instead.
extern int rn_lk_mis;
static uint32_t *ilk(Ctx *c, uint32_t p) {
    if (p & 3) { while (__atomic_exchange_n(&rn_lk_mis, 1, __ATOMIC_SEQ_CST)) {} return NULL; }
    return (uint32_t *)(c->mem + p);
}
static void ilk_done(void) { __atomic_store_n(&rn_lk_mis, 0, __ATOMIC_SEQ_CST); }
static uint32_t ilk_add(Ctx *c, uint32_t p, uint32_t d) {     // returns the old value
    uint32_t *a = ilk(c, p);
    if (a) return __atomic_fetch_add(a, d, __ATOMIC_SEQ_CST);
    uint32_t v; memcpy(&v, c->mem + p, 4); uint32_t nv = v + d; memcpy(c->mem + p, &nv, 4); ilk_done(); return v;
}
static uint32_t PInterlockedIncrement_(Ctx *c) { return ilk_add(c, ARG(0), 1) + 1; }
static uint32_t PInterlockedDecrement_(Ctx *c) { return ilk_add(c, ARG(0), (uint32_t)-1) - 1; }
static uint32_t PInterlockedExchangeAdd_(Ctx *c) { return ilk_add(c, ARG(0), ARG(1)); }
static uint32_t PInterlockedExchange_(Ctx *c) {
    uint32_t p = ARG(0), *a = ilk(c, p), v = ARG(1);
    if (a) return __atomic_exchange_n(a, v, __ATOMIC_SEQ_CST);
    uint32_t old; memcpy(&old, c->mem + p, 4); memcpy(c->mem + p, &v, 4); ilk_done(); return old;
}
// PhysXCore 2.8.3 scene write lock (0x100ff010, objdump): ICE(&L->flag(L+0x18), 1, 0) returning 1 while
// L->owner (L+0x1c) is another thread makes NpScene::createJoint & co. skip the call and return NULL
// ("WriteLock is still acquired", 0x1020a2b8 via 0x100e6ee0). mafia2 0x1613034 stores that NULL joint and
// 0x159c3f6 later faults on it. Log who holds it: the lock owner and the CRITICAL_SECTION L owner/recursion.
void rn_ice_probe(Ctx *c, uint32_t p, uint32_t old) {
    static _Atomic int n;
    if (old != 1 || ld(c, c->r[ESP], 4) != 0x100ff027u || n >= 64) return;
    uint32_t L = p - 0x18, owner = ld(c, p + 4, 4);
    if (owner == tid(c)) return;
    n++;
    rn_log("physx write lock busy: tid %x owner %x cs_owner %x cs_rec %u lock %08x caller %08x",
           tid(c), owner, ld(c, L + 12, 4), ld(c, L + 8, 4), L, ld(c, c->r[ESP] + 4 + 4 * 3 + 12, 4));
}
static uint32_t PInterlockedCompareExchange_(Ctx *c) {
    uint32_t p = ARG(0), *a = ilk(c, p), nv = ARG(1), e = ARG(2);
    if (a) { __atomic_compare_exchange_n(a, &e, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); rn_ice_probe(c, p, e); return e; }
    uint32_t old; memcpy(&old, c->mem + p, 4); if (old == e) memcpy(c->mem + p, &nv, 4); ilk_done(); rn_ice_probe(c, p, old); return old;
}
const Api par_apis[] = {
    {"kernel32.dll", "InterlockedIncrement", 1, PInterlockedIncrement_}, {"kernel32.dll", "InterlockedDecrement", 1, PInterlockedDecrement_},
    {"kernel32.dll", "InterlockedExchange", 2, PInterlockedExchange_}, {"kernel32.dll", "InterlockedExchangeAdd", 2, PInterlockedExchangeAdd_},
    {"kernel32.dll", "InterlockedCompareExchange", 3, PInterlockedCompareExchange_},
};
const int par_api_count = sizeof par_apis / sizeof par_apis[0];
// SetThreadAffinityMask(h, mask) -> the previous mask; a mask with no CPU or one outside the process mask (rn_cpu_mask)
// fails with ERROR_INVALID_PARAMETER, as on Windows. Callers: PhysXCore asks -1 at 0x100e403a and 0x100e9c69, and
// both drop the result (0x100ec737 jmp, 0x100e9c69; Capstone); mafia2 saves the previous mask at 0x00f38e4e only to
// restore it at 0x00f38f99. The host scheduler ignores the mask (the GIL runs one thread at a time).
static uint32_t main_affinity;
static uint32_t SetThreadAffinityMask_(Ctx *c) {
    uint32_t h = ARG(0), mask = ARG(1), *slot;
    if (h == 0xfffffffeu) slot = self ? &self->affinity : &main_affinity;
    else {
        Handle *x = get_handle(h);
        if (!x || x->kind != H_THREAD) { set_error(c, 6); return 0; }
        slot = x->thread ? &x->thread->affinity : &main_affinity;
    }
    if (!mask || (mask & ~rn_cpu_mask())) { set_error(c, 87); return 0; }
    uint32_t old = *slot ? *slot : rn_cpu_mask();
    *slot = mask;
    return old;
}
static uint32_t SetEvent_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (!h || h->kind != H_EVENT) { set_error(c, 6); return 0; }
    sync_event_signal(h);
    return 1;
}
static uint32_t ResetEvent_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (!h || h->kind != H_EVENT) { set_error(c, 6); return 0; }
    sync_event_reset(h);
    return 1;
}
void threads_close_handle(uint32_t h) {
    Handle *x = get_handle(h);
    if (x && (x->kind == H_EVENT || x->kind == H_SEMAPHORE)) {
        // Dead-waiter cleanup: mark closing, bump generation, wake all futex + gm waiters,
        // and drain sync_waiters to 0 before close_object sets kind = H_FREE for reuse.
        atomic_store_explicit(&x->sync_closing, 1u, memory_order_seq_cst);
        atomic_fetch_add_explicit(&x->sync_gen, 1u, memory_order_seq_cst);
        atomic_store_explicit(&x->sync_state, SYNC_CLOSING_VAL, memory_order_seq_cst);
        h_futex_wake(&x->sync_state, 0x7fffffff);
        if (atomic_load_explicit(&x->gm_waiters, memory_order_seq_cst) > 0u)
            notify_target(WKEY_H(x), 1024);
        while (atomic_load_explicit(&x->sync_waiters, memory_order_acquire) > 0u) {
            h_futex_wake(&x->sync_state, 0x7fffffff);
            sched_yield();
        }
    }
    if (x && (x->kind == H_IOCP || x->kind == H_TIMER)) { threads_close_port(h); return; }
    if (x && x->kind == H_THREAD && x->thread) {
        if (x->thread->refs > 0) x->thread->refs--;
        x->thread = NULL;
        return;
    }
    for (int k = 0; k < MAX_NAMED; k++)
        if (named[k].h == h) { named[k].h = 0; named[k].name[0] = 0; }
}
static uint32_t CreateMutexA_(Ctx *c) {
    uint32_t own = ARG(1), name = ARG(2);
    uint32_t h = name ? named_find(G(name), H_MUTEX) : 0;
    if (h) {
        uint32_t d = dup_handle(h);
        if (!d) { set_error(c, 8); return 0; }
        set_error(c, 183);
        return d;
    }
    h = new_handle(H_MUTEX);
    if (!h) { set_error(c, 8); return 0; }
    if (own) { get_handle(h)->owner = tid(c); get_handle(h)->count = 1; }
    if (name) named_add(G(name), H_MUTEX, h);
    set_error(c, 0);
    return h;
}
static uint32_t ReleaseMutex_(Ctx *c) {
    Handle *h = get_handle(ARG(0));
    if (!h || h->kind != H_MUTEX || !h->count || h->owner != tid(c)) { set_error(c, 288); return 0; }
    if (!--h->count) { h->owner = 0; notify_target(WKEY_H(h), 1); }
    return 1;
}

// CRITICAL_SECTION: +4 LockCount, +8 RecursionCount, +12 OwningThread.
// 256-bucket waiter counters avoid false wakeups / wait_mu locks across unrelated critical sections.
static _Atomic int cs_waiters_bkt[256];
static inline _Atomic int *cs_bkt(uint32_t p) { return &cs_waiters_bkt[(p >> 4) & 255u]; }
static uint32_t InitializeCriticalSection_(Ctx *c) {
    uint32_t p = ARG(0);
    memset(G(p), 0, 24);
    st(c, p + 4, 0xffffffffu, 4);
    return 0;
}
static uint32_t InitializeCriticalSectionAndSpinCount_(Ctx *c) { InitializeCriticalSection_(c); return 1; }
// Aligned sections publish ownership before updating recursion. The last
// release publishes zero after updating both counts. SC pairs the waiter
// registration + recheck with owner release + waiter check (no lost wake).
static int cs_claim(Ctx *c, uint32_t p, uint32_t me) {
    uint32_t *owner = (uint32_t *)G(p + 12), empty = 0;
    if (!__atomic_compare_exchange_n(owner, &empty, me, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) && empty != me) return 0;
    // LockCount (+4) and RecursionCount (+8) are written only by the owner: plain guest loads/stores (was TSO
    // acquire/release atomics on every malloc/free in the game). Ownership is published/released by the CAS/owner store.
    uint32_t lc, rc;
    memcpy(&lc, G(p + 4), 4); memcpy(&rc, G(p + 8), 4);
    lc++; rc++;
    memcpy(G(p + 4), &lc, 4); memcpy(G(p + 8), &rc, 4);
    return 1;
}
static uint32_t EnterCriticalSection_(Ctx *c) {
    uint32_t p = ARG(0), me = tid(c);
    if (rn_par && !(p & 3)) {
        if (cs_claim(c, p, me)) return 0;
        // Short spin before acquiring GIL and parking (absorbs brief cross-thread handoffs lock-free).
        uint32_t *owner = (uint32_t *)G(p + 12);
        for (int spin = 0; spin < 128; spin++) {
            if (__atomic_load_n(owner, __ATOMIC_RELAXED) == 0 && cs_claim(c, p, me)) return 0;
        }
        int lock = !rn_hl_held;
        if (lock) gil_acquire();
        uint64_t ck = WKEY_CS(p);
        _Atomic int *wb = cs_bkt(p);
        atomic_fetch_add_explicit(wb, 1, memory_order_seq_cst);
        while (!cs_claim(c, p, me)) wait_change_keys(0, &ck, 1, 0);
        atomic_fetch_sub_explicit(wb, 1, memory_order_relaxed);
        if (lock) gil_release();
        return 0;
    }
    uint64_t ck = WKEY_CS(p);
    _Atomic int *wb = cs_bkt(p);
    while (ld(c, p + 8, 4) && ld(c, p + 12, 4) != me) {
        atomic_fetch_add_explicit(wb, 1, memory_order_seq_cst);
        wait_change_keys(0, &ck, 1, 0);
        atomic_fetch_sub_explicit(wb, 1, memory_order_relaxed);
    }
    st(c, p + 4, ld(c, p + 4, 4) + 1, 4);
    st(c, p + 8, ld(c, p + 8, 4) + 1, 4);
    st(c, p + 12, me, 4);
    return 0;
}
static uint32_t TryEnterCriticalSection_(Ctx *c) {
    uint32_t p = ARG(0), me = tid(c);
    if (rn_par && !(p & 3)) return cs_claim(c, p, me);
    if (ld(c, p + 8, 4) && ld(c, p + 12, 4) != me) return 0;
    st(c, p + 4, ld(c, p + 4, 4) + 1, 4);
    st(c, p + 8, ld(c, p + 8, 4) + 1, 4);
    st(c, p + 12, me, 4);
    return 1;
}
static uint32_t LeaveCriticalSection_(Ctx *c) {
    uint32_t p = ARG(0);
    if (rn_par && !(p & 3)) {
        uint32_t lc, rc;
        memcpy(&lc, G(p + 4), 4); memcpy(&rc, G(p + 8), 4);
        lc--; rc--;
        memcpy(G(p + 4), &lc, 4); memcpy(G(p + 8), &rc, 4);
        if (!rc) {
            __atomic_store_n((uint32_t *)G(p + 12), 0, __ATOMIC_SEQ_CST);
            if (atomic_load_explicit(cs_bkt(p), memory_order_seq_cst) > 0) notify_target(WKEY_CS(p), 1);
        }
        return 0;
    }
    uint32_t rc = ld(c, p + 8, 4) - 1;
    st(c, p + 4, ld(c, p + 4, 4) - 1, 4);
    st(c, p + 8, rc, 4);
    if (!rc) {
        st(c, p + 12, 0, 4);
        if (atomic_load_explicit(cs_bkt(p), memory_order_seq_cst) > 0) notify_target(WKEY_CS(p), 1);
    }
    return 0;
}
static uint32_t DeleteCriticalSection_(Ctx *c) { (void)c; return 0; }

#define T(name, n) {"kernel32.dll", #name, n, name##_}
const Api thread_apis[] = {
    T(CreateThread, 6), T(ResumeThread, 1), T(SuspendThread, 1), T(GetExitCodeThread, 2), T(ExitThread, 1),
    T(TerminateThread, 2), T(GetCurrentThreadId, 0), T(DuplicateHandle, 7),
    T(WaitForSingleObject, 2), T(WaitForMultipleObjects, 4),
    // The alertable forms: no APC is ever queued here (QueueUserAPC is not in the layer), so they wait the same way.
    {"kernel32.dll", "WaitForSingleObjectEx", 3, WaitForSingleObject_}, {"kernel32.dll", "WaitForMultipleObjectsEx", 5, WaitForMultipleObjects_},
    {"kernel32.dll", "InitializeCriticalSectionEx", 3, InitializeCriticalSectionAndSpinCount_}, T(Sleep, 1), T(SleepEx, 2),
    T(CreateEventA, 4), T(SetEvent, 1), T(ResetEvent, 1), T(CreateMutexA, 3), T(ReleaseMutex, 1),
    T(InitializeCriticalSection, 1), T(InitializeCriticalSectionAndSpinCount, 2), T(EnterCriticalSection, 1),
    T(LeaveCriticalSection, 1), T(DeleteCriticalSection, 1),
    T(TryEnterCriticalSection, 1), T(CreateEventW, 4), T(OpenEventA, 3), T(OpenMutexA, 3), T(CreateSemaphoreA, 4),
    T(ReleaseSemaphore, 3), T(SwitchToThread, 0), T(SetThreadAffinityMask, 2),
    T(CreateIoCompletionPort, 4), T(PostQueuedCompletionStatus, 4), T(GetQueuedCompletionStatus, 5),
    T(CreateWaitableTimerA, 3), T(CreateWaitableTimerW, 3), T(SetWaitableTimer, 6), T(CancelWaitableTimer, 1),
    {"winmm.dll", "timeSetEvent", 5, timeSetEvent_}, {"winmm.dll", "timeKillEvent", 1, timeKillEvent_},
};
const int thread_api_count = sizeof thread_apis / sizeof thread_apis[0];

// ---- snapshot (host/snap.c) ---------------------------------------------------------------------------------------------
#include "snap.h"
// Restartable: an API that, while it blocks, has had no effect (each wait takes its object only when it succeeds;
// EnterCriticalSection claims the section only when it gets it; Sleep has nothing to undo).
static int restartable(const char *api) {
    static const char *const ok[] = {"WaitForSingleObject", "WaitForSingleObjectEx", "WaitForMultipleObjects",
        "WaitForMultipleObjectsEx", "MsgWaitForMultipleObjects", "MsgWaitForMultipleObjectsEx", "Sleep", "SleepEx",
        "EnterCriticalSection", "SwitchToThread", "GetQueuedCompletionStatus", NULL};
    for (int k = 0; ok[k]; k++) if (!strcmp(api, ok[k])) return 1;
    return 0;
}
// Every guest thread but the caller (just back from Present) can be resumed from its guest stack. The caller is the main
// thread or a guest thread (GOG presents from its render thread): it runs on from the Present, and every other thread,
// the main one included, must be queued before an API or blocked in a restartable wait.
int threads_quiesced(char *why, size_t n) {
    uint32_t api, in, cb;
    if (!self) {
        if (dispatch_thread_state(0xc, &api, &in, &cb) && cb) { snprintf(why, n, "main thread inside %u guest callback(s)", cb); return 0; }
    } else {
        if (self->is_timer || self->phase != 1 || !dispatch_thread_state(self->id, &api, &in, &cb) || cb != 1) {
            snprintf(why, n, "Present on thread %x outside its thread proc or inside a callback", self->id); return 0;
        }
        if (!dispatch_thread_state(0xc, &api, &in, &cb)) { snprintf(why, n, "main thread has called no API"); return 0; }
        if (cb) { snprintf(why, n, "main thread inside %u guest callback(s)", cb); return 0; }
        if (in == 0) { snprintf(why, n, "main thread runs guest code (after %s)", dispatch_api_name(api)); return 0; }
        if (in == 1 && !restartable(dispatch_api_name(api))) { snprintf(why, n, "main thread inside %s", dispatch_api_name(api)); return 0; }
        if (in == 2 && !snap_park_api(dispatch_api_name(api))) { snprintf(why, n, "main thread entering %s", dispatch_api_name(api)); return 0; }
    }
    for (int k = 0; k < nthreads; k++) {
        Thread *t = threads[k];
        if (t == self) continue;
        if (t->state == T_DONE || t->state == T_NEW || (t->is_timer && t->state == T_PARKED)) continue;
        if (t->is_timer) {
            if (t->in_cb) { snprintf(why, n, "timer thread %x in its callback", t->id); return 0; }
            continue;
        }
        if (t->phase != 1) { snprintf(why, n, "thread %x outside its thread proc (phase %d)", t->id, t->phase); return 0; }
        if (!dispatch_thread_state(t->id, &api, &in, &cb)) { snprintf(why, n, "thread %x has called no API", t->id); return 0; }
        if (cb != 1) { snprintf(why, n, "thread %x at guest callback depth %u, not 1 (its thread proc)", t->id, cb); return 0; }
        if (in == 0) { snprintf(why, n, "thread %x runs guest code (after %s)", t->id, dispatch_api_name(api)); return 0; }
        if (in == 1 && !restartable(dispatch_api_name(api))) { snprintf(why, n, "thread %x inside %s", t->id, dispatch_api_name(api)); return 0; }
        if (in == 2 && !snap_park_api(dispatch_api_name(api))) { snprintf(why, n, "thread %x entering %s", t->id, dispatch_api_name(api)); return 0; }
    }
    return 1;
}
// Every resumable thread's stack can be resumed (all are checked, so the log names every gap).
int threads_check_stacks(void) {
    int ok = 1;
    for (int k = 0; k < nthreads; k++)
        if (threads[k]->state == T_RUNNING && !threads[k]->is_timer) ok &= snap_check_stack(&threads[k]->ctx, threads[k]->id);
    return ok;
}
int threads_index(struct Thread *t) { for (int k = 0; k < nthreads; k++) if (threads[k] == t) return k + 1; return 0; }
int threads_self_index(void) {              // cached per guest thread: a carrier (host/park.inc) runs several
    static __thread Thread *of;
    static __thread int idx;
    if (of != self) { of = self; idx = self ? threads_index(self) : 0; }
    return idx;
}
struct Thread *threads_at(int k1) { return k1 > 0 && k1 <= nthreads ? threads[k1 - 1] : NULL; }
// When a guest thread saved (it called Present), the main thread re-issues the API it waits in, as a resumed thread does.
static uint32_t main_resume_api;
int threads_snap_main_api(uint32_t *api) { *api = main_resume_api; return main_resume_api != 0; }
// Registers of a saved / resumed thread and the 4 words at esi (most this-pointers), to compare save and restore.
static void snap_regs(const char *what, uint32_t tid, Ctx *c) {
    uint32_t e = c->r[6], p = c->r[4], w[4] = {0}, s[6] = {0};
    if (e >= LOW && e + 16 <= c->memsz) for (int k = 0; k < 4; k++) w[k] = ld(c, e + 4u * k, 4);
    if (p >= LOW && p + 24 <= c->memsz) for (int k = 0; k < 6; k++) s[k] = ld(c, p + 4u * k, 4);
    rn_log("snap: %s %x: eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x ret %08x [esi] %08x %08x %08x %08x"
           " [esp] %08x %08x %08x %08x %08x %08x",
           what, tid, c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->ret, w[0], w[1], w[2], w[3],
           s[0], s[1], s[2], s[3], s[4], s[5]);
}
int threads_snap_save(FILE *f) {
    uint32_t sz = sizeof(Thread), np = 0, main_api = 0, in = 0, cb = 0;
    int say = !snap_is_epoch();      // the session log commits every 30 s in play: these lines stopped the game 10 ms each time
    if (self) {
        dispatch_thread_state(0xc, &main_api, &in, &cb);
        if (say) rn_log("snap: main thread resumes by %s (%s), guest return addresses:", dispatch_api_name(main_api), in == 2 ? "queued" : "blocked");
        if (say) rn_backtrace(g_ctx);
    }
    SNAP_W(f, sz); SNAP_W(f, main_api); SNAP_W(f, nthreads); SNAP_W(f, next_tid); SNAP_W(f, next_timer_id); SNAP_W(f, main_affinity);
    SNAP_W(f, named); SNAP_W(f, timers); SNAP_W(f, assoc);
    for (int k = 0; k < MAX_PORTS; k++) np += ports[k] != NULL;
    SNAP_W(f, np);
    for (int k = 0; k < MAX_PORTS; k++) if (ports[k]) { SNAP_W(f, k); fwrite(ports[k], sizeof *ports[k], 1, f); }
    for (int k = 0; k < nthreads; k++) {
        Thread t = *threads[k];
        uint32_t api = 0, in = 0, cb = 0;
        if (say) rn_log("snap: record %d thread %x state %d timer %d refs %u stack %08x+%x teb %08x", k, t.id, t.state, t.is_timer, (unsigned)t.refs,
               t.stack_base, t.stack_size, t.teb);
        t.resume_kind = 0;
        if (threads[k] == self) {
            t.resume_kind = 4;
            if (say) rn_log("snap: thread %x (the caller) runs on from Present at %08x, guest return addresses:", t.id, t.ctx.ret);
            if (say) rn_backtrace(&t.ctx);
        } else if (t.state == T_RUNNING && !t.is_timer) {
            dispatch_thread_state(t.id, &api, &in, &cb);
            t.resume_kind = 1; t.resume_api = api;
            if (say) rn_log("snap: thread %x resumes by %s (%s), guest return addresses:", t.id, dispatch_api_name(api), in == 2 ? "queued" : "blocked");
            if (say) rn_backtrace(&t.ctx);
            if (say) snap_regs("saved", t.id, &t.ctx);
        } else if (t.is_timer && t.state == T_RUNNING) t.resume_kind = 2;
        else if (t.is_timer && t.state == T_PARKED) t.resume_kind = 3;
        fwrite(&t, sizeof t, 1, f);
    }
    return 1;
}
int threads_snap_load(FILE *f, Ctx *c) {
    uint32_t sz, np;
    int n;
    if (!SNAP_R(f, sz) || sz != sizeof(Thread) || !SNAP_R(f, main_resume_api) || !SNAP_R(f, n) || n < 0 || n > MAX_THREADS) return 0;
    if (!SNAP_R(f, next_tid) || !SNAP_R(f, next_timer_id) || !SNAP_R(f, main_affinity) || !SNAP_R(f, named) ||
        !SNAP_R(f, timers) || !SNAP_R(f, assoc) || !SNAP_R(f, np) || np > MAX_PORTS) return 0;
    for (uint32_t j = 0; j < np; j++) {
        int k;
        if (!SNAP_R(f, k) || k < 0 || k >= MAX_PORTS) return 0;
        ports[k] = calloc(1, sizeof *ports[k]);
        if (fread(ports[k], sizeof *ports[k], 1, f) != 1) return 0;
    }
    for (int k = 0; k < n; k++) {
        Thread *t = calloc(1, sizeof *t);
        if (fread(t, sizeof *t, 1, f) != 1) return 0;
        t->ctx.mem = c->mem; t->ctx.memsz = c->memsz;
        threads[k] = t;
    }
    nthreads = n;
    snap_restored = 1;
    return 1;
}
// The rest of a thread that has no host frames below its last API: the continuation at each return address, then its end.
// Entered and left without the host lock under rn_par.
static void resume_rest(Thread *t, Ctx *c, uint32_t base) {
    while (!c->halt && !c->skipped && c->ret != base) rn_resume(c, c->ret);
    if (rn_par) gil_acquire();
    dispatch_callback_depth(c, -1);
    if (c->halt) rn_stop(c);
    t->phase = 2;
    thread_detach(c);
    if (c->halt) rn_stop(c);
    t->exit_code = c->r[EAX];
    t->state = T_DONE;
    dispatch_thread_exit(t->id);
    notify();
    gil_release();
}
#include "park.inc"
// A restored guest thread issues the API it was in again, then runs the continuation at each return address of its
// guest stack until its thread proc returns to the call_guest of run().
static void *resume_run(void *arg) {
    Thread *t = arg;
    self = t;
    gil_acquire();
    Ctx *c = &t->ctx;
    uint32_t base = host_addr_of("rn", "callback_return");
    dispatch_callback_depth(c, 1);                  // as the call_guest of run() would
    snap_regs("resume", t->id, c);
    // rn_par: guest code never runs under the host lock (host/dispatch.c guest_call). Kept here, a PhysX thread that spun on a
    // lock of the main thread (0x100b27b0) held it forever while the main thread came back from SetEvent and waited for it.
    if (rn_par) gil_release();
    if (t->resume_kind == 1) rn_host_call(c, HOST_BASE + 16u * t->resume_api);   // 4: back from Present, nothing to re-issue
    for (int n = 0; n < 4 && !c->halt && !c->skipped && c->ret != base; n++) { snap_regs("continue", t->id, c); rn_resume(c, c->ret); }
    resume_rest(t, c, base);
    if (!on_carrier) rn_threads_live(-1, "guest");
    return NULL;
}
static void *resume_timer(void *arg) {
    Thread *t = arg;
    self = t;
    gil_acquire();
    if (t->resume_kind == 3) {
        uint64_t tk = WKEY_THR(t);
        t->state = T_PARKED;
        while (t->state == T_PARKED) wait_change_keys(0, &tk, 1, 0);
    }
    timer_loop(t);
    return NULL;
}
void threads_snap_start(void) {
    for (int k = 0; k < nthreads; k++) {
        Thread *t = threads[k];
        int kind = t->resume_kind;
        t->resume_kind = 0;
        if (kind == 1 || kind == 4) { t->resume_kind = kind; if (!park_start(t, PM_SNAP)) start_fn(t, resume_run); }
        else if (kind) { t->resume_kind = kind; start_fn(t, resume_timer); }
    }
}

#ifdef __EMSCRIPTEN__
// One line per live guest thread: id, entry, the engine's thread object (0x18163a0 only: name at +0x14, Run = vtable slot 1 of [+8],
// pause between two Runs at +0xac in ms, state +0x44), then `return address:waits:blocked ms`.
EMSCRIPTEN_KEEPALIVE uint32_t rn_thread_census(void) {
    static char out[16384];
    size_t at = 0;
    out[0] = 0;
    for (int k = 0; k < nthreads && at < sizeof out - 600; k++) {
        Thread *t = threads[k];
        if (!t || t->state == T_DONE) continue;
        Ctx *c = &t->ctx;
        at += (size_t)snprintf(out + at, sizeof out - at, "%x %08x(%08x)", t->id, t->start, t->param);
        if (t->start == 0x018163a0u && t->param > LOW && t->param < c->memsz - 0x100u) {
            uint32_t o = t->param, run = ld(c, o + 8, 4), nm = ld(c, o + 0x28, 4) < 16 ? o + 0x14 : ld(c, o + 0x14, 4);
            run = run > LOW && run < c->memsz - 8u ? ld(c, run, 4) : 0; run = run > LOW && run < c->memsz - 8u ? ld(c, run + 4u, 4) : 0;
            at += (size_t)snprintf(out + at, sizeof out - at, " '%.40s' run %08x every %d state %d", nm > LOW && nm < c->memsz - 64u ? (char *)c->mem + nm : "?", run, (int)ld(c, o + 0xac, 4), (int)ld(c, o + 0x44, 4));
        }
        for (int j = 0; j < 6 && tc_site[k][j].n; j++)
            at += (size_t)snprintf(out + at, sizeof out - at, " %08x:%u:%u", tc_site[k][j].ra, tc_site[k][j].n, (uint32_t)(tc_site[k][j].us / 1000));
        at += (size_t)snprintf(out + at, sizeof out - at, "\n");
    }
    return (uint32_t)(uintptr_t)out;
}
// Where every guest thread stands, for a game that stopped moving (web/snap.js), in the 200 characters a field report keeps:
// `thread, what it does, API by its capitals @ return address (first argument)`: ! queued for the host lock, ~ in the game's own code,
// : asleep inside the API. The main thread first, then who queues, who runs, who waits for a critical section (its owner after /), then the rest.
// Read without the lock, by the page: whoever holds the lock may be why we ask.
static size_t where_one(char *out, size_t cap, Ctx *c, uint32_t id, int pass) {
    uint32_t api = 0, in = 0, cb = 0, sp = c->r[ESP];
    if (!dispatch_thread_state(id, &api, &in, &cb)) return 0;
    const char *n = dispatch_api_name(api);
    int cs = !strcmp(n, "EnterCriticalSection"), rank = in == 2 ? 1 : !in ? 2 : cs ? 3 : 4;
    if (pass && rank != pass) return 0;
    int ok = (uint64_t)sp + 8 <= c->memsz;
    uint32_t ra = in && ok ? ld(c, sp, 4) : 0, arg = in && ok ? ld(c, sp + 4, 4) : 0, owner = cs && in && arg && (uint64_t)arg + 24 <= c->memsz ? ld(c, arg + 12, 4) : 0;
    char s[16]; int k = 0;
    for (; *n && k < 15; n++) if ((*n >= 'A' && *n <= 'Z') || (*n >= '0' && *n <= '9')) s[k++] = *n;
    s[k] = 0;
    char one[80];
    int w = !in ? snprintf(one, sizeof one, "%x~%s ", id, s) : owner ? snprintf(one, sizeof one, "%x%c%s@%x(%x/%x) ", id, in == 2 ? '!' : ':', s, ra, arg, owner)
                                                              : snprintf(one, sizeof one, "%x%c%s@%x(%x) ", id, in == 2 ? '!' : ':', s, ra, arg);
    if (w <= 0 || (size_t)w >= cap) return 0;
    memcpy(out, one, (size_t)w + 1);
    return (size_t)w;
}
EMSCRIPTEN_KEEPALIVE uint32_t rn_where(void) {
    static char out[200];
    out[0] = 0;
    size_t at = g_ctx ? where_one(out, sizeof out, g_ctx, 0xc, 0) : 0;
    for (int pass = 1; pass <= 4; pass++)
        for (int k = 0; k < nthreads; k++) {
            Thread *t = threads[k];
            if (t && t->state == T_RUNNING && !t->is_timer) at += where_one(out + at, sizeof out - at, &t->ctx, t->id, pass);
        }
    return (uint32_t)(uintptr_t)out;
}
#endif
