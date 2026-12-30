'use strict';
importScripts('release.js', 'epoch_read.js', 'heap_walk.js');
// The epoch log: the running game as a chain of moments on disk, of which only the changed 4 KB pages are ever written.
// OPFS snap/epoch.pages holds pages in slots, snap/epoch.meta holds KEEP commits (which slot is each page of the game at that
// moment). A commit is written last, so whatever kills the tab leaves the previous commits whole. A slot is reused only when no
// commit refers to it. host/snap.c epoch() stops the game; web/epoch.js starts this; web/snap_worker.js reads a commit back.
// Worker 0 writes; the others only help to look for changed pages while the game stands still.
const KEEP = 4, STAGE_MAX = 8192, CHUNK = 4096, GRAB = 1024, BATCH = 64;
const SEQ = 0, DONE = 1, NPAGES = 2, LIST = 3, BASE = 4, RESULT = 5, PIECES = 6, HOSTLEN = 7, HEAD = 8, PRESENT = 10, GIVEN_UP = 15, MARK = 16, REFUSED = 12, NAP = 13;    // the last two in ctl
let S = null;
const now = () => performance.timeOrigin + performance.now();

// Room for the changed pages of one stop: P per worker, {numbers of all workers, pages of all workers} in one block. In a dense street 5,000
// pages change every frame, so web/epoch.js doubles it when a stop did not fit (ctl 14 block, 15 P; a helper sleeps through messages).
function fit() {
  const p = S.ctl[15]; if (p === S.P) return;
  // A shared WebAssembly.Memory can grow between stops. Refresh the view
  // here in each worker, including the helper that sleeps through messages.
  S.work32 = new Uint32Array(S.work.buffer);
  S.P = p; S.A.out = S.ctl[14] >>> 0; S.A.stage = S.A.out + S.K * p * 4;
}
// Work arrives in GRAB-page regions. Reserve output in much smaller batches from
// one pool: even a lone worker can take the whole street if the other wakes late.
// Only the tail of each worker's last batch may be empty (index 0xffffffff).
function share() {
  fit();
  const { box, k, x, A, ctl, work32 } = S, n = box[NPAGES] >>> 0, W = Math.ceil(n / GRAB), cap = S.K * S.P;
  let pos = 0, end = 0;
  scan: for (let g; (g = Atomics.add(ctl, 1, 1)) < W;) {
    const to = Math.min(n, (g + 1) * GRAB);
    for (let i = g * GRAB; i < to;) {
      if (pos === end) {
        pos = Atomics.add(ctl, 2, BATCH);
        if (pos >= cap) break scan;
        end = Math.min(pos + BATCH, cap);
      }
      pos += x.take(box[LIST] >>> 0, i, to, box[BASE] >>> 0, A.table, A.out + pos * 4, A.stage + pos * PAGE, end - pos, 0, A.stop + 4 * k);
      i = work32[(A.stop >> 2) + k];
    }
  }
  if (pos < end) work32.fill(0xffffffff, (A.out >> 2) + pos, (A.out >> 2) + end);
  Atomics.add(box, DONE, 1); Atomics.notify(box, DONE);
}
function helper(seq) {
  for (;;) {
    Atomics.wait(S.box, SEQ, seq);
    const s = Atomics.load(S.box, SEQ);
    if (s !== seq) { seq = s; share(); }
  }
}

