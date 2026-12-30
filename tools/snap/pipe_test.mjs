#!/usr/bin/env node
// web/snap.js, web/snap_worker.js and web/opfs_io.js in a real browser with the host played by this page (no game, no wasm build):
//   node tools/snap/pipe_test.mjs [--base main] [--mb 572] [--slow 150]
// The host's side of a save (host/snap.c) is 668 page runs with the sizes of a real Chapter 2 snapshot, one hook call per task.
// Checks: the file is byte for byte the one snap.js at --base writes, each loads the other's, a write that fails, is short, stalls or finds
// the quota full leaves the previous save as it was and reports it, and a full quota is found before the game is asked to stop.
// --slow: the same save with both writers held to that many MB/s (an eMMC): the stop, the longest hook, the renderer's footprint.
import { createRequire } from 'node:module';
import { execFileSync } from 'node:child_process';
import { tmpdir } from 'node:os';
import { loadPlaywright, chromeOpts } from '../m2env.mjs';
import { fileURLToPath } from 'node:url';
import http from 'node:http';
import path from 'node:path';
import fs from 'node:fs';
const ROOT = path.join(path.dirname(fileURLToPath(import.meta.url)), '../..'), arg = (k, d) => { const i = process.argv.indexOf('--' + k); return i > 0 ? process.argv[i + 1] : d; };
const base = arg('base', 'main'), MBS = +arg('mb', 572), SLOW = +arg('slow', 150), { chromium } = loadPlaywright();
const sleep = ms => new Promise(r => setTimeout(r, ms));
const file = (rev, f) => rev ? execFileSync('git', ['show', `${rev}:web/${f}`], { cwd: ROOT, maxBuffer: 1 << 26 }) : fs.readFileSync(path.join(ROOT, 'web', f));
// /<new|old>/ is the page with that tree's scripts. fault (one at a time) patches snap_worker.js on its way out.
let fault = '';
const FAULTS = {
  throws: ['Atomics.add(r, BYTES, k);', "Atomics.add(r, BYTES, k); if (Atomics.load(r, BYTES) > 200e6) throw Error('injected');"],
  short: ['if (n !== buf.length) throw', 'if (at > 200e6 && tmp) n--; if (n !== buf.length) throw'],
  stalls: ['Atomics.add(r, BYTES, k);', 'if (Atomics.load(r, BYTES) < 200e6) Atomics.add(r, BYTES, k); else for (;;);'],
  slow: ['Atomics.add(r, BYTES, k);', `for (const t = performance.now(); performance.now() - t < k / ${SLOW * 1.048576e3};); Atomics.add(r, BYTES, k);`],
};
const srv = http.createServer((q, r) => {
  const [, tree, f] = q.url.split('?')[0].split('/');
  const head = { 'Cross-Origin-Opener-Policy': 'same-origin', 'Cross-Origin-Embedder-Policy': 'require-corp', 'Cache-Control': 'no-store', ETag: 'x' };
  if (q.url.startsWith('/out/')) { r.writeHead(200, head); return r.end(); }
  if (!f) { r.writeHead(200, { ...head, 'Content-Type': 'text/html' }); return r.end('<!doctype html><canvas id=screen></canvas><script src="release.js"></script><script src="opfs_io.js"></script><script src="epoch.js"></script><script src="snap.js"></script>'); }
  let body; try { body = file(tree === 'old' ? base : '', f); } catch { r.writeHead(404, head); return r.end(); }
  if (f === 'snap_worker.js' && fault) { const s = body.toString(), [a, b] = FAULTS[fault]; if (!s.includes(a)) throw Error('fault ' + fault + ' no longer applies'); body = s.replace(a, b); }
  r.writeHead(200, { ...head, 'Content-Type': 'text/javascript' }); r.end(body);
});
await new Promise(r => srv.listen(0, '127.0.0.1', r));
const U = `http://127.0.0.1:${srv.address().port}`, prof = fs.mkdtempSync(path.join(tmpdir(), 'pipe-prof-'));
const ctx = await chromium.launchPersistentContext(prof, chromeOpts({ headless: true, args: ['--mute-audio'] }));
const page = ctx.pages()[0], cdp = await ctx.newCDPSession(page); page.on('pageerror', e => console.log('  pageerror', e.message)); page.on('console', m => process.argv.includes('-v') && console.log('  ' + m.text()));
const RU = path.join(prof, 'rusage.c'); let ru = null;
try { fs.writeFileSync(RU, `#include <libproc.h>\n#include <stdio.h>\n#include <stdlib.h>\nint main(int c, char **v) { double t = 0; for (int i = 1; i < c; i++) { struct rusage_info_v2 r; if (!proc_pid_rusage(atoi(v[i]), RUSAGE_INFO_V2, (rusage_info_t *)&r)) t += r.ri_phys_footprint / 1048576.0; } printf("%.0f", t); }`); execFileSync('cc', [RU, '-o', prof + '/ru']); ru = prof + '/ru'; } catch {}
const foot = () => ru ? +execFileSync(ru, execFileSync('ps', ['-axww', '-o', 'pid=,command='], { maxBuffer: 1 << 26 }).toString().split('\n').filter(l => l.includes(prof) && /--type=renderer/.test(l)).map(l => l.trim().split(' ')[0])).toString() : NaN;

