'use strict';
// What a real machine does with the game, in under 4 KB: boot steps, frame intervals, page stalls, CPU pressure, shader
// compiles, graphics adapter and device losses. It is the `rum` block of the diag report (boot.js rnReportData, mafia2-diag-1).
// Loaded twice: by the page, and by the GPU worker before gpu.js (gpu_worker.js), where the WebGPU calls happen.
// Numbers only: no page address or query, no id kept after the page closes, no file or save names.
(() => {
  // One POST after the first minute of play and one each time the page is hidden, to this site's own tools/site/worker.js
  // (POST /t keeps numbers and short words of a mafia2-rum-1 report). The dev server has no /t: the POST fails and is dropped.
  const ENDPOINT = '/t';
  const now = () => performance.now(), int = x => Math.round(x) || 0;

  // Intervals in ms. Half a millisecond per slot up to 100 ms, then 25 ms per slot up to 5 s: a whole session in 400 counters.
  class Hist {
    constructor() { this.h = new Uint32Array(400); this.n = 0; this.max = 0; this.over50 = 0; this.sum = 0; }
    add(ms) {
      if (!(ms >= 0)) return;
      this.h[ms < 100 ? ms * 2 | 0 : Math.min(399, 200 + ((ms - 100) / 25 | 0))]++;
      this.n++; this.sum += ms; if (ms > 50) this.over50++; if (ms > this.max) this.max = ms;
    }
    at(p) {                              // upper edge of the slot that holds the p-th value
      let left = Math.ceil(this.n * p), i = 0;
      for (; i < 399 && (left -= this.h[i]) > 0; i++);
      return Math.min(this.max, i < 200 ? (i + 1) / 2 : 100 + (i - 199) * 25);
    }
    get out() { return this.n ? { n: this.n, p50: +this.at(.5).toFixed(1), p95: +this.at(.95).toFixed(1), p99: +this.at(.99).toFixed(1), max: int(this.max), over50: this.over50 } : { n: 0 }; }
  }

  // The WebGPU side: wraps the prototypes, so gpu.js needs no change. push(snapshot) runs at the first frame, every 10 s
  // while something changes, and at once when the device is lost.
  function gpuHooks(push) {
    const A = globalThis.GPUAdapter?.prototype, D = globalThis.GPUDevice?.prototype;
    if (!A || !D) return { first() {} };
    const G = { adapter: null, compat: false, errors: 0, lost: [], boot: null, cpu: null }, lat = new Hist();
    let failed = 0, inFlight = 0, since = 0, busy = 0, dev0 = 0, last = '';
    // ms: how long one pipeline took to come back, queue included; busy: ms with at least one compile in flight.
    const pipes = () => ({ ...lat.out, failed, busy: int(busy + (inFlight ? now() - since : 0)) });
    const snap = () => ({ ...G, pipes: pipes() });
    const send = () => { const s = snap(), k = JSON.stringify(s); if (k !== last) { last = k; push(s); } };
    const requestDevice = A.requestDevice;
    A.requestDevice = async function (...a) {
      const dev = await requestDevice.apply(this, a), i = this.info || {}, s = v => String(v || '').slice(0, 60);
      G.adapter = { vendor: s(i.vendor), arch: s(i.architecture), device: s(i.device), desc: s(i.description), fallback: !!(i.isFallbackAdapter ?? this.isFallbackAdapter) };
      G.compat = 'maxStorageBuffersInVertexStage' in dev.limits && !dev.features.has('core-features-and-limits');   // as gpu.js openGpu
      dev.addEventListener('uncapturederror', () => { G.errors++; });
      dev.lost.then(l => {
        if (inFlight) busy += now() - since;
        inFlight = 0; dev0++;            // compiles of a dead device may never answer
        if (G.lost.length < 4) G.lost.push({ t: int(now()), why: l.reason, msg: String(l.message || '').slice(0, 100) });
        send();
      });
      return dev;
    };
    const create = D.createRenderPipelineAsync;
    D.createRenderPipelineAsync = function (d) {
      const t0 = now(), n = dev0, p = create.call(this, d), end = () => { if (n === dev0 && !--inFlight) busy += now() - since; };
      if (!inFlight++) since = t0;
      p.then(() => { end(); lat.add(now() - t0); }, () => { end(); failed++; });
      return p;
    };
    // Seconds in each CPU pressure state (Chrome on Windows, macOS, ChromeOS). This worker exists anyway: no thread for it.
    if (typeof PressureObserver === 'function' && PressureObserver.knownSources?.includes('cpu')) {
      const secs = { nominal: 0, fair: 0, serious: 0, critical: 0 }; let state = '', from = 0;
      const turn = s => {
        const t = now();
        if (state) secs[state] += (t - from) / 1000;
        state = s; from = t; G.cpu = Object.fromEntries(Object.entries(secs).map(([k, v]) => [k, int(v)]));
      };
      try {
        new PressureObserver(r => turn(r.at(-1).state)).observe('cpu', { sampleInterval: 2000 }).catch(() => {});
        setInterval(() => { if (state) turn(state); }, 9000);      // it only calls back on a change
      } catch {}
    }
    setInterval(send, 10000);
    return { first() { G.boot = pipes(); send(); } };
  }
  if (typeof WorkerGlobalScope !== 'undefined' && self instanceof WorkerGlobalScope) { globalThis.rnRumGpu = gpuHooks; return; }

  // ---- the page ----
  const nativeFetch = globalThis.fetch?.bind(globalThis);
  const ua = navigator.userAgent, sid = Math.random().toString(16).slice(2, 10);   // this page load only, to join its two POSTs
  const R = { boot: {}, info: {}, gpu: null, fail: '', build: '' };
  const min1 = new Hist(), play = new Hist();       // the first minute (tier-up, shader compiles) apart from the rest
  const loaf = { n: 0, blocked: 0, max: 0, worst: [] };
  // Long animation frames (over 50 ms) of the page thread: input, HUD, saves. The game's own frames are drawn by the GPU worker.
  try {
    new PerformanceObserver(l => {
      for (const e of l.getEntries()) {
        loaf.n++; loaf.blocked += e.blockingDuration; loaf.max = Math.max(loaf.max, e.duration);
        const w = loaf.worst;
        if (w.length === 3 && w[2].ms >= e.duration) continue;
        const s = [...e.scripts].sort((a, b) => b.duration - a.duration)[0];
        w.push({ t: int(e.startTime), ms: int(e.duration), by: s ? `${(s.sourceURL || '').split(/[?#]/)[0].split('/').pop()} ${s.sourceFunctionName || s.invokerType}`.slice(0, 48) : '' });
        w.sort((a, b) => b.ms - a.ms); w.length = Math.min(w.length, 3);
      }
    }).observe({ type: 'long-animation-frame', buffered: true });
  } catch {}
  // Every interval between shown frames, read from the ring gpu.js keeps (RN_PACE.iv, the last 1024) before it wraps.
  let seen = 0, back = -Infinity;
  const drain = () => {
    const P = globalThis.RN_PACE;
    if (!P?.iv || !R.boot.first) return;
    const n = P.n, h = now() - R.boot.first < 60000 ? min1 : play, away = document.hidden || now() - back < 5000;
    for (let k = Math.max(seen, n - P.iv.length); k < n; k++) { const v = P.iv[k & 1023]; if (!(away && v > 1000)) h.add(v); }   // a hidden tab shows nothing: not a stall
    seen = n;
  };
  setInterval(drain, 2000);

  const parseRel = () => {
    try {
      const cm = /(?:^|;\s*)m2b=([^;]+)/.exec(document.cookie || '');
      if (cm) return cm[1].slice(0, 40);
    } catch {}
    for (const s of document.scripts || []) {
      const sm = /\/__m2b\.js\?[^#]*\bb=([^&#]+)/.exec(s.src || '');
      if (sm) try { return decodeURIComponent(sm[1]).slice(0, 40); } catch { return sm[1].slice(0, 40); }
    }
    return '';
  };

  const snapshot = ev => {
    drain();
    const wasm = performance.getEntriesByType('resource').find(e => /\/out\/mafia2\.wasm/.test(e.name));
    return {
      format: 'mafia2-rum-1', sid, ev, t: int(now()),
      // repeat: the engine came from the browser's cache, so this machine has played this build before
      build: R.build, rel: parseRel(), nav: performance.getEntriesByType('navigation')[0]?.type || '',
      repeat: wasm?.encodedBodySize ? wasm.transferSize < wasm.encodedBodySize / 2 : null, engineKb: int((wasm?.encodedBodySize || 0) / 1024), engineMs: int(wasm?.duration),
      os: /Windows/.test(ua) ? 'Windows' : /Android/.test(ua) ? 'Android' : /iPhone|iPad/.test(ua) ? 'iOS' : /CrOS/.test(ua) ? 'ChromeOS' : /Mac OS X/.test(ua) ? 'macOS' : /Linux/.test(ua) ? 'Linux' : 'other',
      br: (/(EdgA|EdgiOS|Edg|OPR|Firefox|CriOS|FxiOS)\/\d+/.exec(ua) || /Chrome\/\d+/.exec(ua) || /Version\/\d+(?:\.\d+)*/.exec(ua) || ['other'])[0],
      cores: navigator.hardwareConcurrency || 0, mem: navigator.deviceMemory || 0, dpr: devicePixelRatio,
      ...R.info, boot: R.boot, min1: min1.out, play: play.out, gpu: R.gpu,
      loaf: { n: loaf.n, blocked: int(loaf.blocked), max: int(loaf.max), worst: loaf.worst }, fail: R.fail,
    };
  };
  // fetch with keepalive is what sendBeacon is, minus the two things sendBeacon cannot leave out: the Referer with the full
  // address and query, and the site's cookies.
  const send = ev => {
    const url = globalThis.RN_RUM_URL || ENDPOINT;      // RN_RUM_URL: set by tests before the page loads
    if (!url || navigator.globalPrivacyControl) return;
    try { nativeFetch(url, { method: 'POST', body: JSON.stringify(snapshot(ev)), keepalive: true, credentials: 'omit', referrerPolicy: 'no-referrer' }).catch(() => {}); } catch {}
  };
  document.addEventListener('visibilitychange', () => { if (document.hidden) send('hidden'); else back = now(); });

  globalThis.rnRum = {
    snapshot,
    mark(step) { R.boot[step] ??= int(now()); if (step === 'first') setTimeout(() => send('min1'), 60000); },
    info(o) { Object.assign(R.info, o); },
    engine(r) { R.build ||= (r.headers.get('etag') || '').replace(/^W\/|"/g, '').slice(0, 40); },
    fail(code) { R.fail ||= code; send('fail'); },
    gpu(s) { R.gpu = s; },
    hookGpu: () => gpuHooks(s => { R.gpu = s; }),       // graphics on the page thread: no worker, or the worker's WebGPU failed
  };
})();
