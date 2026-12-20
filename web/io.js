'use strict';
// The game's file requests (host/files.c rn_io_get and run_start): guest threads post them in a table in shared wasm memory
// and this worker fetches them, several at once, writing into that memory and waking whoever waits. The page's main thread
// only starts it (startIo, from web/boot.js).
// startPack (optional, before the module compiles so the two overlap): the same worker, fetching a boot pack (web/opfs_io.js).
function startPack(url) {
  const worker = new Worker('io.js');
  worker.postMessage({ pack: url });
  return worker;
}
// local: the player's own files (web/byo.js {listing, files}), when the server has no game folder.
function startIo(M, worker = new Worker('io.js'), local = null) {
  return new Promise((resolve, reject) => {
    worker.onmessage = () => resolve(worker);
    worker.onerror = e => reject(Error('web/io.js: ' + e.message));
    worker.postMessage({ memory: M.wasmMemory, layout: M._rn_io_layout() >>> 0, local });
  });
}
let opening = null, pack = null, warmIdleMs = 400;   // city warmer: quiet time after the last demand read (perf preset: 5 s)
if (typeof WorkerGlobalScope !== 'undefined' && self instanceof WorkerGlobalScope) onmessage = async ({ data }) => {
  if (data.pack) { importScripts('opfs_io.js'); opening = openBootPack(data.pack); return; }
  if (data.stats) return postMessage({ stats: pack && pack.stats });
  if (data.warmIdleMs) { warmIdleMs = data.warmIdleMs; return; }
  const { memory, layout, local } = data;
  pack = await opening;
  const [ready, seq, table, slots, stride, oResult, oStatus, oText, oCap, oNblk, oDst, oBlk, oUrl, oRange,
         oSt, oLen, oP, blockSize] = new Uint32Array(memory.buffer, layout, 18);
  // memory.buffer is taken anew wherever a guest address is used: the heap grows while requests are in flight.
  const i32 = () => new Int32Array(memory.buffer), bytes = () => new Uint8Array(memory.buffer);
  const word = a => i32()[a >>> 2] >>> 0;
  const text = a => { const m = bytes(); return new TextDecoder().decode(m.slice(a, m.indexOf(0, a))); };
  const publish = (a, v) => { const w = i32(); Atomics.store(w, a >>> 2, v); Atomics.notify(w, a >>> 2); };

  // In-worker LRU cache (<=8 MiB/file, 32 MiB cap) of the files asked for whole, without a range: eliminates repeated 3.03 MiB
  // PhysXCore.dll fetches (10x at boot!). Ranges stay out: host/files.c's block cache and the Cache API hold them already, and
  // a copy here had 0 hits in 73 MB put through a Chapter 2 load while it kept 32 MB (2026-12-19).
  const wholeCache = new Map();
  const GAME_Z = new TextEncoder().encode('{"piece":1,"files":{}}');
  // Persistent Cache API store for immutable /game/*.sds chunks (survives reload/revisit: ~1 ms SSD hit vs ~250 ms WAN).
  const sdsCacheP = (!local && typeof self.caches !== 'undefined')
    ? self.caches.open('mafia2-sds-v1').catch(() => null)
    : Promise.resolve(null);
  const canDiskCache = (u, rng) => !local && rng && u.startsWith('/game/') && u.toLowerCase().endsWith('.sds');
  const diskKey = (u, rng) => u + '?__r=' + encodeURIComponent(rng);
  // Write-through to the Cache API: what the guest asked for, as it asked (the same url and range comes back on a revisit).
  function diskPut(url, range, status, body) {
    if (!canDiskCache(url, range) || body.length === 0 || body.length > (16 << 20)) return;
    sdsCacheP.then(dc => dc && dc.put(diskKey(url, range), new Response(body, {
      status: 200,
      headers: { 'Content-Type': 'application/octet-stream', 'X-Rn-Status': String(status) },
    })).catch(() => {}));
  }
  // Chapter prefetch (host/files.c web_sds_opened posts a request with text == 2: "url\tsize" lines, nobody waits). The archives
  // are fetched whole, PF_CONC at a time (HTTP/2 multiplexes them: one round trip for all, not one each), and the guest's own
  // range reads of them are answered from memory (or join the fetch in flight). The newest PF_TOTAL_MAX bytes are kept.
  // What the load did not read is for later missions (Chapter 2: 43 of 48 files, 39 MB): PF_KEEP_MS after the last one arrives
  // it moves to the disk, as warmed pieces, which answer any range of it then and on the next visit.
  const PF_KEEP_MS = 20000;
  const PF_CONC = 8, PF_FILE_MAX = 24 << 20, PF_TOTAL_MAX = 160 << 20, FIRST_RUN_BLOCKS = 32;    // FIRST_RUN_BLOCKS: RA_FIRST in files.c
  const pf = new Map(), pfQueue = [];
  let pfActive = 0, pfBytes = 0, demandNet = 0;      // demandNet: guest reads on the wire that no prefetch answers
  function pfStart(e) {
    if (e.started) return e.done;
    e.started = true;
    pfActive++;
    e.done = (async () => {
      try {
        const dc = canDiskCache(e.url, 'x') ? await sdsCacheP : null;          // seen on an earlier visit: the disk serves it
        if (dc && await dc.match(diskKey(e.url, 'bytes=0-' + (Math.min(e.size, FIRST_RUN_BLOCKS * blockSize) - 1)))) return;
        if (dc && await dc.match(warmKey(e.url, 'done'))) { warmed.set(e.url, e.size); return; }
        const r = await fetch(e.url);
        if (r.status !== 200) return;
        const body = new Uint8Array(await r.arrayBuffer());
        if (body.length !== e.size) return;                                     // not the file the index lists: leave it to the guest
        e.body = body;
        pfBytes += body.length;
        for (const [k, v] of pf) {
          if (pfBytes <= PF_TOTAL_MAX) break;
          if (v !== e && v.body) { pfBytes -= v.body.length; pf.delete(k); }
        }
      } catch {} finally {
        pfActive--; pfPump();
        if (!pfActive && !pfQueue.length) setTimeout(() => pfSpill().catch(() => {}), PF_KEEP_MS);
      }
    })();
    return e.done;
  }
  async function pfSpill() {                           // no Cache API, no room or a save that needs the room: they stay in memory
    const dc = await sdsCacheP;
    for (const [url, e] of pf) {
      if (!dc || warmOff) return;
      const body = e.body;
      if (!body) continue;
      for (let i = 0; i * WARM_CHUNK < body.length; i++) await dc.put(warmKey(url, i), new Response(body.subarray(i * WARM_CHUNK, (i + 1) * WARM_CHUNK)));
      await dc.put(warmKey(url, 'done'), new Response(String(e.size)));
      if (warmOff) return;
      warmed.set(url, e.size);
      if (e.body) { pfBytes -= body.length; e.body = null; }
    }
  }
  // While a demand read is on the wire (a district or interior floor, say) no new prefetch starts past 3 streams: it keeps most of the link.
  function pfPump() { while (pfActive < (demandNet ? 3 : PF_CONC) && pfQueue.length) pfStart(pfQueue.shift()); }

  // City warmer. A first visit to a district blocks the game on 8-11 MB WAN reads (the maintainer's 25 min diag, 2026-12-18T00-20-15:
  // 0-14 fps at 1277/1302/1345 s, 2-20 MB/s), and no prefetch covers pc/sds/city. While the link is quiet this fetches the
  // streamed world (city, traffic, cars, then interiors and cutscenes: 2.7 GB) one file at a time into the Cache API as WARM_CHUNK pieces; a guest read of a warmed
  // file is cut from those pieces on disk. Any demand read aborts the warm fetch in flight, so it never competes with the game.
  const WARM_CHUNK = 4 << 20, WARM_DIRS = ['pc/sds/city/', 'pc/sds_en/city/', 'pc/sds/traffic/', 'pc/sds/cars/', 'pc/sds/shops/', 'pc/sds/fmv/', 'pc/sds_en/fmv/'];
  const warmed = new Map();                     // url -> size, every chunk on disk
  let warmCtl = null, lastDemand = 0, warmHits = 0, citySeason = null;
  let linkMBps = NaN;                           // the last demand read of 1 MB or more, MB/s
  const WARM_LINK_MBPS = 60;
  globalThis.rnWarm = () => ({ files: warmed.size, hits: warmHits });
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
      warmOff = true; warmAbort(); warmed.clear();
      let n = 0;
      const dc = await sdsCacheP.catch(() => null);
      if (dc) await Promise.all((await dc.keys().catch(() => [])).filter(k => k.url.includes('?__c=')).map(k => (n++, dc.delete(k).catch(() => {}))));
      console.log(`io.js: city warm dropped for a save, ${n} pieces freed`);
      bc.postMessage('warm-freed');
    };
  }
  async function warmLoop() {
    const dc = await sdsCacheP;
    if (!dc) return;
    let list;
    try { list = await (await fetch('/game-files.json')).json(); } catch { return; }
    if (!Array.isArray(list)) list = list.game || [];
    const todo = [];
    for (const [p, n] of list) {
      const low = p.toLowerCase();
      if (n > 0 && low.endsWith('.sds') && WARM_DIRS.some(d => low.startsWith(d)))
        todo.push(['/game/' + p.split('/').map(encodeURIComponent).join('/'), n]);
    }
    todo.sort((a, b) => WARM_DIRS.findIndex(d => a[0].toLowerCase().includes(d)) - WARM_DIRS.findIndex(d => b[0].toLowerCase().includes(d)));
    const quiet = () => new Promise(res => {
      const t = () => (demandNet || pfActive || pfQueue.length || performance.now() - lastDemand < warmIdleMs) ? setTimeout(t, 250) : res();
      t();
    });
    let got = 0, bytes = 0, full = false;
    // The city exists twice (district.sds and district_z.sds, the winter one): the season the game reads now goes first.
    const pick = () => {
      const i = citySeason === null ? -1 : todo.findIndex(([u]) => /\/pc\/sds\/city\//i.test(u) && /_z\.sds$/i.test(u) === citySeason);
      return todo.splice(Math.max(i, 0), 1)[0];
    };
    for (let i = todo.length - 1; i >= 0; i--)                     // a revisit: warmed files serve the game from its first read
      if (await dc.match(warmKey(todo[i][0], 'done'))) { warmed.set(todo[i][0], todo[i][1]); todo.splice(i, 1); }
    await new Promise(res => setTimeout(res, Math.max(0, 15000 - performance.now())));   // boot reads first
    // Only a slow link gains anything: from a local disk or a LAN (the dev server, 8810) the copy would only fill the disk.
    while (!(linkMBps < WARM_LINK_MBPS)) await new Promise(res => setTimeout(res, 2000));
    while (todo.length && !warmOff) {
      // Chrome's quota follows the free disk: stop while 2 GB of it would still be left to the machine.
      const est = self.navigator.storage ? await self.navigator.storage.estimate().catch(() => null) : null;
      if (est && est.quota - est.usage < 2 * 1024 ** 3 + 32 * WARM_CHUNK) { full = true; break; }
      const [url, size] = pick();
      let ok = true;
      for (let i = 0; ok && i * WARM_CHUNK < size; i++) {       // 4 MB ranges: an abort loses one piece, not the file
        if (await dc.match(warmKey(url, i))) continue;
        const a = i * WARM_CHUNK, e = Math.min(size, a + WARM_CHUNK) - 1;
        for (let tries = 0; ; tries++) {
          if (tries === 30 || warmOff) { ok = false; break; }
          await quiet();
          const ctl = warmCtl = new AbortController();
          try {
            const r = await fetch(url, { headers: { Range: `bytes=${a}-${e}` }, signal: ctl.signal });
            const body = new Uint8Array(await r.arrayBuffer());
            if (r.status !== 206 || body.length !== e - a + 1) { ok = false; break; }
            await dc.put(warmKey(url, i), new Response(body));
            bytes += body.length;
            body.buffer.transfer?.(0);                 // freed now: this worker collects so rarely that hundreds of MB of pieces pile up
            break;
          } catch (e) { if (e && e.name === 'QuotaExceededError') full = true; } finally { if (warmCtl === ctl) warmCtl = null; }
          if (full) { ok = false; break; }
        }
      }
      if (full) break;                   // the disk is full: what is warmed stays, the rest streams as before
      if (!ok || warmOff) continue;
      await dc.put(warmKey(url, 'done'), new Response(String(size)));
      warmed.set(url, size); got++;
      if (got % 10 === 1) console.log(`io.js: city warm ${warmed.size} files on disk, ${todo.length} to go`);
    }
    console.log(`io.js: city warm ${full ? 'stopped, disk quota full' : 'done'}, ${warmed.size} files on disk (${got} fetched now, ${(bytes / 1048576).toFixed(0)} MB)`);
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
    return { status: range ? 206 : 200, length: out.length, read: (into, from) => into.set(out.subarray(from, from + into.length)) };
  }
  if (!local && typeof self.caches !== 'undefined') warmLoop().catch(() => {});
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
  let wholeBytes = 0;
  globalThis.rnIoMem = () => ({ pfMB: pfBytes / 1048576, pfBodies: [...pf.values()].filter(e => e.body).length, pfQueued: pfQueue.length, wholeMB: wholeBytes / 1048576 });
  const WHOLE_MAX_FILE = 8 << 20, WHOLE_MAX_TOTAL = 32 << 20;
  function cachePut(url, body) {
    if (body.length === 0 || body.length > WHOLE_MAX_FILE) return;
    if (url.includes('/save/') || url.includes('save-files') || url.startsWith('blob:')) return;
    if (wholeCache.has(url)) { wholeBytes -= wholeCache.get(url).length; wholeCache.delete(url); }
    while (wholeBytes + body.length > WHOLE_MAX_TOTAL && wholeCache.size) {
      const k = wholeCache.keys().next().value;
      wholeBytes -= wholeCache.get(k).length;
      wholeCache.delete(k);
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
  async function serve(q) {          // q: an IoReq, whose first word is its state
    if (word(q + oText) === 2) {     // chapter prefetch: no waiter, the slot is free at once
      if (!local) prefetch(text(q + oUrl));
      publish(q, 0);
      return;
    }
    const url = text(q + oUrl), range = text(q + oRange), off = range ? Number(range.slice(6).split('-')[0]) : 0;
    // The public site has no /game-z.json object: answer the empty piece index here instead of a 404 round trip.
    let got = !range && url === '/game-z.json' ? {
      status: 200, length: GAME_Z.length, read: (into, from) => into.set(GAME_Z.subarray(from, from + into.length)),
    } : null;                                            // {status, length, read(into, from)}
    if (!got && pack) try { got = await pack.find(url, range); } catch (e) { console.warn('io.js: boot pack lookup failed: ' + e.message); }
    if (/^\/game\/pc\/sds\/city\//i.test(url)) citySeason = /_z\.sds$/i.test(url);
    if (!got && local) try { got = await own(url, range); } catch {}
    if (!got && wholeCache.has(url)) {
      const body = wholeCache.get(url);
      wholeCache.delete(url); wholeCache.set(url, body);
      got = { status: 200, length: body.length, read: (into, from) => into.set(body.subarray(from, from + into.length)) };
    }
    const pe = !got && !local && pf.get(url);
    if (pe) {                        // prefetched (or being fetched, or about to be: a demand read jumps the queue)
      await pfStart(pe);
      if (pe.body) {
        const all = pe.body, a = range ? off : 0, b = range ? Number(range.slice(6).split('-')[1]) : NaN;
        const part = a >= all.length ? new Uint8Array(0) : all.subarray(a, Number.isFinite(b) ? Math.min(b + 1, all.length) : all.length);
        const st = !range ? 200 : part.length ? 206 : 416;
        got = { status: st, length: part.length, read: (into, from) => into.set(part.subarray(from, from + into.length)) };
        if (st === 206) diskPut(url, range, 206, part);
        pf.delete(url);
        // Once every byte went to the guest, files.c's block cache holds the file: the copy here would only double it.
        if ((pe.served = (pe.served || 0) + part.length) >= all.length) { pfBytes -= all.length; pe.body = null; }
        else pf.set(url, pe);                                          // most recently used last
      }
    }
    if (!got && !local && warmed.has(url)) try { got = await warmRead(url, range, off); } catch {}
    if (!got && canDiskCache(url, range)) {
      const dc = await sdsCacheP;
      if (dc) {
        try {
          const hit = await dc.match(diskKey(url, range));
          if (hit) {
            const body = new Uint8Array(await hit.arrayBuffer());
            const st = Number(hit.headers.get('x-rn-status')) || 206;
            if (body.length > 0) got = { status: st, length: body.length, read: (into, from) => into.set(body.subarray(from, from + into.length)) };
          }
        } catch {}
      }
    }
    if (!got) try {
      let r, body;
      demandNet++; warmAbort();
      try {
        const t0 = performance.now();
        r = await fetch(url, range ? { headers: { Range: range } } : undefined);
        body = new Uint8Array(await r.arrayBuffer());
        if (body.length >= (1 << 20)) linkMBps = body.length / 1048.576 / Math.max(1, performance.now() - t0);
      } finally { demandNet--; pfPump(); }
      if (r.status === 200 && !range) cachePut(url, body);
      if (r.status === 206 || r.status === 200) diskPut(url, range, r.status, body);
      got = { status: r.status, length: body.length, read: (into, from) => into.set(body.subarray(from, from + into.length)) };
    } catch {}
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
      publish(q, 0);                              // IO_FREE
      return;
    }
    const isText = word(q + oText), cap = word(q + oCap);
    const n = !got ? -1 : isText ? (status === 200 ? len : -2) : !ok ? -2
      : range && status === 200 && len - from < cap ? -2 : !range && len > cap ? -2 : Math.min(len - from, cap);
    if (n > 0 && n <= cap) got.read(new Uint8Array(memory.buffer, word(q + oDst), n), from);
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
