#define _GNU_SOURCE                 // strnlen, strtok_r, strdup, clock_gettime, nanosleep, strcasestr under -std=c11 (emcc/musl)
// Read-only access to the game folder (C:\MafiaII = the demo install root given on the command line: pc\mafia2.exe,
// pc\sds, edit, ...) and the writable save folder (C:\Documents and Settings = RN_SAVE_DIR, default build/save).
// Names match without case, like NTFS. Relative names resolve against the current directory (SetCurrentDirectoryA),
// which starts at C:\MafiaII\pc, the folder of mafia2.exe. Ported from Max Payne 2 (payne2-RE host/files.c).
// Native: the folder on disk. Web: tools/serve_demo.py; the game thread reads byte ranges through a block cache with
// read-ahead, and one dedicated worker (web/io.js) fetches into wasm memory: only what the game opens is fetched, and the
// page's main thread takes no part.
#include <ctype.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include "host.h"
#include "sds_class.h"
#ifdef __EMSCRIPTEN__
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <math.h>
#include <emscripten/threading.h>
#include "deadline.h"
#endif

#define MAXF 512
// Web reads come in aligned blocks of BLOCK bytes kept in one cache shared by every handle (the game reopens the same archive
// many times and alternates between its index and its data); reads of BLOCK or more skip the cache.
#define BLOCK (256u << 10)
#define NBLOCKS 768                // 192 MB; RN_FILECACHE_MB lowers it on a phone profile (web/index.html)
// Save files live whole in memory (data): changed there, written back whole by gf_flush and gf_close.
typedef struct {
    int used, refs, save, dirty, snap;      // snap: a read-only handle whose bytes were all read at open (a save)
    uint64_t size, cap;
    char real[512];
    FILE *f;
    uint8_t *data;
} GFile;
static GFile files[MAXF];
static uint32_t files_peak;
static char root[1024], save_root[1024], physx_root[1024];
static char last_open[512];
void files_stats(uint32_t *live, uint32_t *peak) {
    uint32_t n = 0;
    for (int k = 0; k < MAXF; k++) if (files[k].used) n++;
    if (n > files_peak) files_peak = n;
    if (live) *live = n;
    if (peak) *peak = files_peak;
}

static int flag_on(const char *name) {
    const char *s = getenv(name);
    return s && !strcmp(s, "1");
}

void files_set_root(const char *dir) {
    snprintf(root, sizeof root, "%s", dir);
    // RN_SAVE_DIR, default build/save (the game folder stays read-only; build/run.sh starts each run from an empty one).
    snprintf(save_root, sizeof save_root, "%s", getenv("RN_SAVE_DIR") ? getenv("RN_SAVE_DIR") : "build/save");
    snprintf(physx_root, sizeof physx_root, "%s", getenv("RN_PHYSX_DIR") ? getenv("RN_PHYSX_DIR") : "");
#ifndef __EMSCRIPTEN__
    mkdir(save_root, 0755);
#endif
}

const char *files_last_open(void) { return last_open; }

// The save folder holds the users' profiles (Windows XP layout, host/win32.c SHGetFolderPathA): Player's My Documents and
// Application Data, All Users' Application Data; host state (registry.tsv) sits at its top.
#define SAVE_DIR "C:/Documents and Settings"
#define GAME_DIR "C:/MafiaII"
// PhysX System Software 9.10.0513 (3rd/PhysX_9.10.0513_SystemSoftware.msi: Directory ProgramFilesFolder > NVIDIA Corporation
// > PhysX > Engine | Common; Registry "PhysXCore Path" = [NVIDIAPhysX]Engine), installed on this machine read-only from
// RN_PHYSX_DIR (Engine/v2.8.3/PhysXCore.dll, PhysXCooking.dll: the 2.8.3.37 engine). Without RN_PHYSX_DIR it is not
// installed. The web build reads it from the server's _physx/ (game_rel).
#define PHYSX_DIR "C:/Program Files/NVIDIA Corporation/PhysX"

