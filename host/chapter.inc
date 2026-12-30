// RN_CHAPTER: opt-in engine-native chapter / benchmark start (GOG mafia2.exe; census/ENGINE_CONTROL.md has the evidence).
// Unset = no write, no hook: the original game. Set, the FIRST main-story New Game (saveId 1, op 0) the player starts
// launches the requested chapter/part or benchmark through the engine's own request runner and GameCtl::Command(0, ...).
// Values: `N` or `N.P` (chapter N 1..15 = missionNumber N, part P, default 1), a chapter name from ch_table (`summer`,
// `finale`, `prison.3` ...), `bench` (Extras > Benchmark: saveId 98 -> mission 95 part 1), or `continue` (Main Menu >
// Continue Story: NewGameRequest op=1 saveId=1 -> C_Game::Continue 0x473c80 -> SaveMgr::GetLatestSave 0x11c3690).
//
// Zero-click & in-game jump (GOG mafia2.exe, capstone-verified):
// - Main-thread tick: USER32!PeekMessageA (IAT 0x18e23b4, called at 0xac6fe9 on MafiaMainThread) calls rn_chapter_tick(c)
//   (fast-path no-op when neither RN_CHAPTER auto-start nor an in-game jump is pending).
// - Main menu detection: C_GuiMgr [0x1cbac28] (0x862250), GameCtl [gui+0xcc] (0x8fd512, vtable 0x18f6c08), C_Game [0x1ab2838]
//   (+0x8c: 0=menu/idle 0x473d10, 1=mission 0x4ecf80), C_GameGui 0x1ab64f0 (+0x177c RequestRunner, [runner+0x20] active req),
//   active screen [gui+0x48] id == [0x1ab6390..0x1ab6394] ("MainMenu", 0x48c9c0), after Logos.bik closes / MenuBackground opens.
// - In-game jump (rn_chapter_jump): if C_Game+0x8c == 1 (mission loop 0x4ecf80 does not dispatch event 0x16 / 0x450a80),
//   first posts ExitToMenuRequest (0x44d2c0, size 0x14, vtable 0x18f5004, execute 0x83f720 -> [0x1abfe14]->+0x34(1) & unpause),
//   then once C_Game+0x8c == 0 and RequestRunner is idle, posts the requested ChapterSelectRequest / NewGameRequest.
//
// Mechanism — ALL modes hook GameCtl slot +0xa4 (0x18f6cac, PostRequest -> 0x453ef0 -> jmp 0x476830 -> C_Game::PostRequest
// 0x44d810, thiscall(req), ret 4) via rn!chapter_post BEFORE the request enters RequestRunner (0x8ffd00):
// - Chapter 1 part 1 (`1` / `1.1` / `sicily`): leaves NewGameRequest (vtable 0x195bd8c, saveId 1) untouched; m01main.sds
//   (c0.2.1) calls game.game:LodingFinishedNotify() natively, exiting NewGameRequest State 3 cleanly.
// - Chapters 2..15 (all parts) and Chapter 1 parts 5/6/7: replaces NewGameRequest with the engine's own ChapterSelectRequest
//   (vtable 0x195ba24, 0x14 bytes, constructed identically to game.mission.load at 0x8e6879..0x8e68c5: C_String "FirstCity"
//   at +4, mission at +8, part at +0xc, gameLine 1 at +0x10) and destroys the original NewGameRequest (0x872950(1)).
//   Why ChapterSelectRequest instead of rewriting mission/part inside NewGameRequest (+0x128 / 0x49e1d0):
//   Out of all 15 main-story chapters, ONLY m01main.sds part 1 (plus nvidia_bench.sds and fr_game_director.sds) calls
//   game.game:LodingFinishedNotify() (event 0x21 -> 0x44d460 -> 0x8ffdf0). Without that call, NewGameRequest stays parked
//   in State 3 with LoadingMgr+0x20 (Layer 3) = 1 ([0x1ac2778]+0x33c = 1, skipping all 3D scene rendering) and RequestRunner
//   still registered as a Fader observer (vtable 0x195bd84 +4 -> 0x8ffca0). When a chapter script that does not call
//   FaderFadeOut first (m07_main M07Part2, m07joe Beginning, m08_anims_flat SceneInit) finishes its FaderFadeIn(1000),
//   Fader::Update notifies 0x8ffca0(3) -> RequestRunner::Advance -> NewGameRequest::Step(3) (0x8dd5b7), which calls
//   C_Game::FaderFadeOut([esi+0xc]) back to black (alpha=255, active=1); Step(5) (0x8dd5e7) then closes the loading screen
//   leaving Fader permanently at 255, and 12.0s later LoadingMgr::Tick (0x8ddc60 -> 0x882480) raises Layer 4
//   (LoadingScreenText1..8.dds + spinning "Loading...") forever. (Ch2 & Ch15 only survived by accident because their scripts
//   called FaderFadeOut(1) before FaderFadeIn, tripping Step(3)->Step(5) early.)
//   ChapterSelectRequest (0x882330) instead runs State 0 (FaderFadeOut 0.5s -> 2, inc Layer 2) -> State 2 (0x872850
//   GameCtl::Command(0, m, p, "FirstCity", 1) -> returns 5 directly, dec Layer 2 via 0x8d60e0, NEVER enters State 3 or
//   injects FaderFadeOut) -> State 5 (0x8823b0 unlocks input -> 0, done).
// - Benchmark (`bench`): rewrites [req+0x1c] from saveId 1 to 98 and calls SetDifficulty(0) BEFORE PostRequest enqueues the
//   request so State 2 (0x8dd430) and State 5 (0x8d60e0) both see 0x8b1540 info[+9]==0 (balanced Layer 2), and 0x49e1d0
//   natively maps 98 -> (95, 1) (nvidia_bench.sds calls LodingFinishedNotify() natively).
// Command -> C_Game::SetMission 0x450b30 stores mission/part as the datastore numbers "missionNumber"/"missionPart";
// GameDirector.lua (sds_en/missionscript/game_director.sds) starts gameParts["gamePart" .. missionNumber].
//
// ch_table: two sources, both read from the GOG data by tools/census/chapter_jump.py --data. (1) GameDirector.lua
// gameParts: gamePartN (N 1..15) adds quest mNNMain (m01Main .. m15Main), whose richPresence in ListOfQuests.lua is
// {DISTRICT_LIST_CHNN_<name>, N}. (2) gui-main.sds mission table: mission number N titled "NN <chapter>", with the part
// numbers below (a chapter's parts are not 1..k: chapter 1 has 1, 5, 6, 7). Every chapter runs in game "FirstCity"
// (edit/games has FirstCity.bin and Menu_Carcyclopedia.bin only); 1945 / prison / 1951 are chapters of it, not worlds.
#ifndef CH_PARSE_ONLY
#define CH_POST_SLOT     0x018f6cacu    // GameCtl vtable + 0xa4 (PostRequest)
#define CH_POST_ORIG     0x00453ef0u    // thunk jmp 0x476830 -> C_Game::PostRequest 0x44d810 (thiscall(req), ret 4)
#define CH_VTABLE        0x018f6c08u    // GameCtl vtable (slot 0: 0x4761c0)
#define CH_NEWGAME       0x0195bd8cu    // NewGameRequest vtable (ctor 0x872880, dtor 0x872950)
#define CH_NEWGAME_DTOR  0x00872950u    // NewGameRequest::~NewGameRequest(int deleting), thiscall, ret 4
#define CH_CHAPTER_REQ   0x0195ba24u    // ChapterSelectRequest vtable (game.mission.load 0x8e689d, size 0x14)
#define CH_OP_NEW        0x00401830u    // guest operator new(size_t), cdecl
#define CH_CSTR_CTOR     0x0183af50u    // C_String::C_String(), thiscall, 0 args
#define CH_CSTR_ASSIGN   0x0183b000u    // C_String::operator=(const char *), thiscall, ret 4
#define CH_GAME_NAME_PTR 0x01aa610cu    // static const char * -> 0x18f9628 ("FirstCity")
// The Benchmark button's game.start carries `difficulty 0`: its execute 0x8e76b0 reads it (0x8e76c5..0x8e76ef) and
// calls GameCtl +0x18 (0x8e7700) = 0x4761e0 SetDifficulty(index), stdcall, ret 4 (ignores `this`: [0x1ac0c58] table,
// tail 0x11c3810). The New Game button sends none, so `bench` sets it here, before PostRequest, as the button does.
#define CH_SETDIFF       0x004761e0u
#define CH_NEWGAME_CTOR  0x00872880u    // NewGameRequest::NewGameRequest(op, saveId), thiscall, ret 8, size 0x20
#define CH_EXITMENU_CTOR 0x0044d2c0u    // ExitToMenuRequest::ExitToMenuRequest(), thiscall, 0 args, size 0x14, vt 0x18f5004
#define CH_GUIMGR_PTR    0x01cbac28u    // C_GuiMgr* (0x862250); +0x48 active screen, +0xcc GameCtl*
#define CH_GAMEGUI_ADDR  0x01ab64f0u    // C_GameGui singleton (0x44d320); +0x177c RequestRunner* (+0x20 active req)
#define CH_CGAME_PTR     0x01ab2838u    // C_Game* (0x48c240); +0x8c state (0=menu, 1=in-game), +0xd4 debug-load mission (-1 = saves allowed)
#define CH_DEBUG_LOAD_OFF 0xd4u         // C_Game::SetMission 0x450bbb sets [cg+0xd4]=mission when part>1; 0x5079a8/0x507b46 block Save/Load + pop modal 59300063
#define CH_MAINMENU_ID   0x01ab6390u    // 64-bit hashed ID "MainMenu" (0xee6ea0, checked at 0x48ca19)
#define CH_SAVEMGR_PTR   0x01ac0c50u    // SaveMgr* (0x473cbf)
#define CH_SAVEMGR_LATEST 0x011c3690u   // SaveMgr::GetLatestSave(uint32_t saveLine), thiscall, ret 4
// MainMenu settings pass (GOG mafia2.exe), once per boot. Always logs the live APEX level. RN_APEX_DEFAULT=2 (web/boot.js
// sets it only when the save store has no profile.dat, i.e. a new profile) applies APEX PhysX High, 1 Medium:
// - VideoSettings singleton 0x1cc7fd0 (0xb328c0): +0x10 AF, +0x14 AO, +0x18 ShadowQ, +0x1c GeomDetail, +0x44 renOpts*.
//   Setters (thiscall, ret 4): 0xb50050 AF, 0xb500a0 AO, 0xb500d0 ShadowQ, 0xb50100 GeomDetail.
// - C_GameApexModule singleton 0x1ab4474 (0x408590): +0x10 ApexMgr* (0x1abcae8, +0x34 NxApexScene*, +0xd0 clothOn,
//   +0x1d4 mgrLvl, +0x1d8 mgrOn), +0x18 level (0=Off, 1=Med, 2=High).
// - Applied once MainMenu is active (after fresh profile.dat / gameparams.bin init, which otherwise resets ApexPhysx=0)
//   and NxApexScene ([amgr+0x34]->vt[+0x34]) is live: sets C_GameParams["ApexPhysx"] = 2 via 0x11bbce0 then calls
//   0x409da0 ApplyApexPhysx so cloth (0x54a2f0(1)) and ApexMgr->SetLevel(2) (0x5383d0) take effect immediately.
#define CH_VIDSET_ADDR   0x01cc7fd0u
#define CH_VIDSET_AF     0x00b50050u
#define CH_VIDSET_AO     0x00b500a0u
#define CH_VIDSET_SHADOW 0x00b500d0u
#define CH_VIDSET_GEOM   0x00b50100u
#define CH_GAMEPARAMS_P  0x01ac0c40u
#define CH_APEX_PARAM_S  0x01a8d3e4u
#define CH_PARAM_SET_INT 0x011bbce0u
#define CH_APEXMOD_ADDR  0x01ab4474u
#define CH_APEX_APPLY    0x00409da0u
// Native MainMenu -> Load Chapter (btnLoadMission -> LoadMission -> MissionParts -> game.mission.load):
// - btnLoadMission (gui-main.sds, textid 59010001 = "Load Chapter") uses menu.visibility 145 -> GameCtl+0x28
//   (0x4762f0 case 11 @ 0x476344), which reads byte [GameCtl + 4] (init 0 at 0x47616a, toggle 0x48e510).
// - MissionParts uses menu.mission.fillpartlist (0x909f40), which calls GameCtl+0x100 (0x476190, byte [GameCtl + 5])
//   at 0x90a059 to include all parts regardless of [part + 0x20].
// - LoadMission calls menu.mission.filllist (vtable 0x195e5dc +4 @ 0x195e5e0), which is compiled out to
//   `mov al, 1; ret 4` (0x8eaf20) in retail GOG mafia2.exe, while /config/gui/Missions.xml (0x8c8290 -> 0x1cbbc28),
//   menu.mission.setpartlist (0x8ec520), menu.mission.fillpartlist (0x909f40) and game.mission.load (0x8e67b0)
//   remain intact. Hooking 0x195e5e0 populates listboxMissions from GetMissionsXml() using the engine's own builders.
#define CH_FILLLIST_SLOT 0x0195e5e0u    // menu.mission.filllist instance vtable 0x195e5dc slot +4
#define CH_FILLLIST_ORIG 0x008eaf20u    // retail stub: mov al, 1; ret 4
#define CH_MENUVIS_SLOT  0x0195e6c8u    // menu.visibility instance vtable 0x195e6c4 slot +4
#define CH_MENUVIS_ORIG  0x009015e0u    // menu.visibility execute(event_msg), thiscall, ret 4
#define CH_GET_TARGET_WREF 0x00894e40u  // ResolveTargetWidgetRef(C_GuiWidgetRef* out, event_msg*), stdcall, ret 8
#define CH_WREF_SETTEXT   0x00863a70u   // C_GuiWidgetRef::SetText(const char*), thiscall, ret 4 (sets m_Text @ +0x100)
#define CH_WREF_SETTEXTID 0x00863b10u   // C_GuiWidgetRef::SetTextId(uint32_t textId), thiscall, ret 4 (sets m_TextId @ +0x104)
#define CH_TEXTID_LOADCH 59010008u      // 00_59_01_0008 ("Load Chapter" in text_default.sds; NadpisLoadChapter header textid)
#define CH_GET_MISSIONS  0x008c8290u    // GetMissionsXml() -> 0x1cbbc28 (/config/gui/Missions.xml)
#define CH_SP_COPY       0x004096b0u    // smart_ptr copy ctor, thiscall(const sp*), ret 4
#define CH_SP_FROM_PTR   0x004096d0u    // smart_ptr(T*), thiscall(T*), ret 4
#define CH_SP_DTOR       0x00408e00u    // ~smart_ptr(), thiscall, ret 0
#define CH_LB_CLEAR_EV   0x00904620u    // listbox widget clear children/events, thiscall, ret 0
#define CH_LB_CLEAR_GUI  0x00863250u    // listbox gui container clear(1), thiscall(int), ret 4
#define CH_LB_ADD_TEXT   0x00863330u    // listbox AddItem(const char*), thiscall, ret 4 -> idx
#define CH_LB_GET_ITEM   0x008629a0u    // listbox GetItem(int idx), thiscall, ret 4 -> gui_item*
#define CH_WREF_CTOR     0x00845fd0u    // C_GuiWidgetRef(gui_item*), thiscall, ret 4
#define CH_WREF_DTOR     0x00846030u    // ~C_GuiWidgetRef(), thiscall, ret 0
#define CH_WREF_ALIGN    0x00863d10u    // C_GuiWidgetRef::SetAlign(1, 2), thiscall, ret 8
#define CH_WREF_GETID    0x014fac10u    // C_GuiWidgetRef::GetId(), thiscall, ret 0 -> const C_HashId*
#define CH_NODE_CTOR     0x00908280u    // listbox item node ctor(id, parent_ctx, 0), thiscall, ret 0xc (size 0x88)
#define CH_EV_CTOR       0x008b4d10u    // C_GuiEvent(id_ptr, sp_by_val), thiscall, ret 8 (size 0x48)
#define CH_EV_DTOR       0x008b4d90u    // ~C_GuiEvent(), thiscall, ret 0
#define CH_EV_SET_INT    0x00865340u    // C_GuiEvent::SetInt(int), thiscall, ret 4
#define CH_EV_SET_ID     0x008655f0u    // C_GuiEvent::SetId(const C_HashId*), thiscall, ret 4
#define CH_PROP_INT      0x00877db0u    // C_GuiProp(key_id*, int val), thiscall, ret 8 (size 0x30)
#define CH_PROP_ID       0x00878050u    // C_GuiProp(key_id*, val_id*), thiscall, ret 8 (size 0x30)
#define CH_PROP_ADD      0x008ad010u    // C_GuiEvent+0x30::AddProp(prop*), thiscall, ret 4
#define CH_PROP_CLEAR    0x00864e30u    // C_GuiProp::Clear(), thiscall, ret 0
#define CH_CSTR_DTOR     0x0182d330u    // ~C_String(), thiscall, ret 0
#define CH_HASH_INIT     0x0181d0d0u    // C_HashId(const char*), thiscall, ret 4
#define CH_NODE_ADD_EV   0x009045a0u    // node::AddEvent(C_GuiEvent*), thiscall, ret 4
#define CH_LB_ADD_NODE   0x008acf80u    // listbox::AddChild(sp_by_val), thiscall, ret 4
#define CH_MAP_FIND      0x0088cf80u    // param map find(key_id*), thiscall, ret 4
#define CH_VAL_VALID     0x00846c90u    // param val IsValid(), thiscall, ret 0
#define CH_VAL_GET_UINT  0x00865080u    // param val GetUint(uint32_t*), thiscall, ret 4
#define CH_ID_SAVEID     0x01cbcf20u    // "saveId"
#define CH_ID_USE        0x01cbab68u    // "use"
#define CH_ID_HOVER      0x01cbaad8u    // "cursor-over"
#define CH_ID_ACTION     0x01cba758u    // "action"
#define CH_ID_WIDGET     0x01cba700u    // "widget"
#define CH_ID_SETPART    0x01cbbf40u    // "menu.mission.setpartlist"
#define CH_ID_SELECTITEM 0x01cbb280u    // "container.selectItem"
#define CH_STR_GAMELINE  0x0195cc94u    // "gameLine"
extern void input_inject_key(uint8_t dik, int d);
static int ch_mission, ch_part, ch_save, ch_used, ch_auto_armed, ch_enter_tick, ch_enter_down, ch_native_unlock;
enum { CH_MENU_REPORT = 1, CH_MENU_APEX = 2, CH_MENU_VIDEO = 4, CH_MENU_VIDEO_SET = 8 };
// RN_VIDEO_DEFAULT="AF,AO,Shadow,Geom" (web/boot.js: the light preset on a new profile): the game's own Options values a
// fresh profile starts with, through the same VideoSettings setters the Options menu uses; the player can raise them there.
static uint32_t ch_vid_def[4];
static uint32_t ch_apex_def = 2;        // RN_APEX_DEFAULT: 1 = the game's Medium, 2 = High
static int ch_menu_pending = CH_MENU_REPORT;
int rn_language_changed(void);          // host/language.inc
static char ch_jump_str[64];
static int ch_jump_m, ch_jump_p, ch_jump_s;
static uint32_t ch_jump_seq, ch_jump_done, ch_jump_exiting;
#endif

