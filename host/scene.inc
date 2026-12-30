// host/scene.inc: the page's "Skip" button (web/skip.js). Included by host/mafia.c.
#define SC_SCENE      0x01cc8c84u
#define SC_SKIPMGR    0x01cc34bcu
#define SC_SKIP_ANS   0x00b5eb40u   // answer of the "skip scene?" dialog (1 = skip) thiscall ret 4
#define SC_CS_MGR_PTR 0x01abe67cu   // cutscene manager pointer (getter 0x10e87a0)
#define SC_CS_END     0x01135260u   // CutsceneMgr::EndCutscene(id) (vtable +0x1c) thiscall ret 4
static uint32_t sc_nil(Ctx *c, uint32_t n) { return !ch_ptr_ok(c, n, 0x18u) || ld(c, n + 0x15u, 1); }
static uint32_t sc_next(Ctx *c, uint32_t n) {                // in-order successor, as 0xa59840 walks it
    uint32_t r = ld(c, n + 8u, 4);
    if (!sc_nil(c, r)) { for (uint32_t l; !sc_nil(c, l = ld(c, r, 4));) r = l; return r; }
    uint32_t p = ld(c, n + 4u, 4);
    while (!sc_nil(c, p) && n == ld(c, p + 8u, 4)) { n = p; p = ld(c, p + 4u, 4); }
    return p;
}
static int sc_cs_excluded(Ctx *c, uint32_t m, uint32_t cs) {
    uint32_t b = ld(c, m + 0x18u, 4), e = ld(c, m + 0x1cu, 4);
    if (e < b || e - b > 0x400u || !ch_ptr_ok(c, b, e - b)) return 0;
    for (uint32_t p = b; p < e; p += 4u) if (ld(c, p, 4) == cs) return 1;
    return 0;
}
// The engine's own skip set (what the "Skip cutscene" dialog 0x4d3f60 collects through CutsceneMgr vtable+0x30 = 0x113fdd0):
// playing ([cs+0x10] & 1, 0x1157040) and skippable ([cs+0x10] & 0x80, or id [cs+4] == 0x7531). The rest of the map is only loaded
// (18 of them in Chapter 2, live): counting them said "a scene plays" during gameplay, and a skip ended every one of them.
static uint32_t sc_cs_skippable(Ctx *c, uint32_t cs) {
    uint32_t f = ld(c, cs + 0x10u, 4);
    return (f & 1u) && ((f & 0x80u) || ld(c, cs + 4u, 4) == 0x7531u);
}
static uint32_t sc_cs_active(Ctx *c) {
    uint32_t m = ld(c, SC_CS_MGR_PTR, 4);
    if (!ch_ptr_ok(c, m, 0x20u) || !ld(c, m + 0x10u, 4)) return 0;
    uint32_t head = ld(c, m + 0x0cu, 4);
    if (!ch_ptr_ok(c, head, 0x18u)) return 0;
    uint32_t n = ld(c, head, 4);
    for (int guard = 0; n != head && !sc_nil(c, n) && guard < 64; guard++, n = sc_next(c, n)) {
        uint32_t cs = ld(c, n + 0x10u, 4);
        if (ch_ptr_ok(c, cs, 0x14u) && sc_cs_skippable(c, cs) && !sc_cs_excluded(c, m, cs)) return 1;
    }
    return 0;
}
static int scene_end(Ctx *c, int cutscene) {
    if (cutscene) {                                       // cutscene manager skip (do NOT call 0x4d3f60: it frees `ebp`)
        uint32_t m = ld(c, SC_CS_MGR_PTR, 4), ids[32], nids = 0;
        if (!ch_ptr_ok(c, m, 0x20u)) return 0;
        uint32_t head = ld(c, m + 0x0cu, 4);
        if (!ch_ptr_ok(c, head, 0x18u)) return 0;
        for (uint32_t n = ld(c, head, 4), guard = 0; n != head && !sc_nil(c, n) && guard < 64 && nids < 32; guard++, n = sc_next(c, n)) {
            uint32_t cs = ld(c, n + 0x10u, 4);
            if (!ch_ptr_ok(c, cs, 0x14u) || !sc_cs_skippable(c, cs) || sc_cs_excluded(c, m, cs)) continue;
            uint32_t vt = ld(c, cs, 4), get_id = ch_ptr_ok(c, vt, 4u) ? ld(c, vt, 4) : 0;
            if (!get_id) continue;
            c->r[ECX] = cs; ids[nids] = call_guest(c, get_id, 0, NULL);   // the return value: EAX itself is restored
            if (c->halt) return 0;
            nids++;
        }
        if (!nids) return 0;
        for (uint32_t i = 0; i < nids && !c->halt; i++) { c->r[ECX] = m; call_guest(c, SC_CS_END, 1, &ids[i]); }
        return !c->halt;
    }
    uint32_t yes = 1;
    if (!ld(c, SC_SCENE, 1)) return 0;
    c->r[ECX] = SC_SKIPMGR; call_guest(c, SC_SKIP_ANS, 1, &yes); 
    return !c->halt;
}
// rn_scene: what plays now and can be skipped, as the engine itself counts it: 1 a script scene, 2 a cutscene, 4 a film.
// rn_scene_skip: end it, the way the game's own "skip?" dialog does after a yes. The game's thread does both, eight frames apart.
int bink_story_playing(int skip);
int bink_menu_open(void);
static uint32_t scene_now, scene_ask;
#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE uint32_t rn_scene(void) { return bink_menu_open() ? 0u : __atomic_load_n(&scene_now, __ATOMIC_RELAXED) | (bink_story_playing(0) ? 4u : 0u); }
EMSCRIPTEN_KEEPALIVE void rn_scene_skip(void) { if (bink_menu_open()) return; bink_story_playing(1); if (__atomic_load_n(&scene_now, __ATOMIC_RELAXED)) __atomic_store_n(&scene_ask, 1u, __ATOMIC_RELEASE); }
#endif
void rn_scene_tick(Ctx *c) {
    static uint32_t n;
    if (c->halt || (++n & 7u)) return;
    uint32_t scene = (ld(c, SC_SCENE, 1) ? 1u : 0u) | (sc_cs_active(c) ? 2u : 0u);
    __atomic_store_n(&scene_now, scene, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&scene_ask, 0u, __ATOMIC_ACQ_REL) || !scene) return;
    uint32_t ecx = c->r[ECX], eax = c->r[EAX], edx = c->r[EDX];
    for (uint32_t k = 1; k <= 2; k++) if (scene & k) rn_log("scene: skipped by the player (%s) %d", k == 2 ? "cutscene" : "script", scene_end(c, k == 2));
    c->r[ECX] = ecx; c->r[EAX] = eax; c->r[EDX] = edx;
}
