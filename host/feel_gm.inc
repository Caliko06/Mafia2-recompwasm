// Opt-in global host lock (gm) contention & per-stage work breakdown for ?feel=1 (RN_FEEL_GM=1).
// Included only by host/threads.c. Zero runtime cost when RN_FEEL_GM != 1.
#include <stdarg.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

enum {
    FEEL_ST_UNKNOWN = 0,
    FEEL_ST_DINPUT = 1,
    FEEL_ST_USER32_IN = 2,
    FEEL_ST_USER32_OTHER = 3,
    FEEL_ST_D3D9_PRESENT = 4,
    FEEL_ST_D3D9_COLD = 5,
    FEEL_ST_KERNEL_IO = 6,
    FEEL_ST_KERNEL_SYNC = 7,
    FEEL_ST_KERNEL_MEM = 8,
    FEEL_ST_AUDIO_TIMER = 9,
    FEEL_ST_OTHER = 10,
    FEEL_ST_PRESENT_REACQ = 11,
    FEEL_ST_COUNT = 12
};

static const char *const feel_stage_names[FEEL_ST_COUNT] = {
    "unknown", "dinput", "user32_in", "user32_other",
    "d3d9_present", "d3d9_cold", "kernel_io", "kernel_sync",
    "kernel_mem", "audio_timer", "other", "d3d9_present_reacq"
};

#define FEEL_PSEUDO_WAIT_NOTIFY 4090u
#define FEEL_PSEUDO_TIMER_LOOP  4091u
#define FEEL_PSEUDO_THREAD_CTRL 4092u

extern const char *dispatch_api_name(uint32_t k);
extern void dispatch_api_full(uint32_t k, char *out, int cap);

static _Atomic int feel_gm_on = -1;
static _Atomic int feel_gm_phase = 0;       // 0 = pre-shot, 1 = post-first-shot
static _Atomic uint32_t gm_holder_k = 0;
static _Atomic uint32_t gm_last_k = 0;

static pthread_mutex_t feel_stat_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread uint64_t tls_feel_excl_ns = 0;
static __thread uint64_t tls_feel_reacq_ns = 0;
static __thread uint64_t tls_feel_wake_ns = 0;
static __thread uint32_t tls_feel_cur_k = 0;

static inline uint64_t feel_now_ns(void) {
#ifdef __EMSCRIPTEN__
    return (uint64_t)(emscripten_get_now() * 1000000.0);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static inline double feel_now_ms(void) {
#ifdef __EMSCRIPTEN__
    return emscripten_get_now();
#else
    return (double)feel_now_ns() / 1000000.0;
#endif
}

static inline int feel_gm_active(void) {
    int v = atomic_load_explicit(&feel_gm_on, memory_order_relaxed);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("RN_FEEL_GM");
        v = (e && !strcmp(e, "1")) ? 1 : 0;
        atomic_store_explicit(&feel_gm_on, v, memory_order_relaxed);
    }
    return v;
}

int rn_feel_gm_init_on(void) { return feel_gm_active(); }
uint64_t rn_feel_now_ns(void) { return feel_now_ns(); }
void rn_feel_gm_reset_tls(void) { tls_feel_excl_ns = 0; tls_feel_reacq_ns = 0; tls_feel_wake_ns = 0; }
void rn_feel_gm_add_exclude(uint64_t sleep_ns, uint64_t gm_wait_ns) {
    tls_feel_excl_ns += sleep_ns + gm_wait_ns;
    tls_feel_reacq_ns += gm_wait_ns;
}
void rn_feel_gm_take_tls(uint64_t *excl_out, uint64_t *reacq_out, uint64_t *wake_out) {
    *excl_out = tls_feel_excl_ns;
    *reacq_out = tls_feel_reacq_ns;
    *wake_out = tls_feel_wake_ns;
}

