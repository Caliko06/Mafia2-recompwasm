// binkw32.dll HLE for Mafia II (17 imported APIs + BinkCopyToBufferRect/BinkSetPan over .bkm v1/v2/v3 packs + pl_mpeg).
#include <ctype.h>
#include <pthread.h>
#include <time.h>
#include "bink.h"
#define PL_MPEG_IMPLEMENTATION
#include <strings.h>
#include "pl_mpeg.h"

#define ONCE(...) do { static int once_; if (!once_++) rn_log(__VA_ARGS__); } while (0)

enum {
    B_WIDTH = 0x00, B_HEIGHT = 0x04, B_FRAMES = 0x08, B_FRAMENUM = 0x0c,
    B_LASTFRAMENUM = 0x10, B_FRAMERATE = 0x14, B_FRAMERATEDIV = 0x18,
    B_OPENFLAGS = 0x20, B_NUMTRACKS = 0xe0, B_SIZE = 0x400
};
#define BINKSNDTRACK 0x4000u
enum { BINK_CATCHUP = 3, BINK_MAX_MOVIES = 16, BINK_MAX_TRACKS = 16, BINK_MIX_RATE = 44100 };

typedef struct {
    uint32_t id;        // Bink track ID from .bik header (0 = music/SFX, 4..10 = language dialogue)
    uint32_t codec;     // 1 = MP2 (pl_mpeg), 2 = float32 PCM
    uint32_t rate;      // source sample rate (Hz)
    uint32_t ch;        // 1 = mono, 2 = stereo
    uint32_t samples;   // valid output frames (after pre_skip)
    uint32_t pre_skip;  // MP2 encoder+decoder priming samples to discard at start/rewind
    uint32_t off;       // byte offset in .bkm pack
    uint32_t len;       // byte length in .bkm pack
    int active;         // selected by BinkSetSoundTrack (or default track 0) and loaded
    uint8_t *data;      // compressed MP2 bytes or float32 PCM buffer
    plm_audio_t *audio; // MP2 decoder (codec == 1)
    const float *pcm;   // decoded frame pointer (codec == 1) or data base (codec == 2)
    uint32_t pcm_n, pcm_at;
    uint32_t src_pos;   // decoded valid source frames consumed so far
    double resamp_frac; // fractional source position for rate != BINK_MIX_RATE
    float cur_l, cur_r, nxt_l, nxt_r;
    int has_cur, has_nxt;
    float gain;         // BinkSetVolume: 32768 -> 1.0f
    float pan_l, pan_r; // BinkSetPan: 32768 -> (1.0f, 1.0f)
    uint32_t have;      // bytes of data that arrived (in order)
    int io;             // slot of the request in flight (web_async_read), -1 none
    uint32_t io_n, fails;
} BinkTrack;

typedef struct {
    uint32_t guest;
    char path[600];
    FILE *f;
    uint32_t frames, w, h, num, den, rate, ch, samples;
    uint64_t v_off, v_len, v_pos;
    uint8_t *chunk;
    plm_video_t *video;
    plm_frame_t *last_frame;
    uint32_t decoded;
    uint8_t *bgra;
    int bgra_dirty;
    uint32_t num_tracks;
    uint32_t active_tracks;
    BinkTrack tracks[BINK_MAX_TRACKS];
    uint32_t played;           // 44.1 kHz output frames mixed since start/wrap
    uint32_t total_out_frames; // expected total 44.1 kHz frames for audio clock end detection
    uint64_t t0;
    uint64_t pause_t0;
    int started;               // latched on first BinkDoFrame so audio waits for texture setup
    int skip, paused, story;   // story: a film the player may skip (anything but the menu's background)
    int audio_clock_active;    // 1 once bink_mix has produced samples for this movie
    int audio_ended;
    uint32_t mix_samples;
    uint64_t mix_wall_us;
    uint64_t audio_end_us;
    uint64_t audio_end_wall;
    uint32_t catchup;
    uint32_t frame_buffers;
    int io_busy;
    // The next frame or sound has not arrived: the last picture stays (black before the first), the clock stands still and the
    // game goes on presenting. hold_t0 = since when.
    int hold;
    uint64_t hold_t0;
} Movie;

static Movie movies[BINK_MAX_MOVIES];
static pthread_mutex_t amx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t snd_open, snd_tracks;
static uint32_t snd_track_ids[BINK_MAX_TRACKS];
static uint32_t bink_lead_frames;
static uint32_t bink_opens_cnt, bink_closes_cnt;
static int bink_logos_closed, bink_menu_opened;
int bink_boot_ready(void) {
    if (__atomic_load_n(&bink_menu_opened, __ATOMIC_ACQUIRE)) return 2;
    return __atomic_load_n(&bink_logos_closed, __ATOMIC_ACQUIRE) ? 1 : 0;
}
void bink_stats(uint32_t *active_out, uint32_t *opens_out, uint32_t *closes_out) {
    uint32_t act = 0;
    pthread_mutex_lock(&amx);
    for (int k = 0; k < BINK_MAX_MOVIES; k++) if (movies[k].guest) act++;
    pthread_mutex_unlock(&amx);
    if (active_out) *active_out = act;
    if (opens_out) *opens_out = bink_opens_cnt;
    if (closes_out) *closes_out = bink_closes_cnt;
}