static const struct { const char *name, *alias; unsigned short parts[15]; } ch_table[16] = {
    [1] = {"the_old_country", "sicily", {1, 5, 6, 7}},
    [2] = {"home_sweet_home", "winter", {1, 11, 2, 3, 4, 5, 6, 7, 8, 9}},
    [3] = {"enemy_of_the_state", 0, {1, 2, 3, 5, 6}},
    [4] = {"murphys_law", 0, {1, 2, 3, 5}},
    [5] = {"the_buzzsaw", 0, {1, 2, 3, 10, 6, 7, 8}},
    [6] = {"time_well_spent", "prison", {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14}},
    [7] = {"in_loving_memory", "summer", {1, 2, 3, 4, 5, 6}},
    [8] = {"wild_ones", 0, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}},
    [9] = {"balls_and_beans", 0, {1, 2, 3, 4, 5, 6, 7, 8, 9}},
    [10] = {"room_service", 0, {1, 2, 3, 101, 4, 5, 6, 7, 8, 100, 200, 300}},
    [11] = {"a_friend_of_ours", 0, {1, 2, 22, 3, 4, 5}},
    [12] = {"sea_gift", 0, {1, 2, 3, 4, 5}},
    [13] = {"exit_the_dragon", 0, {1, 2, 3, 4, 5, 6}},
    [14] = {"stairway_to_heaven", 0, {1, 99, 4, 6, 7, 8, 10, 11, 12, 13, 14}},
    [15] = {"per_aspera_ad_astra", "finale", {1, 2, 5, 4, 3}},
};

