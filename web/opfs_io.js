'use strict';
// Boot pack (opt-in, ?pack=1), loaded by web/io.js in its worker. The pack holds every byte range a boot asked for, each
// once, in first-asked order (tools/boot_pack.py). One GET streams it into OPFS and requests are answered from there as
// the bytes arrive: a cold boot pays one round trip instead of one per range, a later boot gets a 304 (If-None-Match) and downloads nothing.
// handle.read() writes straight into the shared wasm memory (AllowSharedBufferSource in Chromium's and WebKit's IDL).
// Layout: "RNPK", u32 LE n, n bytes of JSON {sizes: {path: size}, files: {path: [off, len, pos, ...]} (sorted by off),
// whole: {url: [pos, len]}}, then the data that pos counts from.
// Whatever it cannot answer (range not packed, no OPFS, another tab holds the pack, broken download) is fetched as before.
// go: the download starts when it settles. ended: settles when the download is over, whole or not. name: its files in OPFS.
// A pack that waits (a street pack: /street.free.pack) has its index beside it (/street.free.json), read at once: a request for a file it
// does not hold must not wait for its turn, and one for a file it does hold must not download it a second time. No index: no pack.
async function openBootPack(url, go = null, name = 'rn-boot') {
  const stats = { state: 'off', hits: 0, hitBytes: 0, misses: 0, missed: [] };
  let handle, meta;
  try {
    const dir = await navigator.storage.getDirectory();
    const open = async name => (await dir.getFileHandle(name, { create: true })).createSyncAccessHandle();
    handle = await open(name + '.pack');
    meta = await open(name + '.meta');
  } catch (e) {
    try { handle?.close(); } catch {}
    try { meta?.close(); } catch {}
    console.warn('boot pack off: ' + e.message);
    stats.state = 'off: ' + e.message;
    return { stats, ended: Promise.resolve(), find: async () => null };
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
  let parsed = false;
  const parse = () => {
    if (parsed || have < 8) return;
    const head = new Uint8Array(8);
    handle.read(head, { at: 0 });
    const n = new DataView(head.buffer).getUint32(4, true);
    if (new TextDecoder().decode(head.subarray(0, 4)) !== 'RNPK') throw Error('not a boot pack');
    if (have < 8 + n) return;
    const json = new Uint8Array(n);
    handle.read(json, { at: 8 });
    index = JSON.parse(new TextDecoder().decode(json));
    base = 8 + n;
    parsed = true;
    haveIndex();
  };

  // rn-boot.meta is written only after a whole download, so a cut one is fetched again.
  const early = name === 'rn-boot' ? null : fetch(url.replace(/\.pack$/, '.json')).then(async r => {
    if (!r.ok) throw Error('no index, HTTP ' + r.status);
    const b = await r.arrayBuffer();
    index = JSON.parse(new TextDecoder().decode(b)); base = 8 + b.byteLength;
    haveIndex();
  });
  early?.catch(() => haveIndex());                // no index: every request goes on without this pack
  const load = async () => {
    await early;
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
  const over = Promise.resolve(go).then(load).catch(e => {
    console.warn('boot pack: ' + e.message);
    stats.state = 'failed: ' + e.message;
    if (!parsed) {
      index = null;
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
    ended: over,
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

// Several packs as one: the first that has the bytes answers. A file named by no pack is fetched as before.
function joinPacks(packs) {
  return {
    get stats() { return packs.length === 1 ? packs[0].stats : { ...packs[0].stats, street: packs[1].stats }; },
    drop() { for (const p of packs) p.drop?.(); },
    async find(url, range) {
      for (const p of packs) { const got = await p.find(url, range); if (got) return got; }
      return null;
    },
  };
}

// Persistent browser save-game & profile storage (Chrome + Safari/WebKit).
// Primary: OPFS subdirectory "rn-saves/" driven by a Dedicated Worker using createSyncAccessHandle() (supported in
// both Desktop Chrome and Desktop Safari/WebKit without main-thread createWritable(), zero conflict with rn-boot.pack).
// Fallback: IndexedDB ("rn-mafia2-saves") when OPFS is unavailable (e.g. Safari Private Browsing).
const SAVE_WORKER_SRC = `'use strict';
let rootDir = null, manifest = null, sub = '';
const enc = new TextEncoder(), dec = new TextDecoder();

async function readSyncFile(fh) {
  const h = await fh.createSyncAccessHandle();
  try {
    const n = h.getSize();
    const buf = new Uint8Array(n);
    if (n > 0 && h.read(buf, { at: 0 }) !== n) throw Error('OPFS short read');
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

// The index is read again before every operation (under the lock below): a second tab of the game writes to the same folder, and an
// index kept from the start would erase that tab's saves. Only an index that is not there starts a new one. One that cannot be
// parsed is kept as manifest.bad.json, and the new one numbers its files after every file already there, so none is written over.
async function init() {
  const opfs = await navigator.storage.getDirectory();
  rootDir = await opfs.getDirectoryHandle(sub, { create: true });
  let raw = null;
  try { raw = await readSyncFile(await rootDir.getFileHandle('manifest.json', { create: false })); }
  catch (e) { if (e.name !== 'NotFoundError') throw e; }
  try {
    const parsed = raw && JSON.parse(dec.decode(raw));
    if (parsed && parsed.files && parsed.dirs && parsed.nextId >= 1) { manifest = parsed; return; }
  } catch {}
  if (raw && raw.byteLength) await writeSyncFile('manifest.bad.json', raw);
  let nextId = 1;
  for await (const name of rootDir.keys()) { const m = /^f_([0-9]+)[.]bin$/.exec(name); if (m) nextId = Math.max(nextId, +m[1] + 1); }
  manifest = { version: 1, nextId, dirs: {}, files: {} };
  await flushManifest();
}

async function loadAll() {
  const dirs = Object.values(manifest.dirs);
  const files = [];
  const transfers = [];
  for (const [low, ent] of Object.entries(manifest.files)) {
    // A file that is busy for a moment is not a file that is gone: it is asked for again, and its line in the index stays.
    for (let left = 5; left; left--) try {
      const fh = await rootDir.getFileHandle('f_' + ent.key + '.bin', { create: false });
      const bytes = await readSyncFile(fh);
      files.push({ rel: ent.rel, bytes });
      transfers.push(bytes.buffer);
      break;
    } catch (e) {
      if (e.name === 'NotFoundError') break;
      if (left === 1) throw e;
      await new Promise(r => setTimeout(r, 100));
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

// The room kept for the game's own saves (RESERVE below): a file of real bytes, shared by all releases like the saves are.
async function reserve(bytes) {
  const opfs = await navigator.storage.getDirectory();
  if (!bytes) return opfs.removeEntry('rn-reserve').catch(() => {});
  const fh = await opfs.getFileHandle('rn-reserve', { create: true });
  if ((await fh.getFile()).size >= bytes) return;
  try { await putBytes(fh, new Uint8Array(bytes)); }
  catch (e) { await opfs.removeEntry('rn-reserve').catch(() => {}); throw e; }
}

let chain = Promise.resolve();
self.onmessage = e => {
  const msg = e.data;
  chain = chain.then(async () => {
    try {
      if (msg.op === 'init') sub = msg.subDir || 'rn-saves';
      const run = async () => {
      await init();
      if (msg.op === 'init') {
        postMessage({ id: msg.id, ok: true });
      } else if (msg.op === 'load') {
        const { payload, transfers } = await loadAll();
        postMessage({ id: msg.id, ok: true, result: payload }, transfers);
      } else if (msg.op === 'apply') {
        await applyOp(msg.method, msg.rel, msg.dir, msg.body);
        postMessage({ id: msg.id, ok: true });
      } else if (msg.op === 'reserve') {
        await reserve(msg.bytes);
        postMessage({ id: msg.id, ok: true });
      }
      };
      await (navigator.locks ? navigator.locks.request('rn-opfs:' + sub, run) : run());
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
          chain = chain.catch(() => {}).then(() => txRun('readwrite', st => {   // one failed write must not fail every later one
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
  // boot.js installs its error listener in the constructor, before our listener can cancel the event.
  const worker = new Worker(blobUrl, { helper: true });
  URL.revokeObjectURL(blobUrl);
  let nextId = 1, lost = null;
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
    lost = Error(e.message || 'OPFS worker error');
    worker.terminate();
    for (const p of pending.values()) p.reject(lost);
    pending.clear();
  });
  const call = (msg, transfers) => lost ? Promise.reject(lost) : new Promise((resolve, reject) => {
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
    get lost() { return lost; },
    loadAll() { return call({ op: 'load' }); },
    reserve(bytes) { return call({ op: 'reserve', bytes }); },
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
  ['the crash-recovery log', async () => {
    globalThis.rnEpoch?.stop?.('disk quota full');
    await new Promise(r => setTimeout(r, 80));
    const dir = await (await navigator.storage.getDirectory()).getDirectoryHandle(rnOwnName('snap'));
    for (const f of ['epoch.pages', 'epoch.meta']) await dir.removeEntry(f).catch(() => {});
  }],
  ['Quick Resume', async () => {
    const dir = await (await navigator.storage.getDirectory()).getDirectoryHandle(rnOwnName('snap'));
    for (const x of ['.rnsnap', '.key', '.meta.json', '.jpg']) await dir.removeEntry('resume' + x).catch(() => {});
  }],
  ['Auto-Rewind snapshots', async () => {
    const dir = await (await navigator.storage.getDirectory()).getDirectoryHandle(rnOwnName('snap'));
    for (const s of ['rewind0', 'rewind1', 'rewind2']) for (const x of ['.rnsnap', '.key', '.meta.json', '.jpg']) await dir.removeEntry(s + x).catch(() => {});
  }],
];
// The last step gives back room that was set aside while there was some, so a story save (about 13 KB) never depends on what another
// release's log holds: that log is not ours to delete. A release off the root that cannot set it aside does not take the player, unless he
// already has something of his in it (a slot, a moment to go back to): then it has files of its own to give way, and he would lose them.
const RESERVE = 4 << 20;
const holdsPlayer = async () => {
  try { for await (const k of (await (await navigator.storage.getDirectory()).getDirectoryHandle(rnOwnName('snap'))).keys()) if (/\.rnsnap$|^epoch\.meta$/.test(k)) return true; } catch {}
  return false;
};
const dropReserve = async () => {
  const dir = await navigator.storage.getDirectory();
  await dir.removeEntry('rn-reserve');
};
ROOM.push(['the room kept for saves', dropReserve]);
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
    catch (e) {
      if (isQuotaError(e) && globalThis.rnToRoot?.()) return new Promise(() => {});
      say(`saves: OPFS unavailable (${e.message}), trying IndexedDB`);
    }
  }
  if (store?.reserve) try { await store.reserve(RESERVE); }
  catch (e) {
    say(`saves: no room to set aside (${e.message})`);
    if (isQuotaError(e) && !await holdsPlayer() && globalThis.rnToRoot?.()) return new Promise(() => {});          // the page is leaving
  }
  if (!store) {
    try { store = await openIdbSaveBackend(opts.dbName || 'rn-mafia2-saves'); }
    catch (e) { say(`saves: browser storage off (${e.message}), using server /save`); return null; }
  }
  // After boot stay on the same store. Reopen its manifest and retry once only on worker death.
  // PUT/DELETE carry the desired state; the outer queue still owns the bytes and orders later writes.
  let reopening;
  const withStore = async op => {
    const current = store;
    try { return await op(current); }
    catch (e) {
      if (!current.lost) throw e;
      if (store === current) {
        say('saves: restarting the OPFS worker');
        reopening ||= openOpfsSaveBackend(opts.subDir || 'rn-saves')
          .then(next => { store = next; }).finally(() => { reopening = null; });
        await reopening;
      }
      return op(store);
    }
  };
  const blobUrls = [];
  // boot reads the file list and then prepareEnv needs the same bytes: one worker round trip and one OPFS read.
  // apply() invalidates the cached snapshot so a write (videoconfig.cfg on a new profile) is in the next read.
  let loadP = null;
  let tail = Promise.resolve();              // one write at a time, its retries included: a later one must land last
  const loadAll = () => {
    if (loadP) return loadP;
    const p = loadP = tail.then(() => withStore(s => s.loadAll()));
    p.catch(() => { if (loadP === p) loadP = null; });       // a failed read is asked again, not remembered
    return p;
  };
  return {
    backend: store.backend,
    apply(method, rel, isDir, body) {
      const bytes = body && new Uint8Array(body);          // the game may reuse its buffer before this write's turn
      const done = tail.then(async () => {
        for (let step = 0; ; step++) {
          try {
            const r = await withStore(s => s.apply(method, rel, isDir, bytes));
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
