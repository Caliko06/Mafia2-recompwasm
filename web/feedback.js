'use strict';
// In-game feedback: a "Feedback" button (and "Report what happened" on the error card) that POSTs the player's words and a
// few machine facts from rum.js to /t (tools/site/worker.js, m2-feedback-1). No names, saves, page query or ids kept.
// Load it BEFORE boot.js (right after rum.js): its window key listener must run before the game's, or keys typed here
// would start the title card and drive Vito.
(() => {
  const MAX = 1000, LIMIT = 4096;
  const KINDS = [['crash', 'Crash'], ['bug', 'Lag / Bug'], ['idea', 'Idea']];
  const q = s => document.querySelector(s), bytes = s => new TextEncoder().encode(s).length;

  function buildPayload(msg, kind) {
    let r = null;
    try { r = window.rnRum?.snapshot('hidden') || null; } catch {}
    const p = { format: 'm2-feedback-1', ev: 'feedback', kind, msg: String(msg).trim().slice(0, MAX), url_path: location.pathname.slice(0, 120) };
    const str = (k, v, n) => { if (v) p[k] = String(v).slice(0, n); };
    const num = (k, v) => { if (Number.isFinite(v)) p[k] = v; };
    if (r) {
      const a = r.gpu?.adapter, pace = r.play?.n ? r.play : r.min1;       // the last minute-plus of play, else the first minute
      str('b', r.build, 40); str('rel', r.rel, 40); str('sid', r.sid, 16); str('os', r.os, 12); str('br', r.br, 24);
      str('gpu', a && [a.vendor, a.arch, a.device || a.desc].filter(Boolean).join(' '), 60);
      str('res', r.res, 12); str('preset', r.preset, 12); str('fail', r.fail, 80);
      num('p50', pace?.p50); num('p95', pace?.p95); num('max', pace?.max);
      num('t', r.t);                                                     // ms since the page opened
      num('boot', r.boot?.first);                                        // ms from page open to the first game frame
    }
    // The server counts bytes: accents and emoji in a long message take more than one each.
    while (bytes(JSON.stringify(p)) > LIMIT) p.msg = p.msg.slice(0, -50);
    return p;
  }

  document.head.append(Object.assign(document.createElement('style'), { textContent: `
#fbBtn { position:fixed; left:calc(10px + env(safe-area-inset-left)); top:calc(10px + env(safe-area-inset-top)); z-index:43; min-height:32px; padding:0 14px; border-radius:2px; cursor:pointer;
  font:italic 14px/1 var(--serif,Georgia,serif); letter-spacing:.04em; color:#ece3d0; background:rgba(8,6,5,.62); border:1px solid rgba(236,227,208,.22); opacity:.7; transition:opacity 160ms ease-out, transform 120ms ease-out }
#fbBtn:hover, #fbBtn:focus-visible { opacity:1; border-color:#ece3d0; outline:none }
#fbBtn:active, #fb button:active { transform:scale(.97) }
html.rn-quiet #fbBtn, html.rn-quiet #cheatsBtn { opacity:0; visibility:hidden; pointer-events:none; transition:opacity 280ms ease-out, visibility 0s 280ms }
html.fb-locked #fbBtn, #book.open ~ #fbBtn, body.nohud #fbBtn { display:none }
@media (pointer: coarse) { #fbBtn { left:calc(140px + env(safe-area-inset-left)); height:44px; border-radius:22px } }
#fb { position:fixed; inset:0; z-index:61; display:grid; place-items:center; padding:16px; box-sizing:border-box; background:rgba(0,0,0,.76); color:#ece3d0; font-family:var(--serif,Georgia,serif); -webkit-user-select:text; user-select:text }
#fb form { position:relative; width:min(440px,100%); max-height:100%; overflow:auto; box-sizing:border-box; display:grid; gap:14px; padding:20px 22px; background:linear-gradient(180deg,#141216,#0b0a0d); border:1px solid rgba(236,227,208,.18); border-top:2px solid #b4463a; box-shadow:0 24px 64px rgba(0,0,0,.85) }
#fb h2 { margin:0; font-weight:400; font-size:20px; letter-spacing:.14em; text-transform:uppercase }
#fb button { font:inherit; font-size:14px; min-height:36px; padding:0 14px; color:#a89f8d; background:transparent; border:1px solid rgba(236,227,208,.18); cursor:pointer; transition:transform 120ms ease-out, border-color 160ms ease-out }
#fb button:focus-visible, #fb textarea:focus-visible { outline:1px solid #ece3d0; outline-offset:2px }
#fb button[aria-pressed=true] { color:#ece3d0; border-color:#b4463a; background:rgba(180,70,58,.26) }
#fb button:disabled { opacity:.4; cursor:default }
#fb .x { position:absolute; top:10px; right:10px; border:0; font-size:22px; min-width:36px; padding:0 }
#fb .cats, #fb .foot { display:flex; gap:8px; flex-wrap:wrap; align-items:center }
#fb textarea { width:100%; box-sizing:border-box; min-height:96px; resize:vertical; padding:10px; font:16px/1.4 var(--serif,Georgia,serif); color:#ece3d0; background:#070709; border:1px solid rgba(236,227,208,.18); border-radius:0 }
#fb .send { margin-left:auto; color:#ece3d0; border-color:#b4463a; min-width:96px }
#fb p { margin:0; flex:1; font-size:13px; font-style:italic; color:#a89f8d }
@media (prefers-reduced-motion: reduce) { #fbBtn, #fb button { transition:none } #fbBtn:active, #fb button:active { transform:none } }` }));

  const make = (tag, props) => Object.assign(document.createElement(tag), props);
  let box = null, area, status, sendBtn, kind = 'bug', back = null, sending = false, draft = '';

  function pick(k) {
    kind = k;
    for (const b of box.querySelectorAll('.cats button')) b.setAttribute('aria-pressed', b.value === k);
  }

  function close() {
    if (!box) return;
    draft = area.value;
    box.remove(); box = null;
    try { back?.focus?.({ preventScroll: true }); } catch {}
  }

  function open(preset) {
    if (box) return;
    back = document.activeElement;
    try { globalThis.rnBook?.show?.(false); } catch {}
    if (globalThis.rnPadCtl?.exitLock) globalThis.rnPadCtl.exitLock();
    else try { (document.exitPointerLock || document.webkitExitPointerLock)?.call(document); } catch {}
    try { globalThis.rnPadCtl?.releaseAll?.(); dispatchEvent(new Event('blur')); } catch {}
    box = make('div', { id: 'fb' });
    box.setAttribute('role', 'dialog'); box.setAttribute('aria-modal', 'true'); box.setAttribute('aria-label', 'Send feedback');
    const form = make('form', { noValidate: true }), cats = make('div', { className: 'cats' }), foot = make('div', { className: 'foot' });
    const x = make('button', { type: 'button', className: 'x', textContent: '×', onclick: close });
    x.setAttribute('aria-label', 'Close');
    for (const [value, label] of KINDS) cats.append(make('button', { type: 'button', value, textContent: label, onclick: () => pick(value) }));
    area = make('textarea', { maxLength: MAX, rows: 4, value: draft, placeholder: 'Tell us what happened or where it crashed...' });
    area.setAttribute('aria-label', 'Your message');
    status = make('p', { textContent: 'Sent with your browser, graphics card and frame times.' });
    status.setAttribute('role', 'status');
    sendBtn = make('button', { type: 'submit', className: 'send', textContent: 'Send', disabled: sending });
    foot.append(status, sendBtn);
    form.append(make('h2', { textContent: 'Feedback' }), x, cats, area, foot);
    form.onsubmit = e => { e.preventDefault(); submit(); };
    box.append(form);
    // Clicks and touches stay here: not the title card (click = Play), not the game under it.
    for (const t of ['click', 'dblclick', 'pointerdown', 'pointerup', 'mousedown', 'mousemove', 'touchstart', 'touchend', 'wheel', 'contextmenu']) box.addEventListener(t, e => e.stopPropagation(), { passive: true });
    box.addEventListener('click', e => { if (e.target === box) close(); });
    document.body.append(box);
    pick(KINDS.some(k => k[0] === preset) ? preset : q('#card')?.dataset.state === 'error' ? 'crash' : 'bug');
    area.focus();
  }

  async function submit() {
    if (sending || !box) return;
    if (!area.value.trim()) { status.textContent = 'Write a few words first.'; area.focus(); return; }
    sending = true; sendBtn.disabled = true; status.textContent = 'Sending...';
    const body = JSON.stringify(buildPayload(area.value, kind)), url = globalThis.RN_RUM_URL || '/t';
    let res = null;
    try { res = await fetch(url, { method: 'POST', body, keepalive: true, credentials: 'omit', referrerPolicy: 'no-referrer' }); } catch {}
    sending = false;
    // The dev server has no /t (404, 405 or 501): keep the words in this browser instead of losing them.
    const dev = /^(localhost|127\.0\.0\.1|\[::1\])$/.test(location.hostname) && [404, 405, 501].includes(res?.status);
    if (dev) try {
      const kept = JSON.parse(localStorage.getItem('rn-feedback') || '[]');
      localStorage.setItem('rn-feedback', JSON.stringify([...kept, JSON.parse(body)].slice(-20)));
    } catch {}
    const ok = res?.ok || dev;
    if (ok) draft = '';
    if (!box) return;                                                    // closed while it was on its way
    status.textContent = dev ? 'Saved locally (dev mode)' : ok ? 'Sent — thank you' : 'Could not send. Your text is still here; try again.';
    if (!ok) { sendBtn.disabled = false; return; }
    area.value = '';
    const mine = box;
    setTimeout(() => { if (box === mine) close(); }, 1600);
  }

  // While the form is open no key press reaches the game, the title card or the page's hotkeys. Typing and Tab keep their
  // default action, as only propagation stops here. keyup passes, so a key held when the form opened cannot stick.
  const keys = e => {
    if (!box) return;
    e.stopImmediatePropagation();
    if (e.type !== 'keydown') return;
    if (e.key === 'Escape') { e.preventDefault(); close(); }
    else if (e.key === 'Enter' && (e.metaKey || e.ctrlKey)) { e.preventDefault(); submit(); }
    else if (/^F\d+$/.test(e.key) && e.key !== 'F12') e.preventDefault();   // F5 would reload over the text
  };
  for (const t of ['keydown', 'keypress']) addEventListener(t, keys, true);

  function mount() {
    const btn = make('button', { id: 'fbBtn', type: 'button', textContent: 'Feedback' });
    btn.addEventListener('click', e => { e.stopPropagation(); btn.blur(); open(); });
    for (const t of ['keydown', 'keyup']) btn.addEventListener(t, e => { if (e.key === 'Enter' || e.key === ' ') e.stopPropagation(); });
    document.body.append(btn);
    const row = q('#card .err .row');
    if (row) {
      const report = make('button', { id: 'errFeedback', type: 'button', textContent: 'Report what happened' });
      report.addEventListener('click', e => { e.stopPropagation(); open('crash'); });
      row.append(report);
    }
    // Hidden while the mouse is captured (playing); back on Esc, pause, alt-tab or the error card.
    const sync = () => document.documentElement.classList.toggle('fb-locked', Boolean(document.pointerLockElement || document.webkitPointerLockElement));
    document.addEventListener('pointerlockchange', sync);
    document.addEventListener('webkitpointerlockchange', sync);
    sync();
  }
  // The screen belongs to the game (OWNER 2026-12-29): the two buttons on it leave for good 20 s after the first picture. From then on both live in
  // the pause menu, as rows of the game's own (host/chapter.inc, web/native_cheats.js), and F1 still opens the book.
  const quiet = setInterval(() => {
    if (document.documentElement.classList.contains('booting') || !(globalThis.RN_PACE?.n > 0)) return;
    clearInterval(quiet); setTimeout(() => document.documentElement.classList.add('rn-quiet'), 20000);
  }, 1000);
  if (document.readyState === 'loading') addEventListener('DOMContentLoaded', mount);
  else mount();

  globalThis.rnFeedback = { open, close, isOpen: () => Boolean(box), buildPayload };
})();
