'use strict';
const logPanel = document.querySelector('#log'), statusLine = document.querySelector('#status');
const telemLine = document.querySelector('#telem');
const logDrawer = document.querySelector('#logDrawer'), logToggle = document.querySelector('#logToggle');
const diagBtn = document.querySelector('#diagBtn');
const fsToggle = document.querySelector('#fsToggle'), bar = document.querySelector('#bar');
const savesBtn = document.querySelector('#savesBtn'), snapDrawer = document.querySelector('#snapDrawer');
const snapGrid = document.querySelector('#snapGrid'), snapClose = document.querySelector('#snapClose');
const autoRewindChk = document.querySelector('#autoRewindChk'), errQuickLoad = document.querySelector('#errQuickLoad');
const fpsPill = document.querySelector('#fpsPill'), chapterSel = document.querySelector('#chapterSel');
const presetSel = document.querySelector('#presetSel');
const resSel = document.querySelector('#resSel'), presentSel = document.querySelector('#presentSel'), aaSel = document.querySelector('#aaSel');
const helpToggle = document.querySelector('#helpToggle');
const helpPopover = document.querySelector('#helpPopover');
const mainEl = document.querySelector('main');
const activeScreen = () => document.querySelector('#screen');
const qs = new URLSearchParams(location.search);
// Draw-table + render bundles (gpu.js useBundle, host/d3d9.c RN_NOBUNDLE) are off by default in WebKit: its GPU process keeps
// every GPURenderBundle (an indirect command buffer, ~60 KB) until the JS wrapper is collected, which is +1.7 GB of GPU memory
// by 2 minutes into Chapter 2 and a slower frame. ?bundle=1 forces them on, ?bundle=0 / ?nobundle=1 forces them off.
const isWebKit = /AppleWebKit/.test(navigator.userAgent) && !/Chrome|Chromium/.test(navigator.userAgent);
const forceBundle = qs.get('bundle') === '1';
let noBundle = qs.get('nobundle') === '1' || qs.get('bundle') === '0' || (isWebKit && !forceBundle);
let pendingGpuTip = false;
// Player shell. `/` is the product: title card, then the full-bleed game; engineer tools stay hidden.
// ?dev=1 (or Ctrl+Shift+` at any time) shows the footer, F7 chapter jump, F10 diag and the log.
// Agents (webdriver, ?env=, ?dev=1) never wait on the card: it shows loading and leaves at First Present.
const devMode = qs.get('dev') === '1';
const agentMode = devMode || navigator.webdriver === true || qs.has('env');
if (!agentMode) document.documentElement.classList.add('booting');
const setDev = on => document.body.classList.toggle('dev', on);
setDev(devMode);
const isDev = () => document.body.classList.contains('dev');
const card = document.querySelector('#card'), toastEl = document.querySelector('#toast');
let presented = false, engaged = false, toastTimer = 0;
const worldLoadEl = document.querySelector('#worldLoad'), worldLoadText = worldLoadEl?.querySelector('.wlText');
let gpuSettle = { state: 'idle', pending: 0 }, worldLoadHide = 0, worldLoadAt = 0;
const reducedMotion = () => typeof matchMedia === 'function' && matchMedia('(prefers-reduced-motion: reduce)').matches;
// The GPU worker's shader-ready gate: loading means a present was held because parked pipelines were late-skipping
// draws (never show the half-drawn world); ready is sent after a clean frame is actually drawn.
function onGpuSettle(st) {
  if (!st) return;
  gpuSettle = { state: st.state || 'idle', pending: st.pending || 0 };
  if (st.state === 'loading') {
    if (worldLoadHide) { clearTimeout(worldLoadHide); worldLoadHide = 0; }
    if (!presented || !worldLoadEl || agentMode) return;
    if (!worldLoadEl.classList.contains('on')) {
      worldLoadAt = performance.now();
      worldLoadEl.classList.add('on');
      worldLoadEl.setAttribute('aria-hidden', 'false');
    }
    if (worldLoadText) worldLoadText.textContent = st.lost ? 'Graphics driver restarting · game paused' : 'Preparing world · compiling shaders';
  } else if (st.state === 'ready') {
    if (!worldLoadEl) return;
    if (worldLoadHide) clearTimeout(worldLoadHide);
    worldLoadHide = setTimeout(() => {
      worldLoadHide = 0;
      worldLoadEl.classList.remove('on');
      worldLoadEl.setAttribute('aria-hidden', 'true');
      const c = activeScreen(), lasted = worldLoadAt ? performance.now() - worldLoadAt : 0;
      worldLoadAt = 0;
      if (presented && c && lasted > 140 && !reducedMotion() && !c.style.opacity) {
        c.classList.remove('settle-fade'); void c.offsetWidth; c.classList.add('settle-fade');
      }
    }, 160);
  }
}
const setCard = state => {
  if (!card || card.dataset.state === 'error') return;
  card.dataset.state = state;
  document.body.classList.toggle('card-up', state !== 'gone');
  if (state === 'ready') { try { card.focus({ preventScroll: true }); } catch {} }
};
// Loading screen in the game's own CREAMPUF bitmap font (ui/font.png + font.json from text_default.sds, size 40:
// FontSize is the line height in px, metrics in px). Quote: one of Tommy Angelo's testimony lines, as the game's
// Loading layout shows them (TextDatabase 00_72_02_*), white at 0.035 of the screen height, the sign in 0.7686 grey.
const ui = (() => {
  const fontP = Promise.all([
    fetch('/ui/font.json').then(r => r.json()),
    new Promise((ok, no) => { const i = new Image(); i.onload = () => ok(i); i.onerror = no; i.src = '/ui/font.png'; }),
  ]).catch(() => null);
  const tints = new Map();
  const tinted = (img, color) => {
    if (!tints.has(color)) {
      const c = new OffscreenCanvas(img.width, img.height), x = c.getContext('2d');
      x.drawImage(img, 0, 0); x.globalCompositeOperation = 'source-in'; x.fillStyle = color; x.fillRect(0, 0, c.width, c.height);
      tints.set(color, c);
    }
    return tints.get(color);
  };
  const width = (f, text, px) => [...text].reduce((w, ch) => w + (f.glyphs[ch.charCodeAt(0)]?.[6] ?? f.size / 4), 0) * px / f.size;
  // x is the left edge for 'left', the centre for 'center', the right edge for 'right'; y is the baseline.
  const draw = (ctx, [f, img], text, x, y, px, align = 'left', color = '#fff') => {
    const k = px / f.size, src = tinted(img, color);
    let pen = align === 'left' ? x : x - width(f, text, px) / (align === 'center' ? 2 : 1);
    for (const ch of text) {
      const g = f.glyphs[ch.charCodeAt(0)];
      if (g) ctx.drawImage(src, g[0], g[1], g[2], g[3], pen + g[4] * k, y - g[5] * k, g[2] * k, g[3] * k);
      pen += (g ? g[6] : f.size / 4) * k;
    }
  };
  const wrap = (f, text, px, max) => text.split(/\s+/).reduce((lines, word) => {
    const cur = lines[lines.length - 1];
    if (cur && width(f, cur + ' ' + word, px) <= max) lines[lines.length - 1] = cur + ' ' + word; else lines.push(word);
    return lines;
  }, []).filter(Boolean);
  const fit = c => {
    const r = c.getBoundingClientRect(), d = devicePixelRatio || 1;
    const w = Math.max(1, Math.round(r.width * d)), h = Math.max(1, Math.round(r.height * d));
    if (c.width !== w || c.height !== h) { c.width = w; c.height = h; }
    const ctx = c.getContext('2d'); ctx.clearRect(0, 0, w, h); ctx.imageSmoothingQuality = 'high';
    return [ctx, w, h];
  };
  let quote = null;
  const quoteP = fetch('/ui/quotes.json').then(r => r.json()).then(q => {
    quote = { text: q.quotes[Math.floor(Math.random() * q.quotes.length)], sign: q.sign };
  }).catch(() => {});
  const drawQuote = async () => {
    const c = document.querySelector('#card .quote'), font = await fontP; await quoteP;
    if (!c || !font || !quote) return;
    const [ctx, W, H] = fit(c), px = 0.035 * H, max = 0.7667 * W, right = (W + max) / 2;
    const lines = wrap(font[0], quote.text, px, max), y0 = 0.468 * H - (lines.length - 1) * px / 2;
    lines.forEach((line, i) => draw(ctx, font, line, W / 2, y0 + i * px, px, 'center'));
    draw(ctx, font, quote.sign, right, y0 + (lines.length - 1) * px + 0.074 * H, 0.03 * H, 'right', '#c4c4c4');
  };
  const teleEl = document.querySelector('#tele'), fill = teleEl?.querySelector('.fill');
  let last = '';
  // Telemetry line over the bar: label left, numbers right, 0.026 of the height in the sign's grey.
  const tele = async (on, label = '', value = '', frac = null) => {
    if (!teleEl) return;
    teleEl.classList.toggle('on', on);
    if (!on) return;
    const font = await fontP;
    if (fill) {
      fill.classList.toggle('sweep', frac === null);
      if (frac !== null) fill.style.transform = `scaleX(${Math.max(0, Math.min(1, frac)).toFixed(4)})`;
    }
    const key = label + '|' + value + '|' + innerWidth + 'x' + innerHeight;
    if (!font || key === last) return;
    last = key;
    const [ctx, W, H] = fit(teleEl.querySelector('canvas')), px = 0.026 * H, y = 0.912 * H;
    draw(ctx, font, label, 0.11665 * W, y, px, 'left', '#c4c4c4');
    draw(ctx, font, value, 0.88335 * W, y, px, 'right', '#c4c4c4');
  };
  // A data-driven sweep when the total is unknown: it moves only as bytes arrive.
  const sweep = bytes => { if (fill?.classList.contains('sweep')) fill.style.transform = `translateX(${((bytes / 4194304) % 1 * 554 - 100).toFixed(1)}%)`; };
  addEventListener('resize', () => { last = ''; drawQuote(); });
  drawQuote();
  return { tele, sweep };
})();
// Engine download progress: the loader's own fetches of the primary and deferred modules, counted once each as their
// bytes stream into compileStreaming (a later re-fetch of the same URL, e.g. for worker shared memory, is not counted).
const engineDl = { total: 0, mods: {} };
// Bounded retry for transient mobile/WebKit network drops ("TypeError: Load failed" / 5xx) on idempotent GET boot fetches.
// Never retries 404 (optional files like split.json / pipe_seed.json / BYO fallback stay instant).
const bootFetch = (nativeFetch => async (input, init, tries = 3) => {
  const method = (init?.method || (typeof input === 'object' && input?.method) || 'GET').toUpperCase();
  const canRetry = method === 'GET' && tries > 1;
  for (let i = 0; ; i++) {
    try {
      const r = await nativeFetch(input, init);
      if (!canRetry || i >= tries - 1 || r.ok || (r.status !== 408 && r.status !== 429 && r.status < 500)) return r;
    } catch (e) {
      if (!canRetry || i >= tries - 1 || e?.name === 'AbortError' || init?.signal?.aborted || input?.signal?.aborted) throw e;
    }
    await new Promise(ok => setTimeout(ok, 300 * (3 ** i)));
  }
})(window.fetch.bind(window));
// A whole file the boot cannot do without. bootFetch retries until the headers are in; a phone also cuts the body half way (the player
// looks at another app, the Wi-Fi changes hands), and that rejects the read with "Load failed". Here the file is asked for again, once
// the page is on screen and online. how: 'json' or 'arrayBuffer'. Gives { r, body }, body undefined when the server says no.
async function bootFile(url, how, tries = 6) {
  for (let i = 1; ; i++) {
    const r = await bootFetch(url);
    if (!r.ok) return { r };
    try { return { r, body: await r[how]() }; }
    catch (e) { if (i >= tries || e instanceof SyntaxError) throw e; }
    while (document.hidden || navigator.onLine === false) await new Promise(ok => setTimeout(ok, 250));
    await new Promise(ok => setTimeout(ok, 200 * i));
  }
}
// Keep the exact engine source for this document. Emscripten starts both its initial and late pthreads
// from currentScript.src; a late thread must work even if the HTTP cache or the network is gone.
async function loadEngineScript(url) {
  const { r, body } = await bootFile(url, 'arrayBuffer');
  if (!r.ok) throw Error(`HTTP ${r.status} fetching ${url}`);
  const src = URL.createObjectURL(new Blob([body], { type: 'application/javascript' }));
  const script = document.createElement('script');
  try {
    await new Promise((resolve, reject) => {
      script.onload = resolve;
      script.onerror = () => reject(Error(`Could not load engine script ${url}`));
      script.src = src;
      document.head.append(script);
    });
    if (typeof Mafia2 !== 'function') throw Error(`Missing engine factory in ${url}`);
  } catch (e) {
    URL.revokeObjectURL(src);
    throw e;
  } finally {
    script.remove();
  }
  // Keep the object URL alive for future pthreads. The browser releases it when the document is unloaded.
}

