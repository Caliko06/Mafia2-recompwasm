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

// Runs `src` in script machine `index`; copies the result (or error) into out. Returns 0 ok, 1 Lua error, 2 no VM yet.
static int lua_exec(Ctx *c, int index, const char *src, char *out, size_t cap) {
    uint32_t m = lua_machine(c, index), L = m ? ld(c, m + 0x50u, 4) : 0, n = (uint32_t)strlen(src);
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

void rn_lua_tick(Ctx *c) {
    uint32_t seq = __atomic_load_n(&lua_seq, __ATOMIC_ACQUIRE);
    if (__builtin_expect(seq == lua_done, 1) || c->halt) return;
    static int in_tick;
    if (in_tick) return;
    in_tick = 1;
    int index = 0;
    const char *s = lua_src;
    if (s[0] == '@' && s[1] >= '0' && s[1] <= '9' && s[2] == ' ') { index = s[1] - '0'; s += 3; }   // "@1 chunk": VM 1
    lua_err = (uint32_t)lua_exec(c, index, s, lua_out, sizeof lua_out);
    if (lua_err) rn_log("lua: %s: %.300s", lua_err == 2 ? "no script VM yet" : "error", lua_out);
    in_tick = 0;
    __atomic_store_n(&lua_done, seq, __ATOMIC_RELEASE);
}

#ifdef __EMSCRIPTEN__
EMSCRIPTEN_KEEPALIVE uint32_t rn_lua_buf(void) { return (uint32_t)(uintptr_t)lua_src; }
EMSCRIPTEN_KEEPALIVE uint32_t rn_lua_out(void) { return (uint32_t)(uintptr_t)lua_out; }
EMSCRIPTEN_KEEPALIVE uint32_t rn_lua_err(void) { return lua_err; }
EMSCRIPTEN_KEEPALIVE uint32_t rn_lua_done(void) { return __atomic_load_n(&lua_done, __ATOMIC_ACQUIRE); }
EMSCRIPTEN_KEEPALIVE uint32_t rn_lua_run(void) { return __atomic_add_fetch(&lua_seq, 1u, __ATOMIC_RELEASE); }
#endif
