// The player's language, one line and one clip at a time, over archives that all languages share. Included by host/win32.c (heap
// macros). Which language is in use is the game's own business (its menu can change it at any time) and is read where the game
// keeps it: C_GameLanguageSettingsModule 0x1ab8038 has at +0x10 a map {1: id of the mounted folder's info} (0x5018f0 writes it
// through 0x4ef5c0 before it loads any text), so Quick Load and Quick Resume carry it too.
//
// Text. Every text the game shows is looked up by its number in one place, 0x11ee570(out, id), over all the tables it has loaded. It
// has two ways out with a text: 0x11ee5c5 (in ecx) and 0x11ee647 (in edx), the id in ebp at both. rn_language_text and
// rn_language_text2 give the text with that id in pc/sds_<lang>/lines instead: `id:text` lines, one file for the whole game
// (tools/language.py), which host/files.c shows as pc/lang/<lang>.lines. The tables stay English, so a change of language in the
// menu holds from the next lookup, for a chapter that is already loaded too: the game itself reloads only text_default.sds then
// (0x4fe960), as it shipped with one language. English: one failed lookup of the file, then one test per text.
// The file is copied once into a guest block. Snapshots keep guest memory and its pointers, so after a restore the block is
// found again in the heap by its header; the snapshot format does not change.
#include <pthread.h>
#include <time.h>
#define LANG_MAGIC 0x534e494cu          // "LINS"
// Slot 0 is English. The number is part of the clip numbers kept in guest memory (struct Mark): only add at the end.
enum { LANGS = 8 };
static const struct { const char *code, *id; } lang_name[LANGS] = {{"en", "English"}, {"de", "German"}, {"fr", "French"}, {"it", "Italian"},
                                                                  {"spa", "Spanish"}, {"pl", "Polish"}, {"cz", "Czech"}, {"ru", "Russian"}};
