'use strict';
// Boot pack (opt-in, ?pack=1), loaded by web/io.js in its worker. The pack holds every byte range a boot asked for, each
// once, in first-asked order (tools/boot_pack.py). One GET streams it into OPFS and requests are answered from there as
// the bytes arrive: a cold boot pays one round trip instead of one per range, a later boot gets a 304 (If-None-Match) and downloads nothing.
// handle.read() writes straight into the shared wasm memory (AllowSharedBufferSource in Chromium's and WebKit's IDL).
// Layout: "RNPK", u32 LE n, n bytes of JSON {sizes: {path: size}, files: {path: [off, len, pos, ...]} (sorted by off),
// whole: {url: [pos, len]}}, then the data that pos counts from.
// Whatever it cannot answer (range not packed, no OPFS, another tab holds the pack, broken download) is fetched as before.
async function openBootPack(url) {
  const stats = { state: 'off', hits: 0, hitBytes: 0, misses: 0, missed: [] };
  let handle, meta;
  try {
    const dir = await navigator.storage.getDirectory();
    const open = async name => (await dir.getFileHandle(name, { create: true })).createSyncAccessHandle();
    handle = await open('rn-boot.pack');
    meta = await open('rn-boot.meta');
  } catch (e) {
    try { handle?.close(); } catch {}
    try { meta?.close(); } catch {}
    console.warn('boot pack off: ' + e.message);
    stats.state = 'off: ' + e.message;
    return { stats, find: async () => null };
  }
  let sabReadOk = true, scratch = null;
  function readAt(dst, at) {
    const isSab = typeof SharedArrayBuffer !== 'undefined' && dst.buffer instanceof SharedArrayBuffer;
    if (!isSab || sabReadOk) {
      try { return handle.read(dst, { at }); }
      catch (e) {
        if (!isSab) throw e;
        sabReadOk = false;
      }
    }
    if (!scratch || scratch.length < dst.length) scratch = new Uint8Array(dst.length);
    const sub = scratch.subarray(0, dst.length);
    const n = handle.read(sub, { at });
    dst.set(sub.subarray(0, n));
    return n;
  }

  let have = 0, base = 0, index = null, ended = false, haveIndex;
  const indexed = new Promise(resolve => haveIndex = resolve);
  const waiting = new Set();
  const advance = () => {
    for (const w of waiting) if (ended || have >= w.need) { waiting.delete(w); w.resolve(); }
  };
  const arrived = need => new Promise(resolve => { waiting.add({ need, resolve }); advance(); });
  const parse = () => {
    if (index || have < 8) return;
    const head = new Uint8Array(8);
    handle.read(head, { at: 0 });
    const n = new DataView(head.buffer).getUint32(4, true);
    if (new TextDecoder().decode(head.subarray(0, 4)) !== 'RNPK') throw Error('not a boot pack');
    if (have < 8 + n) return;
    const json = new Uint8Array(n);
    handle.read(json, { at: 8 });
    index = JSON.parse(new TextDecoder().decode(json));
    base = 8 + n;
    haveIndex();
  };

  // rn-boot.meta is written only after a whole download, so a cut one is fetched again.
  const load = async () => {
    let saved = null;
    try {
      const b = new Uint8Array(meta.getSize());
      meta.read(b, { at: 0 });
      saved = JSON.parse(new TextDecoder().decode(b));
    } catch {}
    const cached = saved && saved.url === url && saved.size === handle.getSize() && (saved.etag || saved.modified);
    let r;
    try {
      r = await fetch(url, { cache: 'no-store', headers: !cached ? {} : saved.etag ? { 'If-None-Match': saved.etag } : { 'If-Modified-Since': saved.modified } });
    } catch (e) {
      if (!cached) throw e;                 // offline: the pack on disk serves
    }
    if (cached && (!r || r.status === 304)) {
      have = saved.size;
      stats.state = 'warm';
      parse();
      return;
    }
    if (r.status !== 200) throw Error('HTTP ' + r.status);
    stats.state = 'cold';
    meta.truncate(0);
    meta.flush();
    handle.truncate(0);
    for (const reader = r.body.getReader();;) {
      const { done, value } = await reader.read();
      if (done) break;
      if (handle.write(value, { at: have }) !== value.length) throw Error('OPFS short write (quota?)');
      have += value.length;
      parse();
      advance();
    }
    // Whole only if every byte the index names is there (Content-Length is the encoded size behind a compressing server).
    const data = [...Object.values(index?.files ?? {})].reduce((s, f) => s + f.reduce((a, v, i) => i % 3 === 1 ? a + v : a, 0), 0)
      + Object.values(index?.whole ?? {}).reduce((s, w) => s + w[1], 0);
    if (!index || have !== base + data) throw Error('download cut at ' + have);
    handle.flush();
    meta.write(new TextEncoder().encode(JSON.stringify({ url, etag: r.headers.get('ETag'), modified: r.headers.get('Last-Modified'), size: have })), { at: 0 });
    meta.flush();
  };
  load().catch(e => {
    console.warn('boot pack: ' + e.message);
    stats.state = 'failed: ' + e.message;
    if (!index) {
      try { handle?.close(); } catch {}
      try { meta?.close(); } catch {}
      handle = meta = null;
    }
  }).finally(() => { ended = true; haveIndex(); advance(); });

  // The packed pieces [pos, n] that make bytes off..end of a /game/ file, or null.
  const pieces = (path, off, end) => {
    const segs = index.files[path], out = [];
    if (!segs) return null;
    let at = off;
    for (let i = 0; i < segs.length && at < end; i += 3) {
      const o = segs[i], l = segs[i + 1];
      if (o + l <= at) continue;
      if (o > at) return null;
      const n = Math.min(o + l, end) - at;
      out.push([segs[i + 2] + at - o, n]);
      at += n;
    }
    return at < end ? null : out;
  };

  return {
    stats,
    // Gives the pack's room on disk back (a save hit the quota): everything is fetched from now on, and the next boot downloads it again.
    drop() {
      index = null; ended = true; advance();
      for (const h of [meta, handle]) { try { h?.truncate(0); } catch {} try { h?.close(); } catch {} }
      handle = meta = null;
      stats.state = 'dropped';
    },
    // The answer to one request (range null = the whole thing): {status, length, read(into, from)}, or null to fetch it.
    async find(reqUrl, range) {
      await indexed;
      if (!index) return null;
      let parts = null;
      const whole = index.whole[reqUrl];
      if (whole && !range) parts = [whole];
      else if (reqUrl.startsWith('/game/')) {
        const path = decodeURIComponent(reqUrl.slice(6)).toLowerCase(), size = index.sizes[path];
        const [off, last] = range ? range.slice(6).split('-').map(Number) : [0, Infinity];
        if (size !== undefined && off < size) parts = pieces(path, off, Math.min(last + 1, size));
      }
      const need = parts ? base + Math.max(...parts.map(([pos, n]) => pos + n)) : 0;
      if (parts) await arrived(need);
      if (!parts || have < need) {
        stats.misses++;
        if (stats.missed.length < 20) stats.missed.push(reqUrl + ' ' + range);
        return null;
      }
      const length = parts.reduce((sum, p) => sum + p[1], 0);
      stats.hits++;
      stats.hitBytes += length;
      return {
        status: range ? 206 : 200,
        length,
        read(into, from) {
          let done = 0;
          for (const [pos, n] of parts) {
            if (from >= n) { from -= n; continue; }
            const k = Math.min(n - from, into.length - done);
            if (readAt(into.subarray(done, done + k), base + pos + from) !== k) throw Error('boot pack read');
            done += k;
            from = 0;
            if (done === into.length) break;
          }
        },
      };
    },
  };
}