{
  const nativeFetch = window.fetch.bind(window);
  window.fetch = async (input, init) => {
    const url = typeof input === 'string' ? input : input?.url || '';
    const m = /\/out\/(?:small\/)?mafia2(\.deferred)?\.wasm(\?|$)/.exec(url);
    const key = m && (m[1] ? 'deferred' : 'primary');
    const method = (init?.method || (typeof input === 'object' && input?.method) || 'GET').toUpperCase();
    const r = key && method === 'GET' ? await bootFetch(input, init, 3) : await nativeFetch(input, init);
    if (!key || method !== 'GET' || !r.ok || !r.body || engineDl.mods[key]?.done) return r;
    const mod = engineDl.mods[key] = { got: 0, done: 0, start: performance.now() };
    if (key === 'primary') window.rnRum?.engine(r);
    const ended = () => { mod.done = performance.now(); if (key === 'primary') window.rnRum?.mark('engine'); };
    // Safari: count the bytes as they pass, never a clone. From 26.4 to 27.0 the clone's byte reader below kills the tab when it reaches the
    // end (bugs.webkit.org 319189, fixed for 27.2): no iPhone or Mac on 26.5-27.0 reached a picture. It keeps no compiled code to lose.
    if (/AppleWebKit/.test(navigator.userAgent) && !/Chrom(e|ium)\//.test(navigator.userAgent) && typeof TransformStream === 'function')
      return new Response(r.body.pipeThrough(new TransformStream({ transform(c, out) { mod.got += c.byteLength; out.enqueue(c); }, flush: ended })), { status: r.status, headers: r.headers });
    // Count a clone and hand the browser's own response on: a Response made here has no cache entry behind it, and Chrome
    // then never stores the module's optimized code. One 64 KB buffer reads the whole clone: the default reader makes a new
    // one per chunk, 112 MB of garbage during the boot (renderer peak 400-521 MB against 339-350, 3 runs each, M4).
    (async () => {
      const body = r.clone().body;
      let reader, buf = new Uint8Array(65536);
      try { reader = body.getReader({ mode: 'byob' }); } catch { reader = body.getReader(); buf = null; }   // no byte streams here
      for (let c; !(c = await reader.read(buf ?? undefined)).done;) { mod.got += c.value.byteLength; if (buf) buf = new Uint8Array(c.value.buffer); }
      ended();
    })().catch(() => {});
    return r;
  };
}
// What the boot is waiting on, measured: engine bytes (both modules: the game calls into the deferred one right after
// main, so it waits on it), compile time, then the game's own reads (host telemetry) up to the main menu. The game's
// boot to its menu is a chain of small serialized reads (live 2026-12-15, cold, fresh profile: 22 reads at the first
// frame, 335 when reads first go idle at the menu), so one bar runs from page load to the menu: engine 0-40%, then reads.
// After that the line comes back only while the game stops drawing to wait on data.
const BOOT_READS_TO_MENU = 335;
let engineReadyAt = 0, deferredLiveAt = 0, stallSeen = 0, bootDone = false, lastReadAt = 0, lastReads = 0;
const ioHist = [];
const mb = b => (b / 1048576).toFixed(1);
setInterval(() => {
  const now = performance.now(), st = card?.dataset.state, h = readHostTelem(window.rnModule);
  if (h) {
    ioHist.push([now, h.reads, h.read_kb, h.presents]);
    while (ioHist.length > 2 && now - ioHist[0][0] > 1200) ioHist.shift();
    if (h.reads !== lastReads) { lastReads = h.reads; lastReadAt = now; }
    if (presented && h.reads && now - lastReadAt > 2000) { bootDone = true; window.rnRum?.mark('menu'); }   // first idle after the first frame: the menu is up
  }
  if (!card || st === 'error' || st === 'closed' || card.classList.contains('byo')) return ui.tele(false);
  if (!bootDone) {
    const { primary: P, deferred: D } = engineDl.mods, got = (P?.got || 0) + (D?.got || 0), t = engineDl.total;
    const base = (t ? 0.35 * Math.min(1, got / t) : 0) + (engineReadyAt ? 0.02 : 0) + (deferredLiveAt ? 0.03 : 0);
    const secs = from => `${((now - from) / 1000).toFixed(1)} s`;
    if (gpuSettle.state === 'loading' && !presented && engineReadyAt) {
      ui.sweep(now * 4096);
      return ui.tele(true, 'Preparing graphics', 'compiling shaders', null);
    }
    if (h?.reads) {
      const frac = 0.4 + 0.6 * Math.min(0.99, h.reads / BOOT_READS_TO_MENU);
      return ui.tele(true, 'Loading game data', `${h.reads} files   ${mb(h.read_kb * 1024)} MB`, frac);
    }
    if (presented) return ui.tele(false);
    if (!P) return ui.tele(true, 'Preparing', '', 0);
    if (!P.done || (D && !D.done)) return ui.tele(true, 'Downloading the engine', t ? `${mb(got)} / ${mb(t)} MB` : `${mb(got)} MB`, base);
    if (!engineReadyAt) return ui.tele(true, 'Compiling the engine', secs(P.done), base);
    if (D && !deferredLiveAt) return ui.tele(true, 'Compiling the engine', secs(D.done), base);
    return ui.tele(true, 'Starting the engine', '', Math.max(base, 0.38));
  }
  const a = ioHist[0];
  if (h && a && now - a[0] > 900 && h.presents - a[3] < 3 && h.reads > a[1]) stallSeen = now;
  if (!h || now - stallSeen > 1200) return ui.tele(false);
  const rate = a && now > a[0] ? (h.read_kb - a[2]) * 1024 / ((now - a[0]) / 1000) : 0;
  ui.sweep(h.read_kb * 1024);
  ui.tele(true, 'Loading game data', `${mb(rate)} MB/s   ${mb(h.read_kb * 1024)} MB`, null);
}, 200);
// Hook for other lanes (Quick Resume, native menus): a game-styled line at the bottom, never a dev banner.
window.rnShell = {
  get dev() { return isDev(); },
  toast(text, ms = 2600) {
    if (!toastEl) return;
    toastEl.textContent = String(text || '');
    toastEl.classList.add('on');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => toastEl.classList.remove('on'), ms);
  },
};
function focusGame() { if (window.rnFeedback?.isOpen?.()) return; try { activeScreen()?.focus({ preventScroll: true }); } catch { activeScreen()?.focus(); } }
// One gesture does what a console's "Press Start" does: keyboard (Esc to the game), sound, mouse.
function engage() {
  if (card?.dataset.state === 'closed') { location.reload(); return; }   // Play after Exit Game: a fresh start
  if (engaged || card?.dataset.state === 'error') return;
  engaged = true;                                  // windowed; full screen only on [fs] or F11 (maintainer 2026-12-15)
  if (inputCtl?.isExclusive?.()) {
    // Same request as every re-capture (input.js requestLock: raw counts, as DirectInput reads them). The first lock used to
    // ask for accelerated movement, so mouse speed changed after the first Esc.
    inputCtl.requestLock();
  }
  focusGame();
  setCard(presented ? 'gone' : 'starting');
}
card?.addEventListener('click', () => engage());
// Any key on the card starts the game, like a title screen; the key is not passed on to the game.
addEventListener('keydown', e => {
  if (e.code === 'Backquote' && e.ctrlKey && e.shiftKey && !e.repeat) { e.preventDefault(); setDev(!isDev()); return; }
  if (agentMode || engaged || !card || card.dataset.state === 'gone' || card.dataset.state === 'error') return;
  if (e.metaKey || e.ctrlKey || e.altKey || /^(Tab|Escape|F5|F12)$/.test(e.code) || e.target.closest?.('#byo')) return;
  e.preventDefault(); e.stopPropagation();
  if (!e.repeat) engage();
}, true);
if (qs.get('hud') === '0') document.body.classList.add('nohud');
if (qs.get('log') === '1' && logDrawer) logDrawer.classList.add('open');
logToggle?.addEventListener('click', () => { logDrawer?.classList.toggle('open'); logToggle.blur(); if (!logDrawer?.classList.contains('open')) focusGame(); });
helpToggle?.addEventListener('click', () => { helpPopover?.classList.toggle('open'); helpToggle.blur(); if (!helpPopover?.classList.contains('open')) focusGame(); });
document.addEventListener('pointerdown', e => {
  if (helpPopover?.classList.contains('open') && !helpPopover.contains(e.target) && e.target !== helpToggle) {
    helpPopover.classList.remove('open');
    focusGame();
  }
});
let jumpWait = 0;
window.rnJumpChapter = spec => {
  const M = window.rnModule;
  const s = String(spec || '').trim();
  if (!s || !M || !M._rn_chapter_buf || !M._rn_chapter_jump) return false;
  const ptr = M._rn_chapter_buf() >>> 0;
  const bytes = new TextEncoder().encode(s.slice(0, 63));
  M.HEAPU8.set(bytes, ptr);
  M.HEAPU8[ptr + bytes.length] = 0;
  // Every save fails while the player's profile has no name ([0x1ac0c54]+0x28, read at 0x11ca719 of mafia2.exe), and the game's own start
  // names it. A jump asked for before that waits for the main menu, and Enter answers the screens on the way.
  const u32 = a => M.HEAPU32[a >>> 2], named = () => { const m = u32(0x1ac0c54); return Boolean(m && M.HEAPU8[m + 0x28]); };
  const atMenu = () => { const g = u32(0x1cbac28), s = g && u32(g + 0x48); return Boolean(s && u32(s + 8) === u32(0x1ab6390) && u32(s + 12) === u32(0x1ab6394)); };
  clearTimeout(jumpWait);
  let film = performance.now();
  const later = () => { jumpWait = setTimeout(async () => {
    if (named() && atMenu()) { M._rn_chapter_jump(); return; }
    if (M._rn_scene?.() & 4) film = performance.now(); else if (!named() && performance.now() - film > 1500) await window.rnPadCtl?.finger.key(0x1c);      // the logos stay: rn_scene_skip called in their first half second left the game on black
    later();
  }, 400); };
  const ok = named() ? Boolean(M._rn_chapter_jump()) : (later(), true);
  if (ok && !presented) { presented = true; setCard('gone'); }
  if (ok && chapterSel) {
    if ([...chapterSel.options].some(o => o.value === s)) chapterSel.value = s;
  }
  return ok;
};
if (chapterSel) {
  const mCh = /(?:^|,)RN_CHAPTER=([^,]+)/.exec(qs.get('env') || '');
  const initCh = qs.get('chapter') || (mCh ? mCh[1] : '');
  if (initCh) chapterSel.value = initCh;
  chapterSel.addEventListener('change', () => {
    const val = chapterSel.value;
    if (val && window.rnModule?._rn_chapter_jump && window.rnJumpChapter(val)) {
      const next = new URL(location.href);
      next.searchParams.set('chapter', val);
      history.replaceState(null, '', next.toString());
      chapterSel.blur();
      try { activeScreen()?.focus({ preventScroll: true }); } catch { activeScreen()?.focus(); }
      return;
    }
    const next = new URL(location.href);
    next.searchParams.delete('chapter');
    const kvs = (next.searchParams.get('env') || '').split(',').filter(Boolean).filter(k => !k.startsWith('RN_CHAPTER='));
    if (val) next.searchParams.set('chapter', val);
    if (kvs.length) next.searchParams.set('env', kvs.join(','));
    else next.searchParams.delete('env');
    location.href = next.toString();
  });
}
const MAX_RENDER_W = 1920, MAX_RENDER_H = 1080;
const RES_PRESETS = { '720p': [1280, 720], '1080p': [1920, 1080] };
function parseResParam(v) {
  if (!v) return null;
  const k = v.toLowerCase();
  if (RES_PRESETS[k]) return RES_PRESETS[k];
  if (k === '1440p' || k === '4k') return [MAX_RENDER_W, MAX_RENDER_H];
  const m = /^(\d{3,4})x(\d{3,4})$/i.exec(k);
  if (!m) return null;
  const w = Math.min(MAX_RENDER_W, Number(m[1])), h = Math.min(MAX_RENDER_H, Number(m[2]));
  return (w >= 640 && h >= 480) ? [w & ~1, h & ~1] : null;
}
// Two presets set the defaults; ?res= ?aa= ?af= ?fps= ?gpupresent= still override each knob.
// quality (default): 1920x1080, SMAA 1x, 16x AF, display rate. perf (?preset=perf): 1280x720, AA off (no SMAA/FXAA targets),
// 4x AF, 30 fps to start; a computer then tries 60 and keeps it if frames arrive on time (OWNER 2026-12-27; phones stay at 30),
// RN_FILECACHE_MB=48 (host file cache 160 -> 48 MiB) for 8 GB machines and integrated GPUs. A new profile starts with the game's
// own APEX PhysX default (Off, RN_APEX_DEFAULT=0; Options still offers High) and no WebGPU PhysX device (RN_PHYSX_GPU=0); the
// warmer waits for 5 s without a demand read instead of 0.4 s (1 s for a place the player is about to reach).
const PRESETS = {
  quality: { res: '1080p', aa: 'smaa', af: '16', env: {} },
  perf: { res: '720p', aa: '0', af: '4', fps: '30', env: { RN_PARK: '1', RN_FILECACHE_MB: '24', RN_DROP_MIP0: '1', RN_APEX_DEFAULT: '0', RN_PHYSX_GPU: '0', RN_CUBEMAP_DIV: '1' } },
};
// A machine with <=4 cores or <=4 GB RAM is treated as low-end: it starts on the lighter 'perf' preset so the first
// minutes of play are not fighting a 1080p/SMAA/16x-AF budget it cannot sustain. An explicit ?preset= always wins, and
// the choice is remembered so a relaunch does not have to re-probe the device.
const isLowEnd = (navigator.hardwareConcurrency ?? 4) <= 4 || (navigator.deviceMemory ?? 8) <= 4;
let storedPreset = null;
try { storedPreset = localStorage.getItem('rn_preset'); } catch {}
let presetName = qs.get('preset') === 'perf' ? 'perf'
  : (qs.get('preset') === 'quality' ? 'quality'
    : (storedPreset === 'perf' ? 'perf' : (storedPreset === 'quality' ? 'quality' : (isLowEnd ? 'perf' : 'quality'))));
