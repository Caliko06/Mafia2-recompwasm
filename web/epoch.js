'use strict';
// The session outlives the process. Every EVERY ms the running game becomes a commit of the epoch log (web/epoch_worker.js): only the
// memory pages that changed are written, and the game stands still for the last few of them. A crash, a killed tab or a lost GPU then costs
// the seconds since the last commit, and the next process carries the same log on. The log keeps the newest two, one up to two minutes old and
// one up to about ten: epochPick says which one a crash goes back to.
const EPOCH_KEY = rnOwnName('rnEpochTry'), EPOCH_KILL = rnOwnName('rnEpochKill'), EPOCH_EVERY = 30000;        // about 50 MB are written each time, whatever the pause
const EPOCH_META = 12 << 20;
// The commits in the log that this build and these settings can take, newest first. Reads the headers only.
async function epochList(dir, key) {
  for (const t = performance.now(); ;) try {
    const f = await (await dir.getFileHandle('epoch.meta')).getFile(), out = [];
    for (let at = 0; at < 4 && at * EPOCH_META < f.size; at++) {
      const b = await f.slice(at * EPOCH_META, at * EPOCH_META + 4096).arrayBuffer(); if (b.byteLength < 4096) continue;
      const w = new Uint32Array(b); if (w[0] !== 0x4b504552 || w[1] !== 2) continue;
      // The header has no checksum until the worker opens the whole record.
      // Reject a torn length here, not in the retry loop for a locked file.
      const offset = 64 + Math.ceil(w[10] / 8) * 8, savedAt = new Float64Array(b, 24, 1)[0];
      if (offset + w[8] > b.byteLength || !w[2] || !Number.isFinite(savedAt)) continue;
      if (key == null || new TextDecoder().decode(new Uint8Array(b, offset, w[8])) === key)
        out.push({ at, seq: w[2], present: w[5], savedAt });
    }
    return out.sort((a, b) => b.seq - a.seq);
  } catch (e) {                                    // the tab that died may hold the file for a moment more
    if (e.name === 'NotFoundError' || performance.now() - t > 3000) return [];
    await new Promise(r => setTimeout(r, 50));
  }
}
// Which commit to bring back now: {commit, again, n}, or null for a normal start. A first crash takes the newest. Crashing again before ten
// minutes of play (web/snap.js keeps the mark that long) says that the damage was in the save already, or that this moment does it every
// time, so the next try is the oldest one there is, up to about ten minutes back, and after that the game starts from its own last
// checkpoint. Players of sprint2, 2026-12-29: of 49 loads that came back to the log for at least the second time in a row 35 crashed
// again (71 %), and of 25 that took one step back after dying within a minute 20 did. n counts the tries that ran; one that could not be
// read (bad) does not count. Alone in the log, the same commit is tried once more: what broke the game need not happen again.
const EPOCH_TRIES = 2, EPOCH_CALM = 600000;
async function epochPick(dir, key) {
  const list = await epochList(dir, key); if (!list.length) return null;
  let t = null; try { t = JSON.parse(sessionStorage.getItem(EPOCH_KEY)); } catch {}
  if (!t?.seq) return { commit: list[0], again: false, n: 1 };
  const before = list.filter(c => c.seq < t.seq);
  if (t.bad) return before.length ? { commit: before[0], again: true, n: t.n || 1 } : null;
  if ((t.n || 1) >= EPOCH_TRIES) return null;
  const commit = before.at(-1) || list.find(c => c.seq === t.seq) || list.at(-1);      // the last: he played on until the log had dropped them all
  return commit ? { commit, again: true, n: (t.n || 1) + 1 } : null;
}
const epochMark = v => { try { v ? sessionStorage.setItem(EPOCH_KEY, JSON.stringify(v)) : [EPOCH_KEY, EPOCH_KILL].forEach(k => sessionStorage.removeItem(k)); } catch {} };
// The tab was killed while playing. The first time the log takes the player back without a word; killed again within a minute, web/boot.js
// says so and goes to the small engine, as it does when there is no log (another engine cannot read this one's commits).
async function epochAfterKill() {
  try {
    if (sessionStorage.getItem(EPOCH_KILL)) return false;
    const dir = await (await navigator.storage.getDirectory()).getDirectoryHandle(rnOwnName('snap'));
    if ((await epochList(dir, null)).length) { sessionStorage.setItem(EPOCH_KILL, '1'); return true; }
  } catch {}
  return false;
}
// M: the running module. from: seq of the commit this process was restored from (0 = it booted; the old log is dropped).
async function epochStart({ M, key, from = 0, log, dead, every = EPOCH_EVERY }) {
  if (!M._rn_epoch_box) return null;
  // While the game stands still its cores are free: with 8 threads four workers look for changed pages (the stop is mostly that search).
  // Room (pages per worker) is given for two workers and shared out, so more of them take no more memory.
  const cores = navigator.hardwareConcurrency || 2, K = cores >= 8 ? 4 : cores > 2 ? 2 : 1, per = K > 2 ? K / 2 : 1, MAXP = 8192 / per, guestPages = M._rn_guest_pages();
  // The game's fixed heap aborts on OOM. With multi-memory, all scanner writes
  // land in the log's own memory. Keep the original scanner on older engines.
  let module, work = null;
  try { module = await WebAssembly.compileStreaming(fetch('epoch_writer.wasm')); }
  catch (e) {
    if (!(e instanceof WebAssembly.CompileError)) throw e;
    module = await WebAssembly.compileStreaming(fetch('epoch.wasm'));
  }
  const isolated = WebAssembly.Module.imports(module).some(i => i.name === 'game');
  const tableBytes = (guestPages * 8 + 63) & ~63, stage = 128 + tableBytes + 128;
  const alloc = n => { const p = M._malloc(n + 64); if (!p) throw Error('no memory for the epoch log'); return (p + 63 & ~63) >>> 0; };
  const A = isolated ? { table: 128, stop: 128 + tableBytes, hostList: 192 + tableBytes }
                     : { table: alloc(tableBytes), stop: alloc(64), hostList: alloc(4) };
  if (!isolated) M.HEAPU8.fill(0, A.table, A.table + tableBytes);
  const boxPtr = M._rn_epoch_box() >>> 0, box = new Int32Array(M.wasmMemory.buffer, boxPtr, 20), ctl = new Int32Array(new SharedArrayBuffer(64)), rows = [];
  const E = { rows, isolated, every, box, busy: false, off: '', last: 0, seq: from }; let ws = [], timer = 0, ready = 0;
  // Where the workers put the pages of a stop (web/epoch_worker.js fit). It starts at 16 MB and doubles, to 64 at most, when a stop does not fit.
  let block = 0;
  const pages = P => Math.ceil((stage + K * P * 4100) / 65536);
  const room = P => {
    if (isolated) {
      if (!work) work = new WebAssembly.Memory({ initial: pages(P), maximum: pages(MAXP), shared: true });
      else try { work.grow(pages(P) - work.buffer.byteLength / 65536); } catch { return false; }
      ctl[14] = stage;
    } else {
      const p = M._malloc(K * P * 4100 + 64); if (!p) return false;
      if (block) M._free(block); block = p; ctl[14] = p + 63 & ~63;
    }
    ctl[15] = P; E.room = P; try { localStorage.setItem('rnEpochRoom', P * per); } catch {} return true;
  };
  let had = 0; try { had = +localStorage.getItem('rnEpochRoom'); } catch {}      // what the last session needed: finding out again costs a commit that writes 100 MB for nothing
  if (!room(([4096, 8192].includes(had) ? had : 2048) / per)) throw Error('no memory for the epoch log');
  const end = why => { if (E.off) return; E.off = why; clearTimeout(timer); box[9] = 0; for (const w of ws) w.terminate(); ws = []; work = null; log('epoch: off: ' + why); };
  E.stop = end;
  E.now = () => { if (E.busy || E.off || dead()) return false; E.busy = true; ws[0].postMessage({ op: 'epoch' }); return true; };
  // The next one after `every`, or later on a slow disk: writing takes a twentieth of the time at most. What did not commit is tried in 10 s.
  const next = ms => { clearTimeout(timer); if (!E.off) timer = setTimeout(() => { if (!E.now() && !E.busy) next(10000); }, ms); };
  await new Promise((ok, no) => {
    ws = Array.from({ length: K }, (_, k) => {
      const w = new Worker('epoch_worker.js', { helper: true });
      w.onerror = e => { end(e.message || 'worker'); no(Error(E.off)); };
      w.onmessage = ({ data: d }) => {
        if (d.stop) { if (dead() || !M._rn_epoch_request()) Atomics.store(ctl, 12, 1); }
        else if (d.ready) { if (++ready === K) ok(); }
        else if (d.done) { E.busy = false; const r = d.done; next(r.ok ? Math.max(every, 20 * r.writeMs) : 10000); rows.push(r); if (rows.length > 400) rows.shift(); if (r.ok) { E.last = r.savedAt; E.seq = r.seq; } else if (/too much/.test(r.why) && ctl[15] < MAXP && !dead() && room(ctl[15] * 2)) setTimeout(E.now, 0);
          if (r.ok ? rows.length === 1 : r.why !== 'damaged') log(`epoch: ${r.ok ? 'first commit' : 'skipped (' + r.why + ')'}, ${r.diskMB.toFixed(1)} MB written in ${r.ms.toFixed(0)} ms, longest stop ${(r.maxStopMs || 0).toFixed(1)} ms`); }
        else if (d.error) { E.busy = false; end(d.error); no(Error(d.error)); }
      };
      w.postMessage({ op: 'init', k, K, module, work, memory: M.wasmMemory, boxPtr, ctl: ctl.buffer, A, guestPages, ctxsz: M._rn_ctx_size(), key, from });
      return w;
    });
  });
  box[9] = K;
  if (!E.now()) next(10000);
  return E;
}
