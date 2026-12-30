// Live Lua: run a chunk in the engine's own script VM on the main thread (GOG mafia2.exe, capstone-verified addresses).
// - Script manager singleton [0x1ac0c78] (0x11e6c60 creates it: new(0x20), init 0x11e28d0(count)). +4 -> vector header
//   {?, begin, end, cap}; the elements lead to C_ScriptMachine objects (ctor 0x11e1c30, size 0x198, vtable 0x190cc68).
// - The engine's ExecuteString (vtable slot +0x58 = 0x17eeb40) is luaL_loadbuffer(L = [this+0x50], s, len, name, 0)
//   0x5d5bd0 + lua_pcall(L, 0, 0, 0) 0x5d3f80 + lua_tolstring 0x5d3060 + lua_settop 0x5d2820, all cdecl. The same calls
//   are made here, with one result kept, so a chunk can `return` a value to the caller.
// The page writes a chunk to rn_lua_buf() and calls rn_lua_run(); rn_lua_tick() (USER32!PeekMessageA, the top of the main
// loop, so no script is on the stack) executes it and publishes the result string and its sequence number.
#define LUA_MGR_PTR   0x01ac0c78u
#define LUA_MACHINE_VT 0x0190cc68u
#define LUA_LOADBUF   0x005d5bd0u
#define LUA_PCALL     0x005d3f80u
#define LUA_TOLSTRING 0x005d3060u
#define LUA_SETTOP    0x005d2820u
static char lua_src[16384], lua_out[8192];
static uint32_t lua_seq, lua_done, lua_err;

static uint32_t lua_machine(Ctx *c, int index) {
    uint32_t mgr = ld(c, LUA_MGR_PTR, 4);
    if (!ch_ptr_ok(c, mgr, 0x20u)) return 0;
    uint32_t v = ld(c, mgr + 4u, 4);
    if (!ch_ptr_ok(c, v, 0x10u)) return 0;
    uint32_t b = ld(c, v + 4u, 4), e = ld(c, v + 8u, 4);
    for (uint32_t p = b; ch_ptr_ok(c, p, 4u) && p < e && p < b + 0x100u; p += 4u) {
        uint32_t m = ld(c, p, 4);
        if (ch_ptr_ok(c, m, 0x198u) && ld(c, m, 4) == LUA_MACHINE_VT && index-- == 0) return m;
    }
    return 0;
}

// Runs `src` in script machine `m`; copies the result (or error) into out. Returns 0 ok, 1 Lua error, 2 no VM yet.
static int lua_exec(Ctx *c, uint32_t m, const char *src, char *out, size_t cap) {
    uint32_t L = m ? ld(c, m + 0x50u, 4) : 0, n = (uint32_t)strlen(src);
    out[0] = 0;
    if (!ch_ptr_ok(c, L, 0x40u)) return 2;
    uint32_t buf = guest_alloc(n + 16u);
    if (!buf) return 2;
    for (uint32_t i = 0; i < n; i++) st(c, buf + 8u + i, (uint8_t)src[i], 1);
    st(c, buf, 0x74736f68u, 4);                        // "host", the chunk name
    uint32_t saved_ecx = c->r[ECX];
    uint32_t a[5] = {L, buf + 8u, n, buf, 0u};                  // the engine's copy takes a 5th argument ([ebp+0x18]; 0x17eeb53 pushes 0)
    uint32_t rc = call_guest_cdecl(c, LUA_LOADBUF, 5, a);
    if (!c->halt && !rc) {
        uint32_t p[4] = {L, 0u, 1u, 0u};
        rc = call_guest_cdecl(c, LUA_PCALL, 4, p);
    }
    if (!c->halt) {
        uint32_t t[3] = {L, (uint32_t)-1, 0u};
        uint32_t s = call_guest_cdecl(c, LUA_TOLSTRING, 3, t);
        size_t i = 0;
        for (; s && i + 1 < cap && ch_ptr_ok(c, s + (uint32_t)i, 1u); i++)
            if (!(out[i] = (char)ld(c, s + (uint32_t)i, 1))) break;
        out[i < cap ? i : cap - 1] = 0;
        uint32_t q[2] = {L, (uint32_t)-2};
        call_guest_cdecl(c, LUA_SETTOP, 2, q);
    }
    c->r[ECX] = saved_ecx;
    guest_free(buf);
    return rc != 0;
}