static struct LangText { _Atomic int done; uint32_t n, size, tag, guest; struct LangLine { uint32_t id, off; } *line; uint8_t *text; } lang_text[LANGS];
static _Atomic int lang_last, lang_changed;
static void lang_is_now(int k) {          // the first one is the answer to the game's question at boot; a later one the player chose
    static _Atomic int known;
    if (atomic_exchange(&lang_last, k) == k && atomic_load(&known)) return;
    rn_log("language: %s", lang_name[k].id);
    if (!atomic_exchange(&known, 1)) return;
    atomic_store(&lang_changed, 1);
#ifdef __EMSCRIPTEN__
    MAIN_THREAD_ASYNC_EM_ASM({ try { localStorage.setItem('rn-lang', UTF8ToString($0)); } catch (e) {} }, lang_name[k].code);   // web/boot.js
#endif
}
static int lang_now(Ctx *c) {
    #define AT(a) ((uint64_t)(a) + 4 <= c->memsz ? ld(c, (a), 4) : 0)
    uint32_t head = AT(0x1ab804cu), n = head ? AT(head + 4) : 0, len;       // the map's end node; its root
    for (int k = 0; n && n != head && AT(n + 12) != 1 && k < 8; k++) n = AT(n + 12) < 1 ? AT(n + 8) : AT(n);
    if (!n || n == head || AT(n + 12) != 1 || !(len = AT(n + 0x24)) || len > 15) return 0;
    #undef AT
    for (int k = 1; k < LANGS; k++) if (strlen(lang_name[k].id) == len && !memcmp(c->mem + n + 0x14, lang_name[k].id, len)) {
        lang_is_now(k);
        return k;
    }
    lang_is_now(0);
    return 0;
}
int rn_language_changed(void) { return atomic_load(&lang_changed) && atomic_exchange(&lang_changed, 0); }      // host/chapter.inc
const char *rn_language_code(void) { return lang_name[atomic_load(&lang_last)].code; }
static int lang_open(int slot, const char *what) {
    char path[64];
    snprintf(path, sizeof path, "C:/MafiaII/pc/lang/%s.%s", lang_name[slot].code, what);
    return gf_open(path);
}
static int lang_cmp(const void *a, const void *b) {
    const struct LangLine *x = a, *y = b;
    return x->id != y->id ? (x->id < y->id ? -1 : 1) : (x->off > y->off) - (x->off < y->off);
}
// Guest threads run in parallel (rn_par) and guest code reaches these hooks without the host lock, which guards the heap and the
// table of open files. gf_read wants it held: it gives it away while it waits and always takes it back, so a call without it
// returns with a lock nobody will ever give back (that hung the boot on 2026-12-26, presents=0).
static int lang_lock(void) { if (!rn_par || rn_hl_held) return 0; gil_acquire(); return 1; }
static void lang_unlock(int took) { if (took) gil_release(); }
static void lang_once(_Atomic int *done, void (*load)(int), int slot) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (__builtin_expect(atomic_load(done), 1)) return;
    pthread_mutex_lock(&mu);
    if (!atomic_load(done)) { int took = lang_lock(); load(slot); lang_unlock(took); atomic_store(done, 1); }
    pthread_mutex_unlock(&mu);
}
static void lines_load(int slot) {
    struct LangText *t = &lang_text[slot];
    int f = lang_open(slot, "lines");
    if (f < 0) return;
    uint64_t size = gf_size(f);
    uint32_t n = 0, cap = 0;
    int ok = size > 2 && size < 16u << 20 && (t->text = malloc((size_t)size)) && gf_read(f, 0, t->text, (uint32_t)size) == (int64_t)size;
    gf_close(f);
    for (uint32_t i = 0; ok && i < size; i++) cap += t->text[i] == '\n';
    ok = ok && t->text[size - 1] == '\n' && (t->line = malloc((cap + 1) * sizeof *t->line));
    for (uint32_t i = 0; ok && i < size;) {          // the id is the digits before the first ':', as the game reads it
        uint64_t id = 0;
        uint32_t k = i, d = 0;
        for (; t->text[k] != ':' && t->text[k] != '\n'; k++)
            if (t->text[k] >= '0' && t->text[k] <= '9') id = id * 10 + t->text[k] - '0', d++;
        if (t->text[k] == ':' && d && d < 19 && id < 0xffffffffu) t->line[n++] = (struct LangLine){(uint32_t)id, k + 1};
        while (t->text[k] != '\n') k++;
        i = k + 1;
    }
    if (!ok || !n) { rn_log("language: the %s lines were refused", lang_name[slot].id); return; }
    qsort(t->line, n, sizeof *t->line, lang_cmp);
    uint32_t h = 0x811c9dc5u;
    for (uint32_t i = 0; i < size; i++) h = (h ^ t->text[i]) * 0x01000193u;
    t->n = n; t->size = (uint32_t)size; t->tag = h;
    rn_log("language: %u lines, %u KB", n, t->size >> 10);
}
static int lang_is(Ctx *c, struct LangText *t, uint32_t p) { return ld(c, p, 4) == LANG_MAGIC && ld(c, p + 4, 4) == t->tag && ld(c, p + 8, 4) == t->size; }
static uint32_t lang_guest(Ctx *c, struct LangText *t) {
    if (t->guest && t->guest + 12 + t->size <= brk_ptr && lang_is(c, t, t->guest)) return t->guest;
    t->guest = 0;
    for (uint32_t b = heap_base; b < brk_ptr;) {      // after a restore: the block that came with the snapshot
        uint32_t hdr = B_SIZE(b), sz = hdr & ~1u;
        if (!sz) break;
        if ((hdr & 1) && sz >= t->size + 12 + HDR && lang_is(c, t, b + HDR)) return t->guest = b + HDR;
        b += sz;
    }
    uint32_t p = heap_alloc(c, t->size + 12);
    if (!p) return 0;
    memcpy(c->mem + p + 12, t->text, t->size);
    st(c, p, LANG_MAGIC, 4); st(c, p + 4, t->tag, 4); st(c, p + 8, t->size, 4);
    return t->guest = p;
}
static uint32_t text_in(Ctx *c, uint32_t id, uint32_t english) {
    int slot = lang_now(c);
    struct LangText *t = &lang_text[slot];
    lang_once(&t->done, lines_load, slot);
    if (!t->n) return english;
    uint32_t lo = 0, hi = t->n;
    while (lo < hi) { uint32_t m = (lo + hi) / 2; if (t->line[m].id < id) lo = m + 1; else hi = m; }
    if (lo == t->n || t->line[lo].id != id) return english;
    int took = lang_lock();
    uint32_t g = lang_guest(c, t);
    lang_unlock(took);
    return g ? g + 12 + t->line[lo].off : english;
}
void rn_language_text(Ctx *c) { c->r[ECX] = text_in(c, c->r[EBP], c->r[ECX]); }
void rn_language_text2(Ctx *c) { c->r[EDX] = text_in(c, c->r[EBP], c->r[EDX]); }