// ---- in the page: the host -------------------------------------------------------------------------------------------------------
const HOST = `Object.defineProperty(navigator, 'deviceMemory', { value: 8, configurable: true }); window.rnHost = async (MBS, seed) => {
  const N = Math.round(MBS * 256), sizes = [12589, 11776, 9421, 7270, 5581, 4173]; let left = N - sizes.reduce((a, b) => a + b, 0);
  for (let i = 0; i < 661; i++) { const k = Math.min(left - (661 - i), i % 10 ? 6 : 700); sizes.push(k); left -= k; } sizes.push(left);
  const mem = window.rnMem = new WebAssembly.Memory({ initial: N / 16 + 1 | 0, maximum: N / 16 + 1 | 0, shared: true }), u = new Uint8Array(mem.buffer), w = new Uint32Array(mem.buffer);
  for (let i = 0, x = seed; i < N * 1024; i++) w[i] = x = Math.imul(x, 1664525) + 1013904223;
  const heads = 4096 * N, total = 48 + 4096 * N, M = window.rnModule = { wasmMemory: mem, HEAPU8: u, _malloc: () => heads + 64, _free() {}, asked: 0, _rn_snap_request(p) { M.asked++; const s = new TextDecoder().decode(u.slice(p, u.indexOf(0, p))); setTimeout(() => M.save(s), 5); return 1; } };
  const tick = () => new Promise(r => { const c = new MessageChannel(); c.port1.onmessage = r; c.port2.postMessage(0); });
  M.save = async f => {
    let worst = 0, t0 = performance.now(); const hook = (k, ...a) => { const t = performance.now(), r = M[k](...a); worst = Math.max(worst, performance.now() - t); return r; };
    u.fill(9, heads, heads + 48);
    hook('rnSnapBegin', f, total); await tick();
    hook('rnSnapChunk', heads, 48); await tick();
    let at = 0; for (const k of sizes) { for (let n = k * 4096; n;) { const c = Math.min(n, 64 << 20); hook('rnSnapChunk', at, c); at += c; n -= c; await tick(); } }
    hook('rnSnapEnd', 1, 0x11223344, 0x55667788);
    window.rnStop = { stop: Math.round(performance.now() - t0), worst: Math.round(worst) };
    u.fill(0, heads, heads + 48);                    // the host reuses what it handed over
    w[5] ^= 0xffffffff; w[1 << 20] ^= 0xffffffff; w[(N - 1) * 1024] ^= 0xffffffff; window.rnDirty = [5, 1 << 20, (N - 1) * 1024]; // ...and the game runs on
  };
  M.load = async () => {                             // as snap_load: header first, then the runs; true when every word is what was saved
    const at0 = heads; let off = 0, t0 = performance.now(), worst = 0; u.fill(0);
    const rd = async (dst, n) => { for (; n;) { const c = Math.min(n, 64 << 20), t = performance.now(), g = M.rnSnapRead(dst, off, c); worst = Math.max(worst, performance.now() - t); if (g !== c) throw Error('read ' + g); dst += c; off += c; n -= c; await tick(); } };
    await rd(at0, 48); let a = 0; for (const k of sizes) { await rd(a, k * 4096); a += k * 4096; } M.rnSnapDone();
    const ms = Math.round(performance.now() - t0), h = [...u.subarray(at0, at0 + 48)]; let bad = M.rnSnapRead(0, total, 1) === -1 ? 0 : 1;
    for (let i = 0, x = seed; i < N * 1024; i++) { x = Math.imul(x, 1664525) + 1013904223; if (w[i] !== x >>> 0) bad++; }
    return { ms, worst: Math.round(worst), bad, head: h.slice(0, 2).concat(h.slice(32, 40)).join() };
  };
  return total;
};
window.rnStart = async (qs, dead) => { window.rnLogs = []; window.rnToasts = []; window.rnShell = { toast: t => rnToasts.push(t) }; const r = await snapPrepare(new URLSearchParams(qs), s => { rnLogs.push(s); console.log(s); }); Object.assign(rnModule, r.hooks); return Object.keys(r.env).length ? r.env.RN_SNAP_LOAD || r.env.RN_SNAP_SAVE : ''; };
window.rnSave = slot => new Promise(res => { const off = rnSnap.onChange((ev, d) => { if (ev === 'saved') { off(); res({ ok: d.ok, error: d.error, ms: Math.round(performance.now() - t0), ...window.rnStop, asked: rnModule.asked, toast: rnToasts.at(-1) }); } }); const t0 = performance.now(); rnSnap.saveSlot(slot); });
window.rnFiles = async () => { const d = await (await navigator.storage.getDirectory()).getDirectoryHandle('snap', { create: true }), o = {}; for await (const [k, h] of d) { const f = await h.getFile(); o[k] = f.size; if (k.endsWith('.rnsnap')) { let x = 0; const c = 16 << 20, parts = []; for (let i = 0; i < f.size; i += c) parts.push(new Uint8Array(await crypto.subtle.digest('SHA-256', await f.slice(i, i + c).arrayBuffer()))); o[k] = [f.size, [...new Uint8Array(await crypto.subtle.digest('SHA-256', await new Blob(parts).arrayBuffer()))].slice(0, 6).map(b => b.toString(16).padStart(2, '0')).join('')].join(' '); } } return o; };`;
await page.addInitScript(HOST);
const open = async (tree, seed, qs = '', gb = 8) => { await page.goto(`${U}/${tree}/`); if (gb !== 8) await page.evaluate(v => { delete navigator.deviceMemory; Object.defineProperty(Navigator.prototype, 'deviceMemory', { value: v }); }, gb); await page.evaluate(([m, s]) => rnHost(m, s), [MBS, seed]); return page.evaluate(q => rnStart(q), qs); };
let failed = 0; const check = (name, ok, info = '') => { console.log(`${ok ? 'PASS' : 'FAIL'} ${name}${info ? ': ' + (typeof info === 'string' ? info : JSON.stringify(info)) : ''}`); if (!ok) failed++; };
const measured = async f => { const before = foot(); let peak = before, on = true; const s = (async () => { while (on) { peak = Math.max(peak, foot()); await sleep(40); } })(); const r = await f(); on = false; await s; return { ...r, before, peak, spike: peak - before }; };