// The GPU store tried the room before it wrote anything (web/gpu.js epochRoom). No store, no answer.
const storeSaysFull = () => new Promise(ok => {
  const bc = new BroadcastChannel(rnOwnName('rn-epoch')), end = v => { bc.close(); clearTimeout(t); ok(v); }, t = setTimeout(end, 1000, false);
  bc.onmessage = ({ data: d }) => { if (d.own === 'room') end(d.ok === false); };
  bc.postMessage({ own: 'room?' });
});
// ---- slots
function newSlot() {
  const { refs } = S;
  while (S.free < S.slots && refs[S.free]) S.free++;
  if (S.free === S.slots) {
    if (S.slots === refs.length) { const r = new Uint8Array(refs.length * 2); r.set(refs); S.refs = r; }
    S.slots++;
  }
  S.refs[S.free] = 1;
  return S.free++;
}
const drop = s => { if (--S.refs[s] === 0 && s < S.free) S.free = s; };
// n staged pages (wasm memory) are the new content of the pages idx(k); -1: not written.
function put(stage, n, idx) {
  let at = 0, slot0 = 0;
  for (let k = 0; k <= n; k++) {
    let s = -1;
    if (k < n) { const p = idx(k); if (p < 0) { if (k > at) write(S.pages, new Uint8Array(S.work.buffer, stage + at * PAGE, (k - at) * PAGE), slot0 * PAGE); at = k + 1; slot0 = NaN; continue; }
      const old = S.slotOf[p]; s = newSlot(); if (old >= 0) drop(old); S.slotOf[p] = s; S.st.pages++; }
    if (k === n || s !== slot0 + (k - at)) { if (k > at) write(S.pages, new Uint8Array(S.work.buffer, stage + at * PAGE, (k - at) * PAGE), slot0 * PAGE); at = k; slot0 = s; }
  }
}
let scratch = null;
function write(h, buf, at) {
  const t = performance.now(); let n;
  if (!scratch) try { n = h.write(buf, { at }); } catch (e) { if (e.name !== 'TypeError') throw e; scratch = new Uint8Array(1 << 20); }   // no shared memory here (web/snap_worker.js move)
  if (scratch) for (n = 0; n < buf.length;) {
    const part = scratch.subarray(0, buf.length - n);
    part.set(buf.subarray(n, n + part.length));
    const wrote = h.write(part, { at: at + n });
    n += wrote;
    if (wrote !== part.length) break;
  }
  if (n !== buf.length) throw Error(`short write: ${n} of ${buf.length}`);
  S.st.writeMs += performance.now() - t;
}
// Pages changed since they were written, while the game runs. A page torn by a write is found again: its hash is that of the copy.
// The pages the last stop had to take change all the time: written now they are written again at the stop. They only lose their hash, so the stop
// takes them. Returns how many were written.
function warmPass(list, n, skip = true) {
  const { x, A } = S, T = new BigUint64Array(S.work.buffer, A.table, S.guestPages), before = S.st.pages; let wrote = S.st.writeMs;
  for (let i = 0; i < n;) {
    const got = x.take(list, i, Math.min(n, i + CHUNK), S.box[BASE] >>> 0, A.table, A.out, A.stage, S.P, 0, A.stop);
    const l = A.out >> 2, base = S.box[BASE] >>> 0;
    if (got) put(A.stage, got, k => { const p = (S.u32[(list >> 2) + S.work32[l + k]] - base) >>> 12; if (!skip || !S.hot[p]) return p; T[p] = 0n; return -1; });
    i = S.work32[A.stop >> 2];
    // The game reads its city from the same disk: on a slow one three quarters of the time are left to it.
    const busy = S.st.writeMs - wrote; wrote = S.st.writeMs; if (busy > 5) Atomics.wait(S.ctl, NAP, 0, Math.min(3 * busy, 3000));
  }
  return S.st.pages - before;
}

