#pragma once
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/threading.h>
#include <stdint.h>

// A notification returns immediately even on a 15.625 ms timer. Keep watchdogs and indefinite
// waits parked. A short deadline on a measured coarse clock is different: polling is bounded
// by the original deadline, and the caller still checks the predicate and the guest clock.
// Only use for words whose change is the signal (never a wake-only condition variable).
#ifdef RING_TEST
#define host_wait_change(word, value, ms) emscripten_futex_wait(word, value, ms)
#else
int host_coarse_timer(void);
void host_polled(double ms);   // host/threads.c: what this costs in CPU time, in rn_nap_stats
// Polling is CPU time, and some threads ask again for 1 ms for as long as they idle (MsgWaitForMultipleObjects, Sleep(1)
// loops): each thread may poll 100 ms at once and a quarter of the time after that, then it parks and takes the tick.
#ifndef HOST_POLL_DEFINED
struct HostPoll { double credit, at; };
extern _Thread_local struct HostPoll host_poll;   // host/threads.c
#endif
static inline int host_may_poll(double now) {
    double credit = host_poll.credit + (now > host_poll.at ? (now - host_poll.at) / 4 : 0);
    host_poll.credit = credit < 100 ? credit : 100;
    host_poll.at = now;
    return host_poll.credit > 0;
}
static inline void host_wait_change(void *word, uint32_t value, double ms) {
    if (ms > 0 && ms <= 2 && host_coarse_timer()) {
        double t0 = emscripten_get_now(), now = t0;
        if (!host_may_poll(t0)) { emscripten_futex_wait(word, value, ms); return; }
        while (__atomic_load_n((uint32_t *)word, __ATOMIC_ACQUIRE) == value && (now = emscripten_get_now()) < t0 + ms) {}
        host_poll.credit -= now - t0;
        host_polled(now - t0);
        return;
    }
    emscripten_futex_wait(word, value, ms);
}
#endif
#endif