// Guest calls from the page, run where the Lua chunks run (main thread, no script on the stack). The page writes up to CALLS
// entries to rn_call_buf(), calls rn_call_run(n) and reads each eax once rn_call_done() reaches the number that returned.
// Either convention works (callee pops or not). An address that is not lifted code stops the game, so pass only checked ones.
#define CALLS 64u
#define CALL_ARGS 8u
typedef struct { uint32_t fn, ecx, n, eax, arg[CALL_ARGS]; } PageCall;
static PageCall page_call[CALLS];
static uint32_t call_n, call_seq, call_done;

static void call_tick(Ctx *c) {
    uint32_t seq = __atomic_load_n(&call_seq, __ATOMIC_ACQUIRE);
    static int in_tick;
    if (__builtin_expect(seq == call_done, 1) || c->halt || in_tick) return;
    in_tick = 1;
    uint32_t saved_ecx = c->r[ECX];
    for (uint32_t i = 0; i < call_n && !c->halt; i++) {
        PageCall *p = &page_call[i];
        c->r[ECX] = p->ecx;
        p->eax = p->n <= CALL_ARGS ? call_guest_thread(c, p->fn, (int)p->n, p->arg) : 0;
    }
    c->r[ECX] = saved_ecx;
    in_tick = 0;
    __atomic_store_n(&call_done, seq, __ATOMIC_RELEASE);
}

void rn_lua_tick(Ctx *c) {
    call_tick(c);
    uint32_t seq = __atomic_load_n(&lua_seq, __ATOMIC_ACQUIRE);
    if (__builtin_expect(seq == lua_done, 1) || c->halt) return;
    static int in_tick;
    if (in_tick) return;
    in_tick = 1;
    int index = 0;
    const char *s = lua_src;
    if (s[0] == '@' && s[1] >= '0' && s[1] <= '9') {                       // "@1 chunk": VM 1; "@12 chunk": VM 12 (the engine makes 13)
        const char *p = s + 1;
        while (*p >= '0' && *p <= '9' && p < s + 3) index = index * 10 + (*p++ - '0');
        if (*p == ' ') s = p + 1; else index = 0;
    }
    lua_err = (uint32_t)lua_exec(c, lua_machine(c, index), s, lua_out, sizeof lua_out);
    if (lua_err) rn_log("lua: %s: %.300s", lua_err == 2 ? "no script VM yet" : "error", lua_out);
    in_tick = 0;
    __atomic_store_n(&lua_done, seq, __ATOMIC_RELEASE);
}

// The chapter's title card ("Chapter 2 / HOME SWEET HOME", 10 s) plays while the chapter's archives load, not after them. The mission's script asks for
// the load (game.sds:ActivateStreamMapLine), waits for its end on a black screen, and only then asks for the card (game.gui:ShowMissionIntroScreen),
// during which nothing is read. The game's own Chapter 5 asks for both in one step (M05MainScript.lua, fmv_0501_load); here the load named in `cards` does
// the same, and the wait is the longer of the two. cards: load line -> the card's three texts, from the decompiled scripts (tools/game_scripts.sh).
// Where: every script file enters a VM through one of three loaders of C_ScriptMachine (vtable 0x190cc68; each is luaL_loadbuffer + lua_pcall of the
// file's body, thiscall, 4 args: name, bytes, length, mode): +0xa4 0x17f4970, +0xb0 0x17f4840, +0xc8 0x17f4aa0. A script's functions exist only after its
// loader ran, so stand-ins put in before the loader calls the engine are always there first. No state is kept here: the VM itself says whether it has
// them, so a VM the engine makes again gets them again. RN_CARD=0 (?card=0) leaves the slots alone.
static const char card_src[] =
"local g,s=game and game.gui,game and game.sds if not g or not s then return 'not yet' end "
"local function methods(t,n,seen) if type(t)~='table' or seen[t] then return end seen[t]=true local c=rawget(t,'__cindex') "
" if type(c)=='table' and type(rawget(c,n))=='function' then return c end local p=rawget(t,'__parent') if type(p)=='table' then "
" local r=methods(p,n,seen) if r then return r end for _,x in pairs(p) do r=methods(x,n,seen) if r then return r end end end end "
"local cs,cg=methods(getmetatable(s),'ActivateStreamMapLine',{}),methods(getmetatable(g),'ShowMissionIntroScreen',{}) if not cs or not cg then return 'no methods' end "
"local load,show,cards=rawget(cs,'ActivateStreamMapLine'),rawget(cg,'ShowMissionIntroScreen'),{['02_intro_data_load']={'0056000201','0056000202','0056000203'}} "
"rnCard={shown={},early=0,saved=0} "
"rawset(cs,'ActivateStreamMapLine',function(self,line,...) local r=load(self,line,...) local k=cards[line] if not k then return r end "
" local ok,both=pcall(function() return AND(r,show(game.gui,k[1],k[2],k[3])) end) if not ok then rnCard.err=tostring(both) return r end "
" rnCard.shown[k[1]]=true rnCard.early=rnCard.early+1 return both end) "
"rawset(cg,'ShowMissionIntroScreen',function(self,a,...) if rnCard.shown[a] then rnCard.shown[a]=nil rnCard.saved=rnCard.saved+1 "
" return game.delayed:CreateDelayedSynchroObject(1) end return show(self,a,...) end) return 'ok'";
static const struct { uint32_t slot, fn; } card_at[3] = {{0x0190cd0cu, 0x017f4970u}, {0x0190cd18u, 0x017f4840u}, {0x0190cd30u, 0x017f4aa0u}};