// RN_CHAPTER value -> *save 98 (bench), -1 (continue), or *mission 1..15 and *part. 0 = invalid.
static int ch_parse(const char *v, int *mission, int *part, int *save) {
    const char *dot = strchr(v, '.');
    char head[32], *end;
    size_t len = dot ? (size_t)(dot - v) : strlen(v);
    long n = 0, p = 1;
    *mission = *part = *save = 0;
    if (!strcmp(v, "bench")) return *save = 98, 1;
    if (!strcmp(v, "continue")) return *save = -1, 1;
    // Free ride: GameDirector.lua gamePart0 (quest freerideMain, $500, sds/missionscript/freeraid_main.sds) is in the
    // retail data with no menu entry. FreerideScript.lua reads missionPart: 1 summer day, 2 rain, 3 night (stream map
    // free_summer_load), 4 winter day, 5 snow, 6 snowy night (free_winter_load).
    if (!strncmp(v, "free", 4) && (!v[4] || (v[4] == '.' && v[5] >= '1' && v[5] <= '6' && !v[6])))
        return *part = v[4] ? v[5] - '0' : 1, 1;
    if (!len || len >= sizeof head) return 0;
    memcpy(head, v, len), head[len] = 0;
    n = strtol(head, &end, 10);
    if (*end)
        for (int i = 1, hit = n = 0; i <= 15 && !hit; i++)
            if ((hit = !strcmp(head, ch_table[i].name) || (ch_table[i].alias && !strcmp(head, ch_table[i].alias)))) n = i;
    if (n < 1 || n > 15 || (dot && ((p = strtol(dot + 1, &end, 10)), end == dot + 1 || *end))) return 0;
    for (int i = 0; i < 15 && ch_table[n].parts[i]; i++)
        if (ch_table[n].parts[i] == p) return *mission = (int)n, *part = (int)p, 1;
    return 0;
}
#ifndef CH_PARSE_ONLY

static int ch_ptr_ok(Ctx *c, uint32_t p, uint32_t sz) {
    return p >= 0x10000u && c->memsz >= sz && p <= c->memsz - sz;
}

static uint32_t ch_make_chapter_req(Ctx *c, int mission, int part) {
    uint32_t saved_ecx = c->r[ECX];
    uint32_t sz = 0x14u;
    uint32_t creq = call_guest_cdecl(c, CH_OP_NEW, 1, &sz);
    if (!c->halt && ch_ptr_ok(c, creq, 0x14u)) {
        uint32_t game_name = ld(c, CH_GAME_NAME_PTR, 4);
        st(c, creq, CH_CHAPTER_REQ, 4);
        c->r[ECX] = creq + 4u;
        call_guest(c, CH_CSTR_CTOR, 0, NULL);
        c->r[ECX] = creq + 4u;
        call_guest(c, CH_CSTR_ASSIGN, 1, &game_name);
        st(c, creq + 0x08u, (uint32_t)mission, 4);
        st(c, creq + 0x0cu, (uint32_t)part, 4);
        st(c, creq + 0x10u, 1u, 4);
    } else {
        creq = 0;
    }
    c->r[ECX] = saved_ecx;
    return creq;
}

static uint32_t ch_make_newgame_req(Ctx *c, uint32_t op, uint32_t save_id) {
    uint32_t saved_ecx = c->r[ECX];
    uint32_t sz = 0x20u;
    uint32_t req = call_guest_cdecl(c, CH_OP_NEW, 1, &sz);
    if (!c->halt && ch_ptr_ok(c, req, 0x20u)) {
        uint32_t args[2] = {op, save_id};
        c->r[ECX] = req;
        call_guest(c, CH_NEWGAME_CTOR, 2, args);
    } else {
        req = 0;
    }
    c->r[ECX] = saved_ecx;
    return req;
}

// Construct and post the engine-native request for (mission, part, save) through GameCtl::PostRequest (0x453ef0).
// Returns 1 if posted, 0 if save missing (continue) or allocation failed.
static int ch_post_target(Ctx *c, uint32_t gctl, int mission, int part, int save, const char *src) {
    uint32_t saved_ecx = c->r[ECX];
    uint32_t req = 0;
    if (save == 98) {
        uint32_t d0 = 0;
        call_guest(c, CH_SETDIFF, 1, &d0);
        req = ch_make_newgame_req(c, 0u, 98u);
        if (!req) { c->r[ECX] = saved_ecx; return 0; }
        rn_log("chapter: PostRequest (%s) bench -> NewGameRequest %08x (saveId 98, difficulty 0)", src, req);
    } else if (save == -1) {
        uint32_t sm = ld(c, CH_SAVEMGR_PTR, 4);
        if (!ch_ptr_ok(c, sm, 0x20u)) { c->r[ECX] = saved_ecx; return 0; }
        uint32_t line = 1u;
        c->r[ECX] = sm;
        uint32_t latest = call_guest(c, CH_SAVEMGR_LATEST, 1, &line);
        c->r[ECX] = saved_ecx;
        if (c->halt || !ch_ptr_ok(c, latest, 0x10u)) return 0;
        uint32_t slot = ld(c, latest + 8u, 4);
        req = ch_make_newgame_req(c, 1u, 1u);
        if (!req) { c->r[ECX] = saved_ecx; return 0; }
        rn_log("chapter: PostRequest (%s) continue -> NewGameRequest %08x (op 1 saveId 1, latest slot %u)", src, req, slot);
    } else if (mission >= 0 && mission <= 15 && part) {       // 0 = free ride
        req = ch_make_chapter_req(c, mission, part);
        if (!req) { c->r[ECX] = saved_ecx; return 0; }
        rn_log("chapter: PostRequest (%s) -> ChapterSelectRequest %08x (mission %d part %d game FirstCity line 1)",
               src, req, mission, part);
    } else {
        c->r[ECX] = saved_ecx;
        return 0;
    }
    c->r[ECX] = gctl;
    call_guest(c, CH_POST_ORIG, 1, &req);
    c->r[ECX] = saved_ecx;
    return 1;
}

