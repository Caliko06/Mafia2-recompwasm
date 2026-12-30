// mafia2.cc: the public game from the R2 bucket "mafia2" (program, guest images, game data, movies and PhysX).
// Adds the headers SharedArrayBuffer needs and passes Range reads through to R2 (the game streams /game and /movies).
// Published by tools/publish.py.
//
// Release cohorts (tools/site/canary.py; vars in wrangler.toml): STABLE is the build at the bucket root and the rollback,
// CANARY a build uploaded under b/<CANARY>/ (publish.py --canary). Every visitor keeps one number m2r in 0..99 (cookie,
// 1 year); each page load runs the canary when m2r < CANARY_PCT, so raising the percentage only moves visitors toward the
// canary and 0 sends every new page load to STABLE. Its index.html names its own folder b/<CANARY>/ as the base of every program
// file, so a running page never mixes builds and never moves to another one. Game data, img, movies, ui,
// the listing and the boot pack are shared. A tester's m2r=-1 runs the canary even at 0 %.
// Both cohorts get the same anonymous session beacon (BEACON below, injected into index.html) posting to /t, stored in
// the private bucket mafia2-telemetry by day; no address and no id that outlives the page are kept.
import { ROBOTS_TXT, SITEMAP_XML, LLMS_TXT, INDEXNOW_KEY, HOW_IT_WORKS_HTML, HOW_IT_WORKS_MD, FAQ_HTML, FAQ_MD } from './seo_pages.js';

