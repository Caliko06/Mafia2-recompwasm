#!/usr/bin/env node
// Invariants that cost a measured regression when broken. Exit 0 = all hold, 1 = one is broken. Text checks only, under 1 s.
import fs from 'node:fs';
const root = new URL('../..', import.meta.url).pathname, rd = f => fs.readFileSync(root + f, 'utf8');
const body = (src, start, n = 4000) => { const i = src.indexOf(start); return i < 0 ? '' : src.slice(i, i + n); };
const checks = [
  ['host/threads.c resume_run runs guest code without the host lock (gil_release .. rn_resume .. gil_acquire)', () => {
    const s = rd('host/threads.c'), b = body(s, 'static void *resume_run(', 1200), rest = body(s, 'static void resume_rest(', 800);
    const r = b.indexOf('if (rn_par) gil_release();'), g = b.indexOf('rn_resume('), call = b.indexOf('resume_rest(');
    const rg = rest.indexOf('rn_resume('), a = rest.indexOf('if (rn_par) gil_acquire();');
    return r > 0 && g > r && call > g && rg > 0 && a > rg; }],
  ['web/boot.js the 4 x 1 GiB reload buffers are macOS only', () => {
    const s = rd('web/boot.js'), all = [...s.matchAll(/new ArrayBuffer\(2 \*\* 30\)/g)];
    return all.length === 1 && /if \(\/Macintosh\/\.test\(navigator\.userAgent\)[^\n]*\n[^\n]*new ArrayBuffer\(2 \*\* 30\)/.test(s); }],
  ['web/boot.js compileStreaming takes the fetch Response itself (no new Response(new ReadableStream): no code cache)', () => {
    const s = rd('web/boot.js'); return /compileStreaming\(resp\)/.test(s) && !/new Response\(\s*new ReadableStream/.test(s); }],
  ['web/opfs_io.js asks for persistent storage', () => /navigator\.storage\.persist\(\)/.test(rd('web/opfs_io.js'))],
  ['web/opfs_io.js writes land by rename (.move), never in place', () => /await \w+\.move\(\w+, name\)/.test(rd('web/opfs_io.js'))],
  ['host/snap.c host_blob has no open_memstream (was +40.6 MiB of heap top at the first save)', () =>
    !/open_memstream\s*\(/.test(rd('host/snap.c').replace(/\/\/[^\n]*/g, ''))],
  ['web/gpu.js no textureLoad on a texture_depth_2d (invalid in compatibility mode)', () => {
    const s = rd('web/gpu.js').replace(/\/\/[^\n]*/g, ''), names = [...s.matchAll(/var (\w+)\s*:\s*texture_depth_2d\b/g)].map(m => m[1]);
    return !names.some(n => new RegExp(`textureLoad\\(\\s*${n}\\b`).test(s)); }],
];
let bad = 0;
for (const [name, fn] of checks) { let ok = false; try { ok = !!fn(); } catch {} if (!ok) bad++; console.log((ok ? 'ok   ' : 'FAIL ') + name); }
console.log(bad ? `${bad} of ${checks.length} invariants BROKEN` : `${checks.length} invariants hold`);
process.exit(bad ? 1 : 0);