// Voices, the same way: pc/lang/<lang>.voices holds each dubbed clip once, pc/lang/en.voices all the English ones; a clip is looked
// for in the first, then in the second: "VOI2", u32 n, n sorted {u64 key, u32 offset, u32 size}, n u32 head numbers, the heads (first
// 2 KB of every clip, in archive order), then the FSB4 files in archive order. The key is the FNV-1a 64 of the first 512 bytes the
// archive holds, so nobody has to know what the clip is.
//
// The game's archive is only read. The audio lies in blocks that are ours: made once for a clip, never freed, so whoever opens a clip, from
// whatever address and however often, plays the same bytes, and nothing here can write on memory of the game. FMOD's System::createSound
// is 0x758cf9(system, data, mode, exinfo, sound out), stdcall, exinfo+4 the length. The game calls it for a clip twice (tools/dis.py):
//   0x602e10, for every sound of an archive when it opens it (665 in Chapter 5), and 0x5ea350: they read the format and the length, keep
//     the address and release the sound (0x602f85, 0x5ea431). The clip's head is all they need, in a room of the calling thread that the
//     next one reuses.
//   0x5ea550, a virtual method, when the clip is spoken; it keeps the sound. This one gets the block: the head now, the rest at the first
//     Present after it arrives. A slow link gives a gap in the voice, never a frozen frame.
// All that must survive a Quick Load is one guest block (struct Voices), which goes and comes with the memory it speaks of.
// tools/lang/voice_test.c.
#define CLIPS 0x1000000u                // a clip number: the slot of its language * CLIPS + its place in that table
#define FMOD_OPENMEMORY 0x800u
#define FMOD_OPENMEMORY_POINT 0x10000000u
#define HEAD 2048u
#define OWN 4096u
#define READERS 64u                     // guest threads that measured a clip
#define VOICES_MAGIC 0x324f4f56u
struct LangClip { uint64_t key; uint32_t off, size; };
struct Voices {
    uint32_t magic, tag, size, nown, waiting;
    struct { uint32_t clip, block, here; } own[OWN];
    uint32_t reader[READERS];            // the thread (its TEB) whose head room this is
    uint8_t head[READERS][HEAD];
};
static struct { uint32_t guest, measured, spoken, catalog; double next; } voice;
static struct LangVoice { _Atomic int done; uint32_t n; uint32_t *head; struct LangClip *clip; } lang_voice[LANGS];
static _Atomic int lang_voices;          // some language has a voices file
int gf_ready(int id, uint64_t off, uint32_t n);
static double voice_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void voices_load(int slot) {
    struct LangVoice *v = &lang_voice[slot];
    int f = lang_open(slot, "voices");
    if (f < 0) return;
    uint32_t h[2] = {0, 0};
    if (gf_read(f, 0, (uint8_t *)h, 8) == 8 && h[0] == 0x32494f56u && h[1] && h[1] < CLIPS && 8 + 20ull * h[1] < gf_size(f) &&
        (v->clip = malloc(16u * h[1])) && gf_read(f, 8, (uint8_t *)v->clip, 16u * h[1]) == (int64_t)(16u * h[1]) &&
        (v->head = malloc(4u * h[1])) && gf_read(f, 8 + 16ull * h[1], (uint8_t *)v->head, 4u * h[1]) == (int64_t)(4u * h[1])) {
        v->n = h[1];
        atomic_store(&lang_voices, 1);
        rn_log("language: %u %s voice clips", v->n, lang_name[slot].id);
    } else rn_log("language: the %s voices were refused", lang_name[slot].id);
    gf_close(f);          // opened again for each clip: a Quick Resume brings its own table of open files
}
static int voices_ready(int slot) {      // without the host lock: whoever loads a table may be waiting for it
    lang_once(&lang_voice[0].done, voices_load, 0);
    if (slot) lang_once(&lang_voice[slot].done, voices_load, slot);
    return atomic_load(&lang_voices);
}
static uint32_t clip_find(Ctx *c, uint32_t data, int slot) {     // in the language, else in English; ~0: not a clip of ours
    uint64_t key = 0xcbf29ce484222325ull;
    for (int i = 0; i < 512; i++) key = (key ^ c->mem[data + i]) * 0x100000001b3ull;
    for (int from = slot;; from = 0) {
        const struct LangVoice *v = &lang_voice[from];
        uint32_t lo = 0, hi = v->n;
        while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (v->clip[mid].key < key) lo = mid + 1; else hi = mid; }
        if (lo < v->n && v->clip[lo].key == key) return from * CLIPS + lo;
        if (!from) return ~0u;
    }
}
static uint32_t clip_size(uint32_t clip) { return lang_voice[clip / CLIPS].clip[clip % CLIPS].size; }
// Its first n bytes, all of them in pieces: a read of 256 KB or more goes past the block cache in host/files.c and would wait for the
// network again. Gives the host lock away while it reads.
static int clip_read(uint32_t clip, uint8_t *to, int whole) {
    const struct LangVoice *v = &lang_voice[clip / CLIPS];
    const struct LangClip *at = &v->clip[clip % CLIPS];
    int f = lang_open(clip / CLIPS, "voices"), ok = f >= 0;
    if (ok && !whole) ok = gf_read(f, 8 + 20ull * v->n + (uint64_t)HEAD * v->head[clip % CLIPS], to, HEAD) == (int64_t)HEAD;
    for (uint32_t o = 0, n; ok && whole && o < at->size; o += n) {
        n = at->size - o < 0x20000 ? at->size - o : 0x20000;
        ok = gf_read(f, at->off + (uint64_t)o, to + o, n) == (int64_t)n;
    }
    if (f >= 0) gf_close(f);
    return ok;
}
static int clip_ready(uint32_t clip) {   // is it here? The first question asks for it
    const struct LangClip *at = &lang_voice[clip / CLIPS].clip[clip % CLIPS];
    int f = lang_open(clip / CLIPS, "voices"), ok = f >= 0 && gf_ready(f, at->off, at->size);
    if (f >= 0) gf_close(f);
    return ok;
}
// The guest block, made on first use and found again by its header after a restore, as lang_guest does.
static struct Voices *voices(Ctx *c) {
    // Clip numbers are positions in sorted tables. Adding a dub can move every
    // later number even when English is unchanged. Include all installed voice
    // file sizes in the restore tag. gf_open reads the listing, no downloads.
    if (!voice.catalog) {
        uint32_t h = 0x811c9dc5u;
        for (int slot = 0; slot < LANGS; slot++) {
            int f = lang_open(slot, "voices");
            h = (h ^ (f < 0 ? 0 : (uint32_t)gf_size(f))) * 0x01000193u;
            if (f >= 0) gf_close(f);
        }
        voice.catalog = h ? h : 1;
    }
    uint32_t p = voice.guest, tag = voice.catalog;
    #define IS(q) (ld(c, q, 4) == VOICES_MAGIC && ld(c, (q) + 4, 4) == tag && ld(c, (q) + 8, 4) == sizeof(struct Voices))
    if (p && p + sizeof(struct Voices) <= brk_ptr && IS(p)) return (struct Voices *)(c->mem + p);
    p = 0;
    for (uint32_t b = heap_base; b < brk_ptr && !p;) {
        uint32_t hdr = B_SIZE(b), sz = hdr & ~1u;
        if (!sz) break;
        if ((hdr & 1) && sz >= sizeof(struct Voices) + HDR && IS(b + HDR)) p = b + HDR;
        b += sz;
    }
    #undef IS
    if (!p) {
        if (!(p = heap_alloc(c, sizeof(struct Voices)))) return NULL;
        struct Voices *v = (struct Voices *)(c->mem + p);
        memset(v, 0, sizeof *v);
        v->magic = VOICES_MAGIC; v->tag = tag; v->size = sizeof *v;
    }
    voice.guest = p;
    return (struct Voices *)(c->mem + p);
}
// A catalog can change without changing its total size. Never give FMOD a
// length larger than its actual allocation or write a late clip past it.
// Leave the old block alone: the restored mixer may still have its address.
static int voice_check_or_forget(Ctx *c, struct Voices *v, uint32_t i) {
    uint32_t p = v->own[i].block, n = clip_size(v->own[i].clip);
    if (p >= heap_base + HDR && (uint64_t)p + n <= brk_ptr) {
        uint32_t hdr = B_SIZE(p - HDR);
        if ((hdr & 1) && (hdr & ~1u) >= HDR + n) return 1;
    }
    if (!v->own[i].here) v->waiting--;
    v->own[i] = v->own[--v->nown];
    return 0;
}
static uint32_t own_of(Ctx *c, struct Voices *v, uint32_t clip) {
    for (uint32_t i = 0; i < v->nown; i++)
        if (v->own[i].clip == clip) return voice_check_or_forget(c, v, i) ? i : v->nown;
    return v->nown;
}
void rn_voice_arrive(Ctx *c) {           // every Present: the audio of clips that are being spoken goes into their own blocks
    if (__builtin_expect(!atomic_load_explicit(&lang_voices, memory_order_relaxed), 1)) return;
    for (int asked = 0;; asked = 1) {
        int took = lang_lock(), missing = 0;
        struct Voices *v = voices(c);
        for (uint32_t i = 0; v && v->waiting && i < v->nown && voice_ms() >= voice.next; i++) {
            uint32_t clip = v->own[i].clip, block = v->own[i].block, slot = clip / CLIPS;
            if (v->own[i].here) continue;
            if (slot >= LANGS || clip % CLIPS >= lang_voice[slot].n) { if (slot < LANGS) missing = slot; continue; }   // a Quick Resume of a language nobody loaded here yet
            if (!voice_check_or_forget(c, v, i)) { i--; continue; }
            if (!clip_ready(clip)) continue;
            uint8_t *buf = malloc(clip_size(clip));
            int ok = buf && clip_read(clip, buf, 1);
            v = voices(c);
            if (ok && v && i < v->nown && v->own[i].clip == clip && v->own[i].block == block && !v->own[i].here && voice_check_or_forget(c, v, i)) {
                memcpy(c->mem + block, buf, clip_size(clip));
                v->own[i].here = 1; v->waiting--;
            } else if (!ok) voice.next = voice_ms() + 250;       // the network failed: asked again
            free(buf);
        }
        lang_unlock(took);
        if (!missing || asked || !took) return;
        voices_ready(missing);
    }
}
void rn_language_voice(Ctx *c) {         // at 0x758cf9: [esp] return address, then the five arguments
    int slot = lang_now(c);
    if (!voices_ready(slot)) return;
    uint32_t sp = c->r[ESP], from = ld(c, sp, 4), data = ld(c, sp + 8, 4), mode = ld(c, sp + 12, 4), ex = ld(c, sp + 16, 4);
    if (!(mode & (FMOD_OPENMEMORY | FMOD_OPENMEMORY_POINT)) || !data || !ex || (uint64_t)data + 512 > c->memsz || (uint64_t)ex + 8 > c->memsz) return;
    if (ld(c, ex + 4, 4) < 512 || ld(c, data, 4) != 0x34425346u) return;     // "FSB4"
    uint32_t clip = clip_find(c, data, slot);
    if (clip == ~0u) return;
    int took = lang_lock(), measure = from == 0x602e6c || from == 0x5ea386 || from == 0x5ea3a5;
    struct Voices *v = voices(c);
    uint32_t i = v ? own_of(c, v, clip) : 0, size = clip_size(clip), to = 0;
    if (v && i < v->nown) to = v->own[i].block;
    else if (v && measure) {
        uint32_t k = 0;
        while (k < READERS - 1 && v->reader[k] && v->reader[k] != c->fs) k++;
        v->reader[k] = c->fs;
        uint32_t room = voice.guest + (uint32_t)offsetof(struct Voices, head) + k * HEAD;
        uint8_t buf[HEAD];
        if (clip_read(clip, buf, 0)) memcpy(c->mem + (to = room), buf, HEAD);
        if (!(++voice.measured & 255)) rn_log("language: %u voice clips measured, %u spoken", voice.measured, voice.spoken);
    } else if (v && v->nown < OWN) {
        int later = (mode & FMOD_OPENMEMORY_POINT) && size > HEAD;
        uint8_t *buf = calloc(1, size);
        int ok = buf && clip_read(clip, buf, !later);
        if (ok && (v = voices(c)) && (i = own_of(c, v, clip)) < v->nown) to = v->own[i].block;      // another thread opened it during the read
        else if (ok && v && v->nown < OWN && (to = heap_alloc(c, size))) {
            memcpy(c->mem + to, buf, size);
            i = v->nown++;
            v->own[i].clip = clip; v->own[i].block = to; v->own[i].here = !later; v->waiting += later;
            if (later) clip_ready(clip);
            if (!(voice.spoken++ & 63)) rn_log("language: %u voices spoken, opened from %08x, mode %08x", voice.spoken, from, mode);
        }
        free(buf);
    }
    if (to) { st(c, sp + 8, to, 4); st(c, ex + 4, size, 4); } else rn_log("language: a voice could not be read");
    lang_unlock(took);
}