const VERSIONED = 'public, max-age=31536000, immutable';
const cookie = (req, name) => (new RegExp(`(?:^|;\\s*)${name}=([\\w.-]+)`).exec(req.headers.get('cookie') || '') || [])[1];
const DESKTOP = ua => /Windows NT|CrOS|Macintosh/.test(ua) && /Chrome\/|Firefox\//.test(ua) && !/Mobile|Android/.test(ua);
// The cookie m2r chooses the release of a page load. After that the page's own address decides: a release that is not at the bucket root has
// <base href="/b/<name>/"> in its index.html (tools/publish.py), so its scripts, workers and wasm all come from b/<name>/. A cookie used to pin
// them, and another tab or a rollback could change it under a running page.
function cohort(req, env) {
  const canary = env.CANARY || '';
  let r = Number(cookie(req, 'm2r')), set = [];
  if (!Number.isInteger(r) || r < -1 || r > 99) { r = Math.floor(Math.random() * 100); set.push(`m2r=${r}; Path=/; Max-Age=31536000; Secure; SameSite=Lax`); }
  // CANARY_ON='desktop': the percentage counts only sure computers. iPad Safari says Macintosh and an Android tablet can say
  // X11 Linux, so Mac Safari and Linux stay on STABLE. A tester (m2r=-1) always gets the canary.
  const on = r === -1 || env.CANARY_ON !== 'desktop' || DESKTOP(req.headers.get('user-agent') || '');
  const c = canary && on && r < Number(env.CANARY_PCT || 0) ? canary : env.STABLE;   // m2r=-1 < 0 %
  set.push(`m2b=${c}; Path=/; Secure; SameSite=Lax`);       // a label for web/rum.js only; no file is chosen by it
  return { c, set, tester: r === -1 };
}
const BEACON = `(() => { try {
  const q = new URL(document.currentScript.src).searchParams, b = q.get('b') || '', tst = q.has('t') ? 1 : 0, sid = crypto.randomUUID().slice(0, 12), ua = navigator.userAgent;
  const os = /Windows/.test(ua) ? 'Windows' : /Android/.test(ua) ? 'Android' : /iPhone|iPad/.test(ua) ? 'iOS' : /CrOS/.test(ua) ? 'ChromeOS' : /Mac OS X/.test(ua) ? 'macOS' : /Linux/.test(ua) ? 'Linux' : 'other';
  const br = /Edg\\//.test(ua) ? 'Edge' : /Firefox\\//.test(ua) ? 'Firefox' : /Chrome\\//.test(ua) ? 'Chrome' : /Safari\\//.test(ua) ? 'Safari' : 'other';
  const now = () => Math.round(performance.now());
  let run = 0, ended = false, lastT = 0, s = {}, acc = { win: 0, low30: 0, frz: 0 }, gpu = '';
  const send = (ev, x) => { try { navigator.sendBeacon('/t', JSON.stringify({ format: 'm2-session-1', b, sid, ev, t: now(), tst, os, br,
    mem: navigator.deviceMemory || 0, cpu: navigator.hardwareConcurrency || 0, dpr: devicePixelRatio, gpu, ...x })); } catch {} };
  const sample = async () => { try {
    const d = await window.rnReportData(); gpu = (d.gpu && d.gpu.adapter || gpu).slice(0, 60);
    for (const r of d.telem || []) if (r[0] > lastT) { lastT = r[0]; if (run && r[0] > run + 5000) { acc.win++; if (r[1] < 30) acc.low30++; if (r[1] < 5) acc.frz++; } }
    const h = d.host || {}, p = d.pace || {}, a = d.audio || {};
    s = { ...acc, heap: h.heap_mib || 0, read_ms: Math.round(h.read_ms || 0), reads: h.reads || 0, saves: h.saves || 0, save_ms: Math.round(h.save_ms || 0),
      silence: a.silence || 0, p50: p.p50 || 0, p99: p.p99 || 0, max: p.max || 0, res: d.canvas ? d.canvas.w + 'x' + d.canvas.h : '',
      save_err: (d.log || []).filter(l => /save/i.test(l) && /fail|error|refus/i.test(l)).length };
  } catch {} };
  send('open', {});
  const tick = setInterval(() => {
    const st = document.querySelector('#status'), card = document.querySelector('#card');
    if (!run && card && card.dataset.state === 'gone') { run = now(); send('run', { load_ms: run }); }
    if (st && st.dataset.state === 'stop' && st.textContent === 'HALT' && !ended) {
      ended = true; clearInterval(tick);
      const line = [...(document.querySelector('#log') || { childNodes: [] }).childNodes].reverse().find(n => /^Stopped/.test(n.textContent));
      sample().then(() => send('stop', { ...s, reason: (line ? line.textContent : document.querySelector('#errCode')?.textContent || '').slice(0, 120) }));
    }
  }, 1000);
  // s stays at most 30 s old (one rnReportData, ~4 ms on the page thread), so a closing tab sends it without awaiting
  let n = 0;
  setInterval(() => { if (run && !ended) sample().then(() => { if (++n % 20 === 0) send('beat', s); }); }, 30000);
  addEventListener('visibilitychange', () => { if (document.visibilityState === 'hidden' && run && !ended) send('end', s); });
  addEventListener('pagehide', () => { if (!ended) send('end', run ? s : { left: 1 }); });
} catch {} })();`;
export default {
  async fetch(req, env, ctx) {
    const base = new Headers({
      'Cross-Origin-Opener-Policy': 'same-origin',
      'Cross-Origin-Embedder-Policy': 'require-corp',
      'Cross-Origin-Resource-Policy': 'same-origin',
      'Accept-Ranges': 'bytes',
    });
    // One address for the site: www and plain http go to https://mafia2.cc (WebGPU and shared memory need https anyway).
    const u = new URL(req.url);
    if (u.hostname === 'www.mafia2.cc' || (u.hostname === 'mafia2.cc' && u.protocol === 'http:')) return Response.redirect(`https://mafia2.cc${u.pathname}${u.search}`, 301);
    let path;
    try { path = decodeURIComponent(new URL(req.url).pathname.slice(1)) || 'index.html'; }
    catch { return new Response('bad path', { status: 400, headers: base }); }
    if (path === 't' && req.method === 'POST') return telemetry(req, env);
    if (path === 'online') return onlinePresence(req, env, base);
    if (req.method !== 'GET' && req.method !== 'HEAD') return new Response('method not allowed', { status: 405, headers: base });
    // Crawlers & LLM search docs: robots.txt, sitemap.xml, llms.txt, /how-it-works/ (+ .md), /faq/ (+ .md).
    if (path === 'how-it-works' || path === 'faq') return Response.redirect(`https://mafia2.cc/${path}/`, 301);
    const SEO_ROUTES = {
      'robots.txt': ['text/plain; charset=utf-8', ROBOTS_TXT, null],
      'sitemap.xml': ['application/xml; charset=utf-8', SITEMAP_XML, null],
      'llms.txt': ['text/plain; charset=utf-8', LLMS_TXT, null],
      [`${INDEXNOW_KEY}.txt`]: ['text/plain; charset=utf-8', INDEXNOW_KEY, null],
      'how-it-works/': ['text/html; charset=utf-8', HOW_IT_WORKS_HTML, null],
      'how-it-works/index.html': ['text/html; charset=utf-8', HOW_IT_WORKS_HTML, null],
      'how-it-works.md': ['text/markdown; charset=utf-8', HOW_IT_WORKS_MD, 'https://mafia2.cc/how-it-works/'],
      'faq/': ['text/html; charset=utf-8', FAQ_HTML, null],
      'faq/index.html': ['text/html; charset=utf-8', FAQ_HTML, null],
      'faq.md': ['text/markdown; charset=utf-8', FAQ_MD, 'https://mafia2.cc/faq/'],
    };
    if (SEO_ROUTES[path]) {
      const [ct, body, canon] = SEO_ROUTES[path];
      base.set('Content-Type', ct);
      base.set('Cache-Control', 'public, max-age=3600');
      base.set('Cross-Origin-Resource-Policy', 'cross-origin');
      if (canon) {
        base.set('X-Robots-Tag', 'noindex');
        base.set('Link', `<${canon}>; rel="canonical"`);
      }
      return new Response(req.method === 'HEAD' ? null : body, { headers: base });
    }
    const isPublicMeta = path.startsWith('og/') || path === 'favicon.ico' || path === 'icon-48.png' || path === 'icon-192.png' || path === 'apple-touch-icon.png' || path === 'site.webmanifest';
    if (isPublicMeta) base.set('Cross-Origin-Resource-Policy', 'cross-origin');
    if (path === '__m2b.js') {
      base.set('Content-Type', 'text/javascript'); base.set('Cache-Control', 'no-cache');
      return new Response(req.method === 'HEAD' ? null : BEACON, { headers: base });
    }
    // Only a full GET with a publisher tag is eligible. A query alone is never
    // trusted: check the R2 ETag below before marking any program bytes immutable.
    const tag = /^(b\/[\w.-]+\/)?out\//.test(path) && !req.headers.has('range') && /^[a-f0-9]{32}$/.test(u.searchParams.get('v'))
      ? u.searchParams.get('v') : null;
    if (path === 'index.html') return page(req, env, cohort(req, env), base);
    // One release's page by its own address: web/release.js reloads there when the player's save or crash-recovery log belongs to it.
    // A release that is gone sends the player to the site's choice, never to an error page.
    const own = /^b\/([\w.-]+)\/index\.html$/.exec(path);
    if (own) {
      const res = await page(req, env, { c: own[1], tester: cohort(req, env).tester, set: [`m2b=${own[1]}; Path=/; Secure; SameSite=Lax`] }, base);
      return res.status === 404 ? new Response(null, { status: 302, headers: { ...Object.fromEntries(base), Location: '/' + u.search, 'Cache-Control': 'no-store' } }) : res;
    }
    const rangeHeader = req.headers.get('range');
    let range = null;
    if (rangeHeader) {
      const m = /^bytes=(\d+)-(\d*)$/.exec(rangeHeader.trim());
      if (!m) return new Response(null, { status: 416, headers: base });
      const offset = Number(m[1]);
      range = m[2] === '' ? { offset } : { offset, length: Number(m[2]) - offset + 1 };
      if (range.length !== undefined && range.length <= 0) return new Response(null, { status: 416, headers: base });
    }
    const headers = base;
    if (req.method === 'HEAD') {
      const obj = await env.SITE.head(path);
      if (!obj) return new Response('not found', { status: 404, headers });
      obj.writeHttpMetadata(headers);
      headers.set('ETag', obj.httpEtag);
      if (!headers.has('Cache-Control')) headers.set('Cache-Control', 'no-cache');
      headers.set('Content-Length', String(obj.size));
      return new Response(null, { status: 200, headers });
    }
    // Edge-cache immutable game/movie/img Range reads in Cloudflare caches.default (cuts R2 origin ~230ms TTFB -> ~20ms POP hit).
    const isImmutable = path.startsWith('game/') || path.startsWith('movies/') || path.startsWith('img/');
    const hasCond = req.headers.has('if-none-match') || req.headers.has('if-modified-since');
    const canEdgeCache = (isImmutable || tag) && !hasCond && (!range || (range.length !== undefined && range.length <= 24 * 1024 * 1024));
    let cacheKey = null;
    if (canEdgeCache) {
      const rTag = tag || (range ? `${range.offset}-${range.length}` : 'full');
      cacheKey = new Request(new URL(`/__r2c__/v1/${encodeURIComponent(path)}?r=${rTag}`, req.url).toString());
      const hit = await caches.default.match(cacheKey);
      if (hit) {
        // Reconstruct the range response from our own metadata headers: Cache API may drop Content-Length
        // on a streamed cached body, and a 200 carrying only a middle range would corrupt the guest read.
        const off = Number(hit.headers.get('x-r2-off')), len = Number(hit.headers.get('x-r2-len'));
        const total = Number(hit.headers.get('x-r2-total'));
        const metaOk = Number.isFinite(off) && Number.isFinite(len) && Number.isFinite(total) &&
          off >= 0 && len > 0 && off + len <= total && (!range || (off === range.offset && len === Math.min(range.length === undefined ? total - off : range.length, total - off)));
        if (metaOk) {
          const h = new Headers(base);
          const ct = hit.headers.get('content-type');
          const etag = hit.headers.get('etag');
          if (ct) h.set('Content-Type', ct);
          if (etag) h.set('ETag', etag);
          h.set('Cache-Control', tag ? VERSIONED : 'public, max-age=86400, immutable');
          h.set('Content-Length', String(len));
          let st = 200;
          if (range) {
            st = 206;
            h.set('Content-Range', `bytes ${off}-${off + len - 1}/${total}`);
          }
          const encoding = hit.headers.get('x-r2-encoding');
          if (encoding) h.set('Content-Encoding', encoding);
          return new Response(hit.body, { status: st, headers: h, encodeBody: encoding ? 'manual' : 'automatic' });
        }
        await caches.default.delete(cacheKey).catch(() => {});
      }
    }
    const opts = { onlyIf: req.headers };
    if (range) opts.range = range;
    let obj;
    try { obj = await env.SITE.get(path, opts); }
    catch { return new Response(null, { status: 416, headers }); }
    if (!obj) return new Response('not found', { status: 404, headers });
    obj.writeHttpMetadata(headers);
    headers.set('ETag', obj.httpEtag);
    const versioned = tag && obj.httpEtag === '"' + tag + '"';
    if (versioned) headers.set('Cache-Control', VERSIONED);
    else if (tag && path.startsWith('b/')) return new Response('another build', { status: 404, headers: base });     // never the bytes of another build
    else if (tag) { cacheKey = null; headers.set('Cache-Control', 'no-cache'); }
    if (!headers.has('Cache-Control')) headers.set('Cache-Control', isImmutable ? 'public, max-age=86400, immutable' : 'no-cache');
    if (!obj.body) return new Response(null, { status: 304, headers });
    let status = 200, length = obj.size;
    if (range) {
      const start = range.offset;
      const len = range.length !== undefined ? Math.min(range.length, Math.max(0, obj.size - start)) : Math.max(0, obj.size - start);
      status = 206;
      length = len;
      headers.set('Content-Range', `bytes ${start}-${start + len - 1}/${obj.size}`);
    }
    headers.set('Content-Length', String(length));
    let outBody = obj.body;
    if (cacheKey && length > 0 && length <= 24 * 1024 * 1024 && (versioned || !headers.has('Content-Encoding')) && typeof obj.body.tee === 'function') {
      const [b1, b2] = obj.body.tee();
      outBody = b1;
      const ch = new Headers({
        'Cache-Control': versioned ? VERSIONED : 'public, max-age=86400, immutable',
        'Content-Length': String(length),
        'X-R2-Off': String(range ? range.offset : 0),
        'X-R2-Len': String(length),
        'X-R2-Total': String(obj.size),
      });
      if (headers.has('Content-Type')) ch.set('Content-Type', headers.get('Content-Type'));
      // Store raw bytes. Restore Brotli metadata only when sending the manual response.
      if (headers.has('Content-Encoding')) ch.set('X-R2-Encoding', headers.get('Content-Encoding'));
      if (obj.httpEtag) ch.set('ETag', obj.httpEtag);
      ctx.waitUntil(caches.default.put(cacheKey, new Response(b2, { status: 200, headers: ch })).catch(() => {}));
    }
    // The wasm is stored as brotli bytes: hand them on as they are.
    return new Response(outBody, { status, headers, encodeBody: headers.has('Content-Encoding') ? 'manual' : 'automatic' });
  },
};

