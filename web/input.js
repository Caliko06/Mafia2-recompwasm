// Browser keyboard, mouse, and W3C Gamepad -> the input ring in the shared heap (host/input.c reads it on the game thread).
// Keys are DirectInput scan codes (DIK), from KeyboardEvent.code, so the layout does not matter.
'use strict';
const DIK = {
  Escape: 0x01, Digit1: 0x02, Digit2: 0x03, Digit3: 0x04, Digit4: 0x05, Digit5: 0x06, Digit6: 0x07, Digit7: 0x08,
  Digit8: 0x09, Digit9: 0x0a, Digit0: 0x0b, Minus: 0x0c, Equal: 0x0d, Backspace: 0x0e, Tab: 0x0f,
  KeyQ: 0x10, KeyW: 0x11, KeyE: 0x12, KeyR: 0x13, KeyT: 0x14, KeyY: 0x15, KeyU: 0x16, KeyI: 0x17, KeyO: 0x18,
  KeyP: 0x19, BracketLeft: 0x1a, BracketRight: 0x1b, Enter: 0x1c, ControlLeft: 0x1d, KeyA: 0x1e, KeyS: 0x1f,
  KeyD: 0x20, KeyF: 0x21, KeyG: 0x22, KeyH: 0x23, KeyJ: 0x24, KeyK: 0x25, KeyL: 0x26, Semicolon: 0x27,
  Quote: 0x28, Backquote: 0x29, ShiftLeft: 0x2a, Backslash: 0x2b, KeyZ: 0x2c, KeyX: 0x2d, KeyC: 0x2e, KeyV: 0x2f,
  KeyB: 0x30, KeyN: 0x31, KeyM: 0x32, Comma: 0x33, Period: 0x34, Slash: 0x35, ShiftRight: 0x36,
  NumpadMultiply: 0x37, AltLeft: 0x38, Space: 0x39, CapsLock: 0x3a, F1: 0x3b, F2: 0x3c, F3: 0x3d, F4: 0x3e,
  F5: 0x3f, F6: 0x40, F7: 0x41, F8: 0x42, F9: 0x43, F10: 0x44, NumLock: 0x45, ScrollLock: 0x46, Numpad7: 0x47,
  Numpad8: 0x48, Numpad9: 0x49, NumpadSubtract: 0x4a, Numpad4: 0x4b, Numpad5: 0x4c, Numpad6: 0x4d, NumpadAdd: 0x4e,
  Numpad1: 0x4f, Numpad2: 0x50, Numpad3: 0x51, Numpad0: 0x52, NumpadDecimal: 0x53, F11: 0x57, F12: 0x58,
  NumpadEnter: 0x9c, ControlRight: 0x9d, NumpadDivide: 0xb5, PrintScreen: 0xb7, AltRight: 0xb8, Pause: 0xc5,
  Home: 0xc7, ArrowUp: 0xc8, PageUp: 0xc9, ArrowLeft: 0xcb, ArrowRight: 0xcd, End: 0xcf, ArrowDown: 0xd0,
  PageDown: 0xd1, Insert: 0xd2, Delete: 0xd3, MetaLeft: 0xdb, MetaRight: 0xdc, ContextMenu: 0xdd,
};
DIK.IntlBackslash = 0x56;

// Shared gamepad layout matching host/input.c (GP_BASE = 8 + 1024 + 1 = 1033, GP_MAX = 4, GP_STRIDE = 8).
const GP_BASE = 1033, GP_MAX = 4, GP_STRIDE = 8;
// W3C Standard Gamepad button index -> XInput wButtons bitmask (6, 7 are analog triggers, not digital bits).
const GP_BITS = [
  [0, 0x1000],  // A / Cross
  [1, 0x2000],  // B / Circle
  [2, 0x4000],  // X / Square
  [3, 0x8000],  // Y / Triangle
  [4, 0x0100],  // LB / L1
  [5, 0x0200],  // RB / R1
  [8, 0x0020],  // Back / Create / Share
  [9, 0x0010],  // Start / Options
  [10, 0x0040], // LS / L3
  [11, 0x0080], // RS / R3
  [12, 0x0001], // D-pad Up
  [13, 0x0002], // D-pad Down
  [14, 0x0004], // D-pad Left
  [15, 0x0008], // D-pad Right
];

