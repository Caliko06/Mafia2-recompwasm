'use strict';
// The game's file requests (host/files.c rn_io_get and run_start): guest threads post them in a table in shared wasm memory
// and this worker fetches them, several at once, writing into that memory and waking whoever waits. The page's main thread
// only starts it (startIo, from web/boot.js).
// startPack (optional, before the module compiles so the two overlap): the same worker, fetching a boot pack (web/opfs_io.js).
// packs: in the order they are wanted. Nothing in them is of use before the engine runs, so their download waits for packGo: until then
// the whole link belongs to the engine. Each one starts when the one before has arrived, so the link is never idle while the game shows its
// legal screen, logos and menu, and what the city asks for next is already here or on its way.
// lean: the light preset's archives (tools/lean/lean.py).
function startPack(whichP, goP) {              // whichP: {packs, lean}, once the preset is known and before startIo; goP: the engine is here
  const worker = new Worker('io.js');
  whichP.then(which => { worker.postMessage(which); goP.then(() => worker.postMessage({ packGo: true })); });
  return worker;
}
// local: the player's own files (web/byo.js {listing, files}), when the server has no game folder.
function startIo(M, worker = new Worker('io.js'), local = null) {
  return new Promise((resolve, reject) => {
    worker.onmessage = () => resolve(worker);
    worker.onerror = e => reject(Error('web/io.js: ' + e.message));
    const mobile = /iPhone|iPad|iPod|Android/.test(navigator.userAgent) || (navigator.platform === 'MacIntel' && navigator.maxTouchPoints > 1) ||
      matchMedia('(pointer: coarse) and (hover: none)').matches;
    const lowMem = mobile || (typeof navigator.deviceMemory === 'number' && navigator.deviceMemory <= 8);
    worker.postMessage({ memory: M.wasmMemory, layout: M._rn_io_layout() >>> 0, local, lowMem, lang: globalThis.rnLang });
  });
}
let opening = null, pack = null, packGo = null, lean = false, warmIdleMs = 400;   // city warmer: quiet time after the last demand read (perf preset: 5 s)
if (typeof WorkerGlobalScope !== 'undefined' && self instanceof WorkerGlobalScope) onmessage = async ({ data }) => {
  if (data.packs) {
    lean = Boolean(data.lean);
    importScripts('release.js', 'opfs_io.js');
    let before = new Promise(ok => { packGo = ok; });
    opening = Promise.all(data.packs.map((url, i) => { const p = openBootPack(url, before, i ? 'rn-street' : 'rn-boot'); before = p.then(k => k.ended); return p; })).then(joinPacks);
    return;
  }
  if (data.packGo) { packGo?.(); return; }
  if (data.stats) return postMessage({ stats: pack && pack.stats });
  if (data.warmIdleMs) { warmIdleMs = data.warmIdleMs; return; }
  const { memory, layout, local } = data;
  const lowMem = Boolean(data.lowMem ?? data.mobile ?? (typeof self.navigator?.deviceMemory === 'number' && self.navigator.deviceMemory <= 8));
  pack = await opening;
  const [ready, seq, table, slots, stride, oResult, oStatus, oText, oCap, oNblk, oDst, oBlk, oUrl, oRange,
         oSt, oLen, oP, blockSize] = new Uint32Array(memory.buffer, layout, 18);
  // memory.buffer is taken anew wherever a guest address is used: the heap grows while requests are in flight.
  const i32 = () => new Int32Array(memory.buffer), bytes = () => new Uint8Array(memory.buffer);
  const word = a => i32()[a >>> 2] >>> 0;
  const text = a => { const m = bytes(); return new TextDecoder().decode(m.slice(a, m.indexOf(0, a))); };
  const publish = (a, v) => { const w = i32(); Atomics.store(w, a >>> 2, v); Atomics.notify(w, a >>> 2); };
  // fetch() and body reads that never settle (dead connection, stalled body) would hold an IoReq in IO_TAKEN forever and the
  // guest thread waiting on it would hang. No response headers or body bytes for IO_STALL_MS aborts the request; a slow link
  // that keeps delivering bytes resets the timer and is never cut. A short range body is a failure, not READY blocks.
  const IO_STALL_MS = 10000;
  async function fetchBytes(url, opts, stallMs = IO_STALL_MS) {
    const ctl = typeof AbortController === 'function' ? new AbortController() : { signal: undefined, abort() {} };
    const range = opts && opts.headers && (opts.headers.Range || opts.headers.range);
    let timer = null, fail = null, reader = null;
    const stalled = new Promise((_, reject) => { fail = reject; });
    const stop = () => { if (timer !== null) { clearTimeout(timer); timer = null; } };
    const arm = () => {
      stop();
      timer = setTimeout(() => {
        timer = null;
        const err = new Error('io.js: fetch stalled for ' + stallMs + ' ms');
        err.name = 'TimeoutError';
        try { ctl.abort(err); } catch (_) {}
        fail(err);
      }, stallMs);
    };
    try {
      arm();
      const r = await Promise.race([fetch(url, { ...opts, signal: ctl.signal }), stalled]);
      arm();
      let body;
      if (r.body && typeof r.body.getReader === 'function') {
        reader = r.body.getReader();
        const chunks = [];
        let total = 0;
        for (;;) {
          const { done, value } = await Promise.race([reader.read(), stalled]);
          if (done) break;
          if (value && value.length) {
            const c = value instanceof Uint8Array ? value : new Uint8Array(value);
            chunks.push(c);
            total += c.length;
            arm();
          }
        }
        stop();
        if (chunks.length === 1) {
          const c = chunks[0];
          body = c.byteOffset === 0 && c.byteLength === c.buffer.byteLength ? c : c.slice();
        } else {
          body = new Uint8Array(total);
          for (let i = 0, off = 0; i < chunks.length; off += chunks[i].length, i++) body.set(chunks[i], off);
        }
      } else {
        const ab = await Promise.race([r.arrayBuffer(), stalled]);
        stop();
        body = ab instanceof Uint8Array ? ab : new Uint8Array(ab);
      }
      const m = typeof range === 'string' && /^bytes=(\d+)-(\d+)$/.exec(range.trim());
      if (m) {
        const a = +m[1], b = +m[2];
        if ((r.status === 206 && body.length < b - a + 1) || (r.status === 200 && body.length < b + 1)) {
          const err = new Error('io.js: short response for ' + range);
          err.name = 'ShortReadError';
          throw err;
        }
      }
      return { status: r.status, body };
    } catch (e) {
      stop();
      if (reader) try { Promise.resolve(reader.cancel()).catch(() => {}); } catch (_) {}   // never wait on cancel(): it can stall too
      throw e;
    }
  }

  // In-worker LRU cache (<=8 MiB/file, 32 MiB cap) of the files asked for whole, without a range: eliminates repeated 3.03 MiB
  // PhysXCore.dll fetches (10x at boot!). Ranges stay out: host/files.c's block cache and the Cache API hold them already, and
  // a copy here had 0 hits in 73 MB put through a Chapter 2 load while it kept 32 MB (2026-12-19).
  const wholeCache = new Map();
  const GAME_Z = new TextEncoder().encode('{"piece":1,"files":{}}');
  // Persistent Cache API store for immutable /game/*.sds chunks (survives reload/revisit: ~1 ms SSD hit vs ~250 ms WAN).
  let diskCacheDisabled = !(!local && typeof self.caches !== 'undefined');
  const sdsCacheP = !diskCacheDisabled
    ? self.caches.open('mafia2-sds-v1').then(dc => { if (!dc) diskCacheDisabled = true; return dc; }).catch(() => { diskCacheDisabled = true; return null; })
    : Promise.resolve(null);
  const canDiskCache = (u, rng) => !local && !diskCacheDisabled && rng && u.startsWith('/game/') && u.toLowerCase().endsWith('.sds');
  const diskKey = (u, rng) => u + '?__r=' + encodeURIComponent(rng);
  // Write-through to the Cache API: what the guest asked for, as it asked (the same url and range comes back on a revisit).
  function diskPut(url, range, status, body, release = false) {
    if (!canDiskCache(url, range) || body.length === 0 || body.length > (16 << 20)) return false;
    // serve copies into wasm synchronously before this microtask. Response snapshots the bytes
    // before put starts. Only demand fetches own their buffer, prefetch slices share an archive.
    sdsCacheP.then(dc => {
      try {
        if (dc && !diskCacheDisabled) return dc.put(diskKey(url, range), new Response(body, {
          status: 200,
          headers: { 'Content-Type': 'application/octet-stream', 'X-Rn-Status': String(status) },
        }));
      } finally {
        if (release) (release.buffer || body.buffer).transfer?.(0);
      }
    }).catch(e => {
      if (e && e.name === 'QuotaExceededError') diskCacheDisabled = true;
    });
    return true;
  }
  // Chapter prefetch (host/files.c web_sds_opened posts a request with text == 2: "url\tsize" lines, nobody waits). The archives
  // are fetched whole, PF_CONC at a time (HTTP/2 multiplexes them: one round trip for all, not one each), and the guest's own
  // range reads of them are answered from memory (or join the fetch in flight). The newest PF_TOTAL_MAX bytes are kept.
  // What the load did not read is for later missions (Chapter 2: 43 of 48 files, 39 MB): PF_KEEP_MS after the last one arrives
  // it moves to the disk, as warmed pieces, which answer any range of it then and on the next visit.
  const PF_KEEP_MS = lowMem ? 5000 : 20000;
  const PF_CONC = lowMem ? 4 : 8, PF_CONC_DEMAND = lowMem ? 0 : 3;
  const PF_FILE_MAX = lowMem ? (8 << 20) : (24 << 20), PF_TOTAL_MAX = lowMem ? (16 << 20) : (160 << 20), FIRST_RUN_BLOCKS = 32;    // FIRST_RUN_BLOCKS: RA_FIRST in files.c
  const pf = new Map(), pfQueue = [];
  let pfActive = 0, pfBytes = 0, pfInFlightBytes = 0, demandNet = 0;      // demandNet: guest reads on the wire that no prefetch answers
  let pfSpillTimer = null, pfCacheFailed = false;
  function schedulePfSpill() {
    if (pfSpillTimer) { clearTimeout(pfSpillTimer); pfSpillTimer = null; }
    if (!pfActive && pfBytes > 0) pfSpillTimer = setTimeout(() => { pfSpillTimer = null; pfSpill().catch(() => {}); }, PF_KEEP_MS);
  }
  function pfStart(e) {
    if (e.started) return e.done;
    e.started = true;
    pfActive++;
    pfInFlightBytes += e.size;
    if (pfSpillTimer) { clearTimeout(pfSpillTimer); pfSpillTimer = null; }
    e.done = (async () => {
      try {
        const dc = !local && !diskCacheDisabled && e.url.startsWith('/game/') && e.url.toLowerCase().endsWith('.sds') ? await sdsCacheP : null;          // seen on an earlier visit: the disk serves it
        if (dc && await dc.match(diskKey(e.url, 'bytes=0-' + (Math.min(e.size, FIRST_RUN_BLOCKS * blockSize) - 1)))) return;
        if (dc && await dc.match(warmKey(e.url, 'done'))) { warmed.set(e.url, e.size); return; }
        const r = await fetchBytes(e.url, { priority: 'low' });
        if (r.status !== 200) return;
        const body = r.body;
        if (body.length !== e.size) { body.buffer.transfer?.(0); return; }       // not the file the index lists: leave it to the guest
        e.body = body;
        pfBytes += body.length;
        for (const [k, v] of pf) {
          if (pfBytes <= PF_TOTAL_MAX) break;
          if (v !== e && v.body) { pfBytes -= v.body.length; v.body.buffer.transfer?.(0); v.body = null; pf.delete(k); }
        }
        if (pfBytes > PF_TOTAL_MAX && e.body) {
          pfBytes -= e.body.length; e.body.buffer.transfer?.(0); e.body = null; pf.delete(e.url);
        }
      } catch {} finally {
        pfActive--; pfInFlightBytes -= e.size; pfPump();
        schedulePfSpill();
      }
    })();
    return e.done;
  }
  async function pfSpill() {                           // no Cache API, no room or a save that needs the room: release on lowMem/failure
    if (pfActive) return;
    const dc = !diskCacheDisabled ? await sdsCacheP : null;
    if (!dc || warmOff || diskCacheDisabled) {
      if (lowMem || !dc || diskCacheDisabled) {
        for (const [url, e] of pf) {
          if (e.body) { pfBytes -= e.body.length; e.body.buffer.transfer?.(0); e.body = null; }
          pf.delete(url);
        }
        pfQueue.length = 0;
      }
      return;
    }
    for (const [url, e] of pf) {
      if (pfActive) return;
      const body = e.body;
      if (!body) { pf.delete(url); continue; }
      try {
        for (let i = 0; i * WARM_CHUNK < body.length; i++) await dc.put(warmKey(url, i), new Response(body.subarray(i * WARM_CHUNK, (i + 1) * WARM_CHUNK)));
        if (e.body !== body) continue;                 // the guest read the rest meanwhile and freed it: the pieces are not all there
        await dc.put(warmKey(url, 'done'), new Response(String(e.size)));
        warmed.set(url, e.size);
      } catch (err) {
        if (err && err.name === 'QuotaExceededError') diskCacheDisabled = true;
        pfCacheFailed = true;
        for (const [u2, e2] of pf) {
          if (e2.body) { pfBytes -= e2.body.length; e2.body.buffer.transfer?.(0); e2.body = null; }
          pf.delete(u2);
        }
        pfQueue.length = 0;
        return;
      }
      if (e.body) { pfBytes -= body.length; body.buffer.transfer?.(0); e.body = null; }
      pf.delete(url);
      if (warmOff) break;
    }
    if (!pfCacheFailed && !warmOff && !diskCacheDisabled && pfQueue.length) pfPump();
  }
  // While a demand read is on the wire (a district or interior floor, say) no new prefetch starts past PF_CONC_DEMAND: it keeps most of the link.
  function pfPump() {
    const maxConc = demandNet ? PF_CONC_DEMAND : PF_CONC;
    while (pfActive < maxConc && pfQueue.length) {
      const next = pfQueue[0];
      if (next.started) { pfQueue.shift(); continue; }
      // Reserve one full demand read. Otherwise the next urgent read can evict a sibling
      // still needed by this chapter, forcing another transfer on high-latency links.
      if (lowMem && pfBytes + pfInFlightBytes + next.size > PF_TOTAL_MAX - PF_FILE_MAX) break;
      pfQueue.shift();
      pfStart(next);
    }
  }

  // Warmer. A first visit to a district waits on 8-22 MB of WAN reads and no prefetch covers pc/sds/city. While the link is quiet
  // this fetches what the game will ask for next, and nothing else, into the Cache API as WARM_CHUNK pieces; a guest read of a
  // warmed file is cut from those pieces on disk. Any demand read stops the warm fetch in flight, so it never competes with the game.
  // What comes next is not a guess: city_univers.sds holds one trigger box per border (AREAnnn_<district>_<district>) and per
  // interior door (AREAnnn_<0|1>_<interior>), and the engine loads the names of the boxes the player stands in. The worker reads the boxes
  // from the game's own copy as it goes by, the player's place from the game's memory, and orders the files by the seconds left
  // until the player can stand in one of their boxes.
  const WARM_CHUNK = 4 << 20, WARM_DIRS = ['pc/sds/city/', 'pc/sds_en/city/', 'pc/sds/traffic/', 'pc/sds/cars/', 'pc/sds/shops/', 'pc/sds/fmv/', 'pc/sds_en/fmv/'];
  const warmed = new Map();                     // url -> size, every chunk on disk
  let warmCtl = null, lastDemand = 0, warmHits = 0;
  let areas = null;                             // [{names, planes: [[nx, ny, nz, d]]}], world metres
  async function readAreas(d) {                 // the archive: "UEzl", then chunks {u32 size, u8 packed}, a packed one with 32 bytes before its zlib stream
    const v = new DataView(d.buffer, d.byteOffset, d.byteLength), parts = [];
    let i = 0;
    while (i < d.length - 9 && !(d[i] === 85 && d[i + 1] === 69 && d[i + 2] === 122 && d[i + 3] === 108)) i++;
    for (i += 9; i + 5 <= d.length;) {
      const n = v.getUint32(i, true), packed = d[i + 4]; i += 5;
      if (!n) break;
      parts.push(new Uint8Array(await (packed ? new Response(new Blob([d.subarray(i + 32, i + n)]).stream().pipeThrough(new DecompressionStream('deflate'))) : new Response(d.slice(i, i + n))).arrayBuffer()));
      i += n;
    }
    const raw = new Uint8Array(parts.reduce((s, p) => s + p.length, 0));
    parts.reduce((at, p) => (raw.set(p, at), at + p.length), 0);
    const f = new DataView(raw.buffer), str = new TextDecoder('latin1').decode(raw), out = [];
    // name, u32 1, 3 x 4 matrix, 17 bytes, u32 count, count planes {normal, distance}: inside a box, every plane gives >= 0
    for (const m of str.matchAll(/AREA\d+[_-]([\w-]+)\x01\0\0\0/g)) {
      const t = m.index + m[0].length, n = t + 69 <= raw.length ? f.getUint32(t + 65, true) : 0, planes = [];
      if (n < 4 || n > 64 || t + 69 + 16 * n > raw.length) continue;
      const q = Array.from({ length: 12 }, (_, k) => f.getFloat32(t + 4 * k, true));
      for (let k = 0; k < n; k++) {
        const [x, y, z, d0] = [0, 4, 8, 12].map(o => f.getFloat32(t + 69 + 16 * k + o, true));
        const w = [0, 4, 8].map(r => q[r] * x + q[r + 1] * y + q[r + 2] * z);
        planes.push([...w, d0 - w[0] * q[3] - w[1] * q[7] - w[2] * q[11] + (Math.abs(w[2]) > 0.7 ? 40 : 0)]);     // floors and roofs: hills lie ahead
      }
      if (!planes.flat().every(Number.isFinite)) continue;
      const a = { names: [], planes };
      const name = m[1].toLowerCase(), door = /^\d_(.+)$/.exec(name);
      a.names = door ? ['shops/' + door[1]] : name.split(/[_-]/).map(n => 'city/' + n);
      out.push(a);
    }
    return out;
  }
  // Vito's place, as web/cars.js self() has it: his car's matrix, or his body's place on foot. null: no player yet.
  function playerAt() {
    const d = new DataView(memory.buffer), u = a => a > 0 && a + 4 <= d.byteLength ? d.getUint32(a, true) : 0, f = a => a > 0 && a + 4 <= d.byteLength ? d.getFloat32(a, true) : NaN;
    const e = u(u(0x1abfe14) + 0x118);
    if (!e || (u(e + 0x1c) & 255) !== 16) return null;
    const own = u(e + 0x64), car = own && (u(own + 0x1c) & 255) === 18 ? own : 0, h = car ? 0 : u(e + 0x190);
    if (!car && !h) return null;
    const [x, y, z] = car ? [f(car + 0x1ac), f(car + 0x1bc), f(car + 0x1cc)] : [f(h + 0x1d8), f(h + 0x1dc), f(h + 0x1e0)];
    return Math.abs(x) < 1e4 && Math.abs(y) < 1e4 && Math.abs(z) < 1e4 && (x || y) ? { x, y, z } : null;
  }
  let place = null;                             // {x, y, z, vx, vy, t}
  function track() {
    const p = playerAt(), t = performance.now();
    if (!p) { place = null; return; }
    if (place && t - place.t < 200) return;
    const dt = place ? (t - place.t) / 1000 : 0;
    let vx = dt > 0 ? (p.x - place.x) / dt : 0, vy = dt > 0 ? (p.y - place.y) / dt : 0;
    if (Math.hypot(vx, vy) > 80) vx = vy = 0;                          // a chapter jump, not a drive
    else if (place) { vx = (vx + place.vx) / 2; vy = (vy + place.vy) / 2; }
    place = { ...p, vx, vy, t };
  }
  const WARM_NEAR_S = 20, WARM_AHEAD_S = 20, WARM_MPS = 10;       // straight ahead at the speed of now, and from any point of that line anywhere at 10 m/s
  const WARM_MOVIE_S = 3;                       // the chapter's next cutscene goes before a place further away than this
  function secondsTo() {                        // name -> seconds until the player can stand in one of its boxes
    const out = new Map();
    if (!areas) return out;
    if (!place) {                               // no player to ask (a cutscene, a load): the districts that share a border with the last two read
      const at = cityReads.slice(-2).map(n => 'city/' + n.replace(/_z$/, ''));
      for (const a of areas) if (a.names.some(n => at.includes(n))) for (const n of a.names) out.set(n, WARM_NEAR_S / 2);
      return out;
    }
    const { x, y, z, vx, vy } = place, steps = Math.hypot(vx, vy) < 3 ? 1 : WARM_AHEAD_S / 2 + 1;
    for (const a of areas) {
      let s = Infinity;
      for (let k = 0; k < steps; k++) {
        const px = x + vx * k * 2, py = y + vy * k * 2;
        let out = 0;                            // metres outside
        for (const [nx, ny, nz, d] of a.planes) out = Math.max(out, -(nx * px + ny * py + nz * z + d));
        s = Math.min(s, k * 2 + out / WARM_MPS);
      }
      for (const n of a.names) if (!(out.get(n) <= s)) out.set(n, s);
    }
    return out;
  }
  // What the game read tells the rest: the season (only from a district that has both files: Sicily and the interiors have one all
  // year), the chapter, its last cutscene and the language in use. A file the game opened, it reads whole: it is never warmed again.
  const seasonal = new Set(), taken = new Set(), cityReads = [];          // seasonal comes with the file list, maybe after the first reads
  const winter = () => { for (let i = cityReads.length - 1; i >= 0; i--) if (seasonal.has(cityReads[i].replace(/_z$/, ''))) return cityReads[i].endsWith('_z'); return null; };
  let chapter = null, lastMovie = '', langDir = '';
  function sawRead(url) {
    const m = /^\/game\/(?:lean\/)?pc\/sds(_\w+)?\/(\w+)\/([^/]+)\.sds$/i.exec(url);
    if (!m) return;
    const dir = m[2].toLowerCase(), name = m[3].toLowerCase(), ch = /^(?:script|missionscript)$/.test(dir) && /^m(\d\d)/.exec(name);
    taken.add(url);
    if (m[1]) langDir = m[1].toLowerCase();
    if (dir === 'city') cityReads.push(name);
    if (ch && ch[1] !== chapter) { chapter = ch[1]; lastMovie = ''; }
    if (dir === 'fmv' && name > lastMovie) lastMovie = name;
  }
  let linkMBps = NaN;                           // the last demand read of 1 MB or more, MB/s
  const WARM_LINK_MBPS = 60;
  globalThis.rnWarm = () => ({ files: warmed.size, hits: warmHits, boxes: areas?.length ?? 0, place, linkMBps });   // tools/lab prof 'w:io.js rnWarm()'
  const warmKey = (url, i) => url + '?__c=' + i;
  const warmAbort = () => { lastDemand = performance.now(); if (warmCtl) { warmCtl.abort(); warmCtl = null; } };
  // Saves outrank the warmed copy: snap.js asks for the room when a save hits the quota (a private window caps the origin
  // near 900 MB while estimate() still reports gigabytes). Warming stops for the session and every piece is dropped.
  let warmOff = false;
  if (typeof BroadcastChannel !== 'undefined') {
    const bc = new BroadcastChannel('rn-io');
    bc.onmessage = async ev => {
      if (ev.data === 'free-pack') { pack?.drop(); console.log('io.js: boot pack dropped for a save'); return bc.postMessage('pack-freed'); }
      if (ev.data !== 'free-warm') return;
      warmOff = true; warmAbort(); warmed.clear(); begun.clear(); live = null;
      let n = 0;
      const dc = await sdsCacheP.catch(() => null);
      if (dc) await Promise.all((await dc.keys().catch(() => [])).filter(k => k.url.includes('?__c=')).map(k => (n++, dc.delete(k).catch(() => {}))));
      console.log(`io.js: city warm dropped for a save, ${n} pieces freed`);
      bc.postMessage('warm-freed');
    };
  }
  // Files the warmer has begun: url -> {size, n}, pieces 0..n-1 on disk. live: the piece on the wire, {url, at, buf, got}: a demand
  // read stops it, what came stays, and the rest is asked for later or by the game's own read of that file.
  const begun = new Map();
  let live = null;
  const haveBytes = url => {
    const p = begun.get(url), disk = p ? p.n * WARM_CHUNK : 0;
    return live && live.url === url && live.at === disk ? disk + live.got : disk;
  };
  async function warmLoop() {
    const dc = await sdsCacheP;
    if (!dc) return;
    let list;
    try { list = await (await fetch(lean ? '/game-files.lean.json' : '/game-files.json', { priority: 'low' })).json(); } catch { return; }
    if (!Array.isArray(list)) list = list.game || [];
    const files = new Map();                    // "city/high_z" -> [url, size]; "_encity/shinterier": the copy a language has, which the game prefers
    const movies = [];
    for (const [p, n, r] of list) {
      const low = p.toLowerCase();
      if (!(n > 0) || !low.endsWith('.sds')) continue;
      const url = '/game/' + (r || p).split('/').map(encodeURIComponent).join('/'), m = /^pc\/sds(_\w+)?\/(city|shops)\/([^/]+)\.sds$/.exec(low);
      if (m) files.set((m[1] || '') + m[2] + '/' + m[3], [url, n]);
      if (m && m[2] === 'city' && m[3].endsWith('_z')) seasonal.add(m[3].slice(0, -2));
      const f = /^pc\/sds(_\w+)?\/fmv\/(fmv(\d\d)[^/]*)\.sds$/.exec(low);
      if (f) movies.push({ item: [url, n], lang: f[1] || '', name: f[2], ch: f[3] });
      if (WARM_DIRS.some(d => low.startsWith(d)) && await dc.match(warmKey(url, 'done'))) warmed.set(url, n);      // a revisit
    }
    movies.sort((a, b) => a.name < b.name ? -1 : 1);
    // A phone, or a player who pays by the megabyte, gets only what is seconds away: bytes the game is about to ask for anyway.
    const net = self.navigator?.connection, frugal = () => lowMem || Boolean(net && (net.saveData || net.type === 'cellular'));
    const skip = new Set();                     // read by the game on an earlier visit, or it failed
    const wanted = url => !warmed.has(url) && !taken.has(url) && !skip.has(url);
    function next() {                           // [url, size, seconds]
      let best = null;
      const snow = winter();
      for (const [name, s] of secondsTo()) {
        if (s > (frugal() ? WARM_NEAR_S / 2 : WARM_NEAR_S)) continue;
        const base = name.slice(name.indexOf('/') + 1), twin = name.startsWith('city/') && seasonal.has(base);
        if (twin && snow === null) continue;
        const file = twin && snow ? name + '_z' : name, f = files.get(langDir + file) || files.get(file);
        if (f && wanted(f[0]) && !(best && best[2] <= s)) best = [...f, s];
      }
      if (frugal() || !chapter) return best;
      const ahead = movies.filter(q => q.ch === chapter && q.name >= lastMovie && (!q.lang || q.lang === langDir) && !taken.has(q.item[0]));
      const f = ahead.find(q => wanted(q.item[0])), due = f && f.name.replace(/_d$/, '') === ahead[0].name.replace(/_d$/, '');
      return f && (!best || (due && best[2] >= WARM_MOVIE_S)) ? [...f.item, WARM_NEAR_S] : best;
    }
    const pause = ms => new Promise(res => setTimeout(res, ms));
    const quiet = async idle => { while (demandNet || pfActive || pfQueue.length || performance.now() - lastDemand < idle) { track(); await pause(250); } };
    let got = 0, bytes = 0;
    async function piece(url, size, at, idle) {               // bytes at.. of the file into live.buf; false: it cannot be had
      const len = Math.min(size - at, WARM_CHUNK);
      if (!live || live.url !== url || live.at !== at) live = { url, at, buf: new Uint8Array(len), got: 0 };
      const L = live;
      for (let tries = 0; L.got < len; ) {
        await quiet(idle);
        if (warmOff || taken.has(url) || live !== L) return false;
        const ctl = warmCtl = new AbortController(), before = L.got;
        try {
          const r = await fetch(url, { headers: { Range: `bytes=${at + L.got}-${at + len - 1}` }, signal: ctl.signal, priority: 'low' });
          if (r.status !== 206) return false;
          const reader = r.body.getReader();
          for (;;) {
            const { done, value } = await reader.read();
            if (done) break;
            if (L.got + value.length > len) return false;
            L.buf.set(value, L.got); L.got += value.length; bytes += value.length;
          }
        } catch {} finally { if (warmCtl === ctl) warmCtl = null; }
        if (L.got === before && ++tries === 30) return false;
      }
      return true;
    }
    await pause(Math.max(0, 15000 - performance.now()));                                // boot reads first
    // Only a slow link gains anything: from a local disk or a LAN (the dev server, 8810) the copy would only fill the disk.
    while (!(linkMBps < WARM_LINK_MBPS)) await pause(2000);
    while (!warmOff) {
      track();
      const job = next();
      if (!job) { await pause(1000); continue; }
      const [url, size, s] = job;
      try {
        if (!begun.has(url)) {
          if (await dc.match(diskKey(url, 'bytes=0-' + (Math.min(size, FIRST_RUN_BLOCKS * blockSize) - 1)))) { skip.add(url); continue; }
          // Chrome's quota follows the free disk: stop while 2 GB of it would still be left to the machine.
          const est = self.navigator.storage ? await self.navigator.storage.estimate().catch(() => null) : null;
          if (est && est.quota - est.usage < 2 * 1024 ** 3 + 32 * WARM_CHUNK) { console.log('io.js: warmer stopped, the disk is nearly full'); break; }
          let n = 0;
          while (n * WARM_CHUNK < size && await dc.match(warmKey(url, n))) n++;         // begun on an earlier visit
          begun.set(url, { size, n });
        }
        const p = begun.get(url);
        if (p.n * WARM_CHUNK < size) {                        // one piece, then look again: the player may have turned
          if (!await piece(url, size, p.n * WARM_CHUNK, s < WARM_NEAR_S ? Math.min(warmIdleMs, 1000) : warmIdleMs)) { if (!taken.has(url)) skip.add(url); continue; }
          if (warmOff) break;
          const buf = live.buf;
          await dc.put(warmKey(url, p.n), new Response(buf));
          p.n++;
          if (live && live.buf === buf) live = null;
          buf.buffer.transfer?.(0);              // freed now: this worker collects so rarely that hundreds of MB of pieces pile up
        }
        if (p.n * WARM_CHUNK < size) continue;
        await dc.put(warmKey(url, 'done'), new Response(String(size)));
        warmed.set(url, size); begun.delete(url);
        if (got++ % 10 === 0) console.log(`io.js: warmed ${url} (${got} files, ${(bytes / 1048576).toFixed(0)} MB this visit)`);
      } catch (e) {
        if (e && e.name === 'QuotaExceededError') { console.log('io.js: warmer stopped, disk quota full'); break; }
        skip.add(url);
      }
    }
    live = null;
  }
  // A read of a warmed file, from its pieces on disk (null: not warmed, or a piece is gone).
  async function warmRead(url, range, off) {
    const size = warmed.get(url);
    if (size === undefined) return null;
    const dc = await sdsCacheP;
    const b = range ? Math.min(size - 1, Number(range.slice(6).split('-')[1] || size - 1)) : size - 1, a = range ? off : 0;
    if (a > b) return { status: 416, length: 0, read() {} };
    const out = new Uint8Array(b - a + 1);
    for (let i = Math.floor(a / WARM_CHUNK); i * WARM_CHUNK <= b; i++) {
      const hit = await dc.match(warmKey(url, i));
      if (!hit) { warmed.delete(url); return null; }
      if (!warmHits++) console.log('io.js: first read served from the warmed city: ' + url);
      // Only the bytes asked for leave the disk, and they are freed at once: reading each 4 MB piece whole for a 256 KB
      // read left its buffer to a collector that rarely runs here (tools/snap/warm_mem_probe.mjs: +21 to +75 MiB of
      // renderer per 600 reads against +1 to +7, and 4x the time).
      const blob = await hit.blob(), c0 = i * WARM_CHUNK;
      const s0 = Math.max(a, c0), s1 = Math.min(b + 1, c0 + WARM_CHUNK);
      if (blob.size < s1 - c0) { warmed.delete(url); return null; }      // a short piece: the file streams as before
      const c = new Uint8Array(await blob.slice(s0 - c0, s1 - c0).arrayBuffer());
      out.set(c, s0 - a);
      c.buffer.transfer?.(0);
    }
    return { status: range ? 206 : 200, length: out.length, buf: out, read: (into, from) => into.set(out.subarray(from, from + into.length)) };
  }
  // A read of a file the warmer only began: what is here (pieces on disk, then the piece that was on the wire) and the rest from the
  // network. null: nothing usable here.
  async function begunRead(url, range, off) {
    const p = begun.get(url), size = p?.size ?? 0, b = Math.min(size - 1, Number(range.slice(6).split('-')[1] || size - 1)), end = Math.min(b + 1, haveBytes(url));
    if (!(off < end)) return null;
    const out = new Uint8Array(b - off + 1), disk = p.n * WARM_CHUNK;
    if (end > disk) { const from = Math.max(off, disk); out.set(live.buf.subarray(from - disk, end - disk), from - off); }
    const rest = end <= b ? fetchBytes(url, { priority: 'high', headers: { Range: `bytes=${end}-${b}` } }) : null;
    rest?.catch(() => {});                       // awaited below, after the disk
    const dc = await sdsCacheP;
    for (let i = Math.floor(off / WARM_CHUNK); i * WARM_CHUNK < Math.min(end, disk); i++) {
      const c0 = i * WARM_CHUNK, s0 = Math.max(off, c0), s1 = Math.min(end, c0 + WARM_CHUNK), hit = await dc.match(warmKey(url, i)).catch(() => null);
      const blob = hit && await hit.blob();
      if (!blob || blob.size < s1 - c0) { begun.delete(url); return null; }
      out.set(new Uint8Array(await blob.slice(s0 - c0, s1 - c0).arrayBuffer()), s0 - off);
    }
    if (rest) {
      const r = await rest;
      if (r.status !== 206 || r.body.length !== b + 1 - end) return null;
      out.set(r.body, end - off);
    }
    if (!warmHits++) console.log('io.js: first read served from the warmed city: ' + url);
    return { status: 206, body: out };
  }
  // city_univers.sds as the game reads it (whole, in one run): the boxes come out of the same bytes, no extra download.
  function learnAreas(got, off) {
    if (off || got.length < 200000) return;
    const d = new Uint8Array(got.length);
    got.read(d, 0);
    readAreas(d).then(a => { if (a.length) { areas = a; console.log(`io.js: ${a.length} border boxes read from city_univers.sds`); } }).catch(e => console.warn('io.js: no border boxes: ' + e.message));
  }
  if (!local && typeof self.caches !== 'undefined') warmLoop().catch(e => console.warn('io.js: warmer stopped: ' + e.message));
  function prefetch(lines) {
    for (const line of lines.split('\n')) {
      const [url, sz] = line.split('\t'), size = Number(sz);
      if (!url || !(size > 0) || size > PF_FILE_MAX || pf.has(url)) continue;
      const e = { url, size, body: null, started: false, done: null };
      pf.set(url, e);
      pfQueue.push(e);
    }
    pfPump();
  }
  // The main thread reads a loading text picture (LoadingScreenText1..8, 128 KB, mafia2.exe 0x17d4de0) in the middle of a drive, while a
  // district fills the link: the picture stood still 588 and 700 ms. All eight of the player's language come with the world's load and
  // stay in memory (1 MB): through the chapter prefetch store one of two still took 215 ms (why: UNKNOWN).
  const texts = new Map();
  function loadingTexts() {
    const l = { cz: '_Czech', fr: '_French', de: '_German', it: '_Italian', pl: '_Polish', ru: '_Russian', spa: '_Spanish' }[data.lang] || '';
    for (let n = 1; n < 9; n++) {
      const url = `/game/edit/maps/loading/LoadingScreenText${n}${l}.dds`;
      fetchBytes(url, { priority: 'high' }).then(r => { if (r.status === 200) texts.set(url, r.body); }).catch(() => {});
    }
  }
  let wholeBytes = 0;
  globalThis.rnIoMem = () => ({ pfMB: pfBytes / 1048576, pfInFlightMB: pfInFlightBytes / 1048576, pfBodies: [...pf.values()].filter(e => e.body).length, pfQueued: pfQueue.length, wholeMB: wholeBytes / 1048576, lowMem, diskCacheDisabled });
  const WHOLE_MAX_FILE = lowMem ? (4 << 20) : (8 << 20), WHOLE_MAX_TOTAL = lowMem ? (8 << 20) : (32 << 20);
  function cachePut(url, body) {
    if (body.length === 0 || body.length > WHOLE_MAX_FILE) return;
    if (url.includes('/save/') || url.includes('save-files') || url.startsWith('blob:')) return;
    if (wholeCache.has(url)) {
      const prev = wholeCache.get(url);
      wholeBytes -= prev.length;
      wholeCache.delete(url);
      if (prev !== body) prev.buffer.transfer?.(0);
    }
    while (wholeBytes + body.length > WHOLE_MAX_TOTAL && wholeCache.size) {
      const k = wholeCache.keys().next().value;
      const evicted = wholeCache.get(k);
      wholeBytes -= evicted.length;
      wholeCache.delete(k);
      evicted.buffer.transfer?.(0);
    }
    wholeCache.set(url, body);
    wholeBytes += body.length;
  }
  // What the server would answer for /game and /movies, from the player's files; null = not ours (saves), fetch it.
  async function own(url, range) {
    const path = decodeURIComponent(url.split('?')[0]).toLowerCase();
    let body, status = 200;
    if (path === '/game-files.json') body = new TextEncoder().encode(local.listing);
    else if (path === '/game-z.json') body = new TextEncoder().encode('{"piece":1,"files":{}}');
    else if (path.startsWith('/game/') || path.startsWith('/movies/')) {
      const file = local.files.get(path);
      // An empty 206 for an absent movie: BinkOpen fails at once. A 404 would be asked again for 7 s (host/files.c web_read).
      if (!file) return { status: path.startsWith('/movies/') ? 206 : 404, length: 0, read() {} };
      let part = file;
      if (range) {
        const [a, b] = range.slice(6).split('-');
        part = file.slice(+a, b ? +b + 1 : file.size);
        status = 206;
      }
      body = new Uint8Array(await part.arrayBuffer());
    } else return null;
    return { status, length: body.length, read: (into, from) => into.set(body.subarray(from, from + into.length)) };
  }
  // The mission script archive of a chapter (or of free ride) names the scene seconds before its world draws: the page tells the renderer
  // (web/gpu.js setScene), which compiles that scene's pipelines while it loads. Only that folder counts: 11 stream lines also load another
  // chapter's script or sound archives (m07 loads m08rivermuz3 while it plays, free ride the prison of m06), none two mission scripts
  // (tools/census/streammap_scene.py).
  let scene = '';
  function sceneOf(url) {
    const m = /\/missionscript\/(m\d\d|freeraid)/i.exec(url), name = !m ? '' : /^f/i.test(m[1]) ? 'free' : m[1].toLowerCase();
    if (name && !scene && !local) loadingTexts();
    if (name && name !== scene) postMessage({ scene: scene = name });
  }
  async function serve(q) {          // q: an IoReq, whose first word is its state
    if (word(q + oText) === 2) {     // chapter prefetch: no waiter, the slot is free at once
      if (!local) prefetch(text(q + oUrl));
      publish(q, 0);
      return;
    }
    sceneOf(text(q + oUrl));         // after the prefetch: m07's first m08 archive prefetches all of m08, its mission script included
    const asked = text(q + oUrl), url = lean && asked === '/game-files.json' ? '/game-files.lean.json' : asked, range = text(q + oRange), off = range ? Number(range.slice(6).split('-')[0]) : 0;
    // The public site has no /game-z.json object: answer the empty piece index here instead of a 404 round trip.
    let got = !range && url === '/game-z.json' ? {
      status: 200, length: GAME_Z.length, read: (into, from) => into.set(GAME_Z.subarray(from, from + into.length)),
    } : null;                                            // {status, length, read(into, from)}
    if (!got && pack) try { got = await pack.find(url, range); } catch (e) { console.warn('io.js: boot pack lookup failed: ' + e.message); }
    sawRead(url);
    if (!got && local) try { got = await own(url, range); } catch {}
    if (!got && texts.has(url)) {
      const body = texts.get(url), part = range ? body.subarray(off, Number(range.slice(6).split('-')[1] || body.length) + 1) : body;
      got = { status: range ? 206 : 200, length: part.length, read: (into, from) => into.set(part.subarray(from, from + into.length)) };
    }
    if (!got && wholeCache.has(url)) {
      const body = wholeCache.get(url);
      wholeCache.delete(url); wholeCache.set(url, body);
      got = { status: 200, length: body.length, read: (into, from) => into.set(body.subarray(from, from + into.length)) };
    }
    let disposable;
    const pe = !got && !local && pf.get(url);
    if (pe) {                        // prefetched (or being fetched, or about to be: a demand read jumps the queue)
      warmAbort();
      await pfStart(pe);
      if (pe.body) {
        const all = pe.body, a = range ? off : 0, b = range ? Number(range.slice(6).split('-')[1]) : NaN;
        const part = a >= all.length ? new Uint8Array(0) : all.subarray(a, Number.isFinite(b) ? Math.min(b + 1, all.length) : all.length);
        const st = !range ? 200 : part.length ? 206 : 416;
        got = { status: st, length: part.length, read: (into, from) => into.set(part.subarray(from, from + into.length)) };
        pf.delete(url);
        // Once every byte went to the guest, files.c's block cache holds the file: the copy here would only double it.
        const done = (pe.served = (pe.served || 0) + part.length) >= all.length;
        if (done) { pfBytes -= all.length; pe.body = null; pfPump(); }
        else pf.set(url, pe);                                          // most recently used last
        const diskPending = st === 206 && diskPut(url, range, 206, part, done ? all : null);
        if (done && !diskPending) disposable = all;
      }
    }
    if (!got && !local && warmed.has(url)) try { got = await warmRead(url, range, off); if (got?.buf) disposable = got.buf; } catch {}
    if (!got && canDiskCache(url, range)) {
      const dc = await sdsCacheP;
      if (dc) {
        try {
          const hit = await dc.match(diskKey(url, range));
          if (hit) {
            const body = new Uint8Array(await hit.arrayBuffer());
            const st = Number(hit.headers.get('x-rn-status')) || 206;
            if (body.length > 0) {
              disposable = body;
              got = { status: st, length: body.length, read: (into, from) => into.set(body.subarray(from, from + into.length)) };
            }
          }
        } catch {}
      }
    }
    if (!got) try {
      let r, body;
      demandNet++; warmAbort();
      try {
        const t0 = performance.now();
        const part = !local && range && haveBytes(url) > off ? await begunRead(url, range, off) : null;
        r = part || await fetchBytes(url, { priority: 'high', headers: range ? { Range: range } : undefined });
        body = r.body;
        if (!part && body.length >= (1 << 20)) linkMBps = body.length / 1048.576 / Math.max(1, performance.now() - t0);
      } finally { demandNet--; pfPump(); }
      if (r.status === 200 && !range) cachePut(url, body);
      const diskPending = (r.status === 206 || r.status === 200) && diskPut(url, range, r.status, body, true);
      if (!diskPending && wholeCache.get(url) !== body) disposable = body;
      got = { status: r.status, length: body.length, read: (into, from) => into.set(body.subarray(from, from + into.length)) };
    } catch {}
    if (got && !areas && /\/city_univers\.sds$/i.test(url)) learnAreas(got, off);
    const status = got ? got.status : 0, len = got ? got.length : 0;
    // A server that ignores Range sends the whole file (200): the part is cut from it.
    const ok = got && (status === 206 || status === 200), from = status === 200 && range ? off : 0;
    const nblk = word(q + oNblk);
    if (nblk) {                      // a cache run: each block gets its part and is published; nobody waits on the request
      for (let k = 0; k < nblk; k++) {
        const block = word(q + oBlk + 4 * k);
        const n = ok ? Math.max(0, Math.min(blockSize, len - from - k * blockSize)) : 0;
        if (n) got.read(new Uint8Array(memory.buffer, word(block + oP), n), from + k * blockSize);
        i32()[(block + oLen) >>> 2] = n;
        publish(block + oSt, n ? 2 : 0);          // BLK_READY, or BLK_FREE: its reader asks again, with retries
      }
      disposable?.buffer.transfer?.(0);
      publish(q, 0);                              // IO_FREE
      return;
    }
    const isText = word(q + oText), cap = word(q + oCap);
    const n = !got ? -1 : isText ? (status === 200 ? len : -2) : !ok ? -2
      : range && status === 200 && len - from < cap ? -2 : !range && len > cap ? -2 : Math.min(len - from, cap);
    if (n > 0 && n <= cap) got.read(new Uint8Array(memory.buffer, word(q + oDst), n), from);
    disposable?.buffer.transfer?.(0);
    i32()[(q + oResult) >>> 2] = n;
    i32()[(q + oStatus) >>> 2] = status;
    publish(q, 4);                                // IO_DONE
  }

  // An exception must never leave an IoReq in IO_TAKEN: the guest thread waiting on it would hang forever.
  function failReq(q) {
    try {
      const nblk = word(q + oNblk);
      if (nblk) {
        for (let k = 0; k < nblk; k++) {
          const block = word(q + oBlk + 4 * k);
          i32()[(block + oLen) >>> 2] = 0;
          publish(block + oSt, 0);                 // BLK_FREE: its reader asks again, with retries
        }
        publish(q, 0);                              // IO_FREE
      } else {
        i32()[(q + oResult) >>> 2] = -1;
        i32()[(q + oStatus) >>> 2] = 0;
        publish(q, 4);                              // IO_DONE: the caller retries (host/files.c web_read)
      }
    } catch (_) {}
  }
  async function serveSafe(q) {
    try { await serve(q); } catch (e) { console.warn('io.js: request failed: ' + (e && e.message || e)); failReq(q); }
  }

  Atomics.store(i32(), ready >>> 2, 1);
  postMessage('ready');
  for (;;) {
    const seen = Atomics.load(i32(), seq >>> 2);
    for (let k = 0; k < slots; k++) {
      const q = table + k * stride;
      if (Atomics.compareExchange(i32(), q >>> 2, 2, 3) === 2) serveSafe(q);   // IO_POSTED -> IO_TAKEN
    }
    if (typeof Atomics.waitAsync === 'function') {
      const w = Atomics.waitAsync(i32(), seq >>> 2, seen);
      if (w.async) await w.value;
    } else if (typeof Atomics.wait === 'function') {
      Atomics.wait(i32(), seq >>> 2, seen, 2);
      await new Promise(r => setTimeout(r, 0));
    } else {
      await new Promise(r => setTimeout(r, 2));
    }
  }
};