static char cwd[512] = GAME_DIR "/pc";
// An absolute name with '/' separators: relative names join the current directory, "\x" is on drive C:,
// and "." and ".." components are resolved.
static void absolute(const char *gpath, char *out, size_t n) {
    char p[1100];
    // "\\?\C:\x" (Win32 file namespace) names C:\x. Galaxy.dll 0x103f538f CreateFileW(L"\\?\<game>\pc\GalaxyPeer_default.json")
    // after GetFullPathNameW (i686-w64-mingw32-objdump; Wine oracle o3 #3045: INVALID_HANDLE_VALUE, the file is absent).
    if (!strncmp(gpath, "\\\\?\\", 4) || !strncmp(gpath, "//?/", 4)) gpath += 4;
    if (gpath[0] && gpath[1] == ':') snprintf(p, sizeof p, "%s", gpath);
    else if (gpath[0] == '\\' || gpath[0] == '/') snprintf(p, sizeof p, "C:%s", gpath);
    else snprintf(p, sizeof p, "%s/%s", cwd, gpath);
    for (char *q = p; *q; q++) if (*q == '\\') *q = '/';
    char *part[64];
    int np = 0;
    char *save;
    for (char *t = strtok_r(p + 2, "/", &save); t && np < 64; t = strtok_r(NULL, "/", &save)) {
        if (!strcmp(t, ".")) continue;
        if (!strcmp(t, "..")) { if (np) np--; continue; }
        part[np++] = t;
    }
    snprintf(out, n, "%c:", p[0]);
    for (int k = 0; k < np; k++) { strncat(out, "/", n - strlen(out) - 1); strncat(out, part[k], n - strlen(out) - 1); }
    if (np == 0) strncat(out, "/", n - strlen(out) - 1);
}
// C:\MafiaII\a\b, or a\b relative to the current directory -> "a/b": 0 in the game folder, 1 in the save
// folder, 2 in the PhysX System Software folder (read-only), -1 outside them.
// The Windows 7 profile's user folders (host/win32.c xp_folder, host/mafia.c GetUserProfileDirectoryA).
static int win7_save(const char *p) {
    static const char *const roots[] = {"C:/Users", "C:/ProgramData"};
    for (int k = 0; k < 2; k++) {
        size_t l = strlen(roots[k]);
        if (!strncasecmp(p, roots[k], l) && (p[l] == '/' || !p[l])) return 1;
    }
    return 0;
}
static int game_rel(const char *gpath, char *rel, size_t n) {
    char p[512];
    absolute(gpath, p, sizeof p);
    const char *r = p;
    int save = 0, k = (int)strlen(SAVE_DIR);
    int kp = (int)strlen(PHYSX_DIR);
    if (!strncasecmp(p, SAVE_DIR, k) && (p[k] == '/' || !p[k])) r = p + k + (p[k] == '/'), save = 1;
    else if (win7_save(p)) r = p + 3, save = 1;          // C:/Users/..., C:/ProgramData/... -> save/Users/..., save/ProgramData/...
    else if (!strncasecmp(p, PHYSX_DIR, kp) && (p[kp] == '/' || !p[kp])) r = p + kp + (p[kp] == '/'), save = 2;
    else if (!strncasecmp(p, GAME_DIR, sizeof GAME_DIR - 1) && (p[sizeof GAME_DIR - 1] == '/' || !p[sizeof GAME_DIR - 1]))
        r = p + sizeof GAME_DIR - 1 + (p[sizeof GAME_DIR - 1] == '/');
    else if (p[0] && p[1] == ':') return -1;
    char *o = rel;
#ifdef __EMSCRIPTEN__
    // The web build serves the PhysX System Software folder inside the game listing, under _physx/ (tools/serve_demo.py
    // --physx-dir): a game-folder path from here on. A server without it answers "not installed", as native does unset.
    if (save == 2) { snprintf(rel, n, *r ? "_physx/" : "_physx"); o = rel + strlen(rel); save = 0; }
#endif
    for (; *r && (size_t)(o - rel) < n - 1; r++)
        if (!(*r == '/' && (o == rel || o[-1] == '/'))) *o++ = *r;     // drop empty components
    *o = 0;
    return save;
}

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
// Where the files come from: RN_FILES (web/opfs.js) is a blob: URL of {game, save}, each [[path, size, blob URL]] (size -1 =
// a directory), for the game folder and saves the page keeps in OPFS; without it, tools/serve.py's /game-files.json and
// /save-files.json, read by path. Module.rnUrls maps "game/<path>" / "save/<path>" to the URL web_read asks.
// Every request of a guest thread goes through Module.rnGet (one helper, installed by web_files, the first call of each worker).
// A sync XMLHttpRequest in a worker that never returns to its event loop keeps Blink's response buffers alive: 141 MB per
// reload of 03_First_Hospital (tab 1230 -> 2000 MB over 5 reloads, build/lane3/base.log), the level pack (64 MB) each time.
// In a pthread web/io.js fetches it (rn_io_get): a worker that does return to its event loop, so the leak does not apply and
// the page's thread, busy with WebGPU frames, is not in the path. A blob: URL (a save the page holds) stays on this thread's
// XHR: fetched again from elsewhere, an OPFS file that changed answers ERR_UPLOAD_FILE_CHANGED (Max Payne 1 7f46527).
// rnGet(url, range, off, into, exact): into = a Uint8Array the body is copied to, null = fetched and dropped (warms the HTTP
// cache), 'text' = the body as a string. range 'bytes=off-..': a 206 may be short, a 200 is cut at off and must hold all of
// into. exact: a 200 that fits into. Returns the bytes copied (text: the string, or null), -1 a network error, -2 a wrong
// status or size; Module.rnGetSt is the HTTP status.
// Languages (host/language.inc; tools/language.py and tools/lang/hollow.py make them). The game chooses by itself: 0x503750 lists
// /sds_* and reads each folder's info, 0x4c1d70 asks ISteamApps::GetCurrentGameLanguage (0x44df80, answered in host/mafia.c) and
// takes the folder whose info has that <language> item; the options menu changes it. So every language that has
// pc/sds_<lang>/info is listed. What such a folder does not have is the shared skeleton's file (pc/sds_hollow: the English
// archives without their sound), else the English one: Module.rnFind, at lookup, so no worker carries 7 x 667 more names.
// pc/sds_<lang>/{lines,voices} are shown as pc/lang/<lang>.{lines,voices}, the skeleton's own voices as pc/lang/en.voices.
// sds_en/city/*.sds are byte for byte pc/sds/city/*.sds (43 MB): one copy serves both.
// RN_LANG=hollow puts sds_en itself over the skeleton.
EM_JS(void, web_files, (const char *opfs, const char *saves_url, int zcap, const char *lang), {
    if (!Module.rnGet) Module.rnGet = (url, range, off, into, exact) => {
        var text = into === 'text', n = -1, st = 0;
        var fit = (len, from) => st === 200 && text ? len : st !== 200 && st !== 206 ? -2 : exact && (st !== 200 || len > into.length) ? -2
            : range && st === 200 && len - from < into.length ? -2 : !range && into && len > into.length ? -2 : into ? Math.min(len - from, into.length) : 0;
        if (ENVIRONMENT_IS_PTHREAD && !url.startsWith('blob:') && _rn_io_on()) {
            var heap = !text && into.buffer === HEAPU8.buffer;      // else a bounce through wasm memory (text, gzip slots)
            for (;;) {
                var cap = text ? (Module.rnTxtCap || (Module.rnTxtCap = 1 << 20)) : into.length;
                var p = heap ? into.byteOffset : _malloc(cap) >>> 0;
                var u = stringToNewUTF8(url), g = range ? stringToNewUTF8(range) : 0;
                n = _rn_io_get(u, g, text ? 1 : 0, p, cap);
                st = Module.rnGetSt = _rn_io_status();
                _free(u); if (g) _free(g);
                var body = text && n >= 0 && n <= cap && st === 200 ? new TextDecoder().decode(HEAPU8.slice(p, p + n)) : null;
                if (!heap) { if (!text && n > 0) into.set(HEAPU8.subarray(p, p + n)); _free(p); }
                if (text && n > cap) { Module.rnTxtCap = n; continue; }
                return text ? body : n;
            }
        }
        try {
            var x = new XMLHttpRequest();
            // A pthread can start from a blob, which has an origin but no base for root-relative paths.
            var requestUrl = url.startsWith('/') ? new URL(url, globalThis.location.origin).href : url;
            x.open('GET', requestUrl, false);
            if (!text) x.responseType = 'arraybuffer';
            else try { x.timeout = 15000; } catch (e) {}   // a sync request in a worker honours it; a document's throws (then none)
            if (range) x.setRequestHeader('Range', range);
            x.send();
            st = Module.rnGetSt = x.status;
            if (text) return st === 200 ? x.responseText : null;
            var b = x.response, from = st === 200 && range ? off : 0;
            n = fit(b.byteLength, from);
            if (n > 0) into.set(new Uint8Array(b, from, n));
            try { if (b.transfer) b.transfer(0); } catch (e) {}
            return n;
        } catch (e) { Module.rnGetSt = 0; return text ? null : -1; }
    };
    if (Module.rnFiles) return;
    Module.rnZcap = zcap;
    opfs >>>= 0;
    saves_url >>>= 0;
    var get = u => { var t = Module.rnGet(u, null, 0, 'text', 0); return t ? JSON.parse(t) : null; };
    var u = opfs ? UTF8ToString(opfs) : "";
    var su = saves_url ? UTF8ToString(saves_url) : "";
    Module.rnUrls = new Map();
    if (u) {
        Module.rnFiles = get(u) || { game: [], save: [] };
        for (const [p, n, b] of (Module.rnFiles.game || [])) Module.rnUrls.set('game/' + p, b);
        for (const [p, n, b] of (Module.rnFiles.save || [])) if (b) Module.rnUrls.set('save/' + p, b);
    } else Module.rnFiles = { game: get('/game-files.json') || [], save: null };
    if (su) {
        var sv = get(su);
        if (Array.isArray(sv)) {
            Module.rnFiles.save = sv;
            for (const [p, n, b] of sv) if (b) Module.rnUrls.set('save/' + p, b);
        }
    }
    // Compressible files also exist as 1 MB gzip pieces (tools/build_public.py gzip_pieces); a host without them answers 404.
    var zt = Module.rnGet('/game-z.json', null, 0, 'text', 0), z = zt ? JSON.parse(zt) : { piece: 1, files: {} };
    Module.rnZ = z;
    Module.rnZc = new Map();
    Module.rnZw = new Set((z.boot || []).map(x => x[1]));   // the page fetched the boot pieces already (web/index.html)
    var files = new Map(), dirs = new Set(), dirEnts = new Map();
    var addEnt = (d, name, sz) => {
        var m = dirEnts.get(d);
        if (!m) dirEnts.set(d, m = new Map());
        if (sz >= 0 || !m.has(name)) m.set(name, sz);
    };
    lang >>>= 0;
    var all = [], own = [], langs = new Set(), skel = new Map();
    // r: where the bytes are, when not at p (web/io.js, light preset: lean/<p>, tools/lean/lean.py). It is part of the name a handle keeps, so
    // a restored session goes on reading the file it began.
    for (const [p, n, x3] of Module.rnFiles.game) {
        const r = u ? '' : x3;                  // in RN_FILES (web/opfs.js) the third is a blob: URL, taken above
        var m = /^(.*[/])?sds_([a-z]+)[/](.*)$/.exec(p.toLowerCase()), c = m ? m[2] : 'en', x = m && m[1] === 'pc/' ? m[3] : "";
        if (c === 'en') all.push([p, r || p, n]);
        else if (c === 'hollow') { if (x === 'voices') all.push(['pc/lang/en.voices', p, n]); else skel.set(x, [r || p, n]); }
        else if (x === 'lines' || x === 'voices') all.push(['pc/lang/' + c + '.' + x, p, n]);
        else { own.push([p, r || p, n, c]); if (x === 'info') langs.add(c); }
    }
    for (const e of own) if (langs.has(e[3])) all.push(e);
    if (lang && UTF8ToString(lang) === 'hollow') langs.add('en');
    var english = key => { var m = /^pc[/]sds_([a-z]+)([/].*)?$/.exec(key); return m && langs.has(m[1]) ? m : null; };
    Module.rnFind = key => {
        var m = english(key), e = files.get(key);
        if (!m || !m[2] || (e && m[1] !== 'en')) return e;
        return skel.get(m[2].slice(1)) || (m[2].startsWith('/city/') && files.get('pc/sds' + m[2])) || files.get('pc/sds_en' + m[2]);
    };
    Module.rnDir = key => {                                     // name -> size (-1 a directory), or undefined
        var m = english(key), d = dirEnts.get(key), e = m && dirEnts.get('pc/sds_en' + (m[2] || ""));
        if (!e) return d;
        var out = new Map();
        for (const src of [e, d || []]) for (const [name, n] of src) out.set(name, n < 0 ? n : Module.rnFind(key + '/' + name.toLowerCase())[1]);
        return out;
    };
    for (const [p, real, n] of all) {
        var low = p.toLowerCase();
        files.set(low, [real, n]);
        var parts = low.split('/'), orig = p.split('/');
        for (var k = 0; k < parts.length; k++) {
            var parent = k ? parts.slice(0, k).join('/') : "";
            if (k < parts.length - 1) {
                var sub = parts.slice(0, k + 1).join('/');
                dirs.add(sub);
                addEnt(parent, orig[k], -1);
            } else {
                addEnt(parent, orig[k], n);
            }
        }
    }
    Module.rnIndex = { files: files, dirs: dirs, dirEnts: dirEnts };
});
EM_JS_DEPS(web_files_deps, "$stringToNewUTF8,malloc,free");
// Every guest thread runs in its own worker with its own Module: each loads the index on its first use.
// zcap: gzip pieces each worker keeps (web_read): interleaved x_data.ras / .ldb reads thrashed a cache of 4.
void files_load(void) { web_files(getenv("RN_FILES"), getenv("RN_SAVES"), flag_on("RN_LOWMEM") ? 8 : 24, getenv("RN_LANG")); }
// Index of game/: lower-case path -> [real path, size]; directories too.
EM_JS(double, web_lookup, (const char *rel, char *real, int realsz), {
    rel >>>= 0; real >>>= 0;
    var key = UTF8ToString(rel).toLowerCase();
    var e = Module.rnFind(key);
    if (!e) return key === "" || Module.rnDir(key) ? -2 : -1;
    stringToUTF8(e[0], real, realsz);
    return e[1];
});
// The save folder's index, "path\tsize\n" per entry (size -1 = a directory): its length.
EM_JS(int, web_save_index, (char *out, int outsz), {
    out >>>= 0;
    var list = Module.rnFiles.save;
    if (!list) {
        var raw = Module.rnGet('/save-files.json', null, 0, 'text', 0);
        try { list = raw ? JSON.parse(raw) : []; } catch (e) { list = []; }
    }
    if (!Array.isArray(list)) list = [];
    var s = "";
    for (const [p, n] of list) s += p + '\t' + n + '\n';
    if (lengthBytesUTF8(s) >= outsz) return -1;
    return stringToUTF8(s, out, outsz);
});
// Names in a game directory, "name\tsize\n" (size -1 = a directory), into out; the count.
EM_JS(int, web_list, (const char *rel, char *out, int outsz), {
    rel >>>= 0; out >>>= 0;
    var dir = UTF8ToString(rel).toLowerCase();
    var seen = Module.rnDir(dir);
    if (!seen) { HEAPU8[out] = 0; return 0; }
    var s = "";
    for (const [name, n] of seen) s += name + '\t' + n + '\n';
    stringToUTF8(s, out, outsz);
    return seen.size;
});
// The URL web/io.js can fetch ranges of; 0 for a file only web_read can serve (a blob: of the page, or gzip pieces).
EM_JS(int, web_plain_url, (const char *real, char *out, int outsz), {
    real >>>= 0; out >>>= 0;
    var r = UTF8ToString(real);
    if (Module.rnUrls.get(r) || Module.rnZ.files[r]) return 0;
    var url = '/' + r.split('/').map(encodeURIComponent).join('/');
    if (lengthBytesUTF8(url) >= outsz) return 0;
    stringToUTF8(url, out, outsz);
    return 1;
});
// real is "game/<path>" or "save/<path>". A server that ignores Range sends the whole file (200): the part is cut from it.
EM_JS(int, web_read, (const char *real, double off, uint8_t *dst, int n), {
    real >>>= 0; dst >>>= 0;
    // The game has no answer to a failed read (it hangs on its loading screen), and a play over the internet makes hundreds
    // of requests: a dropped one (a phone changing cell, a 5xx at the edge) is asked again after 0.3, 1, 2, 4 s.
    var r = UTF8ToString(real), waits = [300, 1000, 2000, 4000];
    var get = (url, range, into) => {       // the bytes copied into into, or -1 after the last try
        for (var t = 0; ; t++) {
            var got = Module.rnGet(url, range, off, into, 0);
            if (got >= 0) return got;
            err('files: ' + r + ' ' + url + ' ' + range + ': HTTP ' + Module.rnGetSt + ', try ' + (t + 1));
            if (t === waits.length) return -1;
            try { Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, waits[t]); }
            catch (e) { var end = Date.now() + waits[t]; while (Date.now() < end) {} }
        }
    };
    var names = Module.rnUrls.get(r) ? null : Module.rnZ.files[r];     // a blob: of the page wins
    if (names) {
        // Gzip pieces: the browser decodes them (Content-Encoding). This worker keeps its last rnZcap (24, 8 on a phone) in
        // SharedArrayBuffer slots of one piece each, reused on eviction, so the guest's 256 KB blocks of one piece cost one request.
        var P = Module.rnZ.piece, done = 0;
        while (done < n) {
            var at = off + done, k = Math.floor(at / P), name = names[k], piece = Module.rnZc.get(name);
            if (!name) break;
            if (piece) Module.rnZc.delete(name);
            else {
                var slot = null;
                if (Module.rnZc.size >= (Module.rnZcap || 4)) { var old = Module.rnZc.keys().next().value; slot = Module.rnZc.get(old); Module.rnZc.delete(old); }
                slot = slot ? new Uint8Array(slot.buffer) : new Uint8Array(new SharedArrayBuffer(P));
                var got = get('/game-z/' + name + '.gz', null, slot);
                if (got < 0) return -1;
                piece = slot.subarray(0, got);
            }
            Module.rnZc.set(name, piece);
            var a = piece.subarray(at - k * P, Math.min(piece.length, at - k * P + n - done));
            if (!a.length) break;
            HEAPU8.set(a, dst + done);
            done += a.length;
        }
        return done;
    }
    var url = Module.rnUrls.get(r) || '/' + r.split('/').map(encodeURIComponent).join('/');
    return get(url, 'bytes=' + off + '-' + (off + n - 1), HEAPU8.subarray(dst, dst + n));
});
#endif