static uint32_t chapter_post_(Ctx *c) {
    uint32_t req = ARG(0);
    if (!ch_used && req && c->memsz >= 0x20u && req <= c->memsz - 0x20u &&
        ld(c, req, 4) == CH_NEWGAME && ld(c, req + 0x18, 4) == 0 && ld(c, req + 0x1c, 4) == 1) {
        ch_used = 1;
        ch_auto_armed = 0;
        if (ch_save == 98) {
            st(c, req + 0x1c, (uint32_t)ch_save, 4);
            uint32_t d0 = 0;
            call_guest(c, CH_SETDIFF, 1, &d0);
            rn_log("chapter: PostRequest New Game saveId 1 -> saveId %d, difficulty 0 (request %08x op 0)", ch_save, req);
        } else if (ch_save == -1) {
            st(c, req + 0x18, 1u, 4);
            rn_log("chapter: PostRequest New Game -> Continue (request %08x op 1 saveId 1)", req);
        } else if (!(ch_mission == 1 && ch_part == 1)) {
            uint32_t saved_ecx = c->r[ECX];
            uint32_t creq = ch_make_chapter_req(c, ch_mission, ch_part);
            if (creq) {
                uint32_t del = 1u;
                c->r[ECX] = req;
                call_guest(c, CH_NEWGAME_DTOR, 1, &del);
                rn_log("chapter: PostRequest New Game -> ChapterSelectRequest %08x (mission %d part %d game FirstCity line 1; freed %08x)",
                       creq, ch_mission, ch_part, req);
                req = creq;
            } else {
                rn_log("chapter: PostRequest ChapterSelectRequest alloc failed, falling back to New Game %08x", req);
            }
            c->r[ECX] = saved_ecx;
        } else {
            rn_log("chapter: PostRequest New Game chapter 1 part 1 (native NewGameRequest %08x)", req);
        }
    }
    return call_guest(c, CH_POST_ORIG, 1, &req);
}

// Options > APEX PhysX (capstone, GOG mafia2.exe): the binding 0x847850 (choice 0/1/2; only data reference: slot
// 0x195b3b8) calls SetApexPhysxLevel 0x409e70 on C_GameApexModule 0x1ab4474 (0x408590). That stores the choice at +0x18
// (0x409eea) but calls ApexMgr::SetLevel (vt+0x150) only when the live level (vt+0x14c = 0x542730 -> ApexMgr +0x1d4) and
// the new one are both nonzero (0x409ed6, 0x409eda): off <-> on waits for the next start, where 0x409da0 applies the
// saved choice (0x409df7). Checked only right after the player's choice: during boot the two differ for a moment.
// The level reaches two numbers and one switch (SetLevel 0x5383d0; a scan of direct readers of +0x18 and +0x1d4 found no other): the resource
// budgets of the effects scene (+0x28, 0x556fb0: Medium 20,000, High 100,000) and of the cloth scene (+0x90, 0x54a430: 3,000 and 15,000),
// and on/off (+0x1d8, 0x542710). A level that is not 0, 1 or 2 is Medium in the Options binding and leaves both budgets at 0 in SetLevel.
#define CH_APEXOPT_SLOT 0x0195b3b8u
#define CH_APEXOPT_ORIG 0x00847850u     // stdcall, ret 4
#define CH_APEXMOD      0x01ab4474u
// Unified menu keyboard bindings (GOG mafia2.exe, Capstone-verified):
// All 7 menu-screen vtables dispatch slot +0xa4 -> 0x008d17c0 (C_GuiScreen::BindKeyboardControls, thiscall, 0 args).
// Stock binds Space ONLY to CHANGE (0x47, Reset Defaults / Rotate Difficulty), omits Backspace/NumpadEnter/W/S, and maps
// A/D to PREVIOUS/NEXT_SCREEN instead of LEFT/RIGHT. Replacing the 7 slots adds full keyboard menu navigation:
// Arrows + WASD move/adjust, Enter/NumpadEnter/Space confirm, Esc/Backspace cancel/back, R/X trigger CHANGE, Q/E switch tabs.
#define CH_BINDKB_ORIG  0x008d17c0u
#define CH_BINDKB_ADD   0x008d0580u     // C_GuiInputCtx::AddKey(dik, mode, action, repeat_f, 0.0f), thiscall, ret 0x14
#define CH_GUIMGR_GET   0x00862250u     // C_GuiMgr::GetInstance(), cdecl -> mgr* (+0xf4 -> C_GuiInputMgr*, +0xda = 1)
static const uint32_t ch_bindkb_slots[7] = {
    0x018f62d4u, 0x0195d41cu, 0x01961b3cu, 0x01961c04u, 0x01961cccu, 0x01961d94u, 0x01961e5cu
};
static uint32_t menu_bind_kb_(Ctx *c) {
    static const struct { uint32_t dik, mode, act, rep; } binds[] = {
        {0x1cu, 2u, 0x43u, 0u}, {0x9cu, 2u, 0x43u, 0u}, {0x39u, 2u, 0x43u, 0u}, // USE: Enter, NumpadEnter, Space
        {0x1cu, 2u, 0x44u, 0u}, {0x9cu, 2u, 0x44u, 0u}, {0x39u, 2u, 0x44u, 0u}, // ACCEPT: Enter, NumpadEnter, Space
        {0x01u, 2u, 0x46u, 0u}, {0x0eu, 2u, 0x46u, 0u},                         // CANCEL: Esc, Backspace
        {0x13u, 2u, 0x47u, 0u}, {0x2du, 2u, 0x47u, 0u},                         // CHANGE: R, X (Reset Defaults / Difficulty)
        {0xc8u, 4u, 0x39u, 0x3e4ccccdu}, {0x11u, 4u, 0x39u, 0x3e4ccccdu},       // UP: ArrowUp, W (0.2f repeat)
        {0xd0u, 4u, 0x3au, 0x3e4ccccdu}, {0x1fu, 4u, 0x3au, 0x3e4ccccdu},       // DOWN: ArrowDown, S
        {0xcbu, 4u, 0x3bu, 0x3e4ccccdu}, {0x1eu, 4u, 0x3bu, 0x3e4ccccdu},       // LEFT: ArrowLeft, A
        {0xcdu, 4u, 0x3cu, 0x3e4ccccdu}, {0x20u, 4u, 0x3cu, 0x3e4ccccdu},       // RIGHT: ArrowRight, D
        {0xc9u, 2u, 0x3du, 0u}, {0xd1u, 2u, 0x3eu, 0u},                         // PAGE_UP / PAGE_DOWN
        {0x10u, 2u, 0x40u, 0u}, {0x4bu, 2u, 0x40u, 0u},                         // PREVIOUS_SCREEN: Q, Numpad4
        {0x12u, 2u, 0x3fu, 0u}, {0x4du, 2u, 0x3fu, 0u},                         // NEXT_SCREEN: E, Numpad6
        {0x01u, 2u, 0x55u, 0u}, {0xd3u, 2u, 0x54u, 0u},                         // SKIP_CUTSCENE: Esc; DELETE: Delete
    };
    uint32_t saved_ecx = c->r[ECX], ctx = saved_ecx + 0x18u, inp = 0u;
    for (size_t i = 0; i < sizeof(binds) / sizeof(binds[0]) && !c->halt; i++) {
        uint32_t args[5] = {binds[i].dik, binds[i].mode, binds[i].act, binds[i].rep, 0u};
        c->r[ECX] = ctx;
        call_guest(c, CH_BINDKB_ADD, 5, args);
    }
    if (!c->halt) {
        uint32_t mgr = call_guest_cdecl(c, CH_GUIMGR_GET, 0, NULL);
        if (!c->halt && ch_ptr_ok(c, mgr, 0xf8u)) {
            inp = ld(c, mgr + 0xf4u, 4);
            if (ch_ptr_ok(c, inp, 0xdcu)) st(c, inp + 0xdau, 1u, 1);
        }
    }
    c->r[ECX] = saved_ecx;
    return inp;
}
// The live NxApexScene 0x409da0 needs, or 0 while the module is still starting.
static int ch_apex_scene(Ctx *c) {
    uint32_t amgr = ld(c, CH_APEXMOD_ADDR + 0x10u, 4);
    uint32_t scene = ch_ptr_ok(c, amgr, 0x1d8u) ? ld(c, amgr + 0x34u, 4) : 0u;
    uint32_t vt = ch_ptr_ok(c, scene, 4u) ? ld(c, scene, 4) : 0u;
    return ch_ptr_ok(c, vt, 0x38u) && ld(c, vt + 0x34u, 4) != 0u;
}
// Store level 1 (Medium) or 2 (High) in C_GameParams["ApexPhysx"] and apply it now, as the game does at its own start.
static void ch_apex_set(Ctx *c, uint32_t lvl) {
    uint32_t saved_ecx = c->r[ECX], gp = ld(c, CH_GAMEPARAMS_P, 4), pname = ld(c, CH_APEX_PARAM_S, 4);
    uint32_t map_vt = ch_ptr_ok(c, gp, 0x10u) ? ld(c, gp + 4u, 4) : 0u;
    uint32_t find_fn = ch_ptr_ok(c, map_vt, 0x3cu) ? ld(c, map_vt + 0x38u, 4) : 0u;
    if (!pname || !find_fn) return;
    c->r[ECX] = gp + 4u;
    uint32_t pitem = call_guest(c, find_fn, 1, &pname);
    uint32_t pvt = !c->halt && ch_ptr_ok(c, pitem, 8u) ? ld(c, pitem, 4) : 0u;
    uint32_t type_fn = ch_ptr_ok(c, pvt, 0x1cu) ? ld(c, pvt + 0x18u, 4) : 0u;
    if (type_fn) {
        c->r[ECX] = pitem;
        if (call_guest(c, type_fn, 0, NULL) == 1u && !c->halt) {
            uint32_t dummy = 0u;
            c->r[ECX] = pitem;
            call_guest(c, CH_PARAM_SET_INT, 1, &lvl);
            if (!c->halt) {
                c->r[ECX] = CH_APEXMOD_ADDR;
                call_guest(c, CH_APEX_APPLY, 1, &dummy);
            }
        }
    }
    c->r[ECX] = saved_ecx;
}
static int ch_restart;
static uint32_t apex_option_(Ctx *c) {
    uint32_t choice = ARG(0);
    uint32_t ret = call_guest(c, CH_APEXOPT_ORIG, 1, &choice);
    uint32_t amgr = ld(c, CH_APEXMOD + 0x10u, 4);
    if (!c->halt && ch_ptr_ok(c, amgr, 0x1d8u)) {
        uint32_t want = ld(c, CH_APEXMOD + 0x18u, 4), live = ld(c, amgr + 0x1d4u, 4);
        // Off -> Medium/High from the main menu (C_Game +0x8c == 0, no world loaded): apply it now, no page reload.
        uint32_t game = ld(c, CH_CGAME_PTR, 4);
        if (!live && (want == 1u || want == 2u) && ch_ptr_ok(c, game, 0x90u) && ld(c, game + 0x8cu, 4) == 0u && ch_apex_scene(c)) {
            ch_apex_set(c, want);
            if (c->halt) return ret;
            live = ld(c, amgr + 0x1d4u, 4);
        }
        ch_restart = want != live;
        rn_log("chapter: Options APEX PhysX %u (live %u)%s", want, live, ch_restart ? ": applies at the next start" : "");
    }
    return ret;
}
static int ch_in_game(Ctx *c) { uint32_t g = ld(c, 0x01ab2838u, 4); return ch_ptr_ok(c, g, 0x90u) && ld(c, g + 0x8cu, 4) == 1u; }

