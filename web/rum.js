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
    const G = { adapter: null, compat: false, errors: 0, errs: [], lost: [], boot: null, cpu: null }, lat = new Hist();
    const errAt = new Map();
    let failed = 0, inFlight = 0, since = 0, busy = 0, dev0 = 0, last = '';
    // ms: how long one pipeline took to come back, queue included; busy: ms with at least one compile in flight.
    const pipes = () => ({ ...lat.out, failed, busy: int(busy + (inFlight ? now() - since : 0)) });
    const snap = () => ({ ...G, pipes: pipes() });
    // gpu.js left a draw out: its textures did not fit its pipeline. How many, and the first pair of kinds.
    globalThis.rnRumMisfit = what => { G.misfit ||= { n: 0, what: what.slice(0, 80) }; G.misfit.n++; };
    // Pipelines web/pipe_helper.js compiled away from the frames (only on an engine that holds frames while it compiles), and what each took.
    const helped = new Hist();
    globalThis.rnRumHelped = ms => { helped.add(ms); G.helped = helped.out; };
    // Frames of the city or an interior (100 draws or more), apart from menus and loading: tells a player who drives from one who waits.
    G.world = 0;
    // gpu.js, light preset: why this computer stays at 30 fps or earns 60. cpu, gpu: medians of 120 frames, ms from the frame's release
    // to its Present and to the GPU being done with it (measured at the 30 fps pace, where clocks are low); up, down: changes of the cap;
    // help: 1 a picture kept in reserve, 2 no pictures between steps, 3 both (a processor that missed refreshes).
    globalThis.rnRumPace = (cap, seen, turned, help = 0) => { const p = G.pace ||= { cap, cpu: 0, gpu: 0, up: 0, down: 0 }; p.cap = cap; p.help = help; if (seen) [p.cpu, p.gpu] = seen; if (turned) p[cap > 30 ? 'up' : 'down']++; };
    globalThis.rnRumFrame = draws => { if (draws >= 100) G.world++; };
    const send = () => { const s = snap(), k = JSON.stringify(s); if (k !== last) { last = k; push(s); } };
    const requestDevice = A.requestDevice;
    A.requestDevice = async function (...a) {
      const dev = await requestDevice.apply(this, a), i = this.info || {}, s = v => String(v || '').slice(0, 60);
      G.adapter = { vendor: s(i.vendor), arch: s(i.architecture), device: s(i.device), desc: s(i.description), fallback: !!(i.isFallbackAdapter ?? this.isFallbackAdapter) };
      G.compat = 'maxStorageBuffersInVertexStage' in dev.limits && !dev.features.has('core-features-and-limits');   // as gpu.js openGpu
      dev.addEventListener('uncapturederror', e => {
        G.errors++;
        // The first few distinct causes, numbers folded, in two halves of 80 characters (what the site keeps of a string).
        // "Invalid CommandBuffer" only says that an earlier one happened.
        const m = String(e.error?.message || e.error || '').replace(/\s+/g, ' '), key = m.replace(/\d+/g, '#').slice(0, 60);
        if (m.startsWith('[Invalid CommandBuffer')) return;
        const o = errAt.get(key);
        if (o) { o.n++; o.to = int(now()); } else if (G.errs.length < 6) { const x = { n: 1, t: int(now()), to: int(now()), a: m.slice(0, 80), b: m.slice(80, 160) }; errAt.set(key, x); G.errs.push(x); }
      });
      dev.lost.then(l => {
        if (inFlight) busy += now() - since;
        inFlight = 0; dev0++;            // compiles of a dead device may never answer
        if (G.lost.length < 4) G.lost.push({ t: int(now()), why: l.reason, msg: String(l.message || '').slice(0, 100) });
        send();
      });
      return dev;
    };
    // A synchronous pipeline is compiled on Chrome's GPU main thread: every picture and the page's own frames wait for it, and the
    // page's long frame names no script and says it blocked 0 ms. n made, n after the first picture, and the last place that made one.
    const sync = { n: 0, live: 0, by: '' };
    for (const k of ['createRenderPipeline', 'createComputePipeline']) {
      const f = D[k];
      D[k] = function (d) { sync.n++; if (G.boot) { sync.live++; sync.by = (new Error().stack || '').split('\n').slice(1, 4).map(x => /(?:at )?([\w.$]+)[ @]/.exec(x.trim())?.[1] || '').filter(x => x && !x.startsWith('D.')).join('<').slice(0, 48); } G.sync = sync; return f.call(this, d); };
    }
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
  const R = { boot: {}, info: {}, gpu: null, fail: '', why: [], build: '' };
  // The last boot step the previous load of this tab reached before the system killed it ('page 0': not even the engine), which that load
  // could not report itself. Safari on iOS 26.3 to 27.0: 0 of 23 loads drew, and whether the engine's compile kills the tab is unknown.
  const step = v => { try { v ? sessionStorage.setItem('rnStep', v) : sessionStorage.removeItem('rnStep'); } catch {} };
  let died = ''; try { died = sessionStorage.getItem('rnStep') || ''; } catch {}
  step('page 0'); addEventListener('pagehide', () => step('')); addEventListener('pageshow', e => { if (e.persisted) step('back 0'); });
  const min1 = new Hist(), play = new Hist();       // the first minute (tier-up, shader compiles) apart from the rest
  const loaf = { n: 0, blocked: 0, max: 0, worst: [] };
  // Calls the game's threads send to the page wake it through Atomics.waitAsync (Emscripten's mailbox). Chrome's long frames show that work
  // with no script and 0 ms blocked, as if it were the browser's, so it is timed here. A thenable stands in for the promise: only the page sees it.
  const mbox = new Hist(), waitAsync = Atomics.waitAsync;
  if (waitAsync) Atomics.waitAsync = function (...a) {
    const r = waitAsync.apply(Atomics, a);
    if (!r.async) return r;
    const p = r.value;
    return { async: true, value: { then: (ok, no) => p.then(ok && (v => { const t = now(); try { return ok(v); } finally { mbox.add(now() - t); } }), no) } };
  };
  // Long animation frames (over 50 ms) of the page thread: input, HUD, saves. The game's own frames are drawn by the GPU worker.
  try {
    new PerformanceObserver(l => {
      for (const e of l.getEntries()) {
        loaf.n++; loaf.blocked += e.blockingDuration; loaf.max = Math.max(loaf.max, e.duration);
        const w = loaf.worst;
        if (w.length === 3 && w[2].ms >= e.duration) continue;
        const s = [...e.scripts].sort((a, b) => b.duration - a.duration)[0];
        w.push({ t: int(e.startTime), ms: int(e.duration), blk: int(e.blockingDuration), by: s ? `${(s.sourceURL || '').split(/[?#]/)[0].split('/').pop()} ${s.sourceFunctionName || s.invokerType}`.slice(0, 48) : '' });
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
    if (globalThis.rnRelease) return globalThis.rnRelease.slice(0, 40);        // web/release.js; the cookie is another tab's as much as ours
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

  // What a short sleep of a guest thread really costs here (host/threads.c host_nap): about 130 us on macOS, a 15.6 ms tick on
  // a coarse system timer. n naps, how many came back over 1 ms late, the longest and the mean, in us.
  const nap = () => {
    const M = globalThis.rnModule;
    if (!M?._rn_nap_stats) return null;
    const [n, late, max, sum] = new Uint32Array(M.HEAPU8.buffer, M._rn_nap_stats() >>> 0, 4);
    return { n, late, max, mean: n ? int(sum / n) : 0 };
  };

  const snapshot = ev => {
    drain();
    const wasm = performance.getEntriesByType('resource').find(e => /\/out\/mafia2\.wasm/.test(e.name) && e.encodedBodySize);   // not the bodyless HEAD of web/snap.js
    return {
      format: 'mafia2-rum-1', sid, ev, t: int(now()),
      // repeat: the engine came from the browser's cache, so this machine has played this build before
      build: R.build, rel: parseRel(), nav: performance.getEntriesByType('navigation')[0]?.type || '',
      repeat: wasm?.encodedBodySize ? wasm.transferSize < wasm.encodedBodySize / 2 : null, engineKb: int((wasm?.encodedBodySize || 0) / 1024), engineMs: int(wasm?.duration),
      os: /Windows/.test(ua) ? 'Windows' : /Android/.test(ua) ? 'Android' : /iPhone|iPad/.test(ua) ? 'iOS' : /CrOS/.test(ua) ? 'ChromeOS' : /Mac OS X/.test(ua) ? 'macOS' : /Linux/.test(ua) ? 'Linux' : 'other',
      br: (/(EdgA|EdgiOS|Edg|OPR|Firefox|CriOS|FxiOS)\/\d+/.exec(ua) || /Chrome\/\d+/.exec(ua) || /Version\/\d+(?:\.\d+)*/.exec(ua) || ['other'])[0],
      lang: (() => { try { return String(localStorage.getItem('rn-lang') || globalThis.rnLang || '').slice(0, 16); } catch { return String(globalThis.rnLang || '').slice(0, 16); } })(),
      cores: navigator.hardwareConcurrency || 0, mem: navigator.deviceMemory || 0, dpr: devicePixelRatio,
      ...R.info, boot: R.boot, nap: nap(), min1: min1.out, play: play.out, gpu: R.gpu,
      loaf: { n: loaf.n, blocked: int(loaf.blocked), max: int(loaf.max), worst: loaf.worst }, mbox: mbox.out, fail: R.fail, why: R.why, died,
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
    mark(name) { if (R.boot[name] === undefined) step(`${name} ${R.boot[name] = int(now())}`); if (name === 'first') setTimeout(() => send('min1'), 60000); },
    info(o) { Object.assign(R.info, o); },
    engine(r) { R.build ||= (r.headers.get('etag') || '').replace(/^W\/|"/g, '').slice(0, 40); },
    // why: the raw reason in pieces of 80 characters, what the site worker keeps of a string. No file or save names of the player.
    fail(code, why = '') {
      if (code === 'THREADS') {
        if (R.info.inApp === undefined) R.info.inApp = Boolean(globalThis.rnCrash?.inApp?.());
        if (R.info.crossOriginIsolated === undefined) R.info.crossOriginIsolated = Boolean(globalThis.crossOriginIsolated);
        if (R.info.hasSAB === undefined) R.info.hasSAB = typeof SharedArrayBuffer !== 'undefined';
      }
      if ((code === 'GPU' || code === 'WEBGPU') && R.info.glHWOk === undefined && typeof globalThis.rnCrash?.probeWebGL2Stats === 'function') {
        Object.assign(R.info, globalThis.rnCrash.probeWebGL2Stats());
      }
      if (!R.fail) { R.fail = code; R.why = String(why).replace(/\s+/g, ' ').slice(0, 240).match(/.{1,80}/g) || []; }
      send('fail');
    },
    p50: () => { drain(); return play.n >= 1800 ? play.at(.5) : 0; },
    gpu(s) { R.gpu = s; },
    hookGpu: () => gpuHooks(s => { R.gpu = s; }),       // graphics on the page thread: no worker, or the worker's WebGPU failed
  };
})();