// Interface texts. The game's string object, made from char* at 0x486bf0 (esi: where its pointer goes, ebp the text, ebx its
// length, edi the bytes to keep), has at +4 the length, +6 the bytes, +8 bit 0 "16-bit characters", +12 the text; 0x486c60 makes the
// 16-bit kind, which the text table uses. The char* kind draws one glyph per byte, so UTF-8 became wrong glyphs. Text that is
// valid UTF-8 beyond ASCII becomes the 16-bit kind here: room for it at 0x486c19, the characters at 0x486c54.
static uint32_t utf8_wide(Ctx *c, uint32_t p, uint32_t to) {      // its 16-bit length, 0: ASCII or not UTF-8. to: where to write it
    uint32_t n = 0, high = 0;
    for (; p && (uint64_t)p + 4 <= c->memsz && n < 0x4000; n++) {
        uint32_t b = c->mem[p++], k = b < 0x80 ? 0 : b >= 0xc2 && b < 0xe0 ? 1 : b >= 0xe0 && b < 0xf0 ? 2 : 9;
        if (!b) { if (to) st(c, to + 2 * n, 0, 2); return high ? n : 0; }
        if (k == 9) return 0;
        for (high |= k, b &= k ? 0x3f >> k : 0x7f; k; k--, p++) { if ((c->mem[p] & 0xc0) != 0x80) return 0; b = b << 6 | (c->mem[p] & 0x3f); }
        if (to) st(c, to + 2 * n, b, 2);
    }
    return 0;
}
// Chapter titles are English text in gui-main.sds ("02 HOME SWEET HOME"); the text table has the same fifteen in every language, ids
// 56000001 on. The missions are the list at 0x1cbbc28 (+4 its end node; node: next, previous, mission), the title a std::string at
// mission+0x50 (+4 the text or, with +0x18 above 15, its address; +0x14 its length). A text that is one of those titles is made from
// the language's line instead, whichever screen asks.
static _Thread_local uint32_t title_block;
static uint32_t chapter_title(Ctx *c, uint32_t p) {
    if (!p || (uint64_t)p + 4 > c->memsz) return 0;
    uint32_t a = c->mem[p] - '0', b = a < 10 ? c->mem[p + 1] - '0' : 99, id = 56000000 + a * 10 + b, lo = 0, n = 0;
    if (b > 9 || c->mem[p + 2] != ' ') return 0;
    int slot = lang_now(c);
    struct LangText *t = &lang_text[slot];
    if (!slot || !t->n) return 0;            // its lines are read before any menu: the menu's own texts come from them
    for (uint32_t hi = t->n; lo < hi;) { uint32_t m = (lo + hi) / 2; if (t->line[m].id < id) lo = m + 1; else hi = m; }
    if (lo >= t->n || t->line[lo].id != id) return 0;
    #define CT_OK(a, sz) ((a) && (uint64_t)(a) + (uint64_t)(sz) <= c->memsz)
    uint32_t end = CT_OK(0x1cbbc2cu, 4) ? ld(c, 0x1cbbc2cu, 4) : 0;
    uint32_t node = CT_OK(end, 4) ? ld(c, end, 4) : 0;
    for (int k = 0;; k++, node = CT_OK(node, 4) ? ld(c, node, 4) : 0) {
        if (!node || node == end || k > 200 || !CT_OK(node, 12)) return 0;
        uint32_t mptr = ld(c, node + 8, 4);
        if (!mptr || (uint64_t)mptr + 0x70 > c->memsz) return 0;
        uint32_t s = mptr + 0x50, len = ld(c, s + 0x14, 4), text = ld(c, s + 0x18, 4) > 15 ? ld(c, s + 4, 4) : s + 4;
        if (len <= 3 || len >= 200 || !text || (uint64_t)text + len + 1 > c->memsz || (uint64_t)p + len + 1 > c->memsz) continue;
        if (memcmp(c->mem + text, c->mem + p, 3)) continue;
        if (memcmp(c->mem + text, c->mem + p, len + 1)) return 0;       // the story's missions come first; "01 JA - Witness" is another 01
        break;
    }
    #undef CT_OK
    const uint8_t *from = t->text + t->line[lo].off;
    while (n < 200 && from[n] != '\r' && from[n] != '\n') n++;
    while (n && from[n - 1] == ' ') n--;
    int took = lang_lock();
    uint32_t q = n ? heap_alloc(c, 2 * n + 16) : 0;       // the game copies 2 bytes a character from here before rn_text_wide
    lang_unlock(took);
    if (!q) return 0;
    memset(c->mem + q, 0, 2 * n + 16);
    memcpy(c->mem + q, c->mem + p, 3);
    memcpy(c->mem + q + 3, from, n);
    return q;
}
void rn_text_room(Ctx *c) {              // at 0x486c19
    if ((title_block = chapter_title(c, c->r[EBP]))) {
        c->r[EBP] = title_block;
        c->r[EBX] = (uint32_t)strlen((char *)c->mem + title_block);
        c->r[EDI] = c->r[EBX] + 1;
    }
    uint32_t n = utf8_wide(c, c->r[EBP], 0);
    if (n) {
        uint32_t need = 2 * n + 2;
        // 0x486c4c copies EDI (2*n+2) bytes from EBP before rn_text_wide overwrites with UTF-16; copy short UTF-8 into a padded title_block so memcpy never over-reads.
        if (!title_block && c->r[EBP] && c->r[EBP] < c->memsz) {
            uint32_t maxb = (uint32_t)(c->memsz - c->r[EBP]);
            if (maxb > 0x8000u) maxb = 0x8000u;
            uint32_t blen = (uint32_t)strnlen((const char *)c->mem + c->r[EBP], maxb);
            if (blen < maxb && blen + 1 < need) {
                int took = lang_lock();
                uint32_t q = heap_alloc(c, need + 16);
                lang_unlock(took);
                if (q) {
                    memset(c->mem + q, 0, need + 16);
                    memcpy(c->mem + q, c->mem + c->r[EBP], blen + 1);
                    title_block = q;
                    c->r[EBP] = q;
                }
            }
        }
        c->r[EBX] = n; c->r[EDI] = need;
    }
}
void rn_text_wide(Ctx *c) {              // at 0x486c54: the bytes are copied, only this caller knows the object
    uint32_t p = ld(c, c->r[ESI], 4), q = title_block;
    if (utf8_wide(c, c->r[EBP], 0)) { utf8_wide(c, c->r[EBP], p + 12); st(c, p + 8, 1, 1); }
    if (!q) return;
    title_block = 0;
    int took = lang_lock();
    heap_free(c, q);
    lang_unlock(took);
}