void dsound_start(void);
void bink_set_lead_frames(uint32_t lead) { __atomic_store_n(&bink_lead_frames, lead, __ATOMIC_RELAXED); }
static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static int movie_skipped(const char *base) {
    static const char *list = NULL;
    static int init = 0, chapter = 0, menus = 0;
    if (!init) {
        list = getenv("RN_MOVIE_SKIP");
        if (!list) {
            const char *ch = getenv("RN_CHAPTER");
            if (ch && *ch) {
                list = "1"; chapter = 1;
                // F9 / Quick Resume starts inside the chapter. The first menu
                // movie in this process is already the player's return to it.
                menus = getenv("RN_SNAP_LOAD") != NULL;
            }
        }
        init = 1;
    }
    if (!list || !*list) return 0;
    char nm[64]; size_t k = 0;
    for (const char *p = base; *p && *p != '.' && k < sizeof nm - 1; p++) nm[k++] = (char)tolower((unsigned char)*p);
    nm[k] = 0;
    // A chapter start skips the menu's video once, on the way in. Back in the main menu it plays: skipped, the menu showed the
    // never-written plane buffers as green noise.
    if (chapter && !strcmp(nm, "menubackground") && menus++) return 0;
    for (const char *p = list; *p; ) {
        while (*p == ',' || *p == ' ') p++;
        const char *e = p;
        while (*e && *e != ',' && *e != ' ') e++;
        if (*p == '*' || ((size_t)(e - p) == 1 && *p == '1')) return 1;
        if ((size_t)(e - p) == k && strncasecmp(p, nm, k) == 0) return 1;
        p = e;
    }
    return 0;
}

// The page's "Skip" button (web/skip.js): is a film playing, and end it. The game sees its last frame and goes on by itself.
int bink_story_playing(int skip) {
    int on = 0;
    pthread_mutex_lock(&amx);
    for (int k = 0; k < BINK_MAX_MOVIES; k++) {
        Movie *m = &movies[k];
        if (!m->guest || !m->story || !m->started || m->skip || m->paused) continue;
        on = 1;
        if (skip) m->skip = 1;
    }
    pthread_mutex_unlock(&amx);
    return on;
}

// The main menu is a cutscene to the engine too: the film behind it. Skipping that one leaves black letters on black (seen 2026-12-29).
int bink_menu_open(void) {
    int on = 0;
    pthread_mutex_lock(&amx);
    for (int k = 0; k < BINK_MAX_MOVIES; k++) on |= movies[k].guest && !movies[k].story;
    pthread_mutex_unlock(&amx);
    return on;
}

// A call on a movie that is no longer open does nothing: every caller takes NULL as "nothing to do". It used to halt, and a
// player's game died 8 s into the intro on it (field, main1224s), where the worst a lost movie call can cost is the movie.
static Movie *movie_of(Ctx *c, uint32_t bnk) {
    for (int k = 0; k < BINK_MAX_MOVIES; k++) if (bnk && movies[k].guest == bnk) return &movies[k];
    static unsigned said;
    if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 8)
        rn_log("bink: %08x is not an open Bink handle (ret %08x), ignored", bnk, ld(c, c->r[ESP], 4));
    return NULL;
}

#ifdef __EMSCRIPTEN__
void files_load(void);
int web_read(const char *real, double off, uint8_t *dst, int n);
void web_video_start(const char *real, uint64_t end);
int64_t web_cached_read(const char *real, uint64_t size, uint64_t off, uint8_t *dst, uint32_t n, int video);
int web_video_have(const char *real, uint64_t end, uint64_t off, uint32_t n);
int web_async_read(const char *real, uint64_t off, uint8_t *dst, uint32_t n);
int web_async_got(int slot, int *got);
#define MOVIES "movies"
#else
#define MOVIES "build/movies"
#endif

static int pack_read(Movie *m, uint64_t off, uint8_t *dst, uint32_t n) {
#ifdef __EMSCRIPTEN__
    char path[sizeof m->path];
    snprintf(path, sizeof path, "%s", m->path);
    files_load();
    gil_release();
    int got = web_read(path, (double)off, dst, (int)n);
    gil_acquire();
    return got == (int)n;
#else
    return m->f && !fseeko(m->f, (off_t)off, SEEK_SET) && fread(dst, 1, n, m->f) == n;
#endif
}

enum { CHUNK = 256 << 10 };
static void video_feed(plm_buffer_t *b, void *user) {
    Movie *m = user;
    uint32_t n = m->v_len - m->v_pos < CHUNK ? (uint32_t)(m->v_len - m->v_pos) : CHUNK;
    if (!n) { plm_buffer_signal_end(b); return; }
#ifdef __EMSCRIPTEN__
    int ok = web_cached_read(m->path, m->v_off + m->v_len, m->v_off + m->v_pos, m->chunk, n, 1) == n;
#else
    int ok = pack_read(m, m->v_off + m->v_pos, m->chunk, n);
#endif
    if (!ok) {
        m->v_pos = m->v_len;
        plm_buffer_signal_end(b);
        return;
    }
    plm_buffer_write(b, m->chunk, n);
    m->v_pos += n;
}
static void video_start(Movie *m) {
    plm_buffer_t *b = plm_buffer_create_with_capacity(2 * CHUNK);
    plm_buffer_set_load_callback(b, video_feed, m);
    m->v_pos = 0; m->decoded = 0; m->last_frame = NULL; m->bgra_dirty = 0;
    m->video = plm_video_create_with_buffer(b, 1);
    plm_video_set_no_delay(m->video, 1);
}

static void track_skip_priming(BinkTrack *tr) {
    if (tr->codec != 1 || !tr->audio) return;
    uint32_t rem = tr->pre_skip;
    while (rem > 0) {
        if (tr->pcm_at >= tr->pcm_n) {
            plm_samples_t *s = plm_audio_decode(tr->audio);
            if (!s) { tr->pcm = NULL; tr->pcm_n = tr->pcm_at = 0; break; }
            tr->pcm = s->interleaved; tr->pcm_n = s->count; tr->pcm_at = 0;
        }
        uint32_t take = tr->pcm_n - tr->pcm_at;
        if (take > rem) take = rem;
        tr->pcm_at += take;
        rem -= take;
    }
}

