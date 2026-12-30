// Guest threads without a host thread of their own (included by host/threads.c; census/PHYSX_NATIVE_BREAKTHROUGH.md).
// The game creates about 30 threads and most of them sleep: PhysX and APEX make one or two per scene. Each one held a Web
// Worker (a V8 isolate and a wasm instance). A thread blocked in an infinite wait is complete in guest memory: its Ctx, its
// guest stack, and the wait, which has had no effect yet. That is what a snapshot saves (host/snap.c), so the same
// resumable variants continue it. Here such a thread PARKS: its host frames are dropped (a JS throw to the carrier loop,
// no JSPI, no Asyncify), its wait stays in wait_head as a node with no host thread, and its carrier serves another guest
// thread. The wake hands it to an idle carrier. With none idle, a carrier in its RN_PARK_MS grace gives way, or a new one
// starts while fewer than RN_PARK_CAP carriers can run (one blocked in a Sleep or in a wait that cannot park does not
// count), else the thread queues for the next free carrier. The watchdog starts a carrier for a thread queued longer than
// RN_PARK_LATE, whatever the others do (a spin, a file read), so parking adds no deadlock. Anything that cannot be resumed (a timed wait, a guest callback on the stack, a return address
// with no variant) blocks its host thread as before.
//   RN_PARK=1: on (off by default; measured in census/PHYSX_NATIVE_BREAKTHROUGH.md). RN_PARK_MS=<n>: how long a wait keeps its host thread first (default PARK_MS).
#define PARK_MS 4
//   RN_PARK_CAP=<n>, RN_PARK_LATE=<ms>: see above.
#define PARK_CAP 8
#define PARK_LATE 5
typedef struct {
    WaitNode wn;
    uint64_t keys[PARK_KEYS];
    uint32_t blk[PARK_KEYS], api, mxcsr, gap;     // blk: handles counted in blocked[]; gap: the return address that refused
    uint32_t born[PARK_KEYS];                     // handle_birth of what it waits on: a handle closed meanwhile, or given to another object, is not it
    int nblk, mode, slot;
    uint32_t parks, blocks, refused, timed;       // statistics: parked, waits past PARK_MS, refused by the stack, timed waits
} Park;
static Park parks[MAX_THREADS];
#ifndef __EMSCRIPTEN__
static int park_wanted(uint64_t deadline, int n_keys) { (void)deadline; (void)n_keys; return 0; }
static void park_self(WaitNode *wn) { (void)wn; }
static double park_ms(void) { return 0; }
static void park_runnable(Thread *t) { (void)t; }
static int park_start(Thread *t, int mode) { (void)t; (void)mode; return 0; }
static void park_exit(void) {}
static void park_stuck(int d) { (void)d; }
static int park_queued(void) { return 0; }
static void park_grace(WaitNode *wn, int on) { (void)wn; (void)on; }
#else
#include <emscripten/stack.h>
extern void _emscripten_stack_restore(uintptr_t sp);
extern _Thread_local uint32_t rn_mxcsr;
EM_JS(int, rn_carrier_js, (void *t), {
    globalThis.rnPark ||= { park: 1 };
    try { _rn_carrier_body(t); return 0; } catch (e) { if (e !== globalThis.rnPark) throw e; return 1; }
});
EM_JS(void, rn_carrier_throw, (void), { throw globalThis.rnPark; });