// Persistent browser save-game & profile storage (Chrome + Safari/WebKit).
// Primary: OPFS subdirectory "rn-saves/" driven by a Dedicated Worker using createSyncAccessHandle() (supported in
// both Desktop Chrome and Desktop Safari/WebKit without main-thread createWritable(), zero conflict with rn-boot.pack).
// Fallback: IndexedDB ("rn-mafia2-saves") when OPFS is unavailable (e.g. Safari Private Browsing).
const SAVE_WORKER_SRC = `'use strict';
let rootDir = null, manifest = null;
const enc = new TextEncoder(), dec = new TextDecoder();

async function readSyncFile(fh) {
  const h = await fh.createSyncAccessHandle();
  try {
    const n = h.getSize();
    const buf = new Uint8Array(n);
    if (n > 0) h.read(buf, { at: 0 });
    return buf;
  } finally {
    h.close();
  }
}

// The file is whole, the old one or the new one, whenever the tab dies or the disk fills up: the bytes go to a file of their own,
// which then takes the name. (An engine without move() overwrites in place.)
async function writeSyncFile(name, bytes) {
  const fh = await rootDir.getFileHandle(name, { create: true });
  if (!fh.move) return putBytes(fh, bytes);
  const t = await rootDir.getFileHandle(name + '.tmp', { create: true });
  try {
    await putBytes(t, bytes);
    await t.move(rootDir, name);
  } catch (e) {
    await rootDir.removeEntry(name + '.tmp').catch(() => {});
    throw e;
  }
}

async function putBytes(fh, bytes) {
  const h = await fh.createSyncAccessHandle();
  try {
    h.truncate(0);
    if (bytes && bytes.byteLength > 0) {
      const n = h.write(bytes, { at: 0 });
      if (n !== bytes.byteLength) throw Error('OPFS short write');
    }
    h.flush();
  } finally {
    h.close();
  }
}

async function flushManifest() {
  await writeSyncFile('manifest.json', enc.encode(JSON.stringify(manifest)));
}

function ensureParents(rel) {
  const parts = rel.split('/');
  for (let i = 1; i < parts.length; i++) {
    const p = parts.slice(0, i).join('/');
    const k = p.toLowerCase();
    if (!manifest.dirs[k]) manifest.dirs[k] = p;
  }
}

async function init(subDir) {
  const opfs = await navigator.storage.getDirectory();
  rootDir = await opfs.getDirectoryHandle(subDir || 'rn-saves', { create: true });
  try {
    const mh = await rootDir.getFileHandle('manifest.json', { create: false });
    const raw = dec.decode(await readSyncFile(mh));
    const parsed = JSON.parse(raw);
    if (parsed && typeof parsed === 'object' && parsed.files && parsed.dirs) manifest = parsed;
  } catch {}
  if (!manifest) {
    manifest = { version: 1, nextId: 1, dirs: {}, files: {} };
    await flushManifest();
  }
}

async function loadAll() {
  const dirs = Object.values(manifest.dirs);
  const files = [];
  const transfers = [];
  for (const [low, ent] of Object.entries(manifest.files)) {
    try {
      const fh = await rootDir.getFileHandle('f_' + ent.key + '.bin', { create: false });
      const bytes = await readSyncFile(fh);
      files.push({ rel: ent.rel, bytes });
      transfers.push(bytes.buffer);
    } catch {
      delete manifest.files[low];
    }
  }
  return { payload: { dirs, files }, transfers };
}

async function applyOp(method, rel, isDir, body) {
  const clean = String(rel || '').replace(/^\\/+|\\/+$/g, '');
  if (!clean) return;
  const low = clean.toLowerCase();
  if (method === 'DELETE') {
    if (isDir) {
      delete manifest.dirs[low];
      await flushManifest();
      return;
    }
    const ent = manifest.files[low];
    if (ent) {
      delete manifest.files[low];
      try { await rootDir.removeEntry('f_' + ent.key + '.bin'); } catch {}
      await flushManifest();
    }
    return;
  }
  ensureParents(clean);
  if (isDir) {
    manifest.dirs[low] = clean;
    await flushManifest();
    return;
  }
  const bytes = body ? new Uint8Array(body) : new Uint8Array(0);
  let ent = manifest.files[low];
  if (!ent) {
    ent = { rel: clean, size: bytes.byteLength, key: manifest.nextId++ };
    manifest.files[low] = ent;
  } else {
    ent.rel = clean;
    ent.size = bytes.byteLength;
  }
  await writeSyncFile('f_' + ent.key + '.bin', bytes);
  await flushManifest();
}

let chain = Promise.resolve();
self.onmessage = e => {
  const msg = e.data;
  chain = chain.then(async () => {
    try {
      if (msg.op === 'init') {
        await init(msg.subDir);
        postMessage({ id: msg.id, ok: true });
      } else if (msg.op === 'load') {
        const { payload, transfers } = await loadAll();
        postMessage({ id: msg.id, ok: true, result: payload }, transfers);
      } else if (msg.op === 'apply') {
        await applyOp(msg.method, msg.rel, msg.dir, msg.body);
        postMessage({ id: msg.id, ok: true });
      }
    } catch (err) {
      postMessage({ id: msg.id, ok: false, name: err?.name, error: err?.message || String(err) });
    }
  });
};
`;