// The sound of a movie comes in pieces while it plays: two whole tracks (up to 7.9 MB) read inside BinkOpen froze the game
// 0.25 s on a LAN and for the whole download elsewhere. AUDIO_FIRST is 2 s of the densest track.
enum { AUDIO_FIRST = 64 << 10, AUDIO_PIECE = 512 << 10, AUDIO_MARGIN = 16 << 10, HOLD_MAX_US = 10000000 };
static void track_begin(BinkTrack *tr) {            // the first piece is here
    if (tr->codec == 2) { tr->pcm = (const float *)tr->data; tr->pcm_n = tr->samples; tr->pcm_at = 0; return; }
    tr->audio = plm_audio_create_with_buffer(plm_buffer_create_with_memory(tr->data, tr->len, 0), 1);
    track_skip_priming(tr);
}
static int track_ready(const BinkTrack *tr, uint32_t n) {       // n more source frames can be mixed without running out
    if (!tr->active || tr->have >= tr->len) return 1;
    if (!tr->have) return 0;
    if (tr->codec == 2) return (uint64_t)(tr->pcm_at + n) * tr->ch * 4 <= tr->have;
    return tr->audio && (tr->audio->buffer->bit_index >> 3) + AUDIO_MARGIN <= tr->have;
}
#ifdef __EMSCRIPTEN__
// Buffers a closed movie left with a request still writing into them.
static struct { uint8_t *data; int io; } orphans[BINK_MAX_MOVIES * 2];
static void orphans_reap(void) {
    for (size_t i = 0; i < sizeof orphans / sizeof orphans[0]; i++) {
        int got;
        if (orphans[i].data && web_async_got(orphans[i].io, &got)) { free(orphans[i].data); orphans[i].data = NULL; }
    }
}
static void orphan_add(uint8_t *data, int io) {
    for (;;) {
        orphans_reap();
        for (size_t i = 0; i < sizeof orphans / sizeof orphans[0]; i++)
            if (!orphans[i].data) { orphans[i].data = data; orphans[i].io = io; return; }
        nanosleep(&(struct timespec){0, 1000000L}, NULL);
    }
}
static void audio_pump(Movie *m) {
    for (uint32_t i = 0; i < m->num_tracks; i++) {
        BinkTrack *tr = &m->tracks[i];
        if (!tr->active || tr->have >= tr->len) continue;
        int got;
        if (tr->io >= 0) {
            if (!web_async_got(tr->io, &got)) continue;
            tr->io = -1;
            pthread_mutex_lock(&amx);
            if (got == (int)tr->io_n) {
                int first = !tr->have;
                tr->have += tr->io_n;
                tr->fails = 0;
                if (first) track_begin(tr);
            } else if (++tr->fails > 5) {           // the rest of this track is lost: it ends here, the picture goes on
                rn_log("bink: %s track %u stops at %u of %u bytes", m->path, tr->id, tr->have, tr->len);
                tr->len = tr->have;
                if (tr->audio) tr->audio->buffer->length = tr->have;
                if (tr->codec == 2) tr->samples = tr->have / (tr->ch * 4);
                if (!tr->have) { tr->active = 0; m->active_tracks--; }
            }
            pthread_mutex_unlock(&amx);
        }
        if (tr->active && tr->have < tr->len) {
            uint32_t n = tr->len - tr->have, cap = tr->have ? AUDIO_PIECE : AUDIO_FIRST;
            tr->io_n = n < cap ? n : cap;
            tr->io = web_async_read(m->path, tr->off + tr->have, tr->data + tr->have, tr->io_n);
        }
    }
}
#else
static void audio_pump(Movie *m) { (void)m; }
#endif

static void track_rewind(BinkTrack *tr) {
    if (!tr->active) return;
    tr->src_pos = 0;
    tr->resamp_frac = 0.0;
    tr->has_cur = tr->has_nxt = 0;
    if (tr->codec == 1 && tr->audio) {
        plm_audio_rewind(tr->audio);
        tr->pcm = NULL; tr->pcm_n = tr->pcm_at = 0;
        track_skip_priming(tr);
    } else if (tr->codec == 2) {
        tr->pcm = (const float *)tr->data;
        tr->pcm_n = tr->samples;
        tr->pcm_at = 0;
    }
}

static int track_next_src(BinkTrack *tr, float *l, float *r) {
    if (tr->src_pos >= tr->samples) return 0;
    if (tr->codec == 2) {
        uint32_t idx = tr->pcm_at++;
        if (tr->ch == 2) { *l = tr->pcm[2 * idx]; *r = tr->pcm[2 * idx + 1]; }
        else { *l = *r = tr->pcm[idx]; }
        tr->src_pos++;
        return 1;
    }
    if (tr->pcm_at >= tr->pcm_n) {
        plm_samples_t *s = plm_audio_decode(tr->audio);
        if (!s) { tr->src_pos = tr->samples; return 0; }
        tr->pcm = s->interleaved; tr->pcm_n = s->count; tr->pcm_at = 0;
    }
    *l = tr->pcm[2 * tr->pcm_at];
    *r = tr->pcm[2 * tr->pcm_at + 1];
    tr->pcm_at++;
    tr->src_pos++;
    return 1;
}