typedef struct Carrier { struct Carrier *next; Thread *job; _Atomic uint32_t go; } Carrier;
static Carrier *carrier_idle;             // LIFO: the warmest host thread takes the next job. Under gm.
static int carriers, carriers_free, carriers_busy_peak;
static int park_on = -1;
static double park_after = PARK_MS, park_late = PARK_LATE;
static int park_cap = PARK_CAP, carriers_stuck, carriers_stuck_peak, park_graces;     // under gm: blocked and not parkable; in the grace of a parkable wait
static struct { Thread *t; uint64_t at; } runq[MAX_THREADS];     // runnable, no carrier yet. A thread is here at most once.
static uint32_t runq_h, runq_n, runq_peak, park_rescues, park_queues;
static double runq_max_ms;
static _Atomic uint32_t dog_go;
static int dog_on, dog_asleep;
static int park_enabled(void) {
    if (park_on < 0) {
        const char *e = getenv("RN_PARK"), *m = getenv("RN_PARK_MS");
        const char *n = getenv("RN_PARK_CAP"), *l = getenv("RN_PARK_LATE");
        if (m && *m) park_after = atof(m);
        if (n && atoi(n) > 0) park_cap = atoi(n);
        if (l && *l) park_late = atof(l);
        park_on = rn_par && e && *e && strcmp(e, "0") != 0;
        rn_log("park: %s, after %.1f ms, cap %d, late %.1f ms", park_on ? "on" : "off", park_after, park_cap, park_late);
    }
    return park_on;
}
static double park_ms(void) { return park_after; }
static int park_wanted(uint64_t deadline, int n_keys) {
    if (!on_carrier || !self || rn_prof_va_on) return 0;
    if (deadline) { parks[threads_self_index() - 1].timed++; return 0; }
    return n_keys > 0 && n_keys <= PARK_KEYS && self->phase == 1;
}
static void *carrier_main(void *arg);
// Carriers in their grace count: they give way when asked, and a new carrier never goes away again.
static int carriers_run(void) { return carriers - carriers_free - carriers_stuck; }
static double runq_age_ms(void) { int64_t us = (int64_t)(now_us() - runq[runq_h].at); return us > 0 ? (double)us / 1000 : 0; }   // workers' clocks differ a little
static void carrier_new(Thread *t) { carriers++; start_fn(t, carrier_main); }
static int park_queued(void) { return runq_n != 0; }
static Thread *runq_pop(void) {
    if (!runq_n) return NULL;
    Thread *t = runq[runq_h].t;
    double ms = runq_age_ms();
    if (ms > runq_max_ms) runq_max_ms = ms;
    runq_h = (runq_h + 1) % MAX_THREADS;
    runq_n--;
    return t;
}
// The one host thread that owes nothing to the guest: no thread stays queued longer than park_late.
static void *park_dog(void *arg) {
    (void)arg;
    for (int quiet = 0;;) {
        pthread_mutex_lock(&gm);
        uint32_t g = atomic_load(&dog_go);
        quiet = runq_n ? 0 : quiet + 1;
        while (runq_n && runq_age_ms() >= park_late) { park_rescues++; carrier_new(runq_pop()); }
        dog_asleep = quiet > 200;                 // awake through a busy second, so that a queued thread costs no wake here
        pthread_mutex_unlock(&gm);
        emscripten_futex_wait((void *)&dog_go, g, quiet > 200 ? INFINITY : park_late > 1 ? park_late / 2 : 0.5);
    }
    return NULL;
}
static void park_grace(WaitNode *wn, int on) {
    if (wn->grace == on) return;
    wn->grace = on;
    park_graces += on ? 1 : -1;
}
// Under gm: t can run.
static void park_runnable(Thread *t) {
    Carrier *k = carrier_idle;
    if (k) {
        carrier_idle = k->next;
        carriers_free--;
        k->job = t;
        atomic_store_explicit(&k->go, 1u, memory_order_release);
        emscripten_futex_wake((void *)&k->go, 1);
    } else if (!park_graces && carriers_run() < park_cap) {
        carrier_new(t);
    } else {
        uint32_t i = (runq_h + runq_n) % MAX_THREADS;
        runq[i].t = t; runq[i].at = now_us();
        park_queues++;
        if (++runq_n > runq_peak) runq_peak = runq_n;
        if (park_graces)
            for (WaitNode *n = wait_head; n; n = n->next)
                if (n->grace) { park_grace(n, 0); emscripten_futex_wake((void *)&n->woke, 1); break; }   // it looks again and parks
        if (!dog_on) {
            pthread_t pt; pthread_attr_t a;
            dog_on = 1;
            rn_threads_live(1, "parkdog");
            pthread_attr_init(&a);
            pthread_attr_setstacksize(&a, 64u << 10);
            if (pthread_create(&pt, &a, park_dog, NULL)) rn_log("park: no watchdog thread");
            else pthread_detach(pt);
            pthread_attr_destroy(&a);
        } else if (dog_asleep) {
            dog_asleep = 0;
            atomic_fetch_add(&dog_go, 1);
            emscripten_futex_wake((void *)&dog_go, 1);
        }
    }
    if (carriers - carriers_free > carriers_busy_peak) carriers_busy_peak = carriers - carriers_free;
}
// Under gm: this host thread is about to block without parking (1), or runs again (-1).
static void park_stuck(int d) {
    if (!on_carrier) return;
    carriers_stuck += d;
    if (carriers_stuck > carriers_stuck_peak) carriers_stuck_peak = carriers_stuck;
    while (d > 0 && runq_n && carriers_run() < park_cap) carrier_new(runq_pop());
}
static int park_start(Thread *t, int mode) {
    if (!park_enabled()) return 0;
    Park *p = &parks[threads_index(t) - 1];
    memset(p, 0, sizeof *p);
    p->mode = mode;
    t->state = T_RUNNING;
    gm_lock();
    park_runnable(t);
    gm_unlock();
    return 1;
}
// In wait_change_keys, under gm, after PARK_MS without a wake. Returns when the thread must keep its host thread.
static void park_self(WaitNode *wn) {
    Thread *t = self;
    Ctx *c = &t->ctx;
    Park *p = &parks[threads_self_index() - 1];
    uint32_t api, in, cb;
    p->blocks++;
    if (atomic_load_explicit(&wn->woke, memory_order_acquire)) return;
    if (!dispatch_thread_state(t->id, &api, &in, &cb) || in != 1 || cb != 1) return;
    const char *name = dispatch_api_name(api);
    int one = !strncmp(name, "WaitForSingleObject", 19), many = !strncmp(name, "WaitForMultipleObjects", 22);
    if (!one && !many) return;
    uint32_t n = one ? 1 : ARG(0);
    if (n > PARK_KEYS) return;
    uint32_t gap = snap_first_gap(c);
    if (gap) { p->refused++; p->gap = gap; return; }
    p->nblk = many && ARG(2) ? 0 : (int)n;        // what the wait counted for PulseEvent stays counted until the resume
    for (int k = 0; k < p->nblk; k++) p->blk[k] = one ? ARG(0) : ld(c, ARG(1) + 4u * (uint32_t)k, 4);
    p->api = api; p->mxcsr = rn_mxcsr; p->slot = dispatch_slot_get();
    memcpy(p->keys, wn->keys, (size_t)wn->n_keys * sizeof *p->keys);
    memcpy(p->born, wait_born, sizeof p->born);
    p->wn = *wn;                                  // the node takes this one's place in the list
    p->wn.keys = p->keys; p->wn.vt = t;
    if (p->wn.prev) p->wn.prev->next = &p->wn; else wait_head = &p->wn;
    if (p->wn.next) p->wn.next->prev = &p->wn; else wait_tail = &p->wn;
    p->mode = PM_PARKED;
    p->parks++;
    dispatch_slot_set(-1);
    self = NULL;
    rn_carrier_throw();                           // gm stays held: carrier_main goes on with it
}
static void unpark(Thread *t) {
    Ctx *c = &t->ctx;
    Park *p = &parks[threads_index(t) - 1];
    uint32_t base = host_addr_of("rn", "callback_return");
    self = t;
    rn_mxcsr = p->mxcsr;
    dispatch_slot_set(p->slot);
    par_lock();
    if (p->wn.prev) p->wn.prev->next = p->wn.next; else wait_head = p->wn.next;
    if (p->wn.next) p->wn.next->prev = p->wn.prev; else wait_tail = p->wn.prev;
    for (int k = 0; k < p->nblk; k++) blocked_add(p->blk[k], -1);
    p->mode = PM_ATTACHED;
    par_unlock();
    wait_resume_born = p->born;
    rn_host_call(c, HOST_BASE + 16u * p->api);    // the same wait again: it takes the object, or waits (and parks) on
    resume_rest(t, c, base);
}
static void *resume_run(void *arg);
EMSCRIPTEN_KEEPALIVE void rn_carrier_body(Thread *t) {
    Park *p = &parks[threads_index(t) - 1];
    int mode = p->mode;
    if (mode == PM_PARKED) { unpark(t); return; }
    p->mode = PM_ATTACHED;
    rn_mxcsr = 0x1f80u;
    dispatch_slot_set(-1);
    if (mode == PM_SNAP) resume_run(t); else run(t);
}
static void *carrier_main(void *arg) {
    Thread *t = arg;
    on_carrier = 1;
    for (;;) {
        uintptr_t sp = emscripten_stack_get_current();
        rn_carrier_js(t);
        _emscripten_stack_restore(sp);
        self = NULL;
        if (!rn_hl_held) pthread_mutex_lock(&gm);
        if ((t = runq_pop())) { rn_hl_held = 0; pthread_mutex_unlock(&gm); continue; }
        Carrier me = {carrier_idle, NULL, 0};
        carrier_idle = &me;
        carriers_free++;
        rn_hl_held = 0;
        pthread_mutex_unlock(&gm);
        while (!atomic_load_explicit(&me.go, memory_order_acquire)) emscripten_futex_wait((void *)&me.go, 0, INFINITY);
        t = me.job;
    }
    return NULL;
}
static void park_exit(void) { if (on_carrier) rn_carrier_throw(); }
// tools/lab js: Module.UTF8ToString(Module._rn_park_stats()) or the console with RN_THREADLOG=1.
EMSCRIPTEN_KEEPALIVE const char *rn_park_stats(void) {
    static char o[8192];
    int w = snprintf(o, sizeof o, "carriers %d idle %d busy-peak %d after %.1f ms, cap %d stuck %d peak %d, queued %u peak %u max %.1f ms, rescues %u\n", carriers, carriers_free,
                     carriers_busy_peak, park_after, park_cap, carriers_stuck, carriers_stuck_peak, park_queues, runq_peak, runq_max_ms, park_rescues);
    for (int k = 0; k < nthreads && w < (int)sizeof o - 200; k++) {
        Thread *t = threads[k];
        uint32_t api = 0, in = 0, cb = 0;
        if (t->state == T_DONE) continue;
        dispatch_thread_state(t->id, &api, &in, &cb);
        w += snprintf(o + w, sizeof o - (size_t)w, "%x start %08x param %08x %s%s parks %u long %u refused %u gap %08x timed %u at %s in %u cb %u\n", t->id, t->start,
                      t->param, t->is_timer ? "timer " : "", parks[k].mode == PM_PARKED ? "PARKED" : "attached", parks[k].parks, parks[k].blocks,
                      parks[k].refused, parks[k].gap, parks[k].timed, dispatch_api_name(api), in, cb);
    }
    return o;
}
#endif
