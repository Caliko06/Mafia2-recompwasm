// V8 bench of a direct-emitted module (tools/recomp/x86_to_wasm.py emit --bench): the same workloads, memory layout and
// FNV checksum as tools/wasm_budget/codegen/bench.c, so its output line compares 1:1 with the emcc builds.
// Usage: node x86_to_wasm_bench.mjs <module.wasm> <mapped mafia2.exe image> [iterations] [guest base hex, x2w_rs --base]
import fs from 'node:fs';

const [wasmPath, imgPath, itArg, gArg] = process.argv.slice(2);
const it = +(itArg || 20000);
const G = parseInt(gArg || 'f9ff0000', 16) >>> 0, MEM = 96 << 20;
const memory = new WebAssembly.Memory({ initial: 65535, maximum: 65535 });
const m = new Uint8Array(memory.buffer, G, MEM);
const img = fs.readFileSync(imgPath);
m.set(img.subarray(0, Math.min(img.length, 0x1d00000)), 0x400000);
const s = 0x3000000, d = 0x3800000, qt = 0x4100000, q = 0x4000000, N = 256;
for (let k = 0; k < 0x10000; k++) m[s + k] = 97 + k % 26;
m[s + 4095] = 0;
let x = 12345;
for (let k = 0; k < N; k++) {
  const j = (k % 8 === 7) ? k - 3 : k;
  for (let b = 0; b < 15; b++) {
    x = (Math.imul(x, 1103515245) + 12345) >>> 0;
    m[qt + 16 * k + b] = (k !== j) ? m[qt + 16 * j + b] : 97 + (x >>> 16) % 4;
  }
  m[qt + 16 * k + 15] = 0;
}
const fsBase = new WebAssembly.Global({ value: 'i32', mutable: false }, MEM - 0x2000);
const { instance } = await WebAssembly.instantiate(fs.readFileSync(wasmPath), {
  env: { mem: memory, fs: fsBase, sin: Math.sin, cos: Math.cos, tan: Math.tan, atan2: Math.atan2, log2: Math.log2, exp2m1: (v) => 2 ** v - 1, fmod: (a, b) => a % b, miss: (t) => { throw new Error('no function for guest address 0x' + (t >>> 0).toString(16)); } },
});
const e = instance.exports;
const now = () => Number(process.hrtime.bigint()) / 1e9;
const t0 = now(); e.strlen(it);
const t1 = now(); e.memcpy_small(it);
const t2 = now(); e.memcpy_4k(it);
const t3 = now(); e.memset_4k(it);
const t4 = now(); e.qsort(it);
const t5 = now();
const qi = Math.trunc(it / 200) + 1;
const str = (a) => { let r = ''; while (m[a]) r += String.fromCharCode(m[a++]); return r; };
for (let j = 1; j < N; j++) if (str(q + 16 * (j - 1)) > str(q + 16 * j)) { console.log('qsort: not sorted at', j); process.exit(3); }
const h = (e.h.value >>> 0).toString(16).padStart(8, '0');
console.log(`strlen4095 ${((t1 - t0) / it * 1e9).toFixed(1)}  memcpy_small ${((t2 - t1) / (it * 20) * 1e9).toFixed(1)}  ` +
  `memcpy_4k ${((t3 - t2) / (it / 4) * 1e9).toFixed(1)}  memset_4k ${((t4 - t3) / (it / 4) * 1e9).toFixed(1)}  ` +
  `qsort256 ${((t5 - t4) / qi * 1e9).toFixed(0)} ns/call  checksum ${h}`);