static int track_read_44k(BinkTrack *tr, float *l, float *r) {
    if (tr->rate == BINK_MIX_RATE) return track_next_src(tr, l, r);
    // Linear resampling for non-44.1 kHz tracks (e.g., 48000 Hz MenuBackground2.bik if unresampled).
    if (!tr->has_cur) {
        if (!track_next_src(tr, &tr->cur_l, &tr->cur_r)) return 0;
        tr->has_cur = 1;
    }
    if (!tr->has_nxt) {
        if (track_next_src(tr, &tr->nxt_l, &tr->nxt_r)) tr->has_nxt = 1;
        else { tr->nxt_l = tr->cur_l; tr->nxt_r = tr->cur_r; }
    }
    float f = (float)tr->resamp_frac;
    *l = tr->cur_l + (tr->nxt_l - tr->cur_l) * f;
    *r = tr->cur_r + (tr->nxt_r - tr->cur_r) * f;
    tr->resamp_frac += (double)tr->rate / (double)BINK_MIX_RATE;
    while (tr->resamp_frac >= 1.0) {
        tr->resamp_frac -= 1.0;
        if (!tr->has_nxt) { tr->has_cur = 0; break; }
        tr->cur_l = tr->nxt_l; tr->cur_r = tr->nxt_r;
        if (!track_next_src(tr, &tr->nxt_l, &tr->nxt_r)) tr->has_nxt = 0;
    }
    return 1;
}

static int track_id_selected(uint32_t id) {
    uint32_t n = snd_tracks < BINK_MAX_TRACKS ? snd_tracks : BINK_MAX_TRACKS;
    for (uint32_t i = 0; i < n; i++) if (snd_track_ids[i] == id) return 1;
    return 0;
}

static void movie_free(Movie *m) {
    if (m->video) plm_video_destroy(m->video);
    for (uint32_t i = 0; i < m->num_tracks && i < BINK_MAX_TRACKS; i++) {
        if (m->tracks[i].audio) plm_audio_destroy(m->tracks[i].audio);
#ifdef __EMSCRIPTEN__
        if (m->tracks[i].active && m->tracks[i].io >= 0 && m->tracks[i].data) { orphan_add(m->tracks[i].data, m->tracks[i].io); continue; }
#endif
        free(m->tracks[i].data);
    }
#ifndef __EMSCRIPTEN__
    if (m->f) fclose(m->f);
#endif
    free(m->chunk); free(m->bgra);
}

static uint64_t movie_elapsed_us(Movie *m) {
    pthread_mutex_lock(&amx);
    int started = m->started;
    int audio_clk = m->audio_clock_active;
    int ended = m->audio_ended;
    uint64_t t0 = m->t0;
    uint32_t mix_samples = m->mix_samples;
    uint64_t mix_wall_us = m->mix_wall_us;
    uint64_t end_us = m->audio_end_us;
    uint64_t end_wall = m->audio_end_wall;
    pthread_mutex_unlock(&amx);
    if (!started) return 0;
    uint64_t now = now_us();
    if (audio_clk) {
        if (ended) return end_us + (now > end_wall ? now - end_wall : 0);
        int64_t lead = (int64_t)__atomic_load_n(&bink_lead_frames, __ATOMIC_RELAXED);
        int64_t heard = (int64_t)mix_samples - lead;
        int64_t base_us = (heard * 1000000ll) / (int64_t)BINK_MIX_RATE;
        int64_t dt = now > mix_wall_us ? (int64_t)(now - mix_wall_us) : 0;
        // Normal jitter between mixer ticks: clamp extrapolation to 100 ms.
        // Stall fallback: if the mixer hasn't ticked for >500 ms, advance by wall time so movies never hang.
        if (dt > 100000 && dt <= 500000) dt = 100000;
        int64_t total = base_us + dt;
        return total > 0 ? (uint64_t)total : 0;
    }
    return now > t0 ? now - t0 : 0;
}

