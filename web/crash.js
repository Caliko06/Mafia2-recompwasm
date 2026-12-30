'use strict';
// Why the game stopped, in words a player can use, and the one crash no page can report while it happens: the browser or the
// phone killing the tab. explain() is pure (tools/compat/crash_test.mjs). It returns { code, title, why, tip }.
(() => {
  const PC = 'For the full game, use a computer with 8 GB of memory or more and an up-to-date Chrome or Edge.';
  const PC_OTHER = 'If it keeps happening, try an up-to-date Chrome or Edge.';
  const INAPP_MSG = 'Open this link in Chrome, Edge, or Safari — in-app browsers block the graphics and memory Mafia II needs.';
  const SIMD_WASM = new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, 1, 5, 1, 96, 0, 1, 123, 3, 2, 1, 0, 10, 8, 1, 6, 0, 65, 0, 253, 15, 11]);
  const phone = (ua = navigator.userAgent, touch = navigator.maxTouchPoints) => /iPhone|iPad|iPod|Android/.test(ua) || (/Macintosh/.test(ua) && touch > 1);

  // Pages opened inside another app (WhatsApp, Facebook, Instagram, Threads, TikTok...). Android WebViews include "; wv)" or an app token
  // (Chromium bug 40914606: Android WebView never enables crossOriginIsolated/SharedArrayBuffer); on iPhone real browsers include "Safari/"
  // while WKWebView in-app browsers do not (home-screen PWAs omit "Safari/" too, marked by navigator.standalone).
  const inApp = (ua = navigator.userAgent, home = navigator.standalone) =>
    /FBAN|FBAV|FB_IAB|Instagram|\bBarcelona\b|\bLine\/|MicroMessenger|Twitter|LinkedInApp|Musical_ly|BytedanceWebview|TikTok|WhatsApp|Snapchat|GSA\/|Telegram|Discord|Reddit|DuckDuckGo|;\s*wv\)/i.test(ua) ||
    (/iPhone|iPad|iPod/.test(ua) && !/Safari\//.test(ua) && !home);

  const SW_RENDERER_RE = /swiftshader|llvmpipe|software|microsoft basic/i;
  function probeGlRaw(allowSoftware = false) {
    if (typeof WebGL2RenderingContext === 'undefined') return { hasCtx: false, ok: false, isSw: false, cbf: false, uboAlign: 0, renderer: '' };
    let gl = null;
    try {
      const c = document.createElement('canvas');
      c.width = 1; c.height = 1;
      gl = c.getContext('webgl2', {
        antialias: false, alpha: false, depth: false, stencil: false,
        powerPreference: 'high-performance',
        failIfMajorPerformanceCaveat: !allowSoftware,
      });
      if (!gl) return { hasCtx: false, ok: false, isSw: false, cbf: false, uboAlign: 0, renderer: '' };
      const cbf = Boolean(gl.getExtension('EXT_color_buffer_float'));
      const uboAlign = gl.getParameter(gl.UNIFORM_BUFFER_OFFSET_ALIGNMENT) || 256;
      const dbg = gl.getExtension('WEBGL_debug_renderer_info');
      const renderer = String((dbg && gl.getParameter(dbg.UNMASKED_RENDERER_WEBGL)) || gl.getParameter(gl.RENDERER) || '');
      const isSw = SW_RENDERER_RE.test(renderer);
      const ok = cbf && uboAlign <= 256 && (allowSoftware || !isSw);
      return { hasCtx: true, ok, isSw, cbf, uboAlign, renderer };
    } catch {
      return { hasCtx: false, ok: false, isSw: false, cbf: false, uboAlign: 0, renderer: '' };
    } finally {
      try { gl?.getExtension('WEBGL_lose_context')?.loseContext(); } catch {}
    }
  }

  function probeWebGL2(opts = {}) {
    const allowSoftware = opts.allowSoftware ?? (typeof location !== 'undefined' && new URLSearchParams(location.search).get('allowsw') === '1');
    const r = probeGlRaw(allowSoftware);
    if (!r.ok) return null;
    return { webgl2: true, renderer: r.renderer, cbf: r.cbf, info: { description: r.renderer }, limits: {}, features: new Set() };
  }

  function probeWebGL2Stats() {
    if (typeof WebGL2RenderingContext === 'undefined') return { glHWOk: false, glSWOk: false, glRenderer: '' };
    const r = probeGlRaw(false);
    if (r.ok) return { glHWOk: true, glSWOk: false, glRenderer: r.renderer.slice(0, 80) };
    if (r.hasCtx) {
      // Chrome lets SwiftShader pass failIfMajorPerformanceCaveat: true; avoid opening a second context.
      return { glHWOk: false, glSWOk: Boolean(r.isSw && r.cbf && r.uboAlign <= 256), glRenderer: r.renderer.slice(0, 80) };
    }
    const sw = probeGlRaw(true);
    return { glHWOk: false, glSWOk: sw.ok, glRenderer: sw.renderer.slice(0, 80) };
  }

  const langCode = () => globalThis.rnLang || (() => { try { return localStorage.getItem('rn-lang'); } catch { return null; } })() ||
    (t => ({ cs: 'cz', es: 'spa' })[t] || t)((navigator.language || 'en').toLowerCase().split('-')[0]);

  // [title, why, by hand, button, copy, copied]; %s = the browser to open. Keys match the game's language folders (rnLang).
  const WORDS = {
    en: ['Open Mafia II in %s', 'You are inside another app, and the game can’t run here.', 'If the button does nothing, open this app’s menu (⋮ or •••) and choose “Open in browser”.', 'Open in %s', 'Copy link', 'Link copied'],
    spa: ['Abre Mafia II en %s', 'Estás dentro de otra app y aquí el juego no puede funcionar.', 'Si el botón no hace nada, abre el menú de esta app (⋮ o •••) y elige “Abrir en el navegador”.', 'Abrir en %s', 'Copiar enlace', 'Enlace copiado'],
    de: ['Öffne Mafia II in %s', 'Du bist in einer anderen App. Hier kann das Spiel nicht laufen.', 'Wenn der Knopf nichts tut, öffne das Menü dieser App (⋮ oder •••) und wähle „Im Browser öffnen“.', 'In %s öffnen', 'Link kopieren', 'Link kopiert'],
    fr: ['Ouvre Mafia II dans %s', 'Tu es dans une autre application et le jeu ne peut pas fonctionner ici.', 'Si le bouton ne fait rien, ouvre le menu de cette application (⋮ ou •••) et choisis « Ouvrir dans le navigateur ».', 'Ouvrir dans %s', 'Copier le lien', 'Lien copié'],
    it: ['Apri Mafia II in %s', 'Sei dentro un’altra app e qui il gioco non può funzionare.', 'Se il pulsante non fa nulla, apri il menu di questa app (⋮ o •••) e scegli “Apri nel browser”.', 'Apri in %s', 'Copia link', 'Link copiato'],
    pl: ['Otwórz Mafia II w %s', 'Jesteś w innej aplikacji, a gra nie może tu działać.', 'Jeśli przycisk nie działa, otwórz menu tej aplikacji (⋮ lub •••) i wybierz „Otwórz w przeglądarce”.', 'Otwórz w %s', 'Kopiuj link', 'Skopiowano link'],
    cz: ['Otevři Mafia II v %s', 'Jsi uvnitř jiné aplikace a hra tu nemůže běžet.', 'Pokud tlačítko nic neudělá, otevři nabídku této aplikace (⋮ nebo •••) a zvol „Otevřít v prohlížeči“.', 'Otevřít v %s', 'Kopírovat odkaz', 'Odkaz zkopírován'],
    ru: ['Открой Mafia II в %s', 'Ты внутри другого приложения, и здесь игра работать не может.', 'Если кнопка не работает, открой меню этого приложения (⋮ или •••) и выбери «Открыть в браузере».', 'Открыть в %s', 'Скопировать ссылку', 'Ссылка скопирована'],
  };
  const words = (ua = navigator.userAgent, lang = langCode()) => (WORDS[lang] || WORDS.en).map(t => t.replace('%s', /Android/.test(ua) ? 'Chrome' : 'Safari'));

  // Synchronous requirements check (<0.2 ms, zero network): runs before loading game scripts or starting any download.
  function syncNeed(ua = navigator.userAgent, at = location) {
    const no = (code, text) => `Error: REQ ${code}: ${text}`;
    if (!globalThis.isSecureContext)
      return no('HTTPS', 'This address is not secure, so the browser hides the graphics and memory the game needs. Open the https:// address, or localhost.');
    const isWebKit = /AppleWebKit/.test(ua) && !/Chrome|Chromium/.test(ua);
    const ios = /iPhone|iPad|iPod/.test(ua) || (/Macintosh/.test(ua) && navigator.maxTouchPoints > 1);
    const edge = /Edg\//.test(ua), win = /Windows/.test(ua), firefox = /Firefox\//.test(ua), safari = isWebKit && /Macintosh/.test(ua);
    const app = inApp(ua);
    if (win && /WOW64/.test(ua))
      return no('BITS', `This is a 32-bit browser, and the game needs nearly 2 GB of memory in one tab. Install the 64-bit version of ${firefox ? 'Firefox' : edge ? 'Edge' : 'Chrome'} and open this page there.`);
    const IOS = 'WebGPU is unavailable in this browser. Update to iOS/iPadOS 26 (Safari 26) and turn off Lockdown Mode for this site, or open on a desktop computer.';
    if (!navigator.gpu && typeof WebGL2RenderingContext === 'undefined') return no('WEBGPU', app ? INAPP_MSG
      : ios ? IOS
      : firefox ? `This Firefox has no WebGPU${win ? '. Update it to version 141 or later, or open' : ' on this computer. Open'} this page in Chrome or Edge.`
      : safari ? 'Safari on this Mac has no WebGPU: it comes with macOS 26, not with a Safari update. Open this page in Chrome or Edge. Already on macOS 26? Turn off Lockdown Mode for this site (Safari > Settings > Websites).'
      : 'This browser has no WebGPU. Use a current Chrome or Edge, Safari 26 or later, or Firefox 141 or later on Windows.');
    // iOS/macOS 27 "Enhanced Security": isolated page, no SharedArrayBuffer global (tools/phone/enhanced_security.mjs; bugs.webkit.org 330891).
    if (isWebKit && !app && globalThis.crossOriginIsolated && typeof SharedArrayBuffer === 'undefined')
      return no('SAFELINK', `This link opened in the browser’s protected mode, which is too slow for the game. Open a new tab and type ${at.host}. Reloading this page does not help.`);
    if (!globalThis.crossOriginIsolated || typeof SharedArrayBuffer === 'undefined')
      return no('THREADS', app ? INAPP_MSG
        : (at.hostname === 'localhost' || at.hostname === '127.0.0.1' || document.body?.classList.contains('dev'))
          ? 'Shared memory is off: the server must send the COOP and COEP headers (tools/share.sh and tools/serve_demo.py do).'
          : 'Shared memory is off in this browser. Open this link directly in Chrome, Edge, Firefox, or Safari (not inside an app or embedded frame).');
    if (typeof WebAssembly === 'undefined')
      return no('WASM', 'WebAssembly is turned off in this browser. Lockdown Mode and strict security settings do that: allow this site, then reload.');
    let simd = false;
    try { simd = typeof WebAssembly.validate === 'function' && WebAssembly.validate(SIMD_WASM); } catch {}
    if (!simd)
      return no('SIMD', 'This browser cannot run WebAssembly SIMD. Update it.');
    return '';
  }

  function explain(reason, mobile = phone()) {
    const r = String(reason || ''), pc = mobile ? PC : PC_OTHER;
    const out = (code, title, why, tip) => ({ code, title, why, tip });
    const need = /REQ (\w+): ([^]*)/.exec(r);
    if (need) {
      const [, code, text] = need;
      if (mobile && /in-app browsers/.test(text)) { const w = words(); return out(code, w[0], w[1], w[2]); }
      if (mobile && code === 'GPU' && !/iOS/.test(text))
        return out(code, 'This phone can’t draw the game', 'Mafia II draws through WebGPU, the browser’s direct line to the graphics chip. This browser did not offer it, usually because the chip or its driver is not supported.', 'Updating Chrome and Android sometimes fixes it. ' + PC);
      return out(code, code === 'SAFELINK' ? 'Open Mafia II in a new tab' : 'This browser can’t run Mafia II yet', text, mobile && code !== 'SAFELINK' ? PC : '');
    }
    if (/^KILLED/.test(r))
      return out('KILLED', 'The browser closed the game', mobile
        ? 'Last time, the tab was shut down without an error. On phones the usual cause is memory: the game needs a lot of it, and the system closes whatever uses the most.'
        : 'Last time, the tab was shut down without an error. The usual cause is running out of memory.',
        mobile ? 'Close your other apps and tabs before trying again. ' + PC : 'Close other tabs and heavy programs before trying again. ' + PC_OTHER);
    if (/WebAssembly\.Memory|could not allocate memory/i.test(r))
      return out('MEMORY', 'Not enough memory to start', 'The game reserves almost 2 GB in one piece before it starts, and the browser could not provide it.',
        mobile ? 'Close your other apps and tabs and try again. ' + PC : 'Close other tabs and use a 64-bit browser on a computer with 8 GB of memory or more. ' + PC_OTHER);
    if (/call stack/i.test(r))
      return out('STACK', 'The game hit a browser limit', 'The game’s code went deeper than this browser allows, so the browser stopped it. Your device is not damaged.', 'Restart the game. ' + pc);
    if (/out of memory|Cannot enlarge|memory access out of bounds.*heap|RangeError/i.test(r))
      return out('MEMORY', 'The game ran out of memory', 'It used all the memory the browser allows for one tab.', 'Close other tabs and apps, then restart. ' + pc);
    if (/device lost/i.test(r))
      return out('GPU', 'The graphics chip stopped responding', 'The connection between the browser and the graphics chip was cut. Heat, low memory or a driver fault can cause it.',
        mobile ? 'Let the phone cool down and restart the game. ' + PC : 'Restart the game. If it happens again, update your graphics driver.');
    if (/WebGPU|navigator\.gpu|requestAdapter|GPUAdapter/i.test(r))
      return out('GPU', 'The game couldn’t use your graphics chip', 'Mafia II draws through WebGPU, and this browser reported a problem with it.', mobile ? PC : 'Update your browser and your graphics driver. ' + PC_OTHER);
    if (/COOP|COEP|crossOriginIsolated|Shared memory|SharedArrayBuffer/i.test(r))
      return out('HOST', 'The game can’t start inside this page', 'The game runs on several processor threads that share memory, and that is blocked here. It happens inside other apps and embedded pages.', 'Open the game’s address directly in your browser. ' + (mobile ? PC : ''));
    if (/Missing|HTTP \d{3}|manifest|Failed to fetch|NetworkError|Load failed|connection was lost/i.test(r))
      return out('FILES', 'Game files didn’t load', 'The connection dropped while the game was downloading something it needed. Nothing is wrong with your device.', 'Check your connection, on Wi-Fi if you can, and restart.');
    return out('CRASH', 'The game crashed', 'The game hit an error it could not recover from. It was not something you did. The error report has the technical details.', 'Restart the game. ' + pc);
  }

  // A killed tab runs no code, so leave a mark while the game is up and take it off on every normal way out. Still there on the
  // next load in this tab = it was killed. Killed in the background is routine on phones: the mark says so and nothing is shown.
  const KEY = 'rnAlive';
  let armed = false;
  const put = v => { try { v ? sessionStorage.setItem(KEY, v) : sessionStorage.removeItem(KEY); } catch {} };
  const mark = () => { if (armed) put(document.hidden ? 'hidden' : 'front'); };
  let last = null;
  try { last = sessionStorage.getItem(KEY); } catch {}
  put(null);
  document.addEventListener('visibilitychange', mark);
  addEventListener('pagehide', () => put(null));
  addEventListener('pageshow', e => { if (e.persisted) mark(); });

  const STRIP_PARAMS = ['fbclid', 'igsh', 'igshid', 'tt_from', 'is_from_webapp', 'sender_device'];
  function cleanPage(at = location) {
    const q = new URLSearchParams(at.search);
    for (const k of STRIP_PARAMS) q.delete(k);
    return at.host + at.pathname + (q.size ? '?' + q : '');
  }

  // Phones: hand the address to a computer through the share sheet, or copy it.
  async function sendToComputer() {
    const url = location.origin + '/';
    if (navigator.share) try { await navigator.share({ title: 'Mafia II', url }); return ''; } catch (e) { if (e.name === 'AbortError') return ''; }
    try { await navigator.clipboard.writeText(url); return 'Link copied'; } catch { return `Open ${location.host} on your computer`; }
  }

  async function copyLink(at = location) {
    const url = at.protocol + '//' + cleanPage(at);
    // Embedded browsers often refuse the async Clipboard API (or lose focus), and body has user-select:none so the fallback must re-enable selection.
    const fallback = () => {
      const t = Object.assign(document.createElement('textarea'), { value: url, readOnly: true });
      t.style.cssText = 'position:fixed;left:0;top:0;opacity:0;user-select:text;-webkit-user-select:text';
      document.body.append(t); t.focus(); t.select();
      try { t.setSelectionRange(0, url.length); } catch {}                                         // iOS WKWebView requires explicit range
      let ok = false; try { ok = document.execCommand('copy'); } catch {}
      t.remove();
      return ok;
    };
    if (navigator.clipboard?.writeText) try { await navigator.clipboard.writeText(url); return words()[5]; } catch {}
    return fallback() ? words()[5] : at.host;
  }

  // The address that opens this page in the phone's real browser; '' = no way out from here.
  // Android: intent:// targeting Chrome with BROWSABLE category and Play Store fallback (developer.chrome.com/docs/android/intents/).
  // iPhone (in-app WKWebView only): x-safari-https:// attempts Safari on iOS 17+. Host apps control custom schemes via
  // WKNavigationDelegate.decidePolicyFor (developer.apple.com/documentation/webkit/wknavigationdelegate) and Meta/TikTok may ignore it,
  // so the card always pairs it with Copy link + manual menu instructions.
  function outside(code, ua = navigator.userAgent, at = location) {
    const app = inApp(ua);
    if (!app && !/^(THREADS|WEBGPU)$/.test(code)) return '';
    const page = cleanPage(at);
    if (/Android/.test(ua))
      return `intent://${page}#Intent;scheme=https;action=android.intent.action.VIEW;category=android.intent.category.BROWSABLE;package=com.android.chrome;S.browser_fallback_url=${encodeURIComponent('https://play.google.com/store/apps/details?id=com.android.chrome')};end`;
    return app && /iPhone|iPad|iPod/.test(ua) ? `x-safari-https://${page}` : '';
  }

  let wired = false;
  function wireButtons() {
    if (wired) return;
    wired = true;
    document.querySelector('#errReload')?.addEventListener('click', () => location.reload());
    document.querySelector('#errOut')?.addEventListener('click', () => { globalThis.rnRum?.info({ door: 'out' }); });
    document.querySelector('#errPc')?.addEventListener('click', async e => {
      const b = e.currentTarget, app = inApp();
      globalThis.rnRum?.info({ door: app ? 'copy' : 'pc' });
      const said = await (app ? copyLink() : sendToComputer());
      if (said) b.textContent = said;
    });
    document.querySelector('#errReport')?.addEventListener('click', () => { globalThis.rnReport?.().catch(() => {}); });
  }

  // Show the stop card and report telemetry; works both from the early gate in index.html (before boot.js loads) and from boot.js stop().
  function show(reason, { dev = false } = {}) {
    const card = document.querySelector('#card');
    const st = document.querySelector('#status');
    if (st) { st.dataset.state = 'stop'; st.textContent = 'HALT'; }
    if (!card || card.dataset.state === 'error' || card.dataset.state === 'closed') return null;
    wireButtons();
    armed = false; put(null);
    const info = explain(reason);
    const { code, title, why, tip } = info;
    const app = inApp(), iso = Boolean(globalThis.crossOriginIsolated), sab = typeof SharedArrayBuffer !== 'undefined';
    const infoOut = { inApp: app, iso, sab, gpuApi: Boolean(navigator.gpu) };
    if (code === 'THREADS') {
      infoOut.crossOriginIsolated = iso;
      infoOut.hasSAB = sab;
    }
    if (code === 'GPU' || code === 'WEBGPU') Object.assign(infoOut, probeWebGL2Stats());
    globalThis.rnRum?.info(infoOut);
    globalThis.rnRum?.fail(code, reason);
    const titleEl = document.querySelector('#errTitle'), bodyEl = document.querySelector('#errBody'), tipLine = document.querySelector('#errTip');
    const errOut = document.querySelector('#errOut'), errPc = document.querySelector('#errPc');
    const errReload = document.querySelector('#errReload'), errReport = document.querySelector('#errReport');
    if (titleEl) titleEl.textContent = title;
    if (bodyEl) bodyEl.textContent = why;
    if (tipLine) { tipLine.textContent = tip; tipLine.hidden = !tip; }
    if (errPc) errPc.hidden = !phone();
    const way = outside(code), isAppDoor = Boolean(way) && app;
    if (errOut) {
      errOut.hidden = !way;
      if (way) { errOut.href = way; errOut.textContent = words()[3]; }
    }
    if (isAppDoor && errPc) errPc.textContent = words()[4];
    // At the door of another app's browser a restart or a report leads nowhere: the way out is the only primary button.
    const hideAux = isAppDoor && /REQ /.test(String(reason));
    if (errReload) {
      errReload.hidden = hideAux;
      errReload.classList.toggle('primary', !way);
    }
    if (errReport) errReport.hidden = hideAux || typeof globalThis.rnReport !== 'function';
    const codeEl = document.querySelector('#errCode');
    if (codeEl) codeEl.textContent = dev ? `${code} · ${String(reason).slice(0, 160)}` : `Error ${code}`;
    card.dataset.state = 'error';
    card.dataset.shownMs = String(Math.round(performance.now()));
    document.body.classList.add('card-up');
    try { (way && errOut ? errOut : errReload)?.focus({ preventScroll: true }); } catch {}
    return info;
  }

  globalThis.rnCrash = {
    explain, phone, inApp, words, outside, copyLink, sendToComputer, syncNeed, show,
    probeWebGL2, probeWebGL2Stats,
    wasKilled: last === 'front', arm() { armed = true; mark(); }, disarm() { armed = false; put(null); },
  };
})();
