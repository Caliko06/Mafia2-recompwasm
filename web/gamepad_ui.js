// In-game "press the button shown" gamepad remapper + optional WebHID driver (rumble fallback,
// DualSense lightbar/adaptive triggers, and opt-in gyro aim on natural user gesture).
'use strict';
(function () {
  const STORAGE_KEY = 'mafia2_pad_maps_v1';

  function loadCustomMaps() {
    try { return JSON.parse(localStorage.getItem(STORAGE_KEY) || '{}') || {}; }
    catch { return {}; }
  }
  function saveCustomMap(key, profile) {
    const all = loadCustomMaps();
    all[key] = profile;
    try { localStorage.setItem(STORAGE_KEY, JSON.stringify(all)); } catch {}
    return all;
  }
  function deleteCustomMap(key) {
    const all = loadCustomMaps();
    delete all[key];
    try { localStorage.setItem(STORAGE_KEY, JSON.stringify(all)); } catch {}
    return all;
  }

  // ---- WebHID device manager (only requests permission from explicit user gesture) ----
  const HID_FILTERS = [
    { vendorId: 0x054c, productId: 0x0ce6 }, // DualSense
    { vendorId: 0x054c, productId: 0x0df2 }, // DualSense Edge
    { vendorId: 0x054c, productId: 0x05c4 }, // DualShock 4 v1
    { vendorId: 0x054c, productId: 0x09cc }, // DualShock 4 v2
    { vendorId: 0x054c, productId: 0x0ba0 }, // DS4 USB Adapter
    { vendorId: 0x057e, productId: 0x2009 }, // Switch Pro
    { usagePage: 0x01, usage: 0x05 },        // Generic HID Gamepad
    { usagePage: 0x01, usage: 0x04 },        // Generic HID Joystick
  ];

  function createHidManager(onLog) {
    const devices = new Map(); // key "vid:pid" -> { dev, vid, pid, snap, lastAt, isBt, seq, ... }
    const cfg = { gyroAim: false, lightbar: true, adaptiveTriggers: true };
    let switchSeq = 0;

    const hex4 = n => Number(n || 0).toString(16).padStart(4, '0').toLowerCase();
    async function attach(dev) {
      if (!dev) return null;
      const vid = hex4(dev.vendorId), pid = hex4(dev.productId), key = `${vid}:${pid}`;
      if (devices.has(key) && devices.get(key).dev === dev) return devices.get(key);
      try { if (!dev.opened) await dev.open(); } catch (e) { onLog?.(`hid: open ${key} failed: ${e.message}`); return null; }
      // Heuristic: USB DualSense/DS4 input report 0x01 is 63 bytes; BT is report 0x31 / 0x11 (77 bytes).
      const isBt = Boolean(dev.collections?.some(c => c.inputReports?.some(r => r.reportId === 0x31 || r.reportId === 0x11)));
      const entry = {
        dev, vid, pid, key, isBt,
        name: dev.productName || `HID ${key}`,
        snap: null, lastAt: 0, lastRumbleAt: 0, left: 0, right: 0,
        gyroPitch: 0, gyroYaw: 0, lastReportAt: 0,
      };
      dev.addEventListener('inputreport', ev => {
        const bytes = new Uint8Array(ev.data.buffer, ev.data.byteOffset, ev.data.byteLength);
        const snap = globalThis.rnGamepadDB?.decodeRawHidReport(vid, pid, ev.reportId, bytes);
        if (!snap) return;
        const now = performance.now();
        if (snap.gyro && entry.lastReportAt > 0) {
          const dt = Math.min(0.05, (now - entry.lastReportAt) / 1000);
          // DualSense / DS4 gyro raw LSB ~ 1/1024 deg/s scale -> convert to normalized look delta while LT held
          entry.gyroPitch += snap.gyro[0] * dt * 0.00025;
          entry.gyroYaw += snap.gyro[1] * dt * 0.00025;
        }
        entry.lastReportAt = now;
        entry.snap = snap;
        entry.lastAt = now;
      });
      devices.set(key, entry);
      onLog?.(`hid: attached ${entry.name} (${key}${isBt ? ' BT' : ' USB'})`);
      globalThis.rnShell?.toast?.(`Enhanced HID: ${entry.name}`);
      return entry;
    }

    async function reconnectGranted() {
      if (typeof navigator === 'undefined' || !navigator.hid) return 0;
      try {
        const list = await navigator.hid.getDevices();
        for (const d of list) await attach(d);
        return list.length;
      } catch { return 0; }
    }

    async function requestDeviceFromGesture() {
      if (typeof navigator === 'undefined' || !navigator.hid) {
        globalThis.rnShell?.toast?.('WebHID is not supported in this browser (using W3C Gamepad)');
        return 0;
      }
      try {
        const picked = await navigator.hid.requestDevice({ filters: HID_FILTERS });
        for (const d of picked) await attach(d);
        return picked.length;
      } catch (e) {
        onLog?.(`hid: request cancelled (${e.message})`);
        return 0;
      }
    }

    function sendRumble(key, left16, right16, ctx = {}) {
      const entry = devices.get(key) || [...devices.values()][0];
      if (!entry) return false;
      const now = performance.now();
      const modeSig = `${ctx.inCar ? 1 : 0}:${ctx.wanted ? 1 : 0}:${ctx.lowHealth ? 1 : 0}:${Math.round((ctx.speedKmh || 0) / 15)}`;
      const changed = Math.abs(left16 - entry.left) >= 1024 || Math.abs(right16 - entry.right) >= 1024 ||
                      ((left16 === 0 && right16 === 0) !== (entry.left === 0 && entry.right === 0)) ||
                      modeSig !== entry.modeSig;
      if (!changed && !ctx.wanted && !ctx.lowHealth && now - entry.lastRumbleAt < 120) return true;
      if (!changed && now - entry.lastRumbleAt < 90) return true;
      entry.left = left16; entry.right = right16; entry.lastRumbleAt = now; entry.modeSig = modeSig;
      const strong = (left16 >> 8) & 0xff, weak = (right16 >> 8) & 0xff;
      try {
        const out = globalThis.rnGamepadDB?.buildHidOutputReport(entry.key, left16, right16, { ...ctx, isBt: entry.isBt }, cfg, now);
        if (out) {
          entry.lastOutReport = out.data;
          if (entry.dev?.opened && !entry.isBt) Promise.resolve(entry.dev.sendReport(out.reportId, out.data)).catch(() => {});
          return Boolean(entry.dev?.opened);
        }
        if (entry.key === '057e:2009' && entry.dev?.opened) {
          // Switch Pro rumble-only report 0x10 (9 bytes)
          const buf = new Uint8Array(9);
          buf[0] = (switchSeq++) & 0x0f;
          const onL = strong > 20, onR = weak > 20;
          buf[1] = onL ? 0x28 : 0x00; buf[2] = onL ? 0x88 : 0x01; buf[3] = onL ? Math.min(0x70, 0x40 + (strong >> 3)) : 0x40; buf[4] = onL ? 0x72 : 0x40;
          buf[5] = onR ? 0x28 : 0x00; buf[6] = onR ? 0x88 : 0x01; buf[7] = onR ? Math.min(0x70, 0x40 + (weak >> 3)) : 0x40; buf[8] = onR ? 0x72 : 0x40;
          entry.lastOutReport = buf;
          Promise.resolve(entry.dev.sendReport(0x10, buf)).catch(() => {});
          return true;
        }
      } catch {}
      return false;
    }

    // Read-only Mafia II guest telemetry (addresses verified from GOG mafia2.exe):
    // C_Game [0x1ab2838]+0x8c (inMission), [0x1abfe14]+0x118 (C_Player2*), [player+0x44] (C_Car* owner),
    // [car+0x294]*3.6 (km/h), [[player+0xa4]]+0xd0/+0xd4 (HP/HPMax), [[0x1ab5a2c]+0x24]+0x21 (wanted HUD visible).
    function readGameTelemetry(M) {
      const buf = M?.wasmMemory?.buffer || M?.HEAPU8?.buffer;
      if (!buf) return { inMission: false, inCar: false, speedKmh: 0, wanted: false, lowHealth: false };
      const sz = buf.byteLength;
      const u32 = new Uint32Array(buf), f32 = new Float32Array(buf), u8 = new Uint8Array(buf);
      const rd32 = a => (a >= 0x10000 && a + 4 <= sz && (a & 3) === 0) ? u32[a >>> 2] : 0;
      const rdf32 = a => (a >= 0x10000 && a + 4 <= sz && (a & 3) === 0) ? f32[a >>> 2] : 0;
      const cg = rd32(0x1ab2838);
      const inMission = Boolean(cg && rd32(cg + 0x8c) === 1);
      if (!inMission) return { inMission: false, inCar: false, speedKmh: 0, wanted: false, lowHealth: false };
      const pmgr = rd32(0x1abfe14);
      const player = pmgr ? rd32(pmgr + 0x118) : 0;
      const owner = (player && player + 0x68 <= sz && u8[player + 0x1c] === 0x10) ? rd32(player + 0x64) : 0;
      const inCar = Boolean(owner && owner + 0x298 <= sz && u8[owner + 0x1c] === 0x12);
      const speedKmh = inCar ? Math.abs(rdf32(owner + 0x294)) * 3.6 : 0;
      const hwrap = player ? rd32(player + 0xa4) : 0;
      const hobj = hwrap ? rd32(hwrap) : 0;
      const hpOk = hobj && hobj + 0xd8 <= sz;
      const hp = hpOk ? rdf32(hobj + 0xd0) : 0;
      const hpMax = hpOk ? (u8[hobj + 0x1c] === 0x10 ? rdf32(0x1ab4bb0) : rdf32(hobj + 0xd4)) : 0;
      const lowHealth = hpMax > 0 && hp > 0 && (hp / hpMax) < 0.32;
      const hud = rd32(0x1ab5a2c);
      const hwant = hud ? rd32(hud + 0x24) : 0;
      const wanted = Boolean(hwant && hwant + 0x22 <= sz && u8[hwant + 0x21] !== 0);
      return { inMission, inCar, speedKmh: Number.isFinite(speedKmh) ? speedKmh : 0, wanted, lowHealth };
    }

    function consumeGyroDelta(key) {
      const entry = devices.get(key) || [...devices.values()][0];
      if (!entry || !cfg.gyroAim) return [0, 0];
      const dx = entry.gyroYaw, dy = entry.gyroPitch;
      entry.gyroYaw = 0; entry.gyroPitch = 0;
      return [dx, dy];
    }

    if (typeof navigator !== 'undefined' && navigator.hid) {
      navigator.hid.addEventListener('disconnect', ev => {
        const key = `${hex4(ev.device?.vendorId)}:${hex4(ev.device?.productId)}`;
        if (devices.delete(key)) onLog?.(`hid: disconnected ${key}`);
      });
      reconnectGranted();
    }

    return { devices, cfg, requestDeviceFromGesture, reconnectGranted, sendRumble, consumeGyroDelta, readGameTelemetry };
  }

  // ---- In-game "Press the button shown" Remap Modal + Pad Status Panel ----
  const REMAP_STEPS = [
    { key: 'a', kind: 'btn', label: 'A / Cross (Accept / Sprint)' },
    { key: 'b', kind: 'btn', label: 'B / Circle (Back / Crouch / Cover)' },
    { key: 'x', kind: 'btn', label: 'X / Square (Interact / Reload)' },
    { key: 'y', kind: 'btn', label: 'Y / Triangle (Enter Car / Melee)' },
    { key: 'lb', kind: 'btn', label: 'LB / L1 (Weapon Wheel / Handbrake)' },
    { key: 'rb', kind: 'btn', label: 'RB / R1 (Cover / Horn)' },
    { key: 'lt', kind: 'trig', label: 'LT / L2 (Aim / Brake)' },
    { key: 'rt', kind: 'trig', label: 'RT / R2 (Shoot / Accelerate)' },
    { key: 'start', kind: 'btn', label: 'Start / Options (Pause)' },
    { key: 'back', kind: 'btn', label: 'Back / Share (Map)' },
    { key: 'ls', kind: 'btn', label: 'Left Stick Click (L3)' },
    { key: 'rs', kind: 'btn', label: 'Right Stick Click (R3)' },
    { key: 'dup', kind: 'btn', label: 'D-Pad Up' },
    { key: 'ddown', kind: 'btn', label: 'D-Pad Down' },
    { key: 'dleft', kind: 'btn', label: 'D-Pad Left' },
    { key: 'dright', kind: 'btn', label: 'D-Pad Right' },
    { key: 'lx', kind: 'axis', label: 'Push Left Stick RIGHT' },
    { key: 'ly', kind: 'axis', label: 'Push Left Stick DOWN' },
    { key: 'rx', kind: 'axis', label: 'Push Right Stick RIGHT' },
    { key: 'ry', kind: 'axis', label: 'Push Right Stick DOWN' },
  ];

  function openRemapWizard(getPadFn, onSaved) {
    if (typeof document === 'undefined') return;
    let overlay = document.getElementById('rnPadWizard');
    if (overlay) overlay.remove();
    const gp0 = getPadFn();
    if (!gp0) { globalThis.rnShell?.toast?.('Plug in or press a button on a controller first (on Windows, close Steam Input if captured)'); return; }
    const info = globalThis.rnGamepadDB.parseGamepadId(gp0.id);

    overlay = document.createElement('div');
    overlay.id = 'rnPadWizard';
    Object.assign(overlay.style, {
      position: 'fixed', inset: '0', zIndex: '60', display: 'grid', placeItems: 'center',
      background: 'rgba(0,0,0,0.82)', color: '#ece3d0', fontFamily: 'var(--serif)',
    });
    overlay.innerHTML = `
      <div style="width:min(480px,92vw);padding:24px;background:#100f12;border:1px solid rgba(236,227,208,0.28);text-align:center">
        <div style="font-size:12px;letter-spacing:.18em;text-transform:uppercase;color:#a89f8d;margin-bottom:8px">Controller Setup</div>
        <h2 style="margin:0 0 6px;font-weight:400;font-size:22px">${info.name}</h2>
        <div id="rnWizSub" style="font:11px var(--mono);color:#8b949e;margin-bottom:18px">${info.key}</div>
        <div id="rnWizPrompt" style="font-size:20px;min-height:56px;display:grid;place-items:center;border:1px solid rgba(236,227,208,0.18);padding:14px;margin-bottom:18px;color:#f5d590"></div>
        <div style="display:flex;gap:10px;justify-content:center;flex-wrap:wrap">
          <button id="rnWizSkip" type="button" style="padding:8px 16px;background:transparent;border:1px solid rgba(236,227,208,0.25);color:#ece3d0;cursor:pointer">Skip</button>
          <button id="rnWizReset" type="button" style="padding:8px 16px;background:transparent;border:1px solid rgba(236,227,208,0.25);color:#ece3d0;cursor:pointer">Reset Saved</button>
          <button id="rnWizCancel" type="button" style="padding:8px 16px;background:transparent;border:1px solid #b4463a;color:#f2c6bf;cursor:pointer">Cancel (Esc)</button>
        </div>
      </div>`;
    document.body.appendChild(overlay);

    const promptEl = overlay.querySelector('#rnWizPrompt');
    const result = { name: `${info.name} (Custom)`, btns: {}, axes: {} };
    let step = 0, raf = 0, waitRelease = false, baseAxes = [...(gp0.axes || [])], baseBtns = (gp0.buttons || []).map(b => b.value || (b.pressed ? 1 : 0));

    const close = () => { cancelAnimationFrame(raf); removeEventListener('keydown', onEsc, true); overlay.remove(); };
    const onEsc = e => { if (e.code === 'Escape') { e.preventDefault(); e.stopPropagation(); close(); } };
    addEventListener('keydown', onEsc, true);
    overlay.querySelector('#rnWizCancel').onclick = close;
    overlay.querySelector('#rnWizSkip').onclick = () => { step++; advance(); };
    overlay.querySelector('#rnWizReset').onclick = () => {
      onSaved(deleteCustomMap(info.key), null);
      globalThis.rnShell?.toast?.(`Reset custom mapping for ${info.name}`);
      close();
    };

    function advance() {
      if (step >= REMAP_STEPS.length) {
        const all = saveCustomMap(info.key, result);
        onSaved(all, info);
        globalThis.rnShell?.toast?.(`Saved controller layout for ${info.name}`);
        close();
        return;
      }
      promptEl.textContent = `Press: ${REMAP_STEPS[step].label}`;
      waitRelease = true;
    }
    advance();

    function tick() {
      const gp = getPadFn();
      if (!gp) { raf = requestAnimationFrame(tick); return; }
      const btns = gp.buttons || [], axes = gp.axes || [];
      const curBtns = btns.map(b => (typeof b.value === 'number' ? b.value : (b.pressed ? 1 : 0)));
      const anyPressed = curBtns.some((v, i) => v > 0.5 && baseBtns[i] < 0.5);
      const anyAxisMoved = axes.some((v, i) => Math.abs(v - (baseAxes[i] ?? 0)) > 0.55);
      if (waitRelease) {
        if (!anyPressed && !anyAxisMoved) waitRelease = false;
        raf = requestAnimationFrame(tick);
        return;
      }
      const st = REMAP_STEPS[step];
      let captured = false;
      for (let i = 0; i < curBtns.length && !captured; i++) {
        if (curBtns[i] > 0.5 && (baseBtns[i] ?? 0) < 0.5) {
          if (st.kind === 'axis') continue;
          result.btns[st.key] = i;
          captured = true;
        }
      }
      for (let i = 0; i < axes.length && !captured; i++) {
        const b = baseAxes[i] ?? 0, d = axes[i] - b;
        if (st.kind === 'trig' && Math.abs(d) > 0.55) {
          result.axes[st.key] = b < -0.5 ? { a: i, range: '-1..1' } : { a: i, range: '0..1' };
          captured = true;
        } else if (st.kind === 'axis' && Math.abs(d) > 0.55) {
          result.axes[st.key] = { a: i, invert: d < 0 };
          captured = true;
        } else if (st.kind === 'btn' && Math.abs(d) > 0.55) {
          result.btns[st.key] = { a: i, dir: d > 0 ? 1 : -1 };
          captured = true;
        }
      }
      if (captured) { step++; advance(); }
      raf = requestAnimationFrame(tick);
    }
    raf = requestAnimationFrame(tick);
  }

  globalThis.rnGamepadUI = {
    loadCustomMaps, saveCustomMap, deleteCustomMap, createHidManager, openRemapWizard,
  };
})();