static uint32_t BinkOpen_(Ctx *c) {
    const char *name = G(ARG(0));
    uint32_t flags = ARG(1);
    Movie *m = NULL;
    for (int k = 0; k < BINK_MAX_MOVIES && !m; k++) if (!movies[k].guest) m = &movies[k];
    if (!m) return 0;
    Movie t = {0};
    const char *base = name;
    for (const char *p = name; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') base = p + 1;
    int len = snprintf(t.path, sizeof t.path, "%s/", getenv("RN_MOVIES") ? getenv("RN_MOVIES") : MOVIES);
    for (const char *p = base; *p && *p != '.' && len < (int)sizeof t.path - 5; p++) t.path[len++] = (char)tolower((unsigned char)*p);
    snprintf(t.path + len, sizeof t.path - len, ".bkm");
    uint8_t h[64 + BINK_MAX_TRACKS * 32];                   // the header and, in every pack, the track table right after it
    uint32_t ver = 0, a_off = 0, a_len = 0, hdr_tracks = 0;
#ifndef __EMSCRIPTEN__
    t.f = fopen(t.path, "rb");
    if (t.f)
#endif
    if (pack_read(&t, 0, h, sizeof h) && !memcmp(h, "BKM1", 4)) {
        ver = u32(h + 4);
        if (ver >= 1 && ver <= 3) {
            t.frames = u32(h + 8); t.w = u32(h + 12); t.h = u32(h + 16); t.num = u32(h + 20); t.den = u32(h + 24);
            t.rate = u32(h + 28); t.ch = u32(h + 32); t.samples = u32(h + 36);
            t.v_off = u32(h + 40); t.v_len = u32(h + 44);
            a_off = u32(h + 48); a_len = u32(h + 52);
            hdr_tracks = u32(h + 60);
        }
    }
    if (!t.frames || !t.num || !t.den) {
        rn_log("bink: BinkOpen(%s, %08x) -> NULL (missing pack %s)", name, flags, t.path);
        movie_free(&t);
        return 0;
    }

    t.skip = movie_skipped(base);
    t.story = strncasecmp(base, "menubackground", 14) != 0;
#ifdef __EMSCRIPTEN__
    if (!t.skip) web_video_start(t.path, t.v_off + t.v_len);
#endif
    // Populate track metadata from v1/v2 (single track) or v3 (multi-track table).
    if (ver == 3) {
        uint32_t nt = hdr_tracks <= BINK_MAX_TRACKS ? hdr_tracks : BINK_MAX_TRACKS;
        uint8_t far_tbl[BINK_MAX_TRACKS * 32], *tbl = a_off == 64 ? h + 64 : far_tbl;
        if (nt > 0 && a_len >= nt * 32 && (tbl != far_tbl || pack_read(&t, a_off, tbl, nt * 32))) {
            t.num_tracks = nt;
            for (uint32_t i = 0; i < nt; i++) {
                const uint8_t *e = tbl + i * 32;
                BinkTrack *tr = &t.tracks[i];
                tr->id = u32(e + 0); tr->codec = u32(e + 4); tr->rate = u32(e + 8); tr->ch = u32(e + 12);
                tr->samples = u32(e + 16); tr->pre_skip = u32(e + 20); tr->off = u32(e + 24); tr->len = u32(e + 28);
                tr->gain = 1.0f; tr->pan_l = 1.0f; tr->pan_r = 1.0f;
            }
        }
    } else if (a_len > 0 && t.rate > 0) {
        t.num_tracks = 1;
        BinkTrack *tr = &t.tracks[0];
        tr->id = 0; tr->codec = ver; tr->rate = t.rate; tr->ch = t.ch ? t.ch : 2;
        tr->samples = t.samples; tr->pre_skip = 0; tr->off = a_off; tr->len = a_len;
        tr->gain = 1.0f; tr->pan_l = 1.0f; tr->pan_r = 1.0f;
    }

    // Load only tracks selected by BinkSetSoundTrack (or default track 0 when BINKSNDTRACK is not set).
    // A skipped movie ends at once: its audio (2 whole tracks) was a quarter of a second of frozen game for nothing.
    int sound_ok = !t.skip && snd_open && t.num_tracks > 0 && !((flags & BINKSNDTRACK) && !snd_tracks);
    if (sound_ok) {
        for (uint32_t i = 0; i < t.num_tracks; i++) {
            BinkTrack *tr = &t.tracks[i];
            int want = (flags & BINKSNDTRACK) ? track_id_selected(tr->id) : (i == 0);
            if (!want || !tr->len || (tr->codec != 1 && tr->codec != 2) || tr->rate < 8000 || tr->rate > 96000) continue;
            if (tr->ch != 1 && tr->ch != 2) continue;
            if (tr->codec == 2 && (uint64_t)tr->samples * tr->ch * 4 > tr->len) continue;
            tr->data = malloc(tr->len);
            if (!tr->data) continue;
            tr->io = -1;
#ifdef __EMSCRIPTEN__
            tr->io_n = tr->len < AUDIO_FIRST ? tr->len : AUDIO_FIRST;
            tr->io = web_async_read(t.path, tr->off, tr->data, tr->io_n);
#endif
            if (tr->io < 0) {                       // a file only a synchronous read can serve
                if (!pack_read(&t, tr->off, tr->data, tr->len)) { free(tr->data); tr->data = NULL; continue; }
                tr->have = tr->len;
                track_begin(tr);
            }
            tr->active = 1;
            t.active_tracks++;
            uint32_t out_n = tr->rate == BINK_MIX_RATE ? tr->samples
                             : (uint32_t)((uint64_t)tr->samples * BINK_MIX_RATE / tr->rate);
            if (out_n > t.total_out_frames) t.total_out_frames = out_n;
        }
    }

    if (!t.skip) t.chunk = malloc(CHUNK);
    uint32_t g = guest_alloc(B_SIZE);
    memset(c->mem + g, 0, B_SIZE);
    uint32_t f[] = {t.w, t.h, t.frames, 1, 0, t.num, t.den};
    memcpy(c->mem + g, f, sizeof f);
    memcpy(c->mem + g + B_OPENFLAGS, &flags, 4);
    memcpy(c->mem + g + B_NUMTRACKS, &t.num_tracks, 4);
    t.guest = g;
    t.started = 0;  // audio & clock start on first BinkDoFrame (after GPU YUV texture setup)
    t.io_busy = 1;
    pthread_mutex_lock(&amx);
    *m = t;
    bink_opens_cnt++;
    pthread_mutex_unlock(&amx);
#ifndef __EMSCRIPTEN__
    if (!m->skip) video_start(m);                   // on the web at the first DoFrame that finds its first block (movie_waits)
#endif
    pthread_mutex_lock(&amx);
    m->t0 = now_us();
    m->io_busy = 0;
    pthread_mutex_unlock(&amx);
    if (m->active_tracks) dsound_start();
    if (strstr(m->path, "menubackground.bkm"))
        __atomic_store_n(&bink_menu_opened, 1, __ATOMIC_RELEASE);
    rn_log("bink: BinkOpen(%s) -> %08x (%ux%u, %u frames, v%u, %u/%u tracks active%s)",
           name, g, m->w, m->h, m->frames, ver, m->active_tracks, m->num_tracks,
           m->skip ? ", SKIPPED" : "");
    return g;
}

static uint32_t BinkClose_(Ctx *c) {
    if (!ARG(0)) return 0;
    Movie *m = movie_of(c, ARG(0));
    if (!m) return 0;
    // Wait cleanly if another thread is mid-pack_read on this movie (GIL dropped during HTTP fetch).
    for (;;) {
        pthread_mutex_lock(&amx);
        if (!m->io_busy) break;
        pthread_mutex_unlock(&amx);
        gil_release();
        struct timespec ts = {0, 1000000L};
        nanosleep(&ts, NULL);
        gil_acquire();
    }
    Movie t = *m; memset(m, 0, sizeof *m);
    bink_closes_cnt++;
    uint32_t act = 0;
    for (int k = 0; k < BINK_MAX_MOVIES; k++) if (movies[k].guest) act++;
    pthread_mutex_unlock(&amx);
    if (strstr(t.path, "logos.bkm"))
        __atomic_store_n(&bink_logos_closed, 1, __ATOMIC_RELEASE);
    rn_log("bink: BinkClose(%08x %s, decoded %u/%u, active %u)", t.guest, t.path, t.decoded, t.frames, act);
    movie_free(&t);
    guest_free(t.guest);
    return 0;
}

#include "bink_planes.inc"
// 1 while the picture or the sound of the next frame is still on its way. After HOLD_MAX_US the old way: read and wait.
static int movie_waits(Ctx *c, Movie *m, uint32_t fn) {
#ifdef __EMSCRIPTEN__
    audio_pump(m);
    int waits = 0;
    uint64_t now = now_us(), left = m->video ? m->v_len - m->v_pos : m->v_len, at = m->video ? m->v_pos : 0;
    if (fn > m->decoded && left && (!m->video || plm_buffer_get_remaining(m->video->buffer) < CHUNK / 2))
        waits = !web_video_have(m->path, m->v_off + m->v_len, m->v_off + at, left < CHUNK ? (uint32_t)left : CHUNK);
    pthread_mutex_lock(&amx);
    for (uint32_t i = 0; i < m->num_tracks && !waits; i++) waits = !m->started && !track_ready(&m->tracks[i], BINK_MIX_RATE / 4);
    if (waits && !m->hold) { m->hold = 1; m->hold_t0 = now; }
    if (waits && now - m->hold_t0 > HOLD_MAX_US) waits = 0;
    if (!waits && m->hold) {
        uint64_t held = now - m->hold_t0;
        m->hold = 0;
        m->t0 += held; m->mix_wall_us = now;
        if (m->audio_ended) m->audio_end_wall += held;
        if (held > 50000) rn_log("bink: %s waited %u ms for its data at frame %u, the game kept running", m->path, (uint32_t)(held / 1000), fn);
    }
    pthread_mutex_unlock(&amx);
    if (waits && !m->decoded && m->frame_buffers) {             // never written planes are green: black until the first frame
        uint32_t nbuf = ld(c, m->frame_buffers, 4);
        for (uint32_t k = 0; k < nbuf && k < 2; k++) for (int p = 0; p < 3; p++) {
            uint32_t pl = m->frame_buffers + 0x18 + k * 48 + p * 12, a = ld(c, pl + 4, 4), pitch = ld(c, pl + 8, 4), rows = p ? m->h / 2 : m->h;
            if (a && a + (uint64_t)pitch * rows <= c->memsz) memset(c->mem + a, p ? 128 : 16, (size_t)pitch * rows);
        }
    }
    if (!waits && !m->video) video_start(m);
    return waits;
#else
    (void)c; (void)m; (void)fn;
    return 0;
#endif
}

static uint32_t BinkDoFrame_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    if (!m) return 0;
    uint32_t fn = ld(c, m->guest + B_FRAMENUM, 4);
    if (m->skip) { st(c, m->guest + B_LASTFRAMENUM, fn, 4); return 0; }
    if (movie_waits(c, m, fn)) return 0;
    if (!m->started) {
        pthread_mutex_lock(&amx);
        if (!m->started) {
            m->t0 = now_us();
            m->mix_wall_us = m->t0;
            m->started = 1;
        }
        pthread_mutex_unlock(&amx);
    }
    pthread_mutex_lock(&amx);
    m->io_busy++;
    pthread_mutex_unlock(&amx);
    if (fn < m->decoded) { m->last_frame = NULL; plm_video_destroy(m->video); video_start(m); }
    plm_frame_t *f = NULL;
    while (m->decoded < fn && (f = plm_video_decode(m->video))) m->decoded++;
    pthread_mutex_lock(&amx);
    m->io_busy--;
    pthread_mutex_unlock(&amx);
    if (f) {
        if (m->frame_buffers) {
            uint32_t nbuf = ld(c, m->frame_buffers, 4);
            if (nbuf) {
                uint32_t slot = (fn - 1) % nbuf;
                st(c, m->frame_buffers + 0x14, slot, 4);
                uint32_t planes = m->frame_buffers + 0x18 + slot * 48;
                copy_plane(c, planes, &f->y, m->w, m->h);
                copy_plane(c, planes + 12, &f->cr, m->w / 2, m->h / 2);
                copy_plane(c, planes + 24, &f->cb, m->w / 2, m->h / 2);
            }
        }
        // Defer software YUV->BGRA conversion until BinkCopyToBufferRect is actually called
        // (Mafia II renders exclusively via GPU YUV shaders through BinkRegisterFrameBuffers).
        m->last_frame = f;
        m->bgra_dirty = 1;
    }
    st(c, m->guest + B_LASTFRAMENUM, fn, 4);
    return 0;
}

