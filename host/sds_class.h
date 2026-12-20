// Which .sds archives may hold Present() (host/files.c rn_io_sync_world_present), and for how long. Pure C, no host
// dependencies: tools/sds_class_test.c compiles this very header natively.
//
// FLOOR (SDS_CRITICAL): missionscript/, tables/, ground/ (collision), city_univers/. A wait on one stops the guest clock from
//   35 ms on.
// DISTRICT (SDS_DISTRICT): city/, city_crash/ and shops/ (interiors), streamed by proximity. shops/argaraz.sds, the Ch 10.3
//   garage floor, opens 2.25 s after its spawn, inside the window. Interiors used to hold always: a cold 15 MB/s drive past
//   Little Italy and into the Hill of Tara pub froze 780 ms on shops/illia.sds and 768 ms on shops/irish.sds, and with no hold
//   at all Vito still stood on the pub floor. They hold the clock from 35 ms during the spawn
//   window (a fresh chapter or mission: the floor under the spawn is in them), never after it: in steady state the engine reads
//   them as lookahead, ahead of the player. Within the window only a read OPENED in its first 4 s holds: a MacBook Air free.1
//   traverse (30 m/s from the spawn, 2026-12-18) froze 0.5-1.5 s on city/chinatown.sds (opened ~6 s after spawn),
//   shops/illia.sds (~16 s) and city/joesflatvarb.sds (~26 s), 1.3-3.6 s per run in 16 of 18 runs: lookahead of a moving
//   car, not the floor under the spawn. A steady hold (250 ms stall -> 750 ms per Present) froze a 15 MB/s session to 0 fps
//   on every 20 MB district (maintainer diag 2026-12-18T00-20-15; lab cold WAN 150 ms/15 MB/s, 2.2 km across 5 districts at 30 m/s:
//   hold 7 windows < 30 fps, 2 at 0, 3.2 s audio silence; none: 1 window < 30, 0 silence, Vito on the Hill of Tara floor).
// Everything else (cars/, hchar/, script/, traffic/, weapons/, anims, gui, fmv, ...) is entity or visual streaming: a late
//   archive pops in late, it never opens a hole under the player, so it never holds Present().
#pragma once
#include <string.h>
#include <strings.h>

enum { SDS_NONE = 0, SDS_DISTRICT = 1, SDS_CRITICAL = 2, SDS_CLASSES = 3 };
#define SDS_HOLD_MS 35.0            // a wait shorter than this is a cache hit or a LAN: never pauses anything
#define SDS_SPAWN_WINDOW_MS 30000.0
#define SDS_SPAWN_OPEN_MS 4000.0     // a district read opened later than this after the spawn is lookahead
#define SDS_FULL_CAP_MS 2500.0

// The directory right above the file: "game/pc/sds/shops/argaraz.sds" -> "shops" (name, *len). NULL if there is none.
static inline const char *sds_dir_of(const char *real, size_t *len) {
    size_t e = strlen(real);
    while (e && real[e - 1] != '/' && real[e - 1] != '\\') e--;          // e: start of the file name
    if (!e) return NULL;
    size_t d1 = e - 1, d0 = d1;
    while (d0 && real[d0 - 1] != '/' && real[d0 - 1] != '\\') d0--;
    *len = d1 - d0;
    return real + d0;
}
static inline int sds_class(const char *real) {
    if (!real) return SDS_NONE;
    size_t n = strlen(real), len;
    if (n < 4 || strcasecmp(real + n - 4, ".sds") != 0) return SDS_NONE;
    const char *dir = sds_dir_of(real, &len);
    if (!dir) return SDS_NONE;
    static const struct { const char *dir; int cls; } t[] = {
        {"shops", SDS_DISTRICT}, {"missionscript", SDS_CRITICAL}, {"tables", SDS_CRITICAL}, {"ground", SDS_CRITICAL},
        {"city_univers", SDS_CRITICAL}, {"city", SDS_DISTRICT}, {"city_crash", SDS_DISTRICT}};
    for (size_t i = 0; i < sizeof t / sizeof *t; i++)
        if (strlen(t[i].dir) == len && !strncasecmp(dir, t[i].dir, len)) return t[i].cls;
    return SDS_NONE;
}

// How long (ms) Present may stop the guest clock now, 0 = not at all. wait_ms[c]: age of the oldest read waiting on class c
// (<0: none waiting); since_spawn_ms: time since the last chapter or mission start.
static inline double sds_hold_cap_ms(const double wait_ms[SDS_CLASSES], double since_spawn_ms) {
    if (wait_ms[SDS_CRITICAL] >= SDS_HOLD_MS) return SDS_FULL_CAP_MS;
    double d = wait_ms[SDS_DISTRICT];
    if (d < SDS_HOLD_MS) return 0.0;
    return since_spawn_ms < SDS_SPAWN_WINDOW_MS && since_spawn_ms - d < SDS_SPAWN_OPEN_MS ? SDS_FULL_CAP_MS : 0.0;
}