// The pause menu's own Feedback row. GameMenu ships a hidden row (btnConsoles, gui.sds: text "Consoles", menu.visibility 129 =
// never, use -> screen.activate Consoles, a screen whose list nothing fills). menu_visibility_ below shows it as "Feedback";
// here its use raises a byte the page reads (web/native_cheats.js, CAVE + 0x1c) and the pause menu stays open. Every other
// screen goes to the engine's handler 0x8e1560 (slot 0x195e024, registered once at 0xef01d0).
#define CH_SCREENACT_SLOT 0x0195e024u   // screen.activate instance vtable 0x195e020 slot +4
#define CH_SCREENACT_ORIG 0x008e1560u   // screen.activate execute(event_msg), thiscall, ret 4
#define CH_VAL_GET_ID     0x00865240u   // param val GetId(C_HashId*), thiscall, ret 4
#define CH_FEEDBACK_FLAG  0x01d5c8acu
static uint32_t screen_activate_(Ctx *c) {
    uint32_t msg = ARG(0), this_ = c->r[ECX], esp = c->r[ESP], sp = (esp - 0x40u) & ~15u;
    if (ch_ptr_ok(c, msg, 0x50u) && ch_ptr_ok(c, sp, 0x40u)) {
        uint32_t out = sp, want = sp + 8u, str = sp + 0x10u;
        for (uint32_t k = 0; k < 4; k++) st(c, sp + 4u * k, 0u, 4);
        for (uint32_t k = 0; k < 9; k++) st(c, str + k, (uint8_t)"Consoles"[k], 1);
        c->r[ESP] = sp;
        c->r[ECX] = msg + 8u; call_guest(c, CH_VAL_GET_ID, 1, &out);
        if (!c->halt) { c->r[ECX] = want; call_guest(c, CH_HASH_INIT, 1, &str); }
        c->r[ESP] = esp; c->r[ECX] = this_;
        if (c->halt) return 0;
        if (ld(c, out, 4) == ld(c, want, 4) && ld(c, out + 4u, 4) == ld(c, want + 4u, 4)) { st(c, CH_FEEDBACK_FLAG, 1u, 1); return 1u; }
    }
    return call_guest(c, CH_SCREENACT_ORIG, 1, &msg);
}
static uint32_t menu_visibility_(Ctx *c) {
    uint32_t msg = ARG(0);
    uint32_t saved_ecx = c->r[ECX];
    uint32_t ret = call_guest(c, CH_MENUVIS_ORIG, 1, &msg);
    if (!c->halt && ch_ptr_ok(c, msg, 0x50u)) {
        uint32_t saved_esp = c->r[ESP];
        uint32_t sp = (saved_esp - 0x40u) & ~15u;
        if (ch_ptr_ok(c, sp, 0x40u)) {
            c->r[ESP] = sp;
            st(c, sp + 0x00u, 0u, 4);
            uint32_t out_id = sp + 0x00u;
            c->r[ECX] = msg + 8u;
            call_guest(c, CH_VAL_GET_UINT, 1, &out_id);
            // menu.visibility 145 is exclusively MainMenu's btnLoadMission, whose gui-main.sds layout sets a literal
            // fallback "DEBUG Load Chapter" in m_Text (+0x100). Text layout (0x1513da6..0x1513dbf) renders m_Text when
            // non-empty and only looks up m_TextId (+0x104) via 0x11ef920 when m_Text is empty. Clear m_Text via
            // SetText("") (0x863a70) and set NadpisLoadChapter's localized textid 59010008 ("Load Chapter") via 0x863b10.
            // 145 is also the pause menu's CHEATS row, which keeps its own text.
            uint32_t id = c->halt ? 0u : ld(c, sp + 0x00u, 4);
            if (id == 129u && ch_in_game(c)) {
                // Bound here and not at start: a save holds the host functions in the order they were first bound (host/dispatch.c),
                // so a new one bound at start would make every older save unreadable.
                if (ld(c, CH_SCREENACT_SLOT, 4) == CH_SCREENACT_ORIG) st(c, CH_SCREENACT_SLOT, host_addr_of("rn", "screen_activate"), 4);
                uint32_t gargs[2] = {sp + 0x10u, msg}, str = sp + 0x30u, one = 1u;
                call_guest(c, CH_GET_TARGET_WREF, 2, gargs);
                for (uint32_t k = 0; k < 9; k++) st(c, str + k, (uint8_t)"Feedback"[k], 1);
                if (!c->halt) { c->r[ECX] = sp + 0x10u; call_guest(c, CH_WREF_SETTEXT, 1, &str); }
                if (!c->halt) { c->r[ECX] = sp + 0x10u; call_guest(c, 0x00846140u, 1, &one); }      // the two calls 0x9015e0 makes for a row it shows
                if (!c->halt) { c->r[ECX] = sp + 0x10u; call_guest(c, 0x014faf30u, 1, &one); }
                if (!c->halt) { c->r[ECX] = sp + 0x10u; call_guest(c, CH_WREF_DTOR, 0, NULL); }
            }
            if (id == 145u && !ch_in_game(c)) {
                uint32_t gargs[2] = {sp + 0x10u, msg};
                call_guest(c, CH_GET_TARGET_WREF, 2, gargs);
                if (!c->halt) {
                    st(c, sp + 0x08u, 0u, 4);
                    uint32_t empty_s = sp + 0x08u;
                    c->r[ECX] = sp + 0x10u;
                    call_guest(c, CH_WREF_SETTEXT, 1, &empty_s);
                    uint32_t tid = CH_TEXTID_LOADCH;
                    c->r[ECX] = sp + 0x10u;
                    call_guest(c, CH_WREF_SETTEXTID, 1, &tid);
                    c->r[ECX] = sp + 0x10u;
                    call_guest(c, CH_WREF_DTOR, 0, NULL);
                }
            }
            c->r[ESP] = saved_esp;
        }
    }
    c->r[ECX] = saved_ecx;
    return ret;
}

static void ch_prop_dtor(Ctx *c, uint32_t prop) {
    st(c, prop + 0x00u, 0x018f4d08u, 4);
    st(c, prop + 0x10u, 0x018f4d04u, 4);
    c->r[ECX] = prop;
    call_guest(c, CH_PROP_CLEAR, 0, NULL);
    c->r[ECX] = prop + 0x20u;
    call_guest(c, CH_CSTR_DTOR, 0, NULL);
}