let preset = PRESETS[presetName];
const knob = k => qs.get(k) ?? preset[k];
if (presetSel) {
  presetSel.value = presetName === 'perf' ? 'perf' : '';
  presetSel.addEventListener('change', () => {
    const next = new URL(location.href);
    for (const k of ['preset', 'res', 'aa', 'af', 'fps']) next.searchParams.delete(k);
    if (presetSel.value) next.searchParams.set('preset', presetSel.value);
    try { localStorage.setItem('rn_preset', presetSel.value || 'quality'); } catch {}
    location.href = next.toString();
  });
}
let resDims = parseResParam(knob('res'));
if (resSel) {
  const rVal = (knob('res') || '').toLowerCase();
  resSel.value = rVal === '720p' ? '720p' : '';
  resSel.addEventListener('change', () => {
    const next = new URL(location.href);
    next.searchParams.set('res', resSel.value || '1080p');
    location.href = next.toString();
  });
}
if (aaSel) {
  const aaQ = knob('aa');
  aaSel.value = aaQ === '0' || aaQ === 'off' ? '0' : aaQ === 'fxaa' ? 'fxaa' : '';
  aaSel.addEventListener('change', () => {
    const next = new URL(location.href);
    next.searchParams.set('aa', aaSel.value || 'smaa');
    location.href = next.toString();
  });
}
// Silent defaults: GPU PhysX, queued GPU and, on quality, one frame per screen refresh in order ('raf'), which is what the game itself asks
// Direct3D for (interval 0). The JIT timer it replaces claimed 60 fps and showed 47 to 57 (census/FEEL_2026-12-28.md); ?gpupace=jit still asks for it.
// Any explicit ?gpupresent= / ?gpupace= / ?jit=0 / ?physxgpu=0 / ?env=NAME=... still wins, for agents and A/B runs.
const gpuPace = qs.get('gpupace') ?? (qs.get('jit') === '1' ? 'jit' : null);
let compatGpu = false, webglGpu = false;
const forceWebGL = qs.get('gpu') === 'webgl2' || qs.get('webgl') === '1';
// The player's language, as the game names its folders: the last one chosen in the game's menu (host/language.inc), else the browser's. host/files.c overlays the files of that language on the English ones;
// a language whose files are not there plays in English, so nothing here lists which ones exist.
globalThis.rnLang = (() => { try { return localStorage.getItem('rn-lang'); } catch { return null; } })() || (t => ({ cs: 'cz', es: 'spa' })[t] || t)((navigator.language || 'en').toLowerCase().split('-')[0]);
const ENV_DEFAULTS = { RN_LANG: rnLang, RN_GPU_QUEUED: '1', RN_PHYSX_GPU: qs.get('physxgpu') === '0' ? '0' : '1' };
if (presentSel) {
  presentSel.value = gpuPace === 'jit' ? 'jit' : (qs.get('gpupresent') || 'raf');
  presentSel.addEventListener('change', () => {
    const next = new URL(location.href);
    next.searchParams.delete('gpupresent'); next.searchParams.delete('gpupace');
    if (presentSel.value === 'jit') next.searchParams.set('gpupace', 'jit'); else next.searchParams.set('gpupresent', presentSel.value);
    location.href = next.toString();
  });
}

let inputCtl = null;
const fsElement = () => document.fullscreenElement || document.webkitFullscreenElement || null;
function toggleFullscreen() {
  try {
    if (fsElement()) {
      const ex = document.exitFullscreen || document.webkitExitFullscreen;
      if (ex) Promise.resolve(ex.call(document)).catch(() => {});
    } else {
      const root = document.documentElement;
      const req = root.requestFullscreen || root.webkitRequestFullscreen;
      if (req) Promise.resolve(req.call(root)).catch(() => {});
    }
  } catch {}
}
function syncFullscreen() {
  const on = Boolean(fsElement());
  document.body.classList.toggle('fs', on);
  if (fsToggle) {
    fsToggle.textContent = on ? '[win]' : '[fs]';
    fsToggle.setAttribute('aria-pressed', String(on));
  }
  // Cloud-gaming pattern (Keyboard Lock API, Chromium): in full screen Esc reaches the game's pause menu,
  // and holding Esc leaves full screen. Safari has no Keyboard Lock and keeps its own Esc behaviour.
  try {
    // Windows and Linux: Ctrl is a game key, so Ctrl+W/R/S/D while moving would close or reload the tab. Locked keys go to
    // the game. Not Tab, so Alt+Tab still leaves.
    if (on) Promise.resolve(navigator.keyboard?.lock?.(['Escape', 'KeyW', 'KeyA', 'KeyS', 'KeyD', 'KeyQ', 'KeyE', 'KeyR', 'KeyF', 'KeyN', 'KeyT', 'KeyP'])).catch(() => {});
    else navigator.keyboard?.unlock?.();
  } catch {}
  focusGame();
}
// Windowed (or a browser without Keyboard Lock): closing a running game asks first.
addEventListener('beforeunload', e => {
  if (agentMode || !engaged || !presented || card?.dataset.state === 'error') return;
  e.preventDefault(); e.returnValue = '';
});
fsToggle?.addEventListener('click', () => { fsToggle.blur(); toggleFullscreen(); });
document.addEventListener('fullscreenchange', syncFullscreen);
document.addEventListener('webkitfullscreenchange', syncFullscreen);
addEventListener('keydown', e => {
  if (e.code === 'F11' && !e.repeat && !e.metaKey && !e.ctrlKey && !e.altKey) {
    e.preventDefault();
    toggleFullscreen();
  } else if (e.code === 'F7' && isDev() && !e.repeat && !e.metaKey && !e.ctrlKey && !e.altKey && chapterSel) {
    e.preventDefault();
    if (document.pointerLockElement) (inputCtl?.exitLock ? inputCtl.exitLock() : document.exitPointerLock?.());
    chapterSel.focus();
  }
});
bar?.addEventListener('dblclick', e => {
  if (!e.target?.closest?.('button')) toggleFullscreen();
});
mainEl?.addEventListener('dblclick', e => {
  if (e.target !== activeScreen()) return;
  // Never hijack rapid-fire clicks during exclusive mouse / pointer-lock gameplay.
  const locked = document.pointerLockElement || document.webkitPointerLockElement;
  if (!locked && !inputCtl?.isExclusive()) toggleFullscreen();
});
let lastPresents = 0, lastTelemAt = 0;
const DIAG_LOG_MAX = 2000, DIAG_TELEM_MAX = 1200;
const diagLog = [], diagTelem = [];
const DIAG_TELEM_COLS = ['t', 'fps', 'presents', 'gpuWaitMs', 'vsyncMs', 'readMs', 'gilMainMs', 'idleMainMs', 'ioReads', 'ioKb', 'starves', 'audioFill', 'audioSil', 'audioResyncs', 'audioPeak'];
let audioCtl = null;
function readHostTelem(M) {
  if (!M || !M._rn_telem_addr) return null;
  try {
    const a = M._rn_telem_addr() >>> 0;
    const f = new Float64Array(M.HEAPU8.buffer, a, 10);
    const u = new Uint32Array(M.HEAPU8.buffer, a + 80, 11);
    return {
      gpu_wait_ms: +f[0].toFixed(1), gil_main_ms: +f[1].toFixed(1), gil_other_ms: +f[2].toFixed(1),
      read_ms: +f[3].toFixed(1), idle_main_ms: +f[4].toFixed(1), hold_main_max_ms: +f[5].toFixed(1),
      hold_other_max_ms: +f[6].toFixed(1), vsync_ms: +f[7].toFixed(1), gpu_read_ms: +f[8].toFixed(1), save_ms: +f[9].toFixed(1),
      presents: u[0] >>> 0, reads: u[1] >>> 0, read_kb: u[2] >>> 0, stream_pm: u[3] >>> 0,
      starves: u[4] >>> 0, starve_buf: u[5] >>> 0, clock_calls: u[6] >>> 0, gpu_reads: u[7] >>> 0,
      saves: u[8] >>> 0, save_kb: u[9] >>> 0, call_misses: M._rn_call_misses ? (M._rn_call_misses() >>> 0) : 0,
      heap_mib: Math.round(M.HEAPU8.byteLength / 1048576),
    };
  } catch { return null; }
}
function readAudioStats(M) {
  if (!M || !M._rn_audio_ring) return null;
  try {
    const hdr = M._rn_audio_ring() >>> 0;
    const H = new Uint32Array(M.HEAPU8.buffer, hdr, 12);
    return {
      state: audioCtl?.ctx?.state || null, sampleRate: audioCtl?.ctx?.sampleRate || null,
      written: H[0] >>> 0, played: H[1] >>> 0, ringFrames: H[3] >>> 0, silence: H[4] >>> 0,
      resyncs: H[5] >>> 0, peak: H[6] >>> 0, clipped: H[7] >>> 0, skipped: H[8] >>> 0,
      overwritten: H[9] >>> 0, fill: H[10] >>> 0, maxDrift: H[11] >>> 0,
    };
  } catch { return null; }
}
function readPaceSummary() {
  const P = globalThis.RN_PACE;
  if (!P || !P.iv) return null;
  const n = Math.min(P.n | 0, P.iv.length);
  if (n <= 0) return { n: 0, shown: P.shown | 0 };
  const vals = Array.from(P.iv.subarray(0, n)).filter(x => x > 0 && Number.isFinite(x)).sort((a, b) => a - b);
  if (!vals.length) return { n, shown: P.shown | 0 };
  const pct = p => +vals[Math.min(vals.length - 1, Math.floor(vals.length * p))].toFixed(2);
  return { n: vals.length, shown: P.shown | 0, p50: pct(0.5), p95: pct(0.95), p99: pct(0.99), max: +vals[vals.length - 1].toFixed(2) };
}
window.rnPace = readPaceSummary;   // agents: frame pacing p50/p95/p99/max (tools/ship.sh smoke probe)
window.rnReportData = async () => {
  const M = window.rnModule || null, c = activeScreen();
  let gpu = null;
  try { gpu = window.rnGpu?.diagDump ? await window.rnGpu.diagDump() : (window.rnGpu?.cacheStats ? { cacheStats: await window.rnGpu.cacheStats() } : null); } catch (e) { gpu = { error: String(e) }; }
  return {
    format: 'mafia2-diag-1',
    date: new Date().toISOString(),
    uptimeMs: Math.round(performance.now()),
    url: location.href,
    ua: navigator.userAgent,
    screen: `${innerWidth}x${innerHeight} dpr=${devicePixelRatio}`,
    canvas: c ? { w: c.width, h: c.height, cw: c.clientWidth, ch: c.clientHeight, gameW: c.dataset?.gameW || null, gameH: c.dataset?.gameH || null } : null,
    status: statusLine?.textContent || '',
    pace: readPaceSummary(),
    host: readHostTelem(M),
    audio: readAudioStats(M),
    gpu,
    rum: window.rnRum?.snapshot('diag') || null,
    telemCols: DIAG_TELEM_COLS,
    telem: diagTelem.slice(),
    log: diagLog.slice(),
  };
};
window.rnReport = async () => {
  const data = await window.rnReportData();
  const name = `mafia2-diag-${data.date.replace(/[:.]/g, '-')}.json`;
  const blob = new Blob([JSON.stringify(data)], { type: 'application/json' });
  const a = document.createElement('a');
  a.href = URL.createObjectURL(blob); a.download = name; a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 10000);
  log(`diag: saved ${name} (${(blob.size / 1024).toFixed(1)} KB)`);
};
diagBtn?.addEventListener('click', () => { diagBtn.blur(); focusGame(); window.rnReport().catch(e => log('diag failed: ' + e)); });
addEventListener('keydown', e => {
  if (e.code === 'F10' && !e.repeat && !e.metaKey && !e.ctrlKey && !e.altKey) {
    e.preventDefault(); e.stopPropagation();
    window.rnReport().catch(err => log('diag failed: ' + err));
  }
}, true);
function startTelem(M) {
  if (!telemLine || !M._rn_telem_addr) return;
  setInterval(() => {
    try {
      const a = M._rn_telem_addr() >>> 0;
      const f = new Float64Array(M.HEAPU8.buffer, a, 10);
      const u = new Uint32Array(M.HEAPU8.buffer, a + 80, 11);
      const now = performance.now(), presents = u[0] >>> 0;
      const dt = lastTelemAt ? (now - lastTelemAt) / 1000 : 0;
      const fpsNum = dt > 0 ? (presents - lastPresents) / dt : 0;
      const fps = fpsNum.toFixed(1);
      lastPresents = presents; lastTelemAt = now;
      if (fpsPill && presents > 0) {
        const ms = fpsNum > 0.1 ? (1000 / fpsNum).toFixed(1) : '--';
        fpsPill.textContent = `${fps} fps · ${ms} ms`;
        fpsPill.dataset.tier = fpsNum >= 56 ? 'hi' : fpsNum >= 38 ? 'mid' : 'lo';
      }
      const heap = (M.HEAPU8.byteLength / 1048576).toFixed(0);
      const miss = M._rn_call_misses ? (M._rn_call_misses() >>> 0) : 0;
      const sc = activeScreen();
      const gRes = sc?.dataset?.gameW && sc?.dataset?.gameH ? `${sc.dataset.gameW}x${sc.dataset.gameH} ` : '';
      telemLine.textContent = `${gRes}presents=${presents} heap=${heap}MiB io=${u[1]}(${u[2]}KB) gpu_wait=${f[0].toFixed(0)}ms miss=${miss}`;
      const au = readAudioStats(M);
      if (diagTelem.length >= DIAG_TELEM_MAX) diagTelem.shift();
      diagTelem.push([Math.round(now), +fpsNum.toFixed(1), presents, +f[0].toFixed(1), +f[7].toFixed(1), +f[3].toFixed(1), +f[1].toFixed(1), +f[4].toFixed(1), u[1] >>> 0, u[2] >>> 0, u[4] >>> 0, au ? au.fill : 0, au ? au.silence : 0, au ? au.resyncs : 0, au ? au.peak : 0]);
    } catch {}
  }, 500);
}
// A part > 1 chapter jump has no start checkpoint (host/chapter.inc clears C_Game+0xd4), so a death asks the save manager
// for a save that does not exist and the loading screen never ends. Write one with the engine's own SaveGame once the player
// is alive in the world (census/regress-2026-12-17-c1.md: SaveGame(1) then a kill respawns on the spot). Once per jump.
// Not while a cutscene or a script scene plays: a checkpoint written mid-scene restarts it, and after skipping the restarted
// scene the picture stayed black (2026-12-25).
let startCheckpoint = 0;
function scenePlaying() {
  const M = window.rnModule, H = M?.HEAPU8;
  if (!H) return false;
  const d = new DataView(H.buffer), u = a => d.getUint32(a, true), ok = p => p >= 0x10000 && p <= H.length - 0x18;
  if (H[0x1cc8c84]) return true;                                 // script scene (skipscriptscene)
  const m = u(0x1abe67c), head = ok(m) ? u(m + 0xc) : 0;         // CutsceneMgr and its std::map of loaded cutscenes
  if (!ok(head)) return false;
  let left = 256;
  const walk = n => ok(n) && !H[n + 0x15] && left-- > 0 && ((ok(u(n + 0x10)) && (u(u(n + 0x10) + 0x10) & 1) === 1) || walk(u(n)) || walk(u(n + 8)));
  return walk(u(head + 4));
}
function armStartCheckpoint() {
  clearInterval(startCheckpoint);
  let tries = 36;                                                // 3 minutes of play; time inside a scene does not count
  const id = startCheckpoint = setInterval(async () => {
    if (!globalThis.rnLua || scenePlaying()) return;
    if (!tries--) { clearInterval(id); if (startCheckpoint === id) startCheckpoint = 0; return; }
    const r = await globalThis.rnLua('local p=game.game:GetActivePlayer() if not p or (p.health or 0)<=0 then return "wait" end game.game:SaveGame(1) return "saved"').catch(() => null);
    if (r && r.err === 0 && r.out === 'saved' && startCheckpoint === id) { clearInterval(id); startCheckpoint = 0; log('chapter: start checkpoint written (SaveGame)'); }
  }, 5000);
}
function log(text) {
  console.log(text);
  if (String(text).includes('cleared C_Game+0xd4 debug-load save lock')) setTimeout(armStartCheckpoint, 15000);
  if (diagLog.length >= DIAG_LOG_MAX) diagLog.shift();
  diagLog.push(`[${(performance.now() / 1000).toFixed(2)}s] ${text}`);
  const follow = logPanel.scrollHeight - logPanel.clientHeight - logPanel.scrollTop < 4;
  logPanel.append(document.createTextNode(text + '\n'));
  while (logPanel.childNodes.length > 500) logPanel.firstChild.remove();
  if (follow) logPanel.scrollTop = logPanel.scrollHeight;
}
// Players see what happened, why and what to do (web/crash.js); the raw reason goes to the log, the error report (Save error
// report = rnReport) and, in dev mode, the error code line: stop() below.

