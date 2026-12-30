'use strict';
// Are the game's two heaps whole? The same look as host/heap_check.inc (addresses and evidence there), for a worker beside the running game.
// u: the memory as u32, g: where the guest's address 0 lies in it, lo and hi: the host heap. null, or the first block whose neighbour
// disagrees. Damage never heals, so whole now means whole at every moment before now.
// The game writes while this reads: heapFault only believes the same fault at the same block, unchanged, in six looks over 100 ms.
function heapWalk(u, g, lo, hi) {
  const r = a => u[g + a >>> 2] >>> 0, end = u.length * 4 - g, bad = (heap, at, prev, why) => ({ heap, at, prev, why });
  let n = 0;
  if (r(0x1ad1b6c) === 0x58585858) {                                       // malloc_state's magic: this is the executable we know
    const top = r(0x1ad1b60);
    for (let seg = 0x1ad1d04, k = 0; seg && top && k < 4096; k++, seg = r(seg + 8)) {
      if (seg & 3 || seg > end - 16) return bad('dl', seg, 0, 'segment list');
      let p = r(seg), prev = 0; const e = p + r(seg + 4);
      if (p & 7 || e > end) return bad('dl', seg, 0, 'segment');
      while (p + 8 <= e && p !== top) {
        const h = r(p + 4), s = (h & ~7) >>> 0, q = p + s; if (h === 7) break;
        if (s < 16 || q + 8 > e) return bad('dl', p, prev, 'size');
        if ((h >> 1 & 1) !== (r(q + 4) & 1)) return bad('dl', p, prev, 'the next block disagrees');
        if (!(h & 2) && r(q) !== s) return bad('dl', p, prev, 'free size');
        prev = p; p = q; n++;
      }
    }
  }
  let m = 0;
  for (let p = lo, prev = 0; p < hi; m++) {
    const s = (r(p) & ~1) >>> 0;
    if (s < 32 || s & 15 || s > hi - p) return bad('host', p, prev, 'size');
    if (prev && r(p + 4) !== p - prev) return bad('host', p, prev, 'size of the block before');
    prev = p; p += s;
  }
  heapWalk.blocks = [n, m];
  return null;
}
function heapFault(u, g, lo, hiAt) {
  const look = () => heapWalk(u, g, lo, u[hiAt >>> 2] >>> 0), words = f => { const at = g + f.at >>> 2; return Array.from(u.subarray(Math.max(0, at - 16), at + 16), x => x.toString(16).padStart(8, '0')).join(' '); };
  const f = look(); if (!f) return null;
  const was = words(f), still = new Int32Array(new SharedArrayBuffer(4));
  for (let k = 0; k < 5; k++) { Atomics.wait(still, 0, 0, 20); const h = look(); if (!h || h.at !== f.at || h.why !== f.why || words(h) !== was) return null; }
  return { ...f, words: was };
}