static uint32_t mission_filllist_(Ctx *c) {
    uint32_t msg = ARG(0);
    if (!ch_ptr_ok(c, msg, 0x50u)) return 1u;
    uint32_t saved_ecx = c->r[ECX];
    uint32_t saved_esp = c->r[ESP];
    uint32_t sp = (saved_esp - 0x200u) & ~15u;
    if (!ch_ptr_ok(c, sp, 0x200u)) return 1u;
    c->r[ESP] = sp;

    // Scratch layout inside guest stack frame [sp .. sp+0x1ff]:
    // +0x00 save_id, +0x04 lb_sp, +0x08 item_sp, +0x0c tmp_sp
    // +0x10 item_ref[0x20], +0x30 ev_use[0x48], +0x78 ev_hov[0x48], +0xc0 prop[0x34], +0xf8 id_buf[8]
    st(c, sp + 0x00u, 1u, 4);
    uint32_t key_save = CH_ID_SAVEID;
    c->r[ECX] = msg + 0x38u;
    uint32_t pval = call_guest(c, CH_MAP_FIND, 1, &key_save);
    if (!c->halt && ch_ptr_ok(c, pval, 4)) {
        c->r[ECX] = pval;
        if (call_guest(c, CH_VAL_VALID, 0, NULL) & 0xffu) {
            uint32_t outp = sp + 0x00u;
            c->r[ECX] = pval;
            call_guest(c, CH_VAL_GET_UINT, 1, &outp);
        }
    }
    uint32_t save_id = ld(c, sp + 0x00u, 4);
    // LoadMission invokes menu.mission.filllist for saveId 1..4; populate the 15 main-story chapters on saveId 1 only.
    if (c->halt || save_id != 1u) {
        c->r[ESP] = saved_esp;
        c->r[ECX] = saved_ecx;
        return 1u;
    }

    uint32_t lb_src = msg + 0x48u;
    c->r[ECX] = sp + 0x04u;
    call_guest(c, CH_SP_COPY, 1, &lb_src);
    uint32_t lb = ld(c, sp + 0x04u, 4);
    if (c->halt || !ch_ptr_ok(c, lb, 0x60u)) {
        if (!c->halt) { c->r[ECX] = sp + 0x04u; call_guest(c, CH_SP_DTOR, 0, NULL); }
        c->r[ESP] = saved_esp;
        c->r[ECX] = saved_ecx;
        return 1u;
    }

    c->r[ECX] = lb;
    call_guest(c, CH_LB_CLEAR_EV, 0, NULL);
    uint32_t one = 1u;
    c->r[ECX] = lb + 0x38u;
    call_guest(c, CH_LB_CLEAR_GUI, 1, &one);

    uint32_t mxml = call_guest(c, CH_GET_MISSIONS, 0, NULL);
    uint32_t head = (!c->halt && ch_ptr_ok(c, mxml, 0x18u)) ? ld(c, mxml + 4u, 4) : 0u;
    int added = 0;
    if (ch_ptr_ok(c, head, 0x0cu)) {
        uint32_t node = ld(c, head, 4);
        int guard = 0;
        while (!c->halt && node && node != head && guard++ < 64 && ch_ptr_ok(c, node, 0x0cu)) {
            uint32_t m = ld(c, node + 8u, 4);
            node = ld(c, node, 4);
            if (!ch_ptr_ok(c, m, 0x78u)) continue;
            uint32_t mnum = ld(c, m + 0x38u, 4);
            uint32_t gline = ld(c, m + 0x40u, 4);
            if (gline != 1u || mnum < 1u || mnum > 15u) continue;

            // Mission::title is MSVC std::string at m + 0x50 (inline buf / ptr at +4, cap at +0x18).
            uint32_t cap = ld(c, m + 0x68u, 4);
            uint32_t title_ptr = (cap >= 0x10u) ? ld(c, m + 0x54u, 4) : (m + 0x54u);
            if (!ch_ptr_ok(c, title_ptr, 2)) continue;

            c->r[ECX] = lb + 0x38u;
            uint32_t idx = call_guest(c, CH_LB_ADD_TEXT, 1, &title_ptr);
            c->r[ECX] = lb + 0x38u;
            uint32_t gui_item = call_guest(c, CH_LB_GET_ITEM, 1, &idx);
            if (c->halt || !gui_item) continue;

            c->r[ECX] = sp + 0x10u;
            call_guest(c, CH_WREF_CTOR, 1, &gui_item);
            uint32_t align_args[2] = {1u, 2u};
            c->r[ECX] = sp + 0x10u;
            call_guest(c, CH_WREF_ALIGN, 2, align_args);

            uint32_t nsz = 0x88u;
            uint32_t item_node = call_guest_cdecl(c, CH_OP_NEW, 1, &nsz);
            if (c->halt || !ch_ptr_ok(c, item_node, 0x88u)) {
                if (!c->halt) { c->r[ECX] = sp + 0x10u; call_guest(c, CH_WREF_DTOR, 0, NULL); }
                continue;
            }
            c->r[ECX] = sp + 0x10u;
            uint32_t wid = call_guest(c, CH_WREF_GETID, 0, NULL);
            uint32_t ctor_args[3] = {wid, ld(c, lb + 0x54u, 4), 0u};
            c->r[ECX] = item_node;
            call_guest(c, CH_NODE_CTOR, 3, ctor_args);

            c->r[ECX] = sp + 0x08u;
            call_guest(c, CH_SP_FROM_PTR, 1, &item_node);

            // Event 1 ("use"): action = menu.mission.setpartlist, value = mnum, gameLine = 1
            uint32_t item_sp_addr = sp + 0x08u;
            c->r[ECX] = sp + 0x0cu;
            call_guest(c, CH_SP_COPY, 1, &item_sp_addr);
            uint32_t ev_use_args[2] = {CH_ID_USE, ld(c, sp + 0x0cu, 4)};
            c->r[ECX] = sp + 0x30u;
            call_guest(c, CH_EV_CTOR, 2, ev_use_args);
            c->r[ECX] = sp + 0x30u;
            call_guest(c, CH_EV_SET_INT, 1, &mnum);

            uint32_t gl_str = CH_STR_GAMELINE;
            c->r[ECX] = sp + 0xf8u;
            call_guest(c, CH_HASH_INIT, 1, &gl_str);
            uint32_t gl_args[2] = {sp + 0xf8u, gline};
            c->r[ECX] = sp + 0xc0u;
            call_guest(c, CH_PROP_INT, 2, gl_args);
            uint32_t prop_addr = sp + 0xc0u;
            c->r[ECX] = sp + 0x30u + 0x30u;
            call_guest(c, CH_PROP_ADD, 1, &prop_addr);
            ch_prop_dtor(c, sp + 0xc0u);

            uint32_t act_args[2] = {CH_ID_ACTION, CH_ID_SETPART};
            c->r[ECX] = sp + 0xc0u;
            call_guest(c, CH_PROP_ID, 2, act_args);
            c->r[ECX] = sp + 0x30u + 0x30u;
            call_guest(c, CH_PROP_ADD, 1, &prop_addr);
            ch_prop_dtor(c, sp + 0xc0u);

            uint32_t ev_use_addr = sp + 0x30u;
            c->r[ECX] = item_node;
            call_guest(c, CH_NODE_ADD_EV, 1, &ev_use_addr);

            // Event 2 ("cursor-over"): action = container.selectItem, widget = lb+0x38 id, value = item_ref id
            c->r[ECX] = sp + 0x0cu;
            call_guest(c, CH_SP_COPY, 1, &item_sp_addr);
            uint32_t ev_hov_args[2] = {CH_ID_HOVER, ld(c, sp + 0x0cu, 4)};
            c->r[ECX] = sp + 0x78u;
            call_guest(c, CH_EV_CTOR, 2, ev_hov_args);
            c->r[ECX] = sp + 0x10u;
            uint32_t item_wid = call_guest(c, CH_WREF_GETID, 0, NULL);
            c->r[ECX] = sp + 0x78u;
            call_guest(c, CH_EV_SET_ID, 1, &item_wid);

            uint32_t sel_args[2] = {CH_ID_ACTION, CH_ID_SELECTITEM};
            c->r[ECX] = sp + 0xc0u;
            call_guest(c, CH_PROP_ID, 2, sel_args);
            c->r[ECX] = sp + 0x78u + 0x30u;
            call_guest(c, CH_PROP_ADD, 1, &prop_addr);
            ch_prop_dtor(c, sp + 0xc0u);

            c->r[ECX] = lb + 0x38u;
            uint32_t lb_wid = call_guest(c, CH_WREF_GETID, 0, NULL);
            uint32_t w_args[2] = {CH_ID_WIDGET, lb_wid};
            c->r[ECX] = sp + 0xc0u;
            call_guest(c, CH_PROP_ID, 2, w_args);
            c->r[ECX] = sp + 0x78u + 0x30u;
            call_guest(c, CH_PROP_ADD, 1, &prop_addr);
            ch_prop_dtor(c, sp + 0xc0u);

            uint32_t ev_hov_addr = sp + 0x78u;
            c->r[ECX] = item_node;
            call_guest(c, CH_NODE_ADD_EV, 1, &ev_hov_addr);

            // Attach item node to listboxMissions
            c->r[ECX] = sp + 0x0cu;
            call_guest(c, CH_SP_COPY, 1, &item_sp_addr);
            uint32_t add_arg = ld(c, sp + 0x0cu, 4);
            c->r[ECX] = lb;
            call_guest(c, CH_LB_ADD_NODE, 1, &add_arg);

            // Destroy per-item temporaries
            c->r[ECX] = sp + 0x78u; call_guest(c, CH_EV_DTOR, 0, NULL);
            c->r[ECX] = sp + 0x30u; call_guest(c, CH_EV_DTOR, 0, NULL);
            c->r[ECX] = sp + 0x08u; call_guest(c, CH_SP_DTOR, 0, NULL);
            c->r[ECX] = sp + 0x10u; call_guest(c, CH_WREF_DTOR, 0, NULL);
            added++;
        }
    }

    c->r[ECX] = sp + 0x04u;
    call_guest(c, CH_SP_DTOR, 0, NULL);
    c->r[ESP] = saved_esp;
    c->r[ECX] = saved_ecx;
    rn_log("chapter: LoadMission populated %d chapters from /config/gui/Missions.xml", added);
    return 1u;
}

