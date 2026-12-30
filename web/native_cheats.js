// Native Cheats: fills the engine's own cheat registry, so the pause menu's shipped CHEATS button and screen
// (gui.sds GameMenu btnCheatsGameMenu -> CheatsGameMenu) list ours. GOG mafia2.exe; census/ENGINE_CONTROL.md, "Native cheats".
//   registry 0x1cc2dc0 (+8 = std::list head, node {next, prev, cheat}); cheat {vtable, char *typedCode, WStr *name, id, u8 typedOnly}
//   fillCheats 0x9087f0 lists name/id; executeCheat 0x8e6650 -> 0xb4fb50(id) -> cheat->vtable[+4](). That slot is 0x846760,
//   the engine's own `mov byte [ecx+0x2c],1; ret`, so a choice is a byte the page reads. No WASM change.
// Everything lives in the zero tail of the image's last page: inside guest memory, so snapshots (Quick Resume) carry it.
(() => {
  const REG = 0x1cc2dc0, CAVE = 0x1d5c890, END = 0x1d5d000, VIS = 0x195e6c8, GAME = 0x1ab2838, MAGIC = 0x31544843;
  const OBJ = 0x30, CAP = 34;                         // cheat object bytes; name buffer in characters, terminator included
  const SLOT = OBJ + 12 + 12 + CAP * 2, FIRST = CAVE + 0x20, MAX = Math.floor((END - FIRST) / SLOT);
  const rows = globalThis.rnNativeRows; if (!rows?.length) return; let off = false, ready = false;
  const mem = () => { const h = globalThis.rnModule?.HEAPU8; return h && new DataView(h.buffer); };
  const at = i => FIRST + i * SLOT;
  function name(v, i, s) {
    const r = at(i) + OBJ + 12; s = s.slice(0, CAP - 1);
    for (let k = 0; k < CAP; k++) v.setUint16(r + 12 + 2 * k, k < s.length ? s.charCodeAt(k) : 0, true);
    v.setUint16(r + 4, s.length, true); v.setUint16(r + 6, 2 * s.length + 2, true);
  }
  function build(v) {
    const u = a => v.getUint32(a, true), w = (a, x) => v.setUint32(a, x >>> 0, true), head = u(REG + 8);
    if (u(REG) !== 0x1974400 || !head) return false;  // static constructors have not run yet
    const known = u(CAVE) === MAGIC;                  // a restored snapshot brought it along: written again, same addresses, fresh labels
    let same = u(0x195e390) === 0x9087f0 && u(0x195e3a0) === 0x8e6650 && (known || u(head) === head) && (u(0x846760) & 0xffffff) === 0x2c41c6;
    if (!known) for (let a = CAVE; a < END; a += 4) if (u(a)) same = false;
    if (!same) { off = true; console.log('cheats: native list off (not the GOG exe, or the registry is in use)'); return false; }
    w(CAVE + 4, 0x8eaf20); w(CAVE + 8, 0x846760); if (!known) w(CAVE + 12, u(VIS));   // vtable {delete: mov al,1; ret 4, run}; our label hook; +0x10 stays "" 
    rows.forEach((r, i) => {
      const o = at(i), n = o + OBJ, t = n + 12;
      w(o, CAVE + 4); w(o + 4, CAVE + 0x10); w(o + 8, t); w(o + 12, i);
      w(t, 0x40000000); w(t + 8, 1);                  // never freed: the engine only counts references up and down
      name(v, i, r.text());
      w(n, i + 1 < rows.length ? at(i + 1) + OBJ : head); w(n + 4, i ? at(i - 1) + OBJ : head); w(n + 8, o);
    });
    w(CAVE, MAGIC);
    return true;
  }
  // Listed only during a game. The main menu's EXIT runs the registry's destructor (0xf12820 -> 0xb50cf0), which hands every
  // node to free(): ours never came from malloc, so the CRT aborts (40000015 at 01564085, 88 of 233 field stops on 2026-12-23).
  function list(v, on) {
    const head = v.getUint32(REG + 8, true); if (!head) return;            // already destroyed
    const first = on ? at(0) + OBJ : head; if (v.getUint32(head, true) === first) return;
    v.setUint32(head + 4, on ? at(rows.length - 1) + OBJ : head, true); v.setUint32(head, first, true);   // published last, with one aligned store
  }
  if (rows.length > MAX) throw Error(`native cheats: ${rows.length} rows, room for ${MAX}`);
  (function tick() {
    requestAnimationFrame(tick);
    const M = globalThis.rnModule, v = mem(); if (off || !v || !M._rn_telem_addr) return;
    if (!ready && v.getUint32((M._rn_telem_addr() >>> 0) + 80, true) < 3) return;   // presents, as web/snap.js: before that a restore is still filling memory
    if (!ready && !(ready = build(v))) return;
    // host/chapter.inc writes "Load Chapter" and shows the Feedback row from this slot; pages before 2026-12-29 took it out during a game.
    const g = v.getUint32(GAME, true), inGame = g && v.getUint32(g + 0x8c, true) === 1, want = v.getUint32(CAVE + 12, true);
    if (want && v.getUint32(VIS, true) !== want) v.setUint32(VIS, want, true);
    if (v.getUint8(CAVE + 0x1c)) { v.setUint8(CAVE + 0x1c, 0); globalThis.rnFeedback?.open(); }
    list(v, inGame);
    rows.forEach((r, i) => { const f = at(i) + 0x2c; if (v.getUint8(f)) { v.setUint8(f, 0); Promise.resolve(r.run()).then(() => rows.forEach((x, k) => name(v, k, x.text()))); } });
  })();
  const refresh = () => { const v = mem(); if (ready && v) rows.forEach((r, i) => name(v, i, r.text())); };
  globalThis.rnNativeCheats = { refresh, state: () => ({ ready, off, rows: rows.length, max: MAX }) };
})();