static inline void feel_gm_tag_enter(uint32_t k) {
    if (feel_gm_active()) atomic_store_explicit(&gm_holder_k, k, memory_order_relaxed);
}
static inline void feel_gm_tag_leave(uint32_t k) {
    if (feel_gm_active()) {
        atomic_store_explicit(&gm_last_k, k, memory_order_relaxed);
        atomic_store_explicit(&gm_holder_k, 0, memory_order_relaxed);
    }
}

void rn_feel_gm_enter(uint32_t k, uint64_t *wait_ns_out, uint32_t *blk_k_out) {
    if (pthread_mutex_trylock(&gm) == 0) {
        *wait_ns_out = 0;
        *blk_k_out = 0;
    } else {
        uint64_t t0 = feel_now_ns();
        uint32_t b = atomic_load_explicit(&gm_holder_k, memory_order_relaxed);
        if (!b) b = atomic_load_explicit(&gm_last_k, memory_order_relaxed);
        pthread_mutex_lock(&gm);
        uint64_t t1 = feel_now_ns();
        if (!b) b = atomic_load_explicit(&gm_last_k, memory_order_relaxed);
        *wait_ns_out = t1 > t0 ? (t1 - t0) : 0;
        *blk_k_out = b;
    }
    rn_hl_held = 1;
    while (self && self->suspended) {
        atomic_store_explicit(&gm_holder_k, 0, memory_order_relaxed);
        pthread_cond_wait(&scv, &gm);
    }
    tls_feel_cur_k = k;
    atomic_store_explicit(&gm_holder_k, k, memory_order_relaxed);
}

void rn_feel_gm_leave(void) {
    uint32_t cur = atomic_load_explicit(&gm_holder_k, memory_order_relaxed);
    if (cur) atomic_store_explicit(&gm_last_k, cur, memory_order_relaxed);
    atomic_store_explicit(&gm_holder_k, 0, memory_order_relaxed);
    tls_feel_cur_k = 0;
    rn_hl_held = 0;
    pthread_mutex_unlock(&gm);
}

void rn_feel_gm_reacq(uint32_t k, uint64_t *wait_ns_out, uint32_t *blk_k_out) {
    if (!rn_par) {
        gil_acquire();
        *wait_ns_out = 0;
        *blk_k_out = 0;
        return;
    }
    uint32_t target_k = k ? k : tls_feel_cur_k;
    rn_feel_gm_enter(target_k, wait_ns_out, blk_k_out);
}

void rn_feel_gm_record(uint32_t k, int stage, uint64_t wait_ns, uint64_t work_ns, uint64_t sleep_ns, uint64_t wake_ns, uint32_t blk_k, double t_end_ms);
void rn_feel_gm_record_cur(int stage, uint64_t wait_ns, uint64_t work_ns, uint64_t sleep_ns, uint64_t wake_ns, uint32_t blk_k, double t_end_ms) {
    rn_feel_gm_record(tls_feel_cur_k, stage, wait_ns, work_ns, sleep_ns, wake_ns, blk_k, t_end_ms);
}

typedef struct {
    uint64_t calls;
    uint64_t contended;
    uint64_t wait_ns_sum;
    uint64_t wait_ns_max;
    uint64_t work_ns_sum;
    uint64_t work_ns_max;
    uint64_t sleep_ns_sum;
    uint64_t wake_ns_sum;
} FeelAgg;

#define FEEL_MAX_APIS 48
#define FEEL_MAX_BLKS 48
typedef struct {
    uint32_t k;
    int stage;
    FeelAgg agg;
} FeelApiStat;

typedef struct {
    uint32_t blocker_k;
    uint64_t input_hits;
    uint64_t input_wait_ns;
    uint64_t input_wait_max;
    uint64_t all_hits;
    uint64_t all_wait_ns;
    uint64_t all_wait_max;
} FeelBlockerStat;

#define FEEL_TRACE_CAP 4096
typedef struct {
    double t_ms;
    uint32_t k;
    uint32_t blk_k;
    uint16_t stage;
    uint16_t phase;
    uint32_t wait_ns;
    uint32_t work_ns;
    uint32_t sleep_ns;
} FeelTraceEv;