void rn_chapter_tick(Ctx *c) {
    if (c->halt) return;
    // C_Game::SetMission (0x450bbb) writes missionNumber into [C_Game + 0xd4] whenever part > 1, which causes
    // 0x5079a8 / 0x507b46 to refuse SaveGame/Load and pop blocking modal 59300063 ("Save/Load is disabled when
    // mission is loaded from Debug load chapter.") across all Mission Parts > 1 and Free Ride parts 2..6.
    // Clearing it to -1 restores normal Save/Load for player-selected checkpoints and Free Ride.
    uint32_t cg_fast = ch_ptr_ok(c, CH_CGAME_PTR, 4) ? ld(c, CH_CGAME_PTR, 4) : 0u;
    if (ch_ptr_ok(c, cg_fast, CH_DEBUG_LOAD_OFF + 4u) && ld(c, cg_fast + CH_DEBUG_LOAD_OFF, 4) != 0xffffffffu) {
        uint32_t dbg_m = ld(c, cg_fast + CH_DEBUG_LOAD_OFF, 4);
        st(c, cg_fast + CH_DEBUG_LOAD_OFF, 0xffffffffu, 4);
        rn_log("chapter: cleared C_Game+0xd4 debug-load save lock (was mission %u)", dbg_m);
    }
    uint32_t jseq = __atomic_load_n(&ch_jump_seq, __ATOMIC_ACQUIRE);
    int want_jump = (jseq != ch_jump_done);
    if (__builtin_expect(!ch_native_unlock && !ch_menu_pending && !ch_auto_armed && !want_jump, 1)) return;
    static int in_tick;
    if (in_tick) return;
    in_tick = 1;

    if (!ch_ptr_ok(c, CH_VTABLE, 4) || ld(c, CH_VTABLE, 4) != 0x004761c0u) { in_tick = 0; return; }
    uint32_t gui = ld(c, CH_GUIMGR_PTR, 4);
    uint32_t cg = ld(c, CH_CGAME_PTR, 4);
    uint32_t runner = ld(c, CH_GAMEGUI_ADDR + 0x177cu, 4);
    if (!ch_ptr_ok(c, gui, 0xd0u)) { in_tick = 0; return; }
    uint32_t gctl = ld(c, gui + 0xccu, 4);
    if (!ch_ptr_ok(c, gctl, 8) || ld(c, gctl, 4) != CH_VTABLE) { in_tick = 0; return; }
    if (ch_native_unlock) {
        st(c, gctl + 4u, 1u, 1);  // GameCtl+4 -> menu.visibility 145 shows MainMenu btnLoadMission ("Load Chapter")
        st(c, gctl + 5u, 1u, 1);  // GameCtl+5 -> GameCtl+0x100 shows all parts in MissionParts (0x90a059)
        ch_native_unlock = 0;
        rn_log("chapter: native Load Chapter unlocked on GameCtl %08x (+4=1, +5=1)", gctl);
    }
    if (ch_menu_pending && bink_boot_ready() >= 2) {
        uint32_t scr = ld(c, gui + 0x48u, 4);
        int at_mainmenu = ch_ptr_ok(c, scr, 0x10u) &&
                          ld(c, scr + 8u, 4) == ld(c, CH_MAINMENU_ID, 4) &&
                          ld(c, scr + 0xcu, 4) == ld(c, CH_MAINMENU_ID + 4u, 4);
        uint32_t gp = ld(c, CH_GAMEPARAMS_P, 4);
        uint32_t ro = ld(c, CH_VIDSET_ADDR + 0x44u, 4);
        uint32_t amgr = ld(c, CH_APEXMOD_ADDR + 0x10u, 4);
        uint32_t ascene = ch_ptr_ok(c, amgr, 0x1d8u) ? ld(c, amgr + 0x34u, 4) : 0u;
        uint32_t as_vt = ch_ptr_ok(c, ascene, 4u) ? ld(c, ascene, 4) : 0u;
        uint32_t as_fn = ch_ptr_ok(c, as_vt, 0x38u) ? ld(c, as_vt + 0x34u, 4) : 0u;
        if (at_mainmenu && ch_ptr_ok(c, gp, 0x10u) && ch_ptr_ok(c, ro, 0x160u) && as_fn != 0u) {
            uint32_t saved_ecx = c->r[ECX], was = ld(c, CH_APEXMOD_ADDR + 0x18u, 4);
            if (ch_menu_pending & CH_MENU_VIDEO_SET) {
                static const uint32_t fn[4] = {CH_VIDSET_AF, CH_VIDSET_AO, CH_VIDSET_SHADOW, CH_VIDSET_GEOM};
                for (int k = 0; k < 4 && !c->halt; k++) { uint32_t a = ch_vid_def[k]; c->r[ECX] = CH_VIDSET_ADDR; call_guest(c, fn[k], 1, &a); }
            }
            if (ch_menu_pending & CH_MENU_VIDEO) {
                if (ld(c, CH_VIDSET_ADDR + 0x10u, 4) < 16u) { uint32_t a = 16u; c->r[ECX] = CH_VIDSET_ADDR; call_guest(c, CH_VIDSET_AF, 1, &a); }
                if (ld(c, CH_VIDSET_ADDR + 0x14u, 1) < 1u)  { uint32_t a = 1u;  c->r[ECX] = CH_VIDSET_ADDR; call_guest(c, CH_VIDSET_AO, 1, &a); }
                if (ld(c, CH_VIDSET_ADDR + 0x18u, 4) < 2u)  { uint32_t a = 2u;  c->r[ECX] = CH_VIDSET_ADDR; call_guest(c, CH_VIDSET_SHADOW, 1, &a); }
                if (ld(c, CH_VIDSET_ADDR + 0x1cu, 4) < 2u)  { uint32_t a = 2u;  c->r[ECX] = CH_VIDSET_ADDR; call_guest(c, CH_VIDSET_GEOM, 1, &a); }
            }
            if ((ch_menu_pending & CH_MENU_APEX) && !c->halt && was == 0u) ch_apex_set(c, ch_apex_def);
            c->r[ECX] = saved_ecx;
            rn_log("quality: MainMenu%s%s APEX %u -> %u (AF=%u AO=%u Shadow=%u Geom=%u mgrLvl=%u mgrOn=%u clothOn=%u)",
                   ch_menu_pending & CH_MENU_APEX ? " new-profile default" : "",
                   ch_menu_pending & CH_MENU_VIDEO ? " native max" : ch_menu_pending & CH_MENU_VIDEO_SET ? " light video default" : "",
                   was, ld(c, CH_APEXMOD_ADDR + 0x18u, 4),
                   ld(c, CH_VIDSET_ADDR + 0x10u, 4), ld(c, CH_VIDSET_ADDR + 0x14u, 1),
                   ld(c, CH_VIDSET_ADDR + 0x18u, 4), ld(c, CH_VIDSET_ADDR + 0x1cu, 4), ld(c, amgr + 0x1d4u, 4),
                   ld(c, amgr + 0x1d8u, 1), ld(c, amgr + 0xd0u, 1));
            ch_menu_pending = 0;
        }
    }
    // A language without its own voices always shows subtitles: the setter 0x49b760 asks the language (0x4f6b30, the audio_hash_value of
    // its info) and turns them on. The game sets them at boot and from the options row, and not when the language changes: do it then.
    if (!c->halt && rn_language_changed()) {
        uint32_t ecx = c->r[ECX], o = call_guest(c, 0x44d320u, 0, NULL), off = ch_ptr_ok(c, o, 0x1762u) && !ld(c, o + 0x1761u, 1);
        if (!c->halt) call_guest(c, 0x847a20u, 1, &off);
        c->r[ECX] = ecx;
    }
    if (!ch_auto_armed && !want_jump) { in_tick = 0; return; }
    if (!ch_ptr_ok(c, cg, 0x98u) || !ch_ptr_ok(c, runner, 0x24u)) { in_tick = 0; return; }
    uint32_t active_req = ld(c, runner + 0x20u, 4);
    uint32_t game_state = ld(c, cg + 0x8cu, 4);

    if (want_jump) {
        if (active_req != 0) { in_tick = 0; return; }
        if (game_state == 1u) {
            if (ch_jump_exiting != jseq) {
                uint32_t saved_ecx = c->r[ECX];
                uint32_t sz = 0x14u;
                uint32_t ereq = call_guest_cdecl(c, CH_OP_NEW, 1, &sz);
                if (!c->halt && ch_ptr_ok(c, ereq, 0x14u)) {
                    c->r[ECX] = ereq;
                    call_guest(c, CH_EXITMENU_CTOR, 0, NULL);
                    c->r[ECX] = gctl;
                    call_guest(c, CH_POST_ORIG, 1, &ereq);
                    rn_log("chapter: jump -> ExitToMenuRequest %08x (exiting active mission)", ereq);
                    ch_jump_exiting = jseq;
                }
                c->r[ECX] = saved_ecx;
            }
            in_tick = 0;
            return;
        }
        if (game_state == 0u) {
            int m = ch_jump_m, p = ch_jump_p, s = ch_jump_s;
            ch_jump_done = jseq;
            ch_auto_armed = 0;
            ch_used = 1;
            if (!ch_post_target(c, gctl, m, p, s, "jump"))
                rn_log("chapter: jump failed (m=%d p=%d s=%d; no save or alloc failed)", m, p, s);
        }
        in_tick = 0;
        return;
    }

    if (ch_auto_armed && !ch_used) {
        int br = bink_boot_ready();
        if (!br || active_req != 0 || game_state != 0u) { in_tick = 0; return; }
        // On a fresh save dir (no profile.dat), StartupFirst ("Press any key") and GamaCorrections pause startup
        // before profile.dat is written and MenuBackground.bik opens. Pulse DIK_RETURN (0x1c) until MenuBackground
        // opens (br == 2) so profile.dat is created through the engine's own UI flow.
        if (br == 1) {
            int phase = (++ch_enter_tick) % 24;
            if (phase == 8 && !ch_enter_down) { input_inject_key(0x1cu, 1); ch_enter_down = 1; }
            else if (phase == 12 && ch_enter_down) { input_inject_key(0x1cu, 0); ch_enter_down = 0; }
            in_tick = 0;
            return;
        }
        if (ch_enter_down) { input_inject_key(0x1cu, 0); ch_enter_down = 0; }
        if (br < 2) { in_tick = 0; return; }
        uint32_t scr = ld(c, gui + 0x48u, 4);
        if (!ch_ptr_ok(c, scr, 0x10u) ||
            ld(c, scr + 8u, 4) != ld(c, CH_MAINMENU_ID, 4) ||
            ld(c, scr + 0xcu, 4) != ld(c, CH_MAINMENU_ID + 4u, 4)) {
            in_tick = 0;
            return;
        }
        if (ch_save == -1) {
            if (!ch_post_target(c, gctl, ch_mission, ch_part, ch_save, "auto"))
                rn_log("chapter: RN_CHAPTER=continue: no save found in SaveMgr; staying on Main Menu");
        } else {
            ch_post_target(c, gctl, ch_mission, ch_part, ch_save, "auto");
        }
        ch_auto_armed = 0;
        ch_used = 1;
    }
    in_tick = 0;
}

