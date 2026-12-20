// Controller identification, SDL_GameControllerDB / Chromium mappings, raw HID report decoders,
// and W3C Gamepad -> XInput1_3 packing. Dual-loaded by browser (<script>) and Node tests (ESM/CJS).
//
// Mapping data derived from:
//   - SDL_GameControllerDB (https://github.com/mdqinc/SDL_GameControllerDB) — zlib License
//   - Chromium gamepad_standard_mappings_* (device/gamepad/) — BSD-3-Clause License
(function (root, factory) {
  const api = factory();
  if (typeof module === 'object' && module.exports) module.exports = api;
  if (root) root.rnGamepadDB = api;
})(typeof globalThis !== 'undefined' ? globalThis : this, function () {
  'use strict';

  // XInput wButtons bitmasks (XInput.h)
  const XBTN = {
    dup: 0x0001, ddown: 0x0002, dleft: 0x0004, dright: 0x0008,
    start: 0x0010, back: 0x0020, ls: 0x0040, rs: 0x0080,
    lb: 0x0100, rb: 0x0200, guide: 0x0400,
    a: 0x1000, b: 0x2000, x: 0x4000, y: 0x8000,
  };

  // Standard W3C Gamepad layout (buttons[0..16], axes[0..3]).
  const PROFILE_STANDARD = {
    name: 'Standard W3C',
    known: true,
    btns: {
      a: 0, b: 1, x: 2, y: 3, lb: 4, rb: 5, lt: 6, rt: 7,
      back: 8, start: 9, ls: 10, rs: 11, dup: 12, ddown: 13, dleft: 14, dright: 15, guide: 16,
    },
    axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 3 } },
  };

  // DualSense / DualShock 4 raw HID on macOS/Windows (14+ buttons, 10 axes, hat on axis 9, triggers on axes 3/4 as -1..+1).
  const PROFILE_SONY_HID10 = {
    name: 'PlayStation Raw HID',
    known: true,
    btns: {
      x: 0, a: 1, b: 2, y: 3, lb: 4, rb: 5,
      back: 8, start: 9, ls: 10, rs: 11, guide: 12,
    },
    axes: {
      lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 5 },
      lt: { a: 3, range: '-1..1' }, rt: { a: 4, range: '-1..1' },
    },
    hatAxis: 9,
  };

  // DualSense / DualShock 4 Linux evdev (13 buttons, 8 axes, triggers on 2/5 as -1..+1, dpad on axes 6/7).
  const PROFILE_SONY_EVDEV8 = {
    name: 'PlayStation Linux Raw',
    known: true,
    btns: {
      a: 0, b: 1, y: 2, x: 3, lb: 4, rb: 5,
      back: 8, start: 9, guide: 10, ls: 11, rs: 12,
    },
    axes: {
      lx: { a: 0 }, ly: { a: 1 }, rx: { a: 3 }, ry: { a: 4 },
      lt: { a: 2, range: '-1..1' }, rt: { a: 5, range: '-1..1' },
    },
    dpadAxes: [6, 7],
  };

  // DualShock 3 Mac/Win raw HID (17+ buttons, PS3 order: 14=Cross, 13=Circle, 15=Square, 12=Triangle).
  const PROFILE_DS3_HID = {
    name: 'DualShock 3 HID',
    known: true,
    btns: {
      back: 0, ls: 1, rs: 2, start: 3,
      dup: 4, dright: 5, ddown: 6, dleft: 7,
      lt: 8, rt: 9, lb: 10, rb: 11,
      y: 12, b: 13, a: 14, x: 15, guide: 16,
    },
    axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 3 } },
  };

  // DualShock 3 Linux evdev (17 buttons, 6 axes).
  const PROFILE_DS3_EVDEV = {
    name: 'DualShock 3 Linux',
    known: true,
    btns: {
      a: 0, b: 1, y: 2, x: 3, lb: 4, rb: 5, lt: 6, rt: 7,
      back: 8, start: 9, guide: 10, ls: 11, rs: 12,
      dup: 13, ddown: 14, dleft: 15, dright: 16,
    },
    axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 3 }, ry: { a: 4 } },
  };

  // Nintendo Switch Pro / Joy-Con raw HID (physical South=B->a, East=A->b, West=Y->x, North=X->y).
  const PROFILE_SWITCH_HID = {
    name: 'Switch Pro Raw HID',
    known: true,
    btns: {
      x: 0, a: 1, b: 2, y: 3, lb: 4, rb: 5, lt: 6, rt: 7,
      back: 8, start: 9, ls: 10, rs: 11, guide: 12,
    },
    axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 3 } },
    hatAxis: 9,
  };

  // Nintendo Switch Pro Linux evdev (16+ buttons or 14 buttons, 6 axes, dpad on axes 4/5).
  const PROFILE_SWITCH_EVDEV = {
    name: 'Switch Pro Linux',
    known: true,
    btns: {
      b: 0, a: 1, y: 2, x: 3, lb: 4, rb: 5, lt: 6, rt: 7,
      back: 8, start: 9, guide: 10, ls: 11, rs: 12,
    },
    axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 3 } },
    dpadAxes: [4, 5],
  };

  // Xbox 360 / Xbox One macOS 360Controller kext (15 buttons: 0..3 dpad, 4 start, 5 back, 6 ls, 7 rs, 8 lb, 9 rb, 10 guide, 11..14 A/B/X/Y; axes 2/5 triggers -1..+1).
  const PROFILE_XBOX_360KEXT = {
    name: 'Xbox 360 (macOS Driver)',
    known: true,
    btns: {
      dup: 0, ddown: 1, dleft: 2, dright: 3,
      start: 4, back: 5, ls: 6, rs: 7, lb: 8, rb: 9, guide: 10,
      a: 11, b: 12, x: 13, y: 14,
    },
    axes: {
      lx: { a: 0 }, ly: { a: 1 }, rx: { a: 3 }, ry: { a: 4 },
      lt: { a: 2, range: '-1..1' }, rt: { a: 5, range: '-1..1' },
    },
  };

  // Xbox 360 / Xbox One Linux xpad raw (11-15 buttons: 0=A,1=B,2=X,3=Y,4=LB,5=RB,6=Back,7=Start,8=Guide,9=LS,10=RS; triggers on axes 2/5; dpad on axes 6/7 or btns 11..14).
  const PROFILE_XBOX_XPAD = {
    name: 'Xbox (Linux xpad)',
    known: true,
    btns: {
      a: 0, b: 1, x: 2, y: 3, lb: 4, rb: 5,
      back: 6, start: 7, guide: 8, ls: 9, rs: 10,
      dup: 11, ddown: 12, dleft: 13, dright: 14,
    },
    axes: {
      lx: { a: 0 }, ly: { a: 1 }, rx: { a: 3 }, ry: { a: 4 },
      lt: { a: 2, range: '-1..1' }, rt: { a: 5, range: '-1..1' },
    },
    dpadAxes: [6, 7],
  };

  // Classic DirectInput 12-button + 4-axis + Hat (Logitech Dual Action / RumblePad 2, DragonRise, Twin USB PS2).
  // Button 0=West(X), 1=South(A), 2=East(B), 3=North(Y), 4=L1, 5=R1, 6=L2, 7=R2, 8=Back, 9=Start, 10=L3, 11=R3.
  const PROFILE_DINPUT_CLASSIC = {
    name: 'DirectInput Classic',
    known: true,
    btns: {
      x: 0, a: 1, b: 2, y: 3, lb: 4, rb: 5, lt: 6, rt: 7,
      back: 8, start: 9, ls: 10, rs: 11,
    },
    axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 5 } },
    hatAxis: 9,
  };

  // DirectInput 12-button with RX/RY on axes 2/3 (DragonRise / Twin USB / GreenAsia on Chrome/Windows).
  const PROFILE_DINPUT_AX23 = {
    name: 'DirectInput 4-Axis',
    known: true,
    btns: {
      y: 0, b: 1, a: 2, x: 3, lb: 4, rb: 5, lt: 6, rt: 7,
      back: 8, start: 9, ls: 10, rs: 11,
    },
    axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 3 } },
    hatAxis: 9,
  };

  // 8BitDo DInput / macOS mode (A=0->East(b) or South(a), B=1->a, X=3->y, Y=4->x; triggers on btns 8/9 or axes).
  const PROFILE_8BITDO_DINPUT = {
    name: '8BitDo DInput',
    known: true,
    btns: {
      b: 0, a: 1, y: 3, x: 4, lb: 6, rb: 7, lt: 8, rt: 9,
      back: 10, start: 11, guide: 12, ls: 13, rs: 14,
    },
    axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 5 } },
    hatAxis: 9,
  };

  // Generic DirectInput SNES-style pad (0079:0011): 10 buttons, 2 axes for D-pad.
  const PROFILE_SNES_USB = {
    name: 'USB SNES Gamepad',
    known: true,
    btns: { y: 0, b: 1, a: 2, x: 3, lb: 4, rb: 5, back: 8, start: 9 },
    axes: {},
    dpadAxes: [0, 1],
  };

  // VID:PID database (lowercase hex "vvvv:pppp"). Entry can be a profile or function(gp) -> profile.
  const VID_PID_DB = {
    // Sony DualSense & Edge
    '054c:0ce6': gp => ((gp.axes?.length || 0) === 8 ? { ...PROFILE_SONY_EVDEV8, name: 'DualSense (Linux)' } : { ...PROFILE_SONY_HID10, name: 'DualSense' }),
    '054c:0df2': gp => ((gp.axes?.length || 0) === 8 ? { ...PROFILE_SONY_EVDEV8, name: 'DualSense Edge (Linux)' } : { ...PROFILE_SONY_HID10, name: 'DualSense Edge' }),
    // Sony DualShock 4
    '054c:05c4': gp => ((gp.axes?.length || 0) === 8 ? { ...PROFILE_SONY_EVDEV8, name: 'DualShock 4 v1 (Linux)' } : { ...PROFILE_SONY_HID10, name: 'DualShock 4 v1' }),
    '054c:09cc': gp => ((gp.axes?.length || 0) === 8 ? { ...PROFILE_SONY_EVDEV8, name: 'DualShock 4 v2 (Linux)' } : { ...PROFILE_SONY_HID10, name: 'DualShock 4 v2' }),
    '054c:0ba0': gp => ((gp.axes?.length || 0) === 8 ? { ...PROFILE_SONY_EVDEV8, name: 'DualShock 4 Adapter' } : { ...PROFILE_SONY_HID10, name: 'DualShock 4 Adapter' }),
    // Sony DualShock 3
    '054c:0268': gp => ((gp.axes?.length || 0) >= 6 && (gp.buttons?.length || 0) === 17 && gp.axes.some(a => a < -0.5)
      ? PROFILE_DS3_EVDEV : PROFILE_DS3_HID),
    // Nintendo Switch Pro & Joy-Con
    '057e:2009': gp => ((gp.axes?.length || 0) <= 6 ? PROFILE_SWITCH_EVDEV : { ...PROFILE_SWITCH_HID, axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: (gp.axes?.length || 0) >= 6 ? 5 : 3 } } }),
    '057e:200e': () => ({ ...PROFILE_SWITCH_HID, name: 'Switch Joy-Con Pair' }),
    '057e:2017': () => ({ ...PROFILE_SWITCH_HID, name: 'Switch SNES Controller' }),
    // 8BitDo (DInput / Switch / XInput fallback)
    '2dc8:6000': () => ({ ...PROFILE_8BITDO_DINPUT, name: '8BitDo SN30 Pro' }),
    '2dc8:6100': () => ({ ...PROFILE_8BITDO_DINPUT, name: '8BitDo SF30 Pro' }),
    '2dc8:6001': () => ({ ...PROFILE_8BITDO_DINPUT, name: '8BitDo SN30 Pro+' }),
    '2dc8:6002': () => ({ ...PROFILE_8BITDO_DINPUT, name: '8BitDo SN30 Pro+ (DInput)' }),
    '2dc8:6003': () => ({ ...PROFILE_8BITDO_DINPUT, name: '8BitDo Pro 2' }),
    '2dc8:6006': () => ({ ...PROFILE_8BITDO_DINPUT, name: '8BitDo Pro 2 (Wired)' }),
    '2dc8:3010': () => ({ ...PROFILE_8BITDO_DINPUT, name: '8BitDo Ultimate' }),
    '2dc8:3011': () => ({ ...PROFILE_8BITDO_DINPUT, name: '8BitDo Ultimate 2.4G' }),
    '2dc8:3106': () => ({ ...PROFILE_XBOX_XPAD, name: '8BitDo Ultimate (XInput)' }),
    '2dc8:5006': () => ({ ...PROFILE_8BITDO_DINPUT, name: '8BitDo M30' }),
    '2dc8:9018': () => ({ ...PROFILE_8BITDO_DINPUT, name: '8BitDo Lite 2' }),
    // Microsoft Xbox 360 / One / Series (when browser reports non-standard)
    '045e:028e': gp => ((gp.buttons?.length || 0) >= 15 && (gp.axes?.length || 0) >= 6 ? PROFILE_XBOX_360KEXT : PROFILE_XBOX_XPAD),
    '045e:02a1': gp => ((gp.buttons?.length || 0) >= 15 && (gp.axes?.length || 0) >= 6 ? PROFILE_XBOX_360KEXT : PROFILE_XBOX_XPAD),
    '045e:0291': () => PROFILE_XBOX_XPAD,
    '045e:0719': () => PROFILE_XBOX_XPAD,
    '045e:02d1': () => ({ ...PROFILE_XBOX_XPAD, name: 'Xbox One Controller' }),
    '045e:02dd': () => ({ ...PROFILE_XBOX_XPAD, name: 'Xbox One S Controller' }),
    '045e:02e3': () => ({ ...PROFILE_XBOX_XPAD, name: 'Xbox Elite Controller' }),
    '045e:02ea': () => ({ ...PROFILE_XBOX_XPAD, name: 'Xbox One S (USB)' }),
    '045e:0b00': () => ({ ...PROFILE_XBOX_XPAD, name: 'Xbox Elite 2' }),
    '045e:0b12': () => ({ ...PROFILE_XBOX_XPAD, name: 'Xbox Series X|S (USB)' }),
    '045e:0b13': () => ({ ...PROFILE_XBOX_XPAD, name: 'Xbox Series X|S (BT)' }),
    // Logitech DirectInput & XInput
    '046d:c216': () => ({ ...PROFILE_DINPUT_CLASSIC, name: 'Logitech Dual Action', axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 3 } } }),
    '046d:c218': () => ({ ...PROFILE_DINPUT_CLASSIC, name: 'Logitech RumblePad 2', axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 3 } } }),
    '046d:c219': () => ({ ...PROFILE_DINPUT_CLASSIC, name: 'Logitech Cordless RumblePad 2', axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 3 } } }),
    '046d:c21d': () => ({ ...PROFILE_XBOX_XPAD, name: 'Logitech F310 (XInput)' }),
    '046d:c21e': () => ({ ...PROFILE_XBOX_XPAD, name: 'Logitech F510 (XInput)' }),
    '046d:c21f': () => ({ ...PROFILE_XBOX_XPAD, name: 'Logitech F710 (XInput)' }),
    // Generic DirectInput USB pads
    '0079:0006': () => ({ ...PROFILE_DINPUT_AX23, name: 'DragonRise Generic USB' }),
    '0079:0011': () => PROFILE_SNES_USB,
    '0810:0001': () => ({ ...PROFILE_DINPUT_AX23, name: 'Twin USB Gamepad' }),
    '0810:0003': () => ({ ...PROFILE_DINPUT_AX23, name: 'Twin USB PS2 Adapter' }),
    '0e8f:0003': () => ({ ...PROFILE_DINPUT_AX23, name: 'GreenAsia USB Joystick' }),
    '11ff:3331': () => ({ ...PROFILE_DINPUT_AX23, name: 'Generic USB Controller' }),
    '2563:0526': () => ({ ...PROFILE_DINPUT_AX23, name: 'ShanWan USB Gamepad' }),
  };

  function parseGamepadId(id) {
    const s = String(id || '');
    let vid = '', pid = '';
    const mChrome = /Vendor:\s*([0-9a-f]{4})\s+Product:\s*([0-9a-f]{4})/i.exec(s);
    const mFf = /^([0-9a-f]{4})-([0-9a-f]{4})-/i.exec(s);
    const mWin = /VID_([0-9a-f]{4})&PID_([0-9a-f]{4})/i.exec(s);
    if (mChrome) { vid = mChrome[1].toLowerCase(); pid = mChrome[2].toLowerCase(); }
    else if (mFf) { vid = mFf[1].toLowerCase(); pid = mFf[2].toLowerCase(); }
    else if (mWin) { vid = mWin[1].toLowerCase(); pid = mWin[2].toLowerCase(); }
    else {
      // Safari / GameController fallback: infer VID:PID from canonical OS device strings.
      if (/dualsense edge/i.test(s)) { vid = '054c'; pid = '0df2'; }
      else if (/dualsense/i.test(s)) { vid = '054c'; pid = '0ce6'; }
      else if (/dualshock\s*4/i.test(s)) { vid = '054c'; pid = '09cc'; }
      else if (/playstation\(r\)3|dualshock\s*3|sixaxis/i.test(s)) { vid = '054c'; pid = '0268'; }
      else if (/pro controller/i.test(s)) { vid = '057e'; pid = '2009'; }
      else if (/joy-con/i.test(s)) { vid = '057e'; pid = '200e'; }
      else if (/8bitdo.*pro 2/i.test(s)) { vid = '2dc8'; pid = '6003'; }
      else if (/8bitdo.*sn30 pro\+/i.test(s)) { vid = '2dc8'; pid = '6001'; }
      else if (/8bitdo.*ultimate/i.test(s)) { vid = '2dc8'; pid = '3010'; }
      else if (/8bitdo/i.test(s)) { vid = '2dc8'; pid = '6000'; }
      else if (/xbox\s*360/i.test(s)) { vid = '045e'; pid = '028e'; }
      else if (/xbox/i.test(s)) { vid = '045e'; pid = '0b13'; }
      else if (/logitech.*dual action/i.test(s)) { vid = '046d'; pid = 'c216'; }
      else if (/logitech.*f310/i.test(s)) { vid = '046d'; pid = 'c21d'; }
      else if (/logitech.*f710/i.test(s)) { vid = '046d'; pid = 'c21f'; }
    }
    const cleanName = s.replace(/\s*\([^)]*Vendor:[^)]*\)/i, '').replace(/^[0-9a-f]{4}-[0-9a-f]{4}-/i, '').trim() || 'USB Gamepad';
    return { vid, pid, key: vid && pid ? `${vid}:${pid}` : cleanName.toLowerCase(), name: cleanName };
  }

  function inferRawProfile(gp) {
    const nBtn = gp.buttons?.length || 0, nAx = gp.axes?.length || 0;
    const hatAxis = nAx >= 10 ? 9 : nAx >= 7 ? 6 : undefined;
    // Detect classic Mac/Win DirectInput where axes 3 & 4 rest near -1.0 (triggers) and RY sits on axis 5.
    const a3 = gp.axes?.[3], a4 = gp.axes?.[4];
    const trig34 = nAx >= 6 && typeof a3 === 'number' && typeof a4 === 'number' && a3 < -0.75 && a4 < -0.75;
    if (trig34) {
      return {
        name: 'Generic DirectInput (Split Triggers)',
        known: false,
        btns: { x: 0, a: 1, b: 2, y: 3, lb: 4, rb: 5, back: 8, start: 9, ls: 10, rs: 11 },
        axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: 5 }, lt: { a: 3, range: '-1..1' }, rt: { a: 4, range: '-1..1' } },
        hatAxis,
      };
    }
    if (nBtn <= 10 && nAx <= 2) {
      return { ...PROFILE_SNES_USB, name: 'Generic Retro Pad', known: false };
    }
    return {
      name: 'Generic DirectInput',
      known: false,
      btns: {
        a: 0, b: 1, x: 2, y: 3, lb: 4, rb: 5, lt: 6, rt: 7,
        back: 8, start: 9, ls: 10, rs: 11,
        ...(nBtn >= 16 ? { dup: 12, ddown: 13, dleft: 14, dright: 15 } : {}),
      },
      axes: { lx: { a: 0 }, ly: { a: 1 }, rx: { a: 2 }, ry: { a: nAx >= 4 ? 3 : 2 } },
      hatAxis: nBtn < 16 ? hatAxis : undefined,
    };
  }

  function resolveProfile(gp, customMaps) {
    const info = parseGamepadId(gp.id);
    if (customMaps) {
      const custom = customMaps[info.key] || customMaps[gp.id];
      if (custom) return { profile: { ...custom, known: true, custom: true }, info };
    }
    if (gp.mapping === 'standard') {
      return { profile: PROFILE_STANDARD, info };
    }
    // Check VID:PID database first, then 8BitDo vendor fallback.
    const entry = VID_PID_DB[info.key] || (info.vid === '2dc8' ? () => PROFILE_8BITDO_DINPUT : null);
    if (entry) {
      const p = typeof entry === 'function' ? entry(gp) : entry;
      return { profile: p, info };
    }
    return { profile: inferRawProfile(gp), info };
  }

  function readBtn(btns, spec) {
    if (spec == null) return 0;
    const idx = typeof spec === 'number' ? spec : spec.b;
    const b = btns[idx];
    if (!b) return 0;
    if (typeof b === 'number') return b;
    return typeof b.value === 'number' && Number.isFinite(b.value) ? b.value : (b.pressed ? 1 : 0);
  }

  function readAxis(axes, spec) {
    if (!spec || spec.a == null) return 0;
    const raw = axes[spec.a];
    if (typeof raw !== 'number' || !Number.isFinite(raw)) return 0;
    let v = raw;
    if (spec.range === '-1..1') v = (v + 1) * 0.5;
    else if (spec.range === '1..-1') v = (1 - v) * 0.5;
    else if (spec.range === '0..1') v = Math.max(0, v);
    else if (spec.invert) v = -v;
    return v < -1 ? -1 : v > 1 ? 1 : v;
  }

  function decodeHat(val) {
    if (typeof val !== 'number' || !Number.isFinite(val) || Math.abs(val) > 1.05) return 0;
    // Chromium encodes 8-way HID hat into [-1..+1]: dir = round((val + 1) * 3.5) -> 0=U,1=UR,2=R,3=DR,4=D,5=DL,6=L,7=UL.
    const dir = Math.round((val + 1) * 3.5);
    let m = 0;
    if (dir === 0 || dir === 1 || dir === 7) m |= XBTN.dup;
    if (dir === 1 || dir === 2 || dir === 3) m |= XBTN.dright;
    if (dir === 3 || dir === 4 || dir === 5) m |= XBTN.ddown;
    if (dir === 5 || dir === 6 || dir === 7) m |= XBTN.dleft;
    return m;
  }

  function axisToS16(v, deadzone) {
    if (typeof v !== 'number' || !Number.isFinite(v)) return 0;
    const c = v < -1 ? -1 : v > 1 ? 1 : v;
    if (deadzone > 0 && Math.abs(c) < deadzone) return 0;
    return c < 0 ? Math.round(c * 32768) : Math.round(c * 32767);
  }

  function triggerToU8(v) {
    if (typeof v !== 'number' || !Number.isFinite(v)) return 0;
    const c = v < 0 ? 0 : v > 1 ? 1 : v;
    return Math.round(c * 255);
  }

  // Maps any W3C Gamepad (standard or non-standard) to XInput state fields + packed ring words.
  function mapGamepadToXInput(gp, customMaps, opts = {}) {
    const info = parseGamepadId(gp?.id);
    if (!gp || opts.neutral) {
      return { buttons: 0, lt: 0, rt: 0, lx: 0, ly: 0, rx: 0, ry: 0, words: [0, 0, 0], info, known: true };
    }
    const { profile } = resolveProfile(gp, customMaps);
    const btns = gp.buttons || [], axes = gp.axes || [];
    const dz = typeof opts.deadzone === 'number' ? opts.deadzone : 0.045;

    let mask = 0;
    for (const k of ['dup', 'ddown', 'dleft', 'dright', 'start', 'back', 'ls', 'rs', 'lb', 'rb', 'guide', 'a', 'b', 'x', 'y']) {
      const spec = profile.btns?.[k];
      if (spec != null) {
        if (typeof spec === 'object' && spec.a != null) {
          const av = axes[spec.a];
          if (typeof av === 'number' && (spec.dir < 0 ? av < -0.5 : av > 0.5)) mask |= XBTN[k];
        } else if (readBtn(btns, spec) > 0.5) {
          mask |= XBTN[k];
        }
      }
    }
    if (profile.hatAxis != null) mask |= decodeHat(axes[profile.hatAxis]);
    if (profile.dpadAxes) {
      const dx = axes[profile.dpadAxes[0]] || 0, dy = axes[profile.dpadAxes[1]] || 0;
      if (dx < -0.5) mask |= XBTN.dleft;
      else if (dx > 0.5) mask |= XBTN.dright;
      if (dy < -0.5) mask |= XBTN.dup;
      else if (dy > 0.5) mask |= XBTN.ddown;
    }

    const ltVal = profile.axes?.lt ? readAxis(axes, profile.axes.lt) : readBtn(btns, profile.btns?.lt);
    const rtVal = profile.axes?.rt ? readAxis(axes, profile.axes.rt) : readBtn(btns, profile.btns?.rt);
    const lt = triggerToU8(ltVal), rt = triggerToU8(rtVal);

    const lxRaw = profile.axes?.lx ? readAxis(axes, profile.axes.lx) : 0;
    const lyRaw = profile.axes?.ly ? readAxis(axes, profile.axes.ly) : 0;
    const rxRaw = profile.axes?.rx ? readAxis(axes, profile.axes.rx) : 0;
    const ryRaw = profile.axes?.ry ? readAxis(axes, profile.axes.ry) : 0;

    // XInput Y is +up, W3C/HID Y is -up.
    const lx = axisToS16(lxRaw, dz), ly = axisToS16(-lyRaw, dz);
    const rx = axisToS16(rxRaw, dz), ry = axisToS16(-ryRaw, dz);

    const w2 = (mask | (lt << 16) | (rt << 24)) | 0;
    const w3 = ((lx & 0xffff) | ((ly & 0xffff) << 16)) | 0;
    const w4 = ((rx & 0xffff) | ((ry & 0xffff) << 16)) | 0;
    return {
      buttons: mask, lt, rt, lx, ly, rx, ry,
      words: [w2, w3, w4],
      info,
      profileName: profile.name,
      known: Boolean(profile.known),
      custom: Boolean(profile.custom),
    };
  }

  // Decodes raw USB/BT HID input reports into a normalized W3C-like snapshot (used by WebHID + Node replay tests).
  function decodeRawHidReport(vid, pid, reportId, data) {
    const u8 = data instanceof Uint8Array ? data : new Uint8Array(data);
    const normAxis = b => ((b - 128) / (b < 128 ? 128 : 127));
    const hatFromNibble = h => {
      const m = { dup: 0, dright: 0, ddown: 0, dleft: 0 };
      if (h === 0 || h === 1 || h === 7) m.dup = 1;
      if (h === 1 || h === 2 || h === 3) m.dright = 1;
      if (h === 3 || h === 4 || h === 5) m.ddown = 1;
      if (h === 5 || h === 6 || h === 7) m.dleft = 1;
      return m;
    };
    const key = `${String(vid).toLowerCase()}:${String(pid).toLowerCase()}`;

    // Sony DualSense (054c:0ce6 / 0df2): USB reportId=0x01 (bytes[0..]=LX..), BT reportId=0x31 (byte 1.. shifted by 1).
    if ((key === '054c:0ce6' || key === '054c:0df2') && (reportId === 0x01 || reportId === 0x31) && u8.length >= 10) {
      const o = reportId === 0x31 ? 1 : 0;
      const b0 = u8[o + 7], b1 = u8[o + 8], b2 = u8[o + 9];
      const hat = hatFromNibble(b0 & 0x0f);
      const s16 = off => { const v = u8[off] | (u8[off + 1] << 8); return v >= 0x8000 ? v - 0x10000 : v; };
      const gyro = u8.length >= o + 21 ? [s16(o + 15), s16(o + 17), s16(o + 19)] : null;
      return {
        kind: 'dualsense',
        lx: normAxis(u8[o + 0]), ly: normAxis(u8[o + 1]),
        rx: normAxis(u8[o + 2]), ry: normAxis(u8[o + 3]),
        lt: u8[o + 4] / 255, rt: u8[o + 5] / 255,
        x: (b0 >> 4) & 1, a: (b0 >> 5) & 1, b: (b0 >> 6) & 1, y: (b0 >> 7) & 1,
        lb: b1 & 1, rb: (b1 >> 1) & 1,
        back: (b1 >> 4) & 1, start: (b1 >> 5) & 1, ls: (b1 >> 6) & 1, rs: (b1 >> 7) & 1,
        guide: b2 & 1,
        ...hat,
        gyro,
      };
    }

    // Sony DualShock 4 (054c:05c4 / 09cc / 0ba0): USB reportId=0x01, BT reportId=0x11 (+2 header bytes).
    if ((key === '054c:05c4' || key === '054c:09cc' || key === '054c:0ba0') && (reportId === 0x01 || reportId === 0x11) && u8.length >= 9) {
      const o = reportId === 0x11 ? 2 : 0;
      const b0 = u8[o + 4], b1 = u8[o + 5], b2 = u8[o + 6];
      const hat = hatFromNibble(b0 & 0x0f);
      const s16 = off => { const v = u8[off] | (u8[off + 1] << 8); return v >= 0x8000 ? v - 0x10000 : v; };
      const gyro = u8.length >= o + 18 ? [s16(o + 12), s16(o + 14), s16(o + 16)] : null;
      return {
        kind: 'dualshock4',
        lx: normAxis(u8[o + 0]), ly: normAxis(u8[o + 1]),
        rx: normAxis(u8[o + 2]), ry: normAxis(u8[o + 3]),
        lt: u8[o + 7] / 255, rt: u8[o + 8] / 255,
        x: (b0 >> 4) & 1, a: (b0 >> 5) & 1, b: (b0 >> 6) & 1, y: (b0 >> 7) & 1,
        lb: b1 & 1, rb: (b1 >> 1) & 1,
        back: (b1 >> 4) & 1, start: (b1 >> 5) & 1, ls: (b1 >> 6) & 1, rs: (b1 >> 7) & 1,
        guide: b2 & 1,
        ...hat,
        gyro,
      };
    }

    // Sony DualShock 3 (054c:0268): USB reportId=0x01 (bytes: 1=dpad/start/sel, 2=face/shoulders, 5..8=LX/LY/RX/RY, 17..18=L2/R2).
    if (key === '054c:0268' && reportId === 0x01 && u8.length >= 19) {
      const d1 = u8[1], d2 = u8[2];
      return {
        kind: 'dualshock3',
        lx: normAxis(u8[5]), ly: normAxis(u8[6]), rx: normAxis(u8[7]), ry: normAxis(u8[8]),
        lt: u8[17] / 255, rt: u8[18] / 255,
        back: d1 & 1, ls: (d1 >> 1) & 1, rs: (d1 >> 2) & 1, start: (d1 >> 3) & 1,
        dup: (d1 >> 4) & 1, dright: (d1 >> 5) & 1, ddown: (d1 >> 6) & 1, dleft: (d1 >> 7) & 1,
        lb: (d2 >> 2) & 1, rb: (d2 >> 3) & 1,
        y: (d2 >> 4) & 1, b: (d2 >> 5) & 1, a: (d2 >> 6) & 1, x: (d2 >> 7) & 1,
        guide: (u8[3] & 1),
        gyro: null,
      };
    }

    // Nintendo Switch Pro Controller (057e:2009): Standard full reportId=0x30 (bytes: 2..4 btns, 5..10 packed 12-bit sticks).
    if (key === '057e:2009' && reportId === 0x30 && u8.length >= 11) {
      const b3 = u8[2], b4 = u8[3], b5 = u8[4];
      const lx12 = u8[5] | ((u8[6] & 0x0f) << 8), ly12 = (u8[6] >> 4) | (u8[7] << 4);
      const rx12 = u8[8] | ((u8[9] & 0x0f) << 8), ry12 = (u8[9] >> 4) | (u8[10] << 4);
      const stick = v => Math.max(-1, Math.min(1, (v - 2048) / 1400));
      return {
        kind: 'switch_pro',
        lx: stick(lx12), ly: -stick(ly12), rx: stick(rx12), ry: -stick(ry12),
        x: b3 & 1, y: (b3 >> 1) & 1, a: (b3 >> 2) & 1, b: (b3 >> 3) & 1,
        rb: (b3 >> 6) & 1, rt: (b3 >> 7) & 1,
        back: b4 & 1, start: (b4 >> 1) & 1, rs: (b4 >> 2) & 1, ls: (b4 >> 3) & 1, guide: (b4 >> 4) & 1,
        ddown: b5 & 1, dup: (b5 >> 1) & 1, dright: (b5 >> 2) & 1, dleft: (b5 >> 3) & 1,
        lb: (b5 >> 6) & 1, lt: (b5 >> 7) & 1,
        gyro: null,
      };
    }

    // Generic DirectInput 8-byte report (DragonRise / Twin USB / GreenAsia: bytes 0..3 LX/LY/RX/RY, byte 5 hat+ABXY, byte 6 shoulders/start/back).
    if (u8.length >= 7) {
      const b5 = u8[5], b6 = u8[6];
      const hat = hatFromNibble(b5 & 0x0f);
      return {
        kind: 'generic_hid',
        lx: normAxis(u8[0]), ly: normAxis(u8[1]),
        rx: normAxis(u8[2]), ry: normAxis(u8[3]),
        y: (b5 >> 4) & 1, b: (b5 >> 5) & 1, a: (b5 >> 6) & 1, x: (b5 >> 7) & 1,
        lb: b6 & 1, rb: (b6 >> 1) & 1, lt: (b6 >> 2) & 1, rt: (b6 >> 3) & 1,
        back: (b6 >> 4) & 1, start: (b6 >> 5) & 1, ls: (b6 >> 6) & 1, rs: (b6 >> 7) & 1,
        guide: 0,
        ...hat,
        gyro: null,
      };
    }
    return null;
  }

  function hidSnapToXInput(snap, dz = 0.045) {
    if (!snap) return { buttons: 0, lt: 0, rt: 0, lx: 0, ly: 0, rx: 0, ry: 0, words: [0, 0, 0] };
    let mask = 0;
    for (const k of Object.keys(XBTN)) if (snap[k]) mask |= XBTN[k];
    const lt = triggerToU8(snap.lt || 0), rt = triggerToU8(snap.rt || 0);
    const lx = axisToS16(snap.lx || 0, dz), ly = axisToS16(-(snap.ly || 0), dz);
    const rx = axisToS16(snap.rx || 0, dz), ry = axisToS16(-(snap.ry || 0), dz);
    const w2 = (mask | (lt << 16) | (rt << 24)) | 0;
    const w3 = ((lx & 0xffff) | ((ly & 0xffff) << 16)) | 0;
    const w4 = ((rx & 0xffff) | ((ry & 0xffff) << 16)) | 0;
    return { buttons: mask, lt, rt, lx, ly, rx, ry, words: [w2, w3, w4] };
  }

  function buildHidOutputReport(key, left16, right16, ctx = {}, cfg = {}, now = 0) {
    const strong = (left16 >> 8) & 0xff, weak = (right16 >> 8) & 0xff;
    const lightbar = cfg.lightbar !== false;
    const adaptive = cfg.adaptiveTriggers !== false;
    if (key === '054c:0ce6' || key === '054c:0df2') {
      const buf = new Uint8Array(47);
      buf[0] = 0xff; // valid_flag0: rumble + trigger effects
      buf[1] = lightbar ? 0x04 : 0x00;
      buf[2] = weak;
      buf[3] = strong;
      if (adaptive && !ctx.isBt) {
        if (ctx.inCar) {
          const spd = Math.min(1, (ctx.speedKmh || 0) / 140);
          buf[10] = 0x01; buf[11] = 0x20; buf[12] = Math.round(0x55 + spd * 0x55);
          buf[21] = (ctx.lt > 120 && (ctx.speedKmh || 0) > 25) ? 0x06 : 0x01;
          buf[22] = 0x30; buf[23] = 0x95;
        } else {
          buf[10] = 0x02; buf[11] = 0x90; buf[12] = 0xb0; buf[13] = 0xb0;
          buf[21] = 0x01; buf[22] = 0x18; buf[23] = 0x55;
        }
      }
      if (lightbar) {
        if (ctx.wanted) {
          const phase = ((now / 180) | 0) & 1;
          buf[44] = phase ? 255 : 15; buf[45] = 15; buf[46] = phase ? 20 : 255;
        } else if (ctx.lowHealth) {
          const pulse = 0.4 + 0.6 * (0.5 + 0.5 * Math.sin(now * 0.012));
          buf[44] = Math.round(255 * pulse); buf[45] = 10; buf[46] = 10;
        } else if (strong > 40) {
          buf[44] = 255; buf[45] = Math.max(20, 140 - (strong >> 1)); buf[46] = 20;
        } else if (ctx.inCar) {
          const heat = Math.min(1, (ctx.speedKmh || 0) / 130);
          buf[44] = 235; buf[45] = Math.round(165 - heat * 95); buf[46] = Math.round(65 - heat * 45);
        } else {
          buf[44] = 215; buf[45] = 155; buf[46] = 65;
        }
      }
      return { reportId: 0x02, data: buf };
    }
    if (key === '054c:05c4' || key === '054c:09cc' || key === '054c:0ba0') {
      const buf = new Uint8Array(31);
      buf[0] = 0x07; buf[3] = weak; buf[4] = strong;
      if (lightbar) {
        if (ctx.wanted) {
          const phase = ((now / 180) | 0) & 1;
          buf[5] = phase ? 255 : 15; buf[6] = 15; buf[7] = phase ? 15 : 255;
        } else if (ctx.lowHealth) {
          const pulse = 0.4 + 0.6 * (0.5 + 0.5 * Math.sin(now * 0.012));
          buf[5] = Math.round(255 * pulse); buf[6] = 10; buf[7] = 10;
        } else {
          buf[5] = 200; buf[6] = 140; buf[7] = 50;
        }
      }
      return { reportId: 0x05, data: buf };
    }
    return null;
  }

  return {
    XBTN,
    PROFILE_STANDARD,
    VID_PID_DB,
    parseGamepadId,
    resolveProfile,
    decodeHat,
    mapGamepadToXInput,
    decodeRawHidReport,
    hidSnapToXInput,
    buildHidOutputReport,
    axisToS16,
    triggerToU8,
  };
});