function openIdbSaveBackend(dbName = 'rn-mafia2-saves') {
  return new Promise((resolve, reject) => {
    if (typeof indexedDB === 'undefined') return reject(Error('no IndexedDB'));
    const req = indexedDB.open(dbName, 1);
    req.onupgradeneeded = () => {
      const db = req.result;
      if (!db.objectStoreNames.contains('entries')) db.createObjectStore('entries', { keyPath: 'low' });
    };
    req.onerror = () => reject(req.error || Error('IndexedDB open failed'));
    req.onsuccess = () => {
      const db = req.result;
      let chain = Promise.resolve();
      const txRun = (mode, fn) => new Promise((res, rej) => {
        const tx = db.transaction('entries', mode);
        const st = tx.objectStore('entries');
        let out;
        try { out = fn(st); } catch (e) { rej(e); return; }
        tx.oncomplete = () => res(out?.result ?? out);
        tx.onerror = () => rej(tx.error || Error('IDB tx error'));
        tx.onabort = () => rej(tx.error || Error('IDB tx abort'));
      });
      resolve({
        backend: 'idb',
        async loadAll() {
          const rows = await txRun('readonly', st => st.getAll());
          const dirs = [], files = [];
          for (const r of (rows || [])) {
            if (r.dir) dirs.push(r.rel);
            else files.push({ rel: r.rel, bytes: r.bytes instanceof Uint8Array ? r.bytes : new Uint8Array(r.bytes || 0) });
          }
          return { dirs, files };
        },
        apply(method, rel, isDir, body) {
          const clean = String(rel || '').replace(/^\/+|\/+$/g, '');
          if (!clean) return Promise.resolve();
          const low = clean.toLowerCase();
          const copy = body ? new Uint8Array(body) : new Uint8Array(0);
          chain = chain.then(() => txRun('readwrite', st => {
            if (method === 'DELETE') {
              st.delete(low);
              return;
            }
            const parts = clean.split('/');
            for (let i = 1; i < parts.length; i++) {
              const p = parts.slice(0, i).join('/');
              st.put({ low: p.toLowerCase(), rel: p, dir: true, bytes: null });
            }
            st.put({ low, rel: clean, dir: Boolean(isDir), bytes: isDir ? null : copy });
          }));
          return chain;
        },
        flush() { return chain; },
        close() { try { db.close(); } catch {} },
      });
    };
  });
}