// ---- commits: u32 words {magic, version, seq, guest pages listed, host length, present, savedAt ms as f64 (2), key bytes, sum, zero-page hash (2)},
// then the 448 bytes of header + Ctx, the key, page numbers, slots, hashes (web/epoch_read.js has the rest). z: the host blob deflated. own: {mark, map} of the GPU store's index at this stop (web/gpu.js openOwnStore), or null.
function commit(n, own, hostLen, z) {
  const { box, u32, A } = S, list = box[LIST] >>> 2, base = box[BASE] >>> 0, tot = n;
  const headLen = 48 + S.ctxsz, key = new TextEncoder().encode(S.key), kl = (key.length + 7) & ~7, H = (headLen + 7) & ~7;
  const buf = new ArrayBuffer(W * 4 + H + kl + ((tot * 8 + 7) & ~7) + tot * 8 + (own ? own.map.length + 2 & ~1 : 0) * 4 + (z.length + 7 & ~7) + 8), w = new Uint32Array(buf), b = new Uint8Array(buf);
  const p0 = (W * 4 + H + kl) >> 2, idx = w.subarray(p0, p0 + tot), slot = w.subarray(p0 + tot, p0 + 2 * tot), h = new BigUint64Array(buf, W * 4 + H + kl + ((tot * 8 + 7) & ~7), tot);
  const T = new BigUint64Array(S.work.buffer, A.table, S.guestPages);
  for (let i = 0; i < n; i++) idx[i] = (u32[list + i] - base) >>> 12;
  for (let i = 0; i < tot; i++) { const s = S.slotOf[idx[i]]; if (s < 0) throw Error('a page without a slot'); slot[i] = s; h[i] = T[idx[i]]; S.refs[s]++; }
  const head = box[HEAD] >>> 0, savedAt = now();
  b.set(new Uint8Array(S.memory.buffer, head, headLen), W * 4); b.set(key, W * 4 + H);
  w.set([MAGIC, 2, ++S.seq, n, hostLen, box[PRESENT] >>> 0], 0); new Float64Array(buf, 24, 1)[0] = savedAt; w[8] = key.length; w[14] = b.length; w[10] = headLen; w[11] = S.guestPages;
  if (own) { const q = (W * 4 + H + kl + ((tot * 8 + 7) & ~7) + tot * 8) >> 2; w[15] = own.map.length + 1; w[q] = own.mark; w.set(own.map, q + 1); }
  new BigUint64Array(buf, 48, 1)[0] = S.zero; b.set(z, b.length - 8 - (z.length + 7 & ~7)); w[w.length - 2] = z.length;
  w[9] = 0; w[9] = sum(w);
  let at = [0, 1, 2, 3].find(i => !S.commits.some(c => c.at === i));
  if (at === undefined) {
    const old = S.commits.splice(victim(S.commits, savedAt), 1)[0]; at = old.at;
    write(S.meta, new Uint8Array(64), at * META);                       // gone before its slots can be reused
    for (const s of old.slot) drop(s);
    if (old.mark) S.bc.postMessage({ own: 'free', mark: old.mark });
  }
  if (b.length > META) throw Error('commit too large');
  write(S.meta, b, at * META);
  S.commits.unshift({ at, savedAt, slot: slot.slice(), mark: own?.mark || 0 });
  return b.length;
}

// This process was restored from the commit `mine`: its memory is those pages, so the log goes on from there and nothing is written twice.
function carryOn(commits, mine) {
  const T = new BigUint64Array(S.work.buffer, S.A.table, S.guestPages);
  for (const c of commits) for (const s of c.slot) { while (s >= S.refs.length) { const r = new Uint8Array(S.refs.length * 2); r.set(S.refs); S.refs = r; } S.refs[s]++; S.slots = Math.max(S.slots, s + 1); }
  mine.idx.forEach((p, i) => { S.slotOf[p] = mine.slot[i]; S.refs[mine.slot[i]]++; T[p] = mine.hash[i]; });
  S.commits = commits.map(c => ({ at: c.at, savedAt: c.savedAt, slot: c.slot, mark: c.mark })); S.seq = mine.seq;
}