try {
  await open('old', 1); const a = await measured(() => page.evaluate(() => rnSave('slot1')));
  await open('new', 1); const b = await measured(() => page.evaluate(() => rnSave('slot2')));
  await open('new', 1); await page.evaluate(() => Object.defineProperty(document, 'visibilityState', { value: 'hidden' })); const c = await measured(() => page.evaluate(() => rnSave('slot3')));
  await open('new', 1, '', 16); const d = await measured(() => page.evaluate(() => rnSave('rewind0')));
  let f = await page.evaluate(() => rnFiles());
  console.log(`     ${base}:`, JSON.stringify(a)); console.log('     new, visible:', JSON.stringify(b)); console.log('     new, hidden: ', JSON.stringify(c)); console.log('     new, visible, 16 GB:', JSON.stringify(d));
  check('same bytes as ' + base, f['slot1.rnsnap'] === f['slot2.rnsnap'] && f['slot1.rnsnap'] === f['slot3.rnsnap'] && f['slot1.rnsnap'] === f['rewind0.rnsnap'] && a.ok && b.ok && c.ok && d.ok, f['slot2.rnsnap']);
  check('key and meta files', f['slot1.key'] === f['slot2.key'] && f['slot1.meta.json'] === f['slot2.meta.json'] && !Object.keys(f).some(k => k.endsWith('.tmp')), Object.keys(f).join(' '));
  const load = async (tree, slot) => { await open(tree, 1, 'snap=load:' + slot); return measured(() => page.evaluate(() => rnModule.load())); };
  const want = '9,9,68,51,34,17,136,119,102,85';
  for (const [t, s, n] of [['new', 'slot1', `new loads the file of ${base}`], ['old', 'slot2', `${base} loads the file of new`], ['new', 'slot2', 'new loads its own']]) { const r = await load(t, s); check(n, r.bad === 0 && r.head === want, r); }
  const prev = f['slot2.rnsnap'];
  for (const k of ['throws', 'short', 'stalls']) {
    fault = k; await open('new', 77); const r = await page.evaluate(() => rnSave('slot2')); fault = ''; f = await page.evaluate(() => rnFiles());
    check(`a write that ${k === 'short' ? 'is short' : k}: reported, the previous save intact`, r.ok === false && f['slot2.rnsnap'] === prev && r.toast === 'Save failed' && (k === 'stalls' || !f['slot2.rnsnap.tmp']), r);
  }
  await open('new', 77); f = await page.evaluate(() => rnFiles()); check('the next page clears a dead save', !Object.keys(f).some(k => k.endsWith('.tmp')));
  const used = await page.evaluate(() => navigator.storage.estimate().then(e => e.usage));
  await cdp.send('Storage.overrideQuotaForOrigin', { origin: U, quotaSize: used + 100e6 });
  let r = await page.evaluate(() => rnSave('slot2')); f = await page.evaluate(() => rnFiles());
  check('quota full: found before the game is asked to stop', r.ok === false && r.asked === 0 && f['slot2.rnsnap'] === prev && /Storage full/.test(r.toast), r);
  // rn-saves/ outranks Quick Resume: a game save that finds no room takes it from the automatic snapshot.
  await page.evaluate(async () => { const d = await (await navigator.storage.getDirectory()).getDirectoryHandle('snap'); await (await d.getFileHandle('slot3.rnsnap')).move(d, 'resume.rnsnap'); });
  const usedNow = await page.evaluate(() => navigator.storage.estimate().then(e => e.usage));
  const gs = await page.evaluate(async () => { const s = await openSaveStore(t => rnLogs.push(t)); await s.apply('PUT', 'a/sav.dat', false, new Uint8Array(1e6).fill(1)); window.rnStore = s; return true; });
  await cdp.send('Storage.overrideQuotaForOrigin', { origin: U, quotaSize: usedNow + 1.2e6 });
  r = await page.evaluate(async () => { let err = null; try { await rnStore.apply('PUT', 'a/sav.dat', false, new Uint8Array(3e6).fill(2)); } catch (e) { err = e.name + ': ' + e.message; } const s2 = await openSaveStore(() => {}), l = await s2.loadAll(); return { err, n: l.files[0]?.bytes.length, v: l.files[0]?.bytes[2.5e6 | 0], logs: rnLogs.filter(x => /^saves:/.test(x)) }; });
  f = await page.evaluate(() => rnFiles());
  check('a game save under a full quota takes Quick Resume, never a slot', gs && !r.err && r.n === 3e6 && r.v === 2 && !f['resume.rnsnap'] && f['slot2.rnsnap'] === prev, r);
  await cdp.send('Storage.overrideQuotaForOrigin', { origin: U, quotaSize: 1000 });
  r = await page.evaluate(async () => { let err = null; try { await rnStore.apply('PUT', 'a/sav.dat', false, new Uint8Array(4e6).fill(3)); } catch (e) { err = e.name; } const l = await (await openSaveStore(() => {})).loadAll(); return { err, n: l.files[0]?.bytes.length, v: l.files[0]?.bytes[9] }; });
  check('a game save with no room at all fails and keeps the old one', r.err === 'QuotaExceededError' && r.n === 3e6 && r.v === 2, r);
  await cdp.send('Storage.overrideQuotaForOrigin', { origin: U });
  if (SLOW) {
    console.log(`     a disk of ${SLOW} MB/s, simulated in both writers:`);
    await open('old', 1); await page.evaluate(rate => { const p = FileSystemWritableFileStream.prototype, w = p.write; p.write = async function (d) { const n = d.byteLength || 0; await w.call(this, d); await new Promise(r => setTimeout(r, n / rate)); }; }, SLOW * 1048.576);
    console.log(`     ${base}:`, JSON.stringify(await measured(() => page.evaluate(() => rnSave('slot1')))));
    fault = 'slow'; await open('new', 1); console.log('     new, visible:', JSON.stringify(await measured(() => page.evaluate(() => rnSave('slot2')))));
    await open('new', 1); await page.evaluate(() => Object.defineProperty(document, 'visibilityState', { value: 'hidden' })); console.log('     new, hidden: ', JSON.stringify(await measured(() => page.evaluate(() => rnSave('slot3')))));
  }
} finally { await ctx.close().catch(() => {}); srv.close(); fs.rmSync(prof, { recursive: true, force: true }); }
console.log(failed ? `${failed} FAILED` : 'ALL PASS'); process.exit(failed ? 1 : 0);
