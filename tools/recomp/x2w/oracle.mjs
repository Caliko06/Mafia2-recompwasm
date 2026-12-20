// V8 replay. Normal code and the full-ABI RET observer must independently match Unicorn.
import fs from 'node:fs';
import vm from 'node:vm';
import readline from 'node:readline';
import path from 'node:path';

const dir = process.argv[2];
const prefix = process.argv[3] ?? '';
const read = name => fs.readFileSync(path.join(dir, name));
const json = name => JSON.parse(read(name + '.json'));
const { start, base, size, ret } = json('config');
const seeds = read('seeds'), image = read('img');
const XB = 0xf000, SNAP = XB + 128;
const flagBits = [1, 64, 128, 2048, 4, 16];
const gprs = 'eax ecx edx ebx esp ebp esi edi'.split(' ');
const watchdog = new vm.Script('invoke()');

async function load(mode) {
  const report = json(mode);
  const bytes = read(mode + '.wasm');
  if (!WebAssembly.validate(bytes)) throw Error('Invalid ' + mode);
  const mem = new WebAssembly.Memory({ initial: 65535, maximum: 65535 });
  const buffer = Buffer.from(mem.buffer);
  image.copy(buffer, start);
  const env = { mem, fs: 0, sin: Math.sin, cos: Math.cos, tan: Math.tan,
    atan2: Math.atan2, log2: Math.log2, exp2m1: v => 2 ** v - 1, fmod: (a,b) => a % b,
    miss: t => { throw Error('miss ' + (t >>> 0).toString(16)); } };
  const { instance, module } = await WebAssembly.instantiate(bytes, { env });
  if (!image.equals(buffer.subarray(start, start + image.length))) {
    const first = image.findIndex((v,i) => v !== buffer[start+i]);
    throw Error('PE overlaps module data at ' + (start + first).toString(16));
  }
  return { mode, report, buffer, ex: instance.exports, module };
}

function compare({mode, report, buffer: b, ex}, c, seed, expected) {
  const diff = {};
  function check(key, want, got) {
    if (want !== got) diff[key] = [want, got];
  }
  seed.copy(b, base);
  Buffer.from(c.xmm, 'hex').copy(b, XB);
  b.writeUInt32LE(0, XB - 256 + 96);
  b.fill(0xcc, SNAP, SNAP + 96);
  flagBits.forEach((bit, i) => b.writeUInt32LE(+(!!(c.fl & bit)), XB - 256 + [60,64,68,72,76,84][i]));
  ex.fcw.value = c.cw;
  ex.mx.value = c.mx;
  ex.st0.value = ex.st1.value = 0;
  const abi = report.abi[c.f] ?? 'full', fn = ex['f_' + c.f];
  const args = abi.startsWith('4') || abi.startsWith('5') ? [0,1,2,4].map(i => c.regs[i]) : [...c.regs];
  if (abi.startsWith('5') || abi.startsWith('9')) args.push(ret);

  let r;
  try {
    r = fn(...args);
  } catch (e) {
    if (c.trap && e instanceof WebAssembly.RuntimeError &&
        (e.message === 'unreachable' || (['DIV', 'IDIV'].includes(c.trap) && /divide by zero|divide result unrepresentable/.test(e.message))))
      return {};
    return {trap: e.message ?? String(e), frames: [...String(e.stack).matchAll(/wasm-function\[(\d+)\]/g)].map(m => +m[1])};
  }
  if (c.trap) return {trap: 'expected ' + c.trap + ', returned'};
  const g = [...c.regs];
  if (abi === 'full') check('ret', ret, r.shift() >>> 0);
  const outputs = abi === 'full' ? [0,1,2,3,4,5,6,7] : abi.endsWith('2') ? [0,4] : [0,1,2,4];
  outputs.forEach((j,i) => g[j] = r[i] >>> 0);
  g.forEach((v,i) => check(gprs[i], c.g[i], v));
  for (let j = 0; j < 8; ++j)
    check('xmm' + j, c.x.slice(j*32, j*32+32), b.toString('hex', XB+j*16, XB+j*16+16));
  const actual = b.subarray(base, base + size);
  if (!expected.equals(actual)) {
    let j = 0;
    while (actual[j] === expected[j]) ++j;
    check('mem@' + (base+j).toString(16), expected.toString('hex',j,j+8), actual.toString('hex',j,j+8));
  }
  const observe = mode === 'observe';
  const depth = observe ? b.readUInt32LE(SNAP + 28) : (report.x87[c.f]?.[1] ?? 0);
  if (observe) {
    const flags = flagBits.reduce((v, bit, i) => v | (b.readUInt32LE(SNAP+4*i) * bit), 0);
    check('eflags/' + c.mask.toString(16), c.flags, flags & c.mask);
    check('sw/' + c.smask.toString(16), c.sw, b.readUInt32LE(SNAP+24) & c.smask);
  }
  check('depth', c.st.length, depth);
  check('top', c.top, -depth & 7);
  for (const [j, want] of c.st) {
    const v = observe ? b.readDoubleLE(SNAP + 32 + 8*j) : j === 0 ? ex.st0.value : undefined;
    const tmp = Buffer.alloc(8);
    tmp.writeDoubleLE(v);
    check('st' + j, want, Number.isNaN(v) ? 'nan' : tmp.toString('hex'));
  }
  return diff;
}

