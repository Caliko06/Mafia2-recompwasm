// Fast-forward to a guest time, then real time (test lever, off by default). Included by host/win32.c and
// tools/ffwd/ffwd_test.c, which checks the hand-off: no step back, no zero or NaN frame time, 1.0x after it.
//
// RN_FFWD_UNTIL_S=<guest seconds>: until the guest clock reaches that time, Present does not wait for the screen
// (host/d3d9.c) and each Present moves the guest clock at least RN_FFWD_RATE/60 s (default 2, at most 8) past the
// previous one. A frame that took less real time than that gets the rest as a forward jump (the bonus).
// guest clock = real clock + bonus. The bonus never decreases and stops growing exactly at the target, so the guest
// clock is monotonic, continuous at the hand-off, and runs at 1.0x after it. Each frame's dt is max(real, step): the
// game sees an ordinary frame rate (30 fps at the default rate) while the wall clock runs ahead.
// Why it pays (GOG Chapter 1 run p1, 2026-12-12): from 12 s to 68 s (logos, menus) the main thread spends 74% of its
// time in the 60 Hz screen wait; from 84 s to 140 s (the intro cutscene) it is CPU-bound at about 55 fps.
typedef struct {
    uint64_t until_us;      // guest time of the hand-off (0: off)
    uint64_t step_us;       // least guest time between two Presents
    uint64_t last_us;       // guest time at the previous Present (0: none yet)
    uint32_t presents;      // Presents before the hand-off
    int done;               // the hand-off happened (latched)
} Ffwd;

static void ffwd_config(Ffwd *f, const char *until_s, const char *rate) {
    double u = until_s ? atof(until_s) : 0, r = rate && *rate ? atof(rate) : 2;
    if (!(r >= 1)) r = 1;                    // also NaN
    if (r > 8) r = 8;
    f->until_us = u > 0 && u < 86400 ? (uint64_t)(u * 1e6) : 0;
    f->step_us = (uint64_t)(r * 1e6 / 60 + 0.5);
    f->last_us = 0; f->presents = 0; f->done = 0;
}
// The guest clock: the bonus is read before the real clock, so a value never runs ahead of a concurrent Present.
static inline uint64_t ffwd_now_us(_Atomic uint64_t *bonus, uint64_t (*real_us)(void)) {
    uint64_t b = atomic_load_explicit(bonus, memory_order_relaxed);
    return real_us() + b;
}
// Still fast-forwarding at guest time g.
static inline int ffwd_running(const Ffwd *f, uint64_t g) { return f->until_us && !f->done && g < f->until_us; }
// A Present at guest time g (bonus included): the bonus to add now. Reaching the target latches done.
static uint64_t ffwd_present_bonus(Ffwd *f, uint64_t g) {
    if (!f->until_us || f->done) return 0;
    uint64_t add = f->last_us && g < f->last_us + f->step_us ? f->last_us + f->step_us - g : 0;
    if (g + add >= f->until_us) { add = g < f->until_us ? f->until_us - g : 0; f->done = 1; }
    f->last_us = g + add;
    f->presents++;
    return add;
}