// RN_FILELOG: every guest read (file, offset, size) and, on the web, every request to the server; default runs print only errors.
static int filelog(void) { static int v = -1; if (v < 0) v = getenv("RN_FILELOG") != NULL; return v; }
#ifdef __EMSCRIPTEN__
// A synchronous request holds the GIL while the page answers: with RN_FILELOG, the ones that take 5 ms or more are logged.
static void slow_log(const char *what, const char *rel, uint64_t t0) {
    if (filelog() && now_us() - t0 >= 5000) rn_log("slow request %s %s: %.1f ms (GIL held)", what, rel, (double)(now_us() - t0) / 1000);
}
#endif
#ifdef __EMSCRIPTEN__
// The save folder lives in this table after one GET of its index: lookups, listings and reads of what this page wrote
// never wait for the server, and writes go out behind the game, in order, from the page's main thread (save_send). Each
// synchronous request cost 2-3 ms with the GIL held: a save (~20 of them) took 40-70 ms in one frame of play (#5).
// The page is the folder's only writer (each port has its own save folder, tools/serve.py).
typedef struct { char rel[256]; int dir; uint64_t size; uint8_t *data; } SaveEnt;   // data NULL: on the server, not read yet
static SaveEnt *saves;
static int nsaves, capsaves;
static SaveEnt *save_get(const char *rel) {
    for (int k = 0; k < nsaves; k++) if (!strcasecmp(saves[k].rel, rel)) return &saves[k];
    return NULL;
}
static SaveEnt *save_add(const char *rel, int dir) {
    SaveEnt *e = save_get(rel);
    if (e) return e;
    if (nsaves == capsaves) {
        int cap = capsaves ? capsaves * 2 : 64;
        SaveEnt *n = realloc(saves, sizeof *saves * cap);
        if (!n) { rn_log("files: out of memory, save entry %s dropped", rel); return NULL; }
        saves = n; capsaves = cap;
    }
    e = &saves[nsaves++];
    memset(e, 0, sizeof *e);
    snprintf(e->rel, sizeof e->rel, "%s", rel);
    e->dir = dir;
    return e;
}
static void save_index(void) {
    static int loaded;
    if (loaded) return;
    loaded = 1;
    static char list[1 << 18];
    files_load();
    if (web_save_index(list, sizeof list) < 0) { rn_log("save folder index too big"); return; }
    for (char *l = list, *next; *l; l = next) {
        char *e = strchr(l, '\n');
        if (e) { *e = 0; next = e + 1; } else next = l + strlen(l);     // the last line may lack its '\n'
        char *t = strchr(l, '\t');
        if (!t) continue;                                                // a malformed line: skip it
        *t = 0;
        double v = atof(t + 1);
        for (char *c = strchr(l, '/'); c; c = strchr(c + 1, '/')) { *c = 0; save_add(l, 1); *c = '/'; }   // its parents
        SaveEnt *se = save_add(l, v < 0);
        if (se) se->size = v < 0 ? 0 : (uint64_t)v;
    }
}
// The bytes of a save file: read from the server once, then kept. 0 = e->data holds e->size bytes.
static int save_bytes(SaveEnt *e) {
    if (e->data) return 0;
    char real[300];
    snprintf(real, sizeof real, "save/%s", e->rel);
    e->data = malloc(e->size ? e->size : 1);
    files_load();
    if (e->data && (!e->size || web_read(real, 0, e->data, (int)e->size) == (int)e->size)) return 0;
    free(e->data);
    e->data = NULL;
    return -1;
}
// PUT a file (p, n), PUT a directory (dir), or DELETE (del), queued on the page's main thread (FIFO, then one promise
// chain): the game thread does not wait. A failed request is a console error in the page log.
static void save_send(const char *rel, const uint8_t *p, uint64_t n, int dir, int del) {
    char *r = strdup(rel);
    uint8_t *b = p ? malloc(n ? n : 1) : NULL;
    if (!r || (p && !b)) {      // out of memory: an empty PUT would truncate the player's save to 0 bytes, so send nothing
        free(r);
        free(b);
        rn_log("save: out of memory, %s not written", rel);
        MAIN_THREAD_ASYNC_EM_ASM({ if (Module.rnSaveFailed) Module.rnSaveFailed('out of memory'); });
        return;
    }
    if (n) memcpy(b, p, n);
    MAIN_THREAD_ASYNC_EM_ASM({
        var r = $0 >>> 0;      // one var per statement: a top-level comma would split the macro argument
        var b = $1 >>> 0;
        var rel = UTF8ToString(r);
        var url = '/save/' + rel.split('/').map(encodeURIComponent).join('/') + ($3 ? '/' : "");
        var body = b ? HEAPU8.slice(b, b + $2) : null;
        var method = $4 ? 'DELETE' : 'PUT';
        _free(r);
        if (b) _free(b);
        var bad = why => Module.rnSaveFailed(method + ' ' + rel + ': ' + why);    // web/index.html: the player sees it
        if (Module.rnSave) { Module.rnSave(method, rel, $3, body).catch(e => bad(e.message)); return; }   // web/opfs.js: in order, in its worker
        Module.rnSaveQ = (Module.rnSaveQ || Promise.resolve()).then(() => fetch(url, { method: method, body: body }))
            .then(x => { if (!x.ok && !($4 && x.status === 404)) bad('HTTP ' + x.status); }, e => bad(e));   // deleting what is gone: done
    }, r, b, (int)n, dir, del);
}
#endif
// 0 = found (size set), 1 = a directory, -1 = missing, -2 = outside the game and save folders.
// The Windows folder of this PC holds none of the files the host does not implement: C:\WINDOWS and its system32 are
// directories, anything below them is missing (ERROR_FILE_NOT_FOUND). Steam CEG probes a system32 path there (mafia2.exe
// 0xe821c0, the Wine oracle's AccountHealthAssets). Every other path outside the game and save folders stays -2.
static int windows_path(const char *gpath) {
    char p[512];
    absolute(gpath, p, sizeof p);
    if (strncasecmp(p, "C:/WINDOWS", 10) || (p[10] && p[10] != '/')) return -2;
    return !p[10] || !p[11] || !strcasecmp(p + 10, "/system32") || !strcasecmp(p + 10, "/system32/") ? 1 : -1;
}
static int lookup(const char *gpath, char *real, size_t n, uint64_t *size) {
    char rel[512];
    int save = game_rel(gpath, rel, sizeof rel);
    if (save < 0) return windows_path(gpath);
    if (save == 2 && !physx_root[0]) return -1;
#ifdef __EMSCRIPTEN__
    if (save == 2) return -1;
    files_load();
    if (save) {
        save_index();
        SaveEnt *e = *rel ? save_get(rel) : NULL;
        if (!*rel || (e && e->dir)) return 1;
        if (!e) return -1;
        snprintf(real, n, "save/%s", e->rel);
        *size = e->size;
        return 0;
    }
    char g[512];
    uint64_t t0 = now_us();
    double r = web_lookup(rel, g, sizeof g);
    slow_log("lookup", rel, t0);
    if (r == -2) return 1;
    if (r < 0) return -1;
    snprintf(real, n, "game/%s", g);
    *size = (uint64_t)r;
    return 0;
#else
    // Each component, matched without case against the directory on disk.
    snprintf(real, n, "%s", save == 2 ? physx_root : save ? save_root : root);
    for (char *c = rel; *c;) {
        char *e = strchr(c, '/');
        if (e) *e = 0;
        size_t len = strlen(real);
        snprintf(real + len, n - len, "/%s", c);
        struct stat sb;
        if (stat(real, &sb)) {
            real[len] = 0;
            DIR *d = opendir(real);
            int found = 0;
            struct dirent *de;
            while (d && (de = readdir(d)))
                if (!strcasecmp(de->d_name, c)) { snprintf(real + len, n - len, "/%s", de->d_name); found = 1; break; }
            if (d) closedir(d);
            if (!found) return -1;
        }
        if (!e) break;
        c = e + 1;
    }
    struct stat sb;
    if (stat(real, &sb)) return -1;
    if (S_ISDIR(sb.st_mode)) return 1;
    *size = (uint64_t)sb.st_size;
    return 0;
#endif
}