static int card_on;             // a snapshot carries the hooked slots, not this

static uint32_t card_load(Ctx *c, int k) {
    uint32_t m = c->r[ECX], a[4] = {ARG(0), ARG(1), ARG(2), ARG(3)};
    char out[96], name[96];
    if (card_on && ch_ptr_ok(c, m, 0x198u) && ld(c, m, 4) == LUA_MACHINE_VT && !lua_exec(c, m, "return rnCard and 'in' or ''", out, sizeof out) && !out[0]) {
        size_t i = 0;
        for (; i + 1 < sizeof name && ch_ptr_ok(c, a[0] + (uint32_t)i, 1u) && (name[i] = (char)ld(c, a[0] + (uint32_t)i, 1)); i++) {}
        name[i] = 0;
        int rc = lua_exec(c, m, card_src, out, sizeof out);
        if (rc || strcmp(out, "not yet")) rn_log("card: VM %08x, %s%s, before script %s (loader %08x)", m, rc ? "error " : "", out, name, card_at[k].fn);
    }
    c->r[ECX] = m;
    return c->halt ? 0 : call_guest(c, card_at[k].fn, 4, a);
}
static uint32_t card_load0_(Ctx *c) { return card_load(c, 0); }
static uint32_t card_load1_(Ctx *c) { return card_load(c, 1); }
static uint32_t card_load2_(Ctx *c) { return card_load(c, 2); }

void rn_card_install(Ctx *c) {
    static const char *const name[3] = {"card_load0", "card_load1", "card_load2"};
    const char *v = getenv("RN_CARD");
    uint32_t at[3];
    for (int k = 0; k < 3; k++) at[k] = host_addr_of("rn", name[k]);       // registered in every run: a snapshot checks the order of the host names
    if (v && v[0] == '0') return;
    card_on = 1;
    for (int k = 0; k < 3; k++)
        if (!ch_ptr_ok(c, card_at[k].slot, 4) || ld(c, card_at[k].slot, 4) != card_at[k].fn) { rn_log("card: slot %08x is not the GOG exe's", card_at[k].slot); return; }
    for (int k = 0; k < 3; k++) st(c, card_at[k].slot, at[k], 4);
    rn_log("card: script loaders of C_ScriptMachine hooked (+0xa4, +0xb0, +0xc8)");
}

#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE uint32_t rn_lua_buf(void) { return (uint32_t)(uintptr_t)lua_src; }
EMSCRIPTEN_KEEPALIVE uint32_t rn_lua_out(void) { return (uint32_t)(uintptr_t)lua_out; }
EMSCRIPTEN_KEEPALIVE uint32_t rn_lua_err(void) { return lua_err; }
EMSCRIPTEN_KEEPALIVE uint32_t rn_lua_done(void) { return __atomic_load_n(&lua_done, __ATOMIC_ACQUIRE); }
EMSCRIPTEN_KEEPALIVE uint32_t rn_lua_run(void) { return __atomic_add_fetch(&lua_seq, 1u, __ATOMIC_RELEASE); }
EMSCRIPTEN_KEEPALIVE uint32_t rn_call_buf(void) { return (uint32_t)(uintptr_t)page_call; }
EMSCRIPTEN_KEEPALIVE uint32_t rn_call_done(void) { return __atomic_load_n(&call_done, __ATOMIC_ACQUIRE); }
EMSCRIPTEN_KEEPALIVE uint32_t rn_call_run(uint32_t n) { call_n = n < CALLS ? n : CALLS; return __atomic_add_fetch(&call_seq, 1u, __ATOMIC_RELEASE); }
#endif
