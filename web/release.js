'use strict';
// Which release this page or worker belongs to, from its own address: / is the root release, /b/<name>/ any other. index.html carries
// <base href="/b/<name>/"> there (tools/publish.py), so every relative script, worker and wasm comes from the same release for as long as
// the page lives, whatever another tab or a rollback chooses. What is written to disk in a build's own format gets the name too: the
// snapshots, the epoch log and the GPU store under it, and the marks that survive a reload (rnOwnName). The game's own saves (rn-saves) are shared by all releases.
(() => {
  const m = /^(.*\/)?b\/([\w.-]+)\//.exec(new URL(globalThis.document?.baseURI || globalThis.location?.href || 'http://x/').pathname);
  globalThis.rnRelease = m ? m[2] : '';
  globalThis.rnProgram = path => (globalThis.rnRelease ? '/b/' + globalThis.rnRelease : '') + path;       // '/out/x' -> where it is
  globalThis.rnOwnName = name => globalThis.rnRelease ? `${name}@${globalThis.rnRelease}` : name;
  // A reload that carries a request over (load this slot, take the next older moment) must come back to the release that keeps the file,
  // whatever cohort the site would choose now: this release's own page, by its address. The address bar goes back to / once it is here.
  const page = globalThis.document && globalThis.location, own = '/b/' + globalThis.rnRelease + '/index.html';
  globalThis.rnReload = () => globalThis.rnRelease ? location.replace(own + location.search + location.hash) : location.reload();
  if (!page || !globalThis.rnRelease) return;
  if (location.pathname === own) history.replaceState(history.state, '', '/' + location.search + location.hash);
  // This visitor goes back to the root release (m2r 99, the last to change). The cookie itself is the guard: where it does not stick, or where
  // 99 still brings this page, another reload would change nothing. True when the page is on its way out.
  globalThis.rnToRoot = () => {
    const at99 = () => /(?:^|;\s*)m2r=99(?:;|$)/.test(document.cookie);
    if (at99()) return false;
    document.cookie = 'm2r=99; Path=/; Max-Age=31536000; Secure; SameSite=Lax';
    if (!at99()) return false;
    location.reload(); return true;
  };
  // The root release's page has no such address: when it asked for one of its slots and the site answered with this page, back it goes, every
  // time it happens. Its request is still in sessionStorage.
  try { if (sessionStorage.getItem('rnSnapLoad')) rnToRoot(); } catch {}
})();