// 0 = a file, 1 = a directory, -1 = missing, -2 = outside the game folder.
int gf_stat(const char *gpath) {
    char real[512];
    uint64_t size;
    return lookup(gpath, real, sizeof real, &size);
}

static int save_rel(const char *gpath, char *rel, size_t n);
#ifdef __EMSCRIPTEN__
static void web_sds_opened(const char *real);
#endif
// Opens a game file: id >= 0, or -1 missing, -2 outside the folder, -3 a directory.
int gf_open(const char *gpath) {
    char real[512];
    uint64_t size = 0;
    int r = lookup(gpath, real, sizeof real, &size);
    if (r) return r == 1 ? -3 : r;
    for (int k = 0; k < MAXF; k++) {
        GFile *g = &files[k];
        if (g->used) continue;
        memset(g, 0, sizeof *g);
#ifndef __EMSCRIPTEN__
        g->f = fopen(real, "rb");
        if (!g->f) return -1;
#endif
        g->used = 1;
        g->refs = 1;
        g->size = size;
        snprintf(g->real, sizeof g->real, "%s", real);
#ifdef __EMSCRIPTEN__
        // A save is read whole at open, from the save folder's table (save_bytes): a later write never tears a load.
        char rel[512];
        if (save_rel(gpath, rel, sizeof rel) == 1) {
            SaveEnt *e = save_get(real + 5);
            g->cap = size;
            g->data = malloc(size ? size : 1);
            if (!e || save_bytes(e) || !g->data) { free(g->data); g->data = NULL; g->used = g->refs = 0; return -1; }
            memcpy(g->data, e->data, size);
            g->snap = 1;                                      // gf_read serves it from memory; the handle stays read-only
        }
#endif
        snprintf(last_open, sizeof last_open, "%s", gpath);
#ifdef __EMSCRIPTEN__
        web_sds_opened(g->real);
#endif
        return k;
    }
    return -1;
}
uint64_t gf_size(int id) { return files[id].size; }
void gf_retain(int id) {
    if (id >= 0 && id < MAXF && files[id].used) files[id].refs++;
}
void gf_close(int id) {
    if (id < 0 || id >= MAXF || !files[id].used) return;
    if (--files[id].refs > 0) return;
    gf_flush(id);
    if (files[id].f) { fclose(files[id].f); files[id].f = NULL; }
    free(files[id].data);
    files[id].data = NULL;
    files[id].used = 0;
}
// Reads up to n bytes at off; returns the count (short at the end of the file), -1 on an I/O error.
#ifdef __EMSCRIPTEN__
// ---- the web block cache and its I/O worker ------------------------------------------------------------
// BLOCK-byte blocks of every open file in one LRU table, under blk_mu (guest threads read concurrently; nothing waits with
// it held). Requests go to web/io.js through rn_io_req, a table in shared memory: it fetches, writes into wasm memory and
// wakes the waiter, concurrently for every thread. A cache run needs no waiter: the worker publishes each block's state
// itself, so reading ahead costs the guest nothing.
// Read-ahead is per stream, not global: a miss on the block after a cached one doubles that block's run (.. RA_MAX blocks),
// so interleaved streams (radio and city archives) keep their own windows; a miss at the start of a file takes RA_FIRST
// (the loaders read whole files); any other miss takes one block. Reaching a run's marked block (the first of a sequential
// run, the second of a file's first run: a header read alone costs nothing more) asks for the next run.
#define RA_MAX 64                  // 16 MB per request at most: halves serial WAN Range RTTs on large district SDS files
#define EAGER_MAX (40ull << 20)    // archives up to this size get all their runs at the first miss (block_get)
#define RA_FIRST 32                // 8 MB at a file's start: covers most interior/car/script SDS files in one range
enum { BLK_FREE, BLK_LOADING, BLK_READY };
typedef struct { uint64_t key, blk, used; uint8_t *p; _Atomic int32_t st; int32_t len, run, ahead; } Block;
static pthread_mutex_t blk_mu = PTHREAD_MUTEX_INITIALIZER;
static Block blocks[NBLOCKS];
static uint64_t block_clock;

#define IO_SLOTS 32
enum { IO_FREE, IO_FILL, IO_POSTED, IO_TAKEN, IO_DONE };
typedef struct {
    _Atomic int32_t state;
    int32_t result, status, text, cap, nblk;    // nblk: a cache run (no waiter); 0: one buffer (dst, cap), a thread waits
    uint8_t *dst;
    Block *blk[RA_MAX];
    char url[1024], range[48];
} IoReq;
static IoReq io_req[IO_SLOTS];
static _Atomic int32_t io_seq, io_ready;
static _Thread_local int32_t io_status;

EMSCRIPTEN_KEEPALIVE int rn_io_on(void) { return atomic_load(&io_ready); }
EMSCRIPTEN_KEEPALIVE int rn_io_cache_blocks(void) { int n = 0; for (int i = 0; i < NBLOCKS; i++) n += blocks[i].p != NULL; return n; }   // blocks holding memory (BLOCK bytes each)
EMSCRIPTEN_KEEPALIVE int rn_io_status(void) { return io_status; }
// What web/io.js needs to know of this layout; it sets the first word when it is serving.
EMSCRIPTEN_KEEPALIVE const uint32_t *rn_io_layout(void) {
    static uint32_t l[18];
    const uint32_t v[18] = {(uint32_t)(uintptr_t)&io_ready, (uint32_t)(uintptr_t)&io_seq, (uint32_t)(uintptr_t)io_req, IO_SLOTS,
        sizeof(IoReq), offsetof(IoReq, result), offsetof(IoReq, status), offsetof(IoReq, text), offsetof(IoReq, cap),
        offsetof(IoReq, nblk), offsetof(IoReq, dst), offsetof(IoReq, blk), offsetof(IoReq, url), offsetof(IoReq, range),
        offsetof(Block, st), offsetof(Block, len), offsetof(Block, p), BLOCK};
    memcpy(l, v, sizeof l);
    return l;
}
static IoReq *io_slot(void) {
    for (int i = 0; i < IO_SLOTS; i++) {
        int32_t was = IO_FREE;
        if (atomic_compare_exchange_strong(&io_req[i].state, &was, IO_FILL)) return &io_req[i];
    }
    return NULL;
}
static void io_post(IoReq *q) {
    atomic_store(&q->state, IO_POSTED);
    atomic_fetch_add(&io_seq, 1);
    emscripten_futex_wake(&io_seq, 1);
}
// One request for Module.rnGet (web_files), with its XHR path's result: bytes copied, -1 network, -2 status or size.
EMSCRIPTEN_KEEPALIVE int rn_io_get(const char *url, const char *range, int text, uint8_t *dst, int cap) {
    IoReq *q;
    while (!(q = io_slot())) emscripten_thread_sleep(1);
    q->nblk = 0;
    q->text = text;
    q->dst = dst;
    q->cap = cap;
    snprintf(q->url, sizeof q->url, "%s", url);
    snprintf(q->range, sizeof q->range, "%s", range ? range : "");
    io_post(q);
    for (int32_t s; (s = atomic_load(&q->state)) != IO_DONE;) emscripten_futex_wait(&q->state, s, INFINITY);
    int r = q->result;
    io_status = q->status;
    atomic_store(&q->state, IO_FREE);
    return r;
}

// A read nobody waits on: posted to web/io.js, its slot returned (-1: none free, or a file only web_read can serve). web_async_got:
// 0 while it runs (the worker writes into dst until then), else 1, the slot freed and *got its bytes (negative: failed).
int web_async_read(const char *real, uint64_t off, uint8_t *dst, uint32_t n) {
    char url[1024];
    IoReq *q = rn_io_on() && web_plain_url(real, url, sizeof url) ? io_slot() : NULL;
    if (!q) return -1;
    q->nblk = 0; q->text = 0; q->dst = dst; q->cap = (int32_t)n;
    snprintf(q->url, sizeof q->url, "%s", url);
    snprintf(q->range, sizeof q->range, "bytes=%llu-%llu", (unsigned long long)off, (unsigned long long)(off + n - 1));
    io_post(q);
    return (int)(q - io_req);
}
int web_async_got(int slot, int *got) {
    IoReq *q = &io_req[slot];
    if (atomic_load(&q->state) != IO_DONE) return 0;
    *got = q->result;
    atomic_store(&q->state, IO_FREE);
    return 1;
}