// The game's own Exit Game (ExitProcess(0), host/main.c exits 0): back to the title, like closing the game window.
// #status 'stop' keeps Quick Resume from saving it and drops the last snapshot (web/snap.js), so Play boots fresh.
function closed() {
  window.rnCrash.disarm();
  log('Game closed');
  statusLine.dataset.state = 'stop';
  statusLine.textContent = 'CLOSED';
  if (document.pointerLockElement) (inputCtl?.exitLock ? inputCtl.exitLock() : document.exitPointerLock?.());
  if (fsElement()) Promise.resolve(document.exitFullscreen?.()).catch(() => {});
  engaged = false;
  setCard('closed');
  try { card?.focus({ preventScroll: true }); } catch {}
}
// Which engine this page runs; wantsSmallEngine() below explains the two.
const ENGINE_KEY = 'rn-engine';
let engineDir = '/out/';
const rememberSmallEngine = () => { try { localStorage.setItem(ENGINE_KEY, 'small'); return localStorage.getItem(ENGINE_KEY) === 'small'; } catch { return false; } };
function stop(reason) {
  if (card?.dataset.state === 'closed') return;   // teardown noise after a clean exit
  const halt = [...logPanel.childNodes].reverse().find(n => n.textContent.startsWith('STOP '));
  if (halt) reason = halt.textContent.split(' context ')[0];
  // Program files of two releases in one page (the version cookie moved while it loaded: a release spreading over the edge, a second
  // tab), or a thread's script lost on the way. The engine cannot start; one reload gets a whole release. Once a minute at most, so
  // a real fault still shows its card.
  if (stop.reloading) return;                     // every thread reports it
  if (!presented && /LinkError|the worker did not start/.test(reason)) {
    let last = Date.now(); try { last = +sessionStorage.getItem('rn-mixed') || 0; sessionStorage.setItem('rn-mixed', Date.now()); } catch {}
    if (Date.now() - last > 60000) { stop.reloading = true; window.rnRum?.fail('MIXED', reason); window.rnCrash.disarm(); setTimeout(() => location.reload(), 1500); return; }
  }
  // The browser refused the full engine's reservation: come back once with the small one instead of an error card.
  if (!presented && engineDir === '/out/' && qs.get('engine') !== 'full' && /WebAssembly\.Memory|could not allocate memory/i.test(reason)) {
    let tried = true; try { tried = localStorage.getItem(ENGINE_KEY) === 'small'; } catch {}
    if (!tried && rememberSmallEngine()) { stop.reloading = true; window.rnRum?.fail('MEMORY', reason); window.rnCrash.disarm(); setTimeout(() => location.reload(), 300); return; }
  }
  log('Stopped • ' + reason);
  if (!window.rnCrash.show(reason, { dev: isDev() })) return;
  if (document.pointerLockElement) (inputCtl?.exitLock ? inputCtl.exitLock() : document.exitPointerLock?.());
  if (errQuickLoad) {
    errQuickLoad.hidden = true;
    window.rnSnap?.hasQuickSave?.().then(ok => { if (ok) errQuickLoad.hidden = false; }).catch(() => {});
  }
}
errQuickLoad?.addEventListener('click', () => { window.rnSnap?.quickLoad?.(); });

// ---- Save States Drawer (F6) & Save Anywhere hotkeys (F5/F8/F9) ----
let snapThumbUrls = [];
function fmtAgo(ts) {
  if (!ts) return '';
  const s = Math.max(0, Math.round((Date.now() - ts) / 1000));
  if (s < 60) return `${s}s ago`;
  const m = Math.round(s / 60);
  if (m < 60) return `${m}m ago`;
  const h = Math.round(m / 60);
  return h < 48 ? `${h}h ago` : `${Math.round(h / 24)}d ago`;
}
async function renderSnapDrawer() {
  if (!snapGrid || !window.rnSnap?.listSlots) return;
  for (const u of snapThumbUrls) URL.revokeObjectURL(u);
  snapThumbUrls = [];
  if (autoRewindChk) autoRewindChk.checked = Boolean(window.rnSnap.getAutoRewind?.());
  const slots = await window.rnSnap.listSlots();
  snapGrid.textContent = '';
  for (const s of slots) {
    if (s.thumbUrl) snapThumbUrls.push(s.thumbUrl);
    const cardEl = document.createElement('div');
    cardEl.className = 'snapCard' + (s.exists && !s.valid ? ' stale' : '');
    const thumb = document.createElement('div');
    thumb.className = 'snapThumb';
    if (s.thumbUrl) {
      const img = document.createElement('img');
      img.src = s.thumbUrl;
      img.alt = s.label;
      thumb.append(img);
    } else {
      const empty = document.createElement('span');
      empty.textContent = s.exists ? 'No preview' : 'Empty slot';
      thumb.append(empty);
    }
    if (s.hotkey) {
      const badge = document.createElement('span');
      badge.className = 'badge';
      badge.textContent = s.hotkey;
      thumb.append(badge);
    }
    const meta = document.createElement('div');
    meta.className = 'snapMeta';
    const title = document.createElement('strong');
    title.textContent = s.label;
    const sub = document.createElement('small');
    if (s.exists) {
      const mib = s.bytes ? `${Math.round(s.bytes / 1048576)} MiB` : '';
      const ago = fmtAgo(s.savedAt);
      sub.textContent = [!s.valid ? 'other build' : ago, mib].filter(Boolean).join(' · ');
    } else {
      sub.textContent = 'unused';
    }
    meta.append(title, sub);
    const actions = document.createElement('div');
    actions.className = 'snapActions';
    if (s.manual) {
      const saveBtn = document.createElement('button');
      saveBtn.type = 'button';
      saveBtn.textContent = s.exists ? 'Overwrite' : 'Save';
      saveBtn.disabled = !presented || statusLine?.dataset.state === 'stop';
      saveBtn.addEventListener('click', () => {
        if (window.rnSnap.saveSlot(s.id, s.label)) closeSnapDrawer();
      });
      actions.append(saveBtn);
    }
    if (s.exists) {
      const loadBtn = document.createElement('button');
      loadBtn.type = 'button';
      loadBtn.className = 'primary';
      loadBtn.textContent = 'Load';
      loadBtn.disabled = !s.valid;
      loadBtn.addEventListener('click', () => { window.rnSnap.loadSlot(s.id); });
      actions.append(loadBtn);
      const delBtn = document.createElement('button');
      delBtn.type = 'button';
      delBtn.className = 'del';
      delBtn.title = 'Delete snapshot';
      delBtn.textContent = '×';
      delBtn.addEventListener('click', async () => { await window.rnSnap.deleteSlot(s.id); renderSnapDrawer(); });
      actions.append(delBtn);
    }
    cardEl.append(thumb, meta, actions);
    snapGrid.append(cardEl);
  }
}
async function openSnapDrawer() {
  if (!snapDrawer || !window.rnSnap) return;
  window.rnSnap.suppressAutoSave?.();
  await window.rnSnap.capturePreview?.().catch(() => null);
  if (document.pointerLockElement) (inputCtl?.exitLock ? inputCtl.exitLock() : document.exitPointerLock?.());
  snapDrawer.classList.add('open');
  await renderSnapDrawer();
}
function closeSnapDrawer() {
  if (!snapDrawer?.classList.contains('open')) return;
  snapDrawer.classList.remove('open');
  window.rnSnap?.clearPreview?.();
  focusGame();
}
function toggleSnapDrawer() {
  if (snapDrawer?.classList.contains('open')) closeSnapDrawer();
  else openSnapDrawer();
}
savesBtn?.addEventListener('click', () => toggleSnapDrawer());
snapClose?.addEventListener('click', () => closeSnapDrawer());
snapDrawer?.addEventListener('click', e => { if (e.target === snapDrawer) closeSnapDrawer(); });
autoRewindChk?.addEventListener('change', () => {
  const on = window.rnSnap?.setAutoRewind?.(autoRewindChk.checked);
  window.rnShell?.toast?.(on ? 'Auto-Rewind enabled (45s)' : 'Auto-Rewind disabled');
});
addEventListener('keydown', e => {
  if (e.metaKey || e.ctrlKey || e.altKey || e.shiftKey) return;
  if (e.code === 'Escape' && snapDrawer?.classList.contains('open')) {
    e.preventDefault(); e.stopPropagation(); closeSnapDrawer(); return;
  }
  if (e.repeat) return;
  if (e.code === 'F5' && presented && statusLine?.dataset.state !== 'stop') {
    e.preventDefault(); e.stopPropagation();
    window.rnSnap?.quickSave?.();
  } else if (e.code === 'F6' && window.rnSnap) {
    e.preventDefault(); e.stopPropagation();
    toggleSnapDrawer();
  } else if (e.code === 'F8' && window.rnSnap) {
    e.preventDefault(); e.stopPropagation();
    window.rnSnap.rewind();
  } else if (e.code === 'F9' && window.rnSnap) {
    e.preventDefault(); e.stopPropagation();
    window.rnSnap.quickLoad();
  }
}, true);
// A slip of the page while the game is on screen (a lost pointer capture, a refused fullscreen or pointer lock) is not the game's
// end: it stopped 5 Android players on 2026-12-23. Engine and boot errors still stop.
const pageSlip = e => e instanceof DOMException && window.RN_PACE?.n > 0 && /^(InvalidState|NotAllowed|NotFound|Abort|Security|WrongDocument)Error$/.test(e.name) && (log('page: ' + e), true);
// The game runs in its workers, not in the page: an error of the page's own ends the game only if the pictures stop with it (an engine call
// that failed here leaves its thread waiting). In the field data 11 of 352 played Windows loads of main1222fb drew on behind the error card.
function pageFault(why) {
  const n = window.RN_PACE?.n;
  if (!n) return stop(why);                        // still loading: nothing else would say it
  log('page: ' + why);
  setTimeout(() => { if (document.hidden) pageFault(why); else if (window.RN_PACE.n - n <= 10) stop(why); }, 3000);
}
addEventListener('error', e => { if (!pageSlip(e.error)) pageFault(e.message); });
addEventListener('unhandledrejection', e => { if (pageSlip(e.reason)) e.preventDefault(); else pageFault(String(e.reason)); });