function axisToS16(v) {
  if (typeof v !== 'number' || !Number.isFinite(v)) return 0;
  const c = v < -1 ? -1 : v > 1 ? 1 : v;
  return c < 0 ? Math.round(c * 32768) : Math.round(c * 32767);
}
function triggerToU8(btn) {
  if (!btn) return 0;
  const v = typeof btn.value === 'number' && Number.isFinite(btn.value) ? btn.value : (btn.pressed ? 1 : 0);
  return Math.round((v < 0 ? 0 : v > 1 ? 1 : v) * 255);
}
function packGamepad(gp, neutral = false, customMaps = null, opts = {}) {
  if (globalThis.rnGamepadDB) {
    return globalThis.rnGamepadDB.mapGamepadToXInput(gp, customMaps, { neutral, ...opts }).words;
  }
  if (neutral || !gp) return [0, 0, 0];
  const btns = gp.buttons || [], axes = gp.axes || [];
  let mask = 0;
  for (let i = 0; i < GP_BITS.length; i++) {
    const b = btns[GP_BITS[i][0]];
    if (b && (b.pressed || b.value > 0.5)) mask |= GP_BITS[i][1];
  }
  const lt = triggerToU8(btns[6]), rt = triggerToU8(btns[7]);
  const lx = axisToS16(axes[0]), ly = axisToS16(-(axes[1] ?? 0));
  const rx = axisToS16(axes[2]), ry = axisToS16(-(axes[3] ?? 0));
  return [
    (mask | (lt << 16) | (rt << 24)) | 0,
    ((lx & 0xffff) | ((ly & 0xffff) << 16)) | 0,
    ((rx & 0xffff) | ((ry & 0xffff) << 16)) | 0,
  ];
}