// The GPU worker writes down where the copies the game dropped lie on disk, at the same point of the game as the stop.
function ownMap(mark) {
  return new Promise(f => {
    const t = setTimeout(() => { S.map = null; f(null); }, 5000);
    S.map = d => { if (d.mark === mark) { clearTimeout(t); S.map = null; f(d.map && d); } };
    if (S.early?.mark === mark) S.map(S.early);
  });
}
// ep_blob belongs to this request until the next epoch (host/snap.c). Regular
// saves have a separate HostBlob. Feed the compressor one piece at a time: its
// input cannot be shared memory, and the buffer is reusable after write resolves.
async function compressHost(len, pieces) {
  const stream = new CompressionStream('deflate-raw'), out = new Response(stream.readable).arrayBuffer();
  const feed = async () => {
    const w = stream.writable.getWriter(), piece = new Uint8Array(Math.min(len, 1 << 20));
    for (let at = 0; at < len; at += piece.length) {
      const part = piece.subarray(0, len - at);
      part.set(new Uint8Array(S.memory.buffer, S.u32[pieces + (at >> 20)], part.length));
      await w.write(part);
    }
    await w.close();
  };
  const [bytes] = await Promise.all([out, feed()]);
  return new Uint8Array(bytes);
}
// A game with a damaged heap is about to die, and a commit of it dies again and again: 43 % of the crashes of 2026-12-29 were the same one
// repeated after a recovery. The look comes after the stop and before the commit is written, beside the running game. Box 17: the host
// heap's start, 18: where its end is kept (host/snap.c).
const heapSick = () => { const { box, u32 } = S; return box[18] ? heapFault(u32, box[BASE] >>> 0, box[17] >>> 0, box[18] >>> 0) : null; };
// One epoch: chase the running game until little is left, stop it for what is left, commit.
async function epoch() {
  fit();
  const { box, A } = S, t0 = performance.now(), st = S.st = { pages: 0, writeMs: 0, warm: [], ok: false };
  if (S.sick && (S.sick = heapSick())) return { ...st, why: 'damaged', sick: S.sick, ms: 0, diskMB: 0 };        // said once, and the game is not stopped for nothing
  if (box[LIST]) for (let r = 0; r < 2; r++) { const d = warmPass(box[LIST] >>> 0, box[NPAGES] >>> 0); st.warm.push(d); if (d < 1024 || (r && d > st.warm[r - 1] * .7)) break; }
  st.warmMs = performance.now() - t0;
  st.why = 'too much changes between two stops';
  for (let tries = 0; tries < (S.commits.length ? 3 : 12) && !st.ok; tries++) {   // a loading screen: better no commit now than one stop after another
    const seq = Atomics.load(box, SEQ);
    Atomics.store(S.ctl, 1, 0); Atomics.store(S.ctl, 2, 0);                                              // every worker has answered the stop before: the next hand-out starts over
    const gone = Atomics.load(box, GIVEN_UP); Atomics.store(S.ctl, REFUSED, 0);
    postMessage({ stop: true });
    // Until it stops or gives the request up, however long a slow machine takes: a stop with nobody here loses the pages the helper took.
    while (Atomics.wait(box, SEQ, seq, 100) === 'timed-out' && Atomics.load(box, GIVEN_UP) === gone && !Atomics.load(S.ctl, REFUSED));
    if (Atomics.load(box, SEQ) === seq) { st.why = 'the game did not stop'; break; }
    share();
    while (!Atomics.load(box, RESULT)) if (Atomics.wait(box, RESULT, 0, 3000) === 'timed-out') throw Error('the stop never ended');
    // The game went on without a slow helper: what it took is still good (its hashes are of the copies) and must be written, or the table lies.
    for (let d; (d = Atomics.load(box, DONE)) < S.K;) if (Atomics.wait(box, DONE, d, 5000) === 'timed-out') throw Error('a helper never answered');
    const good = Atomics.load(box, RESULT) === 1;
    S.hot.fill(0);
    const n = box[NPAGES] >>> 0, base = box[BASE] >>> 0, L = box[LIST] >>> 2, l = A.out >> 2;
    const reserved = Atomics.load(S.ctl, 2), cap = S.K * S.P, full = reserved > cap;
    let stopPages = 0;
    put(A.stage, Math.min(reserved, cap), j => {
      const i = S.work32[l + j]; if (i === 0xffffffff) return -1;
      const p = (S.u32[L + i] - base) >>> 12; S.hot[p] = 1; stopPages++; return p;
    });
    if (full || stopPages > S.K * S.P * .6) S.hot.fill(0);                     // no room to leave them all to the stop
    st.stops = (st.stops || 0) + 1; st.stopPages = stopPages; st.stopMs = box[11] / 1000; st.maxStopMs = Math.max(st.maxStopMs || 0, st.stopMs); st.quiesceMs = box[12] / 1000; st.hostMs = box[13] / 1000; st.waitMs = box[14] / 1000; st.present = box[PRESENT] >>> 0;
    const mark = box[MARK] >>> 0, unmark = () => mark && S.bc.postMessage({ own: 'free', mark });
    if (!good) { st.why = 'the host refused'; unmark(); break; }
    if (full) { unmark(); if (S.P < STAGE_MAX && st.warm.length) break;   // the first stop of all has everything to write and says nothing about the room
      st.warm.push(warmPass(box[LIST] >>> 0, n, false)); continue; }
    const hostLen = box[HOSTLEN] >>> 0, z = await compressHost(hostLen, box[PIECES] >>> 2);
    st.hostMB = hostLen / 1048576; st.hostZ = z.length / 1048576;
    let own = null;
    if (mark) { const t = performance.now(); own = await ownMap(mark); st.ownMs = performance.now() - t; st.own = own ? own.map.length / 7 : -1; }
    if (mark && !own) { st.why = 'the GPU store did not answer'; unmark(); break; }
    const look = performance.now(); S.sick = heapSick(); st.heapMs = performance.now() - look;
    if (S.sick) { st.why = `the game's memory is damaged: ${S.sick.heap} ${S.sick.at.toString(16)} after ${S.sick.prev.toString(16)}, ${S.sick.why}: ${S.sick.words}`; st.sick = S.sick; unmark(); break; }
    st.metaBytes = commit(n, own, hostLen, z); st.listed = n; st.ok = true; st.why = '';
  }
  st.ms = performance.now() - t0; st.diskMB = st.pages / 256 + (st.metaBytes || 0) / 1048576; st.fileMB = S.slots * PAGE / 1048576; st.savedAt = S.commits[0]?.savedAt; st.seq = S.seq; st.commits = S.commits.map(c => Math.round((S.commits[0].savedAt - c.savedAt) / 1000));
  return st;
}

