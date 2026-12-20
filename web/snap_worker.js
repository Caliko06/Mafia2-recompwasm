'use strict';
// Moves one snapshot between OPFS and the shared wasm memory (web/snap.js snapPipe). A FileSystemSyncAccessHandle reads and
// writes that memory in place, so neither a save nor a restore ever holds the ~600 MB file in JS.
// One reply per message, in order: load {file} -> size | save {file, size} | run {memory, ring} -> after the ring's last entry |
// end {stage, stageAt, hash, size, flush} | commit | abort. A save goes to <file>.tmp; only commit, a rename, touches <file>.
const RING = 1024, HEAD = 0, TAIL = 1, BYTES = 2, FAILED = 3, ENTRIES = 4, PIECE = 4 << 20;   // as in web/snap.js
let dir, handle = null, tmp = null, file = '', warming = false, scratch = null;
const pieces = (n, f) => { for (let o = 0; o < n; o += PIECE) f(o, Math.min(PIECE, n - o)); };
// All of buf at `at`, or a throw. An engine whose handles refuse shared memory goes through one PIECE of its own.
function move(buf, at) {
  let n;
  if (!scratch) {
    try { n = tmp ? handle.write(buf, { at }) : handle.read(buf, { at }); }
    catch (e) { if (e.name !== 'TypeError') throw e; scratch = new Uint8Array(PIECE); }
  }
  if (scratch) {
    const s = scratch.subarray(0, buf.length);
    if (tmp) { s.set(buf); n = handle.write(s, { at }); } else { n = handle.read(s, { at }); buf.set(s); }
  }
  if (n !== buf.length) throw Error(`short ${tmp ? 'write' : 'read'}: ${n} of ${buf.length} bytes at ${at}`);
}
// While the module compiles, the file goes through the system's page cache: the restore then reads it from there. It costs one PIECE here.
async function warm(size) {
  const b = new Uint8Array(PIECE);
  warming = true;
  for (let at = 0; warming && at < size; at += PIECE) { handle.read(b, { at }); await new Promise(r => setTimeout(r)); }
}
const ops = {
  async load(m) {
    handle = await (await dir.getFileHandle(m.file)).createSyncAccessHandle({ mode: 'read-only' });
    const size = handle.getSize();
    warm(size).catch(() => {});
    return size;
  },
  async save(m) {                       // the room is claimed here, before the game stops: a full disk costs no pause
    file = m.file;
    tmp = await dir.getFileHandle(file + '.tmp', { create: true });
    handle = await tmp.createSyncAccessHandle();
    handle.truncate(m.size);
  },
  run({ memory, ring }) {
    const r = new Int32Array(ring);
    warming = false;
    try {
      for (let tail = 0; ;) {
        Atomics.wait(r, HEAD, tail);
        for (const head = Atomics.load(r, HEAD); tail !== head;) {
          const e = ENTRIES + 3 * (tail % RING), ptr = r[e] >>> 0, n = r[e + 1], at = r[e + 2] >>> 0;
          if (!n) return;
          pieces(n, (o, k) => { move(new Uint8Array(memory.buffer, ptr + o, k), at + o); Atomics.add(r, BYTES, k); });
          Atomics.store(r, TAIL, ++tail);
        }
      }
    } catch (e) { Atomics.store(r, FAILED, 1); throw e; }
    finally { if (!tmp) { handle.close(); handle = null; } }       // a restore is over here
  },
  end(m) {
    if (m.stage) pieces(m.stage.length, (o, k) => move(m.stage.subarray(o, o + k), m.stageAt + o));
    move(m.hash, 32);
    handle.truncate(m.size);
    if (m.flush) handle.flush();
    handle.close(); handle = null;
  },
  async commit() { await tmp.move(dir, file); tmp = null; },
  abort() { return drop(); },
};
async function drop() {
  warming = false;
  try { handle?.close(); } catch {}
  handle = null;
  if (tmp) await dir.removeEntry(file + '.tmp').catch(() => {});
  tmp = null;
}
onmessage = async ({ data }) => {
  try {
    dir ||= await (await navigator.storage.getDirectory()).getDirectoryHandle('snap', { create: true });
    postMessage({ value: await ops[data.op](data) });
  } catch (e) {
    await drop();
    postMessage({ error: e.name || 'Error', message: e.message });
  }
};
