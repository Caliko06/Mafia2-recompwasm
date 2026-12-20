// Runs the hybrid module (x2w/hybrid.py) on the oracle's cases: every function entered at f_<va> with the Ctx ABI,
// compared like difftest.mjs (exit kind and target, eax..edi, md5 of the writable regions, xmm0..7, ST0 result).
// Usage: node hybrid_run.mjs <out dir> <mapped.img>
import fs from 'node:fs';
import crypto from 'node:crypto';
import path from 'node:path';

const [dir, imgPath] = process.argv.slice(2);
const G = 0xf9ff0000, MEM = 96 << 20;
const { default: factory } = await import(path.resolve(dir, 'hybrid.mjs'));
const M = await factory();
const ex = M.wasmExports || M.asm;
const hb = M.HEAPU8, buf = hb.buffer;
const m = new Uint8Array(buf, G, MEM), dv = new DataView(buf);
const { cases, expect, regions, heap: HEAP, esp0 } = JSON.parse(fs.readFileSync(dir + '/cases.json'));
const emit = JSON.parse(fs.readFileSync(dir + '/emit.json'));
const heap = fs.readFileSync(dir + '/heap.bin');
const img = fs.readFileSync(imgPath).subarray(0, 0x1d00000);
const ctx = ex.harness_ctx();
const C = { r: 0, mem: 32, memsz: 36, ret: 40, halt: 44, fs: 56, fcw: 92, fsw: 96, ftop: 100, ftag: 104, st: 112, xmm: 248 };
let pass = 0, fail = 0, skip = 0;
const bad = [], t0 = process.hrtime.bigint();
for (let k = 0; k < cases.length; k++) {
  const c = cases[k], e = expect[k];
  const sig = emit.x87[c.f.toString(16)];
  if (e.kind === 'timeout' || (sig && sig[0] > 0)) { skip++; continue; }
  m.fill(0); m.set(img, 0x400000); m.set(heap, HEAP);
  c.stack.forEach((v, j) => dv.setUint32(G + esp0 + 4 * j, v >>> 0, true));
  hb.fill(0, ctx, ctx + 384);
  ex.harness_ctx(); // resets rn_mxcsr = 0x1f80 between cases
  c.regs.forEach((v, j) => dv.setUint32(ctx + 4 * j, v >>> 0, true));
  dv.setUint32(ctx + C.mem, G, true); dv.setUint32(ctx + C.memsz, MEM, true); dv.setUint32(ctx + C.fcw, 0x27f, true);
  if (c.fl) [60, 64, 68, 72, 76, 84].forEach((o, j) => dv.setInt32(ctx + o, c.fl[j], true));
  c.xmm.forEach((h, j) => hb.set(Buffer.from(h, 'hex'), ctx + C.xmm + 16 * j));
  let kind, target = null;
  try {
    ex['f_' + c.f.toString(16)](ctx);
    const halt = dv.getUint32(ctx + C.halt, true);
    if (halt) {
      kind = 'fault';
    } else {
      kind = 'ret';
      const ret = dv.getUint32(ctx + C.ret, true);
      if (ret !== 0xdead0000) { kind = 'exit'; target = ret; }
    }
  } catch (err) {
    if (err && err.x2wExit !== undefined) { kind = 'exit'; target = err.x2wExit; } else kind = 'fault';
  }
  const regs = [...Array(8)].map((_, j) => dv.getUint32(ctx + 4 * j, true));
  if (kind === 'exit' && target >= MEM && e.kind === 'fault') { pass++; continue; }
  let ok = kind === e.kind;
  if (ok && kind === 'exit') ok = target === e.target;
  if (ok && e.regs) { ok = regs.every((v, j) => v === e.regs[j]); if (!ok) kind += '+regs'; }
  if (ok && e.md5) {
    const h = crypto.createHash('md5');
    for (const [a, b] of regions) h.update(m.subarray(a, b));
    ok = h.digest('hex') === e.md5;
    if ((process.env.DT_DUMP || '').split(',').includes(String(k)))
      fs.writeFileSync(dir + '/wa_' + k + '.bin', Buffer.concat(regions.map(([a, b]) => Buffer.from(m.subarray(a, b)))));
    if (!ok) kind += '+mem';
  }
  if (ok && e.xmm) {
    const got = e.xmm.map((_, j) => Buffer.from(hb.subarray(ctx + C.xmm + 16 * j, ctx + C.xmm + 16 * j + 16)).toString('hex'));
    const j = got.findIndex((x, j) => x !== e.xmm[j]);
    if (j >= 0) { ok = false; kind += '+xmm' + j; }
  }
  if (ok && e.st0 !== undefined && sig && sig[1] === 1) {
    const top = dv.getUint32(ctx + C.ftop, true);
    const v = dv.getFloat64(ctx + C.st + 8 * top, true);
    const hx = Number.isNaN(v) ? 'nan' : Buffer.from(hb.subarray(ctx + C.st + 8 * top, ctx + C.st + 8 * top + 8)).toString('hex');
    if (top !== 7 || hx !== e.st0) { ok = false; kind += '+st0'; }
  }
  if (ok) pass++; else { fail++; bad.push({ f: c.f.toString(16), case: k, got: kind, want: e.kind, target, wantTarget: e.target, regs, wantRegs: e.regs }); }
}
const secs = Number(process.hrtime.bigint() - t0) / 1e9;
console.log(JSON.stringify({ pass, fail, skip, secs: +secs.toFixed(2), bad: bad.slice(0, 20) }));