async function openOpfsSaveBackend(subDir = 'rn-saves') {
  if (typeof Worker === 'undefined' || typeof Blob === 'undefined' || typeof URL === 'undefined')
    throw Error('no Worker/Blob');
  const blobUrl = URL.createObjectURL(new Blob([SAVE_WORKER_SRC], { type: 'text/javascript' }));
  // Use the native Worker constructor if boot.js wrapped window.Worker, or suppress handled error propagation.
  const worker = new Worker(blobUrl);
  URL.revokeObjectURL(blobUrl);
  let nextId = 1;
  const pending = new Map();
  worker.onmessage = e => {
    const { id, ok, result, name, error } = e.data || {};
    const p = pending.get(id);
    if (!p) return;
    pending.delete(id);
    if (ok) p.resolve(result);
    else p.reject(Object.assign(Error(error || 'OPFS save worker error'), { name: name || 'Error' }));
  };
  worker.addEventListener('error', e => {
    e.preventDefault();
    for (const p of pending.values()) p.reject(Error(e.message || 'OPFS worker error'));
    pending.clear();
  });
  const call = (msg, transfers) => new Promise((resolve, reject) => {
    const id = nextId++;
    pending.set(id, { resolve, reject });
    worker.postMessage({ ...msg, id }, transfers || []);
  });
  try {
    await call({ op: 'init', subDir });
  } catch (e) {
    try { worker.terminate(); } catch {}
    throw e;
  }
  let chain = Promise.resolve();
  return {
    backend: 'opfs',
    loadAll() { return call({ op: 'load' }); },
    apply(method, rel, isDir, body) {
      const copy = body ? new Uint8Array(body) : null;
      const run = () => call(
        { op: 'apply', method, rel, dir: Boolean(isDir), body: copy ? copy.buffer : null },
        copy ? [copy.buffer] : []
      );
      chain = chain.then(run, run);
      return chain;
    },
    flush() { return chain; },
    close() { try { worker.terminate(); } catch {} },
  };
}