onmessage = async ({ data }) => {
  try {
    if (data.op === 'init') {
      const work = data.work || data.memory;
      const x = new WebAssembly.Instance(data.module, { env: { memory: work, game: data.memory } }).exports;
      S = { ...data, work, x, u32: new Uint32Array(data.memory.buffer), box: new Int32Array(data.memory.buffer, data.boxPtr, 20), ctl: new Int32Array(data.ctl), P: 0 };
      fit();
      if (data.k) { postMessage({ ready: true }); return helper(Atomics.load(S.box, SEQ)); }
      const dir = await (await navigator.storage.getDirectory()).getDirectoryHandle(rnOwnName('snap'), { create: true });
      const open = async f => (await dir.getFileHandle(f, { create: true })).createSyncAccessHandle();
      S.pages = await open('epoch.pages'); S.meta = await open('epoch.meta');
      S.refs = new Uint8Array(1 << 18); S.slotOf = new Int32Array(S.guestPages).fill(-1); S.hot = new Uint8Array(S.guestPages); S.commits = []; S.slots = S.free = S.seq = 0;
      const old = data.from ? [0, 1, 2, 3].map(at => readCommit(S.meta, at)).filter(c => c && c.key === data.key) : [], mine = old.find(c => c.seq === data.from);
      // Commits newer than `from` were stepped back past because they died. Their slots are free now, and left listed the next boot would
      // take one as the newest: they are struck out before anything is written.
      if (mine) { for (const c of old) if (c.seq > data.from) S.meta.write(new Uint8Array(64), { at: c.at * META }); carryOn(old.filter(c => c.seq <= data.from).sort((a, b) => b.seq - a.seq), mine); }
      else {
        S.meta.truncate(0); S.pages.truncate(0);
        // The room is claimed now: a disk that fills up later takes the GPU store and the saves with it, and navigator.storage.estimate() promises
        // room that is not there (11 GB on a disk that refused at 0.8).
        if (await storeSaysFull()) throw Object.assign(Error('not enough free disk'), { full: true });
        try { S.pages.truncate(EPOCH_ROOM + EPOCH_SPARE); S.pages.truncate(EPOCH_ROOM); } catch { throw Object.assign(Error('not enough free disk'), { full: true }); }
      }
      S.meta.truncate(KEEP * META);
      S.bc = new BroadcastChannel(rnOwnName('rn-epoch'));
      S.bc.onmessage = ({ data: d }) => { if (d.own === 'map') { S.early = d; S.map?.(d); } };
      S.bc.postMessage({ own: 'only', marks: S.commits.map(c => c.mark) });
      const { A } = S, z = A.stage; new Uint8Array(S.work.buffer, z, PAGE).fill(0); S.work32[A.hostList >> 2] = z;
      x.scan(A.hostList, 0, 1, z, A.table, A.out); S.zero = new BigUint64Array(S.work.buffer, A.table, 1)[0]; new BigUint64Array(S.work.buffer, A.table, 1)[0] = 0n;
      postMessage({ ready: true });
    } else if (data.op === 'epoch') postMessage({ done: await epoch() });
    else if (data.op === 'close') { S.pages.close(); S.meta.close(); postMessage({ closed: true }); }
  } catch (e) {
    // Full after all: the saves and the GPU store need it more. An open handle keeps the room it once asked for (a private window: the store's
    // next write was refused and memory saving went off), so both are closed.
    // With its commits gone, what they pinned in the GPU store is free again (web/gpu.js openOwnStore), or that file keeps growing on a full disk.
    if (S && (e.name === 'QuotaExceededError' || e.full)) {
      for (const h of [S.meta, S.pages]) { try { h.truncate(0); } catch {} try { h.close(); } catch {} }
      (S.bc || new BroadcastChannel(rnOwnName('rn-epoch'))).postMessage({ own: 'only', marks: [] });
    }
    postMessage({ error: e.name + ': ' + e.message });
  }
};