function startInput(M, canvas, report, opts = {}) {
  const base = M._rn_input_ring() >>> 2, held = new Set();
  const heap32 = () => {
    const b = M.wasmMemory?.buffer;
    if (b && M.HEAP32.buffer !== b) { M.HEAPU8 = new Uint8Array(b); M.HEAP32 = new Int32Array(b); M.HEAPU32 = new Uint32Array(b); }
    return M.HEAP32;
  };
  const isExclusive = () => Atomics.load(heap32(), base + 5) !== 0;
  const feelOn = Boolean(globalThis.__RN_FEEL_ON || (typeof location !== 'undefined' && new URLSearchParams(location.search).get('feel') === '1'));
  const feelEvents = feelOn ? (globalThis.__rnFeelInputEvents = []) : null;
  const boxU32 = feelOn && M._rn_gpu_mailbox ? (M._rn_gpu_mailbox() >>> 2) : 0;
  function feelRec(kind, tDom, evtTs, extra) {
    if (!feelEvents) return;
    if (feelEvents.length >= 4096) feelEvents.shift();
    const h = heap32();
    const pres = boxU32 ? Atomics.load(h, boxU32 + 2) >>> 0 : 0;
    const shn = boxU32 ? Atomics.load(h, boxU32 + 33) >>> 0 : 0;
    feelEvents.push({
      kind, t_dom: +tDom.toFixed(3), t_push: +performance.now().toFixed(3), evtTs: +Number(evtTs || 0).toFixed(3),
      head: Atomics.load(h, base) >>> 0, tail: Atomics.load(h, base + 1) >>> 0,
      locked: pointerLockEl() === canvas, exclusive: isExclusive(), pres, shn, ...extra,
    });
  }

  function send(code, down, repeat = false) {
    const h = heap32(), head = Atomics.load(h, base);
    if ((head - Atomics.load(h, base + 1) >>> 0) >= 1024) return;
    h[base + 8 + (head & 1023)] = code | (down << 8) | (repeat << 9);
    Atomics.store(h, base, head + 1);
    if (down) held.add(code);
    else held.delete(code);
  }
  const focusCanvas = () => { try { canvas.focus({ preventScroll: true }); } catch { try { canvas.focus(); } catch {} } };
  const pointerLockEl = () => document.pointerLockElement || document.webkitPointerLockElement || null;
  let wasLocked = false, programmaticExit = false, blurredAt = 0, lastEscAt = 0;
  const exitLock = () => {
    const ex = document.exitPointerLock || document.webkitExitPointerLock;
    if (ex) {
      if (pointerLockEl() === canvas) programmaticExit = true;
      try { Promise.resolve(ex.call(document)).catch(() => {}); } catch {}
    }
  };
  const typing = () => {
    const a = document.activeElement;
    return Boolean(a && (a.tagName === 'INPUT' || a.tagName === 'TEXTAREA' || a.tagName === 'SELECT' || a.isContentEditable));
  };
  const isUiTarget = el => {
    if (document.getElementById('snapDrawer')?.classList.contains('open')) return true;
    if (document.getElementById('rnPadMenu') || document.getElementById('rnPadWizard')) return true;
    if (globalThis.rnFeedback?.isOpen?.()) return true;
    if (!el || el.offsetParent === null) return false;
    return el.id === 'log' || el.tagName === 'INPUT' || el.tagName === 'TEXTAREA' || el.tagName === 'SELECT';
  };
  let lastKeyEvt = null;
  const onKey = type => e => {
    if (e === lastKeyEvt) return;
    lastKeyEvt = e;
    if (e.code === 'F11') return; // handled by page fullscreen toggle
    // Time control (host/win32.c warp): B toggles bullet time (the whole game at 0.3x), N fast-forward (2x, long drives).
    // Neither key is bound by the game (MANUAL.pdf p. 6-7, keyboard/mouse controls), so the page keeps them.
    const warp = { KeyB: ['bullet', 19661], KeyN: ['ffwd', 131072] }[e.code];
    if (warp && M._rn_timewarp) {
      if (type !== 'keydown' || e.metaKey || e.repeat || (!pointerLockEl() && isUiTarget(document.activeElement))) return;
      e.preventDefault();
      const root = document.documentElement, on = !root.classList.contains(warp[0]);
      root.classList.remove('bullet', 'ffwd');
      M._rn_timewarp(on ? warp[1] : 65536);
      if (on) root.classList.add(warp[0]);
      return;
    }
    if (!e.metaKey && !e.ctrlKey && !e.altKey && !e.shiftKey && /^(F5|F6|F8|F9|F10)$/.test(e.code)) return; // shell hotkeys (Save/Load/Rewind/Diag)
    const key = DIK[e.code];
    if (!key) return;
    const tDom = feelOn ? performance.now() : 0;
    const down = type === 'keydown';
    // Always honor keyup for any held key (even if Meta/Cmd was pressed mid-hold) so keys never stick.
    if (!down) {
      if (held.has(key)) { e.preventDefault(); send(key, false, false); feelRec('keyup', tDom, e.timeStamp, { code: e.code, dik: key }); }
      return;
    }
    if (e.metaKey) return;
    if (globalThis.rnFeedback?.isOpen?.() || typing() || (!pointerLockEl() && isUiTarget(document.activeElement))) return;
    if (key === 0x01 && !e.repeat) lastEscAt = performance.now();
    e.preventDefault();
    send(key, true, e.repeat);
    if (!e.repeat) feelRec('keydown', tDom, e.timeStamp, { code: e.code, dik: key });
  };
  for (const type of ['keydown', 'keyup']) {
    const fn = onKey(type);
    canvas.addEventListener(type, fn);
    addEventListener(type, fn);
  }
  // Focus loss (window/canvas blur, tab hidden, pointer lock lost) releases every held key and button, so none stays stuck down.
  let fx = 0, fy = 0, lastClientX = null, lastClientY = null, lockedAt = 0;
  const releaseAll = () => {
    for (const code of [...held]) send(code, false);
    fx = fy = 0; lastClientX = lastClientY = null;
  };
  canvas.addEventListener('blur', releaseAll);
  addEventListener('blur', () => { blurredAt = performance.now(); releaseAll(); });
  document.addEventListener('visibilitychange', () => { if (document.hidden) releaseAll(); });
  const onPointerLockChange = () => {
    const locked = pointerLockEl() === canvas;
    const prevLocked = wasLocked;
    wasLocked = locked;
    const prog = programmaticExit;
    programmaticExit = false;
    canvas.classList.toggle('locked', locked);
    lastClientX = lastClientY = null; fx = fy = 0;
    if (locked) { lockedAt = performance.now(); focusCanvas(); }
    else {
      releaseAll();
      // In windowed Chrome/Safari (and Safari fullscreen), pressing Escape during Pointer Lock is swallowed by the browser
      // to exit Pointer Lock without firing keydown. Synthesize a clean DIK_ESCAPE pulse so one Esc pauses the game.
      if (prevLocked && !prog && isExclusive()) {
        setTimeout(() => {
          const now = performance.now();
          if (!pointerLockEl() && isExclusive() && !document.hidden && document.hasFocus() &&
              now - blurredAt > 120 && now - lastEscAt > 120) {
            lastEscAt = now;
            send(0x01, true, false);
            setTimeout(() => send(0x01, false, false), 60);
          }
        }, 16);
      }
    }
  };
  document.addEventListener('pointerlockchange', onPointerLockChange);
  document.addEventListener('webkitpointerlockchange', onPointerLockChange);
  // lockFails counts lock requests in a row that ended in an error: where Pointer Lock never works, capture clicks
  // stop being swallowed (see mousedown) so the mouse still fires.
  let lockFails = 0;
  const onLockError = () => { canvas.classList.remove('locked'); lockFails++; };
  document.addEventListener('pointerlockerror', onLockError);
  document.addEventListener('webkitpointerlockerror', onLockError);
  document.addEventListener('pointerlockchange', () => { if (pointerLockEl() === canvas) lockFails = 0; });

  function requestLock() {
    const req = canvas.requestPointerLock || canvas.webkitRequestPointerLock;
    if (!req || pointerLockEl()) return;
    try {
      const p = req.call(canvas, { unadjustedMovement: true });
      if (p && typeof p.catch === 'function') {
        // A browser that refuses the option gets a plain request. One that refuses the lock itself (Chrome right after Esc) does
        // not: the second refusal made two lockFails of one click, and the next click fired a shot instead of capturing.
        p.catch(e => { if (!/^(NotAllowed|Security)Error$/.test(e?.name)) try { Promise.resolve(req.call(canvas)).catch(() => {}); } catch {} });
      }
    } catch {
      try { Promise.resolve(req.call(canvas)).catch(() => {}); } catch {}
    }
  }

  const button = e => 0x80000000 | ([0, 2, 1][e.button] ?? e.button);
  canvas.addEventListener('mousedown', e => {
    const tDom = feelOn ? performance.now() : 0;
    if (e.button === 1 || e.button === 3 || e.button === 4) e.preventDefault();
    if (!globalThis.rnFeedback?.isOpen?.()) focusCanvas();
    // A left click that takes the mouse back (first click, after Esc/pause, alt-tab) only captures it, as on Windows where
    // the game never lost the mouse: sending it too fired a shot or threw a punch on every resume. Right/middle still pass,
    // so holding aim through the capture aims.
    if (isExclusive() && !pointerLockEl()) {
      requestLock();
      if (e.button === 0 && (canvas.requestPointerLock || canvas.webkitRequestPointerLock) && lockFails < 2) {
        feelRec('capture', tDom, e.timeStamp, { btn: e.button });
        return;
      }
    }
    send(button(e), true);
    feelRec('mousedown', tDom, e.timeStamp, { btn: e.button });
  });
  canvas.addEventListener('auxclick', e => { if (e.button === 1 || e.button === 3 || e.button === 4) e.preventDefault(); });
  addEventListener('mouseup', e => {
    const tDom = feelOn ? performance.now() : 0;
    if (held.has(button(e))) { send(button(e), false); feelRec('mouseup', tDom, e.timeStamp, { btn: e.button }); }
  });
  canvas.addEventListener('contextmenu', e => e.preventDefault());
  canvas.addEventListener('mouseleave', () => { lastClientX = lastClientY = null; });
  // movementX/Y are fractional on scaled displays (Chrome, Safari): Atomics.add on an Int32Array truncates each event,
  // so slow mouse look lost every sub-count move. The remainder is carried to the next event.
  // Listen on both canvas (handles direct/non-bubbling events) and document (handles locked pointer moves), deduped.
  let lastMoveEvt = null, sawRawMove = false;
  const onMouseMove = e => {
    if (e === lastMoveEvt || (e.pointerType && e.pointerType !== 'mouse')) return;
    if (e.type === 'pointerrawupdate') sawRawMove = true;
    else if (sawRawMove && e.isTrusted) return;
    const locked = pointerLockEl() === canvas;
    if (!locked && e.target !== canvas && e.currentTarget !== canvas) return;
    lastMoveEvt = e;
    const tDom = feelOn ? performance.now() : 0;
    const h = heap32();
    let dx = e.movementX ?? e.webkitMovementX ?? 0;
    let dy = e.movementY ?? e.webkitMovementY ?? 0;
    // Desktop Safari reports movementX/Y == 0 while unlocked: derive client deltas for menu navigation.
    if (!locked && dx === 0 && dy === 0 && Number.isFinite(e.clientX) && Number.isFinite(e.clientY)) {
      if (lastClientX !== null && lastClientY !== null) {
        dx = e.clientX - lastClientX;
        dy = e.clientY - lastClientY;
      }
    }
    if (!locked && Number.isFinite(e.clientX) && Number.isFinite(e.clientY)) {
      lastClientX = e.clientX; lastClientY = e.clientY;
    }
    // Suppress single-event cursor-center warp spikes immediately after acquiring Pointer Lock.
    if (locked && lockedAt && performance.now() - lockedAt < 60 && (Math.abs(dx) > 400 || Math.abs(dy) > 400)) {
      dx = 0; dy = 0;
    }
    if (Number.isFinite(dx)) fx += dx;
    if (Number.isFinite(dy)) fy += dy;
    const ix = Math.trunc(fx), iy = Math.trunc(fy);
    fx -= ix; fy -= iy;
    if (ix) Atomics.add(h, base + 2, ix);
    if (iy) Atomics.add(h, base + 3, iy);
    if (ix || iy) feelRec(e.type, tDom, e.timeStamp, { dx: ix, dy: iy, movX: e.movementX ?? null, movY: e.movementY ?? null, cx: e.clientX, cy: e.clientY });
    if (!locked) {
      const r = canvas.getBoundingClientRect();
      if (r.width > 0 && r.height > 0) {
        const gw = canvas.dataset?.gameW ? +canvas.dataset.gameW : canvas.width;
        const gh = canvas.dataset?.gameH ? +canvas.dataset.gameH : canvas.height;
        Atomics.store(h, base + 7, Math.round(16 * gh * (e.clientY - r.top) / r.height));
        Atomics.store(h, base + 6, 1 + Math.round(16 * gw * (e.clientX - r.left) / r.width));
      }
    } else if (!Atomics.load(h, base + 5)) {
      exitLock();
    }
  };
  // Prefer pointerrawupdate on Chrome (OS-rate, bypasses rAF alignment ~8 ms latency) while keeping mousemove as fallback
  // for Safari/Firefox and synthetic test events; once trusted pointerrawupdate fires, trusted mousemove is ignored.
  if ('onpointerrawupdate' in globalThis) {
    canvas.addEventListener('pointerrawupdate', onMouseMove);
    document.addEventListener('pointerrawupdate', onMouseMove);
  }
  canvas.addEventListener('mousemove', onMouseMove);
  document.addEventListener('mousemove', onMouseMove);
  // Wheel -> DirectInput notches (lZ += 120 each; Mafia II cycles weapons per notch). Trackpads and macOS smooth-scroll
  // mice send dozens of small events per flick, and each used to be a full notch, so one flick skipped through the whole
  // weapon list. Now the first event of a gesture is one notch at once (a physical click never feels late) and the rest
  // of the gesture adds a notch per 100 px, the size of one Windows wheel detent in Chrome.
  let wheelAcc = 0, wheelAt = -1e9;
  canvas.addEventListener('wheel', e => {
    e.preventDefault();
    const raw = Number.isFinite(e.deltaY) ? e.deltaY : 0;
    if (!raw) return;
    const px = e.deltaMode === 1 ? raw * 33 : e.deltaMode === 2 ? raw * 800 : raw;
    const t = e.timeStamp || performance.now();
    let notches = 0;
    if (t - wheelAt > 200 || Math.sign(px) !== Math.sign(wheelAcc || px)) { notches = Math.sign(px); wheelAcc = 0; }
    else {
      wheelAcc += px;
      notches = Math.trunc(wheelAcc / 100);
      wheelAcc -= notches * 100;
    }
    wheelAt = t;
    if (notches) Atomics.add(heap32(), base + 4, -120 * notches);
  }, { passive: false });

  // ---- W3C Gamepad API + SDL/Chromium DB + WebHID -> XInput1_3 shared slots + dual-rumble haptics --------------
  const db = globalThis.rnGamepadDB || null;
  const ui = globalThis.rnGamepadUI || null;
  let customMaps = ui ? ui.loadCustomMaps() : {};
  const hidMgr = ui ? ui.createHidManager(report) : null;
  const gpState = Array.from({ length: GP_MAX }, () => ({
    connected: false, gpIndex: -1, hidKey: '', id: '', key: '',
    w2: 0, w3: 0, w4: 0, prevBtns: 0,
    rumbleLeft: 0, rumbleRight: 0, lastRumbleAt: 0,
  }));
  let fastPollTimer = 0;

  const stopRumble = (gp, st) => {
    if (!st.rumbleLeft && !st.rumbleRight) return;
    st.rumbleLeft = 0; st.rumbleRight = 0; st.lastRumbleAt = 0;
    if (st.key) hidMgr?.sendRumble(st.key, 0, 0);
    const act = gp?.vibrationActuator;
    if (act) {
      try {
        if (typeof act.reset === 'function') Promise.resolve(act.reset()).catch(() => {});
        else if (typeof act.playEffect === 'function')
          Promise.resolve(act.playEffect('dual-rumble', { startDelay: 0, duration: 1, weakMagnitude: 0, strongMagnitude: 0 })).catch(() => {});
      } catch {}
    }
    const hap = gp?.hapticActuators?.[0];
    if (hap && typeof hap.pulse === 'function') {
      try { Promise.resolve(hap.pulse(0, 1)).catch(() => {}); } catch {}
    }
  };

  function writeSlot(h, g, conn, w2, w3, w4) {
    const s = Atomics.load(h, g + 1);
    Atomics.store(h, g + 1, s + 1);
    Atomics.store(h, g + 2, w2);
    Atomics.store(h, g + 3, w3);
    Atomics.store(h, g + 4, w4);
    Atomics.store(h, g + 0, conn ? 1 : 0);
    Atomics.store(h, g + 1, s + 2);
  }

  function readLivePads() {
    const w3cByIdx = new Map();
    if (typeof navigator !== 'undefined' && typeof navigator.getGamepads === 'function') {
      let raw = null;
      try { raw = navigator.getGamepads(); } catch {}
      if (raw) {
        for (let i = 0; i < raw.length; i++) {
          const p = raw[i];
          if (p && p.connected && ((p.buttons?.length || 0) > 0 || (p.axes?.length || 0) > 0)) {
            w3cByIdx.set(p.index, p);
          }
        }
      }
    }
    // Also expose WebHID-only pads if not already seen via W3C Gamepad API.
    const hidOnly = [];
    if (hidMgr && db) {
      const seenKeys = new Set([...w3cByIdx.values()].map(p => db.parseGamepadId(p.id).key));
      for (const [k, ent] of hidMgr.devices) {
        if (ent.snap && !seenKeys.has(k)) hidOnly.push({ hidKey: k, ent });
      }
    }
    return { w3cByIdx, hidOnly };
  }

  function pollGamepads() {
    const { w3cByIdx, hidOnly } = readLivePads();
    const usedIdx = new Set(), usedHid = new Set();
    const slotSrc = new Array(GP_MAX).fill(null);

    // 1. Preserve existing slot assignments across hot-plug/unplug of other controllers.
    for (let slot = 0; slot < GP_MAX; slot++) {
      const st = gpState[slot];
      if (!st.connected) continue;
      if (st.gpIndex >= 0 && w3cByIdx.has(st.gpIndex)) {
        slotSrc[slot] = { kind: 'w3c', gp: w3cByIdx.get(st.gpIndex) };
        usedIdx.add(st.gpIndex);
      } else if (st.hidKey && hidMgr?.devices.get(st.hidKey)?.snap) {
        slotSrc[slot] = { kind: 'hid', hidKey: st.hidKey, ent: hidMgr.devices.get(st.hidKey) };
        usedHid.add(st.hidKey);
      }
    }
    // 2. Assign newly connected pads to the lowest free slot.
    const pending = [];
    for (const [idx, gp] of w3cByIdx) if (!usedIdx.has(idx)) pending.push({ kind: 'w3c', gp });
    for (const h of hidOnly) if (!usedHid.has(h.hidKey)) pending.push({ kind: 'hid', ...h });
    for (let slot = 0; slot < GP_MAX && pending.length; slot++) {
      if (!slotSrc[slot]) slotSrc[slot] = pending.shift();
    }

    const h = heap32(), now = performance.now(), hidden = Boolean(document.hidden);
    let anyConnected = false;

    for (let slot = 0; slot < GP_MAX; slot++) {
      const src = slotSrc[slot], st = gpState[slot], g = base + GP_BASE + slot * GP_STRIDE;
      if (!src) {
        if (st.connected) {
          stopRumble(null, st);
          writeSlot(h, g, false, 0, 0, 0);
          const oldName = st.id || `Slot ${slot + 1}`;
          st.connected = false; st.gpIndex = -1; st.hidKey = ''; st.id = ''; st.key = '';
          st.w2 = st.w3 = st.w4 = st.prevBtns = 0;
          report?.(`input: gamepad ${slot} disconnected (${oldName})`);
          globalThis.rnShell?.toast?.(`Controller disconnected`);
          opts.onPadChange?.();
        }
        continue;
      }
      const quiet = hidden || Boolean(globalThis.rnBook?.isOpen() || globalThis.rnFeedback?.isOpen?.() || document.getElementById('rnPadWizard'));   // modals own the pad while open

      anyConnected = true;
      let mapped;
      if (src.kind === 'w3c') {
        mapped = db ? db.mapGamepadToXInput(src.gp, customMaps, { neutral: quiet })
                    : { words: packGamepad(src.gp, quiet), buttons: 0, lt: 0, rt: 0, info: { name: src.gp.id, key: src.gp.id }, known: true, profileName: src.gp.mapping || 'raw' };
      } else {
        const res = db.hidSnapToXInput(quiet ? null : src.ent.snap);
        mapped = { ...res, info: { name: src.ent.name, key: src.hidKey }, known: true, profileName: 'WebHID' };
      }

      const [w2, w3, w4] = mapped.words;
      const gpObj = src.kind === 'w3c' ? src.gp : null;
      const btnMask = w2 & 0xffff;
      if (!quiet && opts.onPadActivate && (btnMask & ~st.prevBtns & 0xf030)) {
        opts.onPadActivate();
      }
      st.prevBtns = btnMask;

      // Opt-in WebHID gyro aim while aiming (LT > 30): mix smooth angular velocity into mouse look counts.
      if (!quiet && hidMgr?.cfg?.gyroAim && ((w2 >>> 16) & 0xff) > 30) {
        const [gx, gy] = hidMgr.consumeGyroDelta(mapped.info.key);
        const ix = Math.round(gx * 22), iy = Math.round(gy * 22);
        if (ix) Atomics.add(h, base + 2, ix);
        if (iy) Atomics.add(h, base + 3, iy);
      } else if (hidMgr?.cfg?.gyroAim) {
        hidMgr.consumeGyroDelta(mapped.info.key);
      }

      const changed = !st.connected || w2 !== st.w2 || w3 !== st.w3 || w4 !== st.w4;
      if (changed) {
        writeSlot(h, g, true, w2, w3, w4);
        if (!st.connected) {
          const idLabel = gpObj ? gpObj.id : src.ent.name;
          report?.(`input: gamepad ${slot} connected (${mapped.profileName}): ${idLabel}`);
          const rawName = mapped.info?.name || '';
          const label = (!rawName || /^(wireless controller|controller|gamepad|usb gamepad|generic.*joystick)$/i.test(rawName))
            ? (mapped.profileName || rawName || 'Controller')
            : rawName;
          const toastMsg = mapped.known
            ? `Controller connected: ${label}`
            : `Controller connected: ${label} · F4 to remap`;
          if (!gpObj?.touch) globalThis.rnShell?.toast?.(toastMsg, mapped.known ? 2800 : 4500);
          opts.onPadChange?.();
        }
        st.connected = true;
        st.gpIndex = gpObj ? gpObj.index : -1;
        st.hidKey = src.kind === 'hid' ? src.hidKey : '';
        st.id = gpObj ? gpObj.id : src.ent.name;
        st.key = mapped.info?.key || '';
        st.w2 = w2; st.w3 = w3; st.w4 = w4;
      }

      // Rumble + DualSense/DS4 live engine telemetry (adaptive triggers + wanted/health lightbar).
      if (hidden) { stopRumble(gpObj, st); continue; }
      const rPacked = Atomics.load(h, g + 5) >>> 0;
      const left = rPacked & 0xffff, right = (rPacked >>> 16) & 0xffff;
      const hasHid = Boolean(hidMgr && (hidMgr.devices.has(st.key) || hidMgr.devices.size > 0));
      const telem = hasHid ? hidMgr.readGameTelemetry(M) : null;
      if (telem) telem.lt = (w2 >>> 16) & 0xff;
      if (!left && !right) {
        stopRumble(gpObj, st);
        if (telem) hidMgr.sendRumble(st.key, 0, 0, telem);
      } else {
        const started = !st.rumbleLeft && !st.rumbleRight;
        const delta = Math.abs(left - st.rumbleLeft) >= 1024 || Math.abs(right - st.rumbleRight) >= 1024;
        const due = (started || (delta && now - st.lastRumbleAt >= 40) || now - st.lastRumbleAt >= 180);
        if (due) {
          st.rumbleLeft = left; st.rumbleRight = right; st.lastRumbleAt = now;
          const act = gpObj?.vibrationActuator;
          let pulsed = false;
          if (act && typeof act.playEffect === 'function') {
            pulsed = true;
            try {
              Promise.resolve(act.playEffect('dual-rumble', {
                startDelay: 0, duration: 250,
                weakMagnitude: right / 65535, strongMagnitude: left / 65535,
              })).catch(() => {});
            } catch {}
          } else if (gpObj?.hapticActuators?.[0]?.pulse) {
            pulsed = true;
            const mag = Math.max(left, right) / 65535;
            try { Promise.resolve(gpObj.hapticActuators[0].pulse(mag, 200)).catch(() => {}); } catch {}
          }
          const hidSent = hidMgr?.sendRumble(st.key, left, right, telem || {}) || false;
          if (started) report?.(`input: gamepad ${slot} rumble L=${left} R=${right} (${pulsed ? 'w3c' : hidSent ? 'hid' : 'noop'})`);
        }
      }
    }

    // Poll at 125 Hz while a controller is active so input updates aren't gated solely by rAF.
    if (anyConnected && !fastPollTimer) {
      fastPollTimer = setInterval(pollGamepads, 8);
    } else if (!anyConnected && fastPollTimer) {
      clearInterval(fastPollTimer);
      fastPollTimer = 0;
    }
  }

  function openRemap() {
    if (!ui) return;
    ui.openRemapWizard(() => {
      const pads = typeof navigator !== 'undefined' && navigator.getGamepads ? navigator.getGamepads() : [];
      for (let i = 0; i < (pads?.length || 0); i++) if (pads[i]?.connected) return pads[i];
      return null;
    }, all => { customMaps = all; });
  }

  function getPadStatus() {
    return gpState.map((st, i) => ({
      slot: i, connected: st.connected, id: st.id, key: st.key,
      rumbleLeft: st.rumbleLeft, rumbleRight: st.rumbleRight,
      hidAttached: Boolean(st.key && hidMgr?.devices.has(st.key)),
    }));
  }

  addEventListener('keydown', e => {
    if (e.code === 'F4' && !e.repeat && !e.metaKey && !e.ctrlKey && !e.altKey) {
      e.preventDefault();
      openRemap();
    }
  });
  if (typeof navigator !== 'undefined' && typeof navigator.getGamepads === 'function') {
    addEventListener('gamepadconnected', pollGamepads);
    addEventListener('gamepaddisconnected', pollGamepads);
  }
  if (typeof requestAnimationFrame === 'function') {
    (function frameLoop() {
      // Release pointer lock immediately when the game drops DISCL_EXCLUSIVE (e.g. pause menu via Escape).
      if (pointerLockEl() === canvas && !isExclusive()) exitLock();
      pollGamepads();
      requestAnimationFrame(frameLoop);
    })();
  }

  // The game's menus know a mouse, not a finger. Their arrow goes by counts, one pixel of the game's picture each, and stops at its
  // edges; a move on both axes at once counts twice (measured on the arrow in guest memory: 40,0 moves 40,0 and 10,10 moves 20,20). So a finger
  // sends the arrow home to the corner and from there to its place. Every step waits until the game has taken the one before and shown a frame
  // (up to 1.5 s: a menu that stood still 507 ms on an iPhone lost one press in three at 250 ms).
  const step = async () => {
    const h = heap32(), end = performance.now() + 1500, tick = () => new Promise(r => setTimeout(r, 4));
    while ((Atomics.load(h, base + 2) || Atomics.load(h, base + 3) || Atomics.load(h, base) !== Atomics.load(h, base + 1)) && performance.now() < end) await tick();
    for (const n = globalThis.RN_PACE?.n ?? 0; (globalThis.RN_PACE?.n ?? 0) === n && performance.now() < end;) await tick();
  };
  const move = (x, y) => { const h = heap32(); if (x) Atomics.add(h, base + 2, x); if (y) Atomics.add(h, base + 3, y); };
  const finger = {
    async point(clientX, clientY) {
      const r = canvas.getBoundingClientRect(), at = (v, from, size, px) => Math.max(1, Math.min(px / 2 - 1, Math.round((v - from) / size * px / 2)));
      if (!r.width || !r.height) return;
      move(-8000, -8000); await step();
      move(at(clientX, r.left, r.width, +canvas.dataset?.gameW || canvas.width), at(clientY, r.top, r.height, +canvas.dataset?.gameH || canvas.height)); await step();
    },
    async button(down) { send(0x80000000, down); await step(); },
    async key(dik) { send(dik, true); await step(); send(dik, false); await step(); },
    async slide(px, py = 0) {
      const r = canvas.getBoundingClientRect();
      const dx = Math.round(px / (r.width || 1) * (+canvas.dataset?.gameW || canvas.width));
      const dy = py ? Math.round(py / (r.height || 1) * (+canvas.dataset?.gameH || canvas.height)) : 0;
      move(dx, dy); await step();
    },
    wheel(notches) { Atomics.add(heap32(), base + 4, 120 * notches); },
  };

  if (!globalThis.rnFeedback?.isOpen?.()) focusCanvas();
  const ctl = {
    isExclusive, finger, requestLock, exitLock, releaseAll, pollGamepads, openRemap, getPadStatus, hidMgr,
    requestHid: () => hidMgr ? hidMgr.requestDeviceFromGesture() : Promise.resolve(0),
  };
  globalThis.rnPadCtl = ctl;
  return ctl;
}
globalThis.startInput = startInput;
globalThis.rnPackGamepad = packGamepad;
