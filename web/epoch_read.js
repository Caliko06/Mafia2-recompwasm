'use strict';
// How a commit of the epoch log lies on disk (web/epoch_worker.js writes it), and how it becomes the .rnsnap stream host/snap.c reads.
// u32 words {magic, version, seq, guest pages listed, host length, present, savedAt (f64), key bytes, sum, header bytes, guest pages,
// hash of a zero page (u64), record bytes, words of
// the GPU store's index}, then SnapHdr + Ctx, the key, page numbers, slots, hashes, that index (its mark, then web/gpu.js openOwnStore's words), and the host
// blob deflated, with its length in the last word but one. The blob is one stream: an object that grows moves all behind it, so as pages 22 of its 26 MB were new each time; deflated it is 2 MB.
const PAGE = 4096, META = 12 << 20, MAGIC = 0x4b504552, W = 16;
const EPOCH_ROOM = 1 << 30, EPOCH_SPARE = 600 << 20;     // the log's size after minutes of play | what a save and the GPU store may still need
const sum = u => { let h = 2166136261; for (let i = 0; i < u.length; i++) h = Math.imul(h ^ u[i], 16777619); return h >>> 0; };
function readCommit(h, at) {
  const w0 = new Uint32Array(W);
  if (h.read(w0, { at: at * META }) !== W * 4 || w0[0] !== MAGIC || w0[1] !== 2 || w0[14] > META || w0[14] & 7) return null;
  const buf = new ArrayBuffer(w0[14]), w = new Uint32Array(buf);
  if (h.read(new Uint8Array(buf), { at: at * META }) !== buf.byteLength) return null;
  const want = w[9]; w[9] = 0; if (sum(w) !== want) return null;
  const n = w[3], hostLen = w[4], tot = n, z = w[w.length - 2], H = (w[10] + 7) & ~7, kl = (w[8] + 7) & ~7, o = 64 + H + kl, q = o + ((tot * 8 + 7) & ~7) + tot * 8;
  return { at, seq: w[2], n, hostLen, z: new Uint8Array(buf, buf.byteLength - 8 - (z + 7 & ~7), z), present: w[5], savedAt: new Float64Array(buf, 24, 1)[0], guestPages: w[11], zero: new BigUint64Array(buf, 48, 1)[0],
    head: new Uint8Array(buf, 64, w[10]), key: new TextDecoder().decode(new Uint8Array(buf, 64 + H, w[8])),
    idx: new Uint32Array(buf, o, tot), slot: new Uint32Array(buf, o + tot * 4, tot), hash: new BigUint64Array(buf, o + ((tot * 8 + 7) & ~7), tot),
    mark: w[15] ? w[q >> 2] : 0, own: new Uint32Array(buf, q + 4 * (w[15] > 0), Math.max(0, w[15] - 1)) };
}
const inflate = async c => { const b = new Uint8Array(await new Response(new Blob([c.z]).stream().pipeThrough(new DecompressionStream('deflate-raw'))).arrayBuffer()); if (b.length !== c.hostLen) throw Error('epoch log: host state'); return b; };
// The commit as one file (host: inflate(c)): read(dst, at) fills dst like a file handle. Every page is checked against its hash before the game sees it.
function commitStream(pages, c, module, host) {
  const N = 1024, memory = new WebAssembly.Memory({ initial: 2 + Math.ceil(N * (PAGE + 8) / 65536), maximum: 65536, shared: true }), x = new WebAssembly.Instance(module, { env: { memory } }).exports;
  const P0 = 65536, H0 = P0 + N * PAGE, box = new Uint8Array(memory.buffer, P0, N * PAGE), want = new BigUint64Array(memory.buffer, H0, N), tmp = new Uint8Array(N * PAGE);
  const k = []; for (let i = 0; i < c.n; i++) if (c.hash[i] !== c.zero) k.push(i);              // a page not in a run is zero
  const runs = []; for (const i of k) { const l = runs.length; if (l && runs[l - 2] + runs[l - 1] * PAGE === c.idx[i] * PAGE) runs[l - 1]++; else runs.push(c.idx[i] * PAGE, 1); }
  const head = new Uint8Array(c.head.length + runs.length * 4); head.set(c.head); head.set(new Uint8Array(new Uint32Array(runs).buffer), c.head.length);
  const hw = new Uint32Array(head.buffer, 0, 12); hw[5] = runs.length / 2; hw[6] = k.length; hw[7] = c.hostLen; hw[8] = hw[9] = 0;   // hash 0: checked here
  const body = head.length, guest = k.length * PAGE, size = body + guest + c.hostLen; let have = -1, cnt = 0;
  function fill(j) {                                                                            // pages j.. of the stream into box
    have = j; cnt = Math.min(N, k.length - j);
    for (let a = 0; a < cnt;) {
      let b = a + 1; while (b < cnt && c.slot[k[j + b]] === c.slot[k[j + a]] + (b - a)) b++;
      const t = tmp.subarray(0, (b - a) * PAGE); if (pages.read(t, { at: c.slot[k[j + a]] * PAGE }) !== t.length) throw Error('epoch log: short read');
      box.set(t, a * PAGE); a = b;
    }
    for (let a = 0; a < cnt; a++) want[a] = c.hash[k[j + a]];
    const bad = x.verify(P0, cnt, H0); if (bad !== cnt) throw Error(`epoch log: page ${c.idx[k[j + bad]].toString(16)} is not what was written`);
  }
  return { size, runs: runs.length / 2, read(dst, { at }) {
    let done = 0;
    if (at < body) { const m = Math.min(dst.length, body - at); dst.set(head.subarray(at, at + m)); done = m; }
    while (done < dst.length) {
      const o = at + done - body;
      if (o >= guest) { const m = Math.min(dst.length - done, c.hostLen - (o - guest)); if (m > 0) { dst.set(host.subarray(o - guest, o - guest + m), done); done += m; } break; }
      const j = Math.floor(o / PAGE);
      if (have < 0 || j < have || j >= have + cnt) fill(j);
      const from = o - have * PAGE, m = Math.min(dst.length - done, cnt * PAGE - from); if (m <= 0) break;
      dst.set(box.subarray(from, from + m), done); done += m;
    }
    return done;
  } };
}
// Four commits are kept and a new one arrives (c: newest first): which gives way. The newest always stays. The oldest leaves at ten minutes, when the
// third is at least a minute old and takes its place; the third is renewed every two minutes; else it is the second.
const victim = (c, now, age = i => now - c[i].savedAt) => age(3) >= 600000 && age(2) >= 60000 ? 3 : age(2) >= 120000 ? 2 : 1;