static struct {
    FeelAgg stages[2][FEEL_ST_COUNT];
    FeelApiStat apis[2][FEEL_MAX_APIS];
    int n_apis[2];
    FeelBlockerStat blks[2][FEEL_MAX_BLKS];
    int n_blks[2];
    FeelTraceEv trace[FEEL_TRACE_CAP];
    uint32_t trace_head;
    uint32_t trace_count;
} fgm;

static void add_agg(FeelAgg *a, uint64_t wait_ns, uint64_t work_ns, uint64_t sleep_ns, uint64_t wake_ns) {
    a->calls++;
    if (wait_ns > 0) {
        a->contended++;
        a->wait_ns_sum += wait_ns;
        if (wait_ns > a->wait_ns_max) a->wait_ns_max = wait_ns;
    }
    a->work_ns_sum += work_ns;
    if (work_ns > a->work_ns_max) a->work_ns_max = work_ns;
    a->sleep_ns_sum += sleep_ns;
    a->wake_ns_sum += wake_ns;
}

void rn_feel_gm_record(uint32_t k, int stage, uint64_t wait_ns, uint64_t work_ns, uint64_t sleep_ns, uint64_t wake_ns, uint32_t blk_k, double t_end_ms) {
    int ph = atomic_load_explicit(&feel_gm_phase, memory_order_relaxed) ? 1 : 0;
    if (stage < 0 || stage >= FEEL_ST_COUNT) stage = FEEL_ST_OTHER;
    pthread_mutex_lock(&feel_stat_mu);
    add_agg(&fgm.stages[ph][stage], wait_ns, work_ns, sleep_ns, wake_ns);
    if (stage <= FEEL_ST_D3D9_COLD || stage == FEEL_ST_PRESENT_REACQ || wait_ns > 0) {
        FeelApiStat *list = fgm.apis[ph];
        int n = fgm.n_apis[ph], hit = -1;
        for (int i = 0; i < n; i++) if (list[i].k == k && list[i].stage == stage) { hit = i; break; }
        if (hit < 0 && n < FEEL_MAX_APIS) {
            hit = fgm.n_apis[ph]++;
            memset(&list[hit], 0, sizeof list[hit]);
            list[hit].k = k; list[hit].stage = stage;
        }
        if (hit >= 0) add_agg(&list[hit].agg, wait_ns, work_ns, sleep_ns, wake_ns);
    }
    if (wait_ns > 0) {
        FeelBlockerStat *bl = fgm.blks[ph];
        int nb = fgm.n_blks[ph], bhit = -1;
        for (int i = 0; i < nb; i++) if (bl[i].blocker_k == blk_k) { bhit = i; break; }
        if (bhit < 0 && nb < FEEL_MAX_BLKS) {
            bhit = fgm.n_blks[ph]++;
            memset(&bl[bhit], 0, sizeof bl[bhit]);
            bl[bhit].blocker_k = blk_k;
        }
        if (bhit >= 0) {
            bl[bhit].all_hits++;
            bl[bhit].all_wait_ns += wait_ns;
            if (wait_ns > bl[bhit].all_wait_max) bl[bhit].all_wait_max = wait_ns;
            if (stage <= FEEL_ST_D3D9_COLD || stage == FEEL_ST_PRESENT_REACQ) {
                bl[bhit].input_hits++;
                bl[bhit].input_wait_ns += wait_ns;
                if (wait_ns > bl[bhit].input_wait_max) bl[bhit].input_wait_max = wait_ns;
            }
        }
    }
    if (stage == FEEL_ST_DINPUT || stage == FEEL_ST_USER32_IN || stage == FEEL_ST_D3D9_PRESENT || stage == FEEL_ST_PRESENT_REACQ || wait_ns >= 20000) {
        FeelTraceEv *ev = &fgm.trace[fgm.trace_head];
        ev->t_ms = t_end_ms;
        ev->k = k;
        ev->blk_k = blk_k;
        ev->stage = (uint16_t)stage;
        ev->phase = (uint16_t)ph;
        ev->wait_ns = wait_ns > 0xffffffffu ? 0xffffffffu : (uint32_t)wait_ns;
        ev->work_ns = work_ns > 0xffffffffu ? 0xffffffffu : (uint32_t)work_ns;
        ev->sleep_ns = sleep_ns > 0xffffffffu ? 0xffffffffu : (uint32_t)sleep_ns;
        fgm.trace_head = (fgm.trace_head + 1) % FEEL_TRACE_CAP;
        if (fgm.trace_count < FEEL_TRACE_CAP) fgm.trace_count++;
    }
    pthread_mutex_unlock(&feel_stat_mu);
}