// index.html of the visitor's cohort, never cached (the cohort is chosen per page load), with the session beacon.
async function page(req, env, k, base) {
  // ROOT: the release whose files lie at the bucket root. STABLE can name another one, so a promotion moves no file and keeps its players' saves.
  const obj = await env.SITE.get(k.c !== (env.ROOT || env.STABLE) ? `b/${k.c}/index.html` : 'index.html');
  if (!obj) return new Response('not found', { status: 404, headers: base });
  base.set('Content-Type', 'text/html; charset=utf-8');
  base.set('Cache-Control', 'no-store');
  for (const c of k.set) base.append('Set-Cookie', c);
  const res = new Response(req.method === 'HEAD' ? null : obj.body, { headers: base });
  if (req.method === 'HEAD') return res;
  // index.html has no <head>/<body> tags: append at the document end
  return new HTMLRewriter().onDocument({ end(e) { e.append(`<script src="/__m2b.js?b=${k.c}${k.tester ? '&t=1' : ''}" defer></script>`, { html: true }); } }).transform(res);
}

// web/feedback.js (m2-feedback-1): the player's words plus a few machine facts. Only these fields, with these types, pass.
const FB_KINDS = ['bug', 'crash', 'perf', 'idea', 'other'];
const FB_STR = { b: 40, rel: 40, sid: 16, os: 12, br: 24, gpu: 60, res: 12, preset: 12, fail: 80, url_path: 120 };
const FB_NUM = ['p50', 'p95', 'max', 't', 'boot'];
function feedback(j) {
  if (j.ev !== 'feedback' || !FB_KINDS.includes(j.kind) || typeof j.msg !== 'string' || !j.msg.trim() || j.msg.length > 1000) return null;
  const out = { format: 'm2-feedback-1', ev: 'feedback', kind: j.kind, msg: j.msg };
  for (const [k, v] of Object.entries(j)) {
    if (k === 'format' || k === 'ev' || k === 'kind' || k === 'msg') continue;
    if (Object.hasOwn(FB_STR, k) && typeof v === 'string') out[k] = v.slice(0, FB_STR[k]);
    else if (FB_NUM.includes(k) && Number.isFinite(v)) out[k] = v;
    else return null;
  }
  if (out.url_path) out.url_path = out.url_path.split(/[?#]/)[0];
  return out;
}

// POST /t: one m2-session-1 beacon -> r2:mafia2-telemetry/<day>/<time>-<rand>.json. Only the listed fields are kept.
async function telemetry(req, env) {
  const body = await req.text();
  if (body.length > 8192) return new Response(null, { status: 413 });
  let j;
  try { j = JSON.parse(body); } catch { return new Response(null, { status: 400 }); }
  const day = new Date().toISOString(), name = `${day.slice(0, 10)}/${day.slice(11, 19).replace(/:/g, '')}-${crypto.randomUUID().slice(0, 8)}.json`;
  // web/rum.js (mafia2-rum-1) -> r2:mafia2-telemetry/rum/<day>/...: numbers, booleans and words of at most 80 characters, 4 levels deep.
  if (j && j.format === 'mafia2-rum-1' && ['min1', 'hidden', 'fail'].includes(j.ev)) {
    const keep = (v, d) => typeof v === 'number' ? (Number.isFinite(v) ? v : 0) : typeof v === 'boolean' || v === null ? v : typeof v === 'string' ? v.slice(0, 80)
      : d < 4 && Array.isArray(v) ? v.slice(0, 64).map(x => keep(x, d + 1))
      : d < 4 && typeof v === 'object' ? Object.fromEntries(Object.entries(v).slice(0, 64).map(([k, x]) => [k.slice(0, 24), keep(x, d + 1)])) : null;
    await env.TELEM.put('rum/' + name, JSON.stringify({ ...keep(j, 0), country: req.cf?.country || '' }) + '\n');
    return new Response(null, { status: 204 });
  }
  // -> r2:mafia2-telemetry/feedback/<day>/...; the 4096 limit is in bytes, as the words may not be ASCII.
  if (j && j.format === 'm2-feedback-1') {
    if (new TextEncoder().encode(body).length > 4096) return new Response(null, { status: 413 });
    const out = feedback(j);
    if (!out) return new Response(null, { status: 400 });
    await env.TELEM.put('feedback/' + name, JSON.stringify({ ...out, country: req.cf?.country || '' }) + '\n');
    return new Response(null, { status: 204 });
  }
  if (body.length > 4096) return new Response(null, { status: 413 });
  if (!j || j.format !== 'm2-session-1' || !['open', 'run', 'beat', 'end', 'stop'].includes(j.ev)) return new Response(null, { status: 400 });
  const str = (v, n) => String(v ?? '').slice(0, n), num = v => (Number.isFinite(Number(v)) ? Number(v) : 0);
  const out = { format: 'm2-session-1', b: str(j.b, 24), sid: str(j.sid, 16), ev: j.ev, t: num(j.t), os: str(j.os, 12), br: str(j.br, 12),
    mem: num(j.mem), cpu: num(j.cpu), dpr: num(j.dpr), gpu: str(j.gpu, 60), country: req.cf?.country || '', reason: str(j.reason, 120), res: str(j.res, 12) };
  for (const f of ['tst', 'load_ms', 'win', 'low30', 'frz', 'heap', 'read_ms', 'reads', 'saves', 'save_ms', 'save_err', 'silence', 'p50', 'p99', 'max', 'left']) out[f] = num(j[f]);
  await env.TELEM.put(name, JSON.stringify(out) + '\n');
  return new Response(null, { status: 204 });
}

// GET/POST /online: real-time global active player count via a single in-memory Durable Object (no disk writes, no PII).
const ONLINE_TTL_MS = 90_000, ONLINE_MAX_IDS = 20_000, ONLINE_ID_RE = /^[a-zA-Z0-9_-]{8,24}$/;

async function onlinePresence(req, env, base) {
  if (req.method !== 'GET' && req.method !== 'POST') return new Response('method not allowed', { status: 405, headers: base });
  base.set('Content-Type', 'application/json');
  base.set('Cache-Control', 'no-store');
  if (!env.ONLINE) return new Response('{"online":0}', { status: 503, headers: base });
  try {
    const stub = env.ONLINE.get(env.ONLINE.idFromName('global'));
    const r = await stub.fetch(req);
    return new Response(r.body, { status: r.status, headers: base });
  } catch {
    return new Response('{"online":0}', { status: 503, headers: base });
  }
}

export class OnlinePresence {
  constructor() { this.seen = new Map(); }
  prune(now) {
    for (const [id, ts] of this.seen) if (now - ts > ONLINE_TTL_MS) this.seen.delete(id);
  }
  async fetch(req) {
    const now = Date.now();
    if (req.method === 'GET') {
      this.prune(now);
      return new Response(JSON.stringify({ online: this.seen.size }), { headers: { 'Content-Type': 'application/json' } });
    }
    if (req.method !== 'POST') return new Response('method not allowed', { status: 405 });
    const text = await req.text();
    if (text.length > 128) return new Response('too large', { status: 413 });
    let j;
    try { j = JSON.parse(text); } catch { return new Response('bad json', { status: 400 }); }
    if (!j || typeof j.id !== 'string' || !ONLINE_ID_RE.test(j.id)) return new Response('bad id', { status: 400 });
    this.prune(now);
    if (j.bye) {
      this.seen.delete(j.id);
    } else {
      if (this.seen.has(j.id)) this.seen.delete(j.id);
      else if (this.seen.size >= ONLINE_MAX_IDS) this.seen.delete(this.seen.keys().next().value);
      this.seen.set(j.id, now);
    }
    return new Response(JSON.stringify({ online: this.seen.size }), { headers: { 'Content-Type': 'application/json' } });
  }
}