extern int rn_feel_gm_init_on(void);
extern uint64_t rn_feel_now_ns(void);
extern void rn_feel_gm_reacq(uint32_t k, uint64_t *wait_ns_out, uint32_t *blk_k_out);
extern void rn_feel_gm_add_exclude(uint64_t sleep_ns, uint64_t gm_wait_ns);
static int feel_io_on(void) { static int v = -1; if (__builtin_expect(v < 0, 0)) v = rn_feel_gm_init_on(); return v; }
// Reads of floor archives (host/sds_class.h) that a guest thread is waiting on, per class: the count, and when the count last
// left 0. rn_io_sync_world_present holds Present() on them; the entity archives (cars/, hchar/, script/, ...) are never counted.
static _Atomic int32_t world_io_waiting[SDS_CLASSES];
static _Atomic uint64_t world_io_start_us[SDS_CLASSES];
static _Atomic uint64_t spawn_epoch_us;            // the last chapter/mission start (see rn_io_sync_world_present, web_sds_opened)
extern void win32_io_freeze_begin(void);
extern void win32_io_freeze_end(void);

static char world_io_name[SDS_CLASSES][96];      // the last archive a guest thread waited on, per class (the hold log)
static inline void world_io_wait_enter(int cls);
static inline void world_io_wait_enter_named(int cls, const char *real) {
    if (cls) snprintf(world_io_name[cls], sizeof world_io_name[cls], "%s", real);
    world_io_wait_enter(cls);
}
static inline void world_io_wait_enter(int cls) {
    if (!cls) return;
    if (atomic_fetch_add_explicit(&world_io_waiting[cls], 1, memory_order_acq_rel) == 0)
        atomic_store_explicit(&world_io_start_us[cls], (uint64_t)(emscripten_get_now() * 1000.0), memory_order_relaxed);
}
static inline void world_io_wait_leave(int cls) {
    if (!cls) return;
    if (atomic_fetch_sub_explicit(&world_io_waiting[cls], 1, memory_order_acq_rel) == 1)
        emscripten_futex_wake((void *)&world_io_waiting[cls], INT32_MAX);
}