static void fmt_blk_name(uint32_t k, char *buf, int cap) {
    if (k == 0) snprintf(buf, (size_t)cap, "(unknown/released)");
    else if (k == FEEL_PSEUDO_WAIT_NOTIFY) snprintf(buf, (size_t)cap, "host!wait_notify");
    else if (k == FEEL_PSEUDO_TIMER_LOOP) snprintf(buf, (size_t)cap, "host!timer_loop");
    else if (k == FEEL_PSEUDO_THREAD_CTRL) snprintf(buf, (size_t)cap, "host!thread_ctrl");
    else dispatch_api_full(k, buf, cap);
}

static void sb_app(char **p, size_t *cap, size_t *len, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(*p + *len, *cap - *len, fmt, ap);
        va_end(ap);
        if (n >= 0 && *len + (size_t)n < *cap) { *len += (size_t)n; return; }
        size_t ncap = (*cap) * 2;
        if (ncap < *len + (size_t)(n > 0 ? n : 1024) + 1024) ncap = *len + (size_t)(n > 0 ? n : 1024) + 4096;
        char *nb = (char *)realloc(*p, ncap);
        if (!nb) return;
        *p = nb; *cap = ncap;
    }
}

#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE void rn_feel_gm_reset(int phase) {
    pthread_mutex_lock(&feel_stat_mu);
    memset(&fgm, 0, sizeof fgm);
    pthread_mutex_unlock(&feel_stat_mu);
    atomic_store_explicit(&feel_gm_phase, phase ? 1 : 0, memory_order_relaxed);
}

EMSCRIPTEN_KEEPALIVE void rn_feel_gm_phase(int phase) {
    atomic_store_explicit(&feel_gm_phase, phase ? 1 : 0, memory_order_relaxed);
}

EMSCRIPTEN_KEEPALIVE double rn_feel_gm_now_ms(void) {
    return feel_now_ms();
}

static char *feel_json_buf;
static size_t feel_json_cap;