#ifdef __EMSCRIPTEN__
// web/snap.js: the player chose a setting that applies at the next start (apex_option_); Quick Resume must not undo it.
EMSCRIPTEN_KEEPALIVE int rn_restart_pending(void) { return ch_restart; }
EMSCRIPTEN_KEEPALIVE uint32_t rn_chapter_buf(void) { return (uint32_t)(uintptr_t)ch_jump_str; }
EMSCRIPTEN_KEEPALIVE int rn_chapter_jump(void) {
    ch_jump_str[sizeof ch_jump_str - 1] = 0;
    int m = 0, p = 0, s = 0;
    if (!ch_parse(ch_jump_str, &m, &p, &s)) {
        rn_log("chapter: jump '%s' ignored (invalid target)", ch_jump_str);
        return 0;
    }
    ch_jump_m = m; ch_jump_p = p; ch_jump_s = s;
    uint32_t next = __atomic_load_n(&ch_jump_seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&ch_jump_seq, next, __ATOMIC_RELEASE);
    rn_log("chapter: queued in-game jump '%s' (m=%d p=%d s=%d seq=%u)", ch_jump_str, m, p, s, next);
    return 1;
}
#endif

// ---- snapshot (host/snap.c) ---------------------------------------------------------------------------------------------
// A process baked with ?chapter= / RN_CHAPTER keeps GameCtl +0xa4 -> rn!chapter_post in guest memory; without this state a
// restore under a URL with no chapter starts with ch_used 0 and mission 0, and the player's first New Game would be
// rewritten into a mission-0 ChapterSelectRequest. The state travels with the snapshot, so ?chapter stays out of its key.
#include "snap.h"
int chapter_snap_save(FILE *f) {
    SNAP_W(f, ch_mission); SNAP_W(f, ch_part); SNAP_W(f, ch_save); SNAP_W(f, ch_used); SNAP_W(f, ch_auto_armed);
    SNAP_W(f, ch_enter_tick); SNAP_W(f, ch_enter_down); SNAP_W(f, ch_jump_str); SNAP_W(f, ch_jump_m); SNAP_W(f, ch_jump_p);
    SNAP_W(f, ch_jump_s); SNAP_W(f, ch_jump_seq); SNAP_W(f, ch_jump_done); SNAP_W(f, ch_jump_exiting);
    return 1;
}
int chapter_snap_load(FILE *f, Ctx *c) {
    (void)c;
    return SNAP_R(f, ch_mission) && SNAP_R(f, ch_part) && SNAP_R(f, ch_save) && SNAP_R(f, ch_used) && SNAP_R(f, ch_auto_armed) &&
           SNAP_R(f, ch_enter_tick) && SNAP_R(f, ch_enter_down) && SNAP_R(f, ch_jump_str) && SNAP_R(f, ch_jump_m) &&
           SNAP_R(f, ch_jump_p) && SNAP_R(f, ch_jump_s) && SNAP_R(f, ch_jump_seq) && SNAP_R(f, ch_jump_done) &&
           SNAP_R(f, ch_jump_exiting);
}

void rn_chapter_install(Ctx *c) {
    // Always unlock native Main Menu Chapter Selection (Load Chapter -> LoadMission -> MissionParts) on GOG exe.
    if (ch_ptr_ok(c, CH_VTABLE, 4) && ld(c, CH_VTABLE, 4) == 0x004761c0u &&
        ch_ptr_ok(c, CH_FILLLIST_SLOT, 4) && ld(c, CH_FILLLIST_SLOT, 4) == CH_FILLLIST_ORIG) {
        st(c, CH_FILLLIST_SLOT, host_addr_of("rn", "mission_filllist"), 4);
        if (ch_ptr_ok(c, CH_MENUVIS_SLOT, 4) && ld(c, CH_MENUVIS_SLOT, 4) == CH_MENUVIS_ORIG)
            st(c, CH_MENUVIS_SLOT, host_addr_of("rn", "menu_visibility"), 4);
        if (ch_ptr_ok(c, CH_APEXOPT_SLOT, 4) && ld(c, CH_APEXOPT_SLOT, 4) == CH_APEXOPT_ORIG)
            st(c, CH_APEXOPT_SLOT, host_addr_of("rn", "apex_option"), 4);
        uint32_t kb_fn = host_addr_of("rn", "menu_bind_kb");
        int kb_n = 0;
        for (int i = 0; i < 7; i++)
            if (ch_ptr_ok(c, ch_bindkb_slots[i], 4) && ld(c, ch_bindkb_slots[i], 4) == CH_BINDKB_ORIG) {
                st(c, ch_bindkb_slots[i], kb_fn, 4);
                kb_n++;
            }
        ch_native_unlock = 1;
        rn_log("chapter: hooked menu.mission.filllist (0x%08x) + menu.visibility (0x%08x) + menu_bind_kb (%d/7)",
               CH_FILLLIST_SLOT, CH_MENUVIS_SLOT, kb_n);
    }
    const char *ad = getenv("RN_APEX_DEFAULT");
    if (ad && (ad[0] == '1' || ad[0] == '2') && !ad[1]) { ch_apex_def = (uint32_t)(ad[0] - '0'); ch_menu_pending |= CH_MENU_APEX; }
    const char *vd = getenv("RN_VIDEO_DEFAULT");
    if (vd && sscanf(vd, "%u,%u,%u,%u", &ch_vid_def[0], &ch_vid_def[1], &ch_vid_def[2], &ch_vid_def[3]) == 4 &&
        ch_vid_def[0] <= 16 && ch_vid_def[1] <= 1 && ch_vid_def[2] <= 2 && ch_vid_def[3] <= 2)
        ch_menu_pending |= CH_MENU_VIDEO_SET;
    const char *v = getenv("RN_CHAPTER");
    if (!v || !*v) return;
    if (!ch_parse(v, &ch_mission, &ch_part, &ch_save)) {
        rn_log("chapter: RN_CHAPTER=%s ignored (N or N.P, N 1..15, P a part of chapter N; a chapter name; bench; or continue)", v);
        return;
    }
    if (ld(c, CH_POST_SLOT, 4) != CH_POST_ORIG || ld(c, CH_VTABLE, 4) != 0x004761c0u) {
        rn_log("chapter: RN_CHAPTER=%s ignored: GameCtl slot %08x holds %08x (not the GOG exe)", v, CH_POST_SLOT, ld(c, CH_POST_SLOT, 4));
        return;
    }
    st(c, CH_POST_SLOT, host_addr_of("rn", "chapter_post"), 4);
    ch_auto_armed = 1;
    if (ch_save == 98)
        rn_log("chapter: RN_CHAPTER=%s armed (zero-click): saveId %d (GameCtl +0xa4 -> rn!chapter_post)", v, ch_save);
    else if (ch_save == -1)
        rn_log("chapter: RN_CHAPTER=%s armed (zero-click): Continue latest save (GameCtl +0xa4 -> rn!chapter_post)", v);
    else
        rn_log("chapter: RN_CHAPTER=%s armed (zero-click): chapter %d %s part %d (GameCtl +0xa4 -> rn!chapter_post)", v, ch_mission,
               ch_table[ch_mission].name ? ch_table[ch_mission].name : "free", ch_part);
}
#endif
