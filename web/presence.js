// Subtle, real-time online player count pill (GET/POST /online on tools/site/worker.js).
// Zero PII, zero fake fallback: stays hidden on dev servers (404) or network errors.
(() => {
  if (window.__rnEarlyGate) return;
  const pill = document.getElementById('onlinePill'), num = document.getElementById('onlineN');
  if (!pill || !num) return;
  const id = (crypto.randomUUID ? crypto.randomUUID().replace(/-/g, '') : (Math.random().toString(36).slice(2) + Date.now().toString(36))).slice(0, 16);
  const BEAT_MS = 45_000, RESUME_MS = 15_000;
  let dead = false, timer = 0, lastAt = 0, shown = 0;

  const isError = () => document.getElementById('card')?.dataset.state === 'error';
  const show = n => {
    if (!Number.isInteger(n) || n < 1) { pill.classList.remove('on'); return; }
    if (n !== shown) { shown = n; num.textContent = `${n} online`; }
    pill.classList.add('on');
  };
  const ping = async () => {
    if (dead || document.visibilityState !== 'visible') return;
    if (isError()) { pill.classList.remove('on'); stop(); bye(); return; }
    lastAt = Date.now();
    try {
      const r = await fetch('/online', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ id }), cache: 'no-store', keepalive: true });
      if (r.status === 403 || r.status === 404 || r.status === 405 || r.status === 501 || r.status === 503) { dead = true; stop(); return; }
      if (!r.ok) return;
      const j = await r.json();
      show(j?.online);
    } catch {}
  };
  const start = () => { if (!dead && !timer) timer = setInterval(ping, BEAT_MS); };
  const stop = () => { if (timer) { clearInterval(timer); timer = 0; } };
  const bye = () => {
    if (dead) return;
    try { navigator.sendBeacon('/online', new Blob([JSON.stringify({ id, bye: 1 })], { type: 'application/json' })); } catch {}
  };

  addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'hidden') { stop(); return; }
    start();
    if (Date.now() - lastAt >= RESUME_MS) ping();
  });
  addEventListener('pagehide', () => { stop(); bye(); });
  if (document.visibilityState === 'visible') { ping(); start(); }
})();