EMSCRIPTEN_KEEPALIVE uint32_t rn_feel_gm_json(void) {
    if (!feel_json_buf) { feel_json_cap = 131072; feel_json_buf = (char *)malloc(feel_json_cap); }
    size_t len = 0;
    pthread_mutex_lock(&feel_stat_mu);
    sb_app(&feel_json_buf, &feel_json_cap, &len, "{\"active\":%d,\"now_ms\":%.3f,\"phases\":{", feel_gm_active(), feel_now_ms());
    for (int ph = 0; ph < 2; ph++) {
        sb_app(&feel_json_buf, &feel_json_cap, &len, "%s\"%s\":{\"stages\":{", ph ? "," : "", ph ? "post" : "pre");
        int first = 1;
        for (int s = 0; s < FEEL_ST_COUNT; s++) {
            const FeelAgg *a = &fgm.stages[ph][s];
            if (!a->calls) continue;
            sb_app(&feel_json_buf, &feel_json_cap, &len,
                   "%s\"%s\":{\"calls\":%llu,\"contended\":%llu,\"wait_us_sum\":%.2f,\"wait_us_max\":%.2f,\"work_us_sum\":%.2f,\"work_us_max\":%.2f,\"sleep_us_sum\":%.2f,\"wake_us_sum\":%.2f}",
                   first ? "" : ",", feel_stage_names[s],
                   (unsigned long long)a->calls, (unsigned long long)a->contended,
                   (double)a->wait_ns_sum / 1000.0, (double)a->wait_ns_max / 1000.0,
                   (double)a->work_ns_sum / 1000.0, (double)a->work_ns_max / 1000.0,
                   (double)a->sleep_ns_sum / 1000.0, (double)a->wake_ns_sum / 1000.0);
            first = 0;
        }
        sb_app(&feel_json_buf, &feel_json_cap, &len, "},\"apis\":[");
        char nm[160];
        for (int i = 0; i < fgm.n_apis[ph]; i++) {
            const FeelApiStat *as = &fgm.apis[ph][i];
            const FeelAgg *a = &as->agg;
            fmt_blk_name(as->k, nm, sizeof nm);
            sb_app(&feel_json_buf, &feel_json_cap, &len,
                   "%s{\"api\":\"%s\",\"stage\":\"%s\",\"calls\":%llu,\"contended\":%llu,\"wait_us_sum\":%.2f,\"wait_us_max\":%.2f,\"work_us_sum\":%.2f,\"work_us_max\":%.2f,\"sleep_us_sum\":%.2f}",
                   i ? "," : "", nm, feel_stage_names[as->stage],
                   (unsigned long long)a->calls, (unsigned long long)a->contended,
                   (double)a->wait_ns_sum / 1000.0, (double)a->wait_ns_max / 1000.0,
                   (double)a->work_ns_sum / 1000.0, (double)a->work_ns_max / 1000.0,
                   (double)a->sleep_ns_sum / 1000.0);
        }
        sb_app(&feel_json_buf, &feel_json_cap, &len, "],\"blockers\":[");
        for (int i = 0; i < fgm.n_blks[ph]; i++) {
            const FeelBlockerStat *b = &fgm.blks[ph][i];
            fmt_blk_name(b->blocker_k, nm, sizeof nm);
            sb_app(&feel_json_buf, &feel_json_cap, &len,
                   "%s{\"blocker\":\"%s\",\"in_hits\":%llu,\"in_wait_us\":%.2f,\"in_max_us\":%.2f,\"all_hits\":%llu,\"all_wait_us\":%.2f,\"all_max_us\":%.2f}",
                   i ? "," : "", nm,
                   (unsigned long long)b->input_hits, (double)b->input_wait_ns / 1000.0, (double)b->input_wait_max / 1000.0,
                   (unsigned long long)b->all_hits, (double)b->all_wait_ns / 1000.0, (double)b->all_wait_max / 1000.0);
        }
        sb_app(&feel_json_buf, &feel_json_cap, &len, "]}");
    }
    sb_app(&feel_json_buf, &feel_json_cap, &len, "},\"trace\":[");
    uint32_t cnt = fgm.trace_count;
    uint32_t start = (fgm.trace_head + FEEL_TRACE_CAP - cnt) % FEEL_TRACE_CAP;
    char nm[160], bnm[160];
    for (uint32_t i = 0; i < cnt; i++) {
        const FeelTraceEv *ev = &fgm.trace[(start + i) % FEEL_TRACE_CAP];
        fmt_blk_name(ev->k, nm, sizeof nm);
        if (ev->wait_ns > 0) fmt_blk_name(ev->blk_k, bnm, sizeof bnm);
        else bnm[0] = 0;
        sb_app(&feel_json_buf, &feel_json_cap, &len,
               "%s[%.3f,%u,\"%s\",\"%s\",%.2f,%.2f,%.2f,\"%s\"]",
               i ? "," : "", ev->t_ms, ev->phase, feel_stage_names[ev->stage], nm,
               (double)ev->wait_ns / 1000.0, (double)ev->work_ns / 1000.0, (double)ev->sleep_ns / 1000.0, bnm);
    }
    sb_app(&feel_json_buf, &feel_json_cap, &len, "]}");
    pthread_mutex_unlock(&feel_stat_mu);
    return (uint32_t)(uintptr_t)feel_json_buf;
}
#endif