const modules = [await load('normal'), await load('observe')];
const order = json('order');
const seen = new Set(), observed = new Set(), bad = [], gaps = [], passed = new Set();
const results = {v8: process.versions.v8, cases: 0, snapshots: 0, classes: {}, unavailable: {}};
const expected = Buffer.alloc(size);
function replay(c) {
  seen.add(c.f);
  results.cases++;
  for (const k of c.classes) results.classes[k] = (results.classes[k] ?? 0) + 1;
  const seed = seeds.subarray(c.k*size, (c.k+1)*size);
  seed.copy(expected);
  for (const [off, hex] of c.delta) Buffer.from(hex, 'hex').copy(expected, off);
  const errors = {}, skipped = {};
  for (const m of modules) {
    const why = m.report.unsupported[c.f];
    if (why) {
      results.unavailable[why[0]] = (results.unavailable[why[0]] ?? 0) + 1;
      skipped[m.mode] = why;
      continue;
    }
    if (m.mode === 'observe') {
      results.snapshots++;
      observed.add(c.f);
    }
    const diff = compare(m, c, seed, expected);
    // The standalone emitter puts an unreachable body at every C fallback.
    // Only classify a trap as a gap when its actual top frame is such a stub.
    if (diff.frames?.length && diff.trap === 'unreachable') {
      const va = order[diff.frames[0] - WebAssembly.Module.imports(m.module).filter(i => i.kind === 'function').length];
      if (m.report.unsupported[va]) {
        skipped[m.mode] = [va, ...m.report.unsupported[va]];
        continue;
      }
    }
    if (Object.keys(diff).length) errors[m.mode] = diff;
  }
  const id = {f:c.f, k:c.k, micro:c.micro, trace:c.trace};
  if (Object.keys(errors).length) bad.push({...id, ...errors});
  else if (Object.keys(skipped).length) gaps.push({...id, ...skipped});
  else passed.add(c.f);
}

// Amortize watchdog setup. On timeout the run fails and reports the exact case.
let batch = [], current;
function flush() {
  globalThis.invoke = () => {
    for (current of batch) replay(current);
  };
  try {
    watchdog.runInThisContext({timeout: 5000});
  } catch (e) {
    console.error('replay failed', current?.f, current?.k);
    throw e;
  }
  batch = [];
}
for await (const line of readline.createInterface({input: fs.createReadStream(path.join(dir,prefix+'cases.jsonl'))})) {
  batch.push(JSON.parse(line));
  if (batch.length === 256) flush();
}
flush();
for (const m of modules)
  if (!image.equals(m.buffer.subarray(start, start + image.length))) throw Error('PE mutated during ' + m.mode);
Object.assign(results, {functions: seen.size, observedFunctions: observed.size, failed: bad.length, gaps: gaps.length, passed: results.cases - gaps.length - bad.length, functionsWithPass: passed.size});
for (const [name, data] of Object.entries({gaps, bad, results}))
  fs.writeFileSync(path.join(dir, prefix+name+'.json'), JSON.stringify(data, null, 2));
console.log(path.basename(dir), prefix, results);
if (bad.length || !passed.size) process.exitCode = 1;
