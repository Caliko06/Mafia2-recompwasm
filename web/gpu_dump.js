'use strict';
// Opt-in packet recorder for the web build (enabled only via ?gpudump=<http://127.0.0.1:port/gpk>).
// Serializes each mailbox slot in exact host/gpu.c:912-924 .gpk format ("GPK:" ABI 10 header + 5
// 256-byte-aligned arenas [cmd, vtx, idx, uni, blob]) and streams chunks via HTTP POST with bounded
// in-flight backpressure so multi-hundred-MB captures never OOM the worker.
function createGpuDumper(url) {
  const MAGIC = (0x304b5047 + (10 << 24)) >>> 0; // "GPK:" (ABI 10)
  let stopped = false;
  let chunks = [];
  let queuedBytes = 0;
  let inFlight = Promise.resolve();
  let inFlightCount = 0;

  function pad256(n) { return (256 - (n & 255)) & 255; }

  function flushNow() {
    if (!chunks.length) return null;
    const total = queuedBytes;
    const payload = chunks.length === 1 ? chunks[0] : new Uint8Array(total);
    if (chunks.length > 1) {
      let off = 0;
      for (const c of chunks) { payload.set(c, off); off += c.byteLength; }
    }
    chunks = [];
    queuedBytes = 0;
    inFlightCount++;
    const p = inFlight.then(async () => {
      try {
        const res = await fetch(url, { method: 'POST', body: payload });
        if (!res.ok || res.headers.get('x-dump-stop') === '1') stopped = true;
      } catch {
        stopped = true;
      } finally {
        inFlightCount--;
      }
    });
    inFlight = p;
    return p;
  }

  return async function onRawPacket(u8, h, s, wasPresent) {
    if (stopped) return;
    const offs = [h[s] >>> 0, h[s + 2] >>> 0, h[s + 4] >>> 0, h[s + 6] >>> 0, h[s + 8] >>> 0];
    const lens = [(h[s + 1] >>> 0) * 4, h[s + 3] >>> 0, h[s + 5] >>> 0, h[s + 7] >>> 0, h[s + 9] >>> 0];
    let total = 32;
    for (let k = 0; k < 5; k++) total += lens[k] + pad256(lens[k]);
    const buf = new Uint8Array(total);
    const hdr = new Uint32Array(buf.buffer, 0, 8);
    hdr[0] = MAGIC;
    hdr[1] = wasPresent ? 1 : 0;
    hdr[2] = lens[0];
    hdr[3] = lens[1];
    hdr[4] = lens[2];
    hdr[5] = lens[3];
    hdr[6] = lens[4];
    hdr[7] = 0;
    let o = 32;
    for (let k = 0; k < 5; k++) {
      const n = lens[k];
      if (n) buf.set(u8.subarray(offs[k], offs[k] + n), o);
      o += n + pad256(n);
    }
    chunks.push(buf);
    queuedBytes += total;
    if (wasPresent || queuedBytes >= (4 << 20)) {
      const p = flushNow();
      // Keep at most 2 HTTP POSTs in flight so worker memory stays bounded.
      if (inFlightCount >= 2 && p) await p;
    }
  };
}
globalThis.createGpuDumper = createGpuDumper;