const isQuotaError = e => e?.name === 'QuotaExceededError' || /quota|no space/i.test(e?.message || '');
// What gives way to a save that finds the disk quota full, cheapest to lose first: the warmed city (and any archive kept for later), the
// boot pack, then the automatic snapshots. rn-saves/ and the slots the player saved never do. Both caches are in web/io.js's hands.
const askIo = (ask, done) => new Promise(resolve => {
  if (typeof BroadcastChannel === 'undefined') return resolve();
  const bc = new BroadcastChannel('rn-io'), end = () => { clearTimeout(t); bc.close(); resolve(); }, t = setTimeout(end, 5000);
  bc.onmessage = ev => { if (ev.data === done) end(); };
  bc.postMessage(ask);
});
const ROOM = [
  ['the warmed city copy', () => askIo('free-warm', 'warm-freed')],
  ['the boot pack', () => askIo('free-pack', 'pack-freed')],
  ['Quick Resume and the rewinds', async () => {
    const dir = await (await navigator.storage.getDirectory()).getDirectoryHandle('snap');
    for (const s of ['rewind0', 'rewind1', 'rewind2', 'resume']) for (const x of ['.rnsnap', '.key', '.meta.json', '.jpg']) await dir.removeEntry(s + x).catch(() => {});
  }],
];
// Step `step` of the first `steps` of ROOM; false when there is no such step. The caller tries its write again after each one.
async function freeRoom(step, steps, say) {
  if (step >= steps) return false;
  await ROOM[step][1]().catch(() => {});
  say(`saves: disk quota full, ${ROOM[step][0]} dropped`);
  return true;
}
// Asks the browser once per page never to evict this origin. Chromium and WebKit decide by themselves, so any save may ask;
// Firefox shows the player a question, so there only a save the player asks for does (byPlayer), never the page's start.
let persistAsked = false;
async function persistStorage(byPlayer, say) {
  if (persistAsked || !globalThis.navigator?.storage?.persist || (!byPlayer && /Firefox\//.test(navigator.userAgent))) return;
  persistAsked = true;
  const kept = await navigator.storage.persisted().then(p => p || navigator.storage.persist()).catch(() => false);
  say(`saves: the browser ${kept ? 'will not evict them' : 'may evict them under disk pressure'}`);
}

async function openSaveStore(log, opts = {}) {
  const say = log || (() => {});
  let store = null;
  if (!opts.forceIdb) {
    try { store = await openOpfsSaveBackend(opts.subDir || 'rn-saves'); }
    catch (e) { say(`saves: OPFS unavailable (${e.message}), trying IndexedDB`); }
  }
  if (!store) {
    try { store = await openIdbSaveBackend(opts.dbName || 'rn-mafia2-saves'); }
    catch (e) { say(`saves: browser storage off (${e.message}), using server /save`); return null; }
  }
  const blobUrls = [];
  // boot reads the file list and then prepareEnv needs the same bytes: one worker round trip and one OPFS read.
  // apply() invalidates the cached snapshot so a write (videoconfig.cfg on a new profile) is in the next read.
  let loadP = null;
  let tail = Promise.resolve();              // one write at a time, its retries included: a later one must land last
  const loadAll = () => (loadP ||= tail.then(() => store.loadAll()));
  return {
    backend: store.backend,
    apply(method, rel, isDir, body) {
      const bytes = body && new Uint8Array(body);          // the game may reuse its buffer before this write's turn
      const done = tail.then(async () => {
        for (let step = 0; ; step++) {
          try {
            const r = await store.apply(method, rel, isDir, bytes);
            loadP = null;
            persistStorage(false, say);
            return r;
          } catch (e) { if (!isQuotaError(e) || !await freeRoom(step, ROOM.length, say)) throw e; }
        }
      });
      tail = done.catch(() => {});
      return done;
    },
    loadAll,
    flush() { return tail.then(() => store.flush()); },
    async prepareEnv() {
      const { dirs, files } = await loadAll();
      const entries = [];
      for (const d of dirs) entries.push([d, -1]);
      for (const f of files) {
        const u = URL.createObjectURL(new Blob([f.bytes]));
        blobUrls.push(u);
        entries.push([f.rel, f.bytes.byteLength, u]);
      }
      const manifestUrl = URL.createObjectURL(new Blob([JSON.stringify(entries)], { type: 'application/json' }));
      blobUrls.push(manifestUrl);
      say(`saves: ${store.backend} ready (${files.length} files, ${dirs.length} dirs)`);
      return { RN_SAVES: manifestUrl, files: files.length, dirs: dirs.length };
    },
    close() {
      for (const u of blobUrls) { try { URL.revokeObjectURL(u); } catch {} }
      blobUrls.length = 0;
      store.close();
    },
  };
}

globalThis.openBootPack = openBootPack;
globalThis.openSaveStore = openSaveStore;
globalThis.rnOpenIdbSaveBackend = openIdbSaveBackend;
