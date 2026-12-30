'use strict';
// "Skip" for scenes and films: a small button that is there only while something can be skipped, and Enter does the same (the mouse
// belongs to the game while it plays). The game ends the scene itself (host/scene.inc rn_scene_skip), so the story goes on as if seen.
(() => {
  const css = document.createElement('style');
  css.textContent = `
#skipScene { position:fixed; z-index:42; right:calc(24px + env(safe-area-inset-right)); bottom:calc(56px + env(safe-area-inset-bottom)); min-height:44px; padding:0 18px; border-radius:2px; cursor:pointer;
  font:17px/44px var(--serif, Georgia, serif); color:var(--ink, #ece3d0); background:rgba(12,10,8,.72); border:1px solid rgba(236,227,208,.42); opacity:0; visibility:hidden; transition:opacity 180ms ease-out, transform 120ms ease-out, visibility 0s 180ms }
#skipScene.on { opacity:1; visibility:visible; transition:opacity 180ms ease-out, transform 120ms ease-out }
#skipScene:active { transform:scale(.97) } #skipScene:focus-visible { outline:2px solid var(--ink, #ece3d0); outline-offset:3px }
#skipScene kbd { font:14px/1 var(--serif, Georgia, serif); margin-left:10px; padding:3px 7px; border:1px solid rgba(236,227,208,.42); border-radius:2px }
@media (pointer: coarse) { #skipScene kbd { display:none } }
@media (prefers-reduced-motion: reduce) { #skipScene, #skipScene.on { transition:none } }`;
  document.head.append(css);
  const word = { es: 'Saltar', de: 'Überspringen', fr: 'Passer', it: 'Salta', pl: 'Pomiń', cs: 'Přeskočit', cz: 'Přeskočit', ru: 'Пропустить', spa: 'Saltar' };
  const b = Object.assign(document.createElement('button'), { id: 'skipScene', type: 'button' });
  document.body.append(b);
  let on = false, asked = 0;
  const skip = () => { if (!on) return; asked = performance.now(); show(false); window.rnModule?._rn_scene_skip?.(); };
  const show = v => {
    if (v === on) return;
    on = v;
    if (v) { b.textContent = (word[globalThis.rnLang] || 'Skip') + ' '; b.append(Object.assign(document.createElement('kbd'), { textContent: 'Enter' })); }
    b.classList.toggle('on', v); b.tabIndex = v ? 0 : -1;
  };
  b.addEventListener('click', e => { e.stopPropagation(); skip(); });
  addEventListener('keydown', e => { if (on && e.code === 'Enter' && !e.repeat && !e.target.closest?.('input,textarea')) { e.preventDefault(); e.stopImmediatePropagation(); skip(); } }, true);
  // 700 ms of the same answer before the button comes: a scene that only cuts the camera never makes it blink.
  let since = 0;
  setInterval(() => {
    const M = window.rnModule, now = performance.now();
    if (!M?._rn_scene || !document.documentElement || document.documentElement.classList.contains('booting')) return show(false);
    const playing = M._rn_scene() !== 0 && now - asked > 1500;
    if (!playing) { since = 0; return show(false); }
    since ||= now;
    if (now - since > 700) show(true);
  }, 200);
})();