// A guest thread that dies takes the game with it; say why (ignore handled worker fallback errors). 5 of the 11 stops of
// main1224s with a reason said only "Worker error": name the script and the line, and tell a script that never arrived
// (a plain Event, no ErrorEvent: the download failed) from one that crashed.
// Only the engine's own threads can end the game. A worker the game lives without says so where it is made, { helper: true }: whoever made it
// hears the error and the game plays on (2026-12-26: a full disk ended the epoch log, and its closing workers put the error card over a live game).
window.Worker = class extends Worker {
  constructor(url, opts) {
    super(url, opts);
    const file = opts?.name === 'em-pthread' ? 'mafia2.js' : String(url).split(/[?#]/)[0].split('/').pop().slice(0, 40);
    this.addEventListener('error', e => {
      if (opts?.helper) { e.preventDefault(); return log(`helper ${file}: ${e.message || 'did not load'}`); }
      if (e.defaultPrevented) return;
      if (!(e instanceof ErrorEvent)) return stop(`Failed to fetch ${file}: the worker did not start`);
      stop(`${e.message || 'Worker error'} (${file}:${e.lineno || 0})`);
    });
  }
};

function probeWebGL2() {
  return window.rnCrash?.probeWebGL2?.({ allowSoftware: qs.get('allowsw') === '1' }) || null;
}

// What has no fallback, named one by one before anything of the game is downloaded.
async function requirements() {
  const syncErr = window.rnCrash.syncNeed();
  if (syncErr) throw Error(syncErr.replace(/^Error:\s*/, ''));
  const no = (code, text) => { throw Error(`REQ ${code}: ${text}`); };
  const ua = navigator.userAgent, ios = /iPhone|iPad|iPod/.test(ua) || (/Macintosh/.test(ua) && navigator.maxTouchPoints > 1), edge = /Edg\//.test(ua), opr = /OPR\//.test(ua);
  const win = /Windows/.test(ua), firefox = /Firefox\//.test(ua), safari = isWebKit && /Macintosh/.test(ua);
  const inApp = window.rnCrash.inApp();
  const INAPP_MSG = 'Open this link in Chrome, Edge, or Safari — in-app browsers block the graphics and memory Mafia II needs.';
  const ask = async o => { try { return navigator.gpu ? await navigator.gpu.requestAdapter(o) : null; } catch { return null; } };
  // Reuse adapter + client-hints probes started at t=0 in index.html (0 ms wait on valid machines).
  const bitsP = window.__rnBitsP || (win ? navigator.userAgentData?.getHighEntropyValues?.(['bitness', 'wow64']).catch(() => null) : Promise.resolve(null));
  const adapterP = forceWebGL || !navigator.gpu ? Promise.resolve(null) : (window.__rnAdapterP || (async () => (qs.get('gpucompat') === '1' && await ask({ featureLevel: 'compatibility' })) ||
    await ask({ powerPreference: 'high-performance' }) || await ask() || await ask({ featureLevel: 'compatibility' }))());
  const [bits, adapter] = await Promise.all([bitsP, adapterP]);
  if (win && (bits?.wow64 || bits?.bitness === '32' || /WOW64/.test(ua)))
    no('BITS', `This is a 32-bit browser, and the game needs nearly 2 GB of memory in one tab. Install the 64-bit version of ${firefox ? 'Firefox' : edge ? 'Edge' : 'Chrome'} and open this page there.`);
  if (forceWebGL || !adapter) {
    const glInfo = probeWebGL2();
    if (glInfo) {
      webglGpu = true;
      log(`gpu fallback: WebGL2 (${glInfo.renderer || 'hardware'})` + (forceWebGL ? ' [forced]' : !navigator.gpu ? ' [no navigator.gpu]' : ' [no WebGPU adapter]'));
      return glInfo;
    }
    if (!navigator.gpu) no('WEBGPU', inApp ? INAPP_MSG
      : ios ? 'WebGPU is unavailable in this browser. Update to iOS/iPadOS 26 (Safari 26) and turn off Lockdown Mode for this site, or open on a desktop computer.'
      : firefox ? `This Firefox has no WebGPU${win ? '. Update it to version 141 or later, or open' : ' on this computer. Open'} this page in Chrome or Edge.`
      : safari ? 'Safari on this Mac has no WebGPU: it comes with macOS 26, not with a Safari update. Open this page in Chrome or Edge. Already on macOS 26? Turn off Lockdown Mode for this site (Safari > Settings > Websites).'
      : 'This browser has no WebGPU. Use a current Chrome or Edge, Safari 26 or later, or Firefox 141 or later on Windows.');
  }
  // A compatibility-mode adapter (or ?gpucompat=1, which tests that path on any GPU): the shaders do the sRGB conversions.
  compatGpu = !webglGpu && (qs.get('gpucompat') === '1' || (!!adapter?.limits && 'maxStorageBuffersInVertexStage' in adapter.limits && !adapter.features?.has('core-features-and-limits')));
  if (!adapter) no('GPU', inApp ? INAPP_MSG
    : ios ? 'WebGPU is unavailable in this browser. Update to iOS/iPadOS 26 (Safari 26) and turn off Lockdown Mode for this site, or open on a desktop computer.'
    : /Windows/.test(ua) && /Chrome\//.test(ua) ? `Graphics acceleration is off or the graphics driver is blocked. Turn on “Use graphics acceleration when available” in ${edge ? 'edge' : opr ? 'opera' : 'chrome'}://settings/system, quit all browser windows completely and reopen, avoid Remote Desktop/VMs, and update the graphics driver if it still fails.`
    : safari ? 'Safari found no graphics card it can use. A virtual machine has none: open this page on the Mac itself, or try Chrome.'
    : firefox ? 'Firefox found no graphics card it can use for WebGPU. Update the graphics driver, or open this page in Chrome or Edge.'
    : 'WebGPU found no graphics adapter. Turn on hardware acceleration in the browser and update the graphics driver.');
  return adapter;
}
// First launch on a machine, nothing chosen in the URL: time a fixed 1080p shader load and take 720p only if the GPU
// clearly cannot hold the original look. The game's Options menu owns the resolution from then on.
function isIntegratedNonAppleGpu(textOrAdapter) {
  const text = typeof textOrAdapter === 'string' ? textOrAdapter
    : [textOrAdapter?.info?.vendor, textOrAdapter?.info?.architecture, textOrAdapter?.info?.device, textOrAdapter?.info?.description].filter(Boolean).join(' ').toLowerCase();
  if (!text || /\barc\b|apple/.test(text)) return false;
  return /(intel|qualcomm|adreno|mali|powervr|imagination|uhd graphics|iris|hd graphics|radeon(\(tm\))?\s+graphics|radeon\s+(vega|610m|680m|740m|760m|780m|880m|890m))/.test(text);
}
// A phone or tablet, whatever its GPU says. A desktop matches none of these three tests.
const phoneClass = () => matchMedia('(pointer: coarse) and (hover: none)').matches || /iPhone|iPad|Android/.test(navigator.userAgent) ||
  (navigator.platform === 'MacIntel' && navigator.maxTouchPoints > 1);
// Two engines of the same commit: /out/ reserves 1,792 MiB, /out/small/ 1,088 MiB (tools/ship.sh small; DS6 guest window 704 MiB + 384 MiB host). Decided
// before any download, so a small machine never fetches the big one. A machine whose tab was killed or refused the reservation
// remembers it. ?engine=small|full forces one. A server without /out/small/ gives the full engine.
function wantsSmallEngine() {
  const asked = qs.get('engine');
  if (asked) return asked === 'small';
  try { if (localStorage.getItem(ENGINE_KEY) === 'small') return true; } catch {}
  return phoneClass() || (typeof navigator.deviceMemory === 'number' && navigator.deviceMemory < 8);
}
// Weak fill-rate GPUs that miss 30 fps at 720p in field RUM (Intel gen-9: 3/75 fluid, p50=34-43 ms, p95=52 ms;
// gen-8: 0/3; Mali Bifrost: 0/3). Dropping to native 960x540 cuts pixel/fill-rate load 43.75% without touching quality.
function isWeakPerfGpu(adapter) {
  const info = adapter?.info || {};
  const text = [info.vendor, info.architecture, info.device, info.description].filter(Boolean).join(' ').toLowerCase();
  if (adapter?.isFallbackAdapter || info.isFallbackAdapter || /swiftshader|llvmpipe|software|microsoft basic/.test(text)) return true;
  if (adapter?.limits && 'maxStorageBuffersInVertexStage' in adapter.limits && !adapter.features?.has('core-features-and-limits')) return true;
  if (/\bintel\b/.test(text) && /\bgen-[789]\b/.test(text)) return true;
  return /\b(bifrost|midgard)\b|\badreno-5/.test(text);
}
async function autoPreset(adapter) {
  const info = adapter?.info || {};
  const text = [info.vendor, info.architecture, info.device, info.description].filter(Boolean).join(' ').toLowerCase();
  const cores = navigator.hardwareConcurrency || 0, mem = navigator.deviceMemory;
  // A phone or tablet takes 720p whatever its GPU says: the tests below let an iPhone (Apple GPU, which the integrated test
  // excludes; 6 cores; no navigator.deviceMemory on Safari) through to 1080p, and a phone's tab budget is ~1.5 GB of WebContent
  // (tools/phone/README.md).
  if (phoneClass())
    return ['perf', 'phone-class device'];
  if (adapter?.webgl2)
    return ['perf', 'WebGL2 renderer'];
  if (adapter?.isFallbackAdapter || info.isFallbackAdapter || /swiftshader|llvmpipe|software|microsoft basic/.test(text))
    return ['perf', 'software adapter'];
  // Chrome hands out a compatibility-mode adapter (D3D11, OpenGL ES) only to GPUs it will not run core WebGPU on.
  if (adapter?.limits && 'maxStorageBuffersInVertexStage' in adapter.limits && !adapter.features?.has('core-features-and-limits'))
    return ['perf', 'compatibility-mode adapter'];
  if (typeof mem === 'number' && mem < 8) return ['perf', `${mem} GB of memory`];
  if (cores && cores <= 4) return ['perf', `${cores} CPU threads`];
  // Integrated GPUs (Intel/AMD/Qualcomm/ARM, not Apple silicon or Intel Arc) are the safe 720p class: shared-memory bandwidth
  // and their slower shader compilers make 1080p stutter. Intel Arc is discrete and is measured like NVIDIA/AMD dGPUs.
  if (isIntegratedNonAppleGpu(text))
    return ['perf', 'integrated GPU'];
  const sig = ['v3', info.vendor || '', info.architecture || '', info.device || '', info.description || '', cores, mem || 0].join('|');
  const kept = (() => { try { return localStorage.getItem('rn-auto-preset'); } catch { return null; } })();
  const keptSig = (() => { try { return localStorage.getItem('rn-auto-preset-sig'); } catch { return null; } })();
  if ((kept === 'perf' || kept === 'quality') && (keptSig === sig || (kept === 'perf' && !keptSig)))
    return [kept, 'measured earlier'];
  const device = await adapter.requestDevice();
  try {
    // Warm driver/shader-cache init with a throwaway pipeline, then time a real shader compile and 16 1080p passes.
    const tiny = device.createShaderModule({ code: `@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
      return vec4f(0.0, 0.0, 0.0, 1.0); }
    @fragment fn fs() -> @location(0) vec4f { return vec4f(1.0); }` });
    await device.createRenderPipelineAsync({ layout: 'auto', vertex: { module: tiny }, fragment: { module: tiny, targets: [{ format: 'rgba8unorm' }] } });
    // Unique salt keeps the driver's on-disk shader cache from returning a stale precompiled pipeline, so compileMs
    // measures a real compile on this machine (and the saved signature avoids paying it again on later launches).
    const salt = (Math.random() * 0.999 + 0.001).toFixed(4), tc = performance.now();
    const module = device.createShaderModule({ code: `@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
      return vec4f(vec2f(f32((i << 1u) & 2u), f32(i & 2u)) * 2.0 - 1.0, 0.0, 1.0); }
    @fragment fn fs(@builtin(position) p: vec4f) -> @location(0) vec4f {
      var v = p.xy * 0.001 + f32(${salt}); for (var i = 0; i < 64; i++) { v = fract(v * 1.7 + v.yx * 0.3 + 0.1); } return vec4f(v, 0.0, 1.0); }` });
    const pipeline = await device.createRenderPipelineAsync({ layout: 'auto', vertex: { module }, fragment: { module, targets: [{ format: 'rgba8unorm' }] } });
    const compileMs = performance.now() - tc;
    const target = device.createTexture({ size: [1920, 1080], format: 'rgba8unorm', usage: GPUTextureUsage.RENDER_ATTACHMENT });
    const run = async passes => {
      const enc = device.createCommandEncoder();
      for (let i = 0; i < passes; i++) {
        const pass = enc.beginRenderPass({ colorAttachments: [{ view: target.createView(), loadOp: 'clear', storeOp: 'store' }] });
        pass.setPipeline(pipeline); pass.draw(3); pass.end();
      }
      const t = performance.now();
      device.queue.submit([enc.finish()]);
      await device.queue.onSubmittedWorkDone();
      return performance.now() - t;
    };
    await run(2);
    const ms = Math.min(await run(16), await run(16));   // the better of two: a busy moment must not cost the look
    // Only the load test decides: resolution changes fill cost, not compile cost (720p compiles the same pipelines), and
    // software compilers are caught by adapter name above. MacBook Air M5, cold Chrome: load 11 ms but compile 220 ms
    // (cold), which took it to 720p although it held 1080p at 51+ fps min on a cold district traverse.
    // M4 ~20 ms load; weak GPUs exceed 160 ms. Update thresholds only with measurements.
    const pick = ms > 160 ? 'perf' : 'quality';
    try {
      localStorage.setItem('rn-auto-preset', pick);
      localStorage.setItem('rn-auto-preset-sig', sig);
    } catch {}
    return [pick, `GPU load ${ms.toFixed(0)} ms, compile ${compileMs.toFixed(0)} ms`];
  } finally {
    try { device.destroy?.(); } catch {}
  }
}

async function boot() {
  // The tab was killed while playing: say so before loading it all again, or a phone falls into a crash loop. Restart boots.
  // With an epoch log (web/epoch.js) the first time goes straight back into the game instead.
  const lost = window.rnCrash.wasKilled && !await epochAfterKill();
  if (lost) rememberSmallEngine();
  if (lost && !agentMode) return stop('KILLED while the game was on screen');
  // Verify requirements (sync + client hints + WebGPU adapter) before starting any game download (boot.pack, /img/*, wasm, pipe_seed).
  let adapter;
  try { adapter = await requirements(); } catch (e) { return stop(String(e)); }
  if (!agentMode) window.rnCrash.arm();
  // Start every independent boot fetch/worker before the first await: the wasm shards compile while requirements,
  // auto-preset, Quick Resume, saves, images and the pack stream run, instead of after them (serial waterfall).
  const canvas = document.querySelector('#screen');
  const hostedP = bootFetch('/game/pc/mafia2.exe', { headers: { Range: 'bytes=0-1' } }).then(r => r.ok, () => false);
  const byoP = hostedP.then(h => h ? null : byoPick(card)).then(v => ({ ok: true, v }), e => ({ ok: false, e }));
  // The boot's reads in one download (tools/boot_pack.py; mafia2.cc serves it, serve_demo.py --pack), started now so it
  // runs beside the compile. No /boot.pack on the server: every read is a range fetch as before. ?pack=0 turns it off.
  // A second pack holds what the entry reads from the menu to its first street (tools/street.<entry>.req, tools/boot_pack.py --packs): it downloads behind the first one,
  // while the legal screen, the logos and the menu run. ?chapter= names it; the main menu has the files every entry reads.
  // /packs.json lists what this server has (serve_demo.py --packs); without it, /boot.pack alone, as before.
  let presetKnown, engineHere;
  const presetKnownP = new Promise(ok => { presetKnown = ok; }), engineHereP = new Promise(ok => { engineHere = ok; });
  const packListP = bootFetch('/packs.json').then(r => r.ok ? r.json() : []).catch(() => []);
  const packsP = Promise.all([packListP, presetKnownP]).then(([list]) => {
    const has = name => list.includes(name);
    const lean = presetName === 'perf' && qs.get('lean') !== '0' && !/RN_DROP_MIP0/.test(location.search) && has('boot.lean.pack') ? '.lean' : '';
    const entry = /^\s*(free|\d+)/.exec(qs.get('chapter') || '')?.[1] || 'menu', street = `street.${entry}${lean}.pack`;
    return { packs: [`/boot${lean}.pack`, ...(qs.get('street') !== '0' && has(street) ? ['/' + street] : [])], lean: Boolean(lean) };
  });
  const packWorker = qs.get('pack') !== '0' ? startPack(packsP, engineHereP) : undefined;
  // publish.py tags the exact uploaded bytes, including Brotli. Local and older pages have no tags.
  const outTags = JSON.parse(document.querySelector('meta[name="m2-out"]')?.content || 'null');
  const outUrl = path => rnProgram(path) + (outTags?.[path] ? '?v=' + outTags[path] : '');
  const preferSmall = wantsSmallEngine();
  const engineP = (async () => {
    if (preferSmall) {
      try { await loadEngineScript(outUrl('/out/small/mafia2.js')); engineDir = '/out/small/'; }
      catch { log('small engine not on this server, using the full one'); }
    }
    if (engineDir === '/out/') await loadEngineScript(outUrl('/out/mafia2.js'));
    log(`engine ${engineDir === '/out/' ? 'full, 1792 MiB' : 'small'}`);
    return engineDir;
  })();
  globalThis.rnEngineDirP = engineP.catch(() => '/out/').then(rnProgram);   // web/snap.js: a snapshot belongs to the engine that wrote it
  const readyP = engineP.then(() => ({ ok: true }), e => ({ ok: false, e }));
  const imageManifestP = bootFile(outUrl('/out/images.json'), 'json').then(manifest => {
    if (!manifest.r.ok) throw Error('Missing guest image manifest');
    return manifest.body;
  });
  const imagesP = (async () => {
    const names = await imageManifestP;
    return Promise.all(names.map(async name => {
      const { r, body } = await bootFile('/img/' + encodeURIComponent(name.split('/').pop()), 'arrayBuffer');
      if (body) return [name, new Uint8Array(body)];
      const byoR = await byoP;
      if (byoR.ok) {
        const own = byoR.v?.images?.[name.split('/').pop()];
        if (own) return [name, own];
      }
      throw Error(name + ' HTTP ' + r.status);
    }));
  })().then(v => ({ ok: true, v }), e => ({ ok: false, e }));
  // wasm-split (tools/recomp/split_live.py or build_wasm.py --split) writes split.json next to mafia2.wasm.
  // 404 means an unsplit build: the loader then instantiates mafia2.wasm with no extra fetch, workers or proxies.
  //   ?split=after-primary (default) | after-present | lazy | eager | 0
  const splitFlag = qs.get('split');
  const splitMode = splitFlag && splitFlag !== '1' ? splitFlag : 'after-primary';
  const splitManifestP = splitFlag === '0' || (outTags && !outTags['/out/split.json'])
    ? Promise.resolve(null)
    : bootFetch(outUrl('/out/split.json')).then(r => r.ok ? r.json() : null).catch(() => null);
  // Kick off pipeline seed fetch in parallel with WASM compilation (default /out/pipe_seed.json if present; ?pipeseed=0 disables).
  const seedParam = qs.get('pipeseed');
  const seedUrl = seedParam === '0' ? null : (seedParam || outUrl('/out/pipe_seed.json'));
  const pipeSeedP = seedUrl
    ? bootFile(seedUrl, 'json').then(f => f.body ?? null).catch(() => null)
    : Promise.resolve(null);
  // ?snap=save:<name> / ?snap=load:<name>: snapshot in OPFS (web/snap.js, host/snap.c).
  const snapP = snapPrepare(qs, log).then(v => ({ ok: true, v }), e => ({ ok: false, e }));
  // Persistent saves & profiles in OPFS (Chrome + Safari) with IndexedDB fallback; ?saves=server opts into dev server.
  const saveStoreP = (qs.get('saves') !== 'server' && typeof openSaveStore === 'function' ? openSaveStore(log) : Promise.resolve(null))
    .then(v => ({ ok: true, v }), e => ({ ok: false, e }));

  // Only small builds can fall back to another directory, so wait for that decision alone.
  const primaryDir = preferSmall ? await engineP : '/out/';
  const splitManifest = primaryDir === '/out/' ? await splitManifestP : null;
  engineDl.total = (splitManifest?.primaryBytes || 0) + (splitManifest?.secondaryBytes || 0);
  const splitInfo = splitManifest && splitFlag !== '0' ? {
    primaryUrl: rnProgram('/out/') + (splitManifest.primary || 'mafia2.wasm') +
      (splitManifest.primarySha256 ? '?v=' + splitManifest.primarySha256.slice(0, 12) : ''),
    secondaryUrl: rnProgram('/out/') + (splitManifest.secondary || 'mafia2.deferred.wasm') +
      (splitManifest.secondarySha256 ? '?v=' + splitManifest.secondarySha256.slice(0, 12) : ''),
  } : null;
  const compileWasm = async url => {
    const t0 = performance.now();
    try {
      let mod;
      const resp = await fetch(url);
      if (!resp.ok) throw Error('HTTP ' + resp.status + ' fetching ' + url);
      if (typeof WebAssembly.compileStreaming === 'function') {
        try {
          mod = await WebAssembly.compileStreaming(resp);
        } catch (_) {
          const resp2 = await fetch(url);
          if (!resp2.ok) throw Error('HTTP ' + resp2.status + ' fetching ' + url);
          mod = await WebAssembly.compile(await resp2.arrayBuffer());
        }
      } else {
        mod = await WebAssembly.compile(await resp.arrayBuffer());
      }
      return { m: mod, ms: Math.round(performance.now() - t0) };
    } catch (e) {
      return { e };
    }
  };
  // Both shards stream and compile from here, concurrent with the rest of boot. The secondary is only precompiled
  // for the default after-primary/eager modes (?split=lazy and after-present keep their deferred network start).
  const primaryUrl = splitInfo?.primaryUrl || outUrl(primaryDir + 'mafia2.wasm');
  const prePrimaryP = compileWasm(primaryUrl);
  const preSecondaryP = splitInfo && (splitMode === 'after-primary' || splitMode === 'eager')
    ? compileWasm(splitInfo.secondaryUrl) : null;
  const rnSplit = splitInfo ? {
    preload: splitMode,
    importNamespace: splitManifest.importNamespace || 'primary',
    tableExport: splitManifest.tableExport || undefined,
    primaryUrl: splitInfo.primaryUrl,
    secondaryUrl: splitInfo.secondaryUrl,
    primaryModule: prePrimaryP,
    preloadModules: preSecondaryP ? { deferred: preSecondaryP } : undefined,
    onEvent: (type, d) => {
      if (type === 'primary-ready') engineReadyAt = performance.now();
      if (type === 'instantiated') deferredLiveAt ||= performance.now();
      if (type === 'primary-ready' && d.split) {
        log(`Split primary ready ${d.compileMs} ms compile + ${d.instantiateMs} ms instantiate (mode=${splitMode})`);
      } else if (type === 'compiled') {
        log(`Split secondary [${d.modId}] compiled ${d.ms} ms`);
      } else if (type === 'instantiated' && !d.sync) {
        log(`Split secondary [${d.modId}] instantiated on ${d.thread}, deferred code live`);
      } else if (type === 'placeholder-hit') {
        log(`Split cold call [${d.modId}] slot=${d.slot} on ${d.thread}`);
      } else if (type === 'fault') {
        log(`worker fault: ${d.stack}`);
      } else if (type === 'error') {
        log(`Split error [${d.modId}]: ${d.error}`);
      }
    },
  } : { primaryUrl, primaryModule: prePrimaryP };

  // The game's own Options menu owns resolution: an explicit ?res= / ?preset= forces it, otherwise the
  // first launch seeds 1080p and later launches keep whatever the player chose in Options (videoconfig.cfg).
  const VIDEOCFG = 'Users/Player/AppData/Local/2K Games/Mafia II/Saves/videoconfig.cfg';
  const forceRes = qs.has('res') || qs.has('preset');
  const presetReadyP = (async () => {
    if (!['preset', 'res', 'aa', 'af'].some(k => qs.has(k))) {
      const [pick, why] = await autoPreset(adapter).catch(e => ['quality', 'measure failed: ' + e.message]);
      presetName = pick; preset = PRESETS[pick]; resDims = parseResParam(knob('res'));
      log(`auto preset ${pick} (${why})`);
      // The load test cannot see an integrated AMD chip (the browser names only "amd rdna-3"): play can. Under 36 fps after
      // the first minute, the next start is the light preset. The game's Options still win.
      if (pick === 'quality' && !agentMode) {
        const t = setInterval(() => {
          const ms = window.rnRum?.p50() || 0;
          if (!ms) return;
          clearInterval(t);
          if (ms > 28) { try { localStorage.setItem('rn-auto-preset', 'perf'); } catch {} log(`auto preset: ${ms} ms a frame in play, light preset from the next start`); }
        }, 20000);
      }
      // Chrome on Windows takes the GPU Windows assigns it, whatever powerPreference asks: on a laptop with two, the slow one.
      // Defer the toast until First Present so it does not vanish behind the loading screen.
      try {
        if (why === 'integrated GPU' && /Windows/.test(navigator.userAgent) && !agentMode && !localStorage.getItem('rn-gpu-tip')) {
          pendingGpuTip = true;
        }
      } catch {}
    }
    // On perf, weak-fill-rate iGPUs (Intel gen-7..9, Mali Bifrost/Midgard, software/compat) or machines that previously
    // missed 30 fps at 720p start at native 960x540 (-43.75% pixels); ?res= and the game's Options menu still win.
    if (presetName === 'perf' && !qs.has('res')) {
      // 'WxH until': one slow evening (hot laptop, a scan running) must not mean 540p for good, so 720p is measured again after a week.
      const savedLow = (() => { try { const [v, until] = (localStorage.getItem('rn-auto-perf-res') || '').split(' '); return until > Date.now() ? v : null; } catch { return null; } })();
      const weak = isWeakPerfGpu(adapter);
      if (weak || savedLow === '960x540') {
        resDims = [960, 540];
        log(`auto perf res 960x540 (${weak ? 'weak iGPU' : 'measured earlier'})`);
      } else if (!agentMode) {
        const t = setInterval(() => {
          const ms = window.rnRum?.p50() || 0;
          if (!ms) return;
          clearInterval(t);
          if (ms > 38) { try { localStorage.setItem('rn-auto-perf-res', `960x540 ${Date.now() + 7 * 864e5}`); } catch {} log(`auto perf res: ${ms} ms a frame at 720p, 960x540 from the next start`); }
        }, 20000);
      }
    }
    // Disable Draw-Table / RenderBundle on perf & non-Apple iGPUs (-78 MB GPU process, -8.5% GPU util); keep lockstep with gpuOpts.bundle.
    if (!forceBundle && (presetName === 'perf' || isIntegratedNonAppleGpu(adapter))) noBundle = true;
    if (compatGpu || webglGpu || (adapter && (adapter.limits?.maxStorageBuffersInVertexStage ?? 8) < 2)) noBundle = true;
  })();
  presetReadyP.finally(presetKnown);
  Promise.all([prePrimaryP, imagesP]).then(engineHere);        // both settle, failed or not
  const envReadyP = (async () => {
    await presetReadyP;
    const snapR = await snapP;
    if (!snapR.ok) throw snapR.e;
    const snap = snapR.v;
    const saveStoreR = await saveStoreP;
    if (!saveStoreR.ok) throw saveStoreR.e;
    const saveStore = saveStoreR.v;
    // A new profile (no profile.dat yet) starts with APEX PhysX High (host/chapter.inc, RN_APEX_DEFAULT); the player's
    // own Options choice persists in profile.dat afterwards.
    const saved = saveStore ? await saveStore.loadAll().then(r => r.files.map(f => f.rel.toLowerCase()), () => null) : null;
    const newProfile = saved !== null && !saved.some(rel => /(^|\/)profile\.dat$/.test(rel));
    if (resDims && saveStore && (forceRes || !saved?.includes(VIDEOCFG.toLowerCase()))) {
      await saveStore.apply(
        'PUT',
        'Users/Player/AppData/Local/2K Games/Mafia II/Saves/videoconfig.cfg',
        false,
        new TextEncoder().encode(`0 0 ${resDims[0]} ${resDims[1]} 1 0 0 1`)
      );
    }
    const saveEnv = saveStore ? await saveStore.prepareEnv() : null;
    return { snap, saveStore, saveEnv, newProfile, resDims, preset };
  })();
  envReadyP.catch(() => {});
  const modArg = {
    print: t => { if (/^quality: MainMenu .*light video default/.test(t)) try { localStorage.setItem('rn-light-options', '1'); } catch {} log(t); }, printErr: log, noInitialRun: true,
    rnSplit,
    locateFile: name => outUrl(primaryDir + name),
    onAbort: why => stop('WASM abort ' + why),
    onExit: code => code === 0 ? closed() : stop('Guest exit ' + code),
    rnSaveFailed: reason => log('Save failed ' + reason),
    // ?env=NAME=value,NAME=value: host environment for this run (RN_FILELOG=1, RN_IMPORTS=1, RN_GUEST_MB=2048 ...).
    // ?args=...: the game's own command line switches (RN_ARGS, host/win32.c), e.g. ?args=/notraffic%20/nosdsanimconfig.
    preRun: [m => {
      m.addRunDependency('rn-boot-env');
      envReadyP.then(env => {
        m.ENV = m.ENV || {};
        m.ENV.RN_GUEST_MB = '2048';
        if (noBundle) m.ENV.RN_NOBUNDLE = '1';
        if (env.resDims) m.ENV.RN_SCREEN = `${env.resDims[0]}x${env.resDims[1]}`;
        if (env.saveEnv?.RN_SAVES) m.ENV.RN_SAVES = env.saveEnv.RN_SAVES;
        // A piece that is not NAME=... continues the previous value: RN_MOVIE_SKIP=nvidia_logo,logos is one list.
        let last = null;
        for (const kv of (new URLSearchParams(location.search).get('env') || '').split(',').filter(Boolean)) {
          const i = kv.indexOf('=');
          if (/^[A-Za-z_][A-Za-z0-9_]*=/.test(kv)) m.ENV[last = kv.slice(0, i)] = kv.slice(i + 1);
          else if (last) m.ENV[last] += ',' + kv;
        }
        const chParam = qs.get('chapter');
        if (chParam && !('RN_CHAPTER' in m.ENV)) m.ENV.RN_CHAPTER = chParam;
        if ((qs.get('card') === '0') && !('RN_CARD' in m.ENV)) m.ENV.RN_CARD = '0';   // the title card over the load (host/lua_host.inc)
        // ?ffwd=1 (or ?ffwd=<until_s>[,<rate>]): fast-forward logos/menus/loading via host/ffwd.inc unless restoring a snapshot.
        const ffwdParam = qs.get('ffwd');
        if (ffwdParam && ffwdParam !== '0' && ffwdParam !== 'false' && !env.snap.env?.RN_SNAP_LOAD) {
          const [u, r] = ffwdParam.split(',');
          const untilS = (u === '1' || u === 'true') ? '120' : u;
          if (!('RN_FFWD_UNTIL_S' in m.ENV)) m.ENV.RN_FFWD_UNTIL_S = untilS;
          if (!('RN_FFWD_RATE' in m.ENV)) m.ENV.RN_FFWD_RATE = r || '8';
        }
        const syncQuery = qs.get('syncquery');
        if (syncQuery === '1' || syncQuery === 'true') {
          if (!('RN_SYNC_QUERY' in m.ENV)) m.ENV.RN_SYNC_QUERY = '1';
        }
        const args = new URLSearchParams(location.search).get('args');
        if (qs.get('physxgpu') === '1') m.ENV.RN_PHYSX_GPU = '1';
        if (qs.get('physxdump') === '1') m.ENV.RN_PHYSX_GPU_DUMP = '1';
        if (qs.get('physxdumpstep')) m.ENV.RN_PHYSX_GPU_DUMP_STEP = qs.get('physxdumpstep');
        if (args) m.ENV.RN_ARGS = args;
        for (const [k, v] of Object.entries(env.preset.env)) if (!(k in m.ENV)) m.ENV[k] = v;
        for (const [k, v] of Object.entries(ENV_DEFAULTS)) if (!(k in m.ENV)) m.ENV[k] = v;
        if (env.newProfile && !('RN_APEX_DEFAULT' in m.ENV)) m.ENV.RN_APEX_DEFAULT = '2';
        if (compatGpu) { m.ENV.RN_SRGB_UM = '1'; m.ENV.RN_NOBUNDLE = '1'; }   // gpu.js runs no draw table there: 256-aligned uniforms
        if (webglGpu) { m.ENV.RN_NOBUNDLE = '1'; m.ENV.RN_PHYSX_GPU = '0'; }
        // Light preset, new profile: the game's Options start at AF 4, ambient occlusion off, medium shadows and geometry
        // (the fresh defaults are the maximum, AF 16 / AO on / Shadow 2 / Geom 2, on every GPU we emulate).
        // The main menu applies them. A phone that went to free ride before that menu kept the maximum in its profile, so a phone gets them once.
        const lightOnce = () => { try { return phoneClass() && !localStorage.getItem('rn-light-options'); } catch { return false; } };
        if ((env.newProfile || lightOnce()) && presetName === 'perf' && !('RN_VIDEO_DEFAULT' in m.ENV)) m.ENV.RN_VIDEO_DEFAULT = '4,0,1,1';
        Object.assign(m.ENV, env.snap.env);
        // Snap hooks and the save store become live before main runs (Quick Resume read hooks, rnSave routing).
        if (env.snap.hooks) Object.assign(m, env.snap.hooks);
        if (env.saveStore) m.rnSave = (method, rel, dir, body) => env.saveStore.apply(method, rel, Boolean(dir), body);
        m.removeRunDependency('rn-boot-env');
      }, e => {
        // boot() reports the rejection; holding the run dependency keeps main from starting without ENV/saves/snap.
        log('boot env unavailable: ' + (e?.message || e));
      });
    }],
  };

  // A server without a game folder: the player picks their own copy (web/byo.js) and nothing of the game is served.
  const readyR = await readyP;
  if (!readyR.ok) throw readyR.e;
  // Emscripten reads rnPool at factory entry. Split compilation is already running.
  // Only wait for the preset, never for snapshots or saves. Extra workers start on demand.
  if (!qs.has('pool')) await presetReadyP;
  modArg.rnPool = qs.has('pool') ? Number(qs.get('pool')) || undefined : presetName === 'perf' ? 8 : undefined;
  statusLine.textContent = splitManifest && splitFlag !== '0' ? 'Compiling primary WebAssembly' : 'Compiling WebAssembly';
  const Mafia2P =Mafia2(modArg).then(M => ({ ok: true, M }), e => ({ ok: false, e }));
  const env = await envReadyP;

  const useGpuWorker = qs.get('gpuworker') !== '0'; // OffscreenCanvas GPU worker is the default; ?gpuworker=0 renders on the main thread
  const perf = presetName === 'perf';
  const gpuOpts = { perf, toyotaShadows: perf && qs.get('pcf4') !== '0' };
  const hwCores = navigator.hardwareConcurrency || 0;
  // Deferred pipeline compiles take at most half the machine on perf, so a district change never floods DXC and an 8-core laptop
  // does not wait for its objects as a 2-core one must.
  if (perf) gpuOpts.pipeCompileMax = Math.max(1, hwCores >> 1);
  else if (hwCores > 0 && hwCores <= 4) gpuOpts.pipeCompileMax = 4;
  if (qs.get('gpupresent') === 'immediate') gpuOpts.present = 'immediate';
  else if (qs.get('gpupresent') === 'raf') gpuOpts.present = 'raf';
  else if (qs.get('gpupresent') === 'paced') gpuOpts.present = 'paced';
  else if (qs.get('gpupresent') === 'pacedfree') { gpuOpts.present = 'paced'; gpuOpts.pll = false; }
  else if (qs.get('gpupresent') === 'paced120') { gpuOpts.present = 'paced'; gpuOpts.hz = 120; }
  // Computers on both presets: the queue also counts out a cap (every 2nd refresh at 30 of 60). Phones stay on 'paced': the queue was never run on one.
  else if (gpuPace == null && qs.get('jit') !== '0' && !phoneClass()) gpuOpts.present = 'raf';
  if (gpuPace === 'jit') {
    gpuOpts.present = 'paced';
    gpuOpts.jit = true;
    const m = qs.get('jitmargin');
    if (m != null && Number.isFinite(+m)) gpuOpts.jitMargin = +m;
  }
  if (qs.get('gpuwait')) gpuOpts.waitMode = qs.get('gpuwait');
  // The worker asks for a compatibility-mode adapter first whenever this page got one (no core adapter here, or ?gpucompat=1).
  if (compatGpu) gpuOpts.compat = true;
  if (webglGpu) {
    gpuOpts.backend = 'webgl2';
    gpuOpts.gpuUrl = 'gpu_gl.js';
    if (qs.get('allowsw') === '1') gpuOpts.allowSoftware = true;
    if (qs.get('glqueries') === '0') gpuOpts.glQueries = false;
  }
  // ?aa=fxaa|0: FXAA 3.11 or no present-time edge AA (default SMAA 1x); ?af=0|2|4|8|16: anisotropy forced on trilinear samplers (default 16).
  if (knob('aa') != null) gpuOpts.aa = knob('aa');
  if (+knob('fps') > 0) gpuOpts.fps = +knob('fps');
  // A computer on the light preset earns 60 fps by measured frame time (web/gpu.js paceGovern); a phone keeps 30 for its heat.
  gpuOpts.adaptFps = perf && !qs.has('fps') && !phoneClass();
  // Explicit queue depths are lab controls. Only the default single-Present wait can borrow another slot.
  gpuOpts.queueTrial = gpuOpts.adaptFps && !/(?:^|,)RN_GPU_QUEUED=/.test(qs.get('env') || '');
  if (knob('af') != null) gpuOpts.af = knob('af');
  log(`preset ${presetName}: ${resDims ? resDims.join('x') : '1920x1080'}, aa ${gpuOpts.aa ?? 'smaa'}, af ${gpuOpts.af ?? 16}, fps ${gpuOpts.fps ?? 'display'}`);
  window.rnRum?.info({ preset: presetName, res: (resDims || [1920, 1080]).join('x'), aa: gpuOpts.aa ?? 'smaa', cap: gpuOpts.fps || 0, bundle: !noBundle });
  if (qs.get('gpuprecise') === '0') gpuOpts.precise = false;   // A/B: release paced frames from rAF/setTimeout only
  // ?gpustats=1: the GPU worker posts its per-packet counters (draws, passes, pipes) to the page as RN_GPU_STATS,
  // which is what tools/test_all_chapters.mjs reads to tell a 3D frame from the menu.
  if (qs.get('gpustats') === '1') gpuOpts.reportStats = true;
  if (qs.get('pipecache') === '0') gpuOpts.pipeCache = false;
  else if (qs.get('pipecache') === 'clear') gpuOpts.pipeCache = 'clear';
  if (noBundle) gpuOpts.bundle = false;
  if (qs.get('mid') === '0') gpuOpts.mid = false;              // A/B: one picture per step of the game under the 30 cap, as until 2026-12-29
  if (qs.get('boothold') === '0') gpuOpts.bootHold = false;    // A/B: pre-warm everything before the first picture, as until 2026-12-24
  if (qs.get('lazytex') === '0') gpuOpts.lazyTex = false;
  if (qs.get('modbudget')) gpuOpts.modBudget = +qs.get('modbudget');
  // ?pipebudget=<ms>: the most a frame waits for pipelines it needs that are still compiling (default 6); draws whose
  // pipeline is not ready by then appear in a later frame. ?pipebudget=inf restores waiting for every compile.
  { const pb = qs.get('pipebudget'); if (pb != null) gpuOpts.pipeBudget = pb === 'inf' ? Infinity : +pb; }
  if (qs.get('gpudump')) gpuOpts.dumpUrl = qs.get('gpudump');
  if (qs.get('feel') === '1') {
    globalThis.__RN_FEEL_ON = true;
    gpuOpts.feel = true;
    gpuOpts.pageTimeOrigin = performance.timeOrigin;
  }
  // ?pipeseed=<url>: a shipped pipeline seed (rnGpu.seedExport() of a recorded session; derived from game shaders, so
  // it lives next to the game data, never in git). A first visit then compiles its pipelines during boot/loading.
  if (seedUrl) {
    gpuOpts.pipeSeed = await pipeSeedP;
    if (gpuOpts.pipeSeed) {
      gpuOpts.sceneSeed = new URL(seedUrl.replace(/\.json(\?.*)?$/, ''), location.href).href;      // each chapter's own seed: <this>.<scene>.json
      try { gpuOpts.sceneGuess = localStorage.getItem('rn-scene') || 'm01'; } catch { gpuOpts.sceneGuess = 'm01'; }
      const sm = qs.get('seedmode');
      const nPipes = (gpuOpts.pipeSeed.p || gpuOpts.pipeSeed).length;
      // Opus Block 5 proved Mafia II uploads its full ~7,400-shader library at boot, so 'arrive' only pushes compiles
      // into early gameplay; direct boot prewarm of 711 pipelines finishes in 614 ms (314 ms before First Present).
      if (sm === 'arrive' || (!sm && nPipes > 2000)) gpuOpts.pipeSeed.arrive = true;
      log(`pipeline seed: ${nPipes} pipelines${gpuOpts.pipeSeed.arrive ? ' (arrival-armed)' : ''}`);
    } else if (seedParam) {
      log('pipeline seed: unavailable');
    }
  }
  const gpuStart = useGpuWorker && typeof startGpuWorker === 'function' ? startGpuWorker
    : typeof startGpuOnPage === 'function' ? startGpuOnPage : null;
  if (!gpuStart) throw Error('Missing graphics script (reload the page)');

  const mR = await Mafia2P;
  if (!mR.ok) throw mR.e;
  const M = window.rnModule = mR.M;
  window.rnSplit = M.rnSplitControl || null;
  engineReadyAt ||= performance.now();
  window.rnRum?.mark('compiled');
  if (!(M.HEAPU8.buffer instanceof SharedArrayBuffer)) throw Error('Expected shared WASM memory');
  // BYO servers (no game folder) wait for the player's folder before starting workers, as before; hosted resolves null.
  const byoR = await byoP;
  if (!byoR.ok) throw byoR.e;
  const byo = byoR.v;
  // GPU worker, PhysX GPU worker and the I/O worker all start here, in parallel with images and with each other.
  gpuOpts.thermalCap = !perf && !qs.has('fps') && gpuOpts.fps !== 30 &&
    (!gpuOpts.present || gpuOpts.present === 'paced') && !gpuOpts.hz &&
    typeof PressureObserver === 'function';
  const fpsBase = +gpuOpts.fps || 0;                // what the hot computer's cap goes back to (0: no cap)
  let firstAt;
  const onFirst = () => {
    const first = firstAt === undefined;
    if (first) firstAt = performance.now();
    presented = true;
    if (first && typeof PressureObserver === 'function') {
      try {
        // A hot computer paces at 30 fps until it has cooled, not until the tab closes: one hot minute used to hold the whole session at 30
        // (2026-12-27, the same room at 60.3 and then 29.9 fps). Cool for `rest` ms lifts it; each new cap doubles the rest, up to 5 minutes.
        // The browser reports changes only, so a timer counts the time.
        // Pressure alone caps nobody: only when the last 240 frames also miss 60 (over 5 % past 25 ms). A busy computer that holds 60 keeps it.
        const missing = () => {
          const P = globalThis.RN_PACE; if (!P?.iv || P.n < 240) return false;
          let late = 0; for (let i = 1; i <= 240; i++) if (P.iv[(P.n - i) & (P.iv.length - 1)] > 25) late++;
          return late > 12;
        };
        let hot = 0, capped = false, rest = 15000, lift = 0;
        const cap = async on => {
          const g = await gpuP;
          if (capped === on || !g.ok) return;
          capped = on;
          if (await g.v.setFpsCap?.(on ? 30 : fpsBase)) log(on ? 'CPU pressure: frame pacing capped at 30 fps' : 'CPU pressure: gone, the 30 fps cap is lifted');
        };
        const observer = new PressureObserver(async records => {
          try {
            for (const record of records) {
              const isHot = record.state === 'serious' || record.state === 'critical';
              const result = await gpuP;
              if (result.ok) result.v.setCpuPressure?.(isHot);
              if (!gpuOpts.thermalCap || record.time < firstAt + 30000) continue;
              hot = isHot ? hot + 1 : 0;
              if (isHot) { clearTimeout(lift); lift = 0; }
              if (hot >= 2 && (capped || missing())) await cap(true);
              else if (!isHot && capped) lift ||= setTimeout(() => { lift = 0; rest = Math.min(rest * 2, 300000); cap(false); }, rest);
            }
          } catch {}
        }, { sampleInterval: 2000 });
        observer.observe('cpu').catch(() => observer.disconnect());
      } catch {}
    }
    window.rnRum?.mark('first');
    document.documentElement.classList.remove('booting');
    if (pendingGpuTip) {
      pendingGpuTip = false;
      try {
        localStorage.setItem('rn-gpu-tip', '1');
        window.rnShell.toast('Two graphics cards in this laptop? Windows Settings > System > Display > Graphics: set this browser to High performance, then restart it.', 12000);
      } catch {}
    }
    // The game now draws its own boot screen (first clean gated frame, after any pipeline burst). A player who has not
    // clicked yet sees it as is; the card stays, clear, to take the first click or key (the gesture the browser needs
    // for sound and the mouse).
    setCard(engaged || agentMode ? 'gone' : 'ready');
    if (engaged || agentMode) focusGame();
    window.rnSnap?.onChange?.(ev => { if (ev === 'saved' && snapDrawer?.classList.contains('open')) renderSnapDrawer(); });
    statusLine.dataset.state = 'run';
    statusLine.textContent = 'RUN';
    log('First Present ' + performance.now().toFixed(0) + ' ms');
    // after-present: stream the secondary only once the first frame is on screen, so the network never competes
    // with the boot path itself. after-primary (default) starts it right after the primary instantiates.
    if (splitMode === 'after-present' && M.rnSplitControl?.isSplit()) {
      M.rnSplitControl.preload().catch(() => {});
    }
  };
  gpuOpts.onSettle = onGpuSettle;
  const gpuP = gpuStart(M, canvas, log, onFirst, gpuOpts).then(v => ({ ok: true, v }), e => ({ ok: false, e }));
  const physxOn = !webglGpu && M.ENV?.RN_PHYSX_GPU === '1' && typeof startPhysxGpuWorker === 'function';
  const physxDumpStep = Number(M.ENV?.RN_PHYSX_GPU_DUMP_STEP || 0) || 0;
  // Its kernel compilation overlaps images, I/O, GPU init and the game's own start.
  const physxP = physxOn ? startPhysxGpuWorker(M, log, {
    dump: M.ENV?.RN_PHYSX_GPU_DUMP === '1' || physxDumpStep > 0,
    dumpStep: physxDumpStep,
    prof: M.ENV?.RN_PHYSX_GPU_PROF === '1',
  }).then(worker => ({ ok: !!worker, e: worker ? null : "unavailable" }), e => ({ ok: false, e })) : null;
  await packsP;                                // the worker takes the packs' names before the memory
  const ioP = startIo(M, packWorker, byo?.io).then(w => ({ ok: true, w }), e => ({ ok: false, e }));
  const imgR = await imagesP;
  if (!imgR.ok) throw imgR.e;
  // images.json: repository paths (build/gog/img/mafia2.exe), the files host/main.c maps; a bare name is build/img/<name>.
  for (const [name, data] of imgR.v) {
    const path = '/' + (name.includes('/') ? name : 'build/img/' + name);
    M.FS.mkdirTree(path.slice(0, path.lastIndexOf('/')));
    M.FS.writeFile(path, data, {canOwn:true});
  }
  const ioR = await ioP;
  if (!ioR.ok) throw ioR.e;
  ioR.w.onerror = e => stop('web/io.js: ' + e.message);
  if (presetName === 'perf') ioR.w.postMessage({ warmIdleMs: 5000 });
  ioR.w.addEventListener('message', async ({ data }) => {
    if (!data?.scene) return;
    try { localStorage.setItem('rn-scene', data.scene); } catch {}
    const g = await gpuP;
    if (g.ok) g.v.setScene?.(data.scene);
  });
  log(`WASM ready ${performance.now().toFixed(0)} ms • shared heap ${M.HEAPU8.byteLength / 1048576} MiB`);
  startTelem(M);
  const gpuR = await gpuP;
  if (!gpuR.ok) throw gpuR.e;
  window.rnRum?.mark('gpu');
  window.rnGpu = gpuR.v;
  const activeCanvas = document.querySelector('#screen') || canvas;
  inputCtl = startInput(M, activeCanvas, log, {
    onPadActivate: () => {
      if (!agentMode && !engaged && card && card.dataset.state !== 'gone' && card.dataset.state !== 'error') engage();
    },
  });
  const padBtn = document.querySelector('#padBtn');
  padBtn?.addEventListener('click', () => {
    padBtn.blur();
    const existing = document.getElementById('rnPadMenu');
    if (existing) { existing.remove(); focusGame(); return; }
    const menu = document.createElement('div');
    menu.id = 'rnPadMenu';
    Object.assign(menu.style, {
      position: 'fixed', right: '96px', bottom: '32px', zIndex: '55', width: '250px', padding: '10px 12px',
      background: 'rgba(12,12,15,.96)', border: '1px solid #353038', borderTop: '2px solid #c93b2b',
      color: '#d0d6df', font: '11px/1.45 var(--mono)', boxShadow: '0 10px 30px rgba(0,0,0,.7)',
    });
    const sts = inputCtl.getPadStatus().filter(s => s.connected);
    const hasHid = typeof navigator !== 'undefined' && Boolean(navigator.hid);
    const padLine = sts.length ? sts.map(s => `Slot ${s.slot + 1}: ${s.id.slice(0, 32)}`).join('<br>') : 'No controller active — press any button on your controller to wake it.';
    const gyroChecked = inputCtl.hidMgr?.cfg?.gyroAim ? 'checked' : '';
    menu.innerHTML = `
      <div style="font-weight:700;color:#f0e9df;margin-bottom:6px;text-transform:uppercase;letter-spacing:.06em">Controller</div>
      <div style="color:#8b949e;margin-bottom:8px">${padLine}</div>
      <div style="display:flex;flex-direction:column;gap:6px">
        <button id="rnPadRemapBtn" type="button" style="text-align:left;padding:5px 8px;background:#111318;border:1px solid #2a2d35;color:#ece3d0;cursor:pointer">Remap Buttons (F4)</button>
        ${hasHid ? `<button id="rnPadHidBtn" type="button" style="text-align:left;padding:5px 8px;background:#111318;border:1px solid #2a2d35;color:#ece3d0;cursor:pointer">Pair USB/BT Pad (WebHID)</button>
        <label style="display:flex;align-items:center;gap:6px;cursor:pointer;color:#c9d1d9">
          <input id="rnPadGyroChk" type="checkbox" ${gyroChecked}> Gyro Aim while aiming (LT)
        </label>` : ''}
      </div>
      <div style="color:#6e7681;margin-top:8px;font-size:10px">Windows: close Steam / Steam Input if it captures your controller.</div>`;
    document.body.appendChild(menu);
    menu.querySelector('#rnPadRemapBtn').onclick = () => { menu.remove(); inputCtl.openRemap(); };
    const hidBtn = menu.querySelector('#rnPadHidBtn');
    if (hidBtn) hidBtn.onclick = () => { menu.remove(); inputCtl.requestHid(); };
    const gyroChk = menu.querySelector('#rnPadGyroChk');
    if (gyroChk) gyroChk.onchange = e => {
      if (inputCtl.hidMgr) inputCtl.hidMgr.cfg.gyroAim = e.target.checked;
    };
    const onDocDown = ev => {
      if (!menu.contains(ev.target) && ev.target !== padBtn) { menu.remove(); document.removeEventListener('pointerdown', onDocDown); focusGame(); }
    };
    setTimeout(() => document.addEventListener('pointerdown', onDocDown), 0);
  });
  // The game starts while the kernels compile: only commands that need the kernels wait for them (host/mafia.c physx_ring_wait_ready).
  // Waiting here cost players 8 s (NVIDIA) and 18 s (AMD) on Windows, median, before the game ran its first instruction.
  // A failure leaves the game running without GPU fluids, as before; the field report says so (boot.physxfail).
  physxP?.then(pr => { window.rnRum?.mark(pr.ok ? 'physx' : 'physxfail'); if (!pr.ok) log('PhysX GPU off: ' + (pr.e?.message || pr.e)); });
  if (qs.get('feel') === '1' && typeof Worker !== 'undefined') {
    const fw = new Worker('feel_probe_worker.js', { helper: true });
    let fId = 1;
    const fWait = new Map();
    const fwReady = new Promise(ok => {
      fw.onmessage = ({ data }) => {
        if (!data) return;
        if (data.type === 'ready') ok(data.timeOffset);
        else if (data.type === 'rpc_ok') { const p = fWait.get(data.id); if (p) { fWait.delete(data.id); p(data.value); } }
      };
    });
    const fwRpc = (type, extra) => new Promise(resolve => {
      const id = fId++;
      fWait.set(id, resolve);
      fw.postMessage({ type, id, ...extra });
    });
    fw.postMessage({
      type: 'init',
      memory: M.wasmMemory || null,
      sab: M.wasmMemory ? null : M.HEAPU8.buffer,
      ringAddr: M._rn_input_ring ? (M._rn_input_ring() >>> 0) : 0,
      seenAddr: M._rn_input_seen ? (M._rn_input_seen() >>> 0) : 0,
      boxAddr: M._rn_gpu_mailbox ? (M._rn_gpu_mailbox() >>> 0) : 0,
      telemAddr: M._rn_telem_addr ? (M._rn_telem_addr() >>> 0) : 0,
      pageTimeOrigin: performance.timeOrigin,
    });
    await fwReady;
    const readCStr = ptr => {
      if (!ptr) return '';
      const u8 = new Uint8Array(M.wasmMemory ? M.wasmMemory.buffer : M.HEAPU8.buffer);
      let end = ptr >>> 0;
      while (end < u8.length && u8[end] !== 0) end++;
      return new TextDecoder().decode(u8.slice(ptr >>> 0, end));
    };
    window.rnFeel = {
      arm: (durationMs = 25000, reset = true) => fwRpc('arm', { durationMs, reset }),
      stopAndDump: () => fwRpc('stop_and_dump', {}),
      setGpuCapture: opts => window.rnGpu?.feelControl ? window.rnGpu.feelControl(opts) : null,
      dumpGpu: () => window.rnGpu?.feelDump ? window.rnGpu.feelDump() : null,
      clearInputEvents: () => { if (globalThis.__rnFeelInputEvents) globalThis.__rnFeelInputEvents.length = 0; },
      getInputEvents: () => (globalThis.__rnFeelInputEvents || []).slice(),
      gmReset: (phase = 0) => { if (M._rn_feel_gm_reset) M._rn_feel_gm_reset(phase); },
      gmPhase: (phase = 1) => { if (M._rn_feel_gm_phase) M._rn_feel_gm_phase(phase); },
      gmDump: () => {
        if (!M._rn_feel_gm_json) return null;
        const tPage = performance.now();
        const tWasm = M._rn_feel_gm_now_ms ? M._rn_feel_gm_now_ms() : null;
        const json = readCStr(M._rn_feel_gm_json() >>> 0);
        const parsed = json ? JSON.parse(json) : null;
        if (parsed && tWasm !== null) parsed.pageMinusWasmMs = +(tPage - tWasm).toFixed(3);
        return parsed;
      },
    };
  }
  // AudioWorklet connects asynchronously to the shared ring without delaying First Present.
  startAudio(M, log, { perfAudio: perf }).then(ctl => { audioCtl = ctl; }).catch(e => log('audio off: ' + (e?.message || e)));
  statusLine.textContent = 'Starting';
  log('Calling main ' + performance.now().toFixed(0) + ' ms');
  window.rnRum?.mark('main');
  // After a reload (F9, Play after Exit Game, the browser's button) the previous page's whole game, 1-2 GB, is garbage in this
  // process that takes several full collections to go, and V8 never starts them: it does not count shared wasm memory.
  // A 1 GiB buffer that is never touched costs no RAM on macOS and starts one. macOS only: Windows charges the
  // whole buffer against its commit limit at once (Chromium's PartitionAlloc source; no Windows machine here). Nothing replaces
  // it elsewhere: with it off, two plain reloads ended at 1483 and 1411 MB (1490 and 1502 with it, M4). F9 was not measured.
  if (/Macintosh/.test(navigator.userAgent) && performance.getEntriesByType('navigation')[0]?.type === 'reload')
    for (let k = 1; k <= 4; k++) setTimeout(() => { try { new ArrayBuffer(2 ** 30); } catch {} }, 1000 * k);
  M.callMain([]);
}

boot().catch(e => stop(String(e)));