static uint32_t BinkNextFrame_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    if (!m) return 0;
    uint32_t fn = ld(c, m->guest + B_FRAMENUM, 4) + 1;
    if (m->skip) { st(c, m->guest + B_FRAMENUM, m->frames, 4); return 0; }
    // One frame per call, as binkw32: catch-up is the game's own ShouldSkip loop (0x18deedc..0x18def11).
    // A wrap restarts the clock and rewinds all active audio tracks for looping movies.
    if (fn > m->frames) {
        fn = 1;
        pthread_mutex_lock(&amx);
        m->t0 = now_us();
        m->played = 0;
        m->audio_clock_active = 0;
        m->audio_ended = 0;
        m->mix_samples = 0;
        m->mix_wall_us = m->t0;
        for (uint32_t i = 0; i < m->num_tracks; i++) track_rewind(&m->tracks[i]);
        pthread_mutex_unlock(&amx);
    }
    st(c, m->guest + B_FRAMENUM, fn, 4);
    return 0;
}

static uint32_t BinkWait_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    if (m) m->catchup = 0;
    if (!m || m->skip || m->paused) return 0;
    if (m->hold) return 1;
    uint64_t fn = ld(c, m->guest + B_FRAMENUM, 4);
    return movie_elapsed_us(m) < (fn - 1) * 1000000ull * m->den / m->num;
}

