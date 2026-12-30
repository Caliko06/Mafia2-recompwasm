'use strict';
// Quick Resume, Save Anywhere (F5/F9), Visual Save Slots (F6) and opt-in Auto-Rewind (F8).
// host/snap.c writes and reads snapshots through Module.rnSnap* hooks, proxied to the main thread; web/snap_worker.js moves the bytes.
// Player: Quick Resume auto-saves at safe points (pause/Alt-Tab/hidden/periodic) to OPFS snap/resume.rnsnap.
// Save Anywhere adds manual F5 Quick Save (quick.rnsnap), F9 Quick Load, 3 manual slots (slot1..3), and opt-in
// rolling Auto-Rewind (rewind0..2, F8), each with a live WebGPU frame thumbnail (<slot>.jpg) and metadata (<slot>.meta.json).
// Agent tooling (not player-facing): ?snap=save:<name>[&snapat=N][&snapup=1] saves at the Nth Present (snapup PUTs it to
// the server's /snap/, tools/serve_demo.py --snap-dir); ?snap=load:<name> restores OPFS or the server's baked copy.
async function snapKey(qs) {
  const out = await (globalThis.rnEngineDirP || rnProgram('/out/'));
  const tags = await Promise.all(['mafia2.js', 'mafia2.wasm', 'mafia2.deferred.wasm'].map(f =>
    fetch(out + f, {method: 'HEAD', cache: 'no-store'}).then(r => r.ok ? r.headers.get('ETag') || r.headers.get('Last-Modified') || '?' : '-', () => '-')));
  const env = (qs.get('env') || '').split(',').filter(kv => kv && !/^RN_SNAP_/.test(kv)).sort().join(',');
  const query = [...qs.entries()].filter(([k]) => !/^(snap|snapat|snapup|snapfmt|env|chapter|dev|hud|log)$/.test(k)).map(([k, v]) => `${k}=${v}`).sort().join('&');
  return JSON.stringify({build: tags, env, query});      // not the language: it is in the snapshot, texts and voices with it
}
async function snapText(dir, f) {
  try { return await (await (await dir.getFileHandle(f)).getFile()).text(); } catch (e) { return null; }
}
async function snapJson(dir, f) {
  const t = await snapText(dir, f);
  if (!t) return null;
  try { return JSON.parse(t); } catch { return null; }
}
// One snapshot on its way between wasm memory and OPFS: web/snap_worker.js moves the bytes, nothing here holds the file.
// push() queues a piece of wasm memory and drain() waits until at most `left` bytes of them are still to be moved. Both run inside
// a hook of host/snap.c, whose guest thread is stopped until the hook returns, and this thread may not block on an atomic:
// the wait is a spin. Between two hooks the page runs, so it is held for one piece (64 MB at most) and not for the file.
const SNAP_RING = 1024, SNAP_BACKLOG = 32 << 20, SNAP_STALL_MS = 10000;
function snapPipe() {
  const ring = new Int32Array(new SharedArrayBuffer(4 * (4 + 3 * SNAP_RING))), replies = [], worker = new Worker('snap_worker.js', { helper: true });
  let head = 0, pushed = 0, dead = null;
  const die = e => { dead ||= e; worker.terminate(); for (const r of replies.splice(0)) r.reject(dead); };
  worker.onmessage = ({data}) => {
    const r = replies.shift();
    if (data.error) r?.reject(Object.assign(Error(data.message), {name: data.error})); else r?.resolve(data.value);
  };
  worker.addEventListener('error', e => { die(Error('snap_worker.js: ' + (e.message || 'did not load'))); });
  return {
    call: (op, args = {}, transfer = []) => dead ? Promise.reject(dead) : new Promise((resolve, reject) => {
      replies.push({resolve, reject});
      worker.postMessage({op, ...args}, transfer);
    }),
    run(memory) { const p = this.call('run', {memory, ring: ring.buffer}); p.catch(() => {}); return p; },
    precopy(args) {
      ring.fill(0); head = pushed = 0;
      const p = this.call('precopy', { ...args, ring: ring.buffer });
      let seen = -1, since = performance.now();
      const iv = setInterval(() => {
        if (dead) return clearInterval(iv);
        const done = Atomics.load(ring, 2) >>> 0, now = performance.now();
        if (done !== seen) { seen = done; since = now; }
        else if (now - since > SNAP_STALL_MS) { clearInterval(iv); die(Error(`the disk took no data for ${SNAP_STALL_MS / 1000} s`)); }
      }, 250);
      p.finally(() => clearInterval(iv)).catch(() => {});
      return p;
    },
    resetRing() { ring.fill(0); head = pushed = 0; },
    push(ptr, n, at) {                             // n == 0: the last entry, run() settles once it is reached
      const e = 4 + 3 * (head % SNAP_RING);
      ring[e] = ptr; ring[e + 1] = n; ring[e + 2] = at;
      pushed += n;
      Atomics.store(ring, 0, ++head); Atomics.notify(ring, 0);
    },
    drain(left) {
      for (let seen = -1, since = 0; !dead && !Atomics.load(ring, 3);) {
        const done = Atomics.load(ring, 2) >>> 0, now = performance.now();
        if (pushed - done <= left && head - Atomics.load(ring, 1) < SNAP_RING) return true;
        if (done !== seen) { seen = done; since = now; }
        else if (now - since > SNAP_STALL_MS) die(Error(`the disk took no data for ${SNAP_STALL_MS / 1000} s`));
      }
      return false;
    },
    close: () => die(Error('closed')),
  };
}
// The server's baked copy into one buffer of its Content-Length, chunk by chunk as it streams in.
async function snapFetch(name, log) {
  const t0 = performance.now();
  const r = await fetch(`/snap/${name}.rnsnap`, {cache: 'no-store'});
  const n = +r.headers.get('Content-Length');
  if (!r.ok || !n) throw Error(`server has no /snap/${name}.rnsnap (${r.status})`);
  const bytes = new Uint8Array(n);
  let off = 0;
  for (const rd = r.body.getReader(); ;) {
    const {done, value} = await rd.read();
    if (done) break;
    bytes.set(value, off); off += value.length;
  }
  if (off !== n) throw Error(`/snap/${name}.rnsnap: ${off} of ${n} bytes`);
  log(`snap: fetched /snap/${name}.rnsnap, ${(n / 1048576).toFixed(1)} MiB in ${(performance.now() - t0).toFixed(0)} ms`);
  return bytes;
}
async function snapUpload(dir, name, log) {
  const t0 = performance.now();
  for (const ext of ['rnsnap', 'key']) {
    const body = await (await dir.getFileHandle(`${name}.${ext}`)).getFile();   // a Blob: the upload streams from OPFS
    const r = await fetch(`/snap/${name}.${ext}`, {method: 'PUT', body});
    if (!r.ok) throw Error(`PUT /snap/${name}.${ext}: ${r.status}`);
  }
  log(`snap: uploaded /snap/${name}.rnsnap in ${(performance.now() - t0).toFixed(0)} ms`);
}
const snapPresents = () => {
  const M = window.rnModule;
  return M && M._rn_telem_addr ? new Uint32Array(M.HEAPU8.buffer, (M._rn_telem_addr() >>> 0) + 80, 1)[0] : 0;
};
// Capture current WebGPU backbuffer as a compact 320x180 JPEG Blob for save-slot thumbnails.
async function snapCaptureThumbBlob() {
  try {
    const cap = await window.rnGpu?.capture?.();
    if (!cap || !cap.w || !cap.h || !cap.rgba) return null;
    const src = document.createElement('canvas');
    src.width = cap.w; src.height = cap.h;
    src.getContext('2d').putImageData(new ImageData(cap.rgba, cap.w, cap.h), 0, 0);
    const tw = 320, th = Math.max(1, Math.round(tw * cap.h / cap.w));
    const dst = document.createElement('canvas');
    dst.width = tw; dst.height = th;
    const ctx = dst.getContext('2d');
    ctx.drawImage(src, 0, 0, tw, th);
    return await new Promise(resolve => dst.toBlob(b => resolve(b || null), 'image/jpeg', 0.82));
  } catch { return null; }
}
// Resume presentation: the canvas fades in over 250 ms on the restored game's first frames, then a short toast.
function snapResumeUI(label = 'Resumed') {
  const canvas = document.querySelector('#screen'), still = matchMedia('(prefers-reduced-motion: reduce)').matches;
  if (canvas) { canvas.style.opacity = '0'; canvas.style.transition = still ? '' : 'opacity 250ms ease-out'; }
  const t = setInterval(() => {
    if (snapPresents() < 3) return;
    clearInterval(t);
    if (canvas) canvas.style.opacity = '1';
    const toast = document.createElement('div');
    toast.textContent = label;
    toast.setAttribute('role', 'status');
    Object.assign(toast.style, {
      position: 'fixed', left: '50%', bottom: '14%', transform: 'translateX(-50%)', zIndex: 20, pointerEvents: 'none',
      padding: '10px 56px', color: '#f1ece0', font: '600 15px/1.2 "Helvetica Neue", Arial, sans-serif',
      letterSpacing: '0.22em', textTransform: 'uppercase', textShadow: '0 1px 2px #000',
      background: 'linear-gradient(90deg, transparent, rgba(0,0,0,.7) 22%, rgba(0,0,0,.7) 78%, transparent)',
      opacity: '0', transition: still ? '' : 'opacity 220ms ease-out',
    });
    document.body.append(toast);
    requestAnimationFrame(() => { toast.style.opacity = '1'; });
    setTimeout(() => { toast.style.opacity = '0'; setTimeout(() => toast.remove(), 300); }, 2400);
  }, 50);
}
// Milliseconds a page that is seen and running has gone without a picture, a byte read or `sign` changing. A sleeping laptop, a blocked
// or hidden page and the waits the page itself shows (shaders, a GPU coming back, no network) do not count. Call it at least every 3 s.
const SNAP_HUNG_MS = 45000;
function snapStill() {
  let seen = '', at = 0, still = 0;
  return (sign = '') => {
    const M = window.rnModule, now = performance.now();
    const s = sign + ':' + (M?._rn_telem_addr ? new Uint32Array(M.HEAPU8.buffer, (M._rn_telem_addr() >>> 0) + 80, 3).join() : '');
    still = s !== seen || now - at > 3000 || document.visibilityState !== 'visible' || gpuSettle.state === 'loading' || !navigator.onLine ? 0 : still + now - at;
    seen = s; at = now;
    return still;
  };
}
// Which guest thread waits for what (host/threads.c rn_where): 17 of the first 79 crashes of sprint2 were freezes, and no report said where.
const snapWhere = () => { try { const M = window.rnModule; if (!M?._rn_where) return ''; const p = M._rn_where() >>> 0; return '| ' + String.fromCharCode(...M.HEAPU8.slice(p, p + 200)).split('\0')[0]; } catch { return ''; } };
// The shell marks a stopped game (crash, trap, guest out of memory) on #status: no save from it, no resume of it.
const snapDead = () => document.querySelector('#status')?.dataset.state === 'stop';
const SNAP_SLOTS = [
  { id: 'quick', label: 'Quick Save', hotkey: 'F5 / F9', manual: true },
  { id: 'slot1', label: 'Slot 1', hotkey: '', manual: true },
  { id: 'slot2', label: 'Slot 2', hotkey: '', manual: true },
  { id: 'slot3', label: 'Slot 3', hotkey: '', manual: true },
  { id: 'resume', label: 'Quick Resume', hotkey: 'Auto', manual: false },
];
const REWIND_SLOTS = ['rewind0', 'rewind1', 'rewind2'];
const SLOT_LABELS = {
  quick: 'Quick Save', slot1: 'Slot 1', slot2: 'Slot 2', slot3: 'Slot 3',
  resume: 'Quick Resume', rewind0: 'Rewind', rewind1: 'Rewind', rewind2: 'Rewind',
};
async function snapPrepare(qs, log) {
  const spec = qs.get('snap');
  const m = spec ? /^(save|load):([A-Za-z0-9_.-]+)$/.exec(spec) : null;
  if (spec && !m) throw Error('?snap= wants save:<name> or load:<name>');
  let dir;
  try { dir = await (await navigator.storage.getDirectory()).getDirectoryHandle(rnOwnName('snap'), {create: true}); }
  catch (e) { if (m) throw e; log('snap: no OPFS, Quick Resume off: ' + e.message); return {env: {}, hooks: {}}; }
  let keyP = null;
  const getKey = () => (keyP || (keyP = snapKey(qs)));
  const upload = m && m[1] === 'save' && qs.get('snapup') === '1';
  for await (const k of dir.keys()) if (k.endsWith('.tmp')) await dir.removeEntry(k).catch(() => {});   // a save the last page never finished
  // The save in progress: its pipe, the bytes the host has handed over, and the tail of the file that this page copies (stage).
  let pipe = null, ran = null, at = 0, direct = 0, stage = null, t0 = 0, total = 0, file = '', saving = false, chain = Promise.resolve();
  let pendingMeta = null, watchdog = 0, cachedThumbBlob = null, precopied = false, reuseStage = null;
  let epochModP = null;
  const getEpochMod = () => (epochModP || (epochModP = fetch('epoch.wasm').then(r => r.arrayBuffer()).then(b => WebAssembly.compile(b))));
  const snapFmt = (() => {
    if (qs.get('snapfmt') === '2') return 2;
    try { return localStorage.getItem('rnSnapFormat') === '2' ? 2 : 1; } catch { return 1; }
  })();
  const listeners = new Set();
  const notify = (ev, detail) => { for (const fn of listeners) try { fn(ev, detail); } catch {} };
  const writeAux = async (name, meta, thumbBlob) => {
    await dir.getFileHandle(name + '.meta.json', {create: true})
      .then(h => h.createWritable())
      .then(s => s.write(JSON.stringify(meta)).then(() => s.close()));
    if (thumbBlob) {
      await dir.getFileHandle(name + '.jpg', {create: true})
        .then(h => h.createWritable())
        .then(s => s.write(thumbBlob).then(() => s.close()));
    }
  };
  const ensureSpaceForRewind = async () => {
    try {
      const est = await navigator.storage?.estimate?.();
      if (!est || !est.quota) return;
      const avail = est.quota - (est.usage || 0);
      if (avail > 650 * 1048576) return;
      const rews = [];
      for (const rid of REWIND_SLOTS) {
        const meta = await snapJson(dir, rid + '.meta.json');
        if (meta) rews.push({ id: rid, savedAt: meta.savedAt || 0 });
      }
      rews.sort((a, b) => a.savedAt - b.savedAt);
      if (rews.length) {
        for (const ext of ['.rnsnap', '.key', '.meta.json', '.jpg']) await dir.removeEntry(rews[0].id + ext).catch(() => {});
        log(`snap: evicted oldest rewind (${rews[0].id}) for OPFS space`);
      }
    } catch {}
  };
  // Opens the pipe of a save with a realistic room claim (estimated or 5% over last save), freeing caches/epoch/Quick Resume on quota.
  // If upfront truncation still fails after freeing caches and pre-copy will run, falls back to unreserved write so a tight disk
  // that fits the actual save succeeds while a truly full disk still fails in precopy() before the game is asked to stop.
  let claim = 0;
  const openSave = async (name, { manual = true, allowUnreserved = false } = {}) => {
    const est = window.rnModule?._rn_snap_estimate?.() || 0;
    const baseClaim = claim || (est ? est + (2 << 20) : (512 << 20));
    const want = snapFmt === 2 ? Math.ceil(baseClaim * 0.65) : baseClaim;
    const maxSteps = manual ? 4 : 3;               // warm -> pack -> epoch -> Quick Resume (never player manual slots or rewinds)
    for (let step = 0; ; step++) {
      const p = snapPipe();
      try { await p.call('save', {file: name, size: want, fmt: snapFmt}); return p; }
      catch (e) {
        p.close();
        if (!isQuotaError(e)) throw e;
        if (await freeRoom(step, maxSteps, log)) { log(`snap: no room for ${name}, trying again`); continue; }
        if (allowUnreserved) {
          const p2 = snapPipe();
          try { await p2.call('save', {file: name, size: 0, fmt: snapFmt}); return p2; }
          catch (e2) { p2.close(); throw e2; }
        }
        throw e;
      }
    }
  };
  const anySavedSlot = async () => {
    for (const id of [...SNAP_SLOTS.map(s => s.id), ...REWIND_SLOTS]) {
      try { await dir.getFileHandle(id + '.rnsnap'); return true; } catch {}
    }
    return false;
  };
  // A save that did not happen. The slot's previous save is untouched unless `committed`.
  const saveFailed = async (name, pm, e, committed = false) => {
    if (committed) for (const ext of ['.rnsnap', '.key', '.meta.json', '.jpg']) dir.removeEntry(name + ext).catch(() => {});
    log('snap: OPFS write failed: ' + e.message);
    const quota = isQuotaError(e);
    let hasSlots = false;
    if (quota && pm && !pm.silent) {
      hasSlots = await anySavedSlot();
      const needMB = Math.ceil((claim || window.rnModule?._rn_snap_estimate?.() || (512 << 20)) / 1048576);
      window.rnShell?.toast?.(hasSlots ? 'Storage full — delete a save slot (F6)' : `Storage full — free ~${needMB} MB of disk space to save`);
    } else if (pm && !pm.silent) {
      window.rnShell?.toast?.('Save failed');
    }
    notify('saved', { slot: name, ok: false, error: e.message, quota, hasSlots });
  };
  const finishSave = async (ok, name, pm, hash, deferHash = false) => {
    const p = pipe, tail = stage, wasPc = precopied;
    let committed = false;
    pipe = stage = null; precopied = false;
    try {
      if (!p) throw Error('no file is open for it');
      p.push(0, 0, 0);
      await ran;
      if (!ok || at !== total) throw Error('host reported a failed save');
      // A slot the player saved reaches the disk before it replaces the old one. An automatic one does not wait: the tab may be closing.
      const keepReuse = tail && tail === reuseStage;
      await p.call('end', {stage: tail, stageAt: direct, hash, size: total, flush: Boolean(pm && !pm.silent), deferHash: wasPc && deferHash}, tail && !keepReuse ? [tail.buffer] : []);
      if (snapDead()) throw Error('the game stopped during the save');
      const key = await getKey();
      await p.call('commit');
      committed = true;
      claim = total + (2 << 20);
      await dir.getFileHandle(name + '.key', {create: true}).then(h => h.createWritable()).then(k => k.write(key).then(() => k.close()));
      const thumbBlob = pm?.thumbPromise ? await pm.thumbPromise.catch(() => null) : (cachedThumbBlob || null);
      if (pm) cachedThumbBlob = null;
      await writeAux(name, {
        slot: name,
        label: pm?.label || SLOT_LABELS[name] || name,
        savedAt: Date.now(),
        bytes: total,
        presents: snapPresents(),
      }, thumbBlob).catch(() => {});
      log(`snap: wrote OPFS snap/${name}.rnsnap: ${total} bytes in ${(performance.now() - t0).toFixed(0)} ms`);
      if (pm && !pm.silent) window.rnShell?.toast?.(`${pm.label} saved`);
      notify('saved', { slot: name, ok: true, silent: Boolean(pm?.silent) });
      persistStorage(false, log);
      if (upload) await snapUpload(dir, name, log);
    } catch (e) {
      if (!committed) await p?.call('abort').catch(() => {});
      await saveFailed(name, pm, e, committed);
    } finally { p?.close(); saving = false; }
  };
  // The game stands still from rnSnapBegin to the return of rnSnapEnd. With the tab hidden nobody feels it: the disk takes the game's
  // memory as it is and nothing is copied. In play the last SNAP_STAGE bytes are copied, and written once the game runs again: the whole
  // file where the machine has memory to spare (the stop is the copy, ~0.1 s), 128 MB on 8 GB or less, where a ~600 MB copy can push
  // the tab out of memory and the stop is the disk's time for the rest.
  // A hook always returns 1: at a 0 the host tries again at the next Present, up to 30 times, each one a stop.
  const LOW_RAM = !(navigator.deviceMemory > 8);       // also every browser that does not say (Firefox, Safari)
  const SNAP_STAGE = LOW_RAM ? 128 << 20 : Infinity;
  const hooks = {
    rnSnapBegin(path, size) {
      if (watchdog) { clearTimeout(watchdog); watchdog = 0; }
      file = path; t0 = performance.now(); total = size; saving = true; at = 0; direct = size; stage = null;
      if (!pipe) return 1;
      if (precopied) {
        pipe.resetRing();
        ran = pipe.run(this.wasmMemory);
        return 2;                                      // worker computes FNV-1a 64 hash after game resumes
      }
      if (document.visibilityState !== 'hidden') {
        try {
          direct = Math.max(0, size - SNAP_STAGE);
          const need = size - direct;
          if (!LOW_RAM && reuseStage && reuseStage.length >= need) stage = reuseStage.subarray(0, need);
          else { stage = new Uint8Array(need); if (!LOW_RAM) reuseStage = stage; }
        } catch { direct = size; }
        if (direct && pendingMeta && !pendingMeta.silent) window.rnShell?.toast?.('Saving…', 15000);   // the stop is the disk's time: say why
      }
      ran = pipe.run(this.wasmMemory);
      return 1;
    },
    rnSnapChunk(ptr, n) {
      if (pipe) {
        if (precopied) {
          pipe.push(ptr, n, at);
          pipe.drain(SNAP_BACKLOG);
        } else {
          const now = Math.max(0, Math.min(n, direct - at));
          if (now) { pipe.push(ptr, now, at); pipe.drain(SNAP_BACKLOG); }
          if (now < n) stage.set(this.HEAPU8.subarray(ptr + now, ptr + n), at + now - direct);
        }
      }
      at += n;
      return 1;
    },
    rnSnapRuns(memBase, runsPtr, nruns) {
      const runs = new Uint32Array(this.HEAPU8.buffer, runsPtr, nruns * 2);
      for (let i = 0; i < nruns; i++) {
        const ptr = (memBase + runs[i * 2]) >>> 0, n = (runs[i * 2 + 1] * 4096) >>> 0;
        for (let o = 0; o < n;) { const c = Math.min(n - o, 64 << 20); hooks.rnSnapChunk.call(this, (ptr + o) >>> 0, c); o += c; }
      }
      return 1;
    },
    rnSnapEnd(ok, lo, hi) {
      const hash = new Uint8Array(8), v = new DataView(hash.buffer), name = file.replace(/\.rnsnap$/, '');
      v.setUint32(0, lo, true); v.setUint32(4, hi, true);
      const pm = pendingMeta && pendingMeta.slot === name ? pendingMeta : null;
      if (pm) pendingMeta = null;
      pipe?.drain(0);                                // the host frees what it handed over once this returns
      chain = finishSave(ok, name, pm, hash, lo === 0 && hi === 0);
      return 1;
    },
  };
  const triggerSave = (slot, label, { silent = false, thumbPromise = null, useCachedThumb = false } = {}) => {
    const M = window.rnModule;
    if (!M || !M._rn_snap_request || saving || pendingMeta || snapDead()) return false;
    const cached = useCachedThumb ? cachedThumbBlob : null;
    if (useCachedThumb) cachedThumbBlob = null;
    const tp = thumbPromise || (cached ? Promise.resolve(cached) : snapCaptureThumbBlob());
    const pm = pendingMeta = { slot, label, silent, thumbPromise: tp };
    if (!silent) persistStorage(true, log);
    const manual = !silent && !slot.startsWith('rewind') && slot !== 'resume';
    const wantPrecopy = document.visibilityState !== 'hidden' && Boolean(M.wasmMemory);
    const f = slot + '.rnsnap', drop = async e => {
      M._rn_own_drain_cancel?.();
      pendingMeta = null; precopied = false;
      const p = pipe; pipe = null;
      if (p) { await p.call('abort').catch(() => {}); p.close(); }
      if (e) await saveFailed(slot, pm, e);
    };
    chain = (async () => {
      // Drain dropped single-owner copies incrementally (<=3 ms/Present) while pre-copy runs so d3d9_own_all() costs 0 ms at stop.
      const ownDrainP = wantPrecopy && M._rn_own_drain_start ? (async () => {
        if (!M._rn_own_drain_start()) return;
        for (const t = performance.now(); M._rn_own_gone?.() > 0 && !snapDead() && performance.now() - t < 15000;)
          await new Promise(r => setTimeout(r, 30));
      })() : Promise.resolve();
      const p = await openSave(f, { manual, allowUnreserved: wantPrecopy });
      pipe = p;
      if (wantPrecopy) {
        const mod = await getEpochMod().catch(() => null);
        if (mod) {
          const base = M._rn_guest_base ? (M._rn_guest_base() >>> 0) : 0;
          const bytes = M._rn_guest_pages ? (M._rn_guest_pages() * 4096) : M.wasmMemory.buffer.byteLength;
          await ownDrainP;
          await p.precopy({ memory: M.wasmMemory, base, bytes, module: mod, stageCap: LOW_RAM ? (64 << 20) : (128 << 20) });
          precopied = true;
        }
      }
      await ownDrainP;
      const ptr = M._malloc(f.length + 1);
      if (ptr) M.HEAPU8.set(new TextEncoder().encode(f + '\0'), ptr);
      const ok = ptr && !snapDead() && M._rn_snap_request(ptr);
      if (ptr) M._free(ptr);
      if (!ok) return drop(Error('the game did not take the request'));
      if (watchdog) clearTimeout(watchdog);
      watchdog = setTimeout(() => {
        watchdog = 0;
        if (saving || pendingMeta !== pm) return;
        drop();
        log(`snap: ${slot} request timed out before save began`);
        if (!silent) window.rnShell?.toast?.('Save busy — try again');
        notify('saved', { slot, ok: false, error: 'timeout' });
      }, 2500);
    })().catch(drop);
    return true;
  };
  let started = performance.now(), lastSave = 0, presents0 = 0, restart = false, suppressAutoUntil = 0;
  let autoRewind = false, rewindIdx = 0;
  let epochs = null, epochFrom = 0, epochState = 0, aliveMark = false, calm = false;       // web/epoch.js: the log, the commit this process came from, 0 not started | 1 started
  try { autoRewind = !LOW_RAM && localStorage.getItem('rnAutoRewind') === '1'; } catch {}   // a save every few minutes is a stop every few minutes there
  const listSlots = async () => {
    const ids = [...SNAP_SLOTS.map(s => s.id), ...REWIND_SLOTS];
    const out = [];
    let key = null;
    for (const id of ids) {
      const k = await snapText(dir, id + '.key');
      if (!k) {
        const def = SNAP_SLOTS.find(s => s.id === id);
        if (def) out.push({ id, label: def.label, hotkey: def.hotkey, manual: def.manual, exists: false, valid: false });
        continue;
      }
      if (key === null) key = await getKey();
      const meta = (await snapJson(dir, id + '.meta.json')) || {};
      let bytes = meta.bytes || 0;
      if (!bytes) {
        try { bytes = (await (await dir.getFileHandle(id + '.rnsnap')).getFile()).size; } catch {}
      }
      let thumbUrl = null;
      try {
        const tf = await (await dir.getFileHandle(id + '.jpg')).getFile();
        thumbUrl = URL.createObjectURL(tf);
      } catch {}
      const def = SNAP_SLOTS.find(s => s.id === id);
      out.push({
        id,
        label: meta.label || def?.label || SLOT_LABELS[id] || id,
        hotkey: def?.hotkey || (id.startsWith('rewind') ? 'F8' : ''),
        manual: Boolean(def?.manual),
        isRewind: id.startsWith('rewind'),
        exists: true,
        valid: k === key,
        savedAt: meta.savedAt || 0,
        bytes,
        presents: meta.presents || 0,
        thumbUrl,
      });
    }
    return out;
  };
  const loadSlot = async slot => {
    const k = await snapText(dir, slot + '.key');
    if (!k) { window.rnShell?.toast?.(`No ${SLOT_LABELS[slot] || slot} saved yet`); return false; }
    if (k !== await getKey()) { window.rnShell?.toast?.(`${SLOT_LABELS[slot] || slot} is from another build`); return false; }
    if (saving) await chain;
    try { sessionStorage.setItem(rnOwnName('rnSnapLoad'), slot); } catch (e) {
      log('snap: sessionStorage failed: ' + e.message);
      return false;
    }
    rnReload();
    return true;
  };
  const deleteSlot = async slot => {
    for (const ext of ['.rnsnap', '.key', '.meta.json', '.jpg']) {
      await dir.removeEntry(slot + ext).catch(() => {});
    }
    notify('deleted', { slot });
    return true;
  };
  const hasQuickSave = async () => { const k = await snapText(dir, 'quick.key'); return Boolean(k && k === await getKey()); };
  const loadLatestRewind = async () => {
    const slots = (await listSlots()).filter(s => s.isRewind && s.exists && s.valid);
    if (!slots.length) {
      window.rnShell?.toast?.('No rewind point yet — enable Auto-Rewind in Saves (F6)');
      return false;
    }
    slots.sort((a, b) => (b.savedAt || 0) - (a.savedAt || 0));
    return loadSlot(slots[0].id);
  };
  window.rnSnap = {
    isBusy: () => Boolean(saving || pendingMeta),
    quickSave: () => {
      if (snapDead()) return false;
      if (saving || pendingMeta) { window.rnShell?.toast?.('Save in progress…'); return false; }
      const ok = triggerSave('quick', 'Quick Save');
      if (ok) log('snap: Quick Save requested (F5)');
      return ok;
    },
    quickLoad: () => loadSlot('quick'),
    saveSlot: (slot, label) => {
      if (snapDead()) return false;
      if (saving || pendingMeta) { window.rnShell?.toast?.('Save in progress…'); return false; }
      const ok = triggerSave(slot, label || SLOT_LABELS[slot] || slot, { useCachedThumb: true });
      if (ok) log(`snap: ${slot} save requested`);
      return ok;
    },
    loadSlot,
    deleteSlot,
    listSlots,
    hasQuickSave,
    rewind: loadLatestRewind,
    getAutoRewind: () => autoRewind,
    setAutoRewind: on => {
      if (on && LOW_RAM) { window.rnShell?.toast?.('Auto-Rewind needs more than 8 GB of memory'); return false; }
      autoRewind = Boolean(on);
      try { localStorage.setItem('rnAutoRewind', autoRewind ? '1' : '0'); } catch {}
      notify('config', { autoRewind });
      return autoRewind;
    },
    capturePreview: async () => { cachedThumbBlob = await snapCaptureThumbBlob(); return cachedThumbBlob; },
    clearPreview: () => { cachedThumbBlob = null; },
    suppressAutoSave: (ms = 4000) => { suppressAutoUntil = performance.now() + ms; },
    onChange: fn => { listeners.add(fn); return () => listeners.delete(fn); },
  };

  if (m && m[1] === 'save') pipe = await openSave(m[2] + '.rnsnap');   // the host starts this one by itself, at snapat
  if (m && m[1] === 'save') return {env: {RN_SNAP_SAVE: m[2] + '.rnsnap', RN_SNAP_AT: qs.get('snapat') || '1'}, hooks};
  const read = bytes => ({
    rnSnapRead(dst, off, n) {
      if (!bytes || off + n > bytes.length) return -1;
      this.HEAPU8.set(bytes.subarray(off, off + n), dst);
      return n;
    },
    rnSnapDone() { bytes = null; },
  });
  // A restore is judged from its first read on: the download and the compile before it take minutes on a slow PC and say nothing about the
  // snapshot. Until 2026-12-27 the limit was 20 s of page time: 21 Windows loads of main1222fb in the field data reloaded themselves
  // between second 20 and 33, none between 5 and 20, and each lost the player's place (tools/field_crashes.py).
  let reads = 0, restoring = false;
  function watchRestore(label, lived, failed) {
    restoring = true;
    snapResumeUI(label);
    const still = snapStill();
    const watch = setInterval(() => {
      const n = snapPresents(), dead = snapDead();
      if (n > 2 && !dead) {
        clearInterval(watch);
        restoring = false;
        started = performance.now();               // the epoch's minute of survival starts here
        presents0 = n;
        return lived?.();
      }
      if (dead && !reads) return clearInterval(watch);   // it stopped before the restore began: the card says why and the place is kept
      if (!dead && (still(reads) < SNAP_HUNG_MS || !reads)) return;
      clearInterval(watch);
      if (!dead) window.rnRum?.fail('RESTORE', `${label}: nothing moved for ${SNAP_HUNG_MS / 1000} s after ${reads} reads`);   // before the engine's own stop, which would say CRASH
      failed();
    }, 100);
  }
  // The hooks that restore <name>.rnsnap straight into wasm memory.
  const openLoad = async (name, commit = null, begin = null) => {   // begin: the first read, from here on a failure is the snapshot's
    const p = snapPipe();
    let size, done;
    try { size = commit ? await p.call('epoch', {at: commit.at, seq: commit.seq, module: await WebAssembly.compileStreaming(fetch('epoch.wasm'))}) : await p.call('load', {file: name + '.rnsnap'}); } catch (e) { p.close(); throw e; }
    return {size, close: p.close, hooks: {
      rnSnapRead(dst, off, n) {
        if (!reads++) try { begin?.(); } catch {}
        if (off + n > size) return -1;
        done ||= p.run(this.wasmMemory);
        p.push(dst, n, off);
        return p.drain(0) ? n : -1;
      },
      rnSnapDone() { p.push(0, 0, 0); done?.catch(() => {}).then(p.close); },
    }};
  };
  if (m) {                                         // agent: ?snap=load:<name>, OPFS then the server's baked copy
    const name = m[2], key = await getKey();
    let hooksR;
    if (await snapText(dir, name + '.key') === key) {
      const src = await openLoad(name);
      hooksR = src.hooks;
      log(`snap: loaded ${name}.rnsnap from OPFS, ${(src.size / 1048576).toFixed(1)} MiB`);
    } else {
      const sk = await fetch(`/snap/${name}.key`, {cache: 'no-store'}).then(r => r.ok ? r.text() : null, () => null);
      if (sk !== key) throw Error(`Snapshot ${name}: no OPFS or server copy saved by this build and env; refusing it. now ${key}, server ${sk}`);
      hooksR = read(await snapFetch(name, log));
    }
    return {env: {RN_SNAP_LOAD: name + '.rnsnap'}, hooks: {...hooks, ...hooksR}};
  }

  // ---- One-shot manual slot load via sessionStorage (F9 Quick Load / F6 Slot Load / F8 Rewind) ----
  let slotReq = null;
  try { slotReq = sessionStorage.getItem(rnOwnName('rnSnapLoad')); if (slotReq) sessionStorage.removeItem(rnOwnName('rnSnapLoad')); } catch {}
  if (slotReq) {
    let slotTried = null;
    try { slotTried = sessionStorage.getItem(rnOwnName('rnSnapSlotTry')); } catch {}
    if (slotTried) {
      try { sessionStorage.removeItem(rnOwnName('rnSnapSlotTry')); } catch {}
      log(`snap: slot ${slotReq} restore failed on previous attempt; booting normally`);
    } else if (await (async () => { const k = await snapText(dir, slotReq + '.key'); return Boolean(k && k === await getKey()); })()) {
      try {
        const ask = (k, v) => { try { v ? sessionStorage.setItem(k, v) : sessionStorage.removeItem(k); } catch {} };
        const src = await openLoad(slotReq, null, () => { ask(rnOwnName('rnSnapLoad')); ask(rnOwnName('rnSnapSlotTry'), slotReq); });
        ask(rnOwnName('rnSnapLoad'), slotReq);                 // a reload before the first read asks for the same slot again
        log(`snap: loading ${slotReq}.rnsnap from OPFS, ${(src.size / 1048576).toFixed(1)} MiB`);
        const label = slotReq === 'quick' ? 'Quick Loaded' : slotReq.startsWith('rewind') ? 'Rewound' : `Loaded · ${SLOT_LABELS[slotReq] || slotReq}`;
        watchRestore(label, () => ask(rnOwnName('rnSnapSlotTry')), () => {
          log(`snap: ${slotReq} load failed; booting`);
          src.close();
          rnReload();
        });
        // Keep Quick Resume background hooks armed after slot load too.
        armQuickResume();
        return {env: {RN_SNAP_LOAD: slotReq + '.rnsnap'}, hooks: {...hooks, ...src.hooks}, restoredLabel: SLOT_LABELS[slotReq] || slotReq};
      } catch (e) {
        log(`snap: ${slotReq} read failed: ` + e.message);
      }
    } else {
      log(`snap: ${slotReq} missing or from another build; booting`);
    }
  }

  function armQuickResume() {
    const save = why => {
      if (performance.now() < suppressAutoUntil) return;
      if (epochs && !epochs.off) { epochs.now(); return; }          // the log already holds this session: seconds of it are missing, not 500 MB
      const M = window.rnModule;
      if (!M || !M._rn_snap_request || saving || pendingMeta || restart || snapDead() || performance.now() - lastSave < 30000) return;
      if (snapPresents() - presents0 < 600) return;   // ~10 s of frames in this page: no boot logos or half-restored state
      if (triggerSave('resume', 'Quick Resume', { silent: true })) {
        lastSave = performance.now();
        log(`snap: Quick Resume save (${why})`);
      }
    };
    document.addEventListener('visibilitychange', () => { if (document.visibilityState === 'hidden') save('hidden'); });
    addEventListener('pagehide', () => save('pagehide'));
    // No save on pointer release or on a timer: those fire at death, menus and loading screens, where the threads are
    // busy, and a request holds every API on the slow path (host/dispatch.c rn_snap_stop) for up to 30 Presents.
    setInterval(async () => {
      if (!autoRewind || saving || pendingMeta || restart || snapDead() || document.visibilityState !== 'visible') return;
      if (snapPresents() - presents0 < 600) return;
      await ensureSpaceForRewind();
      const slot = REWIND_SLOTS[rewindIdx % REWIND_SLOTS.length];
      rewindIdx++;
      if (triggerSave(slot, 'Rewind', { silent: true })) log(`snap: Auto-Rewind snapshot (${slot})`);
    }, 45000);
    // Expose triggerRewindNow for deterministic testing or manual rewind checkpointing
    window.rnSnap.triggerRewindNow = async () => {
      if (saving || pendingMeta || snapDead()) return false;
      await ensureSpaceForRewind();
      const slot = REWIND_SLOTS[rewindIdx % REWIND_SLOTS.length];
      rewindIdx++;
      const ok = triggerSave(slot, 'Rewind', { silent: true });
      if (ok) log(`snap: Auto-Rewind snapshot (${slot})`);
      return ok;
    };
    addEventListener('pagehide', () => { if (!snapDead()) epochMark(null); });   // a way out the player chose
    const hung = snapStill();
    const reaper = setInterval(async () => {         // a game that stopped leaves no Quick Resume: its last state may be dying
      const M = window.rnModule, lived = snapPresents() - presents0;
      if (!epochState && !restart && lived > (epochFrom ? 90 : 600) && !snapDead()) {
        epochState = 1;
        getKey().then(key => epochStart({M, key, from: epochFrom, log, dead: () => snapDead() || restart})).then(e => { epochs = window.rnEpoch = e; }, e => log('epoch: off: ' + e.message));
      }
      if (!restoring && !aliveMark && !snapDead() && performance.now() - started > 60000) {
        aliveMark = true; epochFrom = 0;
        try { sessionStorage.removeItem(EPOCH_KILL); } catch {}
      }
      // One minute alive does not make a commit sound: half of the players' repeated crashes came later than that. Ten do.
      if (aliveMark && !calm && !snapDead() && performance.now() - started > EPOCH_CALM) { calm = true; epochMark(null); }
      if (!restart && M?._rn_restart_pending?.()) {   // the player chose a setting that waits for the next start
        restart = true;                              // (APEX PhysX off <-> on, host/chapter.inc): a reload must boot to apply it
        Promise.all([dir.removeEntry('resume.rnsnap'), dir.removeEntry('resume.key')]).catch(() => {});
        log('snap: a setting applies at the next start; Quick Resume off until then');
        window.rnShell?.toast('Reload the page to apply the new settings', 6000);
      }
      // A game that hangs says nothing: no picture and no byte read for 45 s of a page that is seen and running (a sleeping laptop or a
      // hidden tab does not count, nor a wait the page itself shows: shaders, a GPU coming back, no network). It ends like a crash, below.
      const still = hung();
      if (still >= SNAP_HUNG_MS && epochs?.last && !snapDead()) { log(`snap: no frame and no read for ${(still / 1000).toFixed(0)} s`); stop('The game froze: no frame for 45 s ' + snapWhere()); }
      if (!snapDead()) return;
      clearInterval(reaper);
      if (restoring && !reads) return;               // nothing of this process is on the disk, and what is there was never tried
      epochs?.stop('the game stopped');
      if (document.querySelector('#status').textContent === 'CLOSED' || restart) for (const f of ['epoch.meta', 'epoch.pages']) dir.removeEntry(f).catch(() => {});
      else if (epochState || epochFrom) {            // it crashed: the next process goes on from the last commit, or from an older one
        const pick = await epochPick(dir, await getKey());
        if (pick) {
          log(`epoch: the game stopped; going back ${((Date.now() - pick.commit.savedAt) / 1000).toFixed(0)} s (commit ${pick.commit.seq})`);
          window.rnShell?.toast?.('Picking up where you were…', 5000);
          setTimeout(() => rnReload(), 700);    // the error report leaves first
        }
      }
      Promise.all([dir.removeEntry('resume.rnsnap'), dir.removeEntry('resume.key')]).then(
        () => log('snap: game stopped; Quick Resume snapshot dropped'), () => {});
    }, 1000);
  }
  armQuickResume();

  // ---- Quick Resume ----
  let resumeKey = await snapText(dir, 'resume.key'), tried = null;
  try { tried = sessionStorage.getItem(rnOwnName('rnResumeTry')); } catch (e) {}
  if (tried) {                                     // the last restore in this tab never reached a frame: drop it
    log('snap: Quick Resume dropped (last restore did not reach its first frame)');
    try { sessionStorage.removeItem(rnOwnName('rnResumeTry')); } catch (e) {}
    await dir.removeEntry('resume.rnsnap').catch(() => {}); await dir.removeEntry('resume.key').catch(() => {});
    await dir.removeEntry('resume.meta.json').catch(() => {}); await dir.removeEntry('resume.jpg').catch(() => {});
    resumeKey = null;
  }
  // The log's newest commit, unless Quick Resume is newer. While a tab restores from a commit its mark says so: dying before ten minutes
  // are up makes the next try take the oldest one.
  const resumeAt = resumeKey === await getKey() ? (await snapJson(dir, 'resume.meta.json'))?.savedAt || 0 : 0;
  for (let ep, tries = 0; tries++ < 4 && (ep = await epochPick(dir, await getKey())) && ep.commit.savedAt > resumeAt;) try {
    const mark = {seq: ep.commit.seq, n: ep.n, savedAt: ep.commit.savedAt};
    let src;                                        // the tab that crashed may hold the files for a moment more
    for (let t = performance.now(); !src;) try { src = await openLoad('epoch', ep.commit, () => epochMark(mark)); }
      catch (e) { if (!/NoModificationAllowed/.test(e.name + e.message)) epochMark({...mark, bad: true}); else if (performance.now() - t < 5000) { await new Promise(r => setTimeout(r, 50)); continue; } throw e; }
    const crashed = ep.again || window.rnCrash?.wasKilled;
    log(`snap: epoch ${ep.commit.seq} from ${((Date.now() - ep.commit.savedAt) / 1000).toFixed(0)} s ago, ${(src.size / 1048576).toFixed(1)} MiB`);
    epochFrom = ep.commit.seq;
    watchRestore(crashed ? 'Recovered' : 'Resumed', null, () => {
      log('snap: epoch restore failed; one step back');
      src.close();
      setTimeout(() => rnReload(), 300);
    });
    return {env: {RN_SNAP_LOAD: 'epoch.rnsnap'}, hooks: {...hooks, ...src.hooks}, restoredLabel: 'Quick Resume'};
  } catch (e) { log(`snap: epoch ${ep.commit.seq} does not open: ${e.message}`); epochFrom = 0; }
  if (!resumeKey || resumeKey !== await getKey()) {
    log(resumeKey ? 'snap: Quick Resume snapshot is from another build or settings; booting' : 'snap: no Quick Resume snapshot; booting');
    return {env: {}, hooks};
  }
  let src;
  const tryMark = v => { try { v ? sessionStorage.setItem(rnOwnName('rnResumeTry'), v) : sessionStorage.removeItem(rnOwnName('rnResumeTry')); } catch {} };
  try { src = await openLoad('resume', null, () => tryMark('1')); } catch (e) { log('snap: Quick Resume read failed: ' + e.message); return {env: {}, hooks}; }
  log(`snap: Quick Resume from OPFS, ${(src.size / 1048576).toFixed(1)} MiB`);
  watchRestore('Resumed', () => tryMark(''), () => {
    log('snap: Quick Resume failed; booting');
    src.close();                                   // an open file cannot be removed
    Promise.all([dir.removeEntry('resume.rnsnap'), dir.removeEntry('resume.key')]).catch(() => {}).finally(() => rnReload());
  });
  return {env: {RN_SNAP_LOAD: 'resume.rnsnap'}, hooks: {...hooks, ...src.hooks}, restoredLabel: 'Quick Resume'};
}
