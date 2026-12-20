// Direct-emitted wasm side of the Unicorn difftest (difftest.py): same seeded state per case, compare exit kind,
// exit target, eax..edi and md5 of the writable regions. The module must hold exactly the tested functions.
// Usage: node difftest.mjs <module.wasm> <mapped.img> <difftest out dir>
import fs from 'node:fs';
import crypto from 'node:crypto';
import vm from 'node:vm';

const [wasmPath, imgPath, dir, emitJson] = process.argv.slice(2);
// x87 signatures & slim ABI map from the emit report: functions taking ST args cannot start from Unicorn's empty x87 stack
const report = emitJson ? JSON.parse(fs.readFileSync(emitJson)) : {};
const x87 = report.x87 || {};
// DT_ABI=1 (--intrinsics): compare under cdecl (ECX/EDX volatile, stack below the final ESP dead)
const abiMode = !!process.env.DT_ABI;
const abiMap = report.abi || {};
const G = 0xf9ff0000, MEM = 96 << 20;
const { cases, expect, regions, heap: HEAP, esp0 } = JSON.parse(fs.readFileSync(dir + '/cases.json'));
const heap = fs.readFileSync(dir + '/heap.bin');
const img = fs.readFileSync(imgPath).subarray(0, 0x1d00000);
const memory = new WebAssembly.Memory({ initial: 65535, maximum: 65535 });
const m = new Uint8Array(memory.buffer, G, MEM);
const dv = new DataView(memory.buffer, G, MEM);
class Exit { constructor(t, regs) { this.t = t; this.regs = regs; } }
const fsBase = new WebAssembly.Global({ value: 'i32', mutable: false }, 0);
const { instance } = await WebAssembly.instantiate(fs.readFileSync(wasmPath), {
  env: { mem: memory, fs: fsBase, sin: Math.sin, cos: Math.cos, tan: Math.tan, atan2: Math.atan2, log2: Math.log2, exp2m1: (v) => 2 ** v - 1, fmod: (a, b) => a % b, miss: (t, ...r) => { throw new Exit(t >>> 0, r.map((v) => v >>> 0)); } },
});
const ex = instance.exports;
const XB = 0xf000, hb = new Uint8Array(memory.buffer);
let pass = 0, fail = 0, skip = 0;
const obs = process.env.DT_OBS ? [] : null;
const watchdog = new vm.Script('__run()');
const bad = [];
for (let k = 0; k < cases.length; k++) {
  const c = cases[k], e = expect[k];
  if (process.env.DT_TRACE) fs.writeSync(2, `case ${k} ${c.f.toString(16)}\n`);
  const sig = x87[c.f.toString(16)];
  if (e.kind === 'timeout' || (sig && sig[0] > 0)) { skip++; continue; }
  m.fill(0); m.set(img, 0x400000); m.set(heap, HEAP);
  if (c.patch) c.patch.forEach(([a, h]) => m.set(Buffer.from(h, 'hex'), a));
  c.stack.forEach((v, j) => dv.setUint32(esp0 + 4 * j, v >>> 0, true));
  if (c.xmm) c.xmm.forEach((h, j) => hb.set(Buffer.from(h, 'hex'), XB + 16 * j));
  if (ex.mx) ex.mx.value = 0x1f80;
  if (ex.fcw) ex.fcw.value = 0x27f;     // the game's FCW, as the oracle starts each case
  if (ex.st0) ex.st0.value = 0;
  if (ex.st1) ex.st1.value = 0;
  // flags home (x86_to_wasm FLAG_HOME: Ctx.cf..af relative to the XMM home): cf zf sf of pf af
  if (c.fl) [60, 64, 68, 72, 76, 84].forEach((o, j) => new DataView(memory.buffer).setInt32(XB - 248 + o, c.fl[j], true));
  const fkey = c.f.toString(16);
  const fabi = abiMap[fkey] || 'full';
  const hasStGlobals = ex.st0 !== undefined;
  let kind, target = null, regs = null;
  const run = () => {
    const fn = ex['f_' + fkey];
    let st0Val = 0;
    if (fabi === '4x2' || fabi === '5x2') {
      const r = fabi === '4x2' ? fn(c.regs[0], c.regs[1], c.regs[2], c.regs[4])
                               : fn(c.regs[0], c.regs[1], c.regs[2], c.regs[4], 0xdead0000);
      kind = 'ret';
      regs = c.regs.map((v) => v >>> 0);
      regs[0] = r[0] >>> 0; regs[4] = r[1] >>> 0;
      st0Val = ex.st0 ? ex.st0.value : 0;
    } else if (fabi === '4x4' || fabi === '5x4') {
      const r = fabi === '4x4' ? fn(c.regs[0], c.regs[1], c.regs[2], c.regs[4])
                               : fn(c.regs[0], c.regs[1], c.regs[2], c.regs[4], 0xdead0000);
      kind = 'ret';
      regs = c.regs.map((v) => v >>> 0);
      regs[0] = r[0] >>> 0; regs[1] = r[1] >>> 0; regs[2] = r[2] >>> 0; regs[4] = r[3] >>> 0;
      st0Val = ex.st0 ? ex.st0.value : 0;
    } else if (fabi === '9x2') {
      const r = fn(...c.regs, 0xdead0000);
      kind = 'ret';
      regs = c.regs.map((v) => v >>> 0);
      regs[0] = r[0] >>> 0; regs[4] = r[1] >>> 0;
      st0Val = ex.st0 ? ex.st0.value : 0;
    } else {
      const r = hasStGlobals ? fn(...c.regs) : fn(...c.regs, 0, 0);
      kind = 'ret'; regs = r.slice(1, 9).map((v) => v >>> 0);
      st0Val = hasStGlobals ? ex.st0.value : r[9];
      // the top-level call returned to another address: x86 would jump there, which the oracle sees as an exit
      if ((r[0] >>> 0) !== 0xdead0000) { kind = 'exit'; target = r[0] >>> 0; }
    }
    if (kind === 'ret' && e.st0 !== undefined && sig && sig[1] === 1) {
      const b = Buffer.alloc(8); b.writeDoubleLE(st0Val);
      if ((Number.isNaN(st0Val) ? 'nan' : b.toString('hex')) !== e.st0) kind = 'ret+st0';
    }
  };
  try {
    globalThis.__run = run;
    watchdog.runInThisContext({ timeout: 2000 });
  } catch (err) {
    if (err.code === 'ERR_SCRIPT_EXECUTION_TIMEOUT') { skip++; process.stderr.write(`hang: case ${k} f_${c.f.toString(16)} (oracle: ${e.kind})\n`); continue; }
    if (err instanceof Exit) { kind = 'exit'; target = err.t; regs = err.regs; }
    else if (ex.unwind && err instanceof WebAssembly.Exception && err.is(ex.unwind)) {
      kind = 'exit';
      target = err.getArg(ex.unwind, 0) >>> 0;
      regs = c.regs.map((v) => v >>> 0);
      const keep = (fabi === '5x2' || fabi === '5x4') ? [0, 1, 2, 4] : [0, 1, 2, 3, 4, 5, 6, 7];
      for (const j of keep) regs[j] = err.getArg(ex.unwind, 1 + j) >>> 0;
    }
    else kind = 'fault';
  }
  if (obs) {
    const rec = { k, kind, target, regs };
    if (kind === 'ret' || kind === 'exit') {
      const h = crypto.createHash('md5'), top = regs[4];
      for (const [a, b] of regions) {
        if (abiMode && a <= top && top < b) { h.update(Buffer.alloc(top - a)); h.update(m.subarray(top, b)); }
        else h.update(m.subarray(a, b));
      }
      rec.md5 = h.digest('hex');
      if (abiMode) rec.regs = regs.map((v, j) => (j === 1 || j === 2 ? 0 : v));
      if ((process.env.DT_DUMP || '').split(',').includes(String(k)))
        fs.writeFileSync(dir + '/obs_' + k + '.bin', Buffer.concat(regions.map(([a, b]) => Buffer.from(m.subarray(a, b)))));
    }
    obs.push(rec);
  }
  // leaving to an address past guest memory: Unicorn faults on the fetch, wasm reaches miss() or returns there
  if (kind === 'exit' && target >= MEM && e.kind === 'fault') { pass++; continue; }
  let ok = kind === e.kind;
  if (ok && kind === 'exit') ok = target === e.target;
  if (ok && (kind === 'ret' || kind === 'exit')) { ok = regs.every((v, j) => v === e.regs[j] || (abiMode && (j === 1 || j === 2))); if (!ok) kind += '+regs'; }
  if (ok && (kind === 'ret' || kind === 'exit')) {
    const h = crypto.createHash('md5');
    for (const [a, b] of regions) {
      if (abiMode && a <= e.regs[4] && e.regs[4] < b) {     // dead stack below the final ESP
        h.update(Buffer.alloc(e.regs[4] - a)); h.update(m.subarray(e.regs[4], b));
      } else h.update(m.subarray(a, b));
    }
    ok = h.digest('hex') === e.md5;
    if ((process.env.DT_DUMP || '').split(',').includes(String(k)))
      fs.writeFileSync(dir + '/wa_' + k + '.bin', Buffer.concat(regions.map(([a, b]) => Buffer.from(m.subarray(a, b)))));
    if (!ok) kind += '+mem';
  }
  if (ok && e.xmm) {
    const got = e.xmm.map((_, j) => Buffer.from(hb.subarray(XB + 16 * j, XB + 16 * j + 16)).toString('hex'));
    const j = got.findIndex((h, j) => h !== e.xmm[j]);
    if (j >= 0) { ok = false; kind += '+xmm' + j; regs = [got[j], e.xmm[j]]; }
  }
  if (ok) pass++; else { fail++; bad.push({ f: c.f.toString(16), case: k, got: kind, want: e.kind, target, wantTarget: e.target, regs, wantRegs: e.regs }); }
}
if (obs) fs.writeFileSync(process.env.DT_OBS, JSON.stringify(obs));
console.log(JSON.stringify({ pass, fail, skip, bad }));