static uint32_t BinkShouldSkip_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    // The game loops DoFrame; while (ShouldSkip) { NextFrame; DoFrame; } before each present.
    // Behind by more than decode can recover, an uncapped answer never returns to the present
    // (logos froze under load), and past the last frame NextFrame wraps before the game reads the end.
    if (!m || m->skip || m->paused || m->hold) return 0;
    uint64_t fn = ld(c, m->guest + B_FRAMENUM, 4);
    if (fn >= m->frames || m->catchup >= BINK_CATCHUP) return 0;
    uint64_t due = movie_elapsed_us(m) * m->num / (1000000ull * m->den) + 1;
    if (due <= fn + 1) return 0;
    m->catchup++;
    return 1;
}

static uint32_t BinkPause_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    if (!m) return 0;
    int want = ARG(1) != 0;
    pthread_mutex_lock(&amx);
    if (want && !m->paused) {
        m->paused = 1;
        m->pause_t0 = now_us();
    } else if (!want && m->paused) {
        uint64_t now = now_us();
        uint64_t dt = now > m->pause_t0 ? now - m->pause_t0 : 0;
        m->t0 += dt;
        m->mix_wall_us += dt;
        if (m->audio_ended) m->audio_end_wall += dt;
        m->paused = 0;
    }
    int res = m->paused;
    pthread_mutex_unlock(&amx);
    return (uint32_t)res;
}

static uint32_t BinkCopyToBufferRect_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    if (!m) return 0;
    uint32_t dest = ARG(1), pitch = ARG(2), dh = ARG(3), dx = ARG(4), dy = ARG(5),
             sx = ARG(6), sy = ARG(7), sw = ARG(8), sh = ARG(9), type = ARG(10) & 15;
    static const int bpp[16] = {1, 3, 3, 4, 4, 4, 4, 2, 2, 2, 2, 2, 2};
    if (type == 0 || type > 12 || sx >= m->w || sy >= m->h) return 0;
    if (sw > m->w - sx) sw = m->w - sx;
    if (sh > m->h - sy) sh = m->h - sy;
    if (dh && sh > dh - dy) sh = dh > dy ? dh - dy : 0;
    if (!m->bgra) {
        m->bgra = calloc((size_t)m->w * m->h, 4);
        if (!m->bgra) return 0;
    }
    if (m->bgra_dirty && m->last_frame) {
        plm_frame_to_bgra(m->last_frame, m->bgra, (int)m->w * 4);
        m->bgra_dirty = 0;
    }
    for (uint32_t y = 0; y < sh; y++) {
        const uint8_t *s = m->bgra + ((size_t)(sy + y) * m->w + sx) * 4;
        uint8_t *d = c->mem + dest + (dy + y) * pitch + dx * bpp[type];
        if (type == 3 || type == 5) {
            memcpy(d, s, (size_t)sw * 4);
            continue;
        }
        for (uint32_t x = 0; x < sw; x++, s += 4) {
            uint32_t b = s[0], g = s[1], r = s[2];
            switch (type) {
            case 1: d[0] = b; d[1] = g; d[2] = r; d += 3; break;
            case 2: d[0] = r; d[1] = g; d[2] = b; d += 3; break;
            case 4: case 6: d[0] = r; d[1] = g; d[2] = b; d[3] = 255; d += 4; break;
            default: {
                uint32_t v = (type == 10) ? ((r >> 3) << 11 | (g >> 2) << 5 | b >> 3)
                                          : (0x8000 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3);
                d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8); d += 2;
            }
            }
        }
    }
    return 0;
}

static uint32_t BinkSetSoundSystem_(Ctx *c) { snd_open = ARG(0); return 1; }
static uint32_t BinkSetSoundTrack_(Ctx *c) {
    snd_tracks = ARG(0);
    if (ARG(1) && snd_tracks) {
        uint32_t n = snd_tracks < BINK_MAX_TRACKS ? snd_tracks : BINK_MAX_TRACKS;
        for (uint32_t i = 0; i < n; i++) snd_track_ids[i] = ld(c, ARG(1) + 4 * i, 4);
    }
    return 0;
}
static uint32_t BinkOpenDirectSound_(Ctx *c) { (void)c; return 0; }
static uint32_t BinkSetIO_(Ctx *c) { (void)c; return 0; }
static uint32_t BinkSetMemory_(Ctx *c) { (void)c; return 0; }
static uint32_t BinkSetIOSize_(Ctx *c) { (void)c; return 0; }