// One request to the server, counted for the telemetry (callers hold the GIL and no mutex).
static int timed_read(const char *real, uint64_t at, uint8_t *dst, uint32_t n) {
    files_load();
    double t0_ms = emscripten_get_now();
    uint64_t f0 = feel_io_on() ? rn_feel_now_ns() : 0;
    int wcls = sds_class(real);
    int held = !rn_par || rn_hl_held;
    if (held) gil_release();
    world_io_wait_enter_named(wcls, real);
    int r = web_read(real, (double)at, dst, (int)n);
    world_io_wait_leave(wcls);
    double dt_ms = emscripten_get_now() - t0_ms;
    if (held) {
        if (f0) {
            uint64_t f1 = rn_feel_now_ns(), wns = 0; uint32_t blk = 0;
            rn_feel_gm_reacq(0, &wns, &blk);
            rn_feel_gm_add_exclude(f1 > f0 ? (f1 - f0) : 0, wns);
        } else {
            gil_acquire();
        }
    }
    if (filelog()) { static int k; if (k++ < 40000) rn_log("fetch %s off %llu n %u -> %d %.1f ms", real, (unsigned long long)at, n, r, dt_ms); }
    rn_telem.read_ms += dt_ms;
    rn_telem.reads++;
    rn_telem.read_kb += (r > 0 ? (uint32_t)r : 0) >> 10;
    return r;
}
static uint64_t path_key(const char *s) { uint64_t h = 1469598103934665603ull; for (; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull; return h; }
static int cache_limit(void) {
    static int limit;
    if (!limit) {
        const char *s = getenv("RN_FILECACHE_MB");
        long mb = s ? strtol(s, NULL, 10) : 0;
        limit = mb <= 0 || mb > NBLOCKS / 4 ? NBLOCKS : (mb < 8 ? 8 : (int)mb) * 4;
    }
    return limit;
}
static Block *block_find(uint64_t key, uint64_t b) {
    for (int i = 0; i < cache_limit(); i++) if (blocks[i].st != BLK_FREE && blocks[i].key == key && blocks[i].blk == b) return &blocks[i];
    return NULL;
}
static Block *block_slot(void) {        // a free slot, else the least recently used one not being loaded
    Block *v = NULL;
    for (int i = 0; i < cache_limit(); i++) {
        if (blocks[i].st == BLK_FREE) return &blocks[i];
        if (blocks[i].st == BLK_READY && (!v || blocks[i].used < v->used)) v = &blocks[i];
    }
    return v;
}
// blk_mu held. Claims blocks b.. (at most run, up to the next cached one) and fills them: by web/io.js without waiting, or
// else here (blk_mu is released for the request) if the caller can wait: read-ahead cannot. The first block, or NULL.
static Block *run_start(const char *real, uint64_t size, uint64_t key, uint64_t b, int run, int mark, int can_wait) {
    if (b * BLOCK >= size) return NULL;
    char url[1024];
    IoReq *q = rn_io_on() && web_plain_url(real, url, sizeof url) ? io_slot() : NULL;
    if (!q && !can_wait) return NULL;
    Block *got[RA_MAX];
    int nb = 0;
    for (; nb < run && (b + nb) * BLOCK < size && !block_find(key, b + nb); nb++) {
        Block *v = block_slot();
        if (!v || (!v->p && !(v->p = malloc(BLOCK)))) break;
        v->st = BLK_LOADING;
        v->key = key; v->blk = b + nb; v->len = 0; v->run = run; v->ahead = nb == mark; v->used = ++block_clock;
        got[nb] = v;
    }
    if (!nb) { if (q) atomic_store(&q->state, IO_FREE); return NULL; }
    uint64_t at = b * BLOCK, want = size - at < (uint64_t)nb * BLOCK ? size - at : (uint64_t)nb * BLOCK;
    if (q) {
        q->text = 0;  // A recycled chapter prefetch still has text == 2, which would strand these blocks in BLK_LOADING.
        q->nblk = nb;
        memcpy(q->blk, got, nb * sizeof *got);
        snprintf(q->url, sizeof q->url, "%s", url);
        snprintf(q->range, sizeof q->range, "bytes=%llu-%llu", (unsigned long long)at, (unsigned long long)(at + want - 1));
        io_post(q);
        rn_telem.reads++;
        rn_telem.read_kb += (uint32_t)(want >> 10);
        return got[0];
    }
    uint8_t *buf = malloc((size_t)want);
    pthread_mutex_unlock(&blk_mu);
    int r = buf ? timed_read(real, at, buf, (uint32_t)want) : -1;
    pthread_mutex_lock(&blk_mu);
    for (int k = 0; k < nb; k++) {
        int64_t len = (int64_t)r - (int64_t)k * BLOCK;
        got[k]->len = len <= 0 ? 0 : len < BLOCK ? (int32_t)len : BLOCK;
        if (got[k]->len) memcpy(got[k]->p, buf + (size_t)k * BLOCK, got[k]->len);
        atomic_store(&got[k]->st, got[k]->len ? BLK_READY : BLK_FREE);
        emscripten_futex_wake(&got[k]->st, INT32_MAX);
    }
    free(buf);
    return got[0]->len ? got[0] : NULL;
}
// Ages (ms) of the oldest read waiting on each floor class, -1 where none waits (host/sds_class.h sds_hold_cap_ms).
static void world_io_ages(double *age, double now_ms) {
    age[SDS_NONE] = -1.0;
    for (int c = SDS_DISTRICT; c < SDS_CLASSES; c++) {
        if (atomic_load_explicit(&world_io_waiting[c], memory_order_acquire) <= 0) { age[c] = -1.0; continue; }
        double st = (double)atomic_load_explicit(&world_io_start_us[c], memory_order_relaxed) / 1000.0;
        age[c] = st > 0.0 && now_ms > st ? now_ms - st : 0.0;
    }
}
// Called by Present (with NO locks held: both d3d9_mu and gil released).
// Stops the guest clock while a floor archive (the spawn floor, an interior like Midtown 10.3 shops/argaraz.sds, a district)
// is still downloading, so physics and spawning cannot outrun it and PhysX sees no dt spike. Which archives hold it, from
// when and for how long: host/sds_class.h. Entity streams (cars/, hchar/, script/, traffic/, ...) never do.
void rn_io_sync_world_present(int in_gameplay) {
    static int was_in;
    if (!in_gameplay) { was_in = 0; return; }
    double t0_ms = emscripten_get_now();
    if (!was_in) { was_in = 1; atomic_store(&spawn_epoch_us, (uint64_t)(t0_ms * 1000.0)); }   // gameplay (re)starts: a spawn
    if (__builtin_expect(atomic_load_explicit(&world_io_waiting[SDS_CRITICAL], memory_order_acquire) <= 0 &&
                         atomic_load_explicit(&world_io_waiting[SDS_DISTRICT], memory_order_acquire) <= 0, 1)) return;
    double age[SDS_CLASSES], epoch_ms = (double)atomic_load(&spawn_epoch_us) / 1000.0;
    world_io_ages(age, t0_ms);
    double cap = sds_hold_cap_ms(age, t0_ms - epoch_ms);
    if (cap <= 0.0) return;
    int why = age[SDS_CRITICAL] >= SDS_HOLD_MS ? SDS_CRITICAL : SDS_DISTRICT;
    win32_io_freeze_begin();
    double deadline = t0_ms + cap;
    for (;;) {
        double now = emscripten_get_now(), rem = deadline - now;
        world_io_ages(age, now);
        if (rem <= 0.0 || sds_hold_cap_ms(age, now - epoch_ms) <= 0.0) break;
        int c = age[SDS_CRITICAL] >= SDS_HOLD_MS ? SDS_CRITICAL : SDS_DISTRICT;
        int32_t w = atomic_load_explicit(&world_io_waiting[c], memory_order_acquire);
        if (w <= 0) continue;
        host_wait_change((void *)&world_io_waiting[c], w, rem < 50.0 ? rem : 50.0);
    }
    win32_io_freeze_end();
    double held = emscripten_get_now() - t0_ms;
    if (held >= 100.0) rn_log("io: Present held %.0f ms on %s %s, %.0f s after spawn", held,
                              why == SDS_CRITICAL ? "floor" : "district", world_io_name[why], (t0_ms - epoch_ms) / 1000.0);
}

// Bink consumes 256 KiB per decoder refill, up to ~11 refills/s on average (fmv1004).
// Start 2 MiB alongside the track table and audio, then keep one 4 MiB run ahead:
// fmv1004 consumes 2 MiB in as little as 267 ms, barely one WAN round trip.
enum { VIDEO_FIRST = 8, VIDEO_MAX = 16 };
// The first block alone (the picture starts as soon as it is here), the rest of the first 2 MiB beside it.
void web_video_start(const char *real, uint64_t end) {
    pthread_mutex_lock(&blk_mu);
    run_start(real, end, path_key(real), 0, 1, -1, 0);
    run_start(real, end, path_key(real), 1, VIDEO_FIRST - 1, 0, 0);
    pthread_mutex_unlock(&blk_mu);
}
// 1 if a decoder read of n bytes at off would not wait. A block nobody asked for yet is asked for here.
int web_video_have(const char *real, uint64_t end, uint64_t off, uint32_t n) {
    static _Thread_local int indexed;
    if (!indexed) { files_load(); indexed = 1; }
    uint64_t key = path_key(real);
    int have = 1;
    pthread_mutex_lock(&blk_mu);
    for (uint64_t b = off / BLOCK; b <= (off + n - 1) / BLOCK; b++) {
        Block *c = block_find(key, b);
        if (c ? c->st == BLK_LOADING : run_start(real, end, key, b, VIDEO_FIRST, 0, 0) != NULL) have = 0;
    }
    pthread_mutex_unlock(&blk_mu);
    return have;
}

// blk_mu held, on entry and return. The block b of the file, loaded; NULL if it could not be (the caller reads directly).
static Block *block_get(const char *real, uint64_t size, uint64_t b, int video) {
    uint64_t key = path_key(real);
    Block *c = block_find(key, b);
    if (!c) {
        Block *prev = b ? block_find(key, b - 1) : NULL;
        int run = video ? VIDEO_FIRST : prev ? prev->run * 2 : b ? 1 : RA_FIRST;
        if (run > RA_MAX) run = RA_MAX;
        c = run_start(real, size, key, b, run, video || prev || !b ? 0 : -1, 1);
        // A loader reads a whole archive from its first block: send every run of a mid-size one now, so a WAN pays one round
        // trip for the file and not one per RA_MAX run (the later runs would only start once this one had arrived).
        size_t rl = strlen(real);
        if (c && !b && !prev && size > (uint64_t)RA_FIRST * BLOCK && size <= EAGER_MAX && rl > 4 && !strcasecmp(real + rl - 4, ".sds"))
            for (uint64_t nb = RA_FIRST; nb * BLOCK < size; nb += RA_MAX) run_start(real, size, key, nb, RA_MAX, -1, 0);
    }
    int wcls = (c && c->st == BLK_LOADING) ? sds_class(real) : 0;
    while (c && c->st == BLK_LOADING) {
        double t0_ms = emscripten_get_now();
        uint64_t f0 = feel_io_on() ? rn_feel_now_ns() : 0;
        int held = !rn_par || rn_hl_held;
        pthread_mutex_unlock(&blk_mu);
        if (held) gil_release();
        world_io_wait_enter_named(wcls, real);
        emscripten_futex_wait(&c->st, BLK_LOADING, INFINITY);
        world_io_wait_leave(wcls);
        if (held) {
            if (f0) {
                uint64_t f1 = rn_feel_now_ns(), wns = 0; uint32_t blk = 0;
                rn_feel_gm_reacq(0, &wns, &blk);
                rn_feel_gm_add_exclude(f1 > f0 ? (f1 - f0) : 0, wns);
            } else {
                gil_acquire();
            }
        }
        pthread_mutex_lock(&blk_mu);
        rn_telem.read_ms += emscripten_get_now() - t0_ms;
        c = block_find(key, b);          // failed (freed), or evicted and reused since
    }
    if (!c) return NULL;
    c->used = ++block_clock;
    if (c->ahead) {                      // the stream reached this run: ask for the one after it
        c->ahead = 0;
        int run = c->run * 2, limit = video ? VIDEO_MAX : RA_MAX;
        if (run > limit) run = limit;
        uint64_t next = b + 1;
        while (next - b <= (uint64_t)c->run && block_find(key, next)) next++;
        run_start(real, size, key, next, run, 0, 0);
        if (c->key != key || c->blk != b || c->st != BLK_READY) return NULL;     // the new run took its slot
    }
    return c;
}

// ---- chapter prefetch --------------------------------------------------------------------------------------------------------
// A chapter load opens its mNN* archives (script/, script_sounds/, missionscript/) one after the other from one loader thread:
// on a WAN each costs a full round trip before the next one is even asked for (21 files, 38 MB for Chapter 1). The first of
// them tells us the chapter, so every sibling is handed to web/io.js at once (a request with text == 2: no waiter, url holds
// "url\tsize\n" lines): it fetches them 8 at a time over HTTP/2 and answers the loader's own reads from what it holds.
EM_JS(int, web_chapter_siblings, (const char *real, const char *lang, int ch, char *out, int outsz), {
    real >>>= 0; out >>>= 0; lang >>>= 0;
    var mine = 'pc/sds_' + UTF8ToString(lang) + '/';                // the archives of the language in use, not the English ones
    var self = UTF8ToString(real), pre = 'm' + (ch < 10 ? '0' : "") + ch, s = "", ok = new Set(['script', 'script_sounds', 'missionscript']);
    for (var [low, e] of Module.rnIndex.files) {
        var q = low.split('/');
        if (q.length !== 4 || q[0] !== 'pc' || (q[1] !== 'sds' && q[1] !== 'sds_en') || !ok.has(q[2]) || !q[3].startsWith(pre) || !q[3].endsWith('.sds')) continue;
        if (q[1] === 'sds_en') e = Module.rnFind(mine + q[2] + '/' + q[3]) || e;
        var r = 'game/' + e[0];
        if (r === self || Module.rnUrls.get(r) || Module.rnZ.files[r]) continue;      // not a plain URL io.js could fetch
        var line = '/' + r.split('/').map(encodeURIComponent).join('/') + '\t' + e[1] + '\n';
        if (lengthBytesUTF8(s + line) >= outsz) break;
        s += line;
    }
    stringToUTF8(s, out, outsz);
    return s.length;
});
const char *rn_language_code(void);         // host/language.inc
static void web_sds_opened(const char *real) {
    size_t n = strlen(real), dl;
    if (n < 4 || strcasecmp(real + n - 4, ".sds")) return;
    const char *dir = sds_dir_of(real, &dl);
    if (!dir) return;
    if (dl == 13 && !strncasecmp(dir, "missionscript", 13))       // a chapter or mission starts: its spawn floor is in flight
        atomic_store(&spawn_epoch_us, (uint64_t)(emscripten_get_now() * 1000.0));
    static const char *const dirs[] = {"script", "script_sounds", "missionscript"};
    int ok = 0;
    for (size_t i = 0; i < 3; i++) if (strlen(dirs[i]) == dl && !strncasecmp(dir, dirs[i], dl)) ok = 1;
    const char *f = dir + dl + 1;
    if (!ok || (f[0] | 32) != 'm' || !isdigit((unsigned char)f[1]) || !isdigit((unsigned char)f[2]) || !rn_io_on()) return;
    static _Atomic uint8_t seen[100];
    int ch = (f[1] - '0') * 10 + (f[2] - '0');
    if (atomic_exchange(&seen[ch], 1)) return;
    static char list[4096];
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    int len = web_chapter_siblings(real, rn_language_code(), ch, list, sizeof list);
    for (int at = 0, post = 0; at < len && post < 6; post++) {      // chunks of whole lines that fit one request's url
        int end = at, k = at;
        while (k < len) {
            const char *nl = memchr(list + k, '\n', len - k);
            if (!nl || (int)(nl - list) + 1 - at >= 1000) break;
            k = (int)(nl - list) + 1;
            end = k;
        }
        if (end == at) break;
        IoReq *q = io_slot();
        if (!q) break;                      // every slot busy with a demand read: those come first
        q->nblk = 0; q->text = 2; q->cap = 0; q->dst = NULL; q->range[0] = 0;
        memcpy(q->url, list + at, end - at);
        q->url[end - at] = 0;
        io_post(q);
        at = end;
    }
    pthread_mutex_unlock(&mu);
}

int64_t web_cached_read(const char *real, uint64_t size, uint64_t off, uint8_t *dst, uint32_t n, int video) {
    static _Thread_local int indexed;        // web_plain_url needs this worker's index; the file may be another thread's open
    if (!indexed) { files_load(); indexed = 1; }
    uint32_t done = 0;
    while (done < n) {
        uint64_t at = off + done;
        uint32_t want = n - done;
        if (!video && want >= BLOCK) {        // large reads go straight to the destination
            int r = timed_read(real, at, dst + done, want);
            if (r <= 0) return -1;
            done += (uint32_t)r;
            continue;
        }
        pthread_mutex_lock(&blk_mu);      // the copy out of the block is under the lock too: a helper may evict it
        Block *b = block_get(real, size, at / BLOCK, video);
        if (!b) {                         // a failed or uncacheable block: read the rest of it directly (web_read retries)
            pthread_mutex_unlock(&blk_mu);
            uint32_t k = BLOCK - (uint32_t)(at % BLOCK);
            int r = timed_read(real, at, dst + done, k < want ? k : want);
            if (r <= 0) return done ? (int64_t)done : -1;
            done += (uint32_t)r;
            continue;
        }
        uint32_t o = (uint32_t)(at - b->blk * BLOCK);
        if (o >= b->len) { pthread_mutex_unlock(&blk_mu); return done ? (int64_t)done : -1; }     // the server gave less than the file's size
        uint32_t k = b->len - o;
        if (k > want) k = want;
        memcpy(dst + done, b->p + o, k);
        // A long movie would evict the whole city cache. Release each block as the decoder finishes it.
        if (video && o + k == (uint32_t)b->len) atomic_store(&b->st, BLK_FREE);
        pthread_mutex_unlock(&blk_mu);
        done += k;
    }
    return done;
}
#endif
// 1: gf_read of these bytes would not wait. 0: they are on their way (whole blocks, so what lies next to them comes too); ask again.
int gf_ready(int id, uint64_t off, uint32_t n) {
#ifdef __EMSCRIPTEN__
    static _Thread_local int indexed;
    char real[512];
    uint64_t size = files[id].size;
    snprintf(real, sizeof real, "%s", files[id].real);
    if (!rn_io_on() || !n || off + n > size) return 1;
    if (!indexed) { files_load(); indexed = 1; }
    uint64_t key = path_key(real);
    int have = 1;
    pthread_mutex_lock(&blk_mu);
    for (uint64_t b = off / BLOCK; b <= (off + n - 1) / BLOCK; b++) {
        Block *c = block_find(key, b);
        if (!c) run_start(real, size, key, b, 1, 0, 0);
        if (!c || c->st == BLK_LOADING) have = 0;
    }
    pthread_mutex_unlock(&blk_mu);
    return have;
#else
    (void)id; (void)off; (void)n;
    return 1;
#endif
}

int64_t gf_read(int id, uint64_t off, uint8_t *dst, uint32_t n) {
    GFile *g = &files[id];
    if (filelog()) { static int k; if (k++ < 40000) rn_log("fread %s off %llu n %u", g->real, (unsigned long long)off, n); }
    if (off >= g->size) return 0;
    if (n > g->size - off) n = (uint32_t)(g->size - off);
    if (g->save || g->snap) { memcpy(dst, g->data + off, n); return n; }
#ifdef __EMSCRIPTEN__
    char real[512];
    snprintf(real, sizeof real, "%s", g->real);
    return web_cached_read(real, g->size, off, dst, n, 0);
#else
    if (fseeko(g->f, (off_t)off, SEEK_SET)) return -1;
    int64_t got = (int64_t)fread(dst, 1, n, g->f);
    return got;
#endif
}

// ---- writes: only inside the save folder; the game folder is read-only ------------------------

static int save_rel(const char *gpath, char *rel, size_t n) { return game_rel(gpath, rel, n); }

static int put_whole(const char *rel, const char *real, const uint8_t *p, uint64_t n) {
#ifdef __EMSCRIPTEN__
    (void)real;
    SaveEnt *e = save_add(rel, 0);
    uint8_t *d = e ? malloc(n ? n : 1) : NULL;
    if (!d || e->dir) { free(d); return -1; }
    if (n) memcpy(d, p, n);
    free(e->data);
    e->data = d;
    e->size = n;
    save_send(e->rel, p, n, 0, 0);
    return 0;
#else
    (void)rel;
    FILE *f = fopen(real, "wb");
    if (!f) return -1;
    size_t w = n ? fwrite(p, 1, n, f) : 0;
    return fclose(f) || w != n ? -1 : 0;
#endif
}

// The real path (native) of a save path that may not exist yet: its parent must be a directory.
static int save_target(const char *gpath, char *rel, char *real, size_t n) {
    if (save_rel(gpath, rel, 512) != 1) return -2;
    // A top-level save entry (C:\\Users, C:\\ProgramData, C:\\Documents and Settings\\Player): its parent is the save root.
    if (!strchr(rel, '/')) {
#ifdef __EMSCRIPTEN__
        snprintf(real, n, "save/%s", rel);
#else
        snprintf(real, n, "%s/%s", save_root, rel);
#endif
        return 0;
    }
    char parent[600];
    snprintf(parent, sizeof parent, "%s", gpath);
    size_t plen = strlen(parent);
    while (plen > 1 && (parent[plen - 1] == '\\' || parent[plen - 1] == '/')) parent[--plen] = 0;
    char *s = strrchr(parent, '\\');
    char *slash = strrchr(parent, '/');
    if (slash && (!s || slash > s)) s = slash;
    if (!s) return -2;
    *s = 0;
    char preal[512];
    uint64_t sz;
    if (lookup(parent, preal, sizeof preal, &sz) != 1) return -3;
#ifdef __EMSCRIPTEN__
    snprintf(real, n, "save/%s", rel);
#else
    snprintf(real, n, "%s/%s", preal, s + 1);
#endif
    return 0;
}

int gf_create(const char *gpath, int disp, int *existed) {
    char rel[512], real[512];
    uint64_t size = 0;
    int r = lookup(gpath, real, sizeof real, &size), save = save_rel(gpath, rel, sizeof rel);
    if (r == -2 || save != 1) return r == -2 ? -2 : -5;     // outside, or the read-only game folder
    if (r == 1) return -3;
    *existed = r == 0;
    if (r == 0 && disp == 1) return -4;                       // CREATE_NEW
    if (r != 0 && (disp == 3 || disp == 5)) return -1;        // OPEN_EXISTING, TRUNCATE_EXISTING
    if (r != 0) {
        int t = save_target(gpath, rel, real, sizeof real);
        if (t) return t == -3 ? -6 : t;                       // -6: the folder does not exist
    }
    int k = 0;
    while (k < MAXF && files[k].used) k++;
    if (k == MAXF) return -1;
    GFile *g = &files[k];
    memset(g, 0, sizeof *g);
    g->used = g->refs = g->save = 1;
    snprintf(g->real, sizeof g->real, "%s", real);
    g->cap = size > 4096 ? size : 4096;
    if (!(g->data = calloc(1, g->cap))) { g->used = g->refs = g->save = g->cap = 0; return -1; }
    if (r == 0 && disp != 2 && disp != 5) {                   // keep the contents
#ifdef __EMSCRIPTEN__
        SaveEnt *e = save_get(real + 5);
        if (!e || save_bytes(e)) { gf_close(k); return -1; }
        memcpy(g->data, e->data, size);
#else
        FILE *f = fopen(real, "rb");
        if (!f || fread(g->data, 1, size, f) != size) { if (f) fclose(f); free(g->data); g->data = NULL; g->used = g->refs = 0; return -1; }
        fclose(f);
#endif
        g->size = size;
    } else g->dirty = 1;                                      // created or truncated: exists from now on
    // A file that existed keeps its old bytes on the server until the game closes the new one: a save is never half-empty.
    if (g->dirty && r != 0) gf_flush(k);
    snprintf(last_open, sizeof last_open, "%s", gpath);
    return k;
}

int gf_is_save(int id) { return files[id].save; }

int64_t gf_write(int id, uint64_t off, const uint8_t *src, uint32_t n) {
    GFile *g = &files[id];
    if (!g->save) return -1;
    // A save is small; guard off and n separately so off+n cannot wrap uint64_t around g->cap or loop cap*=2 to 0.
    if (off > (1ull << 31) || n > (1ull << 31) - off) return -1;
    if (off + n > g->cap) {
        uint64_t cap = g->cap ? g->cap : 4096;
        while (off + n > cap) cap *= 2;
        uint8_t *d = realloc(g->data, cap);
        if (!d) return -1;                                    // the old buffer stays valid and owned by g
        g->data = d;
        memset(g->data + g->cap, 0, cap - g->cap);
        g->cap = cap;
    }
    memcpy(g->data + off, src, n);
    if (off + n > g->size) g->size = off + n;
    g->dirty = 1;
    return n;
}

int gf_truncate(int id, uint64_t size) {
    GFile *g = &files[id];
    if (!g->save) return -1;
    if (size > g->size) { uint8_t z = 0; if (gf_write(id, size - 1, &z, 1) < 0) return -1; }
    else if (g->data && size < g->size) memset(g->data + size, 0, g->size - size);
    g->size = size;
    g->dirty = 1;
    return 0;
}

int gf_flush(int id) {
    GFile *g = &files[id];
    if (!g->save || !g->dirty) return 0;
    char rel[512];
    snprintf(rel, sizeof rel, "%s", g->real + (strncmp(g->real, "save/", 5) ? 0 : 5));
    uint64_t t0 = now_us();
    if (put_whole(rel, g->real, g->data, g->size)) return -1;
    rn_telem.save_ms += (double)(now_us() - t0) / 1000;     // web/telemetry.js: save windows
    rn_telem.saves++;
    rn_telem.save_kb += (uint32_t)(g->size >> 10);
    g->dirty = 0;
    return 0;
}

// 0 made, 1 already there, -1 the parent is missing, -2 outside the save folder.
// CopyFileA / MoveFileA (MP2's quicksave backup copies slot 1 to slot 2: payne2-RE exe 0x410486). dst must be in the save folder.
// 0 done, -1 source missing or unreadable, -2 dst outside the save folder or an I/O error; fail_if_exists = 1 gives -3.
int gf_copy(const char *src, const char *dst, int fail_if_exists, int move) {
    int in = gf_open(src);
    if (in < 0) return -1;
    uint64_t n = gf_size(in);
    uint8_t *buf = malloc(n ? n : 1);
    if (!buf) { gf_close(in); return -2; }
    int64_t got = n ? gf_read(in, 0, buf, (uint32_t)n) : 0;
    gf_close(in);
    int existed = 0, out = got == (int64_t)n ? gf_create(dst, fail_if_exists ? 1 : 2, &existed) : -1, r = 0;
    if (out < 0) r = out == -4 ? -3 : -2;
    else {
        if (n && gf_write(out, 0, buf, (uint32_t)n) != (int64_t)n) r = -2;
        gf_close(out);
    }
    free(buf);
    if (!r && move) {
        char srel[512] = "", drel[512] = "";
        int ss = save_rel(src, srel, sizeof srel), ds = save_rel(dst, drel, sizeof drel);
        if (ss != 1 || ds != 1 || strcasecmp(srel, drel) != 0) gf_delete(src);
    }
    return r;
}
int gf_mkdir(const char *gpath) {
    char rel[512], real[512];
    int r = gf_stat(gpath);
    if (r == 1) return 1;
    if (r == 0) return 1;
    int t = save_target(gpath, rel, real, sizeof real);
    if (t) return t == -3 ? -1 : -2;
#ifdef __EMSCRIPTEN__
    SaveEnt *se = save_add(rel, 1);
    if (!se) return -2;
    save_send(se->rel, NULL, 0, 1, 0);
    return 0;
#else
    return mkdir(real, 0755) ? -1 : 0;
#endif
}

int gf_rmdir(const char *gpath) {
    char rel[512], real[512];
    uint64_t size;
    if (save_rel(gpath, rel, sizeof rel) != 1 || !*rel) return -2;
    if (lookup(gpath, real, sizeof real, &size) != 1) return -1;
#ifdef __EMSCRIPTEN__
    SaveEnt *e = save_get(rel);
    if (!e || !e->dir) return -1;
    size_t rl = strlen(e->rel);
    for (int i = 0; i < nsaves; i++) {
        if (&saves[i] == e) continue;
        if (!strncasecmp(saves[i].rel, e->rel, rl) && saves[i].rel[rl] == '/') return -3; // not empty
    }
    save_send(e->rel, NULL, 0, 1, 1);
    free(e->data);
    *e = saves[--nsaves];
    return 0;
#else
    if (!rmdir(real)) return 0;
    return -3;
#endif
}

// 0 deleted, -1 missing, -2 outside the save folder.
int gf_delete(const char *gpath) {
    char rel[512], real[512];
    uint64_t size;
    if (save_rel(gpath, rel, sizeof rel) != 1) return -2;
    if (lookup(gpath, real, sizeof real, &size) != 0) return -1;
#ifdef __EMSCRIPTEN__
    SaveEnt *e = save_get(real + 5);
    if (!e) return -1;
    save_send(e->rel, NULL, 0, 0, 1);
    free(e->data);
    *e = saves[--nsaves];
    return 0;
#else
    return unlink(real) ? -1 : 0;
#endif
}

static int wild(const char *p, const char *s) {
    for (; *p; p++, s++) {
        if (*p == '*') { for (; ; s++) { if (wild(p + 1, s)) return 1; if (!*s) return 0; } }
        if (!*s || (*p != '?' && tolower((unsigned char)*p) != tolower((unsigned char)*s))) return 0;
    }
    return !*s;
}

// SetCurrentDirectoryA: 0, -1 not a directory, -2 outside both folders.
int gf_set_cwd(const char *gpath) {
    char real[512], abs[512];
    uint64_t sz;
    int r = lookup(gpath, real, sizeof real, &sz);
    if (r == -2) return -2;
    if (r != 1) return -1;
    absolute(gpath, abs, sizeof abs);
    snprintf(cwd, sizeof cwd, "%s", abs);
    return 0;
}
// GetCurrentDirectoryA: the current directory with '\' separators.
void gf_get_cwd(char *out, size_t n) {
    snprintf(out, n, "%s", cwd);
    for (char *q = out; *q; q++) if (*q == '/') *q = '\\';
}

// Entry k (0 = first) of dir\pattern: 0 found (name, is_dir, size), -1 none, -2 outside both folders.
int gf_find(const char *gpath, int k, char *name, size_t n, int *is_dir, uint64_t *size) {
    char dir[600];
    snprintf(dir, sizeof dir, "%s", gpath);
    char *s = strrchr(dir, '\\');
    char *slash = strrchr(dir, '/');
    if (slash && (!s || slash > s)) s = slash;
    const char *pat = s ? s + 1 : dir;
    char patc[256];
    snprintf(patc, sizeof patc, "%s", pat);
    if (s) *s = 0; else snprintf(dir, sizeof dir, ".");
    if (!strcmp(patc, "*.*")) snprintf(patc, sizeof patc, "*");
    char rel[512], real[512];
    uint64_t sz;
    int save = game_rel(dir, rel, sizeof rel);
    if (save < 0) return -2;
    int r = lookup(dir, real, sizeof real, &sz);
    if (r == -2) return -2;
    if (r != 1 && !(save == 1 && !*rel)) return -1;
#ifdef __EMSCRIPTEN__
    static char list[65536], cache_rel[512];
    static int cache_valid = 0;
    if (save == 2) return -1;
    if (save) {     // the save folder's table: the names one level under rel
        size_t rl = strlen(rel);
        for (int i = 0; i < nsaves; i++) {
            const char *p = saves[i].rel;
            if (rl && (strncasecmp(p, rel, rl) || p[rl] != '/')) continue;
            if (rl) p += rl + 1;
            if (strchr(p, '/') || !*p) continue;
            if (wild(patc, p) && !k--) { snprintf(name, n, "%s", p); *is_dir = saves[i].dir; *size = saves[i].size; return 0; }
        }
        return -1;
    }
    files_load();
    // Game directory listings are read-only; cache the last directory to avoid O(N^2) web_list() round-trips during FindNextFileA.
    if (!cache_valid || strcmp(cache_rel, rel) != 0) {
        uint64_t t0 = now_us();
        web_list(rel, list, sizeof list);
        slow_log("list", rel, t0);
        snprintf(cache_rel, sizeof cache_rel, "%s", rel);
        cache_valid = 1;
    }
    for (const char *l = list, *next; *l; l = next) {
        const char *e = strchr(l, '\n');
        next = e ? e + 1 : l + strlen(l);
        const char *t = memchr(l, '\t', (size_t)((e ? e : next) - l));
        if (!t) continue;
        size_t nlen = (size_t)(t - l);
        char ent[260];
        if (nlen >= sizeof ent) nlen = sizeof ent - 1;
        memcpy(ent, l, nlen); ent[nlen] = 0;
        if (wild(patc, ent) && !k--) {
            double v = strtod(t + 1, NULL);
            snprintf(name, n, "%s", ent);
            *is_dir = v < 0;
            *size = v < 0 ? 0 : (uint64_t)v;
            return 0;
        }
    }
    return -1;
#else
    DIR *d = opendir(real);
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)))
        if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..") &&
            wild(patc, de->d_name) && !k--) {
            char p[1100];
            struct stat sb;
            snprintf(p, sizeof p, "%s/%s", real, de->d_name);
            stat(p, &sb);
            snprintf(name, n, "%s", de->d_name);
            *is_dir = S_ISDIR(sb.st_mode);
            *size = (uint64_t)sb.st_size;
            closedir(d);
            return 0;
        }
    closedir(d);
    return -1;
#endif
}

// State the layer keeps for the PC, not the game: save/<name> (DirectInput user maps). The whole file in
// dst (at most n bytes): its length, -1 missing. layer_store replaces it.
int layer_load(const char *name, uint8_t *dst, int n) {
    char p[600];
    snprintf(p, sizeof p, SAVE_DIR "/%s", name);
    int id = gf_open(p);
    if (id < 0) return -1;
    int64_t r = gf_read(id, 0, dst, gf_size(id) < (uint64_t)n ? (uint32_t)gf_size(id) : (uint32_t)n);
    gf_close(id);
    return (int)r;
}
int layer_store(const char *name, const uint8_t *src, int n) {
    char p[600];
    int existed;
    snprintf(p, sizeof p, SAVE_DIR "/%s", name);
    int id = gf_create(p, 2, &existed);                          // CREATE_ALWAYS
    if (id < 0) return -1;
    int r = gf_write(id, 0, src, (uint32_t)n) == n ? 0 : -1;
    gf_close(id);
    return r;
}


// ---- snapshot (host/snap.c): the open files, reopened by their host path; save files keep their bytes ------------------
#include "snap.h"
int files_snap_save(FILE *f) {
    uint32_t sz = sizeof(GFile), n = 0;
    for (int k = 0; k < MAXF; k++) n += files[k].used != 0;
    SNAP_W(f, sz); SNAP_W(f, cwd); SNAP_W(f, last_open); SNAP_W(f, n);
    for (int k = 0; k < MAXF; k++) {
        if (!files[k].used) continue;
        GFile g = files[k];
        g.f = NULL; g.data = NULL;
        SNAP_W(f, k); SNAP_W(f, g);
        uint64_t have = files[k].data ? files[k].size : 0;
        SNAP_W(f, have);
        if (have) fwrite(files[k].data, 1, (size_t)have, f);
    }
    return 1;
}
int files_snap_load(FILE *f, Ctx *c) {
    (void)c;
    uint32_t sz, n;
    if (!SNAP_R(f, sz) || sz != sizeof(GFile) || !SNAP_R(f, cwd) || !SNAP_R(f, last_open) || !SNAP_R(f, n) || n > MAXF) return 0;
    for (uint32_t j = 0; j < n; j++) {
        int k;
        uint64_t have;
        if (!SNAP_R(f, k) || k < 0 || k >= MAXF || !SNAP_R(f, files[k]) || !SNAP_R(f, have)) return 0;
        GFile *g = &files[k];
        g->f = NULL; g->data = NULL;
        if (have || g->save) {
            uint64_t cap = g->cap > have ? g->cap : have;
            g->data = calloc(1, cap ? (size_t)cap : 1);
            if (!g->data || fread(g->data, 1, (size_t)have, f) != (size_t)have) return 0;
        }
#ifndef __EMSCRIPTEN__
        if (!g->save && !g->snap && !(g->f = fopen(g->real, "rb"))) { rn_log("snap: cannot reopen %s", g->real); return 0; }
#endif
    }
    return 1;
}