// BinkSetVolume(HBINK, U32 track_id, S32 volume): Mafia II passes 0..32768 (0x19379c0 = 32768.0).
static uint32_t BinkSetVolume_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    if (!m) return 0;
    uint32_t tid = ARG(1);
    int32_t vol = (int32_t)ARG(2);
    if (vol < 0) vol = 0;
    if (vol > 65536) vol = 65536;
    float gain = (float)vol / 32768.0f;
    pthread_mutex_lock(&amx);
    for (uint32_t i = 0; i < m->num_tracks; i++)
        if (tid == ~0u || m->tracks[i].id == tid) m->tracks[i].gain = gain;
    pthread_mutex_unlock(&amx);
    return 0;
}

// BinkSetPan(HBINK, U32 track_id, S32 pan): 0 = full left, 32768 = center, 65536 = full right.
static uint32_t BinkSetPan_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    if (!m) return 0;
    uint32_t tid = ARG(1);
    int32_t pan = (int32_t)ARG(2);
    if (pan < 0) pan = 0;
    if (pan > 65536) pan = 65536;
    float pl = pan > 32768 ? (float)(65536 - pan) / 32768.0f : 1.0f;
    float pr = pan < 32768 ? (float)pan / 32768.0f : 1.0f;
    pthread_mutex_lock(&amx);
    for (uint32_t i = 0; i < m->num_tracks; i++)
        if (tid == ~0u || m->tracks[i].id == tid) { m->tracks[i].pan_l = pl; m->tracks[i].pan_r = pr; }
    pthread_mutex_unlock(&amx);
    return 0;
}

// BinkGetTrackID(HBINK, U32 track_index): returns track_id at index (binkw32.dll 0x18010310).
static uint32_t BinkGetTrackID_(Ctx *c) {
    Movie *m = movie_of(c, ARG(0));
    uint32_t idx = ARG(1);
    if (!m || idx >= m->num_tracks) return 0;
    return m->tracks[idx].id;
}

void bink_mix(float *out, uint32_t n) {
    pthread_mutex_lock(&amx);
    uint64_t now = now_us();
    for (int k = 0; k < BINK_MAX_MOVIES; k++) {
        Movie *m = &movies[k];
        if (!m->guest || !m->active_tracks || !m->started || m->paused || m->skip || m->hold) continue;
        int dry = 0;
        for (uint32_t t = 0; t < m->num_tracks; t++) dry |= !track_ready(&m->tracks[t], n * 2);
        if (dry) { m->mix_wall_us = now; continue; }            // the sound is late: the clock (and so the picture) waits for it
        uint32_t got_max = 0;
        for (uint32_t t = 0; t < m->num_tracks; t++) {
            BinkTrack *tr = &m->tracks[t];
            if (!tr->active) continue;
            float gl = tr->gain * tr->pan_l, gr = tr->gain * tr->pan_r;
            uint32_t i = 0;
            for (; i < n; i++) {
                float lv, rv;
                if (!track_read_44k(tr, &lv, &rv)) break;
                out[2 * i] += lv * gl;
                out[2 * i + 1] += rv * gr;
            }
            if (i > got_max) got_max = i;
        }
        if (got_max > 0) {
            m->played += got_max;
            m->audio_clock_active = 1;
            m->mix_samples = m->played;
            m->mix_wall_us = now;
        }
        if (m->audio_clock_active && !m->audio_ended &&
            (got_max < n || (m->total_out_frames && m->played >= m->total_out_frames))) {
            m->audio_ended = 1;
            m->audio_end_us = (uint64_t)m->played * 1000000ull / BINK_MIX_RATE;
            m->audio_end_wall = now;
        }
    }
    pthread_mutex_unlock(&amx);
}

const Api bink_apis[] = {
    {"binkw32.dll", "_BinkOpen@8", 2, BinkOpen_},
    {"binkw32.dll", "_BinkClose@4", 1, BinkClose_},
    {"binkw32.dll", "_BinkDoFrame@4", 1, BinkDoFrame_},
    {"binkw32.dll", "_BinkNextFrame@4", 1, BinkNextFrame_},
    {"binkw32.dll", "_BinkWait@4", 1, BinkWait_},
    {"binkw32.dll", "_BinkShouldSkip@4", 1, BinkShouldSkip_},
    {"binkw32.dll", "_BinkPause@8", 2, BinkPause_},
    {"binkw32.dll", "_BinkCopyToBufferRect@44", 11, BinkCopyToBufferRect_},
    {"binkw32.dll", "_BinkSetSoundSystem@8", 2, BinkSetSoundSystem_},
    {"binkw32.dll", "_BinkSetSoundTrack@8", 2, BinkSetSoundTrack_},
    {"binkw32.dll", "_BinkGetTrackID@8", 2, BinkGetTrackID_},
    {"binkw32.dll", "_BinkSetVolume@12", 3, BinkSetVolume_},
    {"binkw32.dll", "_BinkSetPan@12", 3, BinkSetPan_},
    {"binkw32.dll", "_BinkOpenDirectSound@4", 1, BinkOpenDirectSound_},
    {"binkw32.dll", "_BinkSetIO@4", 1, BinkSetIO_},
    {"binkw32.dll", "_BinkSetMemory@8", 2, BinkSetMemory_},
    {"binkw32.dll", "_BinkSetIOSize@4", 1, BinkSetIOSize_},
    {"binkw32.dll", "_BinkGetFrameBuffersInfo@8", 2, BinkGetFrameBuffersInfo_},
    {"binkw32.dll", "_BinkRegisterFrameBuffers@8", 2, BinkRegisterFrameBuffers_},
};
const int bink_api_count = sizeof bink_apis / sizeof bink_apis[0];
